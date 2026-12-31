#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>

namespace Rollback
{
	struct MatchPerfTelemetry
	{
		uint32_t simSamples = 0u;
		uint32_t simP50Us = 0u;
		uint32_t simP95Us = 0u;
		uint32_t simP99Us = 0u;
		uint32_t resimBurstCount = 0u;
		uint32_t resimMaxUs = 0u;

		uint32_t wallSamples = 0u;
		double frameP50Ms = 0.0;
		double frameP95Ms = 0.0;
		double frameP99Ms = 0.0;
		double frameMaxMs = 0.0;
		uint32_t hitches20ms = 0u;
		uint32_t hitches33ms = 0u;

		uint64_t liveSimFrames = 0ull;
		uint64_t liveSwapsPresented = 0ull;
		uint64_t liveSwapsAborted = 0ull;
		uint64_t presentHoldNegElapsed = 0ull;
		uint32_t presentIntervalSamples = 0u;
		double presentP50Ms = 0.0;
		double presentP95Ms = 0.0;
		double presentP99Ms = 0.0;

		bool core2Enabled = false;
	};

	inline double PerfUsToTenthsMs(uint32_t us) noexcept
	{
		return std::round(static_cast<double>(us) / 100.0) / 10.0;
	}

	// Zero-heap-allocation fixed-capacity log-linear microsecond histogram (~4 KiB).
	// Resolution bands:
	//   [0, 20,000 us)        :   50 us step (400 buckets, <= 0.025 ms half-bucket error)
	//   [20,000, 60,000 us)   :  200 us step (200 buckets, <= 0.100 ms half-bucket error)
	//   [60,000, 260,000 us)  : 1000 us step (200 buckets, <= 0.500 ms half-bucket error)
	//   [260,000, 2,260,000)  : 10000 us step (200 buckets)
	//   >= 2,260,000 us       : overflow bucket (index 1000), exact maxUs tracked separately.
	class FixedUsHistogram
	{
	public:
		static constexpr size_t kBand0Buckets = 400u;
		static constexpr size_t kBand1Buckets = 200u;
		static constexpr size_t kBand2Buckets = 200u;
		static constexpr size_t kBand3Buckets = 200u;
		static constexpr size_t kOverflowBucket = kBand0Buckets + kBand1Buckets + kBand2Buckets + kBand3Buckets;
		static constexpr size_t kTotalBuckets = kOverflowBucket + 1u;

		static constexpr uint32_t kBand0EndUs = 20'000u;
		static constexpr uint32_t kBand1EndUs = 60'000u;
		static constexpr uint32_t kBand2EndUs = 260'000u;
		static constexpr uint32_t kBand3EndUs = 2'260'000u;
		static constexpr uint32_t kMaxRecordedUs = 60'000'000u;

		void Reset() noexcept
		{
			m_buckets.fill(0u);
			m_count = 0u;
			m_minUs = std::numeric_limits<uint32_t>::max();
			m_maxUs = 0u;
		}

		void Record(uint64_t rawUs) noexcept
		{
			const uint32_t us = static_cast<uint32_t>(
				std::min<uint64_t>(rawUs, static_cast<uint64_t>(kMaxRecordedUs)));
			const size_t idx = BucketIndex(us);
			if (m_buckets[idx] < std::numeric_limits<uint32_t>::max())
				++m_buckets[idx];
			if (m_count < std::numeric_limits<uint32_t>::max())
				++m_count;
			if (us < m_minUs)
				m_minUs = us;
			if (us > m_maxUs)
				m_maxUs = us;
		}

		uint32_t Count() const noexcept { return m_count; }
		uint32_t MinUs() const noexcept { return (m_count > 0u) ? m_minUs : 0u; }
		uint32_t MaxUs() const noexcept { return (m_count > 0u) ? m_maxUs : 0u; }

		uint32_t PercentileUs(double q) const noexcept
		{
			if (m_count == 0u)
				return 0u;
			if (q <= 0.0)
				return m_minUs;
			if (q >= 1.0)
				return m_maxUs;

			uint64_t targetRank = static_cast<uint64_t>(
				std::ceil(q * static_cast<double>(m_count)));
			if (targetRank < 1u)
				targetRank = 1u;
			if (targetRank > m_count)
				targetRank = m_count;

			uint64_t cumulative = 0u;
			for (size_t i = 0u; i < kTotalBuckets; ++i)
			{
				const uint32_t c = m_buckets[i];
				if (c == 0u)
					continue;
				cumulative += c;
				if (cumulative >= targetRank)
				{
					if (i >= kOverflowBucket)
						return m_maxUs;
					const uint32_t mid = BucketMidpointUs(i);
					return std::clamp(mid, m_minUs, m_maxUs);
				}
			}
			return m_maxUs;
		}

		static constexpr size_t BucketIndex(uint32_t us) noexcept
		{
			if (us < kBand0EndUs)
				return static_cast<size_t>(us / 50u);
			if (us < kBand1EndUs)
				return kBand0Buckets + static_cast<size_t>((us - kBand0EndUs) / 200u);
			if (us < kBand2EndUs)
				return kBand0Buckets + kBand1Buckets + static_cast<size_t>((us - kBand1EndUs) / 1'000u);
			if (us < kBand3EndUs)
				return kBand0Buckets + kBand1Buckets + kBand2Buckets + static_cast<size_t>((us - kBand2EndUs) / 10'000u);
			return kOverflowBucket;
		}

		static constexpr uint32_t BucketMidpointUs(size_t idx) noexcept
		{
			if (idx < kBand0Buckets)
				return static_cast<uint32_t>(idx * 50u + 25u);
			if (idx < kBand0Buckets + kBand1Buckets)
				return kBand0EndUs + static_cast<uint32_t>((idx - kBand0Buckets) * 200u + 100u);
			if (idx < kBand0Buckets + kBand1Buckets + kBand2Buckets)
				return kBand1EndUs + static_cast<uint32_t>((idx - (kBand0Buckets + kBand1Buckets)) * 1'000u + 500u);
			if (idx < kOverflowBucket)
				return kBand2EndUs + static_cast<uint32_t>((idx - (kBand0Buckets + kBand1Buckets + kBand2Buckets)) * 10'000u + 5'000u);
			return kBand3EndUs;
		}

	private:
		std::array<uint32_t, kTotalBuckets> m_buckets{};
		uint32_t m_count = 0u;
		uint32_t m_minUs = std::numeric_limits<uint32_t>::max();
		uint32_t m_maxUs = 0u;
	};

	// Bounded per-match CPU-sim, rollback-resim, and wall-frame hitch accumulator.
	// Strictly zero heap allocations after construction; safe on the single rollback scheduler thread.
	class MatchPerfAccumulator
	{
	public:
		static constexpr uint64_t kHitch20msThresholdUs = 20'000ull;
		static constexpr uint64_t kHitch33msThresholdUs = 33'333ull;
		static constexpr uint64_t kMaxRecordedUs = FixedUsHistogram::kMaxRecordedUs;

		void Reset() noexcept
		{
			m_simHist.Reset();
			m_wallHist.Reset();
			m_resimBurstCount = 0u;
			m_resimMaxUs = 0u;
			m_hitches20ms = 0u;
			m_hitches33ms = 0u;
			m_armed = false;
			m_speculativePaused = false;
			m_core2Enabled = false;
			m_guestStartNs = 0ull;
			m_lastPresentedWallNs = 0ull;
			m_resimBurstActive = false;
			m_resimBurstAccumNs = 0ull;
		}

		void ArmForMatch(bool core2Enabled) noexcept
		{
			Reset();
			m_armed = true;
			m_core2Enabled = core2Enabled;
		}

		bool IsArmed() const noexcept { return m_armed; }
		bool IsSpeculativePaused() const noexcept { return m_speculativePaused; }
		bool IsRecordingActive() const noexcept { return m_armed && !m_speculativePaused; }

		// Non-destructive pause/resume for unconfirmed speculative Results entry.
		// Preserves m_armed and all accumulated combat samples so a rollback past a
		// speculative KO cleanly resumes recording for the remainder of the match.
		void SetSpeculativePaused(bool paused) noexcept
		{
			if (!m_armed)
			{
				m_speculativePaused = false;
				return;
			}
			m_speculativePaused = paused;
			CancelPendingFrameAndBurst();
			m_lastPresentedWallNs = 0ull;
		}

		void MarkGuestFrameStart(uint64_t nowNs) noexcept
		{
			if (!m_armed || m_speculativePaused)
				return;
			m_guestStartNs = nowNs;
		}

		void RecordRollbackRestore(uint64_t restoreNs) noexcept
		{
			if (!m_armed || m_speculativePaused)
				return;
			m_resimBurstActive = true;
			m_resimBurstAccumNs += restoreNs;
		}

		void RecordSimSampleUs(uint64_t simUs) noexcept
		{
			if (!m_armed || m_speculativePaused)
				return;
			m_simHist.Record(simUs);
		}

		void RecordWallSampleUs(uint64_t wallUs) noexcept
		{
			if (!m_armed || m_speculativePaused)
				return;
			m_wallHist.Record(wallUs);
			if (wallUs > kHitch20msThresholdUs)
				++m_hitches20ms;
			if (wallUs > kHitch33msThresholdUs)
				++m_hitches33ms;
		}

		void RecordResimBurstUs(uint64_t burstUs) noexcept
		{
			if (!m_armed || m_speculativePaused)
				return;
			const uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(burstUs, kMaxRecordedUs));
			++m_resimBurstCount;
			if (clamped > m_resimMaxUs)
				m_resimMaxUs = clamped;
		}

		void CancelPendingFrameAndBurst() noexcept
		{
			m_guestStartNs = 0ull;
			m_resimBurstActive = false;
			m_resimBurstAccumNs = 0ull;
		}

		// Disarms recording once confirmed Victory Results begin while preserving the finalized combat snapshot.
		void Freeze() noexcept
		{
			if (!m_armed)
				return;
			CancelPendingFrameAndBurst();
			m_speculativePaused = false;
			m_armed = false;
		}

		// Records a completed live or resimulated online gameplay frame.
		// - `boundaryEnterNs`: monotonic timestamp right at HandleBoundary entry (before GPU/pacing/net wait).
		// - `cowSaveNs`: CoW CaptureSnapshot duration for this frame (0 if no CoW capture ran).
		// - `wasResimFrame`: true if the frame that just finished ran with g_resimulating == true.
		// - `burstContinuing`: true if more ops remain in the active rollback burst (g_netOpCursor + 1 < g_netOps.size()).
		// - `presentedWallNs`: monotonic timestamp after GPU sync completes on a presented (!wasResimFrame) frame.
		void OnNetFrameCompleted(uint64_t boundaryEnterNs,
		                         uint64_t cowSaveNs,
		                         bool wasResimFrame,
		                         bool burstContinuing,
		                         uint64_t presentedWallNs) noexcept
		{
			if (!m_armed || m_speculativePaused)
				return;

			const bool hadGuestStart = (m_guestStartNs != 0ull && boundaryEnterNs >= m_guestStartNs);
			const uint64_t guestExecNs = hadGuestStart ? (boundaryEnterNs - m_guestStartNs) : 0ull;
			m_guestStartNs = 0ull;

			const uint64_t frameCpuNs = guestExecNs + cowSaveNs;
			if (m_resimBurstActive || wasResimFrame)
			{
				m_resimBurstActive = true;
				m_resimBurstAccumNs += frameCpuNs;
				if (!burstContinuing)
				{
					RecordResimBurstUs(m_resimBurstAccumNs / 1000ull);
					m_resimBurstActive = false;
					m_resimBurstAccumNs = 0ull;
				}
			}
			else if (hadGuestStart)
			{
				RecordSimSampleUs(frameCpuNs / 1000ull);
			}

			if (!wasResimFrame && presentedWallNs != 0ull)
			{
				if (m_lastPresentedWallNs != 0ull && presentedWallNs >= m_lastPresentedWallNs)
				{
					const uint64_t wallUs = (presentedWallNs - m_lastPresentedWallNs) / 1000ull;
					RecordWallSampleUs(wallUs);
				}
				m_lastPresentedWallNs = presentedWallNs;
			}
		}

		MatchPerfTelemetry Snapshot() const noexcept
		{
			MatchPerfTelemetry out{};
			out.simSamples = m_simHist.Count();
			if (out.simSamples > 0u)
			{
				out.simP50Us = m_simHist.PercentileUs(0.50);
				out.simP95Us = m_simHist.PercentileUs(0.95);
				out.simP99Us = m_simHist.PercentileUs(0.99);
			}
			out.resimBurstCount = m_resimBurstCount;
			out.resimMaxUs = m_resimMaxUs;

			out.wallSamples = m_wallHist.Count();
			if (out.wallSamples > 0u)
			{
				out.frameP50Ms = PerfUsToTenthsMs(m_wallHist.PercentileUs(0.50));
				out.frameP95Ms = PerfUsToTenthsMs(m_wallHist.PercentileUs(0.95));
				out.frameP99Ms = PerfUsToTenthsMs(m_wallHist.PercentileUs(0.99));
				out.frameMaxMs = PerfUsToTenthsMs(m_wallHist.MaxUs());
			}
			out.hitches20ms = m_hitches20ms;
			out.hitches33ms = m_hitches33ms;
			out.core2Enabled = m_core2Enabled;
			return out;
		}

	private:
		FixedUsHistogram m_simHist{};
		FixedUsHistogram m_wallHist{};
		uint32_t m_resimBurstCount = 0u;
		uint32_t m_resimMaxUs = 0u;
		uint32_t m_hitches20ms = 0u;
		uint32_t m_hitches33ms = 0u;
		bool m_armed = false;
		bool m_speculativePaused = false;
		bool m_core2Enabled = false;
		uint64_t m_guestStartNs = 0ull;
		uint64_t m_lastPresentedWallNs = 0ull;
		bool m_resimBurstActive = false;
		uint64_t m_resimBurstAccumNs = 0ull;
	};

	// Presented-frame survival & swap-cadence telemetry snapshot for live online rollback
	// (catches off-thread Latte scanbuffer aborts, PresentHold negative-elapsed clock races,
	// and alternating/dropped swapchain presentation cadence that simulation-only wall timers miss).
	struct LivePresentTelemetrySnapshot
	{
		uint64_t liveSimFrames = 0ull;
		uint64_t liveSwapsPublished = 0ull;
		uint64_t liveSwapsPresented = 0ull;
		uint64_t liveSwapsAborted = 0ull;
		uint64_t presentHoldNegElapsed = 0ull;
		uint32_t presentIntervalSamples = 0u;
		double presentIntervalP50Ms = 0.0;
		double presentIntervalP95Ms = 0.0;
		double presentIntervalP99Ms = 0.0;
		double presentIntervalMaxMs = 0.0;
	};

	// Zero-heap-allocation, thread-safe live presenter survival & cadence tracker.
	// PPCThread / LatteThread counters use lock-free atomics; vkPresentThread takes a tiny
	// uncontended mutex once per presented frame (~60 Hz) to update the interval histogram.
	class LivePresentTelemetryTracker
	{
	public:
		void Reset() noexcept
		{
			m_liveSimFrames.store(0ull, std::memory_order_relaxed);
			m_liveSwapsPublished.store(0ull, std::memory_order_relaxed);
			m_liveSwapsAborted.store(0ull, std::memory_order_relaxed);
			m_presentHoldNegElapsed.store(0ull, std::memory_order_relaxed);
			std::lock_guard<std::mutex> lk(m_presentMtx);
			m_liveSwapsPresented = 0ull;
			m_lastPresentWallNs = 0LL;
			m_presentIntervalHist.Reset();
		}

		void RecordLiveSimFrame() noexcept
		{
			m_liveSimFrames.fetch_add(1ull, std::memory_order_relaxed);
		}

		void RecordLiveSwapPublished() noexcept
		{
			m_liveSwapsPublished.fetch_add(1ull, std::memory_order_relaxed);
		}

		void RecordLiveSwapAborted() noexcept
		{
			m_liveSwapsAborted.fetch_add(1ull, std::memory_order_relaxed);
		}

		void RecordPresentHoldNegElapsed() noexcept
		{
			m_presentHoldNegElapsed.fetch_add(1ull, std::memory_order_relaxed);
		}

		void RecordLiveSwapPresented(int64_t presentWallNs) noexcept
		{
			std::lock_guard<std::mutex> lk(m_presentMtx);
			++m_liveSwapsPresented;
			if (presentWallNs > 0LL)
			{
				if (m_lastPresentWallNs > 0LL && presentWallNs >= m_lastPresentWallNs)
				{
					const uint64_t intervalUs = static_cast<uint64_t>(presentWallNs - m_lastPresentWallNs) / 1000ull;
					m_presentIntervalHist.Record(intervalUs);
				}
				m_lastPresentWallNs = presentWallNs;
			}
		}

		LivePresentTelemetrySnapshot Snapshot() const noexcept
		{
			LivePresentTelemetrySnapshot out{};
			out.liveSimFrames = m_liveSimFrames.load(std::memory_order_relaxed);
			out.liveSwapsPublished = m_liveSwapsPublished.load(std::memory_order_relaxed);
			out.liveSwapsAborted = m_liveSwapsAborted.load(std::memory_order_relaxed);
			out.presentHoldNegElapsed = m_presentHoldNegElapsed.load(std::memory_order_relaxed);
			std::lock_guard<std::mutex> lk(m_presentMtx);
			out.liveSwapsPresented = m_liveSwapsPresented;
			out.presentIntervalSamples = m_presentIntervalHist.Count();
			if (out.presentIntervalSamples > 0u)
			{
				out.presentIntervalP50Ms = PerfUsToTenthsMs(m_presentIntervalHist.PercentileUs(0.50));
				out.presentIntervalP95Ms = PerfUsToTenthsMs(m_presentIntervalHist.PercentileUs(0.95));
				out.presentIntervalP99Ms = PerfUsToTenthsMs(m_presentIntervalHist.PercentileUs(0.99));
				out.presentIntervalMaxMs = PerfUsToTenthsMs(m_presentIntervalHist.MaxUs());
			}
			return out;
		}

	private:
		std::atomic<uint64_t> m_liveSimFrames{ 0ull };
		std::atomic<uint64_t> m_liveSwapsPublished{ 0ull };
		std::atomic<uint64_t> m_liveSwapsAborted{ 0ull };
		std::atomic<uint64_t> m_presentHoldNegElapsed{ 0ull };
		mutable std::mutex m_presentMtx;
		uint64_t m_liveSwapsPresented = 0ull;
		int64_t m_lastPresentWallNs = 0LL;
		FixedUsHistogram m_presentIntervalHist{};
	};
} // namespace Rollback
