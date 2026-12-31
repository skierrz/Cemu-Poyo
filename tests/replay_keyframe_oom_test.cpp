// Unit test for Rollback::ReplayKeyframeRingT OOM / exception safety (0.3.33 0xe06d7363 fix).
// Verifies that Capture, Restore, and bare std::thread WorkerLoop() degrade gracefully under
// std::bad_alloc without calling std::terminate() or deadlocking Restore() waiters.

#include "Cafe/Rollback/ReplayKeyframeRing.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
	int g_failures = 0;
	std::unordered_map<std::string, int> g_reached;

	void CheckImpl(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define RK_CHECK(cond) CheckImpl((cond), #cond, __LINE__)
#define REACHED(tag) (++g_reached[(tag)])

	struct FakeHleSnapshot
	{
		uint32_t marker = 0u;
		std::vector<uint8_t> payload;
	};

	uint64_t FakeHleBytes(const FakeHleSnapshot& h) noexcept
	{
		return h.payload.capacity();
	}

	constexpr size_t kTestPages = 256u; // 1 MiB guest RAM test arena
	using TestRing = Rollback::ReplayKeyframeRingT<FakeHleSnapshot, &FakeHleBytes, kTestPages>;

	std::atomic<uint32_t> g_logCalls{ 0u };
	void TestLogCb(const char*)
	{
		g_logCalls.fetch_add(1u, std::memory_order_relaxed);
	}

	void FillPage(std::vector<uint8_t>& ram, uint32_t pageIdx, uint8_t seed)
	{
		uint8_t* p = ram.data() + static_cast<size_t>(pageIdx) * TestRing::kPageSize;
		for (size_t i = 0; i < TestRing::kPageSize; ++i)
			p[i] = static_cast<uint8_t>((seed + (i & 0xFFu)) ^ ((i >> 4) & 0xFFu));
	}

	void TestNormalCaptureCompressAndRestoreRoundTrip()
	{
		std::vector<uint8_t> ram(kTestPages * TestRing::kPageSize, 0u);
		const std::vector<Rollback::WritableSpan> spans = {
			{ 0u, static_cast<uint32_t>(ram.size()) }
		};

		TestRing ring(&TestLogCb);
		ring.Reset(spans);

		// Frame 0 base image: touch 8 pages.
		for (uint32_t pg = 4u; pg < 12u; ++pg)
			FillPage(ram, pg, static_cast<uint8_t>(0x10u + pg));
		const std::vector<uint8_t> frame0Copy = ram;
		FakeHleSnapshot hle0{ 100u, { 1u, 2u, 3u } };
		RK_CHECK(ring.Capture(0, ram.data(), std::move(hle0)));
		RK_CHECK(ring.Has(0));

		// Frame 300 delta: modify 4 pages and allocate 2 new pages.
		for (uint32_t pg = 6u; pg < 10u; ++pg)
			FillPage(ram, pg, static_cast<uint8_t>(0x50u + pg));
		FillPage(ram, 40u, 0xA1u);
		FillPage(ram, 41u, 0xA2u);
		const std::vector<uint8_t> frame300Copy = ram;
		FakeHleSnapshot hle300{ 300u, { 4u, 5u, 6u, 7u } };
		RK_CHECK(ring.Capture(300, ram.data(), std::move(hle300)));
		RK_CHECK(ring.Has(300));

		// Scramble RAM and restore Frame 300 (waits for background ZSTD worker cleanly).
		std::memset(ram.data(), 0xCC, ram.size());
		FakeHleSnapshot restoredHle{};
		RK_CHECK(ring.Restore(300, ram.data(), restoredHle));
		RK_CHECK(restoredHle.marker == 300u && restoredHle.payload.size() == 4u);
		RK_CHECK(ram == frame300Copy);

		// Restore Frame 0 base image and verify bit-exactness.
		RK_CHECK(ring.Restore(0, ram.data(), restoredHle));
		RK_CHECK(restoredHle.marker == 100u && restoredHle.payload.size() == 3u);
		RK_CHECK(ram == frame0Copy);

		ring.Shutdown();
		REACHED("normal_roundtrip");
		std::printf("[OK] TestNormalCaptureCompressAndRestoreRoundTrip\n");
	}

	void TestOomInCaptureBaseDeltaWorkerAndRestoreNeverTerminates()
	{
		std::vector<uint8_t> ram(kTestPages * TestRing::kPageSize, 0u);
		const std::vector<Rollback::WritableSpan> spans = {
			{ 0u, static_cast<uint32_t>(ram.size()) }
		};

		std::vector<int32_t> evictedFrames;
		TestRing ring(&TestLogCb);
		ring.Reset(spans, [&](int32_t f) { evictedFrames.push_back(f); });

		for (uint32_t pg = 2u; pg < 10u; ++pg)
			FillPage(ram, pg, static_cast<uint8_t>(0x20u + pg));
		const std::vector<uint8_t> frame0Copy = ram;

		// 1. OOM during CaptureBase -> fails cleanly, zero throw, ring remains empty & usable.
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::CaptureBase);
		RK_CHECK(!ring.Capture(0, ram.data(), FakeHleSnapshot{ 1u, {} }));
		RK_CHECK(!ring.Has(0) && ring.Count() == 0u);
		REACHED("oom_capture_base_survived");

		// Clear OOM and capture Frame 0 base cleanly.
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::None);
		RK_CHECK(ring.Capture(0, ram.data(), FakeHleSnapshot{ 10u, { 9u } }));
		RK_CHECK(ring.Has(0));

		// 2. OOM during CaptureDelta -> fails cleanly, base frame intact.
		FillPage(ram, 20u, 0x77u);
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::CaptureDelta);
		RK_CHECK(!ring.Capture(300, ram.data(), FakeHleSnapshot{ 300u, {} }));
		RK_CHECK(!ring.Has(300) && ring.Has(0));
		REACHED("oom_capture_delta_survived");

		// 3. OOM inside bare std::thread WorkerLoop()!
		//    MUST NOT call std::terminate(), MUST evict failed keyframe 300, MUST wake Restore()
		//    waiters without deadlocking, and MUST keep the worker alive for future captures!
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::WorkerCompress);
		RK_CHECK(ring.Capture(300, ram.data(), FakeHleSnapshot{ 300u, { 1u, 2u } }));

		// Restore(300) waits on m_doneCv until WorkerLoop handles the bad_alloc and notifies!
		FakeHleSnapshot outHle{};
		RK_CHECK(!ring.Restore(300, ram.data(), outHle));
		RK_CHECK(ring.GetWorkerOomCount() >= 1u);
		RK_CHECK(!ring.Has(300));
		RK_CHECK(ring.Has(0));
		RK_CHECK(!evictedFrames.empty() && evictedFrames.back() == 300);
		REACHED("oom_worker_thread_survived_no_deadlock");

		// 4. Subsequent capture on the SAME ring & worker thread succeeds after OOM clears!
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::None);
		FillPage(ram, 21u, 0x88u);
		const std::vector<uint8_t> frame600Copy = ram;
		RK_CHECK(ring.Capture(600, ram.data(), FakeHleSnapshot{ 600u, { 3u, 4u, 5u } }));
		RK_CHECK(ring.Has(600));

		// 5. OOM during Restore(600) -> fails cleanly without throwing, then succeeds once cleared!
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::Restore);
		std::memset(ram.data(), 0xEE, ram.size());
		RK_CHECK(!ring.Restore(600, ram.data(), outHle));
		REACHED("oom_restore_survived");

		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::None);
		RK_CHECK(ring.Restore(600, ram.data(), outHle));
		RK_CHECK(outHle.marker == 600u && ram == frame600Copy);
		RK_CHECK(ring.Restore(0, ram.data(), outHle));
		RK_CHECK(outHle.marker == 10u && ram == frame0Copy);
		RK_CHECK(g_logCalls.load(std::memory_order_relaxed) >= 4u);

		ring.Shutdown();
		REACHED("post_oom_recovery_verified");
		std::printf("[OK] TestOomInCaptureBaseDeltaWorkerAndRestoreNeverTerminates (workerOoms=%llu, logs=%u)\n",
			static_cast<unsigned long long>(ring.GetWorkerOomCount()),
			g_logCalls.load(std::memory_order_relaxed));
	}
} // namespace

int main()
{
	TestNormalCaptureCompressAndRestoreRoundTrip();
	TestOomInCaptureBaseDeltaWorkerAndRestoreNeverTerminates();

	const char* requiredTags[] = {
		"normal_roundtrip",
		"oom_capture_base_survived",
		"oom_capture_delta_survived",
		"oom_worker_thread_survived_no_deadlock",
		"oom_restore_survived",
		"post_oom_recovery_verified",
	};
	for (const char* tag : requiredTags)
	{
		if (g_reached[tag] == 0)
		{
			std::fprintf(stderr, "[FAIL] REACHED counter missing: %s\n", tag);
			++g_failures;
		}
	}

	if (g_failures != 0)
	{
		std::fprintf(stderr, "replay_keyframe_oom_test: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("replay_keyframe_oom_test: ALL PASS (%zu deep-path counters reached)\n",
		sizeof(requiredTags) / sizeof(requiredTags[0]));
	return 0;
}
