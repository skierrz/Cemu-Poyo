#pragma once

// Bounded low-latency circular audio ring buffer with:
//   - 4-tap Catmull-Rom +/-0.5% PI clock-skew resampler (zero-lookahead circular ring,
//     bit-exact unity passthrough inside steady-state deadband, 1..8 channels)
//   - Temporary 32 ms rollback burst cushion (1 s hold, -1 ms / 500 ms decay back to
//     base latency in <= 5 s, zero permanent latency ratcheting)
//   - Strict <= 48 ms steady-state latency ceiling (at delay=2)
//   - Click-free 6 ms raised-cosine (Hann, C1-smooth) fade-out / resume / crossfade ramps
//   - Post-underrun and scene-transition re-priming hysteresis (eliminates 30-50 Hz
//     chopper/buzzsaw static during heavy menu/scene load stalls)
// Pure header-only utility shared by CubebAPI, DirectSoundAPI, XAudio2API, XAudio27API,
// and standalone audio unit tests.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

class AudioLatencyRing
{
public:
	static constexpr uint32_t kHardSurplusBlocks = 2;
	static constexpr uint32_t kFadeMs = 6;
	static constexpr uint32_t kMaxChannels = 8;
	static constexpr size_t kPullWindowSize = 16;

	// 4-tap Catmull-Rom PI clock-skew controller parameters (+/-0.5% ~= +/-8.6 cents).
	// Sized for +/-0.15%..+/-0.40% online peer-follow drift with zero steady-state offset
	// and critically damped settling (zeta ~= 1.06, peak transient excursion ~5 ms).
	static constexpr double kMaxRateShift = 0.005;
	static constexpr double kMaxSkewIntegral = 0.0045;
	static constexpr double kSkewKp = 0.60;
	static constexpr double kSkewKi = 0.08;
	static constexpr double kFillAvgTauSec = 0.25;
	static constexpr double kRateSmoothTauSec = 0.20;
	static constexpr double kSkewEngageDeadbandSec = 0.0015;
	static constexpr double kMenuSkewEngageDeadbandSec = 0.0045;
	static constexpr double kSkewDisengageDeadbandSec = 0.0005;
	static constexpr double kSoftTrimFallbackHoldSec = 1.5;

	// Sustained slow-pace audio rate-matching (confirmed slow-PC / peer_follow).
	// Keeps normal 59.7..60.3 FPS playback 100% bit-exact unity passthrough while allowing
	// RenderCubicS16 to match sustained slow-PC delivery without pitch whipsaw under
	// rollback ring jitter: PI trim is bounded to +/-1.5% of baseRate with critically
	// damped gains (zeta ~= 1.0) and smooth 200 ms rate filtering.
	static constexpr double kMinSlowPaceRate = 0.50;
	static constexpr double kSlowPaceEngageThreshold = 0.995;
	static constexpr double kSlowPacePiTrim = 0.015;
	static constexpr double kSlowPaceKp = 0.90;
	static constexpr double kSlowPaceKi = 0.20;
	static constexpr double kSlowPaceFillAvgTauSec = 0.18;
	static constexpr double kSlowPaceRateSmoothTauSec = 0.20;
	static constexpr double kSlowPaceRecoverTauSec = 0.12;
	static constexpr double kAutoSlowWindowSec = 0.30; // Exact LCM(12 ms block, 10 ms WASAPI) = 25 blocks
	static constexpr double kAutoSlowMinRatio = 0.45;
	static constexpr double kAutoSlowMaxRatio = 0.975;
	static constexpr double kAutoSlowReleaseRatio = 0.990;
	static constexpr uint32_t kAutoSlowRequiredWindows = 3u;
	static constexpr uint32_t kAutoSlowMinBlocksPerWindow = 6u;

	// Temporary rollback burst cushion policy (mirrors AudioBufferPolicy::note_rollback).
	static constexpr uint32_t kMaxRollbackFloorMs = 32u;
	static constexpr uint32_t kMaxRollbackExtraMs = 8u;
	static constexpr uint32_t kRollbackHoldMs = 1000u;
	static constexpr uint32_t kRollbackDecayStepMs = 500u;

	struct Stats
	{
		uint64_t hardTrims = 0;
		uint64_t softTrims = 0;
		uint64_t droppedOldFrames = 0;
		uint64_t underrunEvents = 0;
		uint64_t underrunFrames = 0;
		uint64_t reprimeEvents = 0;
		uint64_t reprimeSilenceFrames = 0;
		size_t peakBufferedFrames = 0;
		uint64_t resampledOutputFrames = 0;
		uint64_t rollbackNotes = 0;
		uint64_t transitionFades = 0;
	};

	static Stats ComputeStatsDelta(const Stats& end, const Stats& start) noexcept
	{
		auto diffU64 = [](uint64_t a, uint64_t b) noexcept -> uint64_t {
			return (a >= b) ? (a - b) : a;
		};
		Stats d{};
		d.hardTrims = diffU64(end.hardTrims, start.hardTrims);
		d.softTrims = diffU64(end.softTrims, start.softTrims);
		d.droppedOldFrames = diffU64(end.droppedOldFrames, start.droppedOldFrames);
		d.underrunEvents = diffU64(end.underrunEvents, start.underrunEvents);
		d.underrunFrames = diffU64(end.underrunFrames, start.underrunFrames);
		d.reprimeEvents = diffU64(end.reprimeEvents, start.reprimeEvents);
		d.reprimeSilenceFrames = diffU64(end.reprimeSilenceFrames, start.reprimeSilenceFrames);
		d.peakBufferedFrames = end.peakBufferedFrames;
		d.resampledOutputFrames = diffU64(end.resampledOutputFrames, start.resampledOutputFrames);
		d.rollbackNotes = diffU64(end.rollbackNotes, start.rollbackNotes);
		d.transitionFades = diffU64(end.transitionFades, start.transitionFades);
		return d;
	}

	struct LatencyPolicy
	{
		size_t needThresholdFrames = 0;
		size_t effectiveTargetFrames = 0;
		size_t reprimeThresholdFrames = 0;
		size_t softSurplusFrames = 0;
		size_t hardMaxFrames = 0;
	};

	AudioLatencyRing(uint32_t sampleRate, uint32_t channels, uint32_t samplesPerBlock, uint32_t bitsPerSample, uint32_t capacityBlocks = 24)
		: m_sampleRate(std::max<uint32_t>(1u, sampleRate))
		, m_channels(std::clamp<uint32_t>(channels, 1u, kMaxChannels))
		, m_samplesPerBlock(std::max<uint32_t>(1u, samplesPerBlock))
		, m_bitsPerSample(bitsPerSample > 0 ? bitsPerSample : 16u)
		, m_bytesPerSample(std::max<uint32_t>(1u, m_bitsPerSample / 8u))
		, m_bytesPerFrame(m_channels * m_bytesPerSample)
		, m_capacityBlocks(std::max<uint32_t>(4u, capacityBlocks))
		, m_capacityFrames(static_cast<size_t>(m_capacityBlocks) * m_samplesPerBlock)
		, m_storage(m_capacityFrames * m_bytesPerFrame, 0u)
	{
	}

	uint32_t GetSampleRate() const noexcept { return m_sampleRate; }
	uint32_t GetChannels() const noexcept { return m_channels; }
	uint32_t GetSamplesPerBlock() const noexcept { return m_samplesPerBlock; }
	uint32_t GetBytesPerFrame() const noexcept { return m_bytesPerFrame; }
	size_t GetCapacityFrames() const noexcept { return m_capacityFrames; }

	double GetSkewRate() const noexcept { return m_skewRate; }
	double GetSkewIntegral() const noexcept { return m_skewIntegral; }
	bool IsSkewEngaged() const noexcept { return m_skewEngaged; }
	double GetSlowPaceRate() const noexcept { return EffectiveSlowPaceBaseRate(); }
	bool IsSlowPaceActive() const noexcept { return EffectiveSlowPaceBaseRate() < kSlowPaceEngageThreshold; }
	bool IsOnlineRollbackMode() const noexcept { return m_onlineRollbackMode; }
	uint32_t GetRollbackExtraMs() const noexcept { return m_rollbackExtraMs; }

	// Gates automatic starvation pitch-drop (UpdateAutoSlowPaceLocked) off while an online
	// rollback match, Replay playback, or Live Spectate playback is active so network lag
	// spikes, jitter, or temporary playback FPS dips (e.g. laptop screen-recording) stay
	// strictly inside the crisp +/-0.5% clock-skew servo + crossfaded reprime envelope (#421, #430).
	// Explicit SetSlowPaceRate() from confirmed peer_follow / local_behind remains active when needed.
	void SetOnlineRollbackMode(bool active) noexcept
	{
		if (m_onlineRollbackMode == active)
			return;
		m_onlineRollbackMode = active;
		if (active)
		{
			ResetAutoSlowPaceLocked();
			if (m_explicitSlowPaceRate >= kSlowPaceEngageThreshold)
				m_skewIntegral = std::clamp(m_skewIntegral, -kMaxSkewIntegral, kMaxSkewIntegral);
		}
	}

	// Sets explicit slow-pace target speed scale in [0.50, 1.0] (e.g. online peer_follow).
	// Values >= 0.995 or non-finite/non-positive return cleanly to normal 1.0x mode.
	void SetSlowPaceRate(double rate) noexcept
	{
		const double sanitized = (!std::isfinite(rate) || rate <= 0.0 || rate >= kSlowPaceEngageThreshold)
			? 1.0
			: std::clamp(rate, kMinSlowPaceRate, 1.0);
		const bool wasSlow = IsSlowPaceActive();
		m_explicitSlowPaceRate = sanitized;
		if (sanitized < kSlowPaceEngageThreshold)
		{
			if (!wasSlow)
				m_skewIntegral = 0.0;
			else
			{
				const double maxTrim = sanitized * kSlowPacePiTrim;
				m_skewIntegral = std::clamp(m_skewIntegral, -maxTrim, maxTrim);
			}
			m_skewEngaged = true;
		}
		else if (!m_autoSlowActive)
		{
			m_skewIntegral = std::clamp(m_skewIntegral, -kMaxSkewIntegral, kMaxSkewIntegral);
		}
	}
	bool InRollbackGuard() const noexcept { return m_rollbackSuppressFrames > 0u; }
	bool IsRepriming() const noexcept { return m_repriming; }
	bool NeedsFadeOutDrain() const noexcept
	{
		if (m_underrunFadeRem > 0u)
			return true;
		if (!m_hasOutput || m_inUnderrun)
			return false;
		for (uint32_t ch = 0; ch < m_channels; ++ch)
		{
			if (m_lastOut[ch] != 0)
				return true;
		}
		return false;
	}

	// Lock-free buffered frame query (safe to call from AXOut_update without contending with audio callback).
	size_t BufferedFramesAtomic() const noexcept
	{
		return m_bufferedFramesAtomic.load(std::memory_order_acquire);
	}

	bool NeedAdditionalBlocks(uint32_t delayBlocks) const noexcept
	{
		return NeedAdditionalBlocksWithExternal(delayBlocks, 0u);
	}

	bool NeedAdditionalBlocksWithExternal(uint32_t delayBlocks, size_t externalBufferedFrames) const noexcept
	{
		const uint32_t clampedDelay = std::min<uint32_t>(delayBlocks, m_capacityBlocks - 1u);
		if (clampedDelay == 0u)
			return false;
		const size_t baseThreshold = static_cast<size_t>(clampedDelay) * m_samplesPerBlock;
		const size_t typicalPull = m_typicalPullAtomic.load(std::memory_order_acquire);
		const size_t maxTarget = (m_capacityFrames > m_samplesPerBlock) ? (m_capacityFrames - m_samplesPerBlock) : m_samplesPerBlock;
		const size_t pullFloor = (typicalPull > 0u) ? (typicalPull + (m_samplesPerBlock / 2u)) : 0u;
		const size_t steadyTarget = std::min(maxTarget, std::max(baseThreshold, pullFloor));

		size_t effectiveTarget = steadyTarget;
		const uint32_t extraMs = m_rollbackExtraMsAtomic.load(std::memory_order_acquire);
		if (extraMs > 0u)
		{
			const size_t maxRbFrames = static_cast<size_t>((static_cast<uint64_t>(m_sampleRate) * kMaxRollbackFloorMs) / 1000ull);
			const size_t extraFrames = static_cast<size_t>((static_cast<uint64_t>(m_sampleRate) * extraMs) / 1000ull);
			const size_t rbTarget = std::min<size_t>(maxTarget, std::min<size_t>(maxRbFrames, steadyTarget + extraFrames));
			effectiveTarget = std::max(steadyTarget, rbTarget);
		}

		// Align refill threshold with the natural post-pull low-water mark once initial
		// priming completes so ax_out.cpp's 2.9 ms fast-tick catch-up and RollbackAudioClockPacer's
		// refill mode stay completely idle during healthy steady-state playback (only firing on
		// cold startup, post-stall re-priming, or genuine low-buffer drain).
		// During cold startup (!primed && typicalPull > 0), prime to effectiveTarget + typicalPull/2
		// so the sawtooth midpoint lands squarely on effectiveTarget (24.0 ms, 0 skew error).
		size_t threshold = effectiveTarget;
		const bool repriming = m_reprimingAtomic.load(std::memory_order_acquire);
		const bool primed = m_primedAtomic.load(std::memory_order_acquire);
		if (typicalPull > 0u)
		{
			if (!repriming && primed)
			{
				const size_t lowWater = (effectiveTarget > typicalPull)
					? (effectiveTarget - typicalPull)
					: typicalPull;
				threshold = std::min<size_t>(maxTarget, std::max<size_t>(typicalPull, lowWater));
			}
			else if (!repriming && !primed && extraMs == 0u)
			{
				threshold = std::min<size_t>(maxTarget, effectiveTarget + (typicalPull / 2u));
			}
		}
		return (BufferedFramesAtomic() + externalBufferedFrames) < threshold;
	}

	// Must be called with external lock held (or single-threaded in unit tests).
	size_t BufferedFrames() const noexcept { return m_sizeFrames; }
	const Stats& GetStats() const noexcept { return m_stats; }

	LatencyPolicy ComputePolicy(uint32_t delayBlocks) const noexcept
	{
		LatencyPolicy p{};
		const uint32_t clampedDelay = std::min<uint32_t>(delayBlocks, m_capacityBlocks - 1u);
		const size_t baseThreshold = static_cast<size_t>(clampedDelay) * m_samplesPerBlock;

		const size_t baseTarget = std::max<size_t>(1u, clampedDelay) * m_samplesPerBlock;
		const size_t typicalPull = ComputeTypicalPullLocked();

		const size_t pullFloor = (typicalPull > 0u) ? (typicalPull + (m_samplesPerBlock / 2u)) : 0u;
		const size_t maxTarget = (m_capacityFrames > m_samplesPerBlock) ? (m_capacityFrames - m_samplesPerBlock) : m_samplesPerBlock;
		const size_t steadyTarget = std::min(maxTarget, std::max(baseTarget, pullFloor));

		const size_t baseHardMax = std::min(
			m_capacityFrames,
			std::max<size_t>(m_samplesPerBlock, steadyTarget + static_cast<size_t>(kHardSurplusBlocks) * m_samplesPerBlock));

		size_t effectiveTarget = steadyTarget;
		if (m_rollbackExtraMs > 0u)
		{
			const size_t maxRbFrames = static_cast<size_t>((static_cast<uint64_t>(m_sampleRate) * kMaxRollbackFloorMs) / 1000ull);
			const size_t extraFrames = static_cast<size_t>((static_cast<uint64_t>(m_sampleRate) * m_rollbackExtraMs) / 1000ull);
			const size_t rbTarget = std::min<size_t>(maxTarget, std::min<size_t>(maxRbFrames, steadyTarget + extraFrames));
			effectiveTarget = std::max(steadyTarget, rbTarget);
		}

		size_t needThreshold = 0u;
		if (clampedDelay > 0u)
		{
			if (typicalPull > 0u && !m_repriming && m_primed)
			{
				const size_t lowWater = (effectiveTarget > typicalPull)
					? (effectiveTarget - typicalPull)
					: typicalPull;
				needThreshold = std::min<size_t>(maxTarget, std::max<size_t>(typicalPull, lowWater));
			}
			else
			{
				needThreshold = (m_rollbackExtraMs > 0u) ? effectiveTarget : baseThreshold;
			}
		}

		p.needThresholdFrames = needThreshold;
		p.effectiveTargetFrames = effectiveTarget;
		// Re-prime threshold after an underrun or scene-transition fade:
		//   - Single transition or isolated underrun: wait for steadyTarget (24 ms = 2 blocks
		//     at delay=2) so clean transitions resume briskly while needThreshold builds up
		//     any active 32 ms transition/warmup cushion.
		//   - Repeated underrun burst (>= 2 consecutive underruns during a 30-50 ms/frame
		//     CSS load or 3..2..1..GO! CoW page-fault storm): step re-prime up to 32 ms
		//     (3 blocks at delay=2) so audio waits for a full safety cushion before resuming
		//     without mutating steady-state effectiveTargetFrames or alt-tab overflow trimming.
		const size_t baseReprime = std::min(p.effectiveTargetFrames, std::max<size_t>(m_samplesPerBlock, steadyTarget));
		const size_t burstReprimeFloor = std::min<size_t>(
			maxTarget,
			std::max<size_t>(
				p.effectiveTargetFrames,
				static_cast<size_t>((static_cast<uint64_t>(m_sampleRate) * kMaxRollbackFloorMs) / 1000ull)));
		p.reprimeThresholdFrames = (m_consecutiveUnderruns >= 2u)
			? std::max<size_t>(baseReprime, burstReprimeFloor)
			: baseReprime;
		p.softSurplusFrames = std::min(m_capacityFrames, p.effectiveTargetFrames + (m_samplesPerBlock / 2u));
		// Keep hardMax bounded at 48 ms (delay=2, 10 ms WASAPI) and 50 ms (20 ms Bluetooth)
		// while giving > 20 ms WASAPI endpoints (e.g. 1024-frame USB DAC / shared mixer) enough
		// burst room so steady-state sawtooth peaks never chop against hardMaxFrames.
		const size_t largePullHardMax = (typicalPull > 960u)
			? (needThreshold + typicalPull + 2u * m_samplesPerBlock)
			: 0u;
		p.hardMaxFrames = std::min(
			m_capacityFrames,
			std::max<size_t>(
				std::max<size_t>(baseHardMax, p.effectiveTargetFrames + m_samplesPerBlock),
				largePullHardMax));
		return p;
	}

	void Clear() noexcept
	{
		m_readFrame = 0;
		m_writeFrame = 0;
		m_sizeFrames = 0;
		m_postPullAvgFrames = 0.0;
		m_postPullAvgInit = false;
		m_sustainedSurplusFrames = 0;

		m_skewRate = 1.0;
		m_skewIntegral = 0.0;
		m_fracPhase = 0.0;
		m_skewEngaged = false;
		m_fillAvgFrames = 0.0;
		m_fillAvgInit = false;
		m_hasPrevSample = false;
		m_prevSample.fill(0);

		m_explicitSlowPaceRate = 1.0;
		ResetAutoSlowPaceLocked();

		m_rollbackExtraMs = 0u;
		m_rollbackActiveFloorMs = 0u;
		m_rollbackSuppressFrames = 0u;
		m_rollbackHoldFrames = 0u;
		m_rollbackFloorHoldFrames = 0u;
		m_rollbackDecayFrames = 0u;
		m_rollbackExtraMsAtomic.store(0u, std::memory_order_release);
		m_recentPulls.fill(0u);
		m_pullWindowIdx = 0u;
		m_typicalPullAtomic.store(0u, std::memory_order_release);
		m_consecutiveUnderruns = 0u;
		m_cleanPlaybackFrames = 0u;
		m_skewWarmupFrames = 0u;
		m_explicitSlowPaceRate = 1.0;
		ResetAutoSlowPaceLocked();
		if (m_skewRate < 1.0 - kMaxRateShift)
		{
			m_skewRate = 1.0;
			m_skewIntegral = 0.0;
			m_skewEngaged = false;
		}

		m_hasOutput = false;
		m_inUnderrun = false;
		m_repriming = false;
		m_reprimingAtomic.store(false, std::memory_order_release);
		m_primed = false;
		m_primedAtomic.store(false, std::memory_order_release);
		m_pendingCrossfade = false;
		m_discontinuityFramesAhead = kNoDiscontinuitySeam;
		m_trimAfterHardOverflow = false;
		m_crossfadeTotal = 0;
		m_crossfadeRem = 0;
		m_underrunFadeTotal = 0;
		m_underrunFadeRem = 0;
		m_lastOut.fill(0);
		m_crossfadeFrom.fill(0);
		m_underrunStart.fill(0);
		m_bufferedFramesAtomic.store(0, std::memory_order_release);
	}

	// Arms a temporary rollback burst cushion (up to 32 ms total target), held for 1 s
	// and decayed at -1 ms / 500 ms back to nominal base latency (<= 5 s, zero ratcheting).
	// Does NOT inject a crossfade when the audio stream itself is continuous (rollback-free audio).
	void NoteRollback(uint32_t rollbackFrames) noexcept
	{
		if (m_sampleRate == 0u)
			return;
		const uint32_t clampedRb = std::clamp<uint32_t>(rollbackFrames, 1u, 16u);
		const uint32_t suppressMs = std::clamp<uint32_t>(150u + clampedRb * 25u, 200u, 600u);
		const uint64_t suppressNeeded = (static_cast<uint64_t>(m_sampleRate) * suppressMs) / 1000ull;
		if (suppressNeeded > m_rollbackSuppressFrames)
			m_rollbackSuppressFrames = suppressNeeded;

		const uint32_t extraMs = std::min<uint32_t>(kMaxRollbackExtraMs, clampedRb);
		const uint64_t holdFrames = (static_cast<uint64_t>(m_sampleRate) * kRollbackHoldMs) / 1000ull;
		if (extraMs >= m_rollbackExtraMs)
		{
			m_rollbackExtraMs = extraMs;
			m_rollbackHoldFrames = holdFrames;
			m_rollbackDecayFrames = 0u;
		}
		else if (extraMs >= m_rollbackActiveFloorMs)
		{
			// A shallower rollback (e.g. steady 1f rollbacks under fixed delay=1) must NOT
			// permanently pin a deeper match-start 8ms cushion: record it as a bounded active
			// floor so m_rollbackExtraMs decays smoothly from 8ms down to 1ms instead of staying
			// pinned at 32ms with collapsed 2-block burst headroom.
			m_rollbackActiveFloorMs = extraMs;
			m_rollbackFloorHoldFrames = holdFrames;
		}
		m_rollbackExtraMsAtomic.store(m_rollbackExtraMs, std::memory_order_release);
		// Active rollback bursts must never trigger aggressive auto slow-pace pitch drops (#318):
		// immediately release any latched auto-slow state and mark this window as rollback-active.
		if (m_autoSlowActive || m_autoSlowWindows > 0u)
		{
			ResetAutoSlowPaceLocked();
			if (m_explicitSlowPaceRate >= kSlowPaceEngageThreshold)
				m_skewIntegral = std::clamp(m_skewIntegral, -kMaxSkewIntegral, kMaxSkewIntegral);
		}
		m_autoWindowHadRollback = true;
		++m_stats.rollbackNotes;
	}

	// Signals a rollback or timeline discontinuity so a click-free kFadeMs (6 ms) Hann
	// crossfade triggers right at the exact seam between already-buffered pre-rollback audio
	// and newly pushed post-rollback audio (including mid-Pull()).
	// When rollbackFrames > 0, also arms the temporary rollback burst cushion.
	void NotifyDiscontinuity(uint32_t rollbackFrames = 0u) noexcept
	{
		if (!m_inUnderrun && m_sizeFrames > 0u)
		{
			if (m_hasOutput)
				m_discontinuityFramesAhead = std::min(m_discontinuityFramesAhead, m_sizeFrames);
		}
		else
		{
			m_fracPhase = 0.0;
			m_hasPrevSample = false;
			m_discontinuityFramesAhead = kNoDiscontinuitySeam;
			if (m_hasOutput && !m_inUnderrun)
				m_pendingCrossfade = true;
		}
		if (rollbackFrames > 0u)
			NoteRollback(rollbackFrames);
	}

	// Signals a coarse scene or BaseSnapshot transition: discards stale pre-transition
	// buffered frames, smoothly Hann-fades active audio out to silence over kFadeMs (6 ms),
	// holds re-priming silence until fresh post-transition audio fills to target, and clears
	// any lingering rollback burst cushion so returning to menus restores clean 24 ms audio.
	// Match-start 32 ms warmup cushion is armed explicitly by EngageGameplayMatchRollback().
	void NotifyTransitionFade() noexcept
	{
		if (m_repriming && m_sizeFrames == 0u && !NeedsFadeOutDrain() && m_rollbackExtraMs == 0u)
			return;

		if (m_sizeFrames > 0u)
			DiscardOldestFrames(m_sizeFrames);
		m_postPullAvgFrames = 0.0;
		m_postPullAvgInit = false;
		m_sustainedSurplusFrames = 0;
		m_fracPhase = 0.0;
		m_hasPrevSample = false;
		m_fillAvgInit = false;
		m_pendingCrossfade = false;
		m_discontinuityFramesAhead = kNoDiscontinuitySeam;
		m_trimAfterHardOverflow = false;
		m_crossfadeRem = 0;
		m_cleanPlaybackFrames = 0u;
		m_skewWarmupFrames = 0u;
		m_explicitSlowPaceRate = 1.0;
		ResetAutoSlowPaceLocked();
		if (m_skewRate < 1.0 - kMaxRateShift)
		{
			m_skewRate = 1.0;
			m_skewIntegral = 0.0;
			m_skewEngaged = false;
		}

		m_rollbackExtraMs = 0u;
		m_rollbackActiveFloorMs = 0u;
		m_rollbackSuppressFrames = 0u;
		m_rollbackHoldFrames = 0u;
		m_rollbackFloorHoldFrames = 0u;
		m_rollbackDecayFrames = 0u;
		m_rollbackExtraMsAtomic.store(0u, std::memory_order_release);

		const uint32_t fadeLen = std::max<uint32_t>(1u, (m_sampleRate * kFadeMs) / 1000u);
		if (m_hasOutput && !m_inUnderrun)
		{
			m_inUnderrun = true;
			m_underrunStart = m_lastOut;
			m_underrunFadeTotal = fadeLen;
			m_underrunFadeRem = fadeLen;
		}
		if (m_hasOutput)
		{
			m_repriming = true;
			m_reprimingAtomic.store(true, std::memory_order_release);
		}
		m_primed = false;
		m_primedAtomic.store(false, std::memory_order_release);

		++m_stats.transitionFades;
		m_bufferedFramesAtomic.store(0, std::memory_order_release);
	}

	// Trims oldest frames down to effectiveTargetFrames (e.g. before starting stream playback).
	size_t TrimToTarget(uint32_t delayBlocks) noexcept
	{
		const LatencyPolicy p = ComputePolicy(delayBlocks);
		if (m_sizeFrames <= p.effectiveTargetFrames)
			return 0;
		const size_t dropFrames = m_sizeFrames - p.effectiveTargetFrames;
		DiscardOldestFrames(dropFrames);
		m_fracPhase = 0.0;
		m_hasPrevSample = false;
		if (m_hasOutput && !m_inUnderrun)
			m_pendingCrossfade = true;
		m_postPullAvgFrames = static_cast<double>(m_sizeFrames);
		m_fillAvgFrames = static_cast<double>(m_sizeFrames);
		m_fillAvgInit = true;
		m_sustainedSurplusFrames = 0;
		m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
		return dropFrames;
	}

	// Producer: appends one block (m_samplesPerBlock frames).
	// On latency ceiling breach, discards oldest stale frames rather than dropping newest audio,
	// keeping latency strictly bounded <= hardMaxFrames (48 ms at delay=2).
	// During an active rollback burst cushion, caps cleanly to hardMaxFrames so minor catch-up
	// spikes do not discard the temporary cushion and provoke follow-up underruns.
	bool PushBlock(const void* data, uint32_t delayBlocks) noexcept
	{
		if (!data)
			return false;

		const LatencyPolicy p = ComputePolicy(delayBlocks);
		if (m_sizeFrames + m_samplesPerBlock > p.hardMaxFrames)
		{
			// Restore half a block (6 ms) of headroom below hardMaxFrames while keeping >= 42 ms
			// (at delay=2) during active rollback cushions so a burst neither stays pinned at
			// hardMaxFrames nor hollows out the ring into a follow-up underrun.
			const size_t headroomTarget = (p.hardMaxFrames > m_samplesPerBlock)
				? (p.hardMaxFrames - (m_samplesPerBlock / 2u))
				: p.hardMaxFrames;
			const size_t desiredPostPush = (m_rollbackExtraMs > 0u)
				? std::min(p.hardMaxFrames, std::max(p.effectiveTargetFrames, headroomTarget))
				: std::min(p.hardMaxFrames, std::max<size_t>(p.effectiveTargetFrames, m_samplesPerBlock));
			const size_t keepExisting = (desiredPostPush > m_samplesPerBlock) ? (desiredPostPush - m_samplesPerBlock) : 0u;
			if (m_sizeFrames > keepExisting)
			{
				const size_t dropFrames = m_sizeFrames - keepExisting;
				DiscardOldestFrames(dropFrames);
				++m_stats.hardTrims;
				m_stats.droppedOldFrames += dropFrames;
				m_postPullAvgInit = false;
				m_fillAvgInit = false;
				m_sustainedSurplusFrames = 0;
				m_fracPhase = 0.0;
				m_hasPrevSample = false;
				// Never keep negative skew integral/rate across an overflow trim; otherwise the
				// consumer stays < baseRate and repeatedly drives the ring back into hardMaxFrames.
				const double floorRate = EffectiveSlowPaceBaseRate();
				if (m_skewIntegral < 0.0)
					m_skewIntegral = 0.0;
				if (m_skewRate < floorRate)
					m_skewRate = floorRate;
				m_trimAfterHardOverflow = (m_rollbackExtraMs == 0u);
				if (m_hasOutput && !m_inUnderrun)
					m_pendingCrossfade = true;
			}
		}

		// Defensive capacity check in case m_samplesPerBlock exceeds remaining free space.
		if (m_sizeFrames + m_samplesPerBlock > m_capacityFrames)
		{
			const size_t needed = (m_sizeFrames + m_samplesPerBlock) - m_capacityFrames;
			DiscardOldestFrames(std::min(needed, m_sizeFrames));
			m_fracPhase = 0.0;
			m_hasPrevSample = false;
			if (m_hasOutput && !m_inUnderrun)
				m_pendingCrossfade = true;
		}

		WriteFrames(static_cast<const uint8_t*>(data), m_samplesPerBlock);
		m_autoWindowPushedFrames += m_samplesPerBlock;
		++m_autoWindowPushBlocks;
		if (m_sizeFrames > m_stats.peakBufferedFrames)
			m_stats.peakBufferedFrames = m_sizeFrames;
		const size_t typicalPull = ComputeTypicalPullLocked();
		const size_t primeTarget = (m_rollbackExtraMs == 0u && typicalPull > 0u)
			? std::min<size_t>(p.hardMaxFrames, p.effectiveTargetFrames + (typicalPull / 2u))
			: p.effectiveTargetFrames;
		if (!m_primed && m_sizeFrames >= primeTarget)
		{
			m_primed = true;
			m_primedAtomic.store(true, std::memory_order_release);
			m_fillAvgInit = false;
			m_skewWarmupFrames = 0u;
		}
		m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
		return true;
	}

	// Consumer: fills `nframes` frames into `outputBuffer` with smooth +/-0.5%
	// 4-tap Catmull-Rom PI clock-skew tracking, temporary rollback burst cushion,
	// post-underrun re-priming hysteresis, and click-free 6 ms Hann fade-out / resume /
	// crossfade ramps. Returns `nframes`.
	size_t Pull(void* outputBuffer, size_t nframes, uint32_t delayBlocks, size_t externalBufferedFrames = 0u) noexcept
	{
		if (!outputBuffer || nframes == 0)
			return 0;

		const size_t maxTrackedPull = std::max<size_t>(m_samplesPerBlock, m_capacityFrames / 4u);
		m_recentPulls[m_pullWindowIdx] = std::min(nframes, maxTrackedPull);
		m_pullWindowIdx = (m_pullWindowIdx + 1u) % kPullWindowSize;
		m_typicalPullAtomic.store(ComputeTypicalPullLocked(), std::memory_order_release);

		auto* outBytes = static_cast<uint8_t*>(outputBuffer);
		const bool canRampS16 = (m_bitsPerSample == 16u && m_bytesPerSample == 2u && m_channels <= kMaxChannels);
		const uint32_t fadeLen = std::max<uint32_t>(1u, (m_sampleRate * kFadeMs) / 1000u);
		const LatencyPolicy p = ComputePolicy(delayBlocks);

		// Post-underrun / scene-transition re-priming hysteresis:
		// Wait cleanly in silence (after finishing any in-flight Hann fade-out) until
		// at least reprimeThresholdFrames (24 ms at delay=2) is buffered before resuming.
		if (m_repriming)
		{
			UpdateAutoSlowPaceLocked(nframes, p.effectiveTargetFrames);
			if (m_sizeFrames >= p.reprimeThresholdFrames && m_sizeFrames > 0u)
			{
				m_repriming = false;
				m_reprimingAtomic.store(false, std::memory_order_release);
				// If ax_out.cpp's 1.7 ms post-stall catch-up burst overfilled the ring before
				// resuming, silently discard excess oldest frames BEFORE fading back in.
				const size_t resumeTarget = std::max(p.reprimeThresholdFrames, p.effectiveTargetFrames);
				if (m_sizeFrames > resumeTarget + m_samplesPerBlock)
					DiscardOldestFrames(m_sizeFrames - resumeTarget);
			}
			else
			{
				const double dt = std::clamp(static_cast<double>(nframes) / static_cast<double>(m_sampleRate), 0.0, 0.1);
				const double baseRate = EffectiveSlowPaceBaseRate();
				const bool slowPace = (baseRate < kSlowPaceEngageThreshold);
				const double relaxRate = slowPace
					? std::clamp(baseRate + m_skewIntegral, kMinSlowPaceRate, 1.0 + kMaxRateShift)
					: std::clamp(1.0 + m_skewIntegral, 1.0 - kMaxRateShift, 1.0 + kMaxRateShift);
				const double relaxTau = slowPace ? kSlowPaceRateSmoothTauSec : kRateSmoothTauSec;
				m_skewRate += (relaxRate - m_skewRate) * std::min(1.0, dt / relaxTau);
				EmitUnderrunFadeAndSilence(outBytes, 0u, nframes, canRampS16);
				m_stats.reprimeSilenceFrames += nframes;
				AdvanceRollbackCushion(nframes);
				m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
				return nframes;
			}
		}

		// If PushBlock() overflowed while the consumer was paused (e.g. alt-tab / WASAPI
		// reconfigure), snap any remaining stale surplus down to effectiveTargetFrames on the
		// first consumer Pull(), folded seamlessly into the single scheduled Hann crossfade.
		if (m_trimAfterHardOverflow)
		{
			m_trimAfterHardOverflow = false;
			if (m_rollbackExtraMs == 0u && m_sizeFrames > p.effectiveTargetFrames)
			{
				const size_t dropFrames = m_sizeFrames - p.effectiveTargetFrames;
				DiscardOldestFrames(dropFrames);
				m_stats.droppedOldFrames += dropFrames;
				m_fracPhase = 0.0;
				m_hasPrevSample = false;
				if (m_hasOutput && !m_inUnderrun)
					m_pendingCrossfade = true;
			}
		}

		const size_t prePullFrames = m_sizeFrames;
		if (m_hasOutput || prePullFrames > 0u)
			UpdateAutoSlowPaceLocked(nframes, p.effectiveTargetFrames);
		const bool useResampler = canRampS16 && (m_skewEngaged || m_fracPhase != 0.0 || m_skewRate != 1.0 || IsSlowPaceActive());
		size_t produced = 0;

		if (m_sizeFrames > 0)
		{
			auto applyCrossfadeRange = [&](int16_t* dstS16, size_t count) noexcept {
				if (m_crossfadeRem == 0u || count == 0u)
					return;
				const size_t rampFrames = std::min<size_t>(count, m_crossfadeRem);
				const uint32_t total = std::max<uint32_t>(1u, m_crossfadeTotal);
				for (size_t f = 0; f < rampFrames; ++f)
				{
					const uint32_t done = (m_crossfadeTotal - m_crossfadeRem) + 1u;
					--m_crossfadeRem;
					const float alpha = HannSmoothstep(done, total);
					const float invAlpha = 1.0f - alpha;
					int16_t* framePtr = dstS16 + f * m_channels;
					for (uint32_t ch = 0; ch < m_channels; ++ch)
					{
						const float blended = static_cast<float>(m_crossfadeFrom[ch]) * invAlpha +
							static_cast<float>(framePtr[ch]) * alpha;
						framePtr[ch] = RoundClampS16(blended);
					}
				}
			};

			const bool seamInThisPull = canRampS16 &&
				m_discontinuityFramesAhead != kNoDiscontinuitySeam &&
				m_discontinuityFramesAhead < nframes &&
				m_discontinuityFramesAhead <= m_sizeFrames;

			if (seamInThisPull)
			{
				auto* outS16 = reinterpret_cast<int16_t*>(outBytes);
				const size_t preSeam = m_discontinuityFramesAhead;
				m_discontinuityFramesAhead = kNoDiscontinuitySeam;

				if (m_inUnderrun)
				{
					m_inUnderrun = false;
					m_underrunFadeRem = 0;
					m_pendingCrossfade = false;
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;
				}
				else if (m_pendingCrossfade)
				{
					m_pendingCrossfade = false;
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;
				}

				if (preSeam > 0u)
				{
					ReadFrames(outBytes, preSeam);
					applyCrossfadeRange(outS16, preSeam);
					const int16_t* seamPrev = outS16 + (preSeam - 1u) * m_channels;
					for (uint32_t ch = 0; ch < m_channels; ++ch)
					{
						m_lastOut[ch] = seamPrev[ch];
						m_prevSample[ch] = seamPrev[ch];
					}
					m_hasOutput = true;
					m_hasPrevSample = true;
					produced = preSeam;
				}

				// Crossfade triggers precisely at the post-rollback seam boundary.
				m_fracPhase = 0.0;
				m_hasPrevSample = false;
				if (m_hasOutput)
				{
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;
				}

				const size_t postReq = nframes - preSeam;
				if (postReq > 0u && m_sizeFrames > 0u)
				{
					uint8_t* postBytes = outBytes + preSeam * m_bytesPerFrame;
					int16_t* postS16 = outS16 + preSeam * m_channels;
					size_t postProduced = 0;
					if (!useResampler)
					{
						postProduced = std::min(m_sizeFrames, postReq);
						ReadFrames(postBytes, postProduced);
						if (postProduced > 0u)
						{
							const int16_t* rawLast = postS16 + (postProduced - 1u) * m_channels;
							for (uint32_t ch = 0; ch < m_channels; ++ch)
								m_prevSample[ch] = rawLast[ch];
							m_hasPrevSample = true;
						}
					}
					else
					{
						postProduced = RenderCubicS16(postS16, postReq);
						m_stats.resampledOutputFrames += postProduced;
					}
					if (postProduced > 0u)
					{
						applyCrossfadeRange(postS16, postProduced);
						const int16_t* lastFrame = postS16 + (postProduced - 1u) * m_channels;
						for (uint32_t ch = 0; ch < m_channels; ++ch)
							m_lastOut[ch] = lastFrame[ch];
						m_hasOutput = true;
						produced += postProduced;
					}
				}
			}
			else
			{
				const size_t ringBefore = m_sizeFrames;
				if (!useResampler)
				{
					produced = std::min(m_sizeFrames, nframes);
					ReadFrames(outBytes, produced);
					if (canRampS16 && produced > 0)
					{
						const auto* outS16 = reinterpret_cast<const int16_t*>(outBytes);
						const int16_t* rawLast = outS16 + (produced - 1u) * m_channels;
						for (uint32_t ch = 0; ch < m_channels; ++ch)
							m_prevSample[ch] = rawLast[ch];
						m_hasPrevSample = true;
					}
				}
				else
				{
					produced = RenderCubicS16(reinterpret_cast<int16_t*>(outBytes), nframes);
					m_stats.resampledOutputFrames += produced;
				}
				const size_t consumedFromRing = (ringBefore >= m_sizeFrames) ? (ringBefore - m_sizeFrames) : 0u;
				if (m_discontinuityFramesAhead != kNoDiscontinuitySeam)
				{
					if (consumedFromRing >= m_discontinuityFramesAhead)
					{
						m_discontinuityFramesAhead = kNoDiscontinuitySeam;
						m_fracPhase = 0.0;
						m_hasPrevSample = false;
						if (m_hasOutput && !m_inUnderrun)
							m_pendingCrossfade = true;
					}
					else
					{
						m_discontinuityFramesAhead -= consumedFromRing;
					}
				}

				if (canRampS16 && produced > 0)
				{
					auto* outS16 = reinterpret_cast<int16_t*>(outBytes);

					if (m_inUnderrun)
					{
						m_inUnderrun = false;
						m_underrunFadeRem = 0;
						m_pendingCrossfade = false;
						m_crossfadeFrom = m_lastOut;
						m_crossfadeTotal = fadeLen;
						m_crossfadeRem = fadeLen;
					}
					else if (m_pendingCrossfade)
					{
						m_pendingCrossfade = false;
						m_crossfadeFrom = m_lastOut;
						m_crossfadeTotal = fadeLen;
						m_crossfadeRem = fadeLen;
					}

					applyCrossfadeRange(outS16, produced);

					const int16_t* lastFrame = outS16 + (produced - 1u) * m_channels;
					for (uint32_t ch = 0; ch < m_channels; ++ch)
						m_lastOut[ch] = lastFrame[ch];
					m_hasOutput = true;
				}
			}
		}

		if (produced < nframes)
		{
			const size_t missing = nframes - produced;
			++m_stats.underrunEvents;
			++m_autoWindowUnderruns;
			m_stats.underrunFrames += missing;
			m_postPullAvgFrames = 0.0;
			m_sustainedSurplusFrames = 0;
			m_fracPhase = 0.0;
			m_hasPrevSample = false;

			// Freeze skew integral across starvation stalls so shader/CPU pauses never wind up pitch.
			m_skewWarmupFrames = 0u;
			const double dt = std::clamp(static_cast<double>(nframes) / static_cast<double>(m_sampleRate), 0.0, 0.1);
			const double baseRate = EffectiveSlowPaceBaseRate();
			const bool slowPace = (baseRate < kSlowPaceEngageThreshold);
			const double relaxRate = slowPace
				? std::clamp(baseRate + m_skewIntegral, kMinSlowPaceRate, 1.0 + kMaxRateShift)
				: std::clamp(1.0 + m_skewIntegral, 1.0 - kMaxRateShift, 1.0 + kMaxRateShift);
			const double relaxTau = slowPace ? kSlowPaceRateSmoothTauSec : kRateSmoothTauSec;
			m_skewRate += (relaxRate - m_skewRate) * std::min(1.0, dt / relaxTau);

			const size_t minSevereMissing = std::max<size_t>(1u, static_cast<size_t>(m_sampleRate) / 200u); // 5 ms (240 frames @ 48 kHz)
			if (canRampS16 && !m_inUnderrun)
			{
				m_inUnderrun = true;
				m_crossfadeRem = 0;
				m_pendingCrossfade = false;
				if (m_hasOutput)
				{
					m_underrunStart = m_lastOut;
					m_underrunFadeTotal = fadeLen;
					m_underrunFadeRem = fadeLen;
					if (m_consecutiveUnderruns < 16u)
						++m_consecutiveUnderruns;
					m_cleanPlaybackFrames = 0u;
					// Only enter multi-callback silence re-priming on severe (>= 5 ms and >= 50% missing)
					// or repeated starvation; tiny single-block/sub-5ms underruns fade cleanly without a 30-45 ms hole.
					const bool severeStarvation =
						(m_consecutiveUnderruns >= 2u) ||
						(missing >= minSevereMissing && ((produced == 0u) || (missing * 2u >= nframes)));
					if (severeStarvation)
					{
						m_repriming = true;
						m_reprimingAtomic.store(true, std::memory_order_release);
						++m_stats.reprimeEvents;
					}
				}
				else
				{
					m_underrunFadeTotal = 0;
					m_underrunFadeRem = 0;
				}
			}
			else if (canRampS16 && m_inUnderrun && !m_repriming && m_hasOutput)
			{
				if (m_consecutiveUnderruns < 16u)
					++m_consecutiveUnderruns;
				m_cleanPlaybackFrames = 0u;
				if (m_consecutiveUnderruns >= 2u)
				{
					m_repriming = true;
					m_reprimingAtomic.store(true, std::memory_order_release);
					++m_stats.reprimeEvents;
				}
			}
			else if (!canRampS16 && m_hasOutput && !m_repriming)
			{
				if (m_consecutiveUnderruns < 16u)
					++m_consecutiveUnderruns;
				m_cleanPlaybackFrames = 0u;
				const bool severeStarvation =
					(m_consecutiveUnderruns >= 2u) ||
					(missing >= minSevereMissing && ((produced == 0u) || (missing * 2u >= nframes)));
				if (severeStarvation)
				{
					m_repriming = true;
					m_reprimingAtomic.store(true, std::memory_order_release);
					++m_stats.reprimeEvents;
				}
			}

			EmitUnderrunFadeAndSilence(outBytes, produced, missing, canRampS16);
		}
		else
		{
			if (m_consecutiveUnderruns > 0u)
			{
				m_cleanPlaybackFrames += nframes;
				if (m_cleanPlaybackFrames >= m_sampleRate)
				{
					m_consecutiveUnderruns = 0u;
					m_cleanPlaybackFrames = 0u;
				}
			}
			const uint64_t warmupNeeded = static_cast<uint64_t>(m_sampleRate / 4u); // 250 ms post-start/underrun settle
			if (m_skewWarmupFrames < warmupNeeded)
				m_skewWarmupFrames += nframes;
			const double dt = std::clamp(static_cast<double>(nframes) / static_cast<double>(m_sampleRate), 0.0, 0.1);
			const double postLevel = static_cast<double>(m_sizeFrames);
			// For backends with an external hardware submission queue (XAudio2/XAudio27), Pull()
			// transfers nframes from m_ring into the hardware queue so total buffered audio is
			// prePullFrames + externalBufferedFrames rather than m_ring alone.
			const double midLevel = (externalBufferedFrames > 0u)
				? static_cast<double>(prePullFrames + externalBufferedFrames)
				: (0.5 * (static_cast<double>(prePullFrames) + postLevel));
			// Keep skew target anchored on effectiveTargetFrames (24 ms steady at delay=2) while
			// clamping safely below hardMax - 1.5 blocks during active rollback cushions.
			const size_t burstHeadroom = m_samplesPerBlock + (m_samplesPerBlock / 2u);
			const size_t skewTargetFrames = (p.hardMaxFrames > burstHeadroom)
				? std::min(p.effectiveTargetFrames, std::max<size_t>(m_samplesPerBlock, p.hardMaxFrames - burstHeadroom))
				: p.effectiveTargetFrames;
			const double target = static_cast<double>(skewTargetFrames);

			if (canRampS16)
				UpdateSkewController(midLevel, target, dt);

			// Bounded-latency soft-trim safety backstop ONLY if surplus persists while
			// the skew resampler is already saturated (> +0.5% runaway producer drift).
			if (!m_postPullAvgInit)
			{
				m_postPullAvgFrames = postLevel;
				m_postPullAvgInit = true;
			}
			else
			{
				const double tauFrames = std::max<double>(static_cast<double>(m_samplesPerBlock) * 2.0,
					static_cast<double>(m_sampleRate) * 0.20);
				const double alpha = std::min(1.0, static_cast<double>(nframes) / tauFrames);
				m_postPullAvgFrames += (postLevel - m_postPullAvgFrames) * alpha;
			}

			const bool resamplerSaturated = !canRampS16 || (m_skewRate >= 1.0 + kMaxRateShift * 0.85);
			if (m_postPullAvgFrames > static_cast<double>(p.softSurplusFrames) && resamplerSaturated)
			{
				m_sustainedSurplusFrames += nframes;
				const size_t holdFrames = std::max<size_t>(
					static_cast<size_t>(m_samplesPerBlock) * 4u,
					static_cast<size_t>(static_cast<double>(m_sampleRate) * kSoftTrimFallbackHoldSec));
				if (m_sustainedSurplusFrames >= holdFrames && m_sizeFrames > p.effectiveTargetFrames)
				{
					const size_t dropFrames = m_sizeFrames - p.effectiveTargetFrames;
					DiscardOldestFrames(dropFrames);
					m_postPullAvgFrames = static_cast<double>(m_sizeFrames);
					m_fillAvgFrames = static_cast<double>(m_sizeFrames);
					m_sustainedSurplusFrames = 0;
					m_fracPhase = 0.0;
					m_hasPrevSample = false;
					++m_stats.softTrims;
					m_stats.droppedOldFrames += dropFrames;
					if (m_hasOutput)
						m_pendingCrossfade = true;
				}
			}
			else
			{
				m_sustainedSurplusFrames = 0;
			}
		}

		AdvanceRollbackCushion(nframes);
		m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
		return nframes;
	}

private:
	static constexpr float kPiF = 3.14159265358979323846f;

	// C1-smooth raised-cosine (Hann) ramp from 0.0 at step=0 to 1.0 at step=total.
	static inline float HannSmoothstep(uint32_t step, uint32_t total) noexcept
	{
		if (total == 0u || step >= total)
			return 1.0f;
		if (step == 0u)
			return 0.0f;
		const float t = static_cast<float>(step) / static_cast<float>(total);
		return 0.5f * (1.0f - std::cos(kPiF * t));
	}

	static inline int16_t RoundClampS16(float v) noexcept
	{
		if (v >= 32767.0f)
			return 32767;
		if (v <= -32768.0f)
			return -32768;
		return static_cast<int16_t>(v >= 0.0f ? (v + 0.5f) : (v - 0.5f));
	}

	void EmitUnderrunFadeAndSilence(uint8_t* outBytes, size_t produced, size_t missing, bool canRampS16) noexcept
	{
		if (missing == 0u)
			return;
		if (canRampS16)
		{
			auto* outS16 = reinterpret_cast<int16_t*>(outBytes) + produced * m_channels;
			size_t filled = 0;
			if (m_underrunFadeRem > 0u)
			{
				const size_t rampFrames = std::min<size_t>(missing, m_underrunFadeRem);
				const uint32_t total = std::max<uint32_t>(1u, m_underrunFadeTotal);
				for (size_t f = 0; f < rampFrames; ++f)
				{
					--m_underrunFadeRem;
					const float gain = HannSmoothstep(m_underrunFadeRem, total);
					int16_t* framePtr = outS16 + f * m_channels;
					for (uint32_t ch = 0; ch < m_channels; ++ch)
					{
						const int16_t s = RoundClampS16(static_cast<float>(m_underrunStart[ch]) * gain);
						framePtr[ch] = s;
						m_lastOut[ch] = s;
					}
				}
				filled = rampFrames;
			}
			if (filled < missing)
			{
				std::memset(outS16 + filled * m_channels, 0, (missing - filled) * m_bytesPerFrame);
				m_lastOut.fill(0);
			}
		}
		else
		{
			std::memset(outBytes + produced * m_bytesPerFrame, 0, missing * m_bytesPerFrame);
		}
	}

	void UpdateSkewController(double midLevel, double target, double dt) noexcept
	{
		if (m_sampleRate == 0u || dt <= 0.0)
			return;

		const double baseRate = EffectiveSlowPaceBaseRate();
		const bool slowPace = (baseRate < kSlowPaceEngageThreshold);

		// Seed EMA from nominal target so transient startup pulls do not pitch-shift on Pull #1.
		const double fillTau = slowPace ? kSlowPaceFillAvgTauSec : kFillAvgTauSec;
		const double fillAlpha = std::min(1.0, dt / fillTau);
		if (!m_fillAvgInit)
		{
			if (slowPace)
				m_skewRate = baseRate;
			m_fillAvgFrames = target + (midLevel - target) * fillAlpha;
			m_fillAvgInit = true;
		}
		else
		{
			m_fillAvgFrames += (midLevel - m_fillAvgFrames) * fillAlpha;
		}

		const double errorSec = (m_fillAvgFrames - target) / static_cast<double>(m_sampleRate);

		if (slowPace)
		{
			m_skewEngaged = true;
			const double minRate = kMinSlowPaceRate;
			const double maxRate = 1.0 + kMaxRateShift;
			const double maxTrim = baseRate * kSlowPacePiTrim;
			const double loTrim = std::max(-maxTrim, minRate - baseRate);
			const double hiTrim = std::min(maxTrim, maxRate - baseRate);
			const double rawTrim = errorSec * kSlowPaceKp + m_skewIntegral;
			const bool pushingUpperSat = (rawTrim >= hiTrim && errorSec > 0.0);
			const bool pushingLowerSat = (rawTrim <= loTrim && errorSec < 0.0);
			if (!pushingUpperSat && !pushingLowerSat)
			{
				m_skewIntegral = std::clamp(
					m_skewIntegral + errorSec * dt * kSlowPaceKi,
					loTrim,
					hiTrim);
			}
			const double targetRate = std::clamp(
				baseRate + std::clamp(errorSec * kSlowPaceKp + m_skewIntegral, loTrim, hiTrim),
				minRate,
				maxRate);
			const double rateAlpha = std::min(1.0, dt / kSlowPaceRateSmoothTauSec);
			m_skewRate += (targetRate - m_skewRate) * rateAlpha;
			m_skewRate = std::clamp(m_skewRate, minRate, maxRate);
			return;
		}

		// Smoothly glide back from slow-pace into the normal +/-0.5% PI envelope when 60 FPS resumes.
		if (m_skewRate < 1.0 - kMaxRateShift - 1e-6)
		{
			m_skewEngaged = true;
			m_skewIntegral = std::clamp(m_skewIntegral, -kMaxSkewIntegral, kMaxSkewIntegral);
			const double targetRate = 1.0 + std::clamp(
				errorSec * kSkewKp + m_skewIntegral,
				-kMaxRateShift,
				kMaxRateShift);
			const double rateAlpha = std::min(1.0, dt / kSlowPaceRecoverTauSec);
			m_skewRate += (targetRate - m_skewRate) * rateAlpha;
			m_skewRate = std::clamp(m_skewRate, kMinSlowPaceRate, 1.0 + kMaxRateShift);
			return;
		}

		if (!m_skewEngaged)
		{
			const uint64_t warmupNeeded = static_cast<uint64_t>(m_sampleRate / 4u);
			const double engageDeadband = (m_rollbackExtraMs == 0u)
				? kMenuSkewEngageDeadbandSec
				: kSkewEngageDeadbandSec;
			if (m_rollbackExtraMs == 0u &&
			    (!m_primed || m_skewWarmupFrames < warmupNeeded || std::abs(errorSec) < engageDeadband))
			{
				m_skewRate = 1.0;
				m_skewIntegral = 0.0;
				m_fracPhase = 0.0;
				return;
			}
			m_skewEngaged = true;
		}

		// Anti-windup PI clock-skew update.
		const double rawShift = errorSec * kSkewKp + m_skewIntegral;
		const bool pushingUpperSat = (rawShift >= kMaxRateShift && errorSec > 0.0);
		const bool pushingLowerSat = (rawShift <= -kMaxRateShift && errorSec < 0.0);
		if (!pushingUpperSat && !pushingLowerSat)
		{
			m_skewIntegral = std::clamp(
				m_skewIntegral + errorSec * dt * kSkewKi,
				-kMaxSkewIntegral,
				kMaxSkewIntegral);
		}

		const double targetRate = 1.0 + std::clamp(
			errorSec * kSkewKp + m_skewIntegral,
			-kMaxRateShift,
			kMaxRateShift);
		const double rateAlpha = std::min(1.0, dt / kRateSmoothTauSec);
		m_skewRate += (targetRate - m_skewRate) * rateAlpha;
		m_skewRate = std::clamp(m_skewRate, 1.0 - kMaxRateShift, 1.0 + kMaxRateShift);

		// Return cleanly to bit-exact unity passthrough once drift and offset settle.
		if (m_rollbackExtraMs == 0u &&
			std::abs(errorSec) < kSkewDisengageDeadbandSec &&
			std::abs(m_skewRate - 1.0) < 2e-5 &&
			std::abs(m_skewIntegral) < 2e-5 &&
			m_fracPhase < 1e-4)
		{
			m_skewEngaged = false;
			m_skewRate = 1.0;
			m_skewIntegral = 0.0;
			m_fracPhase = 0.0;
		}
	}

	double EffectiveSlowPaceBaseRate() const noexcept
	{
		if (m_explicitSlowPaceRate < kSlowPaceEngageThreshold)
			return std::clamp(m_explicitSlowPaceRate, kMinSlowPaceRate, 1.0);
		if (m_autoSlowActive && m_autoPaceRatioEma < kSlowPaceEngageThreshold)
			return std::clamp(m_autoPaceRatioEma, kMinSlowPaceRate, 1.0);
		return 1.0;
	}

	bool IsRollbackActiveLocked() const noexcept
	{
		return m_rollbackExtraMs > 0u || m_rollbackActiveFloorMs > 0u || m_rollbackSuppressFrames > 0u;
	}

	void ResetAutoSlowPaceLocked() noexcept
	{
		m_autoSlowActive = false;
		m_autoSlowWindows = 0u;
		m_autoFreezeWindows = 0u;
		m_autoPaceRatioEma = 1.0;
		m_autoWindowPushedFrames = 0u;
		m_autoWindowPulledFrames = 0u;
		m_autoWindowPushBlocks = 0u;
		m_autoWindowUnderruns = 0u;
		m_autoWindowHadRollback = false;
	}

	void UpdateAutoSlowPaceLocked(size_t pulledFrames, size_t targetFrames) noexcept
	{
		if (m_sampleRate == 0u || pulledFrames == 0u)
			return;
		m_autoWindowPulledFrames += pulledFrames;
		const uint64_t windowFrames = std::max<uint64_t>(
			1ull, static_cast<uint64_t>(std::llround(static_cast<double>(m_sampleRate) * kAutoSlowWindowSec)));
		if (m_autoWindowPulledFrames < windowFrames)
			return;

		const double ratio = static_cast<double>(m_autoWindowPushedFrames) /
			static_cast<double>(m_autoWindowPulledFrames);
		const uint32_t blocks = m_autoWindowPushBlocks;
		const uint32_t underruns = m_autoWindowUnderruns;
		const bool hadRollback = m_autoWindowHadRollback || IsRollbackActiveLocked();
		m_autoWindowPushedFrames = 0u;
		m_autoWindowPulledFrames = 0u;
		m_autoWindowPushBlocks = 0u;
		m_autoWindowUnderruns = 0u;
		m_autoWindowHadRollback = false;

		// Skip auto-deficit tracking while an explicit peer_follow pace rate is already active.
		if (m_explicitSlowPaceRate < kSlowPaceEngageThreshold)
		{
			m_autoSlowActive = false;
			m_autoSlowWindows = 0u;
			m_autoFreezeWindows = 0u;
			m_autoPaceRatioEma = 1.0;
			return;
		}

		// Gate off aggressive [0.50, 0.975] auto slow-pace pitch-down during online rollback
		// matches, Replay/Live Spectate playback, or active rollback bursts (#318, #421, #430):
		// keep lag/stalls and playback FPS dips strictly inside the crisp +/-0.5% clock-skew
		// servo + crossfaded reprime envelope so audio never warps or pitches down. Confirmed
		// slow-PC online matches drive SetSlowPaceRate explicitly.
		if (m_onlineRollbackMode || hadRollback)
		{
			m_autoSlowWindows = 0u;
			m_autoFreezeWindows = 0u;
			if (m_autoSlowActive)
			{
				m_autoSlowActive = false;
				m_autoPaceRatioEma = 1.0;
				m_skewIntegral = std::clamp(m_skewIntegral, -kMaxSkewIntegral, kMaxSkewIntegral);
			}
			return;
		}

		const bool starving = m_autoSlowActive || (underruns > 0u) || (m_sizeFrames < targetFrames);
		if (starving && blocks >= kAutoSlowMinBlocksPerWindow && ratio >= kAutoSlowMinRatio && ratio <= kAutoSlowMaxRatio)
		{
			m_autoFreezeWindows = 0u;
			const double clampedRatio = std::clamp(ratio, kMinSlowPaceRate, kAutoSlowMaxRatio);
			if (m_autoSlowWindows == 0u && !m_autoSlowActive)
				m_autoPaceRatioEma = clampedRatio;
			else
				m_autoPaceRatioEma = m_autoPaceRatioEma * 0.5 + clampedRatio * 0.5;
			if (m_autoSlowWindows < 16u)
				++m_autoSlowWindows;
			if (!m_autoSlowActive && m_autoSlowWindows >= kAutoSlowRequiredWindows)
			{
				const bool wasSlow = IsSlowPaceActive();
				m_autoSlowActive = true;
				if (!wasSlow)
					m_skewIntegral = 0.0;
				m_skewEngaged = true;
			}
		}
		else if (ratio >= kAutoSlowReleaseRatio || !starving)
		{
			m_autoSlowWindows = 0u;
			m_autoFreezeWindows = 0u;
			if (m_autoSlowActive && ratio >= kAutoSlowReleaseRatio)
			{
				m_autoSlowActive = false;
				m_autoPaceRatioEma = 1.0;
				m_skewIntegral = std::clamp(m_skewIntegral, -kMaxSkewIntegral, kMaxSkewIntegral);
			}
		}
		else
		{
			// Complete producer freeze (< 45% or < 6 blocks in 300 ms, e.g. shader/menu stall):
			// never treat a freeze as steady slow-PC rate; release auto-slow if freeze persists.
			m_autoSlowWindows = 0u;
			if (m_autoSlowActive)
			{
				++m_autoFreezeWindows;
				if (m_autoFreezeWindows >= 2u)
				{
					m_autoSlowActive = false;
					m_autoPaceRatioEma = 1.0;
					m_autoFreezeWindows = 0u;
				}
			}
		}
	}

	void AdvanceRollbackCushion(size_t outputFrames) noexcept
	{
		if (outputFrames == 0u || m_sampleRate == 0u)
			return;

		if (m_rollbackSuppressFrames > 0u)
		{
			m_rollbackSuppressFrames = (outputFrames >= m_rollbackSuppressFrames)
				? 0u
				: (m_rollbackSuppressFrames - outputFrames);
		}

		if (m_rollbackFloorHoldFrames > 0u)
		{
			if (outputFrames >= m_rollbackFloorHoldFrames)
			{
				m_rollbackFloorHoldFrames = 0u;
				m_rollbackActiveFloorMs = 0u;
			}
			else
			{
				m_rollbackFloorHoldFrames -= outputFrames;
			}
		}

		if (m_rollbackExtraMs == 0u)
		{
			m_rollbackHoldFrames = 0u;
			m_rollbackDecayFrames = 0u;
			return;
		}

		if (m_rollbackHoldFrames > 0u)
		{
			if (outputFrames >= m_rollbackHoldFrames)
			{
				const uint64_t rem = static_cast<uint64_t>(outputFrames) - m_rollbackHoldFrames;
				m_rollbackHoldFrames = 0u;
				m_rollbackDecayFrames += rem;
			}
			else
			{
				m_rollbackHoldFrames -= outputFrames;
				return;
			}
		}
		else
		{
			m_rollbackDecayFrames += outputFrames;
		}

		const uint64_t stepFrames = std::max<uint64_t>(
			1ull, (static_cast<uint64_t>(m_sampleRate) * kRollbackDecayStepMs) / 1000ull);
		const uint32_t floorMs = m_rollbackActiveFloorMs;
		uint32_t newExtra = m_rollbackExtraMs;
		while (m_rollbackDecayFrames >= stepFrames && newExtra > floorMs)
		{
			m_rollbackDecayFrames -= stepFrames;
			--newExtra;
		}
		if (newExtra <= floorMs)
			m_rollbackDecayFrames = 0u;
		if (newExtra != m_rollbackExtraMs)
		{
			m_rollbackExtraMs = newExtra;
			m_rollbackExtraMsAtomic.store(newExtra, std::memory_order_release);
		}
	}

	size_t RenderCubicS16(int16_t* outS16, size_t nframes) noexcept
	{
		const int16_t* ringS16 = reinterpret_cast<const int16_t*>(m_storage.data());
		const size_t cap = m_capacityFrames;
		const uint32_t chCount = m_channels;
		const double step = m_skewRate;

		size_t produced = 0;
		for (size_t f = 0; f < nframes; ++f)
		{
			if (m_sizeFrames == 0u)
				break;

			const size_t idx1 = m_readFrame;
			const int16_t* p1 = ringS16 + idx1 * chCount;
			if (!m_hasPrevSample)
			{
				for (uint32_t ch = 0; ch < chCount; ++ch)
					m_prevSample[ch] = p1[ch];
				m_hasPrevSample = true;
			}

			size_t idx2 = idx1;
			if (m_sizeFrames >= 2u)
			{
				idx2 = idx1 + 1u;
				if (idx2 == cap)
					idx2 = 0u;
			}
			size_t idx3 = idx2;
			if (m_sizeFrames >= 3u)
			{
				idx3 = idx2 + 1u;
				if (idx3 == cap)
					idx3 = 0u;
			}

			const int16_t* p2 = ringS16 + idx2 * chCount;
			const int16_t* p3 = ringS16 + idx3 * chCount;

			const float t = static_cast<float>(m_fracPhase);
			const float t2 = t * t;
			const float t3 = t2 * t;
			const float w0 = -0.5f * t + t2 - 0.5f * t3;
			const float w1 = 1.0f - 2.5f * t2 + 1.5f * t3;
			const float w2 = 0.5f * t + 2.0f * t2 - 1.5f * t3;
			const float w3 = -0.5f * t2 + 0.5f * t3;

			int16_t* dst = outS16 + f * chCount;
			if (chCount == 2u)
			{
				const float v0 = w0 * static_cast<float>(m_prevSample[0]) + w1 * static_cast<float>(p1[0]) +
					w2 * static_cast<float>(p2[0]) + w3 * static_cast<float>(p3[0]);
				const float v1 = w0 * static_cast<float>(m_prevSample[1]) + w1 * static_cast<float>(p1[1]) +
					w2 * static_cast<float>(p2[1]) + w3 * static_cast<float>(p3[1]);
				dst[0] = RoundClampS16(v0);
				dst[1] = RoundClampS16(v1);
			}
			else
			{
				for (uint32_t ch = 0; ch < chCount; ++ch)
				{
					const float v = w0 * static_cast<float>(m_prevSample[ch]) + w1 * static_cast<float>(p1[ch]) +
						w2 * static_cast<float>(p2[ch]) + w3 * static_cast<float>(p3[ch]);
					dst[ch] = RoundClampS16(v);
				}
			}

			++produced;
			m_fracPhase += step;
			while (m_fracPhase >= 1.0)
			{
				m_fracPhase -= 1.0;
				const int16_t* consumed = ringS16 + m_readFrame * chCount;
				for (uint32_t ch = 0; ch < chCount; ++ch)
					m_prevSample[ch] = consumed[ch];
				m_hasPrevSample = true;
				++m_readFrame;
				if (m_readFrame == cap)
					m_readFrame = 0u;
				--m_sizeFrames;
				if (m_sizeFrames == 0u)
				{
					m_fracPhase = 0.0;
					break;
				}
			}
		}

		return produced;
	}

	void DiscardOldestFrames(size_t count) noexcept
	{
		const size_t n = std::min(count, m_sizeFrames);
		m_readFrame = (m_readFrame + n) % m_capacityFrames;
		m_sizeFrames -= n;
		if (m_discontinuityFramesAhead != kNoDiscontinuitySeam)
		{
			if (n >= m_discontinuityFramesAhead)
			{
				m_discontinuityFramesAhead = kNoDiscontinuitySeam;
				if (m_hasOutput && !m_inUnderrun)
					m_pendingCrossfade = true;
			}
			else
			{
				m_discontinuityFramesAhead -= n;
			}
		}
	}

	void WriteFrames(const uint8_t* src, size_t count) noexcept
	{
		const size_t first = std::min(count, m_capacityFrames - m_writeFrame);
		std::memcpy(m_storage.data() + m_writeFrame * m_bytesPerFrame, src, first * m_bytesPerFrame);
		if (count > first)
		{
			const size_t second = count - first;
			std::memcpy(m_storage.data(), src + first * m_bytesPerFrame, second * m_bytesPerFrame);
		}
		m_writeFrame = (m_writeFrame + count) % m_capacityFrames;
		m_sizeFrames += count;
	}

	void ReadFrames(uint8_t* dst, size_t count) noexcept
	{
		const size_t first = std::min(count, m_capacityFrames - m_readFrame);
		std::memcpy(dst, m_storage.data() + m_readFrame * m_bytesPerFrame, first * m_bytesPerFrame);
		if (count > first)
		{
			const size_t second = count - first;
			std::memcpy(dst + first * m_bytesPerFrame, m_storage.data(), second * m_bytesPerFrame);
		}
		m_readFrame = (m_readFrame + count) % m_capacityFrames;
		m_sizeFrames -= count;
	}

	size_t ComputeTypicalPullLocked() const noexcept
	{
		size_t nonZeroCount = 0u;
		size_t max1 = 0u;
		size_t max2 = 0u;
		for (size_t v : m_recentPulls)
		{
			if (v == 0u)
				continue;
			++nonZeroCount;
			if (v >= max1)
			{
				max2 = max1;
				max1 = v;
			}
			else if (v > max2)
			{
				max2 = v;
			}
		}
		if (nonZeroCount == 0u)
			return 0u;
		// Use the 2nd-largest sample once >= 4 callbacks exist so a single 2x WASAPI OS
		// wakeup spike never whipsaws policy while real 20-21.3 ms devices adapt immediately.
		return (nonZeroCount >= 4u && max2 > 0u) ? max2 : max1;
	}

	uint32_t m_sampleRate = 48000;
	uint32_t m_channels = 2;
	uint32_t m_samplesPerBlock = 576;
	uint32_t m_bitsPerSample = 16;
	uint32_t m_bytesPerSample = 2;
	uint32_t m_bytesPerFrame = 4;
	uint32_t m_capacityBlocks = 24;
	size_t m_capacityFrames = 0;
	std::vector<uint8_t> m_storage;

	size_t m_readFrame = 0;
	size_t m_writeFrame = 0;
	size_t m_sizeFrames = 0;
	std::atomic<size_t> m_bufferedFramesAtomic{0};

	std::array<size_t, kPullWindowSize> m_recentPulls{};
	size_t m_pullWindowIdx = 0;
	std::atomic<size_t> m_typicalPullAtomic{0};
	double m_postPullAvgFrames = 0.0;
	bool m_postPullAvgInit = false;
	size_t m_sustainedSurplusFrames = 0;

	// 4-tap Catmull-Rom PI clock-skew controller state.
	double m_skewRate = 1.0;
	double m_skewIntegral = 0.0;
	double m_fracPhase = 0.0;
	bool m_skewEngaged = false;
	double m_fillAvgFrames = 0.0;
	bool m_fillAvgInit = false;
	bool m_hasPrevSample = false;
	std::array<int16_t, kMaxChannels> m_prevSample{};

	// Slow-pace audio rate-matching state (explicit peer_follow hint + auto sustained-deficit).
	double m_explicitSlowPaceRate = 1.0;
	bool m_onlineRollbackMode = false;
	bool m_autoSlowActive = false;
	uint32_t m_autoSlowWindows = 0u;
	uint32_t m_autoFreezeWindows = 0u;
	double m_autoPaceRatioEma = 1.0;
	uint64_t m_autoWindowPushedFrames = 0u;
	uint64_t m_autoWindowPulledFrames = 0u;
	uint32_t m_autoWindowPushBlocks = 0u;
	uint32_t m_autoWindowUnderruns = 0u;
	bool m_autoWindowHadRollback = false;

	void ArmTemporaryCushion(uint32_t extraMs, uint32_t suppressMs) noexcept
	{
		if (m_sampleRate == 0u)
			return;
		const uint32_t clampedExtra = std::min<uint32_t>(kMaxRollbackExtraMs, extraMs);
		if (clampedExtra == 0u)
			return;
		const uint64_t suppressNeeded = (static_cast<uint64_t>(m_sampleRate) * suppressMs) / 1000ull;
		if (suppressNeeded > m_rollbackSuppressFrames)
			m_rollbackSuppressFrames = suppressNeeded;
		if (clampedExtra > m_rollbackExtraMs)
			m_rollbackExtraMs = clampedExtra;
		m_rollbackHoldFrames = (static_cast<uint64_t>(m_sampleRate) * kRollbackHoldMs) / 1000ull;
		m_rollbackDecayFrames = 0u;
		m_rollbackExtraMsAtomic.store(m_rollbackExtraMs, std::memory_order_release);
	}

	// Temporary rollback burst cushion state.
	uint32_t m_rollbackExtraMs = 0u;
	uint32_t m_rollbackActiveFloorMs = 0u;
	uint64_t m_rollbackSuppressFrames = 0u;
	uint64_t m_rollbackHoldFrames = 0u;
	uint64_t m_rollbackFloorHoldFrames = 0u;
	uint64_t m_rollbackDecayFrames = 0u;
	std::atomic<uint32_t> m_rollbackExtraMsAtomic{0u};
	uint32_t m_consecutiveUnderruns = 0u;
	uint64_t m_cleanPlaybackFrames = 0u;
	uint64_t m_skewWarmupFrames = 0u;

	static constexpr size_t kNoDiscontinuitySeam = ~static_cast<size_t>(0u);
	bool m_hasOutput = false;
	bool m_inUnderrun = false;
	bool m_repriming = false;
	std::atomic<bool> m_reprimingAtomic{false};
	bool m_primed = false;
	std::atomic<bool> m_primedAtomic{false};
	bool m_pendingCrossfade = false;
	size_t m_discontinuityFramesAhead = kNoDiscontinuitySeam;
	bool m_trimAfterHardOverflow = false;
	uint32_t m_crossfadeTotal = 0;
	uint32_t m_crossfadeRem = 0;
	uint32_t m_underrunFadeTotal = 0;
	uint32_t m_underrunFadeRem = 0;
	std::array<int16_t, kMaxChannels> m_lastOut{};
	std::array<int16_t, kMaxChannels> m_crossfadeFrom{};
	std::array<int16_t, kMaxChannels> m_underrunStart{};

	Stats m_stats{};
};
