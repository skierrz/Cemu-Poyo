// Regression, discrete-event ax_out/WASAPI simulation, and randomized property tests
// for AudioLatencyRing (bounded low-latency audio, +/-0.5% 4-tap Catmull-Rom PI clock-skew
// resampler, temporary 32 ms rollback burst cushion with ~5 s decay, alt-tab recovery, de-click ramps).

#include "audio/AudioLatencyRing.h"
#include "Cafe/Rollback/RollbackGameOpt.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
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
	uint64_t producedFramesTotal = 0;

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
					producedFramesTotal += kBlockFrames;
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
	// Reproduces v0.3.2 log: 189 ms shader cache stall at boot + 3 alt-tab stalls (80-180 ms)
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
	// Verify smooth 3 ms (144-frame) fade from +24000 to 0 without a full-scale step jump!
	int32_t maxUnderrunStep = 0;
	for (size_t f = 96; f < 480; ++f)
	{
		const int32_t prev = out[(f - 1) * 2];
		const int32_t cur = out[f * 2];
		maxUnderrunStep = std::max(maxUnderrunStep, std::abs(cur - prev));
	}
	CHECK(maxUnderrunStep > 0 && maxUnderrunStep <= 250); // 24000 / 144 = ~167 per sample!
	CHECK(out[479 * 2] == 0);
	REACHED("underrun_fade_out");

	// 2. Resume fade-in ramp from silence into -24000
	ring.PushBlock(loBlock.data(), kDelayBlocks);
	ring.PushBlock(loBlock.data(), kDelayBlocks);
	ring.Pull(out.data(), 480, kDelayBlocks);
	int32_t maxResumeStep = std::abs(static_cast<int32_t>(out[0]) - 0);
	for (size_t f = 1; f < 200; ++f)
		maxResumeStep = std::max(maxResumeStep, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
	CHECK(maxResumeStep > 0 && maxResumeStep <= 250);
	CHECK(out[200 * 2] == kLo);
	REACHED("resume_fade_in");

	// 3. Crossfade on hard surplus trim: active output is -24000; burst +24000 blocks to trigger hard trim
	for (int i = 0; i < 6; ++i)
		ring.PushBlock(hiBlock.data(), kDelayBlocks);
	CHECK(ring.GetStats().hardTrims > 0);
	ring.Pull(out.data(), 480, kDelayBlocks);
	// First sample must smoothly blend from -24000 toward +24000 (step <= 48000 / 144 = 334, NOT 48000!)
	int32_t maxCrossfadeStep = std::abs(static_cast<int32_t>(out[0]) - kLo);
	for (size_t f = 1; f < 200; ++f)
		maxCrossfadeStep = std::max(maxCrossfadeStep, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
	CHECK(maxCrossfadeStep > 0 && maxCrossfadeStep <= 400);
	CHECK(out[200 * 2] == kHi);
	REACHED("crossfade_on_trim");

	// 4. Stop/Clear flushes all stale audio cleanly
	ring.Clear();
	CHECK(ring.BufferedFrames() == 0);
	CHECK(ring.BufferedFramesAtomic() == 0);
	CHECK(ring.GetRollbackExtraMs() == 0u);
	CHECK(!ring.IsSkewEngaged());
	std::printf("  [PASS] Click-free 3ms ramps: underrunStep=%d resumeStep=%d crossfadeStep=%d\n",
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
	uint64_t rng = 0x474C4F5259415544ULL;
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
			else if (r < 94)
			{
				ring.NotifyDiscontinuity(static_cast<uint32_t>(nextRand() % 9u));
			}
			else if (r < 97)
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
	// 1. Direct NotifyDiscontinuity() click-free 3 ms crossfade test (unity)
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

		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));
		std::vector<int16_t> drain96(96 * kChannels, 0);
		CHECK(ring.Pull(drain96.data(), 96, kDelayBlocks) == 96);
		ring.NotifyDiscontinuity();

		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		const int32_t firstStep = std::abs(static_cast<int32_t>(out[0]) - 16000);
		CHECK(firstStep <= 300);
		int32_t maxAdjDiff = firstStep;
		for (size_t f = 1; f < 160; ++f)
			maxAdjDiff = std::max(maxAdjDiff, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
		CHECK(maxAdjDiff <= 300);
		CHECK(out[143 * 2] == -16000);
		CHECK(out[200 * 2] == -16000);
		REACHED("notify_discontinuity_crossfade");
	}

	// 2. NotifyDiscontinuity() under active +0.4% skew: zero Catmull-Rom overshoot, exact 3 ms ramp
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
		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));
		CHECK(ring.PushBlock(negBlk.data(), kDelayBlocks));
		ring.NotifyDiscontinuity(6u);
		CHECK(ring.Pull(out.data(), 480, kDelayBlocks) == 480);
		const int32_t firstStep = std::abs(static_cast<int32_t>(out[0]) - 16000);
		CHECK(firstStep <= 300);
		int32_t maxAdjDiff = firstStep;
		for (size_t f = 1; f < 160; ++f)
		{
			CHECK(out[f * 2] >= -16000 && out[f * 2] <= 16000); // zero cubic ringing overshoot
			maxAdjDiff = std::max(maxAdjDiff, std::abs(static_cast<int32_t>(out[f * 2]) - static_cast<int32_t>(out[(f - 1) * 2])));
		}
		CHECK(maxAdjDiff <= 300);
		CHECK(out[143 * 2] == -16000);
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
	std::printf("  [PASS] NotifyDiscontinuity() 3ms crossfade (unity + active skew), rollback cushion decay, + 1000f property test\n");
}

} // namespace

int main()
{
	std::printf("=== CemuAudioLatencyTest ===\n");
	TestBootShaderStallAndAltTabRatchet();
	TestCleanSteadyStateBitExactZeroUnderrun();
	TestClockSkewAndRollbackBursts();
	TestDeclickUnderrunAndCrossfadeRamps();
	TestBluetooth20msAndEdgeCases();
	TestRandomizedHostileFuzz();
	TestRollbackAudioFixedPointMonotonicity();
	TestNotifyDiscontinuityAndRollbackBursts();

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
		"discontinuity_under_active_skew",
		"rollback_cushion_decay",
		"rollback_burst_1000f_property",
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
