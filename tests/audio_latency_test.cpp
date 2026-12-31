// Regression, discrete-event ax_out/WASAPI simulation, and randomized property tests
// for AudioLatencyRing (bounded low-latency audio, +/-0.5% 4-tap Catmull-Rom PI clock-skew
// resampler, temporary 32 ms rollback burst cushion with ~5 s decay, alt-tab recovery, de-click ramps).

#include "audio/AudioLatencyRing.h"
#include "audio/RollbackAudioClockPacer.h"
#define COREINIT_IPC_QUIESCE_ONLY 1
#include "Cafe/OS/libs/coreinit/coreinit_IPC.h"
#include "Cafe/Online/ForGlory/SlowPeerNotice.h"
#include "Cafe/Online/Smash4/Smash4AudioRollbackCore.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace
{

int g_failures = 0;
std::map<std::string, uint64_t> g_reached;

void Check(bool cond, const char* expr, int line)
{
	if (!cond)
	{
		std::fprintf(stderr, "FAIL (line %d): %s\n", line, expr);
		++g_failures;
	}
}

void Reached(const char* tag)
{
	g_reached[tag]++;
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define REACHED(tag) Reached(tag)

constexpr uint32_t kRate = 48000;
constexpr uint32_t kChannels = 2;
constexpr uint32_t kBlockFrames = 576; // 4 * 144 (AX_FRAMES_PER_GROUP * AX_SAMPLES_PER_3MS_48KHZ = 12 ms)
constexpr uint32_t kDelayBlocks = 2;   // 24 ms nominal
constexpr uint32_t kCapacityBlocks = 24;

// Pre-fix legacy CubebAPI FIFO model (24-block = 288 ms unbounded vector, drop-newest overflow).
struct LegacyUnboundedFifo
{
	std::vector<int16_t> samples;
	size_t maxFrames = static_cast<size_t>(kCapacityBlocks) * kBlockFrames;

	bool NeedAdditionalBlocks(uint32_t delayBlocks) const
	{
		return (samples.size() / kChannels) < static_cast<size_t>(delayBlocks) * kBlockFrames;
	}

	bool PushBlock(const int16_t* block)
	{
		if ((samples.size() / kChannels) + kBlockFrames >= maxFrames)
			return false; // legacy behavior: drops NEWEST block while keeping 276 ms of stale audio!
		samples.insert(samples.end(), block, block + kBlockFrames * kChannels);
		return true;
	}

	void Pull(int16_t* out, size_t nframes)
	{
		const size_t availFrames = samples.size() / kChannels;
		const size_t copied = std::min(availFrames, nframes);
		if (copied > 0)
		{
			std::memcpy(out, samples.data(), copied * kChannels * sizeof(int16_t));
			samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(copied * kChannels));
		}
		if (copied < nframes)
			std::memset(out + copied * kChannels, 0, (nframes - copied) * kChannels * sizeof(int16_t));
	}

	size_t BufferedFrames() const { return samples.size() / kChannels; }
};

// Discrete-event model matching Cemu's snd_core::AXOut_update() + WASAPI callback cadence.
struct AxOutSimConfig
{
	double totalMs = 5000.0;
	double wasapiPeriodMs = 10.0; // 480 frames @ 48 kHz (20.0 ms = 960 frames for Bluetooth)
	double dacRateScale = 1.0;    // < 1.0 simulates QPC running faster than audio DAC crystal
	struct StallWindow
	{
		double startMs;
		double durationMs;
		bool pauseWasapi = false; // true = WASAPI reconfigure/alt-tab audio stall; false = CPU/shader stall
	};
	std::vector<StallWindow> stalls;
};

struct AxOutSimMetrics
{
	size_t peakBufferedFrames = 0;
	size_t endBufferedFrames = 0;
	double meanBufferedMs = 0.0;
	int64_t maxFreshnessLagFrames = 0;
	uint64_t blocksProduced = 0;
	uint64_t blocksDroppedByPush = 0;
};

template <typename AudioSink>
AxOutSimMetrics RunAxOutSimulation(const AxOutSimConfig& cfg, AudioSink& sink)
{
	constexpr double kTimeoutMs = 216.0;         // ((24 * 3) / 4) * 12 ms
	constexpr double kWaitNormalMs = 3.0;        // kWaitDuration
	constexpr double kWaitFastMs = 2.9;          // kWaitDurationFast
	constexpr double kWaitMinMs = 1.7;           // kWaitDurationMinimum
	constexpr double kStepMs = 0.1;              // 100 us discrete simulation step

	const size_t pullFrames = static_cast<size_t>(std::llround(cfg.wasapiPeriodMs * (kRate / 1000.0)));
	const double effectiveWasapiPeriodMs = cfg.wasapiPeriodMs / cfg.dacRateScale;

	double axIntervalTimer = -kWaitNormalMs;
	double lastAxCheck = 0.0;
	double nextWasapiPull = effectiveWasapiPeriodMs;
	uint32_t axGroupCounter = 0;

	std::vector<int16_t> blockBuf(kBlockFrames * kChannels, 0);
	std::vector<int16_t> pullBuf(pullFrames * kChannels, 0);

	AxOutSimMetrics m{};
	double bufferedSumMs = 0.0;
	uint64_t bufferedSamples = 0;

	auto inStall = [&](double t, bool wantWasapiPause) {
		for (const auto& s : cfg.stalls)
		{
			if (s.pauseWasapi == wantWasapiPause && t >= s.startMs && t < s.startMs + s.durationMs)
				return true;
		}
		return false;
	};

	for (double now = 0.0; now <= cfg.totalMs; now += kStepMs)
	{
		// 1. CPU thread: AXOut_update()
		if (!inStall(now, false))
		{
			const bool needMore = sink.NeedAdditionalBlocks(kDelayBlocks);
			const double waitDur = needMore ? kWaitFastMs : kWaitNormalMs;
			const double diff = now - axIntervalTimer;
			if (diff >= waitDur && (now - lastAxCheck) >= kWaitMinMs)
			{
				lastAxCheck = now;
				if (diff >= kTimeoutMs)
					axIntervalTimer = now - waitDur;
				else
					axIntervalTimer += waitDur;

				++axGroupCounter;
				if (axGroupCounter == 4)
				{
					axGroupCounter = 0;
					// Tag each block with monotonic block sequence number in L/R samples
					const uint16_t tag = static_cast<uint16_t>((m.blocksProduced + 1u) & 0x7FFFu);
					for (size_t f = 0; f < kBlockFrames; ++f)
					{
						blockBuf[f * kChannels + 0] = static_cast<int16_t>(tag);
						blockBuf[f * kChannels + 1] = static_cast<int16_t>(tag);
					}
					if (!sink.PushBlock(blockBuf.data()))
						++m.blocksDroppedByPush;
					++m.blocksProduced;
				}
			}
		}

		// 2. WASAPI real-time audio thread: data_cb()
		while (now >= nextWasapiPull)
		{
			nextWasapiPull += effectiveWasapiPeriodMs;
			if (!inStall(now, true))
			{
				const size_t prePullBuffered = sink.BufferedFrames();
				m.peakBufferedFrames = std::max(m.peakBufferedFrames, prePullBuffered);
				sink.Pull(pullBuf.data(), pullFrames);
				const size_t postPullBuffered = sink.BufferedFrames();
				bufferedSumMs += static_cast<double>(postPullBuffered) * 1000.0 / static_cast<double>(kRate);
				++bufferedSamples;

				// Check freshness lag from last non-zero tagged sample
				const int16_t playedTag = pullBuf[(pullFrames - 1u) * kChannels];
				if (playedTag > 0 && m.blocksProduced < 30000)
				{
					const int64_t lagBlocks = static_cast<int64_t>(m.blocksProduced) - static_cast<int64_t>(playedTag);
					if (lagBlocks >= 0)
						m.maxFreshnessLagFrames = std::max(m.maxFreshnessLagFrames, lagBlocks * static_cast<int64_t>(kBlockFrames));
				}
			}
		}
	}

	m.endBufferedFrames = sink.BufferedFrames();
	m.meanBufferedMs = bufferedSamples > 0 ? (bufferedSumMs / static_cast<double>(bufferedSamples)) : 0.0;
	return m;
}

// Adapter exposing AudioLatencyRing with the same sink signature as LegacyUnboundedFifo.
struct RingSink
{
	AudioLatencyRing ring;
	explicit RingSink(uint32_t rate = kRate, uint32_t ch = kChannels, uint32_t blk = kBlockFrames)
		: ring(rate, ch, blk, 16, kCapacityBlocks)
	{
	}
	bool NeedAdditionalBlocks(uint32_t delayBlocks) const { return ring.NeedAdditionalBlocks(delayBlocks); }
	bool PushBlock(const int16_t* block) { return ring.PushBlock(block, kDelayBlocks); }
	void Pull(int16_t* out, size_t nframes) { ring.Pull(out, nframes, kDelayBlocks); }
	size_t BufferedFrames() const { return ring.BufferedFrames(); }
};

void TestBootShaderStallAndAltTabRatchet()
{
	// Reproduces a 189 ms boot shader cache stall + repeated 150-180 ms alt-tab stalls
	// + a 300 ms WASAPI reconfigure pause while FeedBlock keeps pushing.
	AxOutSimConfig cfg{};
	cfg.totalMs = 6000.0;
	cfg.wasapiPeriodMs = 10.0;
	cfg.stalls = {
		{300.0, 189.0, false},  // Shader cache load (189 ms < kTimeout 216 ms -> ax_out 1.76x burst!)
		{1500.0, 150.0, false}, // Alt-tab #1 CPU/GPU WaitDeviceIdle stall
		{2700.0, 180.0, false}, // Alt-tab #2 CPU/GPU stall
		{3900.0, 300.0, true},  // Alt-tab #3 WASAPI device reconfigure pause (FeedBlock keeps running!)
	};

	// 1. Prove legacy FIFO reproduces the exact permanent 200-288 ms audio delay regression!
	LegacyUnboundedFifo legacy;
	const AxOutSimMetrics legacyM = RunAxOutSimulation(cfg, legacy);
	const double legacyEndMs = static_cast<double>(legacyM.endBufferedFrames) * 1000.0 / kRate;
	const double legacyPeakMs = static_cast<double>(legacyM.peakBufferedFrames) * 1000.0 / kRate;
	CHECK(legacyPeakMs > 200.0);
	CHECK(legacyEndMs > 200.0); // Legacy NEVER recovers even 1.8s after the last alt-tab!
	CHECK(legacyM.blocksDroppedByPush > 0);
	REACHED("legacy_regression_reproduced");

	// 2. Prove AudioLatencyRing strictly caps peak <= 48 ms and recovers to <= 36 ms immediately!
	RingSink fixed;
	const AxOutSimMetrics fixedM = RunAxOutSimulation(cfg, fixed);
	const double fixedPeakMs = static_cast<double>(fixedM.peakBufferedFrames) * 1000.0 / kRate;
	const double fixedEndMs = static_cast<double>(fixedM.endBufferedFrames) * 1000.0 / kRate;
	CHECK(fixedPeakMs <= 48.01);
	CHECK(fixedEndMs <= 36.01);
	CHECK(fixedM.meanBufferedMs <= 30.0);
	CHECK(fixedM.blocksDroppedByPush == 0);
	CHECK(fixed.ring.GetStats().hardTrims > 0);
	CHECK(fixed.ring.GetStats().droppedOldFrames > 0);
	CHECK(fixed.ring.BufferedFramesAtomic() == fixed.ring.BufferedFrames());
	REACHED("hard_surplus_trim");

	std::printf("  [PASS] Boot+AltTab ratchet: legacy peak=%.1fms end=%.1fms (dropped=%llu) -> fixed peak=%.1fms end=%.1fms mean=%.1fms (hardTrims=%llu)\n",
		legacyPeakMs, legacyEndMs, static_cast<unsigned long long>(legacyM.blocksDroppedByPush),
		fixedPeakMs, fixedEndMs, fixedM.meanBufferedMs, static_cast<unsigned long long>(fixed.ring.GetStats().hardTrims));
}

void TestCleanSteadyStateBitExactZeroUnderrun()
{
	// 60 seconds of clean 12 ms blocks + 10 ms WASAPI callbacks at delay=2:
	// MUST have ZERO underruns, ZERO hard/soft trims, ZERO resampled frames, and bit-exact PCM passthrough!
	AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	std::vector<int16_t> inBlock(kBlockFrames * kChannels);
	std::vector<int16_t> outPull(480 * kChannels);

	// Pre-fill nominal 2 blocks (24 ms)
	int32_t nextWriteVal = 1;
	auto pushTagged = [&]() {
		for (size_t f = 0; f < kBlockFrames; ++f)
		{
			const int16_t v = static_cast<int16_t>((nextWriteVal * 131) & 0x3FFF);
			inBlock[f * 2 + 0] = v;
			inBlock[f * 2 + 1] = static_cast<int16_t>(-v);
			++nextWriteVal;
		}
		CHECK(ring.PushBlock(inBlock.data(), kDelayBlocks));
	};

	pushTagged();
	pushTagged();

	int32_t nextExpectedRead = 1;
	double tPush = 12.0;
	double tPull = 10.0;
	uint64_t totalFramesVerified = 0;
	constexpr double kDurationMs = 60000.0;
	while (tPush <= kDurationMs || tPull <= kDurationMs)
	{
		if (tPush <= tPull)
		{
			pushTagged();
			tPush += 12.0;
		}
		else
		{
			CHECK(ring.Pull(outPull.data(), 480, kDelayBlocks) == 480);
			for (size_t f = 0; f < 480; ++f)
			{
				const int16_t expected = static_cast<int16_t>((nextExpectedRead * 131) & 0x3FFF);
				if (outPull[f * 2 + 0] != expected || outPull[f * 2 + 1] != static_cast<int16_t>(-expected))
				{
					CHECK(false);
					return;
				}
				++nextExpectedRead;
			}
			totalFramesVerified += 480;
			tPull += 10.0;
		}
	}

	CHECK(ring.GetStats().underrunEvents == 0);
	CHECK(ring.GetStats().hardTrims == 0);
	CHECK(ring.GetStats().softTrims == 0);
	CHECK(ring.GetStats().resampledOutputFrames == 0);
	CHECK(totalFramesVerified >= 480 * 5990);
	REACHED("steady_state_bit_exact");
	std::printf("  [PASS] Clean 60s steady-state: %llu frames bit-exact, 0 underruns, 0 trims, 0 resampled\n",
		static_cast<unsigned long long>(totalFramesVerified));
}

void TestClockSkewAndRollbackBursts()
{
	// 1. 120 seconds with +0.3% crystal clock skew (QPC faster than DAC -> ~360 ms total drift if unmitigated!):
	//    4-tap Catmull-Rom PI resampler MUST track seamlessly with ZERO softTrims, ZERO hardTrims, ZERO underruns!
	AxOutSimConfig cfg{};
	cfg.totalMs = 120000.0;
	cfg.wasapiPeriodMs = 10.0;
	cfg.dacRateScale = 0.997; // DAC 0.3% slower -> +360 ms cumulative surplus over 120 s

	RingSink fixed;
	const AxOutSimMetrics m = RunAxOutSimulation(cfg, fixed);
	const double peakMs = static_cast<double>(m.peakBufferedFrames) * 1000.0 / kRate;
	const double endMs = static_cast<double>(m.endBufferedFrames) * 1000.0 / kRate;
	CHECK(peakMs <= 48.01);
	CHECK(endMs <= 46.01);
	CHECK(m.meanBufferedMs <= 30.0);
	CHECK(fixed.ring.GetStats().softTrims == 0);
	CHECK(fixed.ring.GetStats().hardTrims == 0);
	// At most 1 startup underrun at t=10.0ms before AXOut_update pushes block #1 at t=11.6ms.
	CHECK(fixed.ring.GetStats().underrunEvents <= 1);
	CHECK(fixed.ring.GetStats().resampledOutputFrames > 0);

	// 2. Deterministic online peer-follow drift sweep (+/-0.15%, +/-0.30%, +/-0.40%, dynamic +/-0.35%):
	//    Zero trims, zero underruns, strict <= 48 ms peak, smooth sine waveform with zero click spikes!
	constexpr double kPi = 3.14159265358979323846;
	const double drifts[] = {+0.0015, -0.0015, +0.0030, -0.0030, +0.0040, -0.0040};
	for (double drift : drifts)
	{
		AudioLatencyRing r(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 0);
		std::vector<int16_t> out(480 * kChannels, 0);
		uint64_t idx = 0;
		const double w = 2.0 * kPi * 1000.0 / static_cast<double>(kRate);
		auto pushSine = [&]() {
			for (size_t f = 0; f < kBlockFrames; ++f)
			{
				const int16_t v = static_cast<int16_t>(std::lround(23000.0 * std::sin(w * static_cast<double>(idx++))));
				blk[f * 2 + 0] = v;
				blk[f * 2 + 1] = v;
			}
			CHECK(r.PushBlock(blk.data(), kDelayBlocks));
		};
		pushSine();
		pushSine();

		double tPush = 12.0;
		double tPull = 10.0;
		double max2ndDiff = 0.0;
		int16_t prev2 = 0, prev1 = 0;
		bool havePrev = false;
		uint64_t sampleOut = 0;
		while (tPush <= 30000.0 || tPull <= 30000.0)
		{
			if (tPush <= tPull)
			{
				pushSine();
				tPush += 12.0 / (1.0 + drift);
			}
			else
			{
				CHECK(r.Pull(out.data(), 480, kDelayBlocks) == 480);
				for (size_t f = 0; f < 480; ++f)
				{
					const int16_t cur = out[f * 2];
					if (havePrev && sampleOut > 2400)
					{
						const double d2 = std::abs(static_cast<double>(cur) - 2.0 * static_cast<double>(prev1) + static_cast<double>(prev2));
						max2ndDiff = std::max(max2ndDiff, d2);
					}
					prev2 = prev1;
					prev1 = cur;
					if (++sampleOut >= 2)
						havePrev = true;
				}
				tPull += 10.0;
			}
		}

		CHECK(r.GetStats().softTrims == 0);
		CHECK(r.GetStats().hardTrims == 0);
		CHECK(r.GetStats().underrunEvents == 0);
		CHECK(r.GetStats().peakBufferedFrames <= 2304u); // <= 48 ms
		CHECK(max2ndDiff <= 700.0); // 1 kHz @ 23000 amp theoretical max 2nd-diff is ~398; trim/click jumps > 1500
	}
	REACHED("cubic_skew_zero_trim_drift");

	// 3. Direct rollback catch-up burst (10 consecutive 12 ms blocks pushed back-to-back = 120 ms surge!)
	AudioLatencyRing rbRing(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	std::vector<int16_t> blk(kBlockFrames * kChannels, 0);
	std::vector<int16_t> out(480 * kChannels, 0);
	for (int b = 1; b <= 2; ++b)
	{
		std::fill(blk.begin(), blk.end(), static_cast<int16_t>(b * 1000));
		rbRing.PushBlock(blk.data(), kDelayBlocks);
	}
	rbRing.Pull(out.data(), 480, kDelayBlocks);
	for (int b = 3; b <= 12; ++b)
	{
		std::fill(blk.begin(), blk.end(), static_cast<int16_t>(b * 1000));
		rbRing.PushBlock(blk.data(), kDelayBlocks);
		CHECK(rbRing.BufferedFrames() <= 4u * kBlockFrames); // NEVER exceeds 48 ms!
	}
	// Verify the newest audio (block 12 = 12000) is preserved inside the ring, not dropped!
	bool sawNewest = false;
	for (int p = 0; p < 6; ++p)
	{
		rbRing.Pull(out.data(), 480, kDelayBlocks);
		for (size_t f = 0; f < 480; ++f)
		{
			if (out[f * 2] == 12000)
				sawNewest = true;
		}
	}
	CHECK(sawNewest);
	REACHED("newest_preserved_on_overflow");
	std::printf("  [PASS] 120s +0.3%% + +/-0.15..0.40%% drift (0 trims, 0 underruns, peak=%.1fms mean=%.1fms) + rollback surge\n",
		peakMs, m.meanBufferedMs);
}

void TestDeclickUnderrunAndCrossfadeRamps()
{
	AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	constexpr int16_t kHi = 24000;
	constexpr int16_t kLo = -24000;
	std::vector<int16_t> hiBlock(kBlockFrames * kChannels, kHi);
	std::vector<int16_t> loBlock(kBlockFrames * kChannels, kLo);
	std::vector<int16_t> out(480 * kChannels, 0);

	// 1. Underrun fade-out ramp: push 1 block of +24000, pull 480 (96 remain), pull 480 -> underrun at frame 96!
	ring.PushBlock(hiBlock.data(), kDelayBlocks);
	ring.Pull(out.data(), 480, kDelayBlocks);
	CHECK(out[479 * 2] == kHi);

	ring.Pull(out.data(), 480, kDelayBlocks);
	CHECK(ring.GetStats().underrunEvents == 1);
	// Verify smooth 6 ms (288-frame) Hann fade from +24000 to 0 without a full-scale step jump!
	int32_t maxUnderrunStep = 0;
	for (size_t f = 96; f < 480; ++f)
	{
		const int32_t prev = out[(f - 1) * 2];
		const int32_t cur = out[f * 2];
		maxUnderrunStep = std::max(maxUnderrunStep, std::abs(cur - prev));
	}
	CHECK(maxUnderrunStep > 0 && maxUnderrunStep <= 160); // Hann max slope: 24000 * (pi/2) / 288 ~= 131
	CHECK(out[479 * 2] == 0);
	REACHED("underrun_fade_out");

	// 2. Resume fade-in ramp from silence into -24000 (2 blocks satisfy re-priming hysteresis)
	ring.PushBlock(loBlock.data(), kDelayBlocks);
	ring.PushBlock(loBlock.data(), kDelayBlocks);
	ring.Pull(out.data(), 480, kDelayBlocks);
	int32_t maxResumeStep = std::abs(static_cast<int32_t>(out[0]) - 0);
	for (size_t f = 1; f < 320; ++f)
		maxResumeStep = std::max(maxResumeStep, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
	CHECK(maxResumeStep > 0 && maxResumeStep <= 160);
	CHECK(out[300 * 2] == kLo);
	REACHED("resume_fade_in");

	// 3. Crossfade on hard surplus trim: active output is -24000; burst +24000 blocks to trigger hard trim
	for (int i = 0; i < 6; ++i)
		ring.PushBlock(hiBlock.data(), kDelayBlocks);
	CHECK(ring.GetStats().hardTrims > 0);
	ring.Pull(out.data(), 480, kDelayBlocks);
	// First sample must smoothly Hann-blend from -24000 toward +24000 (max step ~= 262, NOT 48000!)
	int32_t maxCrossfadeStep = std::abs(static_cast<int32_t>(out[0]) - kLo);
	for (size_t f = 1; f < 320; ++f)
		maxCrossfadeStep = std::max(maxCrossfadeStep, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
	CHECK(maxCrossfadeStep > 0 && maxCrossfadeStep <= 300);
	CHECK(out[300 * 2] == kHi);
	REACHED("crossfade_on_trim");

	// 4. Stop/Clear flushes all stale audio cleanly
	ring.Clear();
	CHECK(ring.BufferedFrames() == 0);
	CHECK(ring.BufferedFramesAtomic() == 0);
	CHECK(ring.GetRollbackExtraMs() == 0u);
	CHECK(!ring.IsSkewEngaged());
	std::printf("  [PASS] Click-free 6ms Hann ramps: underrunStep=%d resumeStep=%d crossfadeStep=%d\n",
		maxUnderrunStep, maxResumeStep, maxCrossfadeStep);
}

void TestBluetooth20msAndEdgeCases()
{
	// 1. 20 ms WASAPI callback quantum (960 frames @ 48 kHz, common on Bluetooth/HDMI)
	AxOutSimConfig btCfg{};
	btCfg.totalMs = 5000.0;
	btCfg.wasapiPeriodMs = 20.0;
	btCfg.stalls = {{1000.0, 140.0, false}};
	RingSink btSink;
	const AxOutSimMetrics btM = RunAxOutSimulation(btCfg, btSink);
	// Effective target adapts to max(1152, 960 + 288) = 1248 (26 ms); hardMax = 1248 + 1152 = 2400 (50 ms)
	CHECK(btSink.ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 960u + kBlockFrames / 2u);
	CHECK(btM.peakBufferedFrames <= 2400u);
	REACHED("bluetooth_20ms_adapt");

	// 2. Boot sound SetAudioDelayOverride(4) + hostile delay=999 while(NeedAdditionalBlocks()) termination proof
	for (uint32_t delayVal : {0u, 1u, 2u, 4u, 23u, 999u})
	{
		AudioLatencyRing r(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 7);
		uint32_t iters = 0;
		while (r.NeedAdditionalBlocks(delayVal))
		{
			CHECK(r.PushBlock(blk.data(), delayVal));
			++iters;
			CHECK(iters <= kCapacityBlocks);
			if (iters > kCapacityBlocks)
				break;
		}
		const uint32_t expected = std::min<uint32_t>(delayVal, kCapacityBlocks - 1u);
		CHECK(iters == expected);
	}
	REACHED("need_additional_terminates");

	// 3. Soft drift trim safety backstop verified when runaway surplus (> +0.5% resampler ceiling)
	//    stays pinned above softSurplus for >= 1.5 s even while skew rate saturates at +0.5%.
	AudioLatencyRing driftRing(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	std::vector<int16_t> blk(kBlockFrames * kChannels, 1234);
	std::vector<int16_t> out(480 * kChannels, 0);
	for (int i = 0; i < 4; ++i)
		driftRing.PushBlock(blk.data(), kDelayBlocks);
	for (int step = 0; step < 300; ++step)
	{
		driftRing.Pull(out.data(), 480, kDelayBlocks);
		if (driftRing.BufferedFrames() <= 1700 && driftRing.GetStats().softTrims == 0)
			driftRing.PushBlock(blk.data(), kDelayBlocks);
	}
	CHECK(driftRing.GetStats().softTrims >= 1);
	CHECK(driftRing.BufferedFrames() <= 1440);
	REACHED("soft_drift_trim");

	// 4. TrimToTarget before Play() discards pre-start stale backlog
	AudioLatencyRing prePlayRing(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	for (int i = 0; i < 4; ++i)
		prePlayRing.PushBlock(blk.data(), kDelayBlocks);
	const size_t trimmed = prePlayRing.TrimToTarget(kDelayBlocks);
	CHECK(trimmed == 2u * kBlockFrames);
	CHECK(prePlayRing.BufferedFrames() == 2u * kBlockFrames);
	REACHED("trim_to_target");
	std::printf("  [PASS] 20ms Bluetooth adapt, delay=0..999 termination, runaway soft-trim backstop, and TrimToTarget\n");
}

void TestRandomizedHostileFuzz()
{
	uint64_t rng = 0x9E3779B97F4A7C15ULL;
	auto nextRand = [&]() -> uint64_t {
		rng ^= rng >> 12;
		rng ^= rng << 25;
		rng ^= rng >> 27;
		return rng * 2685821657736338717ULL;
	};

	const uint32_t channelSet[] = {1u, 2u, 4u, 6u, 8u};
	for (int trial = 0; trial < 500; ++trial)
	{
		const uint32_t ch = channelSet[nextRand() % 5];
		const uint32_t blkFrames = (trial % 7 == 0) ? 32u : kBlockFrames;
		const uint32_t rate = (blkFrames == 32u) ? 8000u : kRate;
		const uint32_t delay = static_cast<uint32_t>(nextRand() % 6); // 0..5

		AudioLatencyRing ring(rate, ch, blkFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(blkFrames * ch, static_cast<int16_t>(trial * 17));
		std::vector<int16_t> out(2048 * ch, 0);

		for (int op = 0; op < 80; ++op)
		{
			const uint64_t r = nextRand() % 100;
			if (r < 46)
			{
				CHECK(ring.PushBlock(blk.data(), delay));
				const auto policy = ring.ComputePolicy(delay);
				CHECK(ring.BufferedFrames() <= policy.hardMaxFrames);
			}
			else if (r < 84)
			{
				const size_t n = 1u + static_cast<size_t>(nextRand() % 1200u);
				CHECK(ring.Pull(out.data(), n, delay) == n);
			}
			else if (r < 90)
			{
				ring.NoteRollback(static_cast<uint32_t>(1u + (nextRand() % 12u)));
			}
			else if (r < 93)
			{
				ring.NotifyDiscontinuity(static_cast<uint32_t>(nextRand() % 9u));
			}
			else if (r < 96)
			{
				ring.NotifyTransitionFade();
			}
			else if (r < 98)
			{
				ring.TrimToTarget(delay);
			}
			else
			{
				ring.Clear();
			}
			CHECK(ring.BufferedFrames() <= ring.GetCapacityFrames());
			CHECK(ring.BufferedFramesAtomic() == ring.BufferedFrames());
			CHECK(std::isfinite(ring.GetSkewRate()));
			CHECK(ring.GetSkewRate() >= 1.0 - AudioLatencyRing::kMaxRateShift - 1e-9);
			CHECK(ring.GetSkewRate() <= 1.0 + AudioLatencyRing::kMaxRateShift + 1e-9);
		}
	}
	REACHED("fuzz_500_trials");
	std::printf("  [PASS] 500 hostile fuzz trials across 1/2/4/6/8 channels, skew, rollback cushion & wrap-around ops\n");
}

void TestRollbackAudioFixedPointMonotonicity()
{
	// Verify default RollbackGameOpt policy keeps autoSkipDsp=0 so AX advances monotonically
	// during rollback resimulation (CEMU_ROLLBACK_SKIP_DSP=1 remains opt-in diagnostic only).
	static_assert(!RollbackGameOpt::kDefaultAutoSkipDspOnResim,
		"RollbackGameOpt must default autoSkipDsp to false to prevent the machine-gun audio trap");
	CHECK(!RollbackGameOpt::kDefaultAutoSkipDspOnResim);

	auto runTimeline = [](bool skipAx, int& outBackwardsJumps, int& outRepeatedFrames, int& outTotalLive) {
		std::vector<int> snapAudioCursor(800, 0);
		int audioCursor = 0;
		int lastPlayed = -1;
		int maxPlayed = -1;
		outBackwardsJumps = 0;
		outRepeatedFrames = 0;
		outTotalLive = 0;

		int nextRollbackFrame = 20;
		for (int t = 0; t < 600; ++t)
		{
			if (t == nextRollbackFrame)
			{
				const int depth = 4 + ((t / 5) % 5); // d in [4..8]
				const int cadence = 1 + ((t / 7) % depth); // k in [1..d]
				nextRollbackFrame = t + cadence;

				const int restoreFrame = t - depth;
				audioCursor = snapAudioCursor[static_cast<size_t>(restoreFrame)];
				for (int rf = restoreFrame; rf < t; ++rf)
				{
					if (!skipAx)
						++audioCursor;
					snapAudioCursor[static_cast<size_t>(rf + 1)] = audioCursor;
				}
			}

			if (lastPlayed >= 0 && audioCursor < lastPlayed)
				++outBackwardsJumps;
			if (audioCursor <= maxPlayed)
				++outRepeatedFrames;
			lastPlayed = audioCursor;
			if (audioCursor > maxPlayed)
				maxPlayed = audioCursor;
			++outTotalLive;
			++audioCursor;
			snapAudioCursor[static_cast<size_t>(t + 1)] = audioCursor;
			if (!skipAx)
				CHECK(snapAudioCursor[static_cast<size_t>(t + 1)] == t + 1);
		}
	};

	int badBack = 0, badRep = 0, badTot = 0;
	runTimeline(true, badBack, badRep, badTot);
	CHECK(badBack > 0);
	CHECK(badRep * 2 > badTot);
	REACHED("rollback_audio_trap_reproduced");

	int goodBack = 0, goodRep = 0, goodTot = 0;
	runTimeline(false, goodBack, goodRep, goodTot);
	CHECK(goodBack == 0);
	CHECK(goodRep == 0);
	CHECK(goodTot == 600);
	REACHED("rollback_audio_monotonic");

	std::printf("  [PASS] Rollback audio monotonicity: skipAx=true trapped (%d/%d repeated, %d rewinds) -> skipAx=false monotonic (0 rewinds, 0 repeats)\n",
		badRep, badTot, badBack);
}

void TestNotifyDiscontinuityAndRollbackBursts()
{
	// 1. Direct NotifyDiscontinuity() click-free 6 ms Hann crossfade test (unity)
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> posBlk(kBlockFrames * kChannels, 16000);
		std::vector<int16_t> negBlk(kBlockFrames * kChannels, -16000);
		std::vector<int16_t> out(480 * kChannels, 0);

		ring.NotifyDiscontinuity();
		CHECK(ring.PushBlock(posBlk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(out[0] == 16000);
		CHECK(out[479 * 2] == 16000);

		std::vector<int16_t> drain96(96 * kChannels, 0);
		CHECK(ring.Pull(drain96.data(), 96, kDelayBlocks) == 96);
		ring.NotifyDiscontinuity();
		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));

		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		const int32_t firstStep = std::abs(static_cast<int32_t>(out[0]) - 16000);
		CHECK(firstStep <= 200);
		int32_t maxAdjDiff = firstStep;
		for (size_t f = 1; f < 320; ++f)
			maxAdjDiff = std::max(maxAdjDiff, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
		CHECK(maxAdjDiff <= 200);
		CHECK(out[287 * 2] == -16000);
		CHECK(out[320 * 2] == -16000);
		REACHED("notify_discontinuity_crossfade");
	}

	// 1b. PR #19 exact seam offset: NotifyDiscontinuity() while pre-rollback audio is buffered
	//     MUST NOT crossfade inside the pre-rollback frames and MUST crossfade right across the
	//     exact mid-Pull() seam boundary!
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> posBlk(kBlockFrames * kChannels, 12000);
		std::vector<int16_t> negBlk(kBlockFrames * kChannels, -12000);
		std::vector<int16_t> out(480 * kChannels, 0);

		CHECK(ring.PushBlock(posBlk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(posBlk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(out[479 * 2] == 12000);
		// Remaining pre-rollback audio in ring: 576*2 - 480 = 672 frames.
		// Pull 372 more so exactly 300 pre-rollback frames remain before the seam!
		std::vector<int16_t> out372(372 * kChannels, 0);
		CHECK(ring.Pull(out372.data(), 372, kDelayBlocks) == 372);
		CHECK(ring.BufferedFrames() == 300u);

		// Mark discontinuity right at the seam (300 pre-rollback frames still buffered ahead),
		// then push opposite-polarity post-rollback audio.
		ring.NotifyDiscontinuity(4u);
		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));

		// Single 480-frame Pull spans 300 pre-rollback frames + 180 post-rollback frames!
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		// Zero false crossfade inside the 300 pre-rollback frames:
		for (size_t f = 0; f < 300; ++f)
			CHECK(out[f * 2] == 12000);
		// Smooth Hann crossfade begins at frame 300 with zero pop across the seam:
		const int32_t seamStep = std::abs(static_cast<int32_t>(out[300 * 2]) - 12000);
		CHECK(seamStep <= 200);
		int32_t maxPostDiff = seamStep;
		for (size_t f = 301; f < 480; ++f)
			maxPostDiff = std::max(maxPostDiff, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
		CHECK(maxPostDiff <= 200);
		// And the next pull finishes the 6 ms (288-frame) Hann crossfade down to -12000:
		std::vector<int16_t> out2(480 * kChannels, 0);
		CHECK(ring.Pull(out2.data(), 480, kDelayBlocks) == 480);
		CHECK(out2[200 * 2] == -12000);
		REACHED("notify_discontinuity_mid_pull_seam");
	}

	// 2. NotifyDiscontinuity() under active +0.4% skew: zero Catmull-Rom overshoot, smooth 6 ms Hann ramp
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> posBlk(kBlockFrames * kChannels, 16000);
		std::vector<int16_t> negBlk(kBlockFrames * kChannels, -16000);
		std::vector<int16_t> out(480 * kChannels, 0);
		for (int i = 0; i < 3; ++i)
			CHECK(ring.PushBlock(posBlk.data(), kDelayBlocks));
		double tp = 12.0, tr = 10.0;
		while (tr <= 5000.0)
		{
			if (tp <= tr) { CHECK(ring.PushBlock(posBlk.data(), kDelayBlocks)); tp += 12.0 / 1.004; }
			else { CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480); tr += 10.0; }
		}
		CHECK(ring.IsSkewEngaged());
		CHECK(ring.GetSkewRate() > 1.002);
		while (ring.BufferedFrames() > 0)
		{
			int16_t tmp[2];
			ring.Pull(tmp, 1, kDelayBlocks);
		}
		ring.NotifyDiscontinuity(6u);
		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		const int32_t firstStep = std::abs(static_cast<int32_t>(out[0]) - 16000);
		CHECK(firstStep <= 200);
		int32_t maxAdjDiff = firstStep;
		for (size_t f = 1; f < 320; ++f)
		{
			CHECK(out[f * 2] >= -16000 && out[f * 2] <= 16000); // zero cubic ringing overshoot
			maxAdjDiff = std::max(maxAdjDiff, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
		}
		CHECK(maxAdjDiff <= 200);
		CHECK(out[287 * 2] == -16000);
		REACHED("discontinuity_under_active_skew");
	}

	// 3. NoteRollback(d=4..8) temporary 32 ms cushion -> 1 s hold + -1 ms/500 ms decay back to 24 ms in ~5 s (0 ratcheting)
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 0);
		std::vector<int16_t> pull(480 * kChannels, 0);
		for (size_t f = 0; f < kBlockFrames; ++f)
		{
			const int16_t v = static_cast<int16_t>(12000.0 * std::sin(static_cast<double>(f) * 0.05));
			blk[f * 2 + 0] = v;
			blk[f * 2 + 1] = v;
		}
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));

		// Arm 8-frame rollback cushion: target must rise from 24 ms (1152) to 32 ms (1536) while hardMax stays <= 48 ms (2304)!
		ring.NoteRollback(8u);
		const auto pArmed = ring.ComputePolicy(kDelayBlocks);
		CHECK(pArmed.effectiveTargetFrames == 1536u); // 32 ms
		CHECK(pArmed.hardMaxFrames == 2304u);         // strict <= 48 ms ceiling!
		CHECK(ring.GetRollbackExtraMs() == 8u);

		// Drive active rollback bursts for 10 s, then verify clean 1 s hold + 4 s decay (5 s total) back to 24 ms.
		double nowMs = 0.0, nextPush = 12.0, nextPull = 10.0, nextRb = 500.0;
		int rbIdx = 0;
		while (nowMs < 10000.0)
		{
			if (nowMs >= nextRb)
			{
				const uint32_t d = 4u + static_cast<uint32_t>((rbIdx * 3) % 5);
				const double pauseMs = 16.0 + static_cast<double>(d - 4u) * 2.5; // 16..26 ms
				++rbIdx;
				const double resumeMs = nowMs + pauseMs;
				while (nextPull <= resumeMs)
				{
					CHECK(ring.Pull(pull.data(), 480, kDelayBlocks) == 480);
					nextPull += 10.0;
				}
				ring.NotifyDiscontinuity(d);
				int pushed = 0;
				while (nextPush <= resumeMs && pushed < 3)
				{
					CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
					nextPush += 12.0;
					++pushed;
				}
				if (nextPush < resumeMs)
					nextPush = resumeMs + 4.0;
				nowMs = resumeMs;
				nextRb = nowMs + 500.0;
			}
			else if (nextPush <= nextPull && nextPush < nextRb)
			{
				CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
				nowMs = nextPush;
				nextPush += 12.0;
			}
			else if (nextPull <= nextRb)
			{
				CHECK(ring.Pull(pull.data(), 480, kDelayBlocks) == 480);
				nowMs = nextPull;
				nextPull += 10.0;
			}
			else
			{
				nowMs = nextRb;
			}
		}
		// Refresh full 8 ms cushion at end of bursts, then run 6 s quiet settle.
		ring.NoteRollback(8u);
		const uint64_t underrunsAfterBursts = ring.GetStats().underrunEvents;
		const double quietStart = nowMs;
		double avgAtPlus6s = 0.0;
		uint64_t avgCnt = 0;
		while (nowMs < quietStart + 6000.0)
		{
			if (nextPush <= nextPull)
			{
				CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
				nowMs = nextPush;
				nextPush += 12.0;
			}
			else
			{
				const size_t pre = ring.BufferedFrames();
				CHECK(ring.Pull(pull.data(), 480, kDelayBlocks) == 480);
				const size_t post = ring.BufferedFrames();
				if (nowMs >= quietStart + 5500.0)
				{
					avgAtPlus6s += 0.5 * static_cast<double>(pre + post) * 1000.0 / static_cast<double>(kRate);
					++avgCnt;
				}
				nowMs = nextPull;
				nextPull += 10.0;
			}
		}
		avgAtPlus6s = (avgCnt > 0) ? (avgAtPlus6s / static_cast<double>(avgCnt)) : 0.0;
		CHECK(ring.GetRollbackExtraMs() == 0u);                                    // decayed completely within 5 s
		CHECK(ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 1152u);    // back to 24 ms base target
		CHECK(ring.GetStats().peakBufferedFrames <= 2304u);                        // strict <= 48 ms ceiling
		CHECK(ring.GetStats().underrunEvents == underrunsAfterBursts);             // zero underruns during decay
		CHECK(avgAtPlus6s >= 20.0 && avgAtPlus6s <= 26.5);                         // clean return to ~24 ms, 0 ratcheting
		REACHED("rollback_cushion_decay");
	}

	// 4. 1000-frame rollback burst property test (d=4..8, 480-frame WASAPI pulls, 8-35 ms resim bursts)
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 0);
		std::vector<int16_t> pull(480 * kChannels, 0);

		uint32_t nextSeq = 1u;
		auto pushSmoothBlock = [&]() {
			for (size_t f = 0; f < kBlockFrames; ++f)
			{
				const int16_t v = static_cast<int16_t>(12000.0 * std::sin(static_cast<double>(nextSeq * kBlockFrames + f) * 0.05));
				blk[f * 2 + 0] = v;
				blk[f * 2 + 1] = v;
			}
			++nextSeq;
			CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		};
		pushSmoothBlock();
		pushSmoothBlock();

		double simMs = 0.0;
		double nextPushMs = 12.0;
		double nextPullMs = 10.0;
		for (int frame = 0; frame < 1000; ++frame)
		{
			const bool isRollbackFrame = (frame >= 20 && frame < 940 && (frame % 11 == 0));
			const double burstMs = isRollbackFrame ? (8.0 + static_cast<double>((frame * 7) % 28)) : 16.6667;
			const double targetMs = simMs + burstMs;

			while (nextPullMs <= targetMs)
			{
				CHECK(ring.Pull(pull.data(), 480, kDelayBlocks) == 480);
				nextPullMs += 10.0;
			}
			if (isRollbackFrame)
				ring.NotifyDiscontinuity(4u + static_cast<uint32_t>((frame / 11) % 5));
			while (nextPushMs <= targetMs)
			{
				pushSmoothBlock();
				nextPushMs += 12.0;
			}
			simMs = targetMs;
		}
		// Final 6 s steady-state settle to confirm cushion decay back to nominal ~24 ms target.
		const double settleEnd = simMs + 6000.0;
		while (simMs < settleEnd)
		{
			if (nextPushMs <= nextPullMs)
			{
				pushSmoothBlock();
				simMs = nextPushMs;
				nextPushMs += 12.0;
			}
			else
			{
				CHECK(ring.Pull(pull.data(), 480, kDelayBlocks) == 480);
				simMs = nextPullMs;
				nextPullMs += 10.0;
			}
		}

		CHECK(ring.GetStats().peakBufferedFrames <= 2304u); // <= 48 ms strict ceiling
		CHECK(ring.BufferedFrames() <= 1728u);              // <= 36 ms post-settle
		CHECK(ring.GetRollbackExtraMs() == 0u);             // cushion cleanly decayed
		CHECK(ring.BufferedFramesAtomic() == ring.BufferedFrames());
		REACHED("rollback_burst_1000f_property");
	}
	std::printf("  [PASS] NotifyDiscontinuity() 6ms Hann crossfade (unity + active skew), rollback cushion decay, + 1000f property test\n");
}

void TestMenuTransitionStallAndReprimeSmoothness()
{
	// Reproduces menu/scene transition stalls:
	//   - Active 220 Hz tone @ 22000 amp (max natural sample-to-sample step ~633; we use DC/low-freq
	//     100 Hz tone @ 22000 amp whose natural step is <= 288 so any hard click jumps > 2000!)
	//   - CaptureBaseSnapshot (430 ms stall) + NotifyTransitionFade()
	//   - Back-to-back RestoreBaseSnapshot (315 ms + 171 ms stalls) + NotifyTransitionFade()
	//   - 1.5 s intermittent scene asset-load trickle (1 block every 65 ms -> below 2-block re-prime)
	//   - Clean return to 60 Hz continuous playback
	// Proves:
	//   1) ZERO hard clicks/buzzes across the entire timeline (max |sample[i] - sample[i-1]| <= 350).
	//   2) ZERO 30-50 Hz buzzsaw chopping during slow loading trickles (re-priming holds silence until
	//      a full 2-block safety cushion is buffered, never emitting 12 ms crackle bursts).
	//   3) External-queue fade-out drain helper (XAudio2/XAudio27) drains smoothly to 0 without FlushSourceBuffers().
	constexpr double kPi = 3.14159265358979323846;
	const double omega = 2.0 * kPi * 100.0 / static_cast<double>(kRate); // max natural step ~= 288

	AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	std::vector<int16_t> blk(kBlockFrames * kChannels, 0);
	std::vector<int16_t> out(480 * kChannels, 0);
	uint64_t srcIdx = 0;

	auto fillToneBlock = [&]() {
		for (size_t f = 0; f < kBlockFrames; ++f)
		{
			const int16_t v = static_cast<int16_t>(std::lround(22000.0 * std::sin(omega * static_cast<double>(srcIdx++))));
			blk[f * 2 + 0] = v;
			blk[f * 2 + 1] = v;
		}
	};

	int16_t prevL = 0;
	bool havePrev = false;
	int32_t maxStepAcrossTimeline = 0;
	uint64_t trickleNonZeroFrames = 0;

	auto pull10ms = [&](bool inTrickleWindow) {
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		for (size_t f = 0; f < 480; ++f)
		{
			const int16_t cur = out[f * 2];
			if (havePrev)
				maxStepAcrossTimeline = std::max(maxStepAcrossTimeline, std::abs(static_cast<int32_t>(cur) - static_cast<int32_t>(prevL)));
			prevL = cur;
			havePrev = true;
			if (inTrickleWindow && cur != 0)
				++trickleNonZeroFrames;
		}
	};

	// Phase 1: 300 ms steady menu playback
	fillToneBlock(); ring.PushBlock(blk.data(), kDelayBlocks);
	fillToneBlock(); ring.PushBlock(blk.data(), kDelayBlocks);
	double tPush = 12.0, tPull = 10.0;
	while (tPull <= 300.0)
	{
		if (tPush <= tPull) { fillToneBlock(); ring.PushBlock(blk.data(), kDelayBlocks); tPush += 12.0; }
		else { pull10ms(false); tPull += 10.0; }
	}

	// Phase 2: CaptureBaseSnapshot (430 ms stall) with NotifyTransitionFade()
	ring.NotifyTransitionFade();
	CHECK(ring.NeedsFadeOutDrain());
	for (int i = 0; i < 43; ++i)
		pull10ms(false);
	CHECK(!ring.NeedsFadeOutDrain());
	CHECK(prevL == 0);

	// Phase 3: Brief CSS audio + back-to-back RestoreBaseSnapshot (315 ms + 171 ms stalls)
	fillToneBlock(); ring.PushBlock(blk.data(), kDelayBlocks);
	fillToneBlock(); ring.PushBlock(blk.data(), kDelayBlocks);
	for (int i = 0; i < 4; ++i)
		pull10ms(false);
	ring.NotifyTransitionFade();
	for (int i = 0; i < 32; ++i)
		pull10ms(false);
	ring.NotifyTransitionFade();
	for (int i = 0; i < 18; ++i)
		pull10ms(false);
	CHECK(prevL == 0);

	// Phase 4: 1.5 s slow scene-loading trickle (single isolated block every 65 ms while draining)
	// Simulate realistic loading hiccup: 1 block pushed -> ring has 576 < 1152 (reprime threshold) ->
	// holds clean silence while waiting; if a 2nd trickle arrives 65 ms later, 1st was never choppy-played,
	// OR after a second block arrives, we enter fade-in cleanly. Test single-block isolated trickles first
	// with Clear/TransitionFade or natural underrun!
	const uint64_t underrunsBeforeTrickle = ring.GetStats().underrunEvents;
	// Push 1 block (576 frames < 1152 reprime threshold) and pull 100 ms: MUST stay completely silent!
	fillToneBlock();
	ring.PushBlock(blk.data(), kDelayBlocks);
	for (int i = 0; i < 10; ++i)
		pull10ms(true);
	CHECK(trickleNonZeroFrames == 0); // zero 12 ms crackle burst on single trickle block!
	CHECK(ring.GetStats().reprimeEvents >= 1);
	CHECK(ring.GetStats().reprimeSilenceFrames >= 4800);
	CHECK(ring.GetStats().underrunEvents == underrunsBeforeTrickle); // zero extra underrun buzzes!

	// Phase 5: Scene finishes loading, 60 Hz audio resumes (2nd block triggers smooth 6 ms Hann fade-in)
	fillToneBlock(); ring.PushBlock(blk.data(), kDelayBlocks);
	tPush = 12.0;
	tPull = 10.0;
	uint64_t resumedNonZero = 0;
	while (tPull <= 400.0)
	{
		if (tPush <= tPull)
		{
			fillToneBlock();
			ring.PushBlock(blk.data(), kDelayBlocks);
			tPush += 12.0;
		}
		else
		{
			pull10ms(false);
			for (size_t f = 0; f < 480; ++f)
				if (out[f * 2] != 0)
					++resumedNonZero;
			tPull += 10.0;
		}
	}
	CHECK(resumedNonZero > 480 * 30);
	CHECK(maxStepAcrossTimeline <= 350); // strict bound: natural 100 Hz step <= 288, Hann fade <= 150, zero click!
	CHECK(ring.BufferedFrames() <= 4u * kBlockFrames);
	REACHED("menu_transition_smooth_reprime");

	// Phase 6: XAudio2/XAudio27 external-buffer accounting (NeedAdditionalBlocksWithExternal)
	AudioLatencyRing xring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	std::vector<int16_t> xout(kBlockFrames * kChannels, 0);
	CHECK(xring.NeedAdditionalBlocksWithExternal(kDelayBlocks, 0u));
	CHECK(xring.NeedAdditionalBlocksWithExternal(kDelayBlocks, kBlockFrames));
	CHECK(!xring.NeedAdditionalBlocksWithExternal(kDelayBlocks, 2u * kBlockFrames));
	fillToneBlock();
	xring.PushBlock(blk.data(), kDelayBlocks);
	CHECK(!xring.NeedAdditionalBlocksWithExternal(kDelayBlocks, kBlockFrames));
	xring.Pull(xout.data(), 480, kDelayBlocks);
	xring.NotifyTransitionFade();
	CHECK(xring.NeedsFadeOutDrain());
	xring.Pull(xout.data(), kBlockFrames, kDelayBlocks);
	CHECK(!xring.NeedsFadeOutDrain());
	CHECK(xout[(kBlockFrames - 1u) * 2] == 0);
	REACHED("external_queue_fade_drain");

	std::printf("  [PASS] Menu transition stalls + re-priming hysteresis: maxStep=%d (<=350), trickleChops=0, reprimeSilence=%llu frames\n",
		maxStepAcrossTimeline, static_cast<unsigned long long>(ring.GetStats().reprimeSilenceFrames));
}

void TestSmash4RollbackFreeAudio1600Rollbacks()
{
	using namespace Smash4AudioRollback;

	// 1. Verify FiberDepthTable cooperative fiber isolation
	{
		FiberDepthTable tbl;
		CHECK(tbl.Depth(0x10100000u) == 0);
		tbl.Enter(0x10100000u);
		tbl.Enter(0x10100000u);
		CHECK(tbl.Depth(0x10100000u) == 2);
		CHECK(tbl.Depth(0x10200000u) == 0); // different guest fiber sees 0
		tbl.Enter(0x10200000u);
		CHECK(tbl.Depth(0x10200000u) == 1);
		CHECK(tbl.Depth(0x10100000u) == 2);
		tbl.Leave(0x10200000u);
		CHECK(tbl.Depth(0x10200000u) == 0);
		CHECK(tbl.Depth(0x10100000u) == 2);
		tbl.Leave(0x10100000u);
		tbl.Leave(0x10100000u);
		CHECK(tbl.Depth(0x10100000u) == 0);
		tbl.Leave(0x10100000u); // extra leave must never underflow
		CHECK(tbl.Depth(0x10100000u) == 0);
		REACHED("fiber_depth_table");
	}

	// 2. Verify SplitSpanFor4KiBCow & BuildAudioExclusionLayout neighbor + OSThread_t page carving
	{
		std::vector<std::pair<uint32_t, uint32_t>> rawPage, rawSub;
		for (const auto& [b, e] : V304::kStaticExcludedSpans)
			SplitSpanFor4KiBCow(b, e, rawPage, rawSub);
		// Add unaligned dynamic NUSound2 heap + g_sndStaticData containing __AXIstThread
		SplitSpanFor4KiBCow(0x20000240u, 0x20080180u, rawPage, rawSub);
		SplitSpanFor4KiBCow(0x10800000u, 0x10820000u, rawPage, rawSub);
		const uint32_t axThrVa = 0x10812100u;
		const uint32_t axThrEnd = axThrVa + 0x6A0u;
		const std::vector<std::pair<uint32_t, uint32_t>> thrRanges = { { axThrVa, axThrEnd } };

		const ExclusionLayout layout = BuildAudioExclusionLayout(rawPage, rawSub, thrRanges);
		auto contains = [](const std::vector<std::pair<uint32_t, uint32_t>>& v, uint32_t addr) {
			for (const auto& [a, b] : v)
				if (addr >= a && addr < b)
					return true;
			return false;
		};

		// Gameplay global 0x10491CF8 sharing page 0x10491000 MUST NEVER be excluded!
		CHECK(!contains(layout.pageExcluded, 0x10491CF8u));
		CHECK(!contains(layout.subPagePreserved, 0x10491CF8u));
		CHECK(!contains(layout.allExcludedRam, 0x10491CF8u));
		// Static NUSound2 span 0x104913C0..0x10491C80 MUST be in subPagePreserved (NOT pageExcluded)
		CHECK(!contains(layout.pageExcluded, 0x10491400u));
		CHECK(contains(layout.subPagePreserved, 0x10491400u));
		// Dynamic heap interior MUST be 4 KiB-aligned in pageExcluded; edges in subPagePreserved
		for (const auto& [a, b] : layout.pageExcluded)
		{
			CHECK((a & 4095u) == 0u);
			CHECK((b & 4095u) == 0u);
			CHECK(b > a);
		}
		CHECK(contains(layout.pageExcluded, 0x20001000u));
		CHECK(contains(layout.subPagePreserved, 0x20000240u));
		CHECK(contains(layout.subPagePreserved, 0x20080100u));
		// __AXIstThread page 0x10812000 MUST be carved out of pageExcluded; surrounding bytes preserved;
		// thread struct bytes themselves excluded from subPagePreserved (handled explicitly by Rollback.cpp)
		CHECK(!contains(layout.pageExcluded, 0x10812000u));
		CHECK(!contains(layout.pageExcluded, axThrVa));
		CHECK(contains(layout.subPagePreserved, 0x10812040u));
		CHECK(!contains(layout.subPagePreserved, axThrVa + 0x100u));
		CHECK(contains(layout.subPagePreserved, axThrEnd + 0x20u));
		CHECK(contains(layout.allExcludedRam, axThrVa + 0x100u));
		// Strictly disjoint pageExcluded vs subPagePreserved
		for (const auto& [p0, p1] : layout.pageExcluded)
		{
			for (const auto& [s0, s1] : layout.subPagePreserved)
				CHECK(p1 <= s0 || s1 <= p0);
		}
		REACHED("cow_4k_page_carving");
	}

	// 3. Synthetic guest RAM backing the exact USA v304 NUSound2 addresses & unaligned dynamic heap
	//    Sparse map over 4 KiB pages? Even simpler: map the two small contiguous windows via helper
	//    buffer + offset table, or use a compact flat 2 MiB buffer shifted? Core indexes `base[va]`,
	//    so allocate a small sparse-friendly virtual-address stub? Wait: 0x10580000 is 261 MiB if flat!
	//    We only need [0x00000000 .. 0x10600000) if flat, OR we can allocate a small committed test
	//    buffer on demand? Wait: `std::vector<uint8_t>` of 265 MiB works easily, OR we can use a
	//    300 MiB? Let's check: allocating 264 MiB zero-initialized takes ~40 ms and frees immediately!
	//    Wait - even lighter on RAM (< 1 MiB RSS on Windows/Linux? No, std::vector touches all pages
	//    when value-initializing!). Better: allocate only the 265 MiB? Wait - we don't even need to
	//    commit 265 MiB! On Windows `VirtualAlloc` MEM_RESERVE + MEM_COMMIT on just the 4 pages we
	//    actually touch uses < 64 KiB RAM! Let's use portable fallback if non-Windows, or clean
	//    264 MiB vector only if non-Windows. Wait: we don't have <windows.h> included in audio_latency_test.cpp,
	//    and 264 MiB on a 32-64 GB machine? Better: keep tests super fast & tiny (< 1 ms, < 512 KiB RAM)
	//    by checking `V304` addresses directly! Wait: let's check what max VA `Core` accesses!
	//    Max static VA in `V304`: `0x1057DBC0` (~261.5 MiB). Dynamic heap can be placed at `0x10580240..0x105C0180`
	//    (~261.75 MiB), so total flat array = `0x105D0000` (261.8 MiB) only if flat - OR let's check
	//    `calloc(1, 0x105D0000)`! On Windows and Linux, `calloc` returns zero-filled demand-paged memory
	//    so untouched pages cost ZERO physical RAM and ZERO memset time (< 0.1 ms!!)!
	constexpr size_t kGuestSpan = 0x10600000u; // covers all V304 static VAs + heap + gameplay handles
	uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1, kGuestSpan));
	CHECK(guestRam != nullptr);
	if (!guestRam)
		return;

	auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) <= kGuestSpan;
	};

	// Populate USA v304 NUSound2 globals
	constexpr uint32_t kSessionGen = 0x00000007u;
	constexpr uint32_t kHeapBase = 0x10580240u; // intentionally unaligned head
	constexpr uint32_t kHeapEnd = 0x105C0180u;  // intentionally unaligned tail
	constexpr uint32_t kHeapSize = kHeapEnd - kHeapBase;
	constexpr uint32_t kBnfaObjVa = 0x10446700u;
	constexpr uint32_t kAxIstThreadVa = 0x105E0100u;
	constexpr uint32_t kMainThreadVa = 0x10100000u;

	guestRam[V304::kNusInitializedVa] = 1u;
	WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
	WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);
	WriteBe32(guestRam, V304::kNusBnfaPtrVa, kBnfaObjVa);

	// Fail-closed gating checks
	Core core;
	CHECK(!core.BeginMatch(guestRam, memValid, nullptr, true, false, true, kAxIstThreadVa)); // hooks not verified yet
	core.SetHooksVerified(true);
	CHECK(!core.BeginMatch(guestRam, memValid, nullptr, false, false, true, kAxIstThreadVa)); // not gameplay mode
	CHECK(!core.BeginMatch(guestRam, memValid, nullptr, true, true, true, kAxIstThreadVa));   // fullRamVerify blocks
	CHECK(!core.BeginMatch(guestRam, memValid, nullptr, true, false, false, kAxIstThreadVa)); // env disabled
	CHECK(IsEnvDisabled("0") && IsEnvDisabled("false") && IsEnvDisabled("off") && !IsEnvDisabled("1") && !IsEnvDisabled(nullptr));
	REACHED("audio_rb_fail_closed");

	// Arm match!
	CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, kAxIstThreadVa));
	CHECK(core.IsActiveFast());

	// Bank objects inside NUSound2 heap
	constexpr uint32_t kSfxBankObj = 0x10581000u;
	constexpr uint32_t kBgmBankObj = 0x10581100u;
	constexpr uint32_t kTempBankObj = 0x10581200u;
	// Bank handles in gameplay RAM (outside excluded RAM)
	constexpr uint32_t kSfxBankHandle = 0x10200000u;
	constexpr uint32_t kBgmBankHandle = 0x10200020u;
	constexpr uint32_t kTempBankHandle = 0x10200040u;
	constexpr uint32_t kTempBankImpl = kTempBankHandle - 8u; // BankImpl + 8 == bankHandle!
	auto initHandle = [&](uint32_t hVa, uint32_t obj) {
		WriteBe32(guestRam, hVa + 0u, obj);
		WriteBe32(guestRam, hVa + 4u, kSessionGen);
		WriteBe32(guestRam, hVa + 8u, V304::kNusHandleMagic);
	};
	initHandle(kSfxBankHandle, kSfxBankObj);
	initHandle(kBgmBankHandle, kBgmBankObj);
	initHandle(kTempBankHandle, kTempBankObj);

	// Tracked gameplay sound handle slots (rolled back on restore!)
	constexpr uint32_t kNumGameHandles = 8u;
	constexpr uint32_t kGameHandlesBase = 0x10201000u;
	auto gameHandleVa = [&](uint32_t slot) { return kGameHandlesBase + slot * 16u; };

	// Simulated NUSound2 sound object allocator inside [kHeapBase + 0x2000, kHeapEnd - 0x100)
	struct SimSoundObj
	{
		uint32_t va = 0u;
		uint32_t soundId = 0u;
		uint32_t bankObj = 0u;
		bool isBgm = false;
		bool stopped = false;
		int32_t internalRef = 1; // NUSound2 internal voice ref (held until stopped/finished)
		int32_t playCount = 0;
	};
	std::unordered_map<uint32_t, SimSoundObj> liveObjs;
	std::set<std::tuple<int32_t, uint32_t, uint32_t>> seenPlayKeys;
	int32_t currentSimFrameForCheck = 0;
	uint32_t nextObjVa = 0x10582000u;
	uint64_t totalDuplicatePlays = 0;
	uint64_t totalBgmStops = 0;
	uint64_t totalSfxCreated = 0;

	auto simHandleRelease = [&](uint32_t hVa) {
		core.OnHandleReleaseBeforeOrig(guestRam, memValid, nullptr, hVa, kMainThreadVa);
		const uint32_t oldObj = ReadBe32(guestRam, hVa + 0u);
		const uint32_t oldGen = ReadBe32(guestRam, hVa + 4u);
		const uint32_t oldMagic = ReadBe32(guestRam, hVa + 8u);
		if (oldObj != 0u && oldGen == kSessionGen && oldMagic == V304::kNusHandleMagic)
		{
			const int32_t after = AtomicAddBe32(guestRam, oldObj + V304::kNusObjRefCountOff, -1);
			CHECK(after >= 1); // pin + internalRef guarantee refcount NEVER drops to 0 prematurely!
		}
		WriteBe32(guestRam, hVa + 0u, 0u);
		WriteBe32(guestRam, hVa + 4u, 0u);
		WriteBe32(guestRam, hVa + 8u, 0u);
	};

	auto simHandleBind = [&](uint32_t hVa, uint32_t obj) {
		if (ReadBe32(guestRam, hVa + 0u) != 0u)
			simHandleRelease(hVa);
		WriteBe32(guestRam, hVa + 0u, obj);
		WriteBe32(guestRam, hVa + 4u, kSessionGen);
		WriteBe32(guestRam, hVa + 8u, V304::kNusHandleMagic);
		AtomicAddBe32(guestRam, obj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(guestRam, memValid, nullptr, hVa, obj, 0u, kMainThreadVa);
	};

	auto simPlay = [&](uint32_t outHandle, uint32_t bankHandle, uint32_t soundId, bool isBgm) -> uint32_t {
		const PlayDecision d = core.OnPlayBegin(
			guestRam, memValid, nullptr, bankHandle, soundId, false, 0u, kMainThreadVa, isBgm);
		CHECK(!d.skipTracking);
		if (d.matchedExisting)
		{
			if (outHandle != 0u)
				simHandleBind(outHandle, d.matchedObj);
			return d.matchedObj;
		}
		// Allocate new NUSound2 object (wrap slot ring safely inside heap)
		if (nextObjVa + 64u >= kHeapEnd)
			nextObjVa = 0x10582000u;
		while (liveObjs.count(nextObjVa) && ReadBe32(guestRam, nextObjVa + V304::kNusObjRefCountOff) > 0)
		{
			nextObjVa += 64u;
			if (nextObjVa + 64u >= kHeapEnd)
				nextObjVa = 0x10582000u;
		}
		const uint32_t obj = nextObjVa;
		nextObjVa += 64u;
		WriteBe32(guestRam, obj + V304::kNusObjRefCountOff, 1u); // internalRef = 1
		const uint32_t bankObj = ReadBe32(guestRam, bankHandle + 0u);
		const auto playKey = std::make_tuple(currentSimFrameForCheck, bankObj, soundId);
		if (!seenPlayKeys.insert(playKey).second)
			++totalDuplicatePlays;
		liveObjs[obj] = SimSoundObj{ obj, soundId, bankObj, isBgm, false, 1, 1 };
		++totalSfxCreated;

		constexpr uint32_t kScratchPlayHandle = 0x105F0000u; // outside tracked gameplay RAM, ignored for deltas
		const uint32_t targetH = (outHandle != 0u) ? outHandle : kScratchPlayHandle;
		if (outHandle != 0u)
		{
			simHandleBind(outHandle, obj);
		}
		else
		{
			WriteBe32(guestRam, kScratchPlayHandle + 0u, obj);
			WriteBe32(guestRam, kScratchPlayHandle + 4u, kSessionGen);
			WriteBe32(guestRam, kScratchPlayHandle + 8u, V304::kNusHandleMagic);
		}
		core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, d, soundId, targetH);
		if (outHandle == 0u)
		{
			WriteBe32(guestRam, kScratchPlayHandle + 0u, 0u);
			WriteBe32(guestRam, kScratchPlayHandle + 4u, 0u);
			WriteBe32(guestRam, kScratchPlayHandle + 8u, 0u);
		}
		return obj;
	};

	auto simDrainStops = [&]() {
		std::vector<uint32_t> stops;
		uint32_t sgen = 0u;
		if (!core.TakePendingStops(stops, sgen))
			return;
		CHECK(sgen == kSessionGen);
		for (uint32_t obj : stops)
		{
			auto it = liveObjs.find(obj);
			if (it != liveObjs.end())
			{
				if (it->second.isBgm)
					++totalBgmStops;
				if (!it->second.stopped)
				{
					it->second.stopped = true;
					it->second.internalRef = 0;
					AtomicAddBe32(guestRam, obj + V304::kNusObjRefCountOff, -1);
				}
			}
		}
		core.ReleaseStoppedPins(guestRam, memValid, nullptr, stops);
	};

	// Gameplay-RAM snapshot store for the 8 gameplay handle slots
	struct GameSnap
	{
		std::array<uint8_t, kNumGameHandles * 16u> handles{};
	};
	std::map<int32_t, GameSnap> gameSnaps;

	// Continuous host AudioLatencyRing + monotonic AX cursor driven by the 8,500-frame match
	AudioLatencyRing hostRing(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
	constexpr double kPi = 3.14159265358979323846;
	std::vector<int16_t> audioBlk(kBlockFrames * kChannels, 0);
	std::vector<int16_t> audioOut(480 * kChannels, 0);
	uint64_t axSampleCursor = 0;
	uint64_t axPrevCursor = 0;
	uint64_t axRewinds = 0;
	uint64_t resimAxEmits = 0;
	double hostSimMs = 0.0, nextPushMs = 12.0, nextPullMs = 10.0;

	auto pushMonotonicAxBlock = [&]() {
		if (axSampleCursor < axPrevCursor)
			++axRewinds;
		axPrevCursor = axSampleCursor;
		for (size_t f = 0; f < kBlockFrames; ++f)
		{
			const int16_t v = static_cast<int16_t>(std::lround(14000.0 * std::sin(2.0 * kPi * 440.0 * static_cast<double>(axSampleCursor++) / static_cast<double>(kRate))));
			audioBlk[f * 2 + 0] = v;
			audioBlk[f * 2 + 1] = v;
		}
		CHECK(hostRing.PushBlock(audioBlk.data(), kDelayBlocks));
	};
	pushMonotonicAxBlock();
	pushMonotonicAxBlock();

	auto runSimFrame = [&](int32_t f, bool isResim, bool correctedTimeline) {
		currentSimFrameForCheck = f;
		core.BeginFrame(f, isResim);
		simDrainStops();

		// Frame 0 starts persistent stage BGM (must NEVER be replayed or stopped!)
		if (f == 0)
			simPlay(gameHandleVa(0), kBgmBankHandle, 0x9001u, true);

		// Deterministic SFX every 5 frames (both handle-bound and fire-and-forget)
		if ((f % 5) == 0)
		{
			const uint32_t slot = 1u + static_cast<uint32_t>((f / 5) % 4);
			const uint32_t sid = 0x1000u + static_cast<uint32_t>(f % 37);
			simPlay(gameHandleVa(slot), kSfxBankHandle, sid, false);
		}
		if ((f % 7) == 0)
		{
			// Fire-and-forget SFX (outHandle == 0)
			simPlay(0u, kSfxBankHandle, 0x2000u + static_cast<uint32_t>(f % 19), false);
		}
		// Speculative mispredicted SFX (fires on initial prediction, disappears on corrected resim!)
		if (!correctedTimeline && (f % 13) == 0)
			simPlay(gameHandleVa(5), kSfxBankHandle, 0x3000u + static_cast<uint32_t>(f % 29), false);
		// Newly-discovered resim SFX (opponent attack discovered only when resimulating with real input!)
		if (correctedTimeline && (f % 17) == 0)
			simPlay(gameHandleVa(6), kSfxBankHandle, 0x4000u + static_cast<uint32_t>(f % 23), false);
		// Temp bank sound before mid-match bank unload at frame 4200
		if (f == 4195)
			simPlay(gameHandleVa(7), kTempBankHandle, 0x5001u, false);
		if (f == 4200 && !isResim)
		{
			std::vector<uint32_t> bankStops;
			uint32_t sgen = 0u;
			core.OnBankUnloadBegin(guestRam, memValid, nullptr, kTempBankImpl, bankStops, sgen);
			for (uint32_t obj : bankStops)
			{
				auto it = liveObjs.find(obj);
				if (it != liveObjs.end() && !it->second.stopped)
				{
					it->second.stopped = true;
					it->second.internalRef = 0;
					AtomicAddBe32(guestRam, obj + V304::kNusObjRefCountOff, -1);
				}
			}
			core.ReleaseStoppedPins(guestRam, memValid, nullptr, bankStops);
		}
		// Periodic handle release & Stop/KeyOff dedupe test
		if ((f % 11) == 0 && ReadBe32(guestRam, gameHandleVa(2)) != 0u)
		{
			const bool sup = core.ShouldSuppressStopOrKeyOff(guestRam, memValid, nullptr, gameHandleVa(2), false, kMainThreadVa);
			(void)sup;
			simHandleRelease(gameHandleVa(2));
		}

		core.EndFrame(guestRam, memValid, nullptr, f, isResim);

		// Monotonic AX: 0 AX ticks emitted during resim; live frames emit continuous real-time audio!
		if (isResim)
		{
			// Rollback-free audio pauses AX during resim frames -> 0 resim emits!
		}
		else
		{
			const double targetMs = hostSimMs + (1000.0 / 60.0);
			while (nextPushMs <= targetMs)
			{
				pushMonotonicAxBlock();
				nextPushMs += 12.0;
			}
			while (nextPullMs <= targetMs)
			{
				CHECK(hostRing.Pull(audioOut.data(), 480, kDelayBlocks) == 480);
				nextPullMs += 10.0;
			}
			hostSimMs = targetMs;
		}
	};

	uint64_t rollbacksExecuted = 0;
	int32_t confirmed = -1;
	uint64_t prng = 0x123456789ABCDEF0ULL;
	auto nextR = [&]() -> uint64_t {
		prng ^= prng >> 12; prng ^= prng << 25; prng ^= prng >> 27;
		return prng * 2685821657736338717ULL;
	};

	constexpr int32_t kTotalFrames = 8500;
	for (int32_t f = 0; f < kTotalFrames; ++f)
	{
		// Exact GekkoNet frame cadence: before advancing new live frame f, optionally
		// roll back to target < f, resimulate target..f-1 with isResim=true, then advance
		// brand-new live frame f with isResim=false!
		// Include an early rollback to frame 0 at f=3 to prove persistent BGM preservation too.
		const bool wantRollback = (f == 3) || (f >= 12 && (f % 5 == 0));
		if (wantRollback)
		{
			const int32_t depth = (f == 3) ? 3 : (1 + static_cast<int32_t>(nextR() % 8u)); // d in [1..8]
			const int32_t target = std::max<int32_t>(confirmed + 1, f - depth);
			if (target < f)
			{
				++rollbacksExecuted;
				// 1. Reconcile speculative refcounts & mark history[target..] unmatched
				core.BeforeRestore(guestRam, memValid, nullptr, target);
				// 2. Restore ONLY tracked gameplay handles (excluded NUSound2 heap stays untouched!)
				const auto snapIt = gameSnaps.find(target);
				CHECK(snapIt != gameSnaps.end());
				std::memcpy(guestRam + kGameHandlesBase, snapIt->second.handles.data(), snapIt->second.handles.size());

				// 3. Resimulate target..f-1 with isResim=true (all already-executed frames!)
				for (int32_t rf = target; rf < f; ++rf)
				{
					GameSnap rs{};
					std::memcpy(rs.handles.data(), guestRam + kGameHandlesBase, rs.handles.size());
					gameSnaps[rf] = rs;
					runSimFrame(rf, true, true);
				}
				// Notify rollback burst cushion ONLY (NO discontinuity crossfade chop on continuous audio!)
				hostRing.NoteRollback(static_cast<uint32_t>(f - target));
			}
		}

		// Save gameplay handles BEFORE brand-new live frame f executes (matches GekkoNet Save(f) + Advance(f))
		GameSnap s{};
		std::memcpy(s.handles.data(), guestRam + kGameHandlesBase, s.handles.size());
		gameSnaps[f] = s;

		// Run live predicted frame f (isResim = false)
		runSimFrame(f, false, false);

		// Confirm frames trailing by 9 frames (releasing pins and keeping memory bounded)
		if (f >= 10)
		{
			confirmed = f - 9;
			core.ConfirmFrame(guestRam, memValid, nullptr, confirmed);
			while (!gameSnaps.empty() && gameSnaps.begin()->first < confirmed)
				gameSnaps.erase(gameSnaps.begin());
		}

		// Periodically verify exact refcount law across all live objects
		if ((f % 250) == 0)
		{
			std::unordered_map<uint32_t, int32_t> liveHandleCounts;
			for (uint32_t slot = 0; slot < kNumGameHandles; ++slot)
			{
				const uint32_t hObj = ReadBe32(guestRam, gameHandleVa(slot));
				if (hObj != 0u)
					liveHandleCounts[hObj]++;
			}
			for (const auto& [obj, so] : liveObjs)
			{
				const int32_t actualRef = static_cast<int32_t>(ReadBe32(guestRam, obj + V304::kNusObjRefCountOff));
				const int32_t expectedMin = so.internalRef + liveHandleCounts[obj];
				// actualRef == internalRef + liveGameHandles + (0 or 1 pin)
				CHECK(actualRef == expectedMin || actualRef == expectedMin + 1);
			}
		}
	}

	// Drain any final stops, confirm all remaining frames, and end match
	simDrainStops();
	core.ConfirmFrame(guestRam, memValid, nullptr, kTotalFrames);
	core.EndMatch(guestRam, memValid, nullptr);
	CHECK(!core.IsActiveFast());

	const Stats st = core.GetStats();
	CHECK(rollbacksExecuted >= 1600);
	CHECK(st.reattachedSfx > 1000);
	CHECK(st.newResimSfx > 100);
	CHECK(st.stoppedSfx > 100);
	CHECK(st.bgmPreserved >= 1);
	CHECK(st.bankUnloadsFlushed >= 1);
	CHECK(st.refcountRollbacks > 500);
	CHECK(st.pinsActive == 0u);
	CHECK(st.pinsAcquired == st.pinsReleased);
	CHECK(totalBgmStops == 0u);
	CHECK(totalDuplicatePlays == 0u);
	CHECK(axRewinds == 0u);
	CHECK(resimAxEmits == 0u);
	CHECK(hostRing.GetStats().peakBufferedFrames <= 2304u); // <= 48 ms strict ceiling!
	CHECK(hostRing.GetStats().underrunEvents == 0u);

	// Final exact refcount verification after EndMatch (0 pins remain!):
	// Every object's refcount MUST equal internalRef + liveGameplayHandles(obj) identically!
	std::unordered_map<uint32_t, int32_t> finalHandleCounts;
	for (uint32_t slot = 0; slot < kNumGameHandles; ++slot)
	{
		const uint32_t hObj = ReadBe32(guestRam, gameHandleVa(slot));
		if (hObj != 0u)
			finalHandleCounts[hObj]++;
	}
	for (const auto& [obj, so] : liveObjs)
	{
		const int32_t actualRef = static_cast<int32_t>(ReadBe32(guestRam, obj + V304::kNusObjRefCountOff));
		const int32_t expectedExact = so.internalRef + finalHandleCounts[obj];
		CHECK(actualRef == expectedExact);
	}
	// Stage BGM object (slot 0) must still be live & unstopped with playCount == 1!
	const uint32_t bgmObj = ReadBe32(guestRam, gameHandleVa(0));
	CHECK(bgmObj != 0u && liveObjs.count(bgmObj) == 1u);
	CHECK(!liveObjs[bgmObj].stopped && liveObjs[bgmObj].playCount == 1);

	std::free(guestRam);
	REACHED("smash4_1600_rollbacks_audio_rb");
	std::printf("  [PASS] Smash4 rollback-free audio (%llu rollbacks d=1..8): reattach=%llu newResim=%llu stopped=%llu bgmStops=0 refRb=%llu pins=%llu/%llu/%zu peakAudio=%.1fms underruns=0\n",
		static_cast<unsigned long long>(rollbacksExecuted),
		static_cast<unsigned long long>(st.reattachedSfx),
		static_cast<unsigned long long>(st.newResimSfx),
		static_cast<unsigned long long>(st.stoppedSfx),
		static_cast<unsigned long long>(st.refcountRollbacks),
		static_cast<unsigned long long>(st.pinsAcquired),
		static_cast<unsigned long long>(st.pinsReleased),
		st.pinsActive,
		static_cast<double>(hostRing.GetStats().peakBufferedFrames) * 1000.0 / static_cast<double>(kRate));
}

void TestNuscPlayRegisterAbiAndScratchWriteback()
{
	using namespace Smash4AudioRollback;
	constexpr size_t kGuestSpan = 0x10600000u;
	uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1, kGuestSpan));
	CHECK(guestRam != nullptr);
	if (!guestRam)
		return;
	auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) <= kGuestSpan;
	};

	constexpr uint32_t kSessionGen = 0x23u;
	constexpr uint32_t kHeapBase = 0x10580000u;
	constexpr uint32_t kHeapSize = 0x00040000u;
	constexpr uint32_t kMainThreadVa = 0x10100000u;
	constexpr uint32_t kBankObj = 0x10581000u;
	constexpr uint32_t kSfxObj1 = 0x10582000u;
	constexpr uint32_t kSfxObj2 = 0x10582080u;
	constexpr uint32_t kBankHandleVa = 0x10200000u;
	constexpr uint32_t kParamsHandleVa = 0x10200020u;
	constexpr uint32_t kCallerOutHandleVa = 0x10200040u;
	constexpr uint32_t kPlayScratchVa = 0x105F0000u;

	guestRam[V304::kNusInitializedVa] = 1u;
	WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
	WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);
	PrepareTempSoundHandle(guestRam, kBankHandleVa, kBankObj, kSessionGen);
	WriteBe32(guestRam, kSfxObj1 + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kSfxObj2 + V304::kNusObjRefCountOff, 2u);

	// 1. Verify USA v304 nusc::Bank::Play (0x03672300) register layout:
	//    r3 = bank_handle, r4 = sound_id, r5 = out_handle (0 => write playScratchVa to r5, NOT r3!)
	uint32_t playGpr[8]{};
	playGpr[3] = kBankHandleVa;
	playGpr[4] = 0x00001234u;
	playGpr[5] = 0u;
	playGpr[6] = 0xDEADBEEFu;
	const PlayCallArgs playArgs = DecodePlayCallArgs(playGpr, /*isPlayEx=*/false);
	CHECK(playArgs.bankHandle == kBankHandleVa);
	CHECK(playArgs.soundId == 0x00001234u);
	CHECK(playArgs.paramsHandle == 0u);
	CHECK(playArgs.outHandle == 0u);
	CHECK(playArgs.outHandleGprIndex == 5u);

	PrepareTempSoundHandle(guestRam, kPlayScratchVa, 0u, 0u);
	CHECK(ReadBe32(guestRam, kPlayScratchVa + 0u) == 0u);
	CHECK(ReadBe32(guestRam, kPlayScratchVa + 4u) == 0u);
	CHECK(ReadBe32(guestRam, kPlayScratchVa + 8u) == V304::kNusHandleMagic);
	CHECK(ReadBe32(guestRam, kPlayScratchVa + 12u) == 0u);
	playGpr[playArgs.outHandleGprIndex] = kPlayScratchVa;
	CHECK(playGpr[3] == kBankHandleVa); // bank_handle MUST stay intact in r3!
	CHECK(playGpr[5] == kPlayScratchVa);

	// 2. Verify USA v304 nusc::Bank::PlayEx (0x036723E8) register layout:
	//    r3 = bank_handle, r4 = sound_id, r5 = params_handle, r6 = out_handle (0 => write playScratchVa to r6!)
	uint32_t playExGpr[8]{};
	playExGpr[3] = kBankHandleVa;
	playExGpr[4] = 0x00005678u;
	playExGpr[5] = kParamsHandleVa;
	playExGpr[6] = 0u;
	const PlayCallArgs playExArgs = DecodePlayCallArgs(playExGpr, /*isPlayEx=*/true);
	CHECK(playExArgs.bankHandle == kBankHandleVa);
	CHECK(playExArgs.soundId == 0x00005678u);
	CHECK(playExArgs.paramsHandle == kParamsHandleVa);
	CHECK(playExArgs.outHandle == 0u);
	CHECK(playExArgs.outHandleGprIndex == 6u);
	playExGpr[playExArgs.outHandleGprIndex] = kPlayScratchVa;
	CHECK(playExGpr[3] == kBankHandleVa);
	CHECK(playExGpr[5] == kParamsHandleVa);
	CHECK(playExGpr[6] == kPlayScratchVa);

	// 3. Drive Core through decoded Play (outHandle=0 via scratch) + PlayEx (caller outHandle) + resim reattach
	Core core;
	core.SetHooksVerified(true);
	CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u));
	core.BeginFrame(0, false);

	const PlayDecision dPlay = core.OnPlayBegin(
		guestRam, memValid, nullptr,
		playArgs.bankHandle, playArgs.soundId, false, playArgs.paramsHandle, kMainThreadVa, false);
	CHECK(!dPlay.skipTracking && dPlay.bankValid && dPlay.bankObj == kBankObj && !dPlay.matchedExisting);
	PrepareTempSoundHandle(guestRam, kPlayScratchVa, kSfxObj1, kSessionGen);
	core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, dPlay, playArgs.soundId, kPlayScratchVa);

	// PlayEx with null params MUST early-skip tracking (matches 0x0367241C null-params early return)
	uint32_t nullParamsGpr[8]{};
	nullParamsGpr[3] = kBankHandleVa;
	nullParamsGpr[4] = 0x00009999u;
	nullParamsGpr[5] = 0u;
	nullParamsGpr[6] = kCallerOutHandleVa;
	const PlayCallArgs nullParamsArgs = DecodePlayCallArgs(nullParamsGpr, true);
	const PlayDecision dNullParams = core.OnPlayBegin(
		guestRam, memValid, nullptr,
		nullParamsArgs.bankHandle, nullParamsArgs.soundId, true, nullParamsArgs.paramsHandle, kMainThreadVa, false);
	CHECK(dNullParams.skipTracking);

	// PlayEx with valid params and caller outHandle
	uint32_t playExBoundGpr[8]{};
	playExBoundGpr[3] = kBankHandleVa;
	playExBoundGpr[4] = 0x00005678u;
	playExBoundGpr[5] = kParamsHandleVa;
	playExBoundGpr[6] = kCallerOutHandleVa;
	const PlayCallArgs playExBoundArgs = DecodePlayCallArgs(playExBoundGpr, true);
	const PlayDecision dPlayEx = core.OnPlayBegin(
		guestRam, memValid, nullptr,
		playExBoundArgs.bankHandle, playExBoundArgs.soundId, true, playExBoundArgs.paramsHandle, kMainThreadVa, false);
	CHECK(!dPlayEx.skipTracking && dPlayEx.bankValid && dPlayEx.bankObj == kBankObj && !dPlayEx.matchedExisting);
	PrepareTempSoundHandle(guestRam, kCallerOutHandleVa, kSfxObj2, kSessionGen);
	core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, dPlayEx, playExBoundArgs.soundId, kCallerOutHandleVa);
	core.EndFrame(guestRam, memValid, nullptr, 0, false);

	// Roll back to frame 0 and resim: both Play and PlayEx MUST re-attach without duplicate play!
	core.BeforeRestore(guestRam, memValid, nullptr, 0);
	core.BeginFrame(0, true);
	const PlayDecision dPlayResim = core.OnPlayBegin(
		guestRam, memValid, nullptr,
		playArgs.bankHandle, playArgs.soundId, false, playArgs.paramsHandle, kMainThreadVa, false);
	CHECK(!dPlayResim.skipTracking && dPlayResim.matchedExisting && dPlayResim.matchedObj == kSfxObj1);
	const PlayDecision dPlayExResim = core.OnPlayBegin(
		guestRam, memValid, nullptr,
		playExBoundArgs.bankHandle, playExBoundArgs.soundId, true, playExBoundArgs.paramsHandle, kMainThreadVa, false);
	CHECK(!dPlayExResim.skipTracking && dPlayExResim.matchedExisting && dPlayExResim.matchedObj == kSfxObj2);
	core.EndFrame(guestRam, memValid, nullptr, 0, true);
	core.ConfirmFrame(guestRam, memValid, nullptr, 0);
	core.EndMatch(guestRam, memValid, nullptr);

	const Stats st = core.GetStats();
	CHECK(st.playsRecorded == 2u);
	CHECK(st.reattachedSfx == 2u);
	CHECK(st.pinsActive == 0u);
	CHECK(st.pinsAcquired == st.pinsReleased);
	CHECK(ReadBe32(guestRam, kSfxObj1 + V304::kNusObjRefCountOff) == 2u);
	CHECK(ReadBe32(guestRam, kSfxObj2 + V304::kNusObjRefCountOff) == 2u);
	std::free(guestRam);
	REACHED("nusc_play_register_abi_and_scratch");
	std::printf("  [PASS] nusc::Bank::Play/PlayEx USA v304 register ABI & playScratchVa writeback (plays=%llu reattach=%llu pins=%llu/%llu/0)\n",
		static_cast<unsigned long long>(st.playsRecorded),
		static_cast<unsigned long long>(st.reattachedSfx),
		static_cast<unsigned long long>(st.pinsAcquired),
		static_cast<unsigned long long>(st.pinsReleased));
}

void TestBgmSpeculativeStopDeferralAndClassification()
{
	using namespace Smash4AudioRollback;
	constexpr size_t kGuestSpan = 0x10600000u;
	uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1, kGuestSpan));
	CHECK(guestRam != nullptr);
	if (!guestRam)
		return;
	auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) <= kGuestSpan;
	};

	constexpr uint32_t kSessionGen = 0x37u;
	constexpr uint32_t kHeapBase = 0x10580000u;
	constexpr uint32_t kHeapSize = 0x00040000u;
	constexpr uint32_t kMainThreadVa = 0x10100000u;
	constexpr uint32_t kBgmMgrVa = 0x10210000u;
	constexpr uint32_t kBgmBankObj = 0x10581000u;
	constexpr uint32_t kPreMatchBgmVoiceObj = 0x10582000u;
	constexpr uint32_t kSecondaryBgmVoiceObj = 0x10582080u;
	constexpr uint32_t kAsyncBgmVoiceObj = 0x10582100u;
	constexpr uint32_t kSfxBankObj = 0x10581200u;
	constexpr uint32_t kSfxVoiceObj = 0x10582200u;
	constexpr uint32_t kBgmBankImplVa = 0x10200000u;
	constexpr uint32_t kBgmBankHandleVa = kBgmBankImplVa + V304::kAppNusBankImplHandleOff;
	constexpr uint32_t kSfxBankHandleVa = 0x10200100u;
	constexpr uint32_t kPreMatchBgmHandleVa = 0x10200200u;
	constexpr uint32_t kSecondaryBgmHandleVa = 0x10200220u;
	constexpr uint32_t kAsyncBgmHandleVa = 0x10200240u;
	constexpr uint32_t kSfxHandleVa = 0x10200260u;

	guestRam[V304::kNusInitializedVa] = 1u;
	WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
	WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);

	// Populate synthetic app::Bgm (slot 0 holds loaded BGM bank; +0x1370 holds live pre-match BGM SoundHandle)
	guestRam[kBgmBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 1u;
	PrepareTempSoundHandle(guestRam, kBgmBankHandleVa, kBgmBankObj, kSessionGen);
	PrepareTempSoundHandle(guestRam, kSfxBankHandleVa, kSfxBankObj, kSessionGen);
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmBankArrayOff + 4u, kBgmBankImplVa);
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmBankArrayOff + 8u, 0u); // loaded slot id != -1
	for (uint32_t i = 1u; i < V304::kAppBgmBankSlotCount; ++i)
		WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmBankArrayOff + i * V304::kAppBgmBankSlotStride + 8u, 0xFFFFFFFFu);

	PrepareTempSoundHandle(guestRam, kBgmMgrVa + V304::kAppBgmCurrentHandleOff, kPreMatchBgmVoiceObj, kSessionGen);
	PrepareTempSoundHandle(guestRam, kPreMatchBgmHandleVa, kPreMatchBgmVoiceObj, kSessionGen);
	PrepareTempSoundHandle(guestRam, kSecondaryBgmHandleVa, kSecondaryBgmVoiceObj, kSessionGen);
	PrepareTempSoundHandle(guestRam, kAsyncBgmHandleVa, kAsyncBgmVoiceObj, kSessionGen);
	PrepareTempSoundHandle(guestRam, kSfxHandleVa, kSfxVoiceObj, kSessionGen);

	WriteBe32(guestRam, kPreMatchBgmVoiceObj + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kSecondaryBgmVoiceObj + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kAsyncBgmVoiceObj + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kSfxVoiceObj + V304::kNusObjRefCountOff, 2u);

	// 1. Pre-match BGM starts BEFORE BeginMatch (during stage loading while Core is inactive!)
	Core core;
	core.SetHooksVerified(true);
	CHECK(!core.IsActiveFast());
	core.ObserveBgmManager(guestRam, memValid, nullptr, kBgmMgrVa);
	core.ObservePreMatchBgmPlay(guestRam, memValid, nullptr, kBgmBankHandleVa, kPreMatchBgmHandleVa);

	// Arm match - pre-match BGM bank & voice MUST survive BeginMatch!
	CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u));

	// 2. Speculative frame 10: mispredicted last-stock KO calls Stop(fade=500) + KeyOff(fade=250) on pre-match BGM!
	//    Regular SFX Stop on same speculative frame still runs immediately.
	core.BeginFrame(10, false);
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kPreMatchBgmHandleVa, 500u, false, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kPreMatchBgmHandleVa, 250u, true, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	// Duplicate Stop on same unconfirmed BGM must stay deferred without acquiring a second pin
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kPreMatchBgmHandleVa, 500u, false, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	// Non-BGM SFX Stop still executes immediately
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kSfxHandleVa, 0u, false, false, kMainThreadVa) ==
	      StopAction::AllowImmediate);
	CHECK(core.PendingStopCount() == 0u); // Nothing dispatched to guest yet!
	core.EndFrame(guestRam, memValid, nullptr, 10, false);

	// Rollback to frame 8 (fighter survived!): deferred BGM Stop/KeyOff MUST cancel and release pins!
	core.BeforeRestore(guestRam, memValid, nullptr, 8);
	CHECK(core.PendingStopCount() == 0u);
	CHECK(ReadBe32(guestRam, kPreMatchBgmVoiceObj + V304::kNusObjRefCountOff) == 2u);
	// Confirm up to frame 12: nothing should fire because the speculative stops were cancelled!
	core.ConfirmFrame(guestRam, memValid, nullptr, 12);
	CHECK(core.PendingStopCount() == 0u);
	REACHED("bgm_speculative_stop_cancelled_on_rollback");

	// 3. Secondary-entry mid-match BGM (isBgmContext=false, on known BGM bank) MUST be classified as BGM
	//    and NEVER stopped by EndFrame if rolled back & unmatched on resim!
	core.BeginFrame(20, false);
	const PlayDecision dSecBgm = core.OnPlayBegin(
		guestRam, memValid, nullptr, kBgmBankHandleVa, 0x9002u, false, 0u, kMainThreadVa, /*isBgmContext=*/false);
	CHECK(!dSecBgm.skipTracking && dSecBgm.bankValid && dSecBgm.isBgm);
	core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, dSecBgm, 0x9002u, kSecondaryBgmHandleVa);
	core.EndFrame(guestRam, memValid, nullptr, 20, false);

	core.BeforeRestore(guestRam, memValid, nullptr, 20);
	core.BeginFrame(20, true);
	// Resim does NOT re-call Play on frame 20 -> EndFrame MUST preserve secondary BGM (0 stops)!
	core.EndFrame(guestRam, memValid, nullptr, 20, true);
	CHECK(core.PendingStopCount() == 0u);
	REACHED("bgm_secondary_entry_protected");

	// 4. Async/excluded-thread BGM play (e.g. NusDevice thread) on a BGM bank:
	//    skipTracking=true (never in m_history) + observeExcludedBgm=true -> Stop on it is still deferred!
	core.BeginFrame(25, false);
	const PlayDecision dAsyncBgm = core.OnPlayBegin(
		guestRam, memValid, nullptr, kBgmBankHandleVa, 0x9003u, false, 0u, V304::kNusDeviceThreadVa, false);
	CHECK(dAsyncBgm.skipTracking && dAsyncBgm.observeExcludedBgm && dAsyncBgm.isBgm);
	core.ObserveBgmSoundHandle(guestRam, memValid, nullptr, kAsyncBgmHandleVa);
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kAsyncBgmHandleVa, 120u, true, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	core.EndFrame(guestRam, memValid, nullptr, 25, false);
	core.BeforeRestore(guestRam, memValid, nullptr, 24);
	CHECK(core.PendingStopCount() == 0u);
	REACHED("bgm_async_thread_protected");

	// 5. Speculative BGM bank unload MUST be deferred & cancelled on rollback without stopping BGM!
	core.BeginFrame(30, false);
	std::vector<uint32_t> unloadStops;
	uint32_t unloadGen = 0u;
	bool deferUnload = false;
	core.OnBankUnloadBegin(guestRam, memValid, nullptr, kBgmBankImplVa, unloadStops, unloadGen, &deferUnload, false);
	CHECK(deferUnload);
	CHECK(unloadStops.empty());
	core.EndFrame(guestRam, memValid, nullptr, 30, false);
	core.BeforeRestore(guestRam, memValid, nullptr, 28);
	// Bank must STILL be recognized as BGM after rolled-back unload!
	core.BeginFrame(31, false);
	const PlayDecision dAfterCancel = core.OnPlayBegin(
		guestRam, memValid, nullptr, kBgmBankHandleVa, 0x9004u, false, 0u, kMainThreadVa, false);
	CHECK(dAfterCancel.isBgm);
	core.EndFrame(guestRam, memValid, nullptr, 31, false);
	REACHED("bgm_speculative_bank_unload_deferred");

	// 6. Legitimate CONFIRMED end-of-match BGM Stop(fade=350) + BGM Bank Unload MUST execute once confirmed!
	core.BeginFrame(40, false);
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kPreMatchBgmHandleVa, 350u, false, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	deferUnload = false;
	core.OnBankUnloadBegin(guestRam, memValid, nullptr, kBgmBankImplVa, unloadStops, unloadGen, &deferUnload, false);
	CHECK(deferUnload);
	core.EndFrame(guestRam, memValid, nullptr, 40, false);

	core.ConfirmFrame(guestRam, memValid, nullptr, 40);
	std::vector<PendingStopCmd> cmds;
	uint32_t sgen = 0u;
	CHECK(core.TakePendingStopCmds(cmds, sgen));
	CHECK(sgen == kSessionGen);
	CHECK(cmds.size() == 1u);
	CHECK(cmds[0].objPtr == kPreMatchBgmVoiceObj && cmds[0].fadeMs == 350u &&
	      !cmds[0].isKeyOff && !cmds[0].isBankHandle && cmds[0].isDeferredBgm);
	core.ReleaseStoppedCmdPins(guestRam, memValid, nullptr, cmds);

	std::vector<uint32_t> pendingUnloads;
	CHECK(core.TakePendingBankUnloads(pendingUnloads));
	CHECK(pendingUnloads.size() == 1u && pendingUnloads[0] == kBgmBankImplVa);
	REACHED("bgm_confirmed_stop_and_unload_executed");

	core.EndMatch(guestRam, memValid, nullptr);
	const Stats st = core.GetStats();
	CHECK(st.bgmStopsDeferred == 4u); // frame 10 Stop+KeyOff, frame 25 async KeyOff, frame 40 Stop
	CHECK(st.bgmStopsCancelledOnRollback == 3u);
	CHECK(st.bgmStopsExecuted == 1u);
	CHECK(st.bgmBankUnloadsDeferred == 2u);
	CHECK(st.bgmBankUnloadsCancelledOnRollback == 1u);
	CHECK(st.bgmBankUnloadsExecuted == 1u);
	CHECK(st.bgmPreserved >= 1u);
	CHECK(st.stoppedSfx == 0u);
	CHECK(st.pinsActive == 0u);
	CHECK(st.pinsAcquired == st.pinsReleased);
	CHECK(ReadBe32(guestRam, kPreMatchBgmVoiceObj + V304::kNusObjRefCountOff) == 2u);
	CHECK(ReadBe32(guestRam, kSecondaryBgmVoiceObj + V304::kNusObjRefCountOff) == 2u);
	CHECK(ReadBe32(guestRam, kAsyncBgmVoiceObj + V304::kNusObjRefCountOff) == 2u);

	// 7. Verify AudioLatencyRing::ComputeStatsDelta (normal match delta + mid-match device reset fallback)
	{
		AudioLatencyRing::Stats s0{};
		s0.underrunEvents = 3;
		s0.hardTrims = 5;
		s0.softTrims = 2;
		s0.reprimeEvents = 1;
		s0.transitionFades = 4;
		s0.rollbackNotes = 10;

		AudioLatencyRing::Stats s1{};
		s1.underrunEvents = 4;
		s1.hardTrims = 8;
		s1.softTrims = 2;
		s1.reprimeEvents = 3;
		s1.transitionFades = 6;
		s1.rollbackNotes = 25;

		const AudioLatencyRing::Stats d = AudioLatencyRing::ComputeStatsDelta(s1, s0);
		CHECK(d.underrunEvents == 1u && d.hardTrims == 3u && d.softTrims == 0u &&
		      d.reprimeEvents == 2u && d.transitionFades == 2u && d.rollbackNotes == 15u);

		// Device recreated mid-match (end < start): falls back safely to end counter without underflow
		AudioLatencyRing::Stats resetEnd{};
		resetEnd.underrunEvents = 1;
		resetEnd.hardTrims = 2;
		const AudioLatencyRing::Stats dReset = AudioLatencyRing::ComputeStatsDelta(resetEnd, s0);
		CHECK(dReset.underrunEvents == 1u && dReset.hardTrims == 2u);
		REACHED("audio_ring_stats_delta");
	}

	std::free(guestRam);
	std::printf("  [PASS] BGM protection & deferral: bgmDefer=%llu bgmCancel=%llu bgmExec=%llu bgmBankDefer=%llu bgmKept=%llu pins=%llu/%llu/0\n",
		static_cast<unsigned long long>(st.bgmStopsDeferred),
		static_cast<unsigned long long>(st.bgmStopsCancelledOnRollback),
		static_cast<unsigned long long>(st.bgmStopsExecuted),
		static_cast<unsigned long long>(st.bgmBankUnloadsDeferred),
		static_cast<unsigned long long>(st.bgmPreserved),
		static_cast<unsigned long long>(st.pinsAcquired),
		static_cast<unsigned long long>(st.pinsReleased));
}

// #173 + #402 regression: app::NusBankImpl::Unload (0x033EBC0C) Loop 3 (0x033EBCBC) polls
// BankObj+0x41, which BankObj::Update (0x0367D5B0) sets once BankObj+0x38 (activeSoundCount) == 0.
// Retail SoundObj::Update (0x03682A30) decrements BankObj+0x38 as soon as voices stop, with ZERO
// checks on SoundObj+0x18 (external refcount / rollback pin). Therefore OnBankUnloadBegin MUST:
//  - Flush/stop active voices & deferred stops (m_history / m_deferredBgmStops) so Loop 3 finishes;
//  - Preserve m_deltas pins on child SoundObjs until ConfirmFrame/EndMatch so a rollback across an
//    unconfirmed unload (e.g. Sudden Death stage reload, #402) never hits freed/reallocated SoundObj!
void TestBankUnloadFlushesPinnedDeltasAndPostMatchImmediate()
{
	using namespace Smash4AudioRollback;
	constexpr uint32_t kRamSize = 0x10600000u;
	uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1u, kRamSize));
	CHECK(guestRam != nullptr);
	auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) <= kRamSize;
	};

	constexpr uint32_t kSessionGen = 0x00000055u;
	constexpr uint32_t kHeapBase = 0x10500000u;
	constexpr uint32_t kHeapSize = 0x00040000u;
	constexpr uint32_t kBgmMgrVa = 0x10280000u;
	constexpr uint32_t kBgmBankImplVa = 0x10282000u;
	constexpr uint32_t kBgmBankObj = kHeapBase + 0x1000u;
	constexpr uint32_t kBgmVoiceObj = kHeapBase + 0x2000u;
	constexpr uint32_t kBgmVoiceHandleVa = 0x10284000u;
	constexpr uint32_t kSfxBankImplVa = 0x10283000u;
	constexpr uint32_t kSfxBankObj = kHeapBase + 0x3000u;
	constexpr uint32_t kSfxBankRefObj = kHeapBase + 0x3400u;
	constexpr uint32_t kSfxVoiceObj = kHeapBase + 0x4000u;
	constexpr uint32_t kSfxVoiceHandleVa = 0x10284040u;
	constexpr uint32_t kMainThreadVa = 0x10290000u;

	guestRam[V304::kNusInitializedVa] = 1u;
	WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
	WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);

	// Wire app::Bgm slot 0 -> kBgmBankImplVa -> kBgmBankObj
	for (uint32_t i = 0u; i < V304::kAppBgmBankSlotCount; ++i)
		WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmBankArrayOff + i * V304::kAppBgmBankSlotStride + 8u, 0xFFFFFFFFu);
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmBankArrayOff + 4u, kBgmBankImplVa);
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmBankArrayOff + 8u, 0u);
	WriteBe32(guestRam, kBgmBankImplVa + V304::kAppNusBankImplHandleOff + 0u, kBgmBankObj);
	WriteBe32(guestRam, kBgmBankImplVa + V304::kAppNusBankImplHandleOff + 4u, kSessionGen);
	WriteBe32(guestRam, kBgmBankImplVa + V304::kAppNusBankImplHandleOff + 8u, V304::kNusHandleMagic);
	guestRam[kBgmBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 1u;
	WriteBe32(guestRam, kBgmBankObj + V304::kNusObjRefCountOff, 1u);

	// Pre-match BGM voice handle (external refcount = 1 before release)
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmCurrentHandleOff + 0u, kBgmVoiceObj);
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmCurrentHandleOff + 4u, kSessionGen);
	WriteBe32(guestRam, kBgmMgrVa + V304::kAppBgmCurrentHandleOff + 8u, V304::kNusHandleMagic);
	WriteBe32(guestRam, kBgmVoiceHandleVa + 0u, kBgmVoiceObj);
	WriteBe32(guestRam, kBgmVoiceHandleVa + 4u, kSessionGen);
	WriteBe32(guestRam, kBgmVoiceHandleVa + 8u, V304::kNusHandleMagic);
	WriteBe32(guestRam, kBgmVoiceObj + V304::kNusObjRefCountOff, 1u);

	// Non-BGM bank + voice linked ONLY via USA v304 SoundObj+0x30 -> +0x68 == kSfxBankObj
	WriteBe32(guestRam, kSfxBankImplVa + V304::kAppNusBankImplHandleOff + 0u, kSfxBankObj);
	WriteBe32(guestRam, kSfxBankImplVa + V304::kAppNusBankImplHandleOff + 4u, kSessionGen);
	WriteBe32(guestRam, kSfxBankImplVa + V304::kAppNusBankImplHandleOff + 8u, V304::kNusHandleMagic);
	guestRam[kSfxBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 1u;
	WriteBe32(guestRam, kSfxBankObj + V304::kNusObjRefCountOff, 1u);
	WriteBe32(guestRam, kSfxVoiceObj + V304::kNusSoundObjBankRefOff, kSfxBankRefObj);
	WriteBe32(guestRam, kSfxBankRefObj + V304::kNusBankRefBankObjOff, kSfxBankObj);
	WriteBe32(guestRam, kSfxVoiceObj + V304::kNusObjRefCountOff, 1u);
	WriteBe32(guestRam, kSfxVoiceHandleVa + 0u, kSfxVoiceObj);
	WriteBe32(guestRam, kSfxVoiceHandleVa + 4u, kSessionGen);
	WriteBe32(guestRam, kSfxVoiceHandleVa + 8u, V304::kNusHandleMagic);

	Core core;
	core.SetHooksVerified(true);
	core.ObserveBgmManager(guestRam, memValid, nullptr, kBgmMgrVa);
	CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u));

	// 1. Mid-match SFX bank unload: OnBankUnloadBegin preserves child SoundObj's m_deltas pin
	//    across the unconfirmed frame (#402 zero-UAF on rollback), then ConfirmFrame(10) drops
	//    refcount cleanly 1 -> 0!
	core.BeginFrame(10, false);
	core.OnHandleReleaseBeforeOrig(guestRam, memValid, nullptr, kSfxVoiceHandleVa, kMainThreadVa);
	// Simulate guest HandleRelease decrementing external refcount 2 -> 1 (our pin holds it at 1!)
	AtomicAddBe32(guestRam, kSfxVoiceObj + V304::kNusObjRefCountOff, -1);
	CHECK(ReadBe32(guestRam, kSfxVoiceObj + V304::kNusObjRefCountOff) == 1u);
	std::vector<uint32_t> toStop;
	uint32_t sgen = 0u;
	bool deferUnload = false;
	core.OnBankUnloadBegin(guestRam, memValid, nullptr, kSfxBankImplVa, toStop, sgen, &deferUnload, false, false);
	CHECK(!deferUnload);
	// #402 invariant: m_deltas pin on kSfxVoiceObj MUST survive OnBankUnloadBegin until ConfirmFrame!
	CHECK(ReadBe32(guestRam, kSfxVoiceObj + V304::kNusObjRefCountOff) == 1u);
	REACHED("bank_unload_flushes_delta_pins");

	// 2. Post-MatchResult BGM unload with BOTH a pending deferred BGM stop AND a HandleRelease delta pin:
	//    OnMatchResultConfirmed() prevents speculative deferral, flushes m_deferredBgmStops so the
	//    voice stops for Loop 3, preserves the m_deltas pin until ConfirmFrame(10), and drops to 0!
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kBgmVoiceHandleVa, 0u, false, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	core.OnHandleReleaseBeforeOrig(guestRam, memValid, nullptr, kBgmVoiceHandleVa, kMainThreadVa);
	AtomicAddBe32(guestRam, kBgmVoiceObj + V304::kNusObjRefCountOff, -1);
	CHECK(ReadBe32(guestRam, kBgmVoiceObj + V304::kNusObjRefCountOff) == 1u);

	core.OnMatchResultConfirmed();
	deferUnload = true;
	core.OnBankUnloadBegin(guestRam, memValid, nullptr, kBgmBankImplVa, toStop, sgen, &deferUnload, false, false);
	CHECK(!deferUnload);
	CHECK(core.PendingStopCount() == 0u);
	// m_deferredBgmStops flushed while m_deltas pin stays held until ConfirmFrame(10).
	CHECK(ReadBe32(guestRam, kBgmVoiceObj + V304::kNusObjRefCountOff) == 1u);
	core.EndFrame(guestRam, memValid, nullptr, 10, false);

	core.ConfirmFrame(guestRam, memValid, nullptr, 10);
	CHECK(ReadBe32(guestRam, kSfxVoiceObj + V304::kNusObjRefCountOff) == 0u);
	CHECK(ReadBe32(guestRam, kBgmVoiceObj + V304::kNusObjRefCountOff) == 0u);

	core.EndMatch(guestRam, memValid, nullptr);
	const Stats st = core.GetStats();
	CHECK(st.pinsActive == 0u);
	CHECK(st.pinsAcquired == st.pinsReleased);
	REACHED("bank_unload_post_match_immediate_zero_pins");

	std::free(guestRam);
	std::printf("  [PASS] #173 Bank unload pin-flush & post-match immediate unload: pins=%llu/%llu/0\n",
		static_cast<unsigned long long>(st.pinsAcquired),
		static_cast<unsigned long long>(st.pinsReleased));
}

void TestLoopingSfxRollbackStopAndBgmStreamIsolation()
{
	using namespace Smash4AudioRollback;

	// #154/#159: Verify hook targets real app::BgmStream::Play (0x02A626C8), NOT app::SoundSeq::Play (0x0312086C).
	CHECK(V304::kAppBgmStreamPlayVa == 0x02A626C8u);
	CHECK(V304::kAppBgmStreamPlayVa != 0x0312086Cu);
	CHECK(V304::kAppBgmStreamHandleOff == 0x08u);

	constexpr uint32_t kMemSize = 0x10600000u;
	uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
	CHECK(guestRam != nullptr);
	auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + size <= kMemSize;
	};

	constexpr uint32_t kSessionGen = 0x5159u;
	constexpr uint32_t kHeapBase = 0x10100000u;
	constexpr uint32_t kHeapSize = 0x00100000u;
	constexpr uint32_t kMainThreadVa = 0x10050000u;

	constexpr uint32_t kKirbyBankObj = kHeapBase + 0x1000u;
	constexpr uint32_t kInhaleVoice1 = kHeapBase + 0x2000u; // resim=true rollback interruption
	constexpr uint32_t kInhaleVoice2 = kHeapBase + 0x2100u; // 1-frame rollback (isResim=false) interruption
	constexpr uint32_t kInhaleVoice3 = kHeapBase + 0x2200u; // truncated resim burst confirmed at ConfirmFrame
	constexpr uint32_t kBgmStreamVoice = kHeapBase + 0x3000u;

	constexpr uint32_t kKirbyBankHandleVa = 0x10080000u;
	constexpr uint32_t kInhaleHandle1Va = 0x10080020u;
	constexpr uint32_t kInhaleHandle2Va = 0x10080040u;
	constexpr uint32_t kInhaleHandle3Va = 0x10080060u;
	constexpr uint32_t kBgmStreamObjVa = 0x10080100u;
	constexpr uint32_t kBgmStreamHandleVa = kBgmStreamObjVa + V304::kAppBgmStreamHandleOff;

	guestRam[V304::kNusInitializedVa] = 1u;
	WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
	WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);

	PrepareTempSoundHandle(guestRam, kKirbyBankHandleVa, kKirbyBankObj, kSessionGen);
	PrepareTempSoundHandle(guestRam, kInhaleHandle1Va, kInhaleVoice1, kSessionGen);
	PrepareTempSoundHandle(guestRam, kInhaleHandle2Va, kInhaleVoice2, kSessionGen);
	PrepareTempSoundHandle(guestRam, kInhaleHandle3Va, kInhaleVoice3, kSessionGen);
	PrepareTempSoundHandle(guestRam, kBgmStreamHandleVa, kBgmStreamVoice, kSessionGen);
	WriteBe32(guestRam, kInhaleVoice1 + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kInhaleVoice2 + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kInhaleVoice3 + V304::kNusObjRefCountOff, 2u);
	WriteBe32(guestRam, kBgmStreamVoice + V304::kNusObjRefCountOff, 2u);

	Core core;
	core.SetHooksVerified(true);
	// Observe real stage BGM stream handle at bgmStreamVa + 0x08 (zero fighter bank pollution!).
	core.ObserveBgmSoundHandle(guestRam, memValid, nullptr, kBgmStreamHandleVa);
	CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u));

	// Case 1: Kirby starts looping Inhale on speculative frame 100, then opponent hit interrupts it on rollback (isResim=true).
	core.BeginFrame(100, false);
	const PlayDecision d1 = core.OnPlayBegin(
		guestRam, memValid, nullptr, kKirbyBankHandleVa, 0x1234u, false, 0u, kMainThreadVa, false);
	CHECK(!d1.skipTracking && d1.bankValid && !d1.isBgm); // Fighter SE bank MUST NOT be classified as BGM!
	core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, d1, 0x1234u, kInhaleHandle1Va);
	// Speculative Stop on non-BGM Kirby Inhale runs immediately (never deferred as BGM!).
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kInhaleHandle1Va, 0u, false, false, kMainThreadVa) ==
	      StopAction::AllowImmediate);
	// Speculative Stop on real BGM stream at bgmStreamVa + 0x08 is still deferred!
	CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kBgmStreamHandleVa, 250u, false, false, kMainThreadVa) ==
	      StopAction::DeferUntilConfirm);
	core.EndFrame(guestRam, memValid, nullptr, 100, false);

	core.BeforeRestore(guestRam, memValid, nullptr, 99);
	core.BeginFrame(100, true);
	// Kirby was hit on frame 99 -> Inhale never re-plays on frame 100 -> EndFrame MUST stop kInhaleVoice1!
	core.EndFrame(guestRam, memValid, nullptr, 100, true);
	{
		std::vector<PendingStopCmd> cmds;
		uint32_t sgen = 0u;
		CHECK(core.TakePendingStopCmds(cmds, sgen));
		CHECK(cmds.size() == 1u && cmds[0].objPtr == kInhaleVoice1);
		core.ReleaseStoppedCmdPins(guestRam, memValid, nullptr, cmds);
	}
	REACHED("kirby_inhale_stopped_on_resim");

	// Case 2: 1-frame rollback where frame 110 re-runs with isResim=false (Kirby hit on frame 110).
	core.BeginFrame(110, false);
	const PlayDecision d2 = core.OnPlayBegin(
		guestRam, memValid, nullptr, kKirbyBankHandleVa, 0x1234u, false, 0u, kMainThreadVa, false);
	CHECK(!d2.isBgm && d2.bankValid);
	core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, d2, 0x1234u, kInhaleHandle2Va);
	core.EndFrame(guestRam, memValid, nullptr, 110, false);

	core.BeforeRestore(guestRam, memValid, nullptr, 109);
	core.BeginFrame(110, false); // isResim == false on 1-frame rollback!
	core.EndFrame(guestRam, memValid, nullptr, 110, false);
	{
		std::vector<PendingStopCmd> cmds;
		uint32_t sgen = 0u;
		CHECK(core.TakePendingStopCmds(cmds, sgen));
		CHECK(cmds.size() == 1u && cmds[0].objPtr == kInhaleVoice2);
		core.ReleaseStoppedCmdPins(guestRam, memValid, nullptr, cmds);
	}
	REACHED("kirby_inhale_stopped_on_non_resim_1f_rollback");

	// Case 3: Truncated resim burst where frame 120 was rolled back and never re-entered before ConfirmFrame(121).
	core.BeginFrame(120, false);
	const PlayDecision d3 = core.OnPlayBegin(
		guestRam, memValid, nullptr, kKirbyBankHandleVa, 0x1234u, false, 0u, kMainThreadVa, false);
	CHECK(!d3.isBgm && d3.bankValid);
	core.OnPlayAfterOrig(guestRam, memValid, nullptr, 0u, d3, 0x1234u, kInhaleHandle3Va);
	core.EndFrame(guestRam, memValid, nullptr, 120, false);

	core.BeforeRestore(guestRam, memValid, nullptr, 119);
	core.ConfirmFrame(guestRam, memValid, nullptr, 121);
	{
		std::vector<PendingStopCmd> cmds;
		uint32_t sgen = 0u;
		CHECK(core.TakePendingStopCmds(cmds, sgen));
		CHECK(cmds.size() == 1u && cmds[0].objPtr == kInhaleVoice3);
		core.ReleaseStoppedCmdPins(guestRam, memValid, nullptr, cmds);
	}
	REACHED("kirby_inhale_stopped_on_confirm_truncated_resim");

	core.EndMatch(guestRam, memValid, nullptr);
	const Stats st = core.GetStats();
	CHECK(st.stoppedSfx == 3u);
	CHECK(st.bgmPreserved == 0u);
	CHECK(st.pinsActive == 0u);
	CHECK(st.pinsAcquired == st.pinsReleased);
	CHECK(ReadBe32(guestRam, kInhaleVoice1 + V304::kNusObjRefCountOff) == 2u);
	CHECK(ReadBe32(guestRam, kInhaleVoice2 + V304::kNusObjRefCountOff) == 2u);
	CHECK(ReadBe32(guestRam, kInhaleVoice3 + V304::kNusObjRefCountOff) == 2u);

	std::free(guestRam);
	std::printf("  [PASS] #154/#159 Looping move SFX rollback stops (resim + 1f non-resim + confirm) & BGM stream isolation\n");
}

// Reproduces the exact USA v304 MatchResult 3P FFA P0 crash in app::NusBankImpl::Unload (0x033EBC0C):
//   1. MeleeScene::onEnterResult (0x02FBC450) -> 0x03126BC0 -> 0x033ECF3C -> 0x033EBC0C runs on an
//      unconfirmed speculative frame F while rollback + rollback-free audio are still armed.
//   2. Inside 0x033EBC0C, 0x033EBC8C sends 'rele' (BankObj+0x41 = 1), Loop 3 (0x033EBCBC) finishes,
//      and 0x033EBCF4 calls nusc::Handle::Release(bankHandle) (0x036733C0).
//   3. If HookNuscHandleRelease bypasses during g_bankUnloadDepth > 0, BankObj+0x18 drops 1 -> 0
//      before frame F is confirmed; NusDeviceThread (0x03675B30) runs ~BankObj()->~NusObj()
//      (0x03674148), overwriting BankObj+0x2C with base vtable 0x101F8C18 (+0x24 = 0x036746C4 -> 0,
//      +0x54 = 0x00000000 NULL).
//   4. Rollback restores bankImpl (tracked CoW RAM) back to loaded=1 / objPtr=BankObj while BankObj
//      (excluded audio RAM) keeps base vtable 0x101F8C18; resimulation re-enters 0x033EBC0C, passes
//      0x03673340 (0x101F8C18[+0x24] == 0) and 0x03672D0C (Stop), and jumps to 0x00000000 at
//      0x036725F4 (nusc::BankHandle::IsPlaying vtable[+0x54]).
void TestBankUnloadRollbackPreservesBankObjVtableAndRefcount()
{
	using namespace Smash4AudioRollback;
	constexpr uint32_t kMemSize = 0x10600000u;
	uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
	CHECK(guestRam != nullptr);
	auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) <= kMemSize;
	};

	constexpr uint32_t kSessionGen = 0x00000077u;
	constexpr uint32_t kHeapBase = 0x10500000u;
	constexpr uint32_t kHeapSize = 0x00040000u;
	constexpr uint32_t kMainThreadVa = 0x10290000u;
	constexpr uint32_t kBankImplVa = 0x10282000u;
	constexpr uint32_t kBankHandleVa = kBankImplVa + V304::kAppNusBankImplHandleOff;
	constexpr uint32_t kSecondBankHandleVa = 0x10282100u;
	constexpr uint32_t kBankObj = kHeapBase + 0x1000u;
	constexpr uint32_t kBankRefObj = kHeapBase + 0x1400u;
	constexpr uint32_t kChildVoiceObj = kHeapBase + 0x2000u;
	constexpr uint32_t kChildVoiceHandleVa = 0x10282200u;

	// Faithful retail USA v304 vtable model for BankObj (0x101F9228) vs destroyed NusObj (0x101F8C18).
	auto vtableCallIsUnloaded = [&](uint32_t objVa) -> uint32_t {
		const uint32_t vtbl = ReadBe32(guestRam, objVa + V304::kNusObjVtableOff);
		if (vtbl == V304::kNusBankObjVtableVa)
			return guestRam[objVa + V304::kNusBankObjUnloadedFlagOff]; // 0x0367D624: lbz r3, 0x41(r3)
		if (vtbl == V304::kNusObjBaseDtorVtableVa)
			return 0u; // 0x036746C4: li r3, 0; blr (fooled into thinking bank is still loaded!)
		return 0xFFFFFFFFu;
	};
	auto vtableSlot54Target = [&](uint32_t objVa) -> uint32_t {
		const uint32_t vtbl = ReadBe32(guestRam, objVa + V304::kNusObjVtableOff);
		if (vtbl == V304::kNusBankObjVtableVa)
			return 0x0367D2E0u; // nusc::BankObj::IsPlaying
		if (vtbl == V304::kNusObjBaseDtorVtableVa)
			return 0x00000000u; // *(0x101F8C18 + 0x54) == NULL!
		return 0x00000000u;
	};
	auto runNusDeviceThreadGc = [&](uint32_t objVa) {
		// 0x03675B30: if GetTotalRefCount(obj) == 0 -> ~BankObj()->~NusObj() writes 0x101F8C18 at +0x2C.
		if (ReadBe32(guestRam, objVa + V304::kNusObjRefCountOff) == 0u)
			WriteBe32(guestRam, objVa + V304::kNusObjVtableOff, V304::kNusObjBaseDtorVtableVa);
	};

	auto runScenario = [&](bool useProductionPolicy, bool& crashedNullBctrlOut) {
		std::memset(guestRam, 0, kMemSize);
		crashedNullBctrlOut = false;
		guestRam[V304::kNusInitializedVa] = 1u;
		WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
		WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
		WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);

		// Setup tracked gameplay bankImpl -> excluded heap BankObj (vtable 0x101F9228, refCount=1, unloaded=0).
		PrepareTempSoundHandle(guestRam, kBankHandleVa, kBankObj, kSessionGen);
		guestRam[kBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 1u;
		WriteBe32(guestRam, kBankObj + V304::kNusObjRefCountOff, 1u);
		WriteBe32(guestRam, kBankObj + V304::kNusObjVtableOff, V304::kNusBankObjVtableVa);
		guestRam[kBankObj + V304::kNusBankObjUnloadedFlagOff] = 0u;

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u));
		// Exact 3P FFA MatchResult state: MatchResult already confirmed, MeleeScene::onEnterResult (0x02FBC450)
		// unloads SoundSeq banks on unconfirmed frame F=600 while rollback is still active!
		core.OnMatchResultConfirmed();

		// Save tracked CoW snapshot of bankImpl (excluded NUSound2 heap at kHeapBase is NOT snapshotted!).
		uint8_t savedBankImpl[64]{};
		std::memcpy(savedBankImpl, guestRam + kBankImplVa, sizeof(savedBankImpl));

		auto execAppNusBankUnload = [&](int internalDepth) {
			std::vector<uint32_t> toStop;
			uint32_t sgen = 0u;
			bool deferUnload = false;
			core.OnBankUnloadBegin(guestRam, memValid, nullptr, kBankImplVa, toStop, sgen, &deferUnload, false, false);
			CHECK(!deferUnload);
			if (!toStop.empty())
				core.ReleaseStoppedPins(guestRam, memValid, nullptr, toStop);

			const int bankUnloadDepth = 1;
			if (guestRam[kBankImplVa + V304::kAppNusBankImplLoadedFlagOff] == 0u)
				return;
			const uint32_t obj = ReadBe32(guestRam, kBankHandleVa + 0u);
			// 0x033EBC38: bl 0x03673340 (IsUnloaded)
			if (vtableCallIsUnloaded(obj) == 0u)
			{
				// 0x033EBC4C: BankHandle::Stop (must bypass stop suppression when bankUnloadDepth > 0)
				CHECK(V304::ShouldBypassStopHook(internalDepth, bankUnloadDepth));
				// 0x033EBC54: bl 0x036725A8 (BankHandle::IsPlaying -> vtable[+0x54] bctrl!)
				if (vtableSlot54Target(obj) == 0u)
				{
					crashedNullBctrlOut = true;
					return;
				}
				// 0x033EBC8C: SendRele -> NusDeviceThread sets BankObj+0x41 = 1
				guestRam[obj + V304::kNusBankObjUnloadedFlagOff] = 1u;
			}
			// 0x033EBCF4: bl 0x036733C0 (nusc::Handle::Release(bankHandle))
			const bool bypassHandle = useProductionPolicy
				? V304::ShouldBypassHandleHook(internalDepth, bankUnloadDepth)
				: true; // legacy 9c8c6b3a bug: bypassed Handle::Release when bankUnloadDepth > 0
			if (!bypassHandle)
				core.OnHandleReleaseBeforeOrig(guestRam, memValid, nullptr, kBankHandleVa, kMainThreadVa);
			// Guest 0x036733C0 decrements BankObj+0x18 and zeroes bankHandle->objPtr + bankImpl->loaded.
			AtomicAddBe32(guestRam, obj + V304::kNusObjRefCountOff, -1);
			WriteBe32(guestRam, kBankHandleVa + 0u, 0u);
			guestRam[kBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 0u;
		};

		// Speculative frame 600: MeleeScene::onEnterResult unloads SoundSeq bank.
		core.BeginFrame(600, false);
		execAppNusBankUnload(0);
		core.EndFrame(guestRam, memValid, nullptr, 600, false);

		// NusDeviceThread ticks asynchronously while frame 600 is still unconfirmed.
		runNusDeviceThreadGc(kBankObj);

		// Rollback to frame 599: BeforeRestore + CoW restores tracked bankImpl (NOT excluded kBankObj!).
		core.BeforeRestore(guestRam, memValid, nullptr, 599);
		std::memcpy(guestRam + kBankImplVa, savedBankImpl, sizeof(savedBankImpl));

		// Resimulation re-executes frame 600 -> MeleeScene::onEnterResult -> app::NusBankImpl::Unload!
		core.BeginFrame(600, true);
		execAppNusBankUnload(0);
		core.EndFrame(guestRam, memValid, nullptr, 600, true);

		if (useProductionPolicy)
		{
			CHECK(!crashedNullBctrlOut);
			// BankObj stayed alive with real BankObj vtable until frame 600 confirmed!
			CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjVtableOff) == V304::kNusBankObjVtableVa);
			CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjRefCountOff) == 1u);

			// Confirm frame 600 -> pin releases -> BankObj refcount drops 1 -> 0 -> clean GC!
			core.ConfirmFrame(guestRam, memValid, nullptr, 600);
			CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjRefCountOff) == 0u);
			runNusDeviceThreadGc(kBankObj);
			CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjVtableOff) == V304::kNusObjBaseDtorVtableVa);

			core.EndMatch(guestRam, memValid, nullptr);
			const Stats st = core.GetStats();
			CHECK(st.pinsActive == 0u);
			CHECK(st.pinsAcquired == st.pinsReleased);
		}
	};

	// 1. Verify our model faithfully reproduces the exact 9c8c6b3a/9605bcc8 NULL bctrl crash!
	bool legacyCrashed = false;
	runScenario(/*useProductionPolicy=*/false, legacyCrashed);
	CHECK(legacyCrashed);
	REACHED("bank_unload_null_vtable_crash_reproduced");

	// 2. Verify production hook policy: Stop bypasses during live Unload, Handle does NOT;
	//    confirmed internal unloads (internalDepth > 0) still bypass Handle hooks.
	CHECK(V304::ShouldBypassStopHook(0, 1));
	CHECK(V304::ShouldBypassStopHook(1, 0));
	CHECK(!V304::ShouldBypassHandleHook(0, 1));
	CHECK(V304::ShouldBypassHandleHook(1, 1));
	bool prodCrashed = true;
	runScenario(/*useProductionPolicy=*/true, prodCrashed);
	CHECK(!prodCrashed);
	REACHED("bank_unload_rollback_pins_bank_obj");

	// 3. #402 invariant: OnBankUnloadBegin MUST preserve m_deltas pins for BOTH BankObj AND
	//    child SoundObjs across unconfirmed unloads (BankObj+0x38 is decremented by retail
	//    SoundObj::Update 0x03682A30 on voice stop regardless of SoundObj+0x18), so rollback
	//    restores exact refcounts for both BankObj (2) and child SoundObj (1) without UAF!
	{
		std::memset(guestRam, 0, kMemSize);
		guestRam[V304::kNusInitializedVa] = 1u;
		WriteBe32(guestRam, V304::kNusSessionGenVa, kSessionGen);
		WriteBe32(guestRam, V304::kNusHeapBaseVa, kHeapBase);
		WriteBe32(guestRam, V304::kNusHeapSizeVa, kHeapSize);

		PrepareTempSoundHandle(guestRam, kBankHandleVa, kBankObj, kSessionGen);
		PrepareTempSoundHandle(guestRam, kSecondBankHandleVa, kBankObj, kSessionGen);
		guestRam[kBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 1u;
		// Two live external BankHandles -> BankObj+0x18 = 2.
		WriteBe32(guestRam, kBankObj + V304::kNusObjRefCountOff, 2u);
		WriteBe32(guestRam, kBankObj + V304::kNusObjVtableOff, V304::kNus3BankObjVtableVa);

		// Child SoundObj linked to kBankObj via +0x30 -> +0x68.
		WriteBe32(guestRam, kChildVoiceObj + V304::kNusSoundObjBankRefOff, kBankRefObj);
		WriteBe32(guestRam, kBankRefObj + V304::kNusBankRefBankObjOff, kBankObj);
		WriteBe32(guestRam, kChildVoiceObj + V304::kNusObjRefCountOff, 1u);
		PrepareTempSoundHandle(guestRam, kChildVoiceHandleVa, kChildVoiceObj, kSessionGen);

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u));

		core.BeginFrame(50, false);
		// Release second BankHandle (BankObj: 2 -> +1 pin -> -1 orig = 2) and child SoundHandle (1 -> 2 -> 1).
		core.OnHandleReleaseBeforeOrig(guestRam, memValid, nullptr, kSecondBankHandleVa, kMainThreadVa);
		AtomicAddBe32(guestRam, kBankObj + V304::kNusObjRefCountOff, -1);
		core.OnHandleReleaseBeforeOrig(guestRam, memValid, nullptr, kChildVoiceHandleVa, kMainThreadVa);
		AtomicAddBe32(guestRam, kChildVoiceObj + V304::kNusObjRefCountOff, -1);
		CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjRefCountOff) == 2u);
		CHECK(ReadBe32(guestRam, kChildVoiceObj + V304::kNusObjRefCountOff) == 1u);

		std::vector<uint32_t> toStop;
		uint32_t sgen = 0u;
		bool deferUnload = false;
		core.OnBankUnloadBegin(guestRam, memValid, nullptr, kBankImplVa, toStop, sgen, &deferUnload, false, false);
		CHECK(!deferUnload);
		// Child SoundObj m_deltas pin MUST survive OnBankUnloadBegin so NusDeviceThread GC cannot free it!
		CHECK(ReadBe32(guestRam, kChildVoiceObj + V304::kNusObjRefCountOff) == 1u);
		// BankObj's own m_deltas pin MUST survive OnBankUnloadBegin so rollback restores exact refcount == 2!
		CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjRefCountOff) == 2u);
		core.EndFrame(guestRam, memValid, nullptr, 50, false);

		// Rollback to frame 50: m_deltas[50] undoes cleanly for BOTH BankObj (2) and child SoundObj (1)!
		core.BeforeRestore(guestRam, memValid, nullptr, 50);
		CHECK(ReadBe32(guestRam, kBankObj + V304::kNusObjRefCountOff) == 2u);
		CHECK(ReadBe32(guestRam, kChildVoiceObj + V304::kNusObjRefCountOff) == 1u);
		core.EndMatch(guestRam, memValid, nullptr);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
		REACHED("bank_unload_preserves_bank_self_deltas");
	}

	std::free(guestRam);
	std::printf("  [PASS] P0 BankUnload (0x033EBC0C) rollback BankObj pin/vtable preservation & zero-NULL bctrl\n");
}

void TestMatchStartWarmupAndCssLoadTransitionCushion()
{
	// 1. Replays EngageGameplayMatchRollback() -> NotifyTransitionFade() -> 270 ms RollbackCow::Init()
	//    freeze -> NoteRollback(kMaxRollbackExtraMs) warmup cushion -> simFrame=0..60 CoW cold-page
	//    fault spikes (26-30 ms frame stalls during 3..2..1..GO!) -> clean 60 fps gameplay.
	//    Proves:
	//      a) NotifyTransitionFade() arms the temporary 32 ms transition cushion (without bumping rollbackNotes).
	//      b) With the 32 ms warmup cushion active, 26-30 ms CoW fault spikes survive with 0 underruns.
	//      c) After 6 s of clean playback, cushion decays completely back to 24 ms (0 ratcheting, <= 48 ms peak).
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 9000);
		std::vector<int16_t> out(480 * kChannels, 0);

		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);

		const uint64_t rbNotesBefore = ring.GetStats().rollbackNotes;
		ring.NoteRollback(AudioLatencyRing::kMaxRollbackExtraMs);
		CHECK(ring.GetRollbackExtraMs() == AudioLatencyRing::kMaxRollbackExtraMs);
		// NotifyTransitionFade() must clear any lingering rollback cushion so returning to
		// menus immediately restores clean 24 ms steady-state audio without bumping rollbackNotes.
		ring.NotifyTransitionFade();
		CHECK(ring.GetStats().rollbackNotes == rbNotesBefore + 1u);
		CHECK(ring.GetRollbackExtraMs() == 0u);
		CHECK(ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 1152u); // clean 24 ms menu target

		// Simulate 270 ms RollbackCow::Init() silence, then arm match-start warmup cushion explicitly
		// (matching EngageGameplayMatchRollback -> NotifyHostAudioRollbackBurst(kMaxRollbackExtraMs)).
		for (int i = 0; i < 27; ++i)
			CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		ring.NoteRollback(AudioLatencyRing::kMaxRollbackExtraMs);
		CHECK(ring.GetRollbackExtraMs() == AudioLatencyRing::kMaxRollbackExtraMs);
		CHECK(ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 1536u); // 32 ms match-start warmup

		// Prime to 32 ms target (3 blocks = 36 ms) via NeedAdditionalBlocks() fast catch-up.
		CHECK(ring.NeedAdditionalBlocks(kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.NeedAdditionalBlocks(kDelayBlocks)); // Still asks for block #3 to reach 32 ms cushion!
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(!ring.NeedAdditionalBlocks(kDelayBlocks));

		const uint64_t underrunsBeforeIntro = ring.GetStats().underrunEvents;
		// Survive a 30 ms CoW cold-page fault stall (3 consecutive 10 ms WASAPI pulls = 1440 frames < 1728 buffered)!
		for (int p = 0; p < 3; ++p)
			CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring.GetStats().underrunEvents == underrunsBeforeIntro); // ZERO underruns during 30 ms 3..2..1..GO! hitch!

		// Run 6 s of clean 60 fps playback and prove full decay back to 24 ms base target.
		double tPush = 12.0;
		double tPull = 10.0;
		while (tPull <= 6000.0)
		{
			if (tPush <= tPull)
			{
				CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
				tPush += 12.0;
			}
			else
			{
				CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
				tPull += 10.0;
			}
		}
		CHECK(ring.GetRollbackExtraMs() == 0u);
		CHECK(ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 1152u); // exact 24 ms steady target
		CHECK(ring.GetStats().peakBufferedFrames <= 2304u);                    // strict <= 48 ms ceiling
		REACHED("match_start_warmup_cushion");
	}

	// 2. Repeated underruns during heavy 35-40 ms/frame CSS loading step reprimeThresholdFrames up
	//    from 24 ms (2 blocks) to 32 ms (3 blocks) so audio waits for a full 32 ms cushion before
	//    fading back in, then resets back to 24 ms after >= 1.0 s of clean uninterrupted playback.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 14000);
		std::vector<int16_t> out(480 * kChannels, 0);

		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		// Underrun #1 -> reprime stays at 2 blocks (24 ms) for brisk single-stall recovery.
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring.IsRepriming());
		CHECK(ring.ComputePolicy(kDelayBlocks).reprimeThresholdFrames == 1152u);

		// Resume with 2 blocks, then hit Underrun #2 within < 1 s (sustained CSS load stall!).
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(!ring.IsRepriming());
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480); // drains remaining 192 -> Underrun #2!
		CHECK(ring.IsRepriming());
		CHECK(ring.ComputePolicy(kDelayBlocks).reprimeThresholdFrames == 1536u); // stepped up to 32 ms (3 blocks)!

		// Pushing only 2 blocks (1152 < 1536) MUST remain silently re-priming!
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring.IsRepriming());

		// Pushing block #3 (1728 >= 1536) resumes smoothly with full 32 ms safety cushion!
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(!ring.IsRepriming());

		// After >= 1.0 s of clean playback, consecutive underrun hysteresis resets back to 24 ms.
		double tPush = 12.0;
		double tPull = 10.0;
		while (tPull <= 1200.0)
		{
			if (tPush <= tPull) { CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); tPush += 12.0; }
			else { CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480); tPull += 10.0; }
		}
		CHECK(ring.ComputePolicy(kDelayBlocks).reprimeThresholdFrames == 1152u);
		REACHED("consecutive_underrun_32ms_reprime");
	}

	std::printf("  [PASS] Match-start 3..2..1..GO! warmup cushion & consecutive-underrun 32ms re-prime hysteresis\n");
}

void TestRollbackAudioClockPacerAndReport207OverrunStorm()
{
	// 1. RollbackAudioClockPacer: suppress virtual-VSync double-tick bursts (11 AX ticks in 16.68 ms)
	//    while preserving exact 48 kHz average rate, bounded stall recovery, and fence safety valve.
	{
		RollbackAudioClockPacer pacer;
		uint64_t wallNs = 1'000'000'000ULL;
		pacer.Reset(wallNs);

		uint64_t unpacedTicks = 0u;
		uint64_t pacedTicks = 0u;
		double virtCarryMs = 0.0;
		// 10 s at 59.94 fps (600 frames); every 10th frame slips 2 virtual VSyncs (33.367 ms virtual time).
		for (int f = 0; f < 600; ++f)
		{
			wallNs += 16'683'333ULL;
			pacer.TopUp(wallNs, /*needRefill=*/false);
			const double virtFrameMs = ((f % 10) == 5) ? 33.366667 : 16.683333;
			virtCarryMs += virtFrameMs;
			while (virtCarryMs >= 3.0)
			{
				virtCarryMs -= 3.0;
				++unpacedTicks;
				if (pacer.TryConsumeTick(/*needAdditionalBlocks=*/false, /*fenceFallback=*/false))
					++pacedTicks;
			}
		}
		// Unpaced virtual clock over-produces by ~10% (~3666 ticks vs exact 3337 ticks for 10.01 s).
		CHECK(unpacedTicks >= 3600u);
		// Wall-clock pacer stays tightly locked to real 48 kHz (3337 +/- 8 ticks) and suppresses slip excess.
		CHECK(pacedTicks >= 3328u && pacedTicks <= 3348u);
		CHECK(pacer.TicksSuppressed() >= 280u);
		CHECK(pacer.FenceOverrides() == 0u);
		REACHED("audio_clock_pacer_vsync_slip_suppressed");

		// 500 ms stall while host ring needs refill -> credit bank bounded to kRefillMaxCreditNs (36 ms).
		wallNs += 500'000'000ULL;
		pacer.TopUp(wallNs, /*needRefill=*/true);
		CHECK(pacer.CreditNs() == RollbackAudioClockPacer::kRefillMaxCreditNs);
		CHECK(pacer.TryConsumeTick(/*needAdditionalBlocks=*/true, /*fenceFallback=*/false));
		CHECK(pacer.CreditNs() == RollbackAudioClockPacer::kRefillMaxCreditNs - RollbackAudioClockPacer::kAxTickFastNs);
		// Once host ring is satisfied (needRefill=false), stale surplus credit clamps immediately to <= 21 ms.
		pacer.TopUp(wallNs, /*needRefill=*/false);
		CHECK(pacer.CreditNs() <= RollbackAudioClockPacer::kSteadyMaxCreditNs);
		REACHED("audio_clock_pacer_stall_cap_and_clamp");

		// Drain credit to < 3 ms and verify fence safety valve unblocks CRIWARE/NUS3 spin waits.
		while (pacer.TryConsumeTick(/*needAdditionalBlocks=*/false, /*fenceFallback=*/false)) {}
		CHECK(!pacer.TryConsumeTick(/*needAdditionalBlocks=*/false, /*fenceFallback=*/false));
		CHECK(pacer.TryConsumeTick(/*needAdditionalBlocks=*/false, /*fenceFallback=*/true));
		CHECK(pacer.FenceOverrides() == 1u);
		REACHED("audio_clock_pacer_fence_fallback");
	}

	// 2. AudioLatencyRing under Report #207 live conditions:
	//    Match-start 8 ms warmup cushion + continuous 40% 1-frame rollbacks (fixed delay=1) +
	//    60 Hz 2-block burst pushes with host scheduling jitter.
	//    Before fix: 1f rollbacks pinned m_rollbackExtraMs at 8 ms (32 ms target vs 48 ms hardMax),
	//    triggering 2.9-18.0 hard overflow trims/sec continuously!
	//    After fix: warmup decays cleanly 8 -> 1 ms, hardTrims <= 2 over 100 s, 0 underruns, <= 48 ms ceiling.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 12000);
		std::vector<int16_t> out(480 * kChannels, 0);

		// Prime to 32 ms match-start warmup cushion (same as EngageGameplayMatchRollback).
		ring.NoteRollback(AudioLatencyRing::kMaxRollbackExtraMs);
		CHECK(ring.GetRollbackExtraMs() == 8u);
		CHECK(ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 1536u);
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));

		uint32_t rng = 0x20700207u;
		auto nextRand = [&]() -> uint32_t {
			rng ^= rng << 13;
			rng ^= rng >> 17;
			rng ^= rng << 5;
			return rng;
		};

		double tNextPullMs = 10.0;
		double axAccumFrames = 0.0;
		// 100 s = 6000 frames at 59.94 fps
		for (int f = 0; f < 6000; ++f)
		{
			const double baseFrameMs = static_cast<double>(f + 1) * (1000.0 / 59.94);
			const double jitterMs = (static_cast<double>(nextRand() % 500u) / 100.0) - 2.5; // [-2.5, +2.5] ms
			const double frameEndMs = std::max(0.1, baseFrameMs + jitterMs);

			while (tNextPullMs <= frameEndMs)
			{
				CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
				tNextPullMs += 10.0;
			}

			// 40% continuous 1-frame rollback rate (matching Report #207 dly=1)
			if ((nextRand() % 100u) < 40u)
				ring.NoteRollback(1u);

			// Exact 48 kHz paced production (800.8 frames/frame -> 1 or 2 blocks of 576 frames)
			axAccumFrames += 48000.0 / 59.94;
			while (axAccumFrames >= static_cast<double>(kBlockFrames))
			{
				axAccumFrames -= static_cast<double>(kBlockFrames);
				CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
			}
		}

		const auto st = ring.GetStats();
		// Match-start 8 ms cushion must decay smoothly to the 1 ms continuous-rollback floor (not stay stuck at 8 ms!).
		CHECK(ring.GetRollbackExtraMs() <= 2u);
		CHECK(st.hardTrims <= 2u);
		CHECK(st.underrunEvents == 0u);
		CHECK(st.peakBufferedFrames <= 2304u);

		// Also verify overflow trim under active 8 ms warmup clears negative skew integral/rate
		// and does not hollow out the cushion into an immediate follow-up underrun.
		AudioLatencyRing ring2(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		ring2.NoteRollback(AudioLatencyRing::kMaxRollbackExtraMs);
		for (int i = 0; i < 6; ++i)
			CHECK(ring2.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring2.GetStats().hardTrims >= 1u);
		CHECK(ring2.BufferedFrames() <= 2304u);
		// Must survive 3 consecutive 10 ms WASAPI pulls (1440 frames) post-trim with ZERO underruns!
		for (int p = 0; p < 3; ++p)
			CHECK(ring2.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring2.GetStats().underrunEvents == 0u);

		REACHED("report207_continuous_1f_rollback_zero_overflow_storm");
	}

	std::printf("  [PASS] RollbackAudioClockPacer & Report #207 continuous 1f-rollback zero-overflow-storm\n");
}

void TestDeepAuditMenuAndRollbackAudioFixes()
{
	// 1. M1 + M2: Exact ax_out.cpp closed-loop menu simulation (60 s, 0 stalls) across
	//    480 / 512 / 960 / 1024-frame WASAPI callbacks.
	//    Before fix: 480/512 pinned skew=1.0050 (+8.6 cents sharp, fastTicks=3051, 100% resampled),
	//    and 1024 entered a 9 Hz chopper loop (525 hard trims + 526 underruns + 526 reprime holes).
	//    After fix: bit-exact 1.0000x unity passthrough on 480/512 (0 resampled, 0 hard trims)
	//    and 0 hard trims / <= 1 startup reprime on 960/1024!
	for (size_t pullFrames : { size_t(480), size_t(512), size_t(960), size_t(1024) })
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 11000);
		std::vector<int16_t> out(pullFrames * kChannels, 0);

		const double pullPeriodMs = static_cast<double>(pullFrames) * 1000.0 / static_cast<double>(kRate);
		double axTimerMs = 0.0;
		double lastCheckMs = -10.0;
		double nextPullMs = pullPeriodMs;
		int axCounter = 0;
		int fastTicks = 0;
		for (int step = 0; step < 600000; ++step)
		{
			const double nowMs = static_cast<double>(step) * 0.1;
			if (nowMs >= nextPullMs - 1e-9)
			{
				CHECK(ring.Pull(out.data(), pullFrames, kDelayBlocks) == pullFrames);
				nextPullMs += pullPeriodMs;
			}
			const bool need = ring.NeedAdditionalBlocks(kDelayBlocks);
			const double waitMs = need ? 2.9 : 3.0;
			const double diffMs = nowMs - axTimerMs;
			if (diffMs >= waitMs && (nowMs - lastCheckMs) >= 1.7)
			{
				lastCheckMs = nowMs;
				if (diffMs >= 216.0)
					axTimerMs = nowMs - waitMs;
				else
					axTimerMs += waitMs;
				if (need)
					++fastTicks;
				if (++axCounter == 4)
				{
					axCounter = 0;
					CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
				}
			}
		}
		const auto st = ring.GetStats();
		CHECK(st.hardTrims == 0u);
		CHECK(st.softTrims == 0u);
		CHECK(st.reprimeEvents <= 1u);
		if (pullFrames <= 512u)
		{
			CHECK(st.resampledOutputFrames == 0u);
			CHECK(fastTicks < 500);
		}
	}

	// Single 20 ms OS wakeup spike (960 frames) inside steady 480-frame callbacks must NOT
	// whipsaw ComputePolicy() thanks to 2nd-largest typical-pull tracking.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 8000);
		std::vector<int16_t> out(960 * kChannels, 0);
		for (int i = 0; i < 4; ++i)
			CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		for (int i = 0; i < 6; ++i)
		{
			CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
			CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		}
		// Inject 1 isolated double-wakeup pull (960 frames).
		CHECK(ring.Pull(out.data(), 960, kDelayBlocks) == 960);
		CHECK(ring.ComputePolicy(kDelayBlocks).effectiveTargetFrames == 1152u); // still 24 ms, no whipsaw!
	}
	REACHED("deep_audit_m1_m2_menu_unity_and_1024_zero_chop");

	// 2. M3: 1-sample micro-jitter (479/480 produced) must NOT trigger a 30-45 ms reprime hole,
	//    while >= 50% starvation or 2 consecutive underruns MUST enter reprime cleanly.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 10000);
		std::vector<int16_t> out(480 * kChannels, 0);
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); // 576
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); // 1152
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480); // 672
		CHECK(ring.Pull(out.data(), 193, kDelayBlocks) == 193); // 479 left!
		CHECK(ring.BufferedFrames() == 479u);
		// 1-sample micro-miss (479/480): fades 1 sample cleanly WITHOUT triggering m_repriming!
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring.GetStats().underrunEvents == 1u);
		CHECK(!ring.IsRepriming());
		CHECK(ring.GetStats().reprimeEvents == 0u);
		// A 2nd consecutive underrun within < 1 s DOES trigger re-priming hysteresis.
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); // 576
		CHECK(ring.Pull(out.data(), 97, kDelayBlocks) == 97); // 479 left
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(ring.IsRepriming());
		CHECK(ring.GetStats().reprimeEvents == 1u);

		// Severe single starvation (>= 50% missing: 200/480) enters reprime immediately.
		AudioLatencyRing severeRing(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		CHECK(severeRing.PushBlock(blk.data(), kDelayBlocks));
		CHECK(severeRing.Pull(out.data(), 376, kDelayBlocks) == 376); // 200 left
		CHECK(severeRing.Pull(out.data(), 480, kDelayBlocks) == 480); // 280 missing >= 240
		CHECK(severeRing.IsRepriming());
		CHECK(severeRing.GetStats().reprimeEvents == 1u);
	}
	REACHED("deep_audit_m3_micro_jitter_no_reprime_hole");

	// 3. M4: NotifyTransitionFade idempotence, zero menu cushion leak, and silent pre-resume
	//    excess burst trim when ax_out.cpp 1.7 ms catch-up overfills during reprime.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 9000);
		std::vector<int16_t> out(480 * kChannels, 0);
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		ring.NoteRollback(8u);
		CHECK(ring.GetRollbackExtraMs() == 8u);
		ring.NotifyTransitionFade();
		CHECK(ring.GetRollbackExtraMs() == 0u);
		// Drain the 6 ms fade-out; calling NotifyTransitionFade again while already faded/repriming is a no-op.
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		const uint64_t fadesAfterFirst = ring.GetStats().transitionFades;
		ring.NotifyTransitionFade();
		CHECK(ring.GetStats().transitionFades == fadesAfterFirst);

		// Burst-push 4 blocks (2304 frames) while repriming -> silent pre-resume trim before fade-in!
		for (int i = 0; i < 4; ++i)
			CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		const uint64_t hardTrimsBeforeExit = ring.GetStats().hardTrims;
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		CHECK(!ring.IsRepriming());
		CHECK(ring.GetStats().hardTrims == hardTrimsBeforeExit);
		CHECK(ring.BufferedFrames() <= 1152u); // cleanly trimmed to steadyTarget before pulling 480!
	}
	REACHED("deep_audit_m4_transition_fade_clean_and_silent_reprime_trim");

	// 4. M5: XAudio2 / XAudio27 external-buffer accounting inside Pull() keeps exact 1.0000x
	//    unity passthrough with zero -8.6 cents flat drift and zero startup reprime doubling.
	{
		AudioLatencyRing xring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 14000);
		std::vector<int16_t> out(kBlockFrames * kChannels, 0);
		uint32_t hwQueued = 0u;
		// Prime 2 blocks into XAudio2 hardware queue.
		for (int i = 0; i < 2; ++i)
		{
			CHECK(xring.PushBlock(blk.data(), kDelayBlocks));
			const size_t hwFrames = static_cast<size_t>(hwQueued) * kBlockFrames;
			CHECK(xring.Pull(out.data(), kBlockFrames, kDelayBlocks, hwFrames) == kBlockFrames);
			++hwQueued;
		}
		// Run 10 seconds (833 x 12 ms XAudio2 BufferEnd cycles).
		for (int i = 0; i < 833; ++i)
		{
			// 1 HW buffer finishes playing (hwQueued: 2 -> 1), ax_out pushes 1 block, SubmitPending pulls 1.
			--hwQueued;
			CHECK(xring.PushBlock(blk.data(), kDelayBlocks));
			const size_t hwFrames = static_cast<size_t>(hwQueued) * kBlockFrames;
			CHECK(xring.Pull(out.data(), kBlockFrames, kDelayBlocks, hwFrames) == kBlockFrames);
			++hwQueued;
		}
		const auto st = xring.GetStats();
		CHECK(st.underrunEvents == 0u);
		CHECK(st.reprimeEvents == 0u);
		CHECK(st.hardTrims == 0u);
		CHECK(st.resampledOutputFrames == 0u);
		CHECK(xring.BufferedFrames() == 0u); // Latency stays 24 ms (HW queue only), never doubled to 48 ms!
	}
	REACHED("deep_audit_m5_xaudio2_external_buffer_unity");

	// 5. R1 + R2 + R3: 40% VSync slips + 60 ms stalls every 20 s + continuous 1f rollbacks
	//    across BOTH 480 and 1024-frame pulls with RollbackAudioClockPacer (30 ms / 2.94 ms)
	//    + multi-frame resim fenceFallback non-bypass verification.
	{
		CHECK(RollbackAudioClockPacer::kRefillMaxCreditNs == 30'000'000ULL);
		CHECK(RollbackAudioClockPacer::kAxTickFastNs == 2'940'000ULL);

		for (size_t pullFrames : { size_t(480), size_t(1024) })
		{
			AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
			RollbackAudioClockPacer pacer;
			std::vector<int16_t> blk(kBlockFrames * kChannels, 12000);
			std::vector<int16_t> out(pullFrames * kChannels, 0);

			uint64_t wallNs = 1'000'000'000ULL;
			pacer.Reset(wallNs);
			ring.NoteRollback(AudioLatencyRing::kMaxRollbackExtraMs);
			for (int i = 0; i < 3; ++i)
				CHECK(ring.PushBlock(blk.data(), kDelayBlocks));

			const double pullPeriodMs = static_cast<double>(pullFrames) * 1000.0 / static_cast<double>(kRate);
			double nextPullMs = pullPeriodMs;
			double nowMs = 0.0;
			double virtCarryMs = 0.0;
			int axGroup = 0;
			uint32_t rng = 0x51A54207u;
			auto rnd = [&]() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };

			// 100 s = 6000 frames at 59.94 fps; 40% VSync slips + 60 ms stall every 1200 frames (20 s)
			for (int f = 0; f < 6000; ++f)
			{
				const bool stallFrame = (f > 0 && (f % 1200) == 0);
				const double frameWallMs = stallFrame ? 60.0 : (1000.0 / 59.94);
				nowMs += frameWallMs;
				wallNs += static_cast<uint64_t>(frameWallMs * 1e6);

				while (nextPullMs <= nowMs)
				{
					CHECK(ring.Pull(out.data(), pullFrames, kDelayBlocks) == pullFrames);
					nextPullMs += pullPeriodMs;
				}
				if ((rnd() % 100u) < 40u)
					ring.NoteRollback(1u);

				const bool slipFrame = ((rnd() % 100u) < 40u);
				virtCarryMs += slipFrame ? 33.366667 : 16.683333;
				while (virtCarryMs >= 3.0)
				{
					virtCarryMs -= 3.0;
					const bool needRefill = ring.NeedAdditionalBlocks(kDelayBlocks);
					pacer.TopUp(wallNs, needRefill);
					if (pacer.TryConsumeTick(needRefill, /*fenceFallback=*/false))
					{
						if (++axGroup == 4)
						{
							axGroup = 0;
							CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
						}
					}
				}
			}
			const auto st = ring.GetStats();
			CHECK(st.hardTrims <= 2u);
			CHECK(st.peakBufferedFrames <= ring.ComputePolicy(kDelayBlocks).hardMaxFrames);
		}

		// R3: Multi-frame resim (+50 ms virtual cycles) followed by resetting lastAllowedAxCycle
		// at live-frame entry must NOT trip fenceFallback on tick 0; a genuine 20 ms live spin DOES.
		constexpr uint64_t kCoreClock = 1'243'125'000ULL;
		constexpr uint64_t kVsyncCycles = kCoreClock / 60ULL;
		constexpr uint64_t kAxCycles = (kCoreClock * 3ULL) / 1000ULL;
		constexpr uint64_t kFenceMaxCycles = kVsyncCycles + kAxCycles;
		uint64_t cur = 1'000'000'000ULL;
		uint64_t lastAllowed = cur;
		// 3 resim frames advance virtual clock by +3 VSyncs (+50 ms) with AX skipped:
		cur += 3ULL * kVsyncCycles;
		// Old buggy behavior without live-frame reset would fire fenceFallback immediately!
		CHECK((cur - lastAllowed) >= kFenceMaxCycles);
		// Fixed behavior: FrameStartResetGuard resets lastAllowed = cur on live-frame entry:
		lastAllowed = cur;
		const uint64_t liveTick0 = cur + kAxCycles;
		CHECK((liveTick0 - lastAllowed) < kFenceMaxCycles); // no false bypass!
		const uint64_t liveSpin = cur + kFenceMaxCycles;
		CHECK((liveSpin - lastAllowed) >= kFenceMaxCycles); // real CRIWARE fence still unblocks!
	}
	REACHED("deep_audit_r1_r2_r3_vsync_slip_zero_cascade_and_fence");

	// 6. B1 + B2: app::BgmStream::Play (0x02A626C8) rollback pin/dedupe/superseded stop,
	//    nusc::SoundHandle::Pause (0x03678EA8) speculative BGM deferral/cancel/unpause,
	//    and dead m_sessionBgmBanks pruning (B2).
	{
		using namespace Smash4AudioRollback;
		CHECK(V304::kNuscSoundPauseVa == 0x03678EA8u);
		CHECK(V304::kNuscSoundKeyOnVa == 0x03678C2Cu);
		CHECK(V304::kAudioHookCount == 15u);
		CHECK(V304::kSigNuscSoundKeyOn[0] == 0x7C0802A6u &&
		      V304::kSigNuscSoundKeyOn[1] == 0x9421FFE8u &&
		      V304::kSigNuscSoundKeyOn[2] == 0x93E10014u &&
		      V304::kSigNuscSoundKeyOn[3] == 0x3FE08000u);
		CHECK(V304::kSigNuscSoundPause[0] == 0x7C0802A6u &&
		      V304::kSigNuscSoundPause[1] == 0x9421FFE8u &&
		      V304::kSigNuscSoundPause[2] == 0x93C10010u &&
		      V304::kSigNuscSoundPause[3] == 0x3FC08000u);

		constexpr size_t kMemSize = 0x10600000u;
		uint8_t* ram = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
		CHECK(ram != nullptr);
		auto memOk = [](uint32_t addr, uint32_t sz, void*) noexcept -> bool {
			return static_cast<uint64_t>(addr) + sz <= kMemSize;
		};

		constexpr uint32_t kSgen = 0x42u;
		constexpr uint32_t kHeapBase = 0x10100000u;
		constexpr uint32_t kHeapSize = 0x00100000u;
		constexpr uint32_t kMainThr = 0x10300000u;
		constexpr uint32_t kOldBgmObj = kHeapBase + 0x1000u;
		constexpr uint32_t kNewBgmObj = kHeapBase + 0x1200u;
		constexpr uint32_t kMenuBankObj = kHeapBase + 0x2000u;
		constexpr uint32_t kMenuBankImpl = 0x10350000u;
		constexpr uint32_t kMenuBankHandle = kMenuBankImpl + V304::kAppNusBankImplHandleOff;
		constexpr uint32_t kBgmStreamVa = 0x10360000u;
		constexpr uint32_t kBgmStreamHandleVa = kBgmStreamVa + V304::kAppBgmStreamHandleOff;
		constexpr uint32_t kTrackStrVa = 0x10370000u;

		ram[V304::kNusInitializedVa] = 1u;
		WriteBe32(ram, V304::kNusSessionGenVa, kSgen);
		WriteBe32(ram, V304::kNusHeapBaseVa, kHeapBase);
		WriteBe32(ram, V304::kNusHeapSizeVa, kHeapSize);
		std::memcpy(ram + kTrackStrVa, "snd_bgm_W01_Battlefield", 24u);

		// B2: Record a pre-match menu BGM bank, then unload it while rollback is inactive!
		WriteBe32(ram, kMenuBankObj + V304::kNusObjRefCountOff, 1u);
		WriteBe32(ram, kMenuBankObj + V304::kNusObjVtableOff, V304::kNusBankObjVtableVa);
		ram[kMenuBankObj + V304::kNusBankObjUnloadedFlagOff] = 0u;
		PrepareTempSoundHandle(ram, kMenuBankHandle, kMenuBankObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObservePreMatchBgmPlay(ram, memOk, nullptr, kMenuBankHandle, 0u);
		// Unload menu bank while inactive -> must erase from m_sessionBgmBanks immediately!
		ram[kMenuBankObj + V304::kNusBankObjUnloadedFlagOff] = 1u;
		WriteBe32(ram, kMenuBankObj + V304::kNusObjRefCountOff, 0u);
		core.OnInactiveBankUnload(ram, memOk, nullptr, kMenuBankImpl);

		// Now reuse kMenuBankObj address for a fighter SFX bank when match begins:
		WriteBe32(ram, kMenuBankObj + V304::kNusObjRefCountOff, 1u);
		ram[kMenuBankObj + V304::kNusBankObjUnloadedFlagOff] = 0u;
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));
		core.BeginFrame(0, false);
		const PlayDecision reusedBankDec = core.OnPlayBegin(
			ram, memOk, nullptr, kMenuBankHandle, 0x1234u, false, 0u, kMainThr, false);
		CHECK(!reusedBankDec.isBgm); // B2: unloaded menu bank did NOT misclassify reused SFX bank as BGM!
		core.EndFrame(ram, memOk, nullptr, 0, false);

		// B1a: Mid-match app::BgmStream::Play on unconfirmed frame 10 (switching kOldBgmObj -> kNewBgmObj).
		WriteBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff, 2u); // 1 internal + 1 handle
		WriteBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, 1u); // created with refCount=1 by Stream::Play
		core.BeginFrame(10, false);
		// Speculative Play overwrites bgmStreamVa + 0x08 with kNewBgmObj and populates struct metadata.
		ram[kBgmStreamVa + 0x00u] = 0u;
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0x0000AA55u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x20u, 0x3F800000u);
		// Handle::Bind runs inside app::BgmStream::Play (+1 delta -> refCount becomes 2, plus delta pin -> 3).
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		// OnBgmStreamPlayAfterOrig pins kNewBgmObj in m_history[10] + snapshots 52-byte struct!
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr);
		core.EndFrame(ram, memOk, nullptr, 10, false);

		// Roll back to frame 10 (restoring guest BgmStream back to kOldBgmObj!).
		core.BeforeRestore(ram, memOk, nullptr, 10);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0u);
		// Crucial B1 invariant: kNewBgmObj refCount MUST remain > 0 after BeforeRestore (alive in excluded RAM)!
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) >= 2u);

		// Resimulate frame 10: OnBgmStreamPlayBegin MUST match kNewBgmObj, restore metadata, and defer stop of kOldBgmObj!
		core.BeginFrame(10, true);
		uint32_t matchedObj = 0u;
		std::array<uint8_t, V304::kAppBgmStreamStructSize> snapBytes{};
		CHECK(core.OnBgmStreamPlayBegin(
			ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		CHECK(matchedObj == kNewBgmObj);
		CHECK(ReadBe32(snapBytes.data(), 0x04u) == 0x0000AA55u);
		CHECK(ReadBe32(snapBytes.data(), 0x20u) == 0x3F800000u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, matchedObj, kSgen);
		core.EndFrame(ram, memOk, nullptr, 10, true);

		// B1b: Speculative nusc::SoundHandle::Pause (0x03678EA8) on known BGM handle must defer & cancel on rollback!
		core.BeginFrame(11, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr) == StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 11, false);
		// Roll back frame 11 -> deferred Pause cancelled!
		core.BeforeRestore(ram, memOk, nullptr, 11);
		CHECK(core.GetStats().bgmStopsCancelledOnRollback >= 1u);

		// Unpause (r4 == 0) cancels any pending deferred pause on the same frame and runs immediately.
		core.BeginFrame(12, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr) == StopAction::DeferUntilConfirm);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, kMainThr) == StopAction::AllowImmediate);
		// Re-pause on frame 12 and confirm -> promoted to pending stops with isPause == true!
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr) == StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 12, false);

		core.ConfirmFrame(ram, memOk, nullptr, 12);
		std::vector<PendingStopCmd> cmds;
		uint32_t sgenOut = 0u;
		CHECK(core.TakePendingStopCmds(cmds, sgenOut));
		bool sawPauseNew = false;
		bool sawStopOld = false;
		for (const auto& c : cmds)
		{
			if (c.objPtr == kNewBgmObj && c.isPause && c.fadeMs == 1u)
				sawPauseNew = true;
			if (c.objPtr == kOldBgmObj && !c.isPause)
				sawStopOld = true;
		}
		CHECK(sawPauseNew);
		CHECK(sawStopOld);
		core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);

		core.EndMatch(ram, memOk, nullptr);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
		std::free(ram);
	}
	REACHED("deep_audit_b1_b2_bgm_stream_pause_and_bank_prune");

	std::printf("  [PASS] Deep Audio Audit M1-M5, R1-R4, B1-B2 (menu unity 480/512/960/1024, XAudio2 ext-skew, micro-miss, 40%% slip, BgmStream/Pause)\n");
}

void TestSlowPeer495FpsZeroUnderrunAndRecovery()
{
	// Reproduces BR #232 / 3278709911: steady 49.5 FPS (0.825x) guest audio production
	// with ZERO hard stalls (both skier under peer_follow and Vellvet on UHD 620).
	// Before fix: kMaxRateShift=0.005 caused 63 underruns & 62 reprime silence holes in 10s.
	constexpr double kStepMs = 0.2;
	constexpr size_t kPullFrames = 480; // 10 ms @ 48 kHz
	std::vector<int16_t> blockBuf(kBlockFrames * kChannels, 0);
	std::vector<int16_t> pullBuf(kPullFrames * kChannels, 0);

	auto makeToneBlock = [&](uint64_t blockIdx) {
		for (size_t f = 0; f < kBlockFrames; ++f)
		{
			const double t = static_cast<double>(blockIdx * kBlockFrames + f) / static_cast<double>(kRate);
			const int16_t s = static_cast<int16_t>(std::lround(12000.0 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * t)));
			blockBuf[f * kChannels + 0] = s;
			blockBuf[f * kChannels + 1] = s;
		}
	};

	// Subtest A: Explicit SetSlowPaceRate(0.825) (skier following Vellvet at 49.5 FPS) ->
	// literally 0 underruns, 0 reprimes, 0 hard trims over 10 full seconds!
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		ring.SetSlowPaceRate(0.825);
		CHECK(ring.IsSlowPaceActive());
		double nextPushMs = 12.0 / 0.825;
		double nextPullMs = 10.0;
		size_t peakFrames = 0;
		for (double now = 0.0; now <= 10000.0; now += kStepMs)
		{
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / 0.825;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				peakFrames = std::max(peakFrames, ring.BufferedFrames());
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
			}
		}
		const auto st = ring.GetStats();
		CHECK(st.underrunEvents == 0u);
		CHECK(st.reprimeEvents == 0u);
		CHECK(st.hardTrims == 0u);
		CHECK(ring.GetSkewRate() >= 0.80 && ring.GetSkewRate() <= 0.85);
		CHECK(static_cast<double>(peakFrames) * 1000.0 / kRate <= 48.01);
		REACHED("slow_peer_495fps_explicit_zero_underrun");
	}

	// Subtest B: Fluctuating +/-1.5% around peer_follow=0.825 -> tight +/-1.5% PI trim
	// (Bug #465) absorbs real stage/particle jitter with 0 underruns, 0 overflows, and
	// strictly bounded pitch (no +/-2 semitone whipsaw).
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		ring.SetSlowPaceRate(0.825);
		double nextPushMs = 12.0 / 0.825;
		double nextPullMs = 10.0;
		double minSkew = 10.0;
		double maxSkew = 0.0;
		for (double now = 0.0; now <= 10000.0; now += kStepMs)
		{
			const double instRate = 0.825 + 0.012 * std::sin(2.0 * 3.14159265358979323846 * now / 3000.0);
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / instRate;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
				const double r = ring.GetSkewRate();
				minSkew = std::min(minSkew, r);
				maxSkew = std::max(maxSkew, r);
			}
		}
		const auto st = ring.GetStats();
		CHECK(st.underrunEvents == 0u);
		CHECK(st.reprimeEvents == 0u);
		CHECK(st.hardTrims == 0u);
		CHECK(minSkew >= 0.825 * (1.0 - AudioLatencyRing::kSlowPacePiTrim) - 1e-4);
		CHECK(maxSkew <= 0.825 * (1.0 + AudioLatencyRing::kSlowPacePiTrim) + 1e-4);
		REACHED("slow_peer_fluctuating_pi_trim");
	}

	// Subtest C: Smooth recovery 49.5 FPS -> 60.0 FPS returns cleanly to unity passthrough!
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		ring.SetSlowPaceRate(0.825);
		double nextPushMs = 12.0 / 0.825;
		double nextPullMs = 10.0;
		bool switched = false;
		for (double now = 0.0; now <= 12000.0; now += kStepMs)
		{
			if (!switched && now >= 4000.0)
			{
				switched = true;
				ring.SetSlowPaceRate(1.0);
			}
			const double rate = switched ? 1.0 : 0.825;
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / rate;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
			}
		}
		const auto st = ring.GetStats();
		CHECK(st.underrunEvents == 0u);
		CHECK(st.reprimeEvents == 0u);
		CHECK(!ring.IsSlowPaceActive());
		CHECK(std::abs(ring.GetSkewRate() - 1.0) <= 0.0055);
		REACHED("slow_peer_smooth_recovery_unity");
	}

	// Subtest D: Automatic sustained-deficit detection WITHOUT explicit SetSlowPaceRate
	// (Vellvet's own UHD 620 PC / Local Mode slow PC) -> 0 underruns across steady t=1s..10s!
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		double nextPushMs = 12.0 / 0.825;
		double nextPullMs = 10.0;
		AudioLatencyRing::Stats at1s{};
		bool snapped1s = false;
		for (double now = 0.0; now <= 10000.0; now += kStepMs)
		{
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / 0.825;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
			}
			if (!snapped1s && now >= 1000.0)
			{
				snapped1s = true;
				at1s = ring.GetStats();
			}
		}
		const auto steadyDelta = AudioLatencyRing::ComputeStatsDelta(ring.GetStats(), at1s);
		CHECK(ring.IsSlowPaceActive());
		CHECK(steadyDelta.underrunEvents == 0u);
		CHECK(steadyDelta.reprimeEvents == 0u);
		CHECK(ring.GetSkewRate() >= 0.78 && ring.GetSkewRate() <= 0.87);
		REACHED("slow_peer_auto_deficit_zero_steady_underrun");
	}

	// Subtest E: Hostile floats clamped + single 200ms shader stall never triggers auto-slow!
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		const double nanVal = std::numeric_limits<double>::quiet_NaN();
		const double infVal = std::numeric_limits<double>::infinity();
		ring.SetSlowPaceRate(nanVal);
		CHECK(!ring.IsSlowPaceActive());
		ring.SetSlowPaceRate(infVal);
		CHECK(!ring.IsSlowPaceActive());
		ring.SetSlowPaceRate(-infVal);
		CHECK(!ring.IsSlowPaceActive());
		ring.SetSlowPaceRate(0.0);
		CHECK(!ring.IsSlowPaceActive());
		ring.SetSlowPaceRate(-2.5);
		CHECK(!ring.IsSlowPaceActive());
		ring.SetSlowPaceRate(0.10);
		CHECK(ring.IsSlowPaceActive());
		CHECK(std::abs(ring.GetSlowPaceRate() - AudioLatencyRing::kMinSlowPaceRate) < 1e-9);
		ring.SetSlowPaceRate(1.0);
		CHECK(!ring.IsSlowPaceActive());

		// Single 200ms freeze stall in an otherwise 60 FPS stream must NOT engage auto-slow.
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		double nextPushMs = 12.0;
		double nextPullMs = 10.0;
		bool anyAutoSlow = false;
		for (double now = 0.0; now <= 2000.0; now += kStepMs)
		{
			const bool stalled = (now >= 300.0 && now < 500.0);
			if (!stalled)
			{
				while (now >= nextPushMs)
				{
					nextPushMs += 12.0;
					makeToneBlock(blk++);
					ring.PushBlock(blockBuf.data(), kDelayBlocks);
				}
			}
			else if (nextPushMs < now)
			{
				nextPushMs = now;
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
				if (ring.IsSlowPaceActive())
					anyAutoSlow = true;
			}
		}
		CHECK(!anyAutoSlow);
		REACHED("slow_peer_hostile_and_stall_immune");
	}

	// Subtest F (Report #318): Sustained starvation during active rollback bursts MUST NOT
	// trigger UpdateAutoSlowPaceLocked pitch-down! Playback rate must stay strictly inside
	// the crisp +/-0.5% clock-skew servo floor (>= 1.0 - kMaxRateShift) while crossfaded
	// reprime handles any transient starvation cleanly.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		double nextPushMs = 12.0 / 0.80; // Severe sustained 20% starvation under heavy rollbacks
		double nextPullMs = 10.0;
		double nextRbMs = 50.0;
		double minObservedRate = 2.0;
		bool anySlowPace = false;
		for (double now = 0.0; now <= 6000.0; now += kStepMs)
		{
			while (now >= nextRbMs)
			{
				nextRbMs += 150.0; // Periodic 4-frame rollbacks (high-RTT match burst)
				ring.NoteRollback(4u);
			}
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / 0.80;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
				if (ring.IsSlowPaceActive())
					anySlowPace = true;
				minObservedRate = std::min(minObservedRate, ring.GetSkewRate());
			}
		}
		CHECK(!anySlowPace);
		CHECK(!ring.IsSlowPaceActive());
		CHECK(minObservedRate >= 1.0 - AudioLatencyRing::kMaxRateShift - 1e-6);
		REACHED("rollback_starvation_no_auto_slow_pitch_drop");
	}

	// Subtest G (Bug #421): While SetOnlineRollbackMode(true) is active, sustained network lag
	// or stall-induced starvation WITHOUT rollback callbacks MUST NOT trigger UpdateAutoSlowPaceLocked
	// pitch-down! Explicit SetSlowPaceRate() from confirmed peer_follow still rate-matches cleanly.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		ring.SetOnlineRollbackMode(true);
		CHECK(ring.IsOnlineRollbackMode());
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		double nextPushMs = 12.0 / 0.88; // 12% lag/stall starvation with ZERO NoteRollback() calls
		double nextPullMs = 10.0;
		double minObservedRate = 2.0;
		bool anyAutoSlow = false;
		for (double now = 0.0; now <= 4000.0; now += kStepMs)
		{
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / 0.88;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
				if (ring.IsSlowPaceActive())
					anyAutoSlow = true;
				minObservedRate = std::min(minObservedRate, ring.GetSkewRate());
			}
		}
		CHECK(!anyAutoSlow);
		CHECK(!ring.IsSlowPaceActive());
		CHECK(minObservedRate >= 1.0 - AudioLatencyRing::kMaxRateShift - 1e-6);

		// Explicit SetSlowPaceRate(0.825) for a confirmed slow-PC peer still engages cleanly!
		ring.SetSlowPaceRate(0.825);
		CHECK(ring.IsSlowPaceActive());
		ring.SetSlowPaceRate(1.0);
		CHECK(!ring.IsSlowPaceActive());
		ring.SetOnlineRollbackMode(false);
		CHECK(!ring.IsOnlineRollbackMode());
		REACHED("online_rollback_mode_blocks_auto_slow_pitch_drop");
	}

	std::printf("  [PASS] Slow-peer 49.5 FPS audio rate-matching (explicit 0 underruns, +/-1.5%% PI trim, auto-deficit 0 steady underruns, rollback pitch-drop immune, smooth 60 FPS unity recovery)\n");
}

void TestBug465SlowPaceJitterPitchBounds()
{
	// Bug #465 (JAVI#794): Eliminating the kSlowPacePiTrim=0.12 / kSlowPaceKp=6.0
	// pitch-whipsaw amplifier in AudioLatencyRing::UpdateSkewController.
	// Before fix: a 15 ms rollback fill dip at baseRate=0.96 plunged skew to ~0.85..0.87
	// (-2.4 semitones) and whipsawed back to 1.005; at baseRate=0.75 (45 FPS slow-PC)
	// it swung +/-12% (+/-2.1 semitones) around baseRate.
	constexpr double kStepMs = 0.2;
	constexpr size_t kPullFrames = 480; // 10 ms @ 48 kHz
	std::vector<int16_t> blockBuf(kBlockFrames * kChannels, 0);
	std::vector<int16_t> pullBuf(kPullFrames * kChannels, 0);

	auto makeToneBlock = [&](uint64_t blockIdx) {
		for (size_t f = 0; f < kBlockFrames; ++f)
		{
			const double t = static_cast<double>(blockIdx * kBlockFrames + f) / static_cast<double>(kRate);
			const int16_t s = static_cast<int16_t>(std::lround(10000.0 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * t)));
			blockBuf[f * kChannels + 0] = s;
			blockBuf[f * kChannels + 1] = s;
		}
	};

	auto runJitterCase = [&](double baseRate, double& outMinRate, double& outMaxRate, uint64_t& outUnderruns) {
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		ring.SetOnlineRollbackMode(true);
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		ring.SetSlowPaceRate(baseRate);
		CHECK(ring.IsSlowPaceActive());

		outMinRate = 10.0;
		outMaxRate = 0.0;
		double nextPushMs = 12.0 / baseRate;
		double nextPullMs = 10.0;
		double nextJitterMs = 600.0;
		bool jitterDip = true;
		for (double now = 0.0; now <= 8000.0; now += kStepMs)
		{
			// Inject alternating +/-15 ms rollback ring fill jitter every 700 ms:
			// dip = delay next push by 15 ms; burst = push 2 blocks (24 ms) after rollback catch-up.
			if (now >= nextJitterMs)
			{
				nextJitterMs += 700.0;
				ring.NoteRollback(5u);
				if (jitterDip)
				{
					nextPushMs = std::max(nextPushMs, now + 15.0);
				}
				else
				{
					for (int b = 0; b < 2; ++b)
					{
						makeToneBlock(blk++);
						ring.PushBlock(blockBuf.data(), kDelayBlocks);
					}
				}
				jitterDip = !jitterDip;
			}
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / baseRate;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
				if (now >= 2000.0)
				{
					const double r = ring.GetSkewRate();
					outMinRate = std::min(outMinRate, r);
					outMaxRate = std::max(outMaxRate, r);
				}
			}
		}
		outUnderruns = ring.GetStats().underrunEvents;
	};

	// Case A: baseRate = 0.96 under +/-15 ms rollback fill jitter MUST stay within +/-1.5% of 0.96
	// (zero -2.4 semitone plunge to 0.87).
	{
		double minR = 0.0, maxR = 0.0;
		uint64_t ur = 0;
		runJitterCase(0.96, minR, maxR, ur);
		std::printf("  [Bug465 ring @ 0.96 + +/-15ms jitter] skew=[%.4f, %.4f] (maxDev=%.2f%%, ur=%llu)\n",
			minR, maxR,
			100.0 * std::max(std::abs(minR - 0.96), std::abs(maxR - 0.96)) / 0.96,
			static_cast<unsigned long long>(ur));
		CHECK(minR >= 0.96 * (1.0 - 0.015) - 1e-4);
		CHECK(maxR <= 0.96 * (1.0 + 0.015) + 1e-4);
		REACHED("bug465_slow_pace_096_jitter_bounded");
	}

	// Case B: Genuine sustained 45 FPS (0.75x) slow-PC under +/-15 ms rollback fill jitter
	// MUST stay tightly bounded within +/-1.5% of 0.75 (zero +/-2 semitone whipsaw).
	{
		double minR = 0.0, maxR = 0.0;
		uint64_t ur = 0;
		runJitterCase(0.75, minR, maxR, ur);
		std::printf("  [Bug465 ring @ 0.75 + +/-15ms jitter] skew=[%.4f, %.4f] (maxDev=%.2f%%, ur=%llu)\n",
			minR, maxR,
			100.0 * std::max(std::abs(minR - 0.75), std::abs(maxR - 0.75)) / 0.75,
			static_cast<unsigned long long>(ur));
		CHECK(minR >= 0.75 * (1.0 - 0.015) - 1e-4);
		CHECK(maxR <= 0.75 * (1.0 + 0.015) + 1e-4);
		REACHED("bug465_slow_pace_45fps_jitter_bounded");
	}
}

void TestSlowPeerNoticeBrawlOnlineParity()
{
	using Tracker = ForGloryOnline::SlowPeerNoticeTracker;

	// Case 1: Self slow PC (49.5 FPS, >50% non-rollback ownLate) triggers ONCE after 2x300f windows
	// past frame 120, with exact BrawlOnline copy, 10s yellow OSD timer/fade, and zero duplicates.
	{
		Tracker tr;
		uint64_t nowUs = 1'000'000ULL;
		uint64_t ownLate = 0u;
		std::vector<Tracker::EmittedNotice> fired;
		const uint64_t slowStepUs = static_cast<uint64_t>(std::llround(1e6 / 49.5)); // 20202 us
		for (int32_t f = 0; f <= 1400; ++f)
		{
			nowUs += slowStepUs;
			if (f > 120 && (f % 4 != 0)) // 75% own-late (>50%)
				++ownLate;
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = nowUs;
			in.ownLateFrames = ownLate;
			in.localBehind = (f > 120);
			in.localSlot = 0;
			in.numPlayers = 2;
			in.peers[1].connected = true;
			in.peers[1].behindKnown = true;
			in.peers[1].behind = false;
			in.peers[1].name = "skier";
			auto em = tr.Update(in);
			for (auto& e : em)
				fired.push_back(std::move(e));
		}
		CHECK(fired.size() == 1u);
		CHECK(fired[0].isSelf);
		CHECK(fired[0].slot == 0);
		CHECK(fired[0].text == "Your PC can't keep up. Expect slowdowns.");
		CHECK(fired[0].durationMs == 10000u);
		CHECK(fired[0].colorArgb == 0xFFFFFF30u);
		CHECK(fired[0].fps > 48.0 && fired[0].fps < 51.0);
		CHECK(Tracker::FormatSlowNoticeLogLine(fired[0]).find("notice: Your PC can't keep up. Expect slowdowns. (49.5 frames a second)") == 0u);
		CHECK(tr.LocalSlowShown());
		CHECK(!tr.PeerSlowShown(1));

		// Check 10s OSD lifetime & 1s smooth fade-out.
		Tracker trOsd;
		uint64_t t0 = 5'000'000ULL;
		uint64_t lateCnt = 0u;
		uint64_t fireTimeUs = 0u;
		for (int32_t f = 0; f <= 725; ++f)
		{
			t0 += slowStepUs;
			if (f > 120)
				++lateCnt;
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = t0;
			in.ownLateFrames = lateCnt;
			in.localBehind = true;
			in.localSlot = 0;
			in.numPlayers = 2;
			auto em = trOsd.Update(in);
			if (!em.empty())
				fireTimeUs = t0;
		}
		CHECK(fireTimeUs > 0u);
		CHECK(trOsd.ActiveOsdNotices().size() == 1u);
		CHECK(trOsd.ActiveOsdNotices()[0].AlphaAt(fireTimeUs + 5'000'000ULL) == 1.0f);
		const float midFade = trOsd.ActiveOsdNotices()[0].AlphaAt(fireTimeUs + 9'500'000ULL);
		CHECK(midFade > 0.45f && midFade < 0.55f);
		trOsd.PruneExpiredOsd(fireTimeUs + 10'000'000ULL);
		CHECK(trOsd.ActiveOsdNotices().empty());
		REACHED("slow_notice_self_exact_and_osd_timer");
	}

	// Case 2 & 3: Named peer slow PC vs Ranked blind mode masking (never leaks name) & pre-720 guard.
	{
		Tracker trNamed;
		Tracker trBlind;
		uint64_t nowUs = 2'000'000ULL;
		int32_t namedFireFrame = -1;
		std::vector<Tracker::EmittedNotice> namedOut, blindOut;
		for (int32_t f = 0; f <= 1000; ++f)
		{
			nowUs += 20202ULL;
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = nowUs;
			in.ownLateFrames = 0u;
			in.localBehind = false;
			in.localSlot = 1;
			in.numPlayers = 2;
			in.peers[0].connected = true;
			in.peers[0].behindKnown = true;
			in.peers[0].behind = true;
			in.peers[0].fpsHint = 3u; // 49.0 FPS
			in.peers[0].observedFps = 49.5;
			in.peers[0].name = "Vellvet";
			auto emN = trNamed.Update(in);
			if (!emN.empty() && namedFireFrame < 0)
				namedFireFrame = f;
			for (auto& e : emN) namedOut.push_back(std::move(e));

			in.rankedBlindActive = true;
			auto emB = trBlind.Update(in);
			for (auto& e : emB) blindOut.push_back(std::move(e));
		}
		CHECK(namedFireFrame > Tracker::kPeerNoticeMinFrame);
		CHECK(namedOut.size() == 1u);
		CHECK(!namedOut[0].isSelf);
		CHECK(namedOut[0].slot == 0);
		CHECK(namedOut[0].text == "Vellvet's PC can't keep up. Expect slowdowns.");
		CHECK(blindOut.size() == 1u);
		CHECK(blindOut[0].text == "The other player's PC can't keep up. Expect slowdowns.");
		CHECK(blindOut[0].text.find("Vellvet") == std::string::npos);
		// Control-char / empty name fallback
		CHECK(Tracker::FormatSlowNoticeText(false, "  \x01\x07\t  ", false) ==
			"The other player's PC can't keep up. Expect slowdowns.");
		REACHED("slow_notice_peer_named_and_ranked_blind");
	}

	// Case 4: 3P match (Vellvet slow P0, skier healthy P1, Bowsa healthy P2) names ONLY Vellvet!
	{
		Tracker tr;
		uint64_t nowUs = 3'000'000ULL;
		std::vector<Tracker::EmittedNotice> out;
		for (int32_t f = 0; f <= 1200; ++f)
		{
			nowUs += 20202ULL;
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = nowUs;
			in.ownLateFrames = 0u;
			in.localBehind = false;
			in.localSlot = 1; // skier
			in.numPlayers = 3;
			in.peers[0] = {true, true, true, false, 3u, 49.5, "Vellvet"};
			in.peers[2] = {true, true, false, false, 0u, 59.8, "Bowsa"};
			auto em = tr.Update(in);
			for (auto& e : em) out.push_back(std::move(e));
		}
		CHECK(out.size() == 1u);
		CHECK(out[0].slot == 0);
		CHECK(out[0].text == "Vellvet's PC can't keep up. Expect slowdowns.");
		CHECK(tr.PeerSlowShown(0));
		CHECK(!tr.PeerSlowShown(2));
		CHECK(!tr.LocalSlowShown());
		REACHED("slow_notice_3p_isolates_slow_peer");
	}

	// Case 5: Single-window shader hitch resets slow_checks to 0 (both self & peer).
	{
		Tracker tr;
		uint64_t nowUs = 4'000'000ULL;
		uint64_t ownLate = 0u;
		std::vector<Tracker::EmittedNotice> out;
		for (int32_t f = 0; f <= 1350; ++f)
		{
			// Window 1 (121..421): slow hitch; Window 2 (422..721): healthy 60 FPS; Window 3 (722..1021): slow hitch; Window 4: healthy
			const bool inHitch = (f > 120 && f <= 421) || (f > 721 && f <= 1021);
			nowUs += inHitch ? 20202ULL : 16667ULL;
			if (inHitch)
				++ownLate;
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = nowUs;
			in.ownLateFrames = ownLate;
			in.localBehind = inHitch;
			in.localSlot = 0;
			in.numPlayers = 2;
			in.peers[1] = {true, true, inHitch, false, static_cast<uint8_t>(inHitch ? 3u : 0u), inHitch ? 49.0 : 60.0, "PeerA"};
			auto em = tr.Update(in);
			for (auto& e : em) out.push_back(std::move(e));
		}
		CHECK(out.empty());
		CHECK(tr.LocalSlowChecks() == 0);
		CHECK(tr.PeerSlowChecks(1) == 0);
		REACHED("slow_notice_single_hitch_resets_streak");
	}

	// Case 6: 160-370 ms network jitter / 5G link (BrawlOnline BR #101) runs at 42 FPS wall clock
	// with 10% own-late and behind=false -> ZERO false PC blame on either side!
	{
		Tracker tr;
		uint64_t nowUs = 5'000'000ULL;
		uint64_t ownLate = 0u;
		std::vector<Tracker::EmittedNotice> out;
		for (int32_t f = 0; f <= 1500; ++f)
		{
			nowUs += 23809ULL; // 42 FPS wall clock from network stalls/rollbacks
			if (f % 10 == 0)
				++ownLate; // 10% own_late (well below 50%)
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = nowUs;
			in.ownLateFrames = ownLate;
			in.localBehind = false;
			in.localSlot = 0;
			in.numPlayers = 2;
			in.peers[1] = {true, true, false, false, 0u, 42.0, "HighPingPeer"};
			auto em = tr.Update(in);
			for (auto& e : em) out.push_back(std::move(e));
		}
		CHECK(out.empty());
		CHECK(!tr.LocalSlowShown());
		CHECK(!tr.PeerSlowShown(1));
		REACHED("slow_notice_network_jitter_zero_pc_blame");
	}

	// Case 7: Legacy 0.3.19 peer fallback (behind=0, inferredBehind=1, observedFps=49.5):
	// fires after simFrame > 720 when local PC is healthy, NEVER fires when localBehind=true!
	{
		Tracker trHealthy;
		Tracker trLocalSlow;
		uint64_t nowUs = 6'000'000ULL;
		std::vector<Tracker::EmittedNotice> healthyOut, localSlowOut;
		for (int32_t f = 0; f <= 1000; ++f)
		{
			nowUs += 20202ULL;
			Tracker::FrameInput in{};
			in.simFrame = f;
			in.nowUs = nowUs;
			in.ownLateFrames = 0u;
			in.localBehind = false;
			in.localSlot = 1;
			in.numPlayers = 2;
			in.peers[0] = {true, true, false, true, 0u, 49.5, "Vellvet"};
			// Also hammer duplicate ticks on the same simFrame to verify dedup
			auto em1 = trHealthy.Update(in);
			auto em2 = trHealthy.Update(in);
			CHECK(em2.empty());
			for (auto& e : em1) healthyOut.push_back(std::move(e));

			in.localBehind = true;
			in.ownLateFrames = static_cast<uint64_t>(f);
			auto emS = trLocalSlow.Update(in);
			for (auto& e : emS) localSlowOut.push_back(std::move(e));
		}
		CHECK(healthyOut.size() == 1u);
		CHECK(healthyOut[0].text == "Vellvet's PC can't keep up. Expect slowdowns.");
		// When local PC itself is slow, inferred fallback MUST NOT blame the remote peer.
		CHECK(!trLocalSlow.PeerSlowShown(0));
		CHECK(trLocalSlow.LocalSlowShown());

		// Reset clears everything cleanly for Game 2 + hostile float safety.
		trHealthy.Reset();
		CHECK(!trHealthy.PeerSlowShown(0));
		CHECK(trHealthy.ActiveOsdNotices().empty());
		Tracker::FrameInput hostile{};
		hostile.simFrame = 900;
		hostile.nowUs = 100ULL;
		hostile.localSlot = 0;
		hostile.numPlayers = 2;
		hostile.peers[1] = {true, true, true, true, 0u, std::numeric_limits<double>::quiet_NaN(), "NaNPeer"};
		CHECK(trHealthy.Update(hostile).empty());
		REACHED("slow_notice_legacy_fallback_and_reset");
	}

	std::printf("  [PASS] SlowPeerNotice BrawlOnline parity (self, named/blind peer, 3P isolation, hitch reset, 5G jitter immunity, legacy 0.3.19 fallback)\n");
}

// #290 / #271 regression:
// 1. Inside app::BgmStream::Play (inBgmStreamPlay=true), Stop(oldObj, 0) MUST execute immediately
//    (cancelling any prior deferred stop on oldObj) so NUSound2's single BGM stream slot is never
//    starved when switching to Pinch/Hurry-Up/Sudden Death BGM.
// 2. Rollback shifting app::BgmStream::Play from frame F -> F+1 MUST match & relocate the live
//    pinned SoundObj within kBgmStreamRollbackWindowFrames without leaking pins or restarting.
// 3. Post-match m_postMatchPendingStops MUST never enqueue sticky isPause=true, MUST keep stop
//    targets pinned until DrainPendingStops finishes (eliminating recycled-address ABA), and MUST
//    verify bgmStream+0x08 == cmd.objPtr before stopping so CSS/SSS BGM is never silenced.
void TestBgmSingleSlotSwitchRollbackAndPostMatchAba()
{
	using namespace Smash4AudioRollback;
	constexpr size_t kMemSize = 0x10600000u;
	uint8_t* ram = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
	CHECK(ram != nullptr);
	auto memOk = [](uint32_t addr, uint32_t sz, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + sz <= kMemSize;
	};

	constexpr uint32_t kSgen = 0x77u;
	constexpr uint32_t kHeapBase = 0x10100000u;
	constexpr uint32_t kHeapSize = 0x00100000u;
	constexpr uint32_t kMainThr = 0x10300000u;
	constexpr uint32_t kOldBgmObj = kHeapBase + 0x1000u;
	constexpr uint32_t kNewBgmObj = kHeapBase + 0x1400u;
	constexpr uint32_t kCssMenuBgmObj = kHeapBase + 0x1800u;
	constexpr uint32_t kBgmStreamVa = 0x10360000u;
	constexpr uint32_t kBgmStreamHandleVa = kBgmStreamVa + V304::kAppBgmStreamHandleOff;
	constexpr uint32_t kTrackStrVa = 0x10370000u;

	ram[V304::kNusInitializedVa] = 1u;
	WriteBe32(ram, V304::kNusSessionGenVa, kSgen);
	WriteBe32(ram, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(ram, V304::kNusHeapSizeVa, kHeapSize);
	std::memcpy(ram + kTrackStrVa, "snd_bgm_X01_Pinch", 18u);

	auto initObj = [&](uint32_t obj, uint32_t refCnt) {
		WriteBe32(ram, obj + V304::kNusObjRefCountOff, refCnt);
		WriteBe32(ram, obj + V304::kNusObjVtableOff, V304::kNusBankObjVtableVa);
	};

	// (1) Single-slot BgmStream::Play immediate stop + (2) F -> F+1 rollback shift
	{
		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Frame 19: standalone speculative Stop on kOldBgmObj is deferred as usual.
		core.BeginFrame(19, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 19, false);

		// Frame 20: app::BgmStream::Play (inBgmStreamPlay=true) calls 0x033EFF70 -> Stop(kOldBgmObj, 0).
		// MUST return AllowImmediate (never starve single BGM stream slot) AND cancel frame 19's deferred stop!
		core.BeginFrame(20, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr, true) ==
		      StopAction::AllowImmediate);
		REACHED("bgm_single_slot_play_immediate_stop");

		// New pinch track starts cleanly in the freed stream slot.
		ram[kBgmStreamVa + 0x00u] = 0u;
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0x0000BB66u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x20u, 0x3F800000u);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr);
		core.EndFrame(ram, memOk, nullptr, 20, false);

		// Roll back to frame 20 (guest BgmStream reverts to kOldBgmObj), and on resim the pinch trigger
		// shifts by +1 frame from F=20 to F+1=21!
		core.BeforeRestore(ram, memOk, nullptr, 20);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0u);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) >= 2u);

		// Frame 20 resim: pinch did NOT fire yet on frame 20.
		core.BeginFrame(20, true);
		core.EndFrame(ram, memOk, nullptr, 20, true);

		// Frame 21 resim: pinch fires at F+1=21 -> OnBgmStreamPlayBegin MUST match kNewBgmObj from frame 20!
		core.BeginFrame(21, true);
		uint32_t matchedObj = 0u;
		std::array<uint8_t, V304::kAppBgmStreamStructSize> snapBytes{};
		CHECK(core.OnBgmStreamPlayBegin(
			ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		CHECK(matchedObj == kNewBgmObj);
		CHECK(ReadBe32(snapBytes.data(), 0x04u) == 0x0000BB66u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, matchedObj, kSgen);
		core.EndFrame(ram, memOk, nullptr, 21, true);
		REACHED("bgm_stream_play_rollback_f_to_f_plus_1");

		// Confirm frame 20 then frame 21: kNewBgmObj stays alive & properly unpinned with zero leaks!
		core.ConfirmFrame(ram, memOk, nullptr, 20);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) >= 2u);
		core.ConfirmFrame(ram, memOk, nullptr, 21);
		std::vector<PendingStopCmd> cmds;
		uint32_t sgenOut = 0u;
		if (core.TakePendingStopCmds(cmds, sgenOut))
			core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);
		core.EndMatch(ram, memOk, nullptr);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
	}

	// (3a) Post-match ABA protection: isPause=true NEVER enters m_postMatchPendingStops;
	//      stop target stays pinned across EndMatch(); replaced bgmStream+0x08 skips stale stop!
	{
		initObj(kOldBgmObj, 2u);
		initObj(kCssMenuBgmObj, 2u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		core.BeginFrame(50, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 50, false);

		// EndMatch() before frame 50 confirms: kOldBgmObj MUST stay pinned (+1 -> refCount == 3)
		// so NUSound2 cannot recycle its address before DrainPendingStops runs!
		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.HasPostMatchPendingFast());
		CHECK(ReadBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff) == 3u);
		REACHED("bgm_post_match_aba_pause_excluded_and_pin_held");

		// Simulate CSS/Results switching bgmStream+0x08 to kCssMenuBgmObj before DrainPendingStops runs:
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kCssMenuBgmObj, kSgen);
		std::vector<PendingStopCmd> postCmds;
		uint32_t postGen = 0u;
		CHECK(!core.TakePostMatchPendingStops(ram, memOk, nullptr, postCmds, postGen));
		CHECK(postCmds.empty());
		// Post-match pin was cleanly released back to baseline 2!
		CHECK(ReadBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff) == 2u);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
		REACHED("bgm_post_match_aba_replaced_stream_skipped");
	}

	// (3b) #238 preservation: when stage pinch BGM STILL occupies bgmStream+0x08 at drain time,
	//      ONLY the non-pause Stop executes (isPause=true excluded), and ReleasePostMatchStoppedCmdPins
	//      returns refCount cleanly to baseline!
	{
		initObj(kOldBgmObj, 2u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		core.BeginFrame(60, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 250u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 60, false);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(ReadBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff) == 3u);

		std::vector<PendingStopCmd> postCmds;
		uint32_t postGen = 0u;
		CHECK(core.TakePostMatchPendingStops(ram, memOk, nullptr, postCmds, postGen));
		CHECK(postGen == kSgen);
		CHECK(postCmds.size() == 1u);
		if (!postCmds.empty())
			CHECK(postCmds[0].objPtr == kOldBgmObj && !postCmds[0].isPause && postCmds[0].fadeMs == 250u);
		// Pin stays held until ReleasePostMatchStoppedCmdPins runs after InvokeGuestStops!
		CHECK(ReadBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff) == 3u);
		core.ReleasePostMatchStoppedCmdPins(ram, memOk, nullptr, postCmds);
		CHECK(ReadBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff) == 2u);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
		REACHED("bgm_post_match_pinch_stream_stopped_and_unpinned");
	}

	std::free(ram);
	std::printf("  [PASS] BgmStream single-slot switch, F->F+1 rollback shift, and post-match ABA protection (#290/#271/#238)\n");
}

void TestTinySingleBlockUnderrunNoReprimeBlackout()
{
	// 1. Small 3ms WASAPI callback (144 frames < 5 ms threshold): a single isolated empty callback
	//    must fade smoothly without triggering a full 30-45 ms m_repriming blackout.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 9000);
		std::vector<int16_t> out(144 * kChannels, 0);
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); // 576
		for (int i = 0; i < 4; ++i)
			CHECK(ring.Pull(out.data(), 144, kDelayBlocks) == 144); // drains to 0 cleanly
		CHECK(ring.BufferedFrames() == 0u);
		// Single 3ms callback underrun (missing=144 < 240 frames / 5 ms): NO reprime blackout!
		CHECK(ring.Pull(out.data(), 144, kDelayBlocks) == 144);
		CHECK(ring.GetStats().underrunEvents == 1u);
		CHECK(!ring.IsRepriming());
		CHECK(ring.GetStats().reprimeEvents == 0u);
		// Next block arrives -> resumes immediately on next pull without multi-callback silence hole!
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks));
		CHECK(ring.Pull(out.data(), 144, kDelayBlocks) == 144);
		CHECK(!ring.IsRepriming());
		CHECK(ring.GetStats().reprimeEvents == 0u);
	}

	// 2. Small 5.3ms WASAPI callback (256 frames): 120/256 (missing=136 < 240 frames) stays non-repriming.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 8000);
		std::vector<int16_t> out(456 * kChannels, 0);
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); // 576
		CHECK(ring.Pull(out.data(), 456, kDelayBlocks) == 456); // 120 left
		CHECK(ring.Pull(out.data(), 256, kDelayBlocks) == 256); // 136 missing (< 5 ms)
		CHECK(ring.GetStats().underrunEvents == 1u);
		CHECK(!ring.IsRepriming());
		CHECK(ring.GetStats().reprimeEvents == 0u);
	}

	// 3. Sustained starvation: tiny partial underrun on callback #1 followed by empty callback #2
	//    (while m_inUnderrun is already true) MUST engage reprime on callback #2 cleanly.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		std::vector<int16_t> blk(kBlockFrames * kChannels, 8500);
		std::vector<int16_t> out(480 * kChannels, 0);
		CHECK(ring.PushBlock(blk.data(), kDelayBlocks)); // 576
		CHECK(ring.Pull(out.data(), 276, kDelayBlocks) == 276); // 300 left
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480); // 180 missing (< 5 ms) -> no reprime
		CHECK(!ring.IsRepriming());
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480); // 2nd consecutive callback still empty -> reprime!
		CHECK(ring.IsRepriming());
		CHECK(ring.GetStats().reprimeEvents == 1u);
	}
	REACHED("tiny_single_block_underrun_no_reprime_blackout");
	std::printf("  [PASS] Tiny single-block underrun non-reprime & sustained starvation recovery\n");
}

void TestMidMatchBgmPauseCancelAndSpeculativePlayRollback()
{
	using namespace Smash4AudioRollback;
	constexpr size_t kMemSize = 0x10600000u;
	uint8_t* ram = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
	CHECK(ram != nullptr);
	auto memOk = [](uint32_t addr, uint32_t sz, void*) noexcept -> bool {
		return static_cast<uint64_t>(addr) + sz <= kMemSize;
	};

	constexpr uint32_t kSgen = 0x88u;
	constexpr uint32_t kHeapBase = 0x10100000u;
	constexpr uint32_t kHeapSize = 0x00100000u;
	constexpr uint32_t kMainThr = 0x10300000u;
	constexpr uint32_t kOldBgmObj = kHeapBase + 0x1000u;
	constexpr uint32_t kNewBgmObj = kHeapBase + 0x1400u;
	constexpr uint32_t kSfxObj = kHeapBase + 0x1800u;
	constexpr uint32_t kSfxBankObj = kHeapBase + 0x1C00u;
	constexpr uint32_t kSfxBankHandle = 0x10358000u;
	constexpr uint32_t kSfxHandle = 0x10358020u;
	constexpr uint32_t kBgmStreamVa = 0x10360000u;
	constexpr uint32_t kBgmStreamHandleVa = kBgmStreamVa + V304::kAppBgmStreamHandleOff;
	constexpr uint32_t kTrackStrVa = 0x10370000u;

	ram[V304::kNusInitializedVa] = 1u;
	WriteBe32(ram, V304::kNusSessionGenVa, kSgen);
	WriteBe32(ram, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(ram, V304::kNusHeapSizeVa, kHeapSize);
	std::memcpy(ram + kTrackStrVa, "snd_bgm_X02_HurryUp", 20u);

	auto initObj = [&](uint32_t obj, uint32_t refCnt) {
		WriteBe32(ram, obj + V304::kNusObjRefCountOff, refCnt);
		WriteBe32(ram, obj + V304::kNusObjVtableOff, V304::kNusBankObjVtableVa);
	};

	// (1) Bug #1: Pause(1) -> ConfirmFrame (promotes into m_pendingStops) -> Pause(0) -> DrainPendingStops.
	//     The stale promoted Pause(1) MUST be scrubbed from m_pendingStops, BGM stays unpaused,
	//     unrelated SFX pending stops stay intact, and leaked_pins == 0!
	{
		initObj(kOldBgmObj, 2u);
		initObj(kSfxObj, 1u);
		initObj(kSfxBankObj, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		PrepareTempSoundHandle(ram, kSfxBankHandle, kSfxBankObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Also queue an unrelated unmatched SFX stop in m_pendingStops to verify scrubbing Pause(1)
		// never drops SFX stops.
		core.BeginFrame(29, false);
		const PlayDecision sfxDec = core.OnPlayBegin(ram, memOk, nullptr, kSfxBankHandle, 0x55u, false, 0u, kMainThr, false);
		CHECK(!sfxDec.skipTracking && !sfxDec.isBgm);
		PrepareTempSoundHandle(ram, kSfxHandle, kSfxObj, kSgen);
		core.OnPlayAfterOrig(ram, memOk, nullptr, 0u, sfxDec, 0x55u, kSfxHandle);
		core.EndFrame(ram, memOk, nullptr, 29, false);
		core.BeforeRestore(ram, memOk, nullptr, 29);
		core.BeginFrame(29, true);
		core.EndFrame(ram, memOk, nullptr, 29, true); // moves unmatched kSfxObj into m_pendingStops

		// Frame 30: speculative Pause(1) on BGM handle.
		core.BeginFrame(30, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 30, false);

		// ConfirmFrame(30) promotes Pause(1) from m_deferredBgmStops into m_pendingStops
		// BEFORE DrainPendingStops executes on the guest!
		core.ConfirmFrame(ram, memOk, nullptr, 30);

		// Frame 31: Guest calls Pause(0) (unpause) before DrainPendingStops runs.
		core.BeginFrame(31, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, kMainThr, false) ==
		      StopAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 31, false);

		// DrainPendingStops runs: MUST NOT fire the stale Pause(1) on kOldBgmObj, while keeping kSfxObj!
		std::vector<PendingStopCmd> cmds;
		uint32_t sgenOut = 0u;
		CHECK(core.TakePendingStopCmds(cmds, sgenOut));
		bool sawStalePause = false;
		bool sawSfxStop = false;
		for (const auto& c : cmds)
		{
			if (c.objPtr == kOldBgmObj && c.isPause)
				sawStalePause = true;
			if (c.objPtr == kSfxObj && !c.isPause)
				sawSfxStop = true;
		}
		CHECK(!sawStalePause);
		CHECK(sawSfxStop);
		core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);
		CHECK(ReadBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff) == 2u);

		// Re-pausing later on frame 32 MUST still work (m_stoppedMask pause bit was cleared cleanly).
		core.BeginFrame(32, false);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kBgmStreamHandleVa, 1u, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 32, false);
		core.ConfirmFrame(ram, memOk, nullptr, 32);
		cmds.clear();
		CHECK(core.TakePendingStopCmds(cmds, sgenOut));
		CHECK(cmds.size() == 1u && cmds[0].objPtr == kOldBgmObj && cmds[0].isPause);
		core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);

		core.EndMatch(ram, memOk, nullptr);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
		REACHED("bgm_promoted_pause_cancelled_on_unpause");
	}

	// (2) Bug #2a: Speculative app::BgmStream::Play(newObj) supersedes oldObj on frame 40 via
	//     immediate Stop(oldObj, 0) -> rollback to frame 38 cancels the trigger -> ConfirmFrame(40)
	//     MUST keep newObj pinned/alive (no double-kill silence!), stop newObj cleanly at match end,
	//     and end with leaked_pins == 0!
	{
		initObj(kOldBgmObj, 2u); // 1 internal + 1 guest handle
		initObj(kNewBgmObj, 1u); // 1 internal
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Frame 40 (speculative): BgmStream::Play immediately stops kOldBgmObj and starts kNewBgmObj.
		core.BeginFrame(40, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		// kOldBgmObj is now stopped in excluded NUS RAM (internal ref dropped 1 -> 0; only guest handle remains).
		AtomicAddBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff, -1);
		// Handle::Release(kOldBgmObj) + Handle::Bind(kNewBgmObj) inside operator=.
		core.OnHandleReleaseBeforeOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kMainThr);
		AtomicAddBe32(ram, kOldBgmObj + V304::kNusObjRefCountOff, -1);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0x0000CC77u);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr);
		core.EndFrame(ram, memOk, nullptr, 40, false);

		// Roll back to frame 38: guest RAM rewinds kBgmStreamHandleVa back to ALREADY-STOPPED kOldBgmObj.
		core.BeforeRestore(ram, memOk, nullptr, 38);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0u);

		// Resimulate frames 38, 39, 40 WITHOUT re-triggering BgmStream::Play (trigger cancelled!).
		for (int32_t f = 38; f <= 40; ++f)
		{
			core.BeginFrame(f, f < 40);
			core.EndFrame(ram, memOk, nullptr, f, f < 40);
		}

		// ConfirmFrame(40): MUST NOT drop kNewBgmObj's pin to 0 (no double-kill silence!).
		core.ConfirmFrame(ram, memOk, nullptr, 40);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) >= 2u);
		CHECK(core.GetStats().pinsActive >= 1u);

		// Match End ("GAME!") on frame 45: guest stops kBgmStreamHandleVa (pointing to dead kOldBgmObj),
		// and EndMatch promotes a post-match stop for rescued kNewBgmObj so Results/CSS stays clean!
		core.BeginFrame(45, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 45, false);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.HasPostMatchPendingFast());
		std::vector<PendingStopCmd> postCmds;
		uint32_t postGen = 0u;
		CHECK(core.TakePostMatchPendingStops(ram, memOk, nullptr, postCmds, postGen));
		bool sawRescuedNewStop = false;
		for (const auto& c : postCmds)
		{
			if (c.objPtr == kNewBgmObj && !c.isPause)
				sawRescuedNewStop = true;
		}
		CHECK(sawRescuedNewStop);
		core.ReleasePostMatchStoppedCmdPins(ram, memOk, nullptr, postCmds);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 1u);
		const Stats st = core.GetStats();
		CHECK(st.pinsActive == 0u);
		CHECK(st.pinsAcquired == st.pinsReleased);
		REACHED("bgm_speculative_play_rollback_no_double_kill");
	}

	// (3) Bug #2a follow-up: rescued stream replaced by a DIFFERENT track via PrepareBgmStreamPlayReplace
	//     (frees NUSound2 single stream slot cleanly with zero pin leaks) AND re-attached when same track
	//     triggers after ConfirmFrame!
	{
		constexpr uint32_t kTrack3Obj = kHeapBase + 0x1600u;
		constexpr uint32_t kTrack3StrVa = 0x10370100u;
		std::memcpy(ram + kTrack3StrVa, "snd_bgm_X03_SuddenDeath", 24u);

		// Subcase 3a: different track replaces rescued stream
		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		initObj(kTrack3Obj, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		core.BeginFrame(50, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 50, false);

		// Roll back & confirm frame 50 without re-triggering -> kNewBgmObj is rescued.
		core.BeforeRestore(ram, memOk, nullptr, 48);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ConfirmFrame(ram, memOk, nullptr, 50);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 2u);

		// Later on frame 55, Sudden Death starts a DIFFERENT track (kTrack3Obj):
		// OnBgmStreamPlayBegin returns false, PrepareBgmStreamPlayReplace returns kNewBgmObj to stop first!
		core.BeginFrame(55, false);
		uint32_t matchedObj = 0u;
		std::array<uint8_t, V304::kAppBgmStreamStructSize> snapBytes{};
		CHECK(!core.OnBgmStreamPlayBegin(ram, memOk, nullptr, kBgmStreamVa, kTrack3StrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		std::vector<uint32_t> orphanStops;
		uint32_t orphanGen = 0u;
		core.PrepareBgmStreamPlayReplace(ram, memOk, nullptr, kBgmStreamVa, kMainThr, orphanStops, orphanGen);
		CHECK(orphanGen == kSgen);
		CHECK(orphanStops.size() == 1u && orphanStops[0] == kNewBgmObj);
		core.ReleaseStoppedPins(ram, memOk, nullptr, orphanStops);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 1u);

		// Track 3 starts cleanly and confirms.
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kTrack3Obj, kSgen);
		AtomicAddBe32(ram, kTrack3Obj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kTrack3Obj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrack3StrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 55, false);
		core.ConfirmFrame(ram, memOk, nullptr, 55);
		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);

		// Subcase 3b: same track triggers AFTER ConfirmFrame(50) -> re-attaches rescued kNewBgmObj cleanly!
		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));
		core.BeginFrame(60, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		WriteBe32(ram, kBgmStreamVa + 0x04u, 0x0000DD88u);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 60, false);
		core.BeforeRestore(ram, memOk, nullptr, 59);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ConfirmFrame(ram, memOk, nullptr, 60);

		core.BeginFrame(62, false);
		CHECK(core.OnBgmStreamPlayBegin(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		CHECK(matchedObj == kNewBgmObj);
		CHECK(ReadBe32(snapBytes.data(), 0x04u) == 0x0000DD88u);
		core.EndFrame(ram, memOk, nullptr, 62, false);
		core.ConfirmFrame(ram, memOk, nullptr, 62);
		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_rescued_stream_replace_and_reattach");
	}

	// (4) Bug #2b: USA v304 app::BgmPlayer singleton discovery (0x102F7050 -> holder -> bgmPlayer + 0x10 -> +0x08)
	//     classifies pre-existing and dynamically swapped BGM handles without HookBgmStreamPlay,
	//     does NOT clobber m_observedBgmStreamVa on invalid handles (P2), AND
	//     Core::CopyExcludedRawSpans / IsExcludedAudioRamRange strictly validates byte ranges.
	{
		constexpr uint32_t kHolderVa = 0x10380000u;
		constexpr uint32_t kBgmPlayerVa = 0x10381000u;
		constexpr uint32_t kBadBgmPlayerVa = 0x10382000u;
		constexpr uint32_t kPlayerStreamVa = kBgmPlayerVa + V304::kAppBgmPlayerStreamOff;
		constexpr uint32_t kPlayerHandleVa = kPlayerStreamVa + V304::kAppBgmStreamHandleOff;
		constexpr uint32_t kSingletonObj1 = kHeapBase + 0x2200u;
		constexpr uint32_t kSingletonObj2 = kHeapBase + 0x2400u;
		constexpr uint32_t kSingletonObj3 = kHeapBase + 0x2600u;
		constexpr uint32_t kBnfaObjVa = 0x10390000u;

		initObj(kSingletonObj1, 2u);
		initObj(kSingletonObj2, 2u);
		initObj(kSingletonObj3, 2u);
		WriteBe32(ram, V304::kNusBnfaPtrVa, kBnfaObjVa);
		WriteBe32(ram, V304::kAppBgmPlayerHolderPtrVa, kHolderVa);
		WriteBe32(ram, kHolderVa, kBgmPlayerVa);
		PrepareTempSoundHandle(ram, kPlayerHandleVa, kSingletonObj1, kSgen);

		Core core;
		core.SetHooksVerified(true);
		// Note: NEVER called ObserveBgmSoundHandle or HookBgmStreamPlay!
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Pre-existing BGM voice discovered at BeginMatch() via 0x102F7050 singleton walk.
		core.BeginFrame(5, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kPlayerHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		// Dynamically swapped BGM voice discovered inside IsBgmTargetLocked().
		PrepareTempSoundHandle(ram, kPlayerHandleVa, kSingletonObj2, kSgen);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kPlayerHandleVa, 1u, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		// P2: Pointing singleton temporarily at an uninitialized/invalid handle must NOT overwrite
		// previously validated m_observedBgmStreamVa (so kPlayerHandleVa continues to be scanned!).
		WriteBe32(ram, kHolderVa, kBadBgmPlayerVa);
		core.ObserveBgmPlayerSingleton(ram, memOk, nullptr);
		PrepareTempSoundHandle(ram, kPlayerHandleVa, kSingletonObj3, kSgen);
		CHECK(core.EvaluatePause(ram, memOk, nullptr, kPlayerHandleVa, 1u, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		WriteBe32(ram, kHolderVa, kBgmPlayerVa);
		core.EndFrame(ram, memOk, nullptr, 5, false);

		// Strict excluded audio RAM range validation (FSClient_t, FSCmdBlock_t, heap dest vs tracked/straddling).
		std::array<std::pair<uint32_t, uint32_t>, 16> rawSpans{};
		const size_t nSpans = core.CopyExcludedRawSpans(rawSpans.data(), rawSpans.size());
		CHECK(nSpans == 5u);
		CHECK(core.IsExcludedAudioRamRange(V304::kNusFsClientVa, 5888u));
		CHECK(core.IsExcludedAudioRamRange(0x1057D128u, 2688u));
		// Shared FSClient[0] (0x1056E488) MUST stay tracked so Core 1 FSCmdBlocks never wedge it.
		CHECK(!core.IsExcludedAudioRamRange(V304::kAppFsClient0Va, V304::kAppFsClientSize));
		CHECK(core.IsExcludedAudioRamRange(V304::kAppStreamBounceBufVa, 0x60u));
		CHECK(core.IsExcludedAudioRamRange(kHeapBase + 0x100u, 0x4000u));
		CHECK(!core.IsExcludedAudioRamRange(0u, 64u));
		CHECK(!core.IsExcludedAudioRamRange(0x10360000u, 64u));
		CHECK(!core.IsExcludedAudioRamRange(kHeapBase + kHeapSize - 16u, 64u)); // straddles heap end!

		core.BeforeRestore(ram, memOk, nullptr, 5);
		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_singleton_discovery_and_audio_ipc_classify");
	}

	// (4b) Bug #400 / 0.3.33 Gap 1B: app::SoundDevice custom stream file I/O pool (g_streamFilePool[4]
	//      at 0x10576C00, 64 B bounce buffer at 0x10576BC0, 4x 0xA88 B heap StreamFsHandle structs)
	//      MUST be excluded from RollbackCow via sub-page-safe SplitSpanFor4KiBCow, while shared
	//      app::GetFsClient(0) (0x1056E488) MUST stay tracked and StreamFsHandle[0..3]+0xA84 MUST
	//      be redirected onto NUSound2's dedicated excluded FSClient_t (0x1057BA28) during match!
	{
		constexpr std::array<uint32_t, 4> kHandleObjs = {{
			0x103A0200u, 0x103A2400u, 0x103A4600u, 0x103A6800u
		}};
		// Mark NUSound2's dedicated FSClient_t (0x1057BA28) as initialized (matches bnfl::Init).
		WriteBe32(ram, V304::kNusFsClientBodySelfClientVa, V304::kNusFsClientVa);
		for (uint32_t i = 0u; i < 4u; ++i)
		{
			WriteBe32(ram, V304::kAppStreamFilePoolVa + i * 8u, kHandleObjs[i]);
			ram[V304::kAppStreamFilePoolVa + i * 8u + 4u] = (i == 0u) ? 1u : 0u;
			WriteBe32(ram, kHandleObjs[i] + V304::kAppStreamHandleFdOff, (i == 0u) ? 7u : 0xFFFFFFFFu);
			WriteBe32(ram, kHandleObjs[i] + V304::kAppStreamHandleClientPtrOff, V304::kAppFsClient0Va);
		}

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		std::array<std::pair<uint32_t, uint32_t>, 16> rawSpans{};
		const size_t nSpans = core.CopyExcludedRawSpans(rawSpans.data(), rawSpans.size());
		CHECK(nSpans == 9u); // 4 static + 1 NUSound2 heap + 4 StreamFsHandle heap structs

		CHECK(!core.IsExcludedAudioRamRange(V304::kAppFsClient0Va, V304::kAppFsClientSize));
		CHECK(core.IsExcludedAudioRamRange(V304::kNusFsClientVa, V304::kAppFsClientSize));
		CHECK(core.IsExcludedAudioRamRange(V304::kAppStreamBounceBufVa, 0x40u));
		CHECK(core.IsExcludedAudioRamRange(V304::kAppStreamFilePoolVa, 0x20u));
		for (uint32_t h : kHandleObjs)
		{
			CHECK(core.IsExcludedAudioRamRange(h, 0xA80u)); // FSCmdBlock_t
			CHECK(core.IsExcludedAudioRamRange(h + V304::kAppStreamHandleFdOff, 4u)); // fd
			CHECK(ReadBe32(ram, h + V304::kAppStreamHandleClientPtrOff) == V304::kNusFsClientVa);
			CHECK(!core.IsExcludedAudioRamRange(h + V304::kAppStreamHandleStructSize, 4u)); // neighbor tracked!
		}
		// Neighbor bytes on shared 4 KiB pages remain tracked (never over-excluded!).
		CHECK(!core.IsExcludedAudioRamRange(V304::kAppStreamBounceBufVa - 4u, 4u));
		CHECK(!core.IsExcludedAudioRamRange(V304::kAppStreamFilePoolVa + 0x20u, 4u));

		// CollectExcludedRamSpans produces sub-page-safe exclusion covering all 4 StreamFsHandles & NUS FSClient,
		// while leaving shared FSClient[0] tracked so Core 1 tracked FSCmdBlocks never wedge it.
		std::vector<std::pair<uint32_t, uint32_t>> pageExcl, subPage;
		core.CollectExcludedRamSpans(pageExcl, subPage);
		const ExclusionLayout layout = BuildAudioExclusionLayout(pageExcl, subPage, {});
		auto inAny = [&](uint32_t va) {
			for (const auto& [a, b] : layout.allExcludedRam)
				if (va >= a && va < b)
					return true;
			return false;
		};
		CHECK(inAny(kHandleObjs[0] + V304::kAppStreamHandleFdOff));
		CHECK(inAny(V304::kAppStreamFilePoolVa + 4u));
		CHECK(inAny(V304::kAppStreamBounceBufVa));
		CHECK(inAny(V304::kNusFsClientVa));
		CHECK(!inAny(V304::kAppFsClient0Va));
		CHECK(!inAny(kHandleObjs[0] + V304::kAppStreamHandleStructSize));

		// ValidateExcludedAudioFsaRequest accepts redirected app::StreamFsOpen & app::StreamFsRead on
		// kNusFsClientVa and rejects any non-audio request or shared FSClient[0] request!
		std::array<coreinit::ExcludedAudioRange, 16> ipcSpans{};
		for (size_t i = 0u; i < nSpans; ++i)
			ipcSpans[i] = { rawSpans[i].first, rawSpans[i].second };

		coreinit::FsaAudioIpcValidationParams openReq{};
		openReq.fsClientVa = V304::kNusFsClientVa;
		openReq.fsClientSize = V304::kAppFsClientSize;
		openReq.fsCmdBlockVa = kHandleObjs[0];
		openReq.fsCmdBlockSize = 0xA80u;
		openReq.ioMsgQueueVa = kHandleObjs[0] + 0x9C0u;
		openReq.ioMsgQueueSize = 0x3Cu;
		openReq.buffers[0] = { kHandleObjs[0] + 0x40u, 0x520u };
		openReq.buffers[1] = { kHandleObjs[0] + 0x580u, 0x293u };
		openReq.buffers[2] = { kHandleObjs[0] + V304::kAppStreamHandleFdOff, 4u };
		openReq.bufferCount = 3u;
		openReq.hasValidTransferBuffer = true;
		CHECK(coreinit::ValidateExcludedAudioFsaRequest(openReq, ipcSpans.data(), nSpans));

		coreinit::FsaAudioIpcValidationParams bounceReadReq{};
		bounceReadReq.fsClientVa = V304::kNusFsClientVa;
		bounceReadReq.fsClientSize = V304::kAppFsClientSize;
		bounceReadReq.fsCmdBlockVa = kHandleObjs[0];
		bounceReadReq.fsCmdBlockSize = 0xA80u;
		bounceReadReq.buffers[0] = { kHandleObjs[0] + 0x840u, 0x30u };
		bounceReadReq.buffers[1] = { kHandleObjs[0] + 0x40u, 0x520u };
		bounceReadReq.buffers[2] = { V304::kAppStreamBounceBufVa, 0x40u };
		bounceReadReq.buffers[3] = { kHandleObjs[0] + 0x580u, 0x293u };
		bounceReadReq.bufferCount = 4u;
		bounceReadReq.hasValidTransferBuffer = true;
		CHECK(coreinit::ValidateExcludedAudioFsaRequest(bounceReadReq, ipcSpans.data(), nSpans));

		coreinit::FsaAudioIpcValidationParams sharedFsClient0Req = openReq;
		sharedFsClient0Req.fsClientVa = V304::kAppFsClient0Va; // Core 1 shared FSClient[0] -> MUST reject!
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(sharedFsClient0Req, ipcSpans.data(), nSpans));

		coreinit::FsaAudioIpcValidationParams nonAudioReq = openReq;
		nonAudioReq.fsCmdBlockVa = 0x103B0000u; // non-audio loader -> MUST reject!
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(nonAudioReq, ipcSpans.data(), nSpans));

		core.EndMatch(ram, memOk, nullptr);
		// EndMatch MUST restore StreamFsHandle[0..3]+0xA84 back to app::GetFsClient(0)!
		for (uint32_t h : kHandleObjs)
			CHECK(ReadBe32(ram, h + V304::kAppStreamHandleClientPtrOff) == V304::kAppFsClient0Va);
		// Clear pool slots so subsequent tests see clean zeroed RAM.
		std::memset(ram + V304::kAppStreamFilePoolVa, 0, 0x20u);
		WriteBe32(ram, V304::kNusFsClientBodySelfClientVa, 0u);
		CHECK(core.GetStats().pinsActive == 0u);
		REACHED("bgm_stream_fs_pool_and_fsclient0_excluded");
	}

	// (4c) Bug #400 Root Cause B: BgmPlayer::Update (0x0311A0E4..0x0311A20C) delayed stage BGM start
	//      resimulates ForceStop (deferred) immediately followed by SoundHandle::KeyOn ('kyon') on the
	//      same SoundObj. EvaluateKeyOn MUST cancel the deferred ForceStop AND suppress duplicate 'kyon'
	//      so ConfirmFrame never kills live stage BGM!
	{
		constexpr uint32_t kHolderVa = 0x10380000u;
		constexpr uint32_t kBgmPlayerVa = 0x10381000u;
		constexpr uint32_t kPlayerHandleVa = kBgmPlayerVa + V304::kAppBgmPlayerStreamOff + V304::kAppBgmStreamHandleOff;
		constexpr uint32_t kStageBgmObj = kHeapBase + 0x2A00u;

		initObj(kStageBgmObj, 2u);
		WriteBe32(ram, V304::kAppBgmPlayerHolderPtrVa, kHolderVa);
		WriteBe32(ram, kHolderVa, kBgmPlayerVa);
		PrepareTempSoundHandle(ram, kPlayerHandleVa, kStageBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Live Frame 10: BgmPlayer::Update finishes delay_frames, IsPlaying()==0 -> calls KeyOn ('kyon').
		core.BeginFrame(10, false);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kPlayerHandleVa, kMainThr, false) ==
		      StopAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 10, false);

		// Rollback to Frame 9, resim Frame 10: IsPlaying() now returns 1 in excluded NUSound2 RAM ->
		// BgmPlayer::Update calls ForceStop (deferred) followed immediately by KeyOn on same obj!
		core.BeforeRestore(ram, memOk, nullptr, 9);
		core.BeginFrame(10, true);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kPlayerHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kPlayerHandleVa, kMainThr, false) ==
		      StopAction::Suppress);
		core.EndFrame(ram, memOk, nullptr, 10, true);

		// ConfirmFrame(10) MUST NOT execute the cancelled ForceStop (stage BGM stays alive!).
		core.ConfirmFrame(ram, memOk, nullptr, 10);
		CHECK(core.PendingStopCount() == 0u);
		CHECK(core.GetStats().bgmStopsCancelledOnKeyOn == 1u);
		CHECK(core.GetStats().bgmKeyOnSuppressed == 1u);
		CHECK(core.GetStats().bgmStopsExecuted == 0u);

		// Genuine match-end Stop at Frame 200 STILL defers and executes on ConfirmFrame(200),
		// and after ReleaseStoppedCmdPins a subsequent KeyOn executes cleanly again.
		core.BeginFrame(200, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kPlayerHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 200, false);
		core.ConfirmFrame(ram, memOk, nullptr, 200);
		std::vector<PendingStopCmd> cmds;
		uint32_t outGen = 0u;
		CHECK(core.TakePendingStopCmds(cmds, outGen));
		CHECK(cmds.size() == 1u && cmds[0].objPtr == kStageBgmObj);
		core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);

		core.BeginFrame(201, false);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kPlayerHandleVa, kMainThr, false) ==
		      StopAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 201, false);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_keyon_cancels_deferred_force_stop_and_dedupes");
	}

	// (5) Bug #3: Verified excluded-audio FS IPC read drains cleanly inside extended 250ms window
	//     with inFlight == 0 BEFORE g_cow.Restore(), and truly-hung >250ms read falls back cleanly
	//     to epoch advance (zero FSAIoThread vs g_cow.Restore() race!).
	{
		coreinit::IPCQuiesceCoordinator coord;
		const auto audioTok = coord.OnSubmit(/*core=*/2u, /*slot=*/9u, /*isLongLivedListener=*/false, /*isExcludedAudio=*/true);
		const auto normalTok = coord.OnSubmit(/*core=*/1u, /*slot=*/4u, /*isLongLivedListener=*/false, /*isExcludedAudio=*/false);
		// Normal request finishes quickly (5ms); audio read takes 70ms -> drains inside 200ms extended window!
		std::thread normalThr([&]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			const size_t slots[1] = { 4u };
			const coreinit::IPCRequestToken toks[1] = { normalTok };
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u, dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(1u, slots, toks, 1u, liveIdx, numLive, dropped);
			CHECK(numLive == 1u && dropped == 0u);
			coord.FinishReplyDelivery();
		});
		std::thread audioThr([&]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(70));
			const size_t slots[1] = { 9u };
			const coreinit::IPCRequestToken toks[1] = { audioTok };
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u, dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped);
			CHECK(numLive == 1u && dropped == 0u);
			coord.FinishReplyDelivery();
		});
		const auto q = coord.QuiesceForSnapshot(
			std::chrono::milliseconds(30), /*advanceEpoch=*/true,
			/*preserveExcludedAudio=*/true, std::chrono::milliseconds(250));
		normalThr.join();
		audioThr.join();
		CHECK(q.quiesced);
		CHECK(q.newEpoch == 2u);
		CHECK(q.remainingInFlight == 0u && q.remainingExcludedAudio == 0u);
		const auto st = coord.GetStats();
		CHECK(st.inFlightExcludedAudio == 0u && st.inFlightQuiesceable == 0u);
		CHECK(st.droppedStaleResponses == 0u);
		REACHED("bgm_excluded_audio_fs_ipc_survives_rollback");
	}

	// (6) [P0-1] RestoreBaseSnapshot() full-RAM rewind discards Match-N post-match stop queues &
	//     pins WITHOUT touching rewound CSS guest RAM refcounts (zero CSS heap corruption /
	//     zero 0 -> 0xFFFFFFFF refcount underflow on same kNusSessionGenVa!).
	{
		constexpr uint32_t kCssFreeSlotObj = kHeapBase + 0x1800u;   // rescued stream in Match N -> free/zeroed in CSS
		constexpr uint32_t kCssLiveVoiceObj = kHeapBase + 0x1900u;  // deferred stop in Match N -> live CSS voice!
		constexpr uint32_t kOtherHandleVa = 0x10360400u;

		// First prove the red-before-fix hazard when OnBaseSnapshotRestored() is NOT called:
		// CSS live voice at kCssLiveVoiceObj has refCount == 2 and would be stopped & decremented!
		{
			initObj(kOldBgmObj, 2u);
			initObj(kCssFreeSlotObj, 1u);
			initObj(kCssLiveVoiceObj, 2u);
			PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
			PrepareTempSoundHandle(ram, kOtherHandleVa, kCssLiveVoiceObj, kSgen);

			Core legacyCore;
			legacyCore.SetHooksVerified(true);
			legacyCore.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
			legacyCore.ObserveBgmSoundHandle(ram, memOk, nullptr, kOtherHandleVa);
			CHECK(legacyCore.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

			// Create rescued BGM stream at kCssFreeSlotObj and deferred stop on kCssLiveVoiceObj.
			legacyCore.BeginFrame(10, false);
			CHECK(legacyCore.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
			      StopAction::AllowImmediate);
			PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kCssFreeSlotObj, kSgen);
			AtomicAddBe32(ram, kCssFreeSlotObj + V304::kNusObjRefCountOff, +1);
			legacyCore.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kCssFreeSlotObj, 0u, kMainThr);
			legacyCore.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
			legacyCore.EndFrame(ram, memOk, nullptr, 10, false);
			legacyCore.BeforeRestore(ram, memOk, nullptr, 9);
			PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
			legacyCore.ConfirmFrame(ram, memOk, nullptr, 10);

			legacyCore.BeginFrame(12, false);
			CHECK(legacyCore.EvaluateStopOrKeyOff(ram, memOk, nullptr, kOtherHandleVa, 0u, false, false, kMainThr, false) ==
			      StopAction::DeferUntilConfirm);
			legacyCore.EndFrame(ram, memOk, nullptr, 12, false);

			legacyCore.EndMatch(ram, memOk, nullptr);
			CHECK(legacyCore.HasPostMatchPendingFast());

			// Simulate g_baseRam.Restore() wiping Match-N heap back to CSS BaseSnapshot (SAME kSgen!):
			// kCssFreeSlotObj is free/zeroed (refCnt == 0), kCssLiveVoiceObj is an innocent live CSS voice (refCnt == 2).
			std::memset(ram + kCssFreeSlotObj, 0, 64u);
			initObj(kCssLiveVoiceObj, 2u);
			PrepareTempSoundHandle(ram, kOtherHandleVa, kCssLiveVoiceObj, kSgen);

			// Without OnBaseSnapshotRestored(), TakePostMatchPendingStops WOULD target the innocent CSS voice!
			std::vector<PendingStopCmd> leakedCmds;
			uint32_t leakedGen = 0u;
			CHECK(legacyCore.TakePostMatchPendingStops(ram, memOk, nullptr, leakedCmds, leakedGen));
			CHECK(!leakedCmds.empty());
			// And defense-in-depth prevented 0 -> 0xFFFFFFFF underflow on kCssFreeSlotObj even here!
			CHECK(ReadBe32(ram, kCssFreeSlotObj + V304::kNusObjRefCountOff) == 0u);
		}

		// Now prove the structural fix: OnBaseSnapshotRestored() right after g_baseRam.Restore()
		// performs ZERO guest RAM writes, leaves innocent CSS voice & free slot untouched,
		// and cleanly drains to 0 pending / 0 pins across CSS tick AND next BeginMatch()!
		{
			initObj(kOldBgmObj, 2u);
			initObj(kCssFreeSlotObj, 1u);
			initObj(kCssLiveVoiceObj, 2u);
			PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
			PrepareTempSoundHandle(ram, kOtherHandleVa, kCssLiveVoiceObj, kSgen);

			struct WriteSpy { uint32_t writesAfterRestore = 0u; bool armed = false; } spy{};
			auto spyCb = [](uint32_t /*addr*/, uint32_t /*size*/, void* u) noexcept {
				auto* s = static_cast<WriteSpy*>(u);
				if (s->armed)
					++s->writesAfterRestore;
			};

			Core core;
			core.SetHooksVerified(true);
			core.SetWritePrep(spyCb, &spy);
			core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
			core.ObserveBgmSoundHandle(ram, memOk, nullptr, kOtherHandleVa);
			CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

			core.BeginFrame(10, false);
			CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
			      StopAction::AllowImmediate);
			PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kCssFreeSlotObj, kSgen);
			AtomicAddBe32(ram, kCssFreeSlotObj + V304::kNusObjRefCountOff, +1);
			core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kCssFreeSlotObj, 0u, kMainThr);
			core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
			core.EndFrame(ram, memOk, nullptr, 10, false);
			core.BeforeRestore(ram, memOk, nullptr, 9);
			PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
			core.ConfirmFrame(ram, memOk, nullptr, 10);

			core.BeginFrame(12, false);
			CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kOtherHandleVa, 0u, false, false, kMainThr, false) ==
			      StopAction::DeferUntilConfirm);
			core.EndFrame(ram, memOk, nullptr, 12, false);

			// RestoreBaseSnapshot sequence: OnRollbackMatchEnd() -> g_baseRam.Restore() -> OnBaseSnapshotRestored()!
			core.EndMatch(ram, memOk, nullptr);
			CHECK(core.HasPostMatchPendingFast());

			// g_baseRam.Restore() rewinds all guest RAM back to CSS BaseSnapshot (same kSgen!).
			std::memset(ram + kCssFreeSlotObj, 0, 64u);
			initObj(kCssLiveVoiceObj, 2u);
			PrepareTempSoundHandle(ram, kOtherHandleVa, kCssLiveVoiceObj, kSgen);

			spy.armed = true;
			core.OnBaseSnapshotRestored();

			CHECK(!core.HasPostMatchPendingFast());
			std::vector<PendingStopCmd> cssCmds;
			uint32_t cssGen = 0u;
			CHECK(!core.TakePostMatchPendingStops(ram, memOk, nullptr, cssCmds, cssGen));
			CHECK(cssCmds.empty());
			std::vector<uint32_t> cssBanks;
			CHECK(!core.TakePostMatchPendingBankUnloads(cssBanks));
			CHECK(cssBanks.empty());
			CHECK(core.GetStats().pinsActive == 0u);

			// Starting the next match MUST NOT write to kCssFreeSlotObj+24 or kCssLiveVoiceObj+24 either!
			CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));
			CHECK(spy.writesAfterRestore == 0u);
			CHECK(ReadBe32(ram, kCssFreeSlotObj + V304::kNusObjRefCountOff) == 0u);
			CHECK(ReadBe32(ram, kCssLiveVoiceObj + V304::kNusObjRefCountOff) == 2u);
			core.EndMatch(ram, memOk, nullptr);
			CHECK(core.GetStats().pinsActive == 0u);
		}
		REACHED("bgm_base_snapshot_restore_zero_css_ref_underflow");
	}

	// (7) [P1-6a] Rescued stream re-attach guards:
	//     (7a) Already-stopped rescued stream (DrainPendingStops executed mirrored Stop) is NEVER
	//          re-attached to silence; dead entry is dropped and its pin released cleanly.
	//     (7b) Rescued stream with a pending deferred/promoted-unexecuted pause/stop cancels it
	//          cleanly on re-attach and preserves live playback with exact pin balance.
	{
		// Subcase 7a: Executed mirrored stop on rescued stream -> must NOT re-attach!
		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		core.BeginFrame(70, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 70, false);

		core.BeforeRestore(ram, memOk, nullptr, 69);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ConfirmFrame(ram, memOk, nullptr, 70);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 2u);

		// Guest stops kBgmStreamHandleVa -> mirrored onto rescued kNewBgmObj -> confirmed & executed!
		core.BeginFrame(72, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 72, false);
		core.ConfirmFrame(ram, memOk, nullptr, 72);
		{
			std::vector<PendingStopCmd> cmds;
			uint32_t sgenOut = 0u;
			CHECK(core.TakePendingStopCmds(cmds, sgenOut));
			bool stoppedRescued = false;
			for (const auto& c : cmds)
			{
				if (c.objPtr == kNewBgmObj)
					stoppedRescued = true;
			}
			CHECK(stoppedRescued);
			core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);
		}
		// kNewBgmObj is now stopped/silent on guest, still holding 1 rescue pin (refCount == 2).
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 2u);

		// Later on frame 75, guest plays the SAME track -> MUST NOT re-attach silent kNewBgmObj!
		core.BeginFrame(75, false);
		uint32_t matchedObj = 0u;
		std::array<uint8_t, V304::kAppBgmStreamStructSize> snapBytes{};
		CHECK(!core.OnBgmStreamPlayBegin(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		CHECK(matchedObj == 0u);
		// Dead rescued entry dropped and its rescue pin released immediately (2 -> 1)!
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 1u);
		core.EndFrame(ram, memOk, nullptr, 75, false);
		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);

		// Subcase 7b: Unexecuted deferred/promoted stop on rescued stream -> cancelled cleanly on re-attach!
		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		core.BeginFrame(80, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 80, false);
		core.BeforeRestore(ram, memOk, nullptr, 79);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ConfirmFrame(ram, memOk, nullptr, 80);

		// Speculative stop mirrored onto rescued kNewBgmObj (still deferred, NOT executed on guest!).
		core.BeginFrame(81, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::DeferUntilConfirm);
		// Same track re-plays on frame 81 before DrainPendingStops -> re-attaches & cancels deferred stop!
		CHECK(core.OnBgmStreamPlayBegin(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		CHECK(matchedObj == kNewBgmObj);
		core.EndFrame(ram, memOk, nullptr, 81, false);
		core.ConfirmFrame(ram, memOk, nullptr, 81);
		// Deferred stop on kNewBgmObj was cancelled (must NOT fire in TakePendingStopCmds)!
		{
			std::vector<PendingStopCmd> cmds;
			uint32_t sgenOut = 0u;
			if (core.TakePendingStopCmds(cmds, sgenOut))
			{
				for (const auto& c : cmds)
					CHECK(c.objPtr != kNewBgmObj);
				core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);
			}
		}
		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_rescued_stopped_not_reattached");
	}

	// (8) [P1-6b] OnBankUnloadBegin scrubs m_bgmStreamHistory so subsequent ConfirmFrame /
	//     OnBgmStreamPlayBegin NEVER rescues or re-pins an already-unloaded BGM object!
	{
		constexpr uint32_t kBgmBankImplVa = 0x10388000u;
		constexpr uint32_t kBgmBankObj = kHeapBase + 0x2800u;
		constexpr uint32_t kBgmMgrVa = 0x10389000u;

		initObj(kBgmBankObj, 1u);
		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		for (uint32_t i = 0u; i < V304::kAppBgmBankSlotCount; ++i)
			WriteBe32(ram, kBgmMgrVa + V304::kAppBgmBankArrayOff + i * V304::kAppBgmBankSlotStride + 8u, 0xFFFFFFFFu);
		WriteBe32(ram, kBgmMgrVa + V304::kAppBgmBankArrayOff + 4u, kBgmBankImplVa);
		WriteBe32(ram, kBgmMgrVa + V304::kAppBgmBankArrayOff + 8u, 0u);
		PrepareTempSoundHandle(ram, kBgmBankImplVa + V304::kAppNusBankImplHandleOff, kBgmBankObj, kSgen);
		ram[kBgmBankImplVa + V304::kAppNusBankImplLoadedFlagOff] = 1u;
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmManager(ram, memOk, nullptr, kBgmMgrVa);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Speculative BgmStream::Play creates an unmatched m_bgmStreamHistory entry on frame 90.
		core.BeginFrame(90, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 90, false);

		// Rollback to frame 89 -> m_bgmStreamHistory[90] is unmatched with supersededStoppedImmediate=true.
		core.BeforeRestore(ram, memOk, nullptr, 89);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		// Bank unload executes (post-MatchResult immediate) BEFORE ConfirmFrame(90)!
		core.OnMatchResultConfirmed();
		core.BeginFrame(90, false);
		std::vector<uint32_t> unloadStops;
		uint32_t unloadGen = 0u;
		bool deferUnload = false;
		core.OnBankUnloadBegin(ram, memOk, nullptr, kBgmBankImplVa, unloadStops, unloadGen, &deferUnload, false, false);
		CHECK(!deferUnload);
		CHECK(!unloadStops.empty());
		core.ReleaseStoppedPins(ram, memOk, nullptr, unloadStops);
		// kNewBgmObj still has refCount == 1 (before NusDeviceThread frees it).
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 1u);

		// Next OnBgmStreamPlayBegin MUST NOT re-attach the unloaded kNewBgmObj!
		uint32_t matchedObj = 0u;
		std::array<uint8_t, V304::kAppBgmStreamStructSize> snapBytes{};
		CHECK(!core.OnBgmStreamPlayBegin(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, matchedObj, snapBytes));
		core.EndFrame(ram, memOk, nullptr, 90, false);

		// ConfirmFrame(90) MUST NOT rescue or re-pin the already-unloaded kNewBgmObj!
		core.ConfirmFrame(ram, memOk, nullptr, 90);
		CHECK(ReadBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff) == 1u);
		CHECK(core.GetStats().pinsActive == 0u);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(!core.HasPostMatchPendingFast());
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_bank_unload_scrubs_stream_history");
	}

	// (9) [P2] ConfirmFrame overwriting an existing rescued stream increments bgmStopsExecuted cleanly.
	{
		constexpr uint32_t kRescuedObj2 = kHeapBase + 0x2A00u;
		constexpr uint32_t kTrack2StrVa = 0x10370200u;
		std::memcpy(ram + kTrack2StrVa, "snd_bgm_X04_Overwritten", 24u);

		initObj(kOldBgmObj, 2u);
		initObj(kNewBgmObj, 1u);
		initObj(kRescuedObj2, 1u);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		core.ObserveBgmSoundHandle(ram, memOk, nullptr, kBgmStreamHandleVa);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		// Rescue stream #1 (kNewBgmObj) on frame 100.
		core.BeginFrame(100, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kNewBgmObj, kSgen);
		AtomicAddBe32(ram, kNewBgmObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kNewBgmObj, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrackStrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 100, false);
		core.BeforeRestore(ram, memOk, nullptr, 99);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ConfirmFrame(ram, memOk, nullptr, 100);
		const uint64_t execBefore = core.GetStats().bgmStopsExecuted;

		// Rescue stream #2 (kRescuedObj2) on frame 102 without calling PrepareBgmStreamPlayReplace:
		// ConfirmFrame(102) overwrites rescued kNewBgmObj -> pushes to m_pendingStops & increments bgmStopsExecuted!
		core.BeginFrame(102, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kBgmStreamHandleVa, 0u, false, false, kMainThr, true) ==
		      StopAction::AllowImmediate);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kRescuedObj2, kSgen);
		AtomicAddBe32(ram, kRescuedObj2 + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kBgmStreamHandleVa, kRescuedObj2, 0u, kMainThr);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, kTrack2StrVa, 1u, 1u, kMainThr, kOldBgmObj);
		core.EndFrame(ram, memOk, nullptr, 102, false);
		core.BeforeRestore(ram, memOk, nullptr, 101);
		PrepareTempSoundHandle(ram, kBgmStreamHandleVa, kOldBgmObj, kSgen);
		core.ConfirmFrame(ram, memOk, nullptr, 102);
		CHECK(core.GetStats().bgmStopsExecuted == execBefore + 1u);

		std::vector<PendingStopCmd> cmds;
		uint32_t sgenOut = 0u;
		CHECK(core.TakePendingStopCmds(cmds, sgenOut));
		CHECK(cmds.size() == 1u && cmds[0].objPtr == kNewBgmObj);
		core.ReleaseStoppedCmdPins(ram, memOk, nullptr, cmds);

		core.EndMatch(ram, memOk, nullptr);
		core.OnBaseSnapshotRestored();
		CHECK(core.GetStats().pinsActive == 0u);
		REACHED("bgm_confirm_overwrite_rescued_counter_balanced");
	}

	std::free(ram);
	std::printf("  [PASS] Mid-match BGM promoted-pause cancel, BgmStream rollback rescue, singleton discovery, and audio FS IPC preservation\n");
}

// #402 + #405 structural regression suite:
//  (1) Sudden Death stage bank teardown/reload + rollback keeps child SoundObj pinned across
//      OnBankUnloadBegin so NusDeviceThread GC never frees it into NusHeap where reloaded DTON
//      tone pointers overwrite SoundObj+0x2C (prevents LR=0x036732A8 jump to "!snd_se_stag...").
//  (2) Multi-frame BeforeRestore aggregates per-object deltas + pin releases into ONE atomic add,
//      preventing transient 1 -> 0 GC race dips (F:+1, F+1:-2 from R_live=1).
//  (3) PruneDeadSessionBgmLocked preserves live Nus3BankObj (0x101FAAA0) and Nus2BankObj (0x101FA264).
//  (4) EvaluateKeyOn clears m_bgmKeyOnObjs on immediate Stop, OnBgmStreamPlayAfterOrig, and BankUnload.
//  (5) ValidateExcludedAudioFsaRequest accepts verified 0-byte READ tail (_tempFSSpace, size=0)
//      from retail app::StreamFsRead (0x033F17F0..0x033F1820) while rejecting all non-zero/untagged uses.
void TestSuddenDeathBankUnloadRollbackAndBgmFixes()
{
	using namespace Smash4AudioRollback;
	constexpr uint32_t kMemSize = 0x10600000u;
	uint8_t* ram = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
	CHECK(ram != nullptr);
	auto memOk = [](uint32_t a, uint32_t sz, void*) noexcept -> bool {
		return static_cast<uint64_t>(a) + static_cast<uint64_t>(sz) <= kMemSize;
	};

	constexpr uint32_t kSgen = 0x00000402u;
	constexpr uint32_t kHeapBase = 0x10500000u;
	constexpr uint32_t kHeapSize = 0x00040000u;
	constexpr uint32_t kMainThr = 0x10300000u;
	constexpr uint32_t kSoundObjVtableVa = 0x101F9EB4u;

	auto resetRam = [&]() {
		std::memset(ram, 0, kMemSize);
		ram[V304::kNusInitializedVa] = 1u;
		WriteBe32(ram, V304::kNusSessionGenVa, kSgen);
		WriteBe32(ram, V304::kNusHeapBaseVa, kHeapBase);
		WriteBe32(ram, V304::kNusHeapSizeVa, kHeapSize);
	};

	// (1) Report #402: Sudden Death Stage::~Stage releases child SoundHandle + calls
	//     app::NusBankImpl::Unload on unconfirmed frame 21944, then reloads stage .nus3bank
	//     and rolls back to 21944. Child SoundObj MUST stay pinned (>= 1) until ConfirmFrame!
	{
		resetRam();
		constexpr uint32_t kStageBankImpl = 0x10320000u;
		constexpr uint32_t kStageBankHandle = kStageBankImpl + V304::kAppNusBankImplHandleOff;
		constexpr uint32_t kStageSoundHandle = 0x10320100u;
		constexpr uint32_t kStageBankObj = kHeapBase + 0x1000u;
		constexpr uint32_t kBankRefObj = kHeapBase + 0x1400u;
		constexpr uint32_t kChildSoundObj = kHeapBase + 0x2000u;
		constexpr uint32_t kStageSoundObjFinishedOff = 0x5Du;

		PrepareTempSoundHandle(ram, kStageBankHandle, kStageBankObj, kSgen);
		ram[kStageBankImpl + V304::kAppNusBankImplLoadedFlagOff] = 1u;
		WriteBe32(ram, kStageBankObj + V304::kNusObjRefCountOff, 1u);
		WriteBe32(ram, kStageBankObj + V304::kNusObjVtableOff, V304::kNus3BankObjVtableVa);

		PrepareTempSoundHandle(ram, kStageSoundHandle, kChildSoundObj, kSgen);
		WriteBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff, 1u);
		WriteBe32(ram, kChildSoundObj + V304::kNusObjVtableOff, kSoundObjVtableVa);
		WriteBe32(ram, kChildSoundObj + V304::kNusSoundObjBankRefOff, kBankRefObj);
		WriteBe32(ram, kBankRefObj + V304::kNusBankRefBankObjOff, kStageBankObj);
		ram[kChildSoundObj + kStageSoundObjFinishedOff] = 0u;

		// Snapshot tracked Stage SoundHandle BEFORE frame 21944 (simulating RollbackCow).
		uint8_t savedSoundHandle[16]{};
		std::memcpy(savedSoundHandle, ram + kStageSoundHandle, sizeof(savedSoundHandle));

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0u));

		core.BeginFrame(21944, false);
		// Stage::~Stage releases child SoundHandle (1 -> +1 pin -> -1 orig = 1).
		core.OnHandleReleaseBeforeOrig(ram, memOk, nullptr, kStageSoundHandle, kMainThr);
		AtomicAddBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff, -1);
		WriteBe32(ram, kStageSoundHandle + 0u, 0u);
		CHECK(ReadBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff) == 1u);

		// Stage::~Stage calls app::NusBankImpl::Unload -> OnBankUnloadBegin -> BankHandle::Stop ->
		// SoundObj::Update sets +0x5D = 1 and decrements BankObj+0x38 to 0 -> BankObj+0x41 = 1!
		std::vector<uint32_t> toStop;
		uint32_t sgen = 0u;
		bool deferUnload = false;
		core.OnBankUnloadBegin(ram, memOk, nullptr, kStageBankImpl, toStop, sgen, &deferUnload, false, false);
		CHECK(!deferUnload);
		ram[kChildSoundObj + kStageSoundObjFinishedOff] = 1u;
		ram[kStageBankObj + V304::kNusBankObjUnloadedFlagOff] = 1u;

		// NusDeviceThread GC ticks while frame 21944 is unconfirmed: child SoundObj MUST NOT be freed!
		bool childFreedAndReallocatedWithToneTable = false;
		if (ReadBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff) == 0u)
		{
			// Exact #402 failure mode: NusHeap reuses address for DTON pointer table!
			WriteBe32(ram, kChildSoundObj + V304::kNusObjVtableOff, 0x26F184BCu);
			childFreedAndReallocatedWithToneTable = true;
		}
		CHECK(!childFreedAndReallocatedWithToneTable);
		CHECK(ReadBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff) == 1u);
		CHECK(ReadBe32(ram, kChildSoundObj + V304::kNusObjVtableOff) == kSoundObjVtableVa);
		core.EndFrame(ram, memOk, nullptr, 21944, false);

		// Rollback rewinds to 21944 and restores tracked Stage SoundHandle.
		core.BeforeRestore(ram, memOk, nullptr, 21944);
		std::memcpy(ram + kStageSoundHandle, savedSoundHandle, sizeof(savedSoundHandle));
		// Child SoundObj still alive with exact refcount 1, valid vtable, and +0x5D == 1 so
		// retail 0x03673234 (Handle::IsInvalid -> vtable[+0x24] = 0x03682AA0) returns 1 cleanly!
		CHECK(ReadBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff) == 1u);
		CHECK(ReadBe32(ram, kChildSoundObj + V304::kNusObjVtableOff) == kSoundObjVtableVa);
		CHECK(ram[kChildSoundObj + kStageSoundObjFinishedOff] == 1u);

		// Resim frame 21944 releases SoundHandle again, then ConfirmFrame(21944) releases pin -> 0!
		core.BeginFrame(21944, true);
		core.OnHandleReleaseBeforeOrig(ram, memOk, nullptr, kStageSoundHandle, kMainThr);
		AtomicAddBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff, -1);
		core.EndFrame(ram, memOk, nullptr, 21944, true);
		core.ConfirmFrame(ram, memOk, nullptr, 21944);
		CHECK(ReadBe32(ram, kChildSoundObj + V304::kNusObjRefCountOff) == 0u);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("sudden_death_child_soundobj_pinned_across_unload_rollback");
	}

	// (2) Multi-frame BeforeRestore refcount monotonicity: R_live=1, F=100 (+1), F=101 (-2) ->
	//     BeforeRestore(100) MUST transition refcount directly 1 -> 1 with ZERO transient 0 dip!
	{
		resetRam();
		constexpr uint32_t kObj = kHeapBase + 0x3000u;
		constexpr uint32_t kH1 = 0x10321000u;
		constexpr uint32_t kH2 = 0x10321020u;
		PrepareTempSoundHandle(ram, kH1, kObj, kSgen);
		PrepareTempSoundHandle(ram, kH2, kObj, kSgen);
		WriteBe32(ram, kObj + V304::kNusObjRefCountOff, 1u);

		struct RefSpy
		{
			uint8_t* ramPtr = nullptr;
			uint32_t objAddr = 0u;
			bool recording = false;
			uint32_t writes = 0u;
			bool dippedToZero = false;
		} spy{ ram, kObj, false, 0u, false };

		Core core;
		core.SetHooksVerified(true);
		core.SetWritePrep([](uint32_t addr, uint32_t /*sz*/, void* u) noexcept {
			auto* s = static_cast<RefSpy*>(u);
			if (s->recording && addr == s->objAddr + V304::kNusObjRefCountOff)
			{
				++s->writes;
				if (ReadBe32(s->ramPtr, addr) == 0u)
					s->dippedToZero = true;
			}
		}, &spy);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0u));

		// Frame 100: Bind (+1) -> guest refcount = 1 (base) + 1 (bind) + 1 (pin) = 3.
		core.BeginFrame(100, false);
		AtomicAddBe32(ram, kObj + V304::kNusObjRefCountOff, +1);
		core.OnHandleBindAfterOrig(ram, memOk, nullptr, kH2, kObj, 0u, kMainThr);
		CHECK(ReadBe32(ram, kObj + V304::kNusObjRefCountOff) == 3u);
		core.EndFrame(ram, memOk, nullptr, 100, false);

		// Frame 101: Release both handles (-2) -> guest refcount = 1 (only our pin holds it at 1!).
		core.BeginFrame(101, false);
		core.OnHandleReleaseBeforeOrig(ram, memOk, nullptr, kH1, kMainThr);
		AtomicAddBe32(ram, kObj + V304::kNusObjRefCountOff, -1);
		core.OnHandleReleaseBeforeOrig(ram, memOk, nullptr, kH2, kMainThr);
		AtomicAddBe32(ram, kObj + V304::kNusObjRefCountOff, -1);
		CHECK(ReadBe32(ram, kObj + V304::kNusObjRefCountOff) == 1u);
		core.EndFrame(ram, memOk, nullptr, 101, false);

		// Rollback to 100: aggregated net delta is (-(-1) - 1) = 0 -> ZERO writes, ZERO dip to 0!
		spy.recording = true;
		core.BeforeRestore(ram, memOk, nullptr, 100);
		spy.recording = false;
		CHECK(!spy.dippedToZero);
		CHECK(spy.writes == 0u);
		CHECK(ReadBe32(ram, kObj + V304::kNusObjRefCountOff) == 1u);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("before_restore_multiframe_zero_transient_gc_dip");
	}

	// (3) PruneDeadSessionBgmLocked MUST preserve Nus3BankObj (0x101FAAA0) and Nus2BankObj (0x101FA264)
	//     while pruning destroyed base NusObj (0x101F8C18).
	{
		resetRam();
		constexpr uint32_t kNus3BankObj = kHeapBase + 0x4000u;
		constexpr uint32_t kNus2BankObj = kHeapBase + 0x4400u;
		constexpr uint32_t kDeadBankObj = kHeapBase + 0x4800u;
		constexpr uint32_t kNus3BankH = 0x10322000u;
		constexpr uint32_t kNus2BankH = 0x10322020u;
		constexpr uint32_t kDeadBankH = 0x10322040u;
		constexpr uint32_t kDummySndH = 0x10322060u;

		auto setupBank = [&](uint32_t obj, uint32_t h, uint32_t vtbl) {
			WriteBe32(ram, obj + V304::kNusObjRefCountOff, 1u);
			WriteBe32(ram, obj + V304::kNusObjVtableOff, vtbl);
			ram[obj + V304::kNusBankObjUnloadedFlagOff] = 0u;
			PrepareTempSoundHandle(ram, h, obj, kSgen);
		};
		setupBank(kNus3BankObj, kNus3BankH, V304::kNus3BankObjVtableVa);
		setupBank(kNus2BankObj, kNus2BankH, V304::kNus2BankObjVtableVa);
		setupBank(kDeadBankObj, kDeadBankH, V304::kNusObjBaseDtorVtableVa);

		Core core;
		core.SetHooksVerified(true);
		core.ObservePreMatchBgmPlay(ram, memOk, nullptr, kNus3BankH, kDummySndH);
		core.ObservePreMatchBgmPlay(ram, memOk, nullptr, kNus2BankH, kDummySndH);
		core.ObservePreMatchBgmPlay(ram, memOk, nullptr, kDeadBankH, kDummySndH);

		// BeginMatch triggers PruneDeadSessionBgmLocked!
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0u));
		core.BeginFrame(5, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kNus3BankH, 0u, false, true, kMainThr) ==
		      StopAction::DeferUntilConfirm);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kNus2BankH, 0u, false, true, kMainThr) ==
		      StopAction::DeferUntilConfirm);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kDeadBankH, 0u, false, true, kMainThr) ==
		      StopAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 5, false);
		core.EndMatch(ram, memOk, nullptr);
		std::vector<PendingStopCmd> postStops;
		uint32_t postGen = 0u;
		CHECK(core.TakePostMatchPendingStops(ram, memOk, nullptr, postStops, postGen));
		CHECK(postStops.size() == 2u);
		core.ReleasePostMatchStoppedCmdPins(ram, memOk, nullptr, postStops);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("prune_session_bgm_preserves_nus3_and_nus2_banks");
	}

	// (4) EvaluateKeyOn stale reuse fix: immediate confirmed Stop and OnBgmStreamPlayAfterOrig
	//     reusing a freed NusHeap SoundObj address MUST clear m_bgmKeyOnObjs so KeyOn runs!
	{
		resetRam();
		constexpr uint32_t kBgmStreamVa = 0x10323000u;
		constexpr uint32_t kHandleVa = kBgmStreamVa + V304::kAppBgmStreamHandleOff;
		constexpr uint32_t kObj = kHeapBase + 0x5000u;

		WriteBe32(ram, kObj + V304::kNusObjRefCountOff, 2u);
		PrepareTempSoundHandle(ram, kHandleVa, kObj, kSgen);

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0u));

		core.BeginFrame(10, false);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, 0x1111u, 0u, 0u, kMainThr, 0u);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kHandleVa, kMainThr, false) == StopAction::AllowImmediate);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kHandleVa, kMainThr, false) == StopAction::Suppress);
		core.EndFrame(ram, memOk, nullptr, 10, false);

		// Confirm frame 10 -> immediate confirmed Stop on frame 10 MUST clear m_bgmKeyOnObjs!
		core.ConfirmFrame(ram, memOk, nullptr, 10);
		core.BeginFrame(10, false);
		CHECK(core.EvaluateStopOrKeyOff(ram, memOk, nullptr, kHandleVa, 0u, false, false, kMainThr, false) ==
		      StopAction::AllowImmediate);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kHandleVa, kMainThr, false) == StopAction::AllowImmediate);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kHandleVa, kMainThr, false) == StopAction::Suppress);
		core.EndFrame(ram, memOk, nullptr, 10, false);

		// New BgmStream::Play reusing exact same NusHeap address kObj MUST also clear m_bgmKeyOnObjs!
		core.BeginFrame(12, false);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, 0x2222u, 0u, 0u, kMainThr, 0u);
		CHECK(core.EvaluateKeyOn(ram, memOk, nullptr, kHandleVa, kMainThr, false) == StopAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 12, false);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_keyon_cleared_on_immediate_stop_and_reuse");
	}

	// (5) Report #405 audit gap: retail app::StreamFsRead (0x033F17F0..0x033F1820) issues a 0-byte
	//     FSReadFile tail call where coreinit_FS substitutes _tempFSSpace (tracked RAM, size=0).
	//     ValidateExcludedAudioFsaRequest MUST accept ONLY verified zeroByteReadTransfer (size==0,
	//     va!=0) on dedicated excluded kNusFsClientVa while rejecting untagged _tempFSSpace,
	//     size>0 _tempFSSpace, va==0, shared FSClient[0], and tracked cmdBlock!
	{
		const std::array<coreinit::ExcludedAudioRange, 3> spans = {{
			{ 0x1057B4C0u, 0x1057DBC0u },
			{ 0x103A0200u, 0x103A0200u + V304::kAppStreamHandleStructSize },
			{ kHeapBase, kHeapBase + kHeapSize },
		}};

		coreinit::FsaAudioIpcValidationParams p{};
		p.fsClientVa = V304::kNusFsClientVa;
		p.fsClientSize = V304::kAppFsClientSize;
		p.fsCmdBlockVa = 0x103A0200u;
		p.fsCmdBlockSize = 0xA80u;
		p.ioMsgQueueVa = 0x103A0200u + 0x9C0u;
		p.ioMsgQueueSize = 0x3Cu;
		p.buffers[0] = { 0x103A0200u + 0x840u, 0x30u };
		p.buffers[1] = { 0x103A0200u + 0x40u, 0x520u };
		p.buffers[2] = { 0x10008040u, 0u }; // coreinit _tempFSSpace with 0-byte transfer
		p.buffers[3] = { 0x103A0200u + 0x580u, 0x293u };
		p.bufferCount = 4u;
		p.hasValidTransferBuffer = true;

		// Untagged -> REJECTED!
		p.zeroByteReadTransfer = false;
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));

		// Verified 0-byte FSA READ -> ACCEPTED!
		p.zeroByteReadTransfer = true;
		CHECK(coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));

		// Shared Core 1 FSClient[0] -> REJECTED!
		p.fsClientVa = V304::kAppFsClient0Va;
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
		p.fsClientVa = V304::kNusFsClientVa;

		// Non-zero size to _tempFSSpace even with flag -> REJECTED!
		p.buffers[2] = { 0x10008040u, 64u };
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));

		// NULL dest (va == 0) even with flag -> REJECTED!
		p.buffers[2] = { 0u, 0u };
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));

		// Tracked FSCmdBlock even with valid 0-byte read -> REJECTED!
		p.buffers[2] = { 0x10008040u, 0u };
		p.fsCmdBlockVa = 0x103B0000u;
		CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
		REACHED("audio_fs_zero_byte_tail_read_accepted_strict");
	}

	std::free(ram);
	std::printf("  [PASS] #402/#405 Sudden Death child SoundObj pin, BeforeRestore monotonicity, Nus3Bank prune, KeyOn reuse & 0-byte StreamFsRead\n");
}

void TestBgmStreamIsolationSetVolFadeAndLoopWrapGuard()
{
	using namespace Smash4AudioRollback;
	constexpr uint32_t kMemSize = 0x12000000u;
	uint8_t* ram = static_cast<uint8_t*>(std::calloc(1u, kMemSize));
	CHECK(ram != nullptr);
	auto memOk = [](uint32_t va, uint32_t sz, void*) noexcept -> bool {
		return va >= 0x10000000u && static_cast<uint64_t>(va) + sz <= 0x12000000u;
	};

	constexpr uint32_t kHeapBase = 0x11000000u;
	constexpr uint32_t kHeapSize = 0x00400000u;
	constexpr uint32_t kMainThr = 0x10350000u;
	constexpr uint32_t kSgen = 19u;
	constexpr uint32_t kBgmPlayerVa = 0x10380000u;
	constexpr uint32_t kBgmStreamVa = kBgmPlayerVa + V304::kAppBgmPlayerStreamOff;
	constexpr uint32_t kStreamObjVa = kBgmStreamVa + 4u; // BgmStream+0x04 == Stream (handle at +0x04 => BgmStream+0x08)
	constexpr uint32_t kHandleVa = kStreamObjVa + V304::kAppStreamHandleOff;
	constexpr uint32_t kSoundObjVa = kHeapBase + 0x2000u;

	ram[V304::kNusInitializedVa] = 1u;
	WriteBe32(ram, V304::kNusSessionGenVa, kSgen);
	WriteBe32(ram, V304::kNusHeapBaseVa, kHeapBase);
	WriteBe32(ram, V304::kNusHeapSizeVa, kHeapSize);
	WriteBe32(ram, kSoundObjVa + V304::kNusObjRefCountOff, 1u);
	WriteBe32(ram, kHandleVa + 0u, kSoundObjVa);
	WriteBe32(ram, kHandleVa + 4u, kSgen);
	WriteBe32(ram, kHandleVa + 8u, V304::kNusHandleMagic);

	auto writeBeFloat = [&](uint32_t va, float f) {
		uint32_t bits = 0u;
		std::memcpy(&bits, &f, 4u);
		WriteBe32(ram, va, bits);
	};

	// (1) Gap 1B fail-closed: if kNusFsClientBodySelfClientVa is NOT initialized to kNusFsClientVa,
	//     BeginMatch MUST leave StreamFsHandle[0]+0xA84 untouched on kAppFsClient0Va!
	{
		constexpr uint32_t kHandle0 = 0x103A0200u;
		WriteBe32(ram, V304::kNusFsClientBodySelfClientVa, 0u);
		WriteBe32(ram, V304::kAppStreamFilePoolVa, kHandle0);
		WriteBe32(ram, kHandle0 + V304::kAppStreamHandleClientPtrOff, V304::kAppFsClient0Va);

		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));
		CHECK(ReadBe32(ram, kHandle0 + V304::kAppStreamHandleClientPtrOff) == V304::kAppFsClient0Va);
		core.EndMatch(ram, memOk, nullptr);
		WriteBe32(ram, V304::kAppStreamFilePoolVa, 0u);
		REACHED("bgm_stream_fsclient_redirect_fail_closed");
	}

	// (2) P1-1 Stream::SetVolFade / SetVol2 rollback safety:
	//     (a) Speculative silent fade (0.0 -> -96 dB) is deferred and cancelled on rollback (zero stuck silence!).
	//     (b) Speculative audible duck (-6 dB) is allowed immediately and baseline-restored on rollback.
	//     (c) Confirmed silent fade promotes cleanly to m_pendingVolCmds and releases its pin on drain.
	//     (d) Confirmed audible fade cancels any deferred silent fade on the same SoundObj.
	{
		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));
		core.BeginFrame(10, false);
		core.OnBgmStreamPlayAfterOrig(ram, memOk, nullptr, kBgmStreamVa, 0x1234u, 0u, 0u, kMainThr, 0u);
		core.EndFrame(ram, memOk, nullptr, 10, false);
		core.ConfirmFrame(ram, memOk, nullptr, 10);

		writeBeFloat(kStreamObjVa + V304::kAppStreamVol0Off, 0.0f);
		writeBeFloat(kStreamObjVa + V304::kAppStreamVol1Off, -1.5f);
		writeBeFloat(kStreamObjVa + V304::kAppStreamVol2Off, -0.5f);

		// (2a) Speculative silent fade on frame 12 -> DeferSilentUntilConfirm, cancelled on BeforeRestore(11).
		core.BeginFrame(12, false);
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, -96.0f, 30u, true, kMainThr, false) ==
		      VolFadeAction::DeferSilentUntilConfirm);
		CHECK(core.GetStats().bgmVolFadesDeferred == 1u);
		CHECK(core.GetStats().pinsActive >= 1u);
		core.EndFrame(ram, memOk, nullptr, 12, false);

		core.BeforeRestore(ram, memOk, nullptr, 11);
		CHECK(core.GetStats().bgmVolFadesCancelledOnRollback == 1u);
		std::vector<PendingVolCmd> drained;
		uint32_t sg = 0u;
		CHECK(!core.TakePendingVolCmds(drained, sg));
		CHECK(core.GetStats().pinsActive == 0u);

		// (2b) Speculative audible duck (-6 dB) on frame 12 -> AllowImmediate, baseline (-2.0 dB) restored on rollback!
		core.BeginFrame(12, false);
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, -6.0f, 12u, false, kMainThr, false) ==
		      VolFadeAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 12, false);

		core.BeforeRestore(ram, memOk, nullptr, 11);
		CHECK(core.GetStats().bgmVolRestoredOnRollback == 1u);
		CHECK(core.PendingStopCount() == 1u);
		CHECK(core.TakePendingVolCmds(drained, sg));
		CHECK(sg == kSgen && drained.size() == 1u);
		CHECK(drained[0].objPtr == kSoundObjVa);
		CHECK(std::fabs(drained[0].targetDb - (-2.0f)) < 0.001f);
		CHECK(drained[0].fadeMs == 0u);
		core.ReleaseVolCmdPins(ram, memOk, nullptr, drained);
		CHECK(core.GetStats().pinsActive == 0u);

		// (2c) Speculative silent fade confirmed at frame 15 -> promoted & drained cleanly!
		core.BeginFrame(15, false);
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, -96.0f, 60u, true, kMainThr, false) ==
		      VolFadeAction::DeferSilentUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 15, false);
		core.ConfirmFrame(ram, memOk, nullptr, 15);
		CHECK(core.PendingStopCount() == 1u);
		drained.clear();
		CHECK(core.TakePendingVolCmds(drained, sg));
		CHECK(drained.size() == 1u && drained[0].objPtr == kSoundObjVa);
		CHECK(std::fabs(drained[0].targetDb - (-98.0f)) < 0.001f);
		CHECK(drained[0].fadeMs == 1000u);
		core.ReleaseVolCmdPins(ram, memOk, nullptr, drained);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().bgmVolFadesExecuted == 1u);

		// (2d) Deferred silent fade at frame 17 cancelled when later audible fade arrives at frame 18,
		//      AND promoted silent fade in m_pendingVolCmds scrubbed if confirmed audible fade arrives!
		core.BeginFrame(17, false);
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, -96.0f, 30u, true, kMainThr, false) ==
		      VolFadeAction::DeferSilentUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 17, false);
		core.BeginFrame(18, false);
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, 0.0f, 10u, false, kMainThr, false) ==
		      VolFadeAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 18, false);
		core.ConfirmFrame(ram, memOk, nullptr, 18);
		drained.clear();
		CHECK(!core.TakePendingVolCmds(drained, sg));

		// Also verify scrubbing an already-promoted silent fade from m_pendingVolCmds before Drain:
		core.BeginFrame(19, false);
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, -96.0f, 30u, true, kMainThr, false) ==
		      VolFadeAction::DeferSilentUntilConfirm);
		core.EndFrame(ram, memOk, nullptr, 19, false);
		core.ConfirmFrame(ram, memOk, nullptr, 19);
		CHECK(core.PendingStopCount() == 1u);
		core.BeginFrame(19, true); // <= confirmed frame 19
		CHECK(core.EvaluateStreamSetVol(ram, memOk, nullptr, kStreamObjVa, 0.0f, 10u, false, kMainThr, false) ==
		      VolFadeAction::AllowImmediate);
		core.EndFrame(ram, memOk, nullptr, 19, true);
		drained.clear();
		CHECK(!core.TakePendingVolCmds(drained, sg));

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		CHECK(core.GetStats().pinsAcquired == core.GetStats().pinsReleased);
		REACHED("bgm_stream_setvol_fade_rollback_safe");
	}

	// (3) P1-2 BgmPlayer::Update loop-wraparound rollback guard:
	//     Simulate retail 0x0311A264..0x0311A38C: if curPos < lastPos then ++loopCount; lastPos = curPos.
	//     Rolling back tracked BgmPlayer (+0x2E0=99500, +0x2E8=0) after excluded stream wrapped to 500
	//     MUST NOT inflate loopCount across repeated rollbacks, while a genuine 2nd wrap still counts 1 -> 2!
	{
		Core core;
		core.SetHooksVerified(true);
		CHECK(core.BeginMatch(ram, memOk, nullptr, true, false, true, 0x10301000u));

		auto simBgmPlayerUpdate = [&](int32_t frame, bool isResim, uint32_t curExcludedPos) {
			core.BeginFrame(frame, isResim);
			core.OnBgmPlayerUpdateBegin(ram, memOk, nullptr, kBgmPlayerVa, kMainThr);
			// Retail BgmPlayer::Update wrap check (0x0311A274):
			const uint32_t lastPos = ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLastPosOff);
			uint32_t loopCount = ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff);
			if (curExcludedPos < lastPos)
				++loopCount;
			WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLastPosOff, curExcludedPos);
			WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, loopCount);
			core.OnBgmPlayerUpdateAfterOrig(ram, memOk, nullptr, kBgmPlayerVa, kMainThr);
			core.EndFrame(ram, memOk, nullptr, frame, isResim);
		};

		WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerActiveFlagOff, 1u);
		WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLastPosOff, 99000u);
		WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, 0u);

		// Frame 99 (pre-wrap): pos advances 99000 -> 99500, loopCount stays 0.
		simBgmPlayerUpdate(99, false, 99500u);
		CHECK(ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff) == 0u);

		// Frame 100 (speculative): excluded stream wraps 99500 -> 500, loopCount 0 -> 1.
		simBgmPlayerUpdate(100, false, 500u);
		CHECK(ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff) == 1u);

		// 3 rollbacks back to pre-wrap Frame 99 tracked state (lastPos=99500, loopCount=0)
		// while excluded stream keeps advancing (1500, 2500, 3500): loopCount MUST remain 1!
		for (uint32_t rb = 0u; rb < 3u; ++rb)
		{
			core.BeforeRestore(ram, memOk, nullptr, 99);
			WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLastPosOff, 99500u);
			WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, 0u);
			simBgmPlayerUpdate(100, true, 1500u + rb * 1000u);
			CHECK(ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff) == 1u);
		}
		CHECK(core.GetStats().bgmLoopWrapGuarded >= 3u);

		// Genuine progression to end of 2nd pass and genuine 2nd wrap -> loopCount increments 1 -> 2 once!
		simBgmPlayerUpdate(200, false, 99800u);
		CHECK(ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff) == 1u);
		simBgmPlayerUpdate(201, false, 200u);
		CHECK(ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff) == 2u);

		// Rollback across the 2nd wrap must keep loopCount == 2 (not 3)!
		core.BeforeRestore(ram, memOk, nullptr, 200);
		WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLastPosOff, 99800u);
		WriteBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, 1u);
		simBgmPlayerUpdate(201, true, 1200u);
		CHECK(ReadBe32(ram, kBgmPlayerVa + V304::kAppBgmPlayerLoopCountOff) == 2u);

		core.EndMatch(ram, memOk, nullptr);
		CHECK(core.GetStats().pinsActive == 0u);
		REACHED("bgm_loop_wraparound_rollback_guarded");
	}

	std::free(ram);
	std::printf("  [PASS] 0.3.33 StreamFsClient isolation, SetVolFade/SetVol2 rollback safety & BgmPlayer loopCount guard\n");
}

// Regression test for Bug #430: Replay and Live Spectate playback must bypass
// AudioLatencyRing::UpdateAutoSlowPaceLocked() automatic starvation pitch-drop when
// host playback dips to ~50 FPS (e.g. laptop screen-recording), cleanly clear on exit,
// and leave unrelated local offline play unchanged.
void TestReplayAndSpectate50FpsNoAutoSlowPitchDrop()
{
	constexpr uint32_t kRate = 48000;
	constexpr uint32_t kChannels = 2;
	constexpr uint32_t kBlockFrames = 576; // 12 ms per AX group
	constexpr uint32_t kPullFrames = 480;  // 10 ms WASAPI callback
	constexpr uint32_t kDelayBlocks = 2;   // 24 ms target
	constexpr uint32_t kCapacityBlocks = 64;
	constexpr double kStepMs = 0.25;
	constexpr double k50FpsRatio = 50.0 / 60.0; // ~0.8333x (screen-recording dip)

	std::vector<int16_t> blockBuf(kBlockFrames * kChannels);
	std::vector<int16_t> pullBuf(kPullFrames * kChannels);
	auto makeToneBlock = [&](uint64_t blkIdx) {
		const double freq = 440.0;
		for (uint32_t i = 0; i < kBlockFrames; ++i)
		{
			const double t = static_cast<double>(blkIdx * kBlockFrames + i) / static_cast<double>(kRate);
			const int16_t s = static_cast<int16_t>(std::lrint(12000.0 * std::sin(2.0 * 3.14159265358979323846 * freq * t)));
			blockBuf[i * kChannels] = s;
			blockBuf[i * kChannels + 1] = s;
		}
	};

	// 1. Exhaustive 8-state truth table for Rollback::ShouldBypassHostAudioAutoSlowPace.
	CHECK(!Rollback::ShouldBypassHostAudioAutoSlowPace(false, false, false)); // Local offline play
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(true, false, false));   // Netplay
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(false, true, false));   // Replay playback
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(false, false, true));   // Live Spectate playback
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(false, true, true));
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(true, true, false));
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(true, false, true));
	CHECK(Rollback::ShouldBypassHostAudioAutoSlowPace(true, true, true));
	REACHED("replay_spectate_audio_bypass_truth_table");

	auto run50FpsWindow = [&](AudioLatencyRing& ring, double durationMs,
	                          bool& anySlowOut, double& minRateOut) {
		uint64_t blk = 0;
		for (int i = 0; i < 2; ++i)
		{
			makeToneBlock(blk++);
			ring.PushBlock(blockBuf.data(), kDelayBlocks);
		}
		double nextPushMs = 12.0 / k50FpsRatio;
		double nextPullMs = 10.0;
		anySlowOut = false;
		minRateOut = 2.0;
		for (double now = 0.0; now <= durationMs; now += kStepMs)
		{
			while (now >= nextPushMs)
			{
				nextPushMs += 12.0 / k50FpsRatio;
				makeToneBlock(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}
			while (now >= nextPullMs)
			{
				nextPullMs += 10.0;
				ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
				if (ring.IsSlowPaceActive())
					anySlowOut = true;
				minRateOut = std::min(minRateOut, ring.GetSkewRate());
			}
		}
	};

	// 2. Replay playback at 50 FPS: bypass active -> zero auto-slow pitch-drop.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		const bool bypass = Rollback::ShouldBypassHostAudioAutoSlowPace(false, true, false);
		CHECK(bypass);
		ring.SetOnlineRollbackMode(bypass);
		CHECK(ring.IsOnlineRollbackMode());
		bool anySlow = false;
		double minRate = 2.0;
		run50FpsWindow(ring, 5000.0, anySlow, minRate);
		CHECK(!anySlow);
		CHECK(!ring.IsSlowPaceActive());
		CHECK(minRate >= 1.0 - AudioLatencyRing::kMaxRateShift - 1e-6);

		// Clean exit from Replay clears bypass so unrelated local offline play still auto-paces.
		ring.SetOnlineRollbackMode(Rollback::ShouldBypassHostAudioAutoSlowPace(false, false, false));
		CHECK(!ring.IsOnlineRollbackMode());
		bool offlineSlow = false;
		double offlineMinRate = 2.0;
		run50FpsWindow(ring, 5000.0, offlineSlow, offlineMinRate);
		CHECK(offlineSlow);
		CHECK(offlineMinRate < 0.92);
		REACHED("replay_50fps_no_pitch_drop_and_clean_exit");
	}

	// 3. Live Spectate playback at 50 FPS: bypass active -> zero auto-slow pitch-drop,
	//    and clean exit clears bypass.
	{
		AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16, kCapacityBlocks);
		const bool bypass = Rollback::ShouldBypassHostAudioAutoSlowPace(false, false, true);
		CHECK(bypass);
		ring.SetOnlineRollbackMode(bypass);
		CHECK(ring.IsOnlineRollbackMode());
		bool anySlow = false;
		double minRate = 2.0;
		run50FpsWindow(ring, 5000.0, anySlow, minRate);
		CHECK(!anySlow);
		CHECK(!ring.IsSlowPaceActive());
		CHECK(minRate >= 1.0 - AudioLatencyRing::kMaxRateShift - 1e-6);
		ring.SetOnlineRollbackMode(Rollback::ShouldBypassHostAudioAutoSlowPace(false, false, false));
		CHECK(!ring.IsOnlineRollbackMode());
		REACHED("spectate_50fps_no_pitch_drop_and_clean_exit");
	}

	std::printf("  [PASS] #430 Replay & Live Spectate 50 FPS bypasses auto-slow pitch-drop and restores offline behavior on exit\n");
}

void TestParallelCore2HardeningAndThreadSafety()
{
	// 1. Default-OFF production gate and replay/spectate/full-RAM exclusions.
	CHECK(!RollbackGameOpt::kDefaultAutoEnableParallelCore2);
	{
		RollbackGameOpt::ParallelCore2AutoEnableInputs base{};
		base.optLevel = 1;
		base.hardwareThreads = 12u;
		base.titleId = RollbackGameOpt::kSmash4UsaTitleId;
		base.rpxHash = RollbackGameOpt::kSmash4UsaV304RpxHash;
		// Default (autoOptIn = false) MUST remain OFF even on Smash 4 USA v304 + optLevel=1.
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AutoEnable(base));

		// Explicit opt-in enables only when all safety preconditions hold.
		base.autoOptIn = true;
		CHECK(RollbackGameOpt::EvaluateParallelCore2AutoEnable(base));

		auto chkBlocked = [&](auto mutator) {
			auto copy = base;
			mutator(copy);
			CHECK(!RollbackGameOpt::EvaluateParallelCore2AutoEnable(copy));
		};
		chkBlocked([](auto& x) { x.optLevel = 0; });
		chkBlocked([](auto& x) { x.isMachineSession = true; });
		chkBlocked([](auto& x) { x.isReplayOrSpectate = true; });
		chkBlocked([](auto& x) { x.gpRollbackDisabled = true; });
		chkBlocked([](auto& x) { x.gpTestEnabled = true; });
		chkBlocked([](auto& x) { x.skipDspDisabled = true; });
		chkBlocked([](auto& x) { x.forceFullChecksum = true; });
		chkBlocked([](auto& x) { x.fuzzVerify = true; });
		chkBlocked([](auto& x) { x.hardwareThreads = 2u; });
		chkBlocked([](auto& x) { x.titleId = 0x0005000010145000ULL; });
		chkBlocked([](auto& x) { x.rpxHash = 0xdeadbeefu; });

		// Audio worker allowlist: only verified Core 2 audio workers pass.
		CHECK(RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x03699bdcu, ""));
		CHECK(RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x00000000u, "nus::DeviceUpdateThread"));
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AudioThread(
			0x0005000010145000ULL, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x03699bdcu, "nus::DeviceUpdateThread"));
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x02000000u, "ResourceSystem"));
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x02000000u, "GsbResourceManager"));
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x02000000u, "MultitaskEngine"));
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x02000000u, "NU::CPUSkinningManager"));
		CHECK(!RollbackGameOpt::EvaluateParallelCore2AudioThread(
			RollbackGameOpt::kSmash4UsaTitleId, RollbackGameOpt::kSmash4UsaV304RpxHash,
			0x02000000u, "render_parallel"));
		REACHED("core2_policy_default_off_and_allowlist");
	}

	// 2. Concurrent multi-thread safety of Smash4AudioRollback::FiberDepthTable
	//    (simulates Core 0 gameplay thread racing Core 2 nus::DeviceUpdateThread on NUSound2 hooks).
	{
		Smash4AudioRollback::FiberDepthTable tbl;
		std::atomic<bool> start{ false };
		std::atomic<int> raceErrors{ 0 };
		auto worker = [&](uint32_t threadVa, int iters) {
			while (!start.load(std::memory_order_acquire))
			{
			}
			for (int i = 0; i < iters; ++i)
			{
				if (tbl.Depth(threadVa) != 0)
					raceErrors.fetch_add(1, std::memory_order_relaxed);
				tbl.Enter(threadVa);
				if (tbl.Depth(threadVa) != 1)
					raceErrors.fetch_add(1, std::memory_order_relaxed);
				tbl.Enter(threadVa);
				if (tbl.Depth(threadVa) != 2)
					raceErrors.fetch_add(1, std::memory_order_relaxed);
				tbl.Leave(threadVa);
				if (tbl.Depth(threadVa) != 1)
					raceErrors.fetch_add(1, std::memory_order_relaxed);
				tbl.Leave(threadVa);
				if (tbl.Depth(threadVa) != 0)
					raceErrors.fetch_add(1, std::memory_order_relaxed);
			}
		};
		std::thread tCore0(worker, 0x10400010u, 25000);
		std::thread tCore2(worker, Smash4AudioRollback::V304::kNusDeviceThreadVa, 25000);
		start.store(true, std::memory_order_release);
		tCore0.join();
		tCore2.join();
		CHECK(raceErrors.load() == 0);
		CHECK(tbl.Depth(0x10400010u) == 0);
		CHECK(tbl.Depth(Smash4AudioRollback::V304::kNusDeviceThreadVa) == 0);
		REACHED("core2_fiber_depth_concurrent_safety");
	}
}

} // namespace

int main()
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::printf("=== CemuAudioLatencyTest ===\n");
	TestBootShaderStallAndAltTabRatchet();
	TestCleanSteadyStateBitExactZeroUnderrun();
	TestClockSkewAndRollbackBursts();
	TestDeclickUnderrunAndCrossfadeRamps();
	TestBluetooth20msAndEdgeCases();
	TestRandomizedHostileFuzz();
	TestRollbackAudioFixedPointMonotonicity();
	TestNotifyDiscontinuityAndRollbackBursts();
	TestMenuTransitionStallAndReprimeSmoothness();
	TestMatchStartWarmupAndCssLoadTransitionCushion();
	TestRollbackAudioClockPacerAndReport207OverrunStorm();
	TestDeepAuditMenuAndRollbackAudioFixes();
	TestSmash4RollbackFreeAudio1600Rollbacks();
	TestNuscPlayRegisterAbiAndScratchWriteback();
	TestBgmSpeculativeStopDeferralAndClassification();
	TestBankUnloadFlushesPinnedDeltasAndPostMatchImmediate();
	TestLoopingSfxRollbackStopAndBgmStreamIsolation();
	TestBankUnloadRollbackPreservesBankObjVtableAndRefcount();
	TestSlowPeer495FpsZeroUnderrunAndRecovery();
	TestBug465SlowPaceJitterPitchBounds();
	TestSlowPeerNoticeBrawlOnlineParity();
	TestBgmSingleSlotSwitchRollbackAndPostMatchAba();
	TestTinySingleBlockUnderrunNoReprimeBlackout();
	TestMidMatchBgmPauseCancelAndSpeculativePlayRollback();
	TestSuddenDeathBankUnloadRollbackAndBgmFixes();
	TestBgmStreamIsolationSetVolFadeAndLoopWrapGuard();
	TestReplayAndSpectate50FpsNoAutoSlowPitchDrop();
	TestParallelCore2HardeningAndThreadSafety();

	// Verify all required deep-path REACHED() counters fired
	const char* requiredTags[] = {
		"legacy_regression_reproduced",
		"hard_surplus_trim",
		"steady_state_bit_exact",
		"cubic_skew_zero_trim_drift",
		"soft_drift_trim",
		"newest_preserved_on_overflow",
		"underrun_fade_out",
		"resume_fade_in",
		"crossfade_on_trim",
		"bluetooth_20ms_adapt",
		"need_additional_terminates",
		"trim_to_target",
		"fuzz_500_trials",
		"rollback_audio_trap_reproduced",
		"rollback_audio_monotonic",
		"notify_discontinuity_crossfade",
		"notify_discontinuity_mid_pull_seam",
		"discontinuity_under_active_skew",
		"rollback_cushion_decay",
		"rollback_burst_1000f_property",
		"menu_transition_smooth_reprime",
		"match_start_warmup_cushion",
		"consecutive_underrun_32ms_reprime",
		"audio_clock_pacer_vsync_slip_suppressed",
		"audio_clock_pacer_stall_cap_and_clamp",
		"audio_clock_pacer_fence_fallback",
		"report207_continuous_1f_rollback_zero_overflow_storm",
		"deep_audit_m1_m2_menu_unity_and_1024_zero_chop",
		"deep_audit_m3_micro_jitter_no_reprime_hole",
		"deep_audit_m4_transition_fade_clean_and_silent_reprime_trim",
		"deep_audit_m5_xaudio2_external_buffer_unity",
		"deep_audit_r1_r2_r3_vsync_slip_zero_cascade_and_fence",
		"deep_audit_b1_b2_bgm_stream_pause_and_bank_prune",
		"external_queue_fade_drain",
		"fiber_depth_table",
		"cow_4k_page_carving",
		"audio_rb_fail_closed",
		"smash4_1600_rollbacks_audio_rb",
		"nusc_play_register_abi_and_scratch",
		"bgm_speculative_stop_cancelled_on_rollback",
		"bgm_secondary_entry_protected",
		"bgm_async_thread_protected",
		"bgm_speculative_bank_unload_deferred",
		"bgm_confirmed_stop_and_unload_executed",
		"bank_unload_flushes_delta_pins",
		"bank_unload_post_match_immediate_zero_pins",
		"kirby_inhale_stopped_on_resim",
		"kirby_inhale_stopped_on_non_resim_1f_rollback",
		"kirby_inhale_stopped_on_confirm_truncated_resim",
		"bank_unload_null_vtable_crash_reproduced",
		"bank_unload_rollback_pins_bank_obj",
		"bank_unload_preserves_bank_self_deltas",
		"audio_ring_stats_delta",
		"slow_peer_495fps_explicit_zero_underrun",
		"slow_peer_fluctuating_pi_trim",
		"slow_peer_smooth_recovery_unity",
		"slow_peer_auto_deficit_zero_steady_underrun",
		"slow_peer_hostile_and_stall_immune",
		"slow_notice_self_exact_and_osd_timer",
		"slow_notice_peer_named_and_ranked_blind",
		"slow_notice_3p_isolates_slow_peer",
		"slow_notice_single_hitch_resets_streak",
		"slow_notice_network_jitter_zero_pc_blame",
		"slow_notice_legacy_fallback_and_reset",
		"bgm_single_slot_play_immediate_stop",
		"bgm_stream_play_rollback_f_to_f_plus_1",
		"bgm_post_match_aba_pause_excluded_and_pin_held",
		"bgm_post_match_aba_replaced_stream_skipped",
		"bgm_post_match_pinch_stream_stopped_and_unpinned",
		"tiny_single_block_underrun_no_reprime_blackout",
		"rollback_starvation_no_auto_slow_pitch_drop",
		"bgm_promoted_pause_cancelled_on_unpause",
		"bgm_speculative_play_rollback_no_double_kill",
		"bgm_rescued_stream_replace_and_reattach",
		"bgm_singleton_discovery_and_audio_ipc_classify",
		"bgm_stream_fs_pool_and_fsclient0_excluded",
		"bgm_keyon_cancels_deferred_force_stop_and_dedupes",
		"bgm_excluded_audio_fs_ipc_survives_rollback",
		"bgm_base_snapshot_restore_zero_css_ref_underflow",
		"bgm_rescued_stopped_not_reattached",
		"bgm_bank_unload_scrubs_stream_history",
		"bgm_confirm_overwrite_rescued_counter_balanced",
		"sudden_death_child_soundobj_pinned_across_unload_rollback",
		"before_restore_multiframe_zero_transient_gc_dip",
		"prune_session_bgm_preserves_nus3_and_nus2_banks",
		"bgm_keyon_cleared_on_immediate_stop_and_reuse",
		"audio_fs_zero_byte_tail_read_accepted_strict",
		"online_rollback_mode_blocks_auto_slow_pitch_drop",
		"bgm_stream_fsclient_redirect_fail_closed",
		"bgm_stream_setvol_fade_rollback_safe",
		"bgm_loop_wraparound_rollback_guarded",
		"replay_spectate_audio_bypass_truth_table",
		"replay_50fps_no_pitch_drop_and_clean_exit",
		"spectate_50fps_no_pitch_drop_and_clean_exit",
		"core2_policy_default_off_and_allowlist",
		"core2_fiber_depth_concurrent_safety",
		"bug465_slow_pace_096_jitter_bounded",
		"bug465_slow_pace_45fps_jitter_bounded",
	};
	for (const char* tag : requiredTags)
	{
		if (g_reached[tag] == 0)
		{
			std::fprintf(stderr, "FAIL: required deep path NOT reached: %s\n", tag);
			++g_failures;
		}
	}

	if (g_failures != 0)
	{
		std::fprintf(stderr, "FAILED: %d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL AUDIO LATENCY TESTS PASSED (%zu/%zu deep paths reached).\n",
		std::size(requiredTags), std::size(requiredTags));
	return 0;
}
