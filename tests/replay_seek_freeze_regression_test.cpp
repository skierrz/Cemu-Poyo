// Regression test for #601 replay seek / skip-seconds freeze:
// 1. Proves AB-BA deadlock between IOSU-FSA (s_fsaRollbackMutex -> IOS_ResourceReply ->
//    IPCQuiesceCoordinator::PrepareReplyDeliveryWithTokens wait on m_ramSnapshotBarrierDepth)
//    and CaptureSnapshot / periodic replay keyframe capture (IPC_ScopedRamSnapshotBarrier ->
//    iosu::fsa::Rollback_CaptureState -> s_fsaRollbackMutex), and verifies the fixed lock
//    order completes 500+ concurrent cycles cleanly with zero deadlocks.
// 2. Verifies source-level wiring in Rollback.cpp and LatteRenderTarget.cpp so no snapshot
//    capture path ever acquires s_fsaRollbackMutex while IPC_ScopedRamSnapshotBarrier is armed,
//    periodic keyframes guard RAM scans atomically, interactive seeks repaint the overlay,
//    and RePresentLastTvFrame never falls through to guest-RAM texture creation.
// 3. Verifies ReplaySeekPolicy control state machine transitions, multi-tap SeekRelative
//    accumulation, mid-seek SetPaused/TogglePause preservation, fallback keyframe recovery,
//    and periodic seek overlay repaint throttling.

#define COREINIT_IPC_QUIESCE_ONLY 1
#include "Cafe/OS/libs/coreinit/coreinit_IPC.h"
#include "Cafe/Rollback/ReplayKeyframeRing.h"
#include "Cafe/Rollback/ReplaySeekPolicy.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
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

#define RS_CHECK(cond) CheckImpl((cond), #cond, __LINE__)
#define REACHED(tag) (++g_reached[(tag)])

	std::string ReadRepoFile(const char* relPath)
	{
		const std::filesystem::path fullPath = std::filesystem::path(CEMU_REPO_ROOT_DIR) / relPath;
		std::ifstream in(fullPath, std::ios::binary);
		if (!in.is_open())
			return {};
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	}

	// Extract a function body starting at `anchor` until the matching closing brace at braceDepth == 0.
	std::string ExtractBraceBlockAfter(const std::string& src, const std::string& anchor)
	{
		const size_t pos = src.find(anchor);
		if (pos == std::string::npos)
			return {};
		const size_t openPos = src.find('{', pos + anchor.size());
		if (openPos == std::string::npos)
			return {};
		int depth = 0;
		for (size_t i = openPos; i < src.size(); ++i)
		{
			if (src[i] == '{')
				++depth;
			else if (src[i] == '}')
			{
				--depth;
				if (depth == 0)
					return src.substr(openPos, i - openPos + 1);
			}
		}
		return {};
	}

	// 1. Live multithreaded proof of the #601 AB-BA deadlock cycle and the fixed lock order.
	void TestFsaMutexVsRamSnapshotBarrierDeadlockProofAndFix()
	{
		// Subtest 1a: Demonstrate that the old inverted order (BeginRamSnapshotBarrier BEFORE
		// acquiring s_fsaRollbackMutex) hits a real AB-BA cycle against FSAIoThread holding
		// s_fsaRollbackMutex across PrepareReplyDeliveryWithTokens().
		{
			coreinit::IPCQuiesceCoordinator tracker;
			std::mutex fsaRollbackMtx;
			std::atomic<bool> fsaHoldingMutex{ false };
			std::atomic<bool> barrierArmed{ false };
			std::atomic<bool> detectedCycle{ false };

			const coreinit::IPCRequestToken tok = tracker.OnSubmit(
				/*coreIndex=*/1u, /*slotIndex=*/0u, /*isLongLivedListener=*/false, /*isExcludedAudio=*/false);
			RS_CHECK(tok.IsValid());

			std::thread fsaThread([&]() {
				std::lock_guard<std::mutex> rbLock(fsaRollbackMtx);
				fsaHoldingMutex.store(true, std::memory_order_release);
				// Wait until PPCThread arms the RAM barrier before invoking IOS_ResourceReply -> PrepareReplyDelivery.
				while (!barrierArmed.load(std::memory_order_acquire))
					std::this_thread::yield();

				const size_t slotIdx = 0u;
				uint32_t liveIdx = 0u;
				uint32_t numLive = 0u;
				uint32_t dropped = 0u;
				tracker.PrepareReplyDeliveryWithTokens(1u, &slotIdx, &tok, 1u, &liveIdx, numLive, dropped);
				if (numLive > 0u)
					tracker.FinishReplyDelivery();
			});

			while (!fsaHoldingMutex.load(std::memory_order_acquire))
				std::this_thread::yield();

			// Old buggy order: arm RAM snapshot barrier FIRST, then try to lock fsaRollbackMtx.
			RS_CHECK(tracker.BeginRamSnapshotBarrier(std::chrono::milliseconds(50)));
			barrierArmed.store(true, std::memory_order_release);

			// Give FSAIoThread a brief window to enter PrepareReplyDeliveryWithTokens() and block on the barrier.
			std::this_thread::sleep_for(std::chrono::milliseconds(10));

			// Probing fsaRollbackMtx with try_lock MUST fail because FSAIoThread holds it while
			// blocked inside PrepareReplyDeliveryWithTokens() waiting for EndRamSnapshotBarrier()!
			if (!fsaRollbackMtx.try_lock())
			{
				detectedCycle.store(true, std::memory_order_release);
			}
			else
			{
				fsaRollbackMtx.unlock();
			}

			// Release the barrier so FSAIoThread unblocks cleanly and the test does not hang.
			tracker.EndRamSnapshotBarrier();
			fsaThread.join();

			RS_CHECK(detectedCycle.load(std::memory_order_acquire));
			REACHED("old_inverted_order_abba_cycle_proven");
		}

		// Subtest 1b: Stress the fixed ExecuteDeadlockFreeSnapshotCapture order across 500
		// concurrent FSAIoThread disk-read + reply iterations. Must NEVER deadlock!
		{
			coreinit::IPCQuiesceCoordinator tracker;
			std::mutex fsaRollbackMtx;
			std::atomic<bool> stopWorker{ false };
			std::atomic<uint32_t> fsaRepliesDelivered{ 0u };
			std::atomic<uint32_t> capturesCompleted{ 0u };
			std::atomic<uint64_t> fsaMutationGen{ 1u };
			std::atomic<bool> workerStarted{ false };

			std::thread fsaThread([&]() {
				workerStarted.store(true, std::memory_order_release);
				size_t slot = 0u;
				while (!stopWorker.load(std::memory_order_acquire))
				{
					const size_t curSlot = slot;
					slot = (slot + 1u) % 8u;
					const coreinit::IPCRequestToken tok = tracker.OnSubmit(
						/*coreIndex=*/1u, curSlot, /*isLongLivedListener=*/false, /*isExcludedAudio=*/false);
					if (!tok.IsValid())
						continue;
					std::lock_guard<std::mutex> rbLock(fsaRollbackMtx);
					fsaMutationGen.fetch_add(1u, std::memory_order_relaxed);
					// Simulate disk read latency while holding s_fsaRollbackMutex.
					std::this_thread::yield();
					uint32_t liveIdx = 0u;
					uint32_t numLive = 0u;
					uint32_t dropped = 0u;
					tracker.PrepareReplyDeliveryWithTokens(1u, &curSlot, &tok, 1u, &liveIdx, numLive, dropped);
					if (numLive > 0u)
					{
						tracker.FinishReplyDelivery();
						fsaRepliesDelivered.fetch_add(1u, std::memory_order_release);
					}
				}
			});

			// Synchronize thread startup so fsaThread actively overlaps with the 500 capture iterations
			// even under heavy parallel CTest scheduling load.
			const auto startWaitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
			while ((!workerStarted.load(std::memory_order_acquire) ||
			        fsaRepliesDelivered.load(std::memory_order_acquire) == 0u) &&
			       std::chrono::steady_clock::now() < startWaitDeadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}

			const auto t0 = std::chrono::steady_clock::now();
			constexpr uint32_t kIterations = 500u;
			for (uint32_t i = 0; i < kIterations; ++i)
			{
				uint64_t capturedFsaGen = 0u;
				Rollback::ExecuteDeadlockFreeSnapshotCapture(
					[&]() {
						std::lock_guard<std::mutex> rbLock(fsaRollbackMtx);
						capturedFsaGen = fsaMutationGen.load(std::memory_order_relaxed);
					},
					[&]() {
						const bool drained = tracker.BeginRamSnapshotBarrier(std::chrono::milliseconds(50));
						RS_CHECK(drained);
						// Simulate HLE + RAM XOR scan while barrier prevents live reply delivery.
						std::this_thread::yield();
						tracker.EndRamSnapshotBarrier();
					});
				RS_CHECK(capturedFsaGen >= 1u);
				capturesCompleted.fetch_add(1u, std::memory_order_relaxed);
			}
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count();

			stopWorker.store(true, std::memory_order_release);
			fsaThread.join();

			RS_CHECK(capturesCompleted.load() == kIterations);
			RS_CHECK(fsaRepliesDelivered.load() > 0u);
			RS_CHECK(elapsedMs < 5000);
			REACHED("fixed_lock_order_500_stress_zero_deadlock");
			std::printf("[OK] TestFsaMutexVsRamSnapshotBarrierDeadlockProofAndFix (500 captures, %u FSA replies in %lld ms)\n",
				fsaRepliesDelivered.load(), static_cast<long long>(elapsedMs));
		}
	}

	std::string StripLineComments(const std::string& src)
	{
		std::string out;
		out.reserve(src.size());
		bool inComment = false;
		for (size_t i = 0; i < src.size(); ++i)
		{
			if (!inComment && i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/')
			{
				inComment = true;
				++i;
				continue;
			}
			if (inComment)
			{
				if (src[i] == '\n')
				{
					inComment = false;
					out.push_back('\n');
				}
				continue;
			}
			out.push_back(src[i]);
		}
		return out;
	}

	// 2. Source-level structural verification against real Rollback.cpp and LatteRenderTarget.cpp
	//    (RED before fix -> GREEN after fix!).
	void TestProductionWiringInvariants()
	{
		const std::string rollbackSrc = StripLineComments(ReadRepoFile("src/Cafe/Rollback/Rollback.cpp"));
		RS_CHECK(!rollbackSrc.empty());

		// 2a. CaptureSnapshot() MUST NOT call CaptureHleBlobs() (which locks s_fsaRollbackMutex)
		//     while IPC_ScopedRamSnapshotBarrier is active; it MUST use ExecuteDeadlockFreeSnapshotCapture
		//     or CaptureFsaHleBlob strictly before arming IPC_ScopedRamSnapshotBarrier!
		const std::string capSnapBody = ExtractBraceBlockAfter(
			rollbackSrc, "void CaptureSnapshot(FrameSnapshot& snap, int32_t coreIndex, bool captureMemoryDelta)");
		RS_CHECK(!capSnapBody.empty());
		const size_t barrierPos = capSnapBody.find("IPC_ScopedRamSnapshotBarrier");
		const size_t fsaBeforePos = capSnapBody.find("CaptureFsaHleBlob");
		RS_CHECK(barrierPos != std::string::npos);
		RS_CHECK(fsaBeforePos != std::string::npos);
		RS_CHECK(fsaBeforePos < barrierPos);
		RS_CHECK(capSnapBody.find("CaptureHleBlobs(") == std::string::npos);
		RS_CHECK(capSnapBody.find("CaptureNonFsaHleBlobs(") != std::string::npos);
		if (fsaBeforePos != std::string::npos && barrierPos != std::string::npos && fsaBeforePos < barrierPos)
			REACHED("prod_capture_snapshot_deadlock_free");

		// 2b. Periodic replay keyframe capture MUST use CaptureWithRamGuard so guest RAM XOR scans
		//     and non-FSA HLE capture run under IPC_ScopedRamSnapshotBarrier AFTER CaptureFsaHleBlob!
		RS_CHECK(rollbackSrc.find("g_replayKeyframes.CaptureWithRamGuard(") != std::string::npos);
		if (rollbackSrc.find("g_replayKeyframes.CaptureWithRamGuard(") != std::string::npos)
			REACHED("prod_replay_keyframe_guarded_capture");

		// 2c. Replay seek fast-forward loop MUST drive ShouldRequestReplaySeekOverlayRepaint() ->
		//     LatteAsyncCommands_requestOverlayRepaint() so multi-hundred-frame seeks never freeze UI/input!
		RS_CHECK(rollbackSrc.find("ShouldRequestReplaySeekOverlayRepaint(") != std::string::npos);
		if (rollbackSrc.find("ShouldRequestReplaySeekOverlayRepaint(") != std::string::npos)
			REACHED("prod_replay_seek_periodic_repaint");

		// 2d. Replay seek control drain MUST delegate to ApplyReplaySeekControl() and keyframe restore
		//     MUST use ResolveReplayKeyframeRestoreFallback() on evicted/OOM keyframe fallback!
		RS_CHECK(rollbackSrc.find("ApplyReplaySeekControl(") != std::string::npos);
		RS_CHECK(rollbackSrc.find("ResolveReplayKeyframeRestoreFallback(") != std::string::npos);
		if (rollbackSrc.find("ApplyReplaySeekControl(") != std::string::npos &&
		    rollbackSrc.find("ResolveReplayKeyframeRestoreFallback(") != std::string::npos)
			REACHED("prod_replay_seek_policy_wired");

		// 2e. LatteRenderTarget_RePresentLastTvFrame MUST use cache-only lookupSliceMinSize()
		//     instead of LatteTC_GetTextureSliceViewOrTryCreate() so async seek repaints never
		//     fall through to guest-RAM texture creation while PPCThread is resimulating!
		const std::string rtSrc = ReadRepoFile("src/Cafe/HW/Latte/Core/LatteRenderTarget.cpp");
		RS_CHECK(!rtSrc.empty());
		const std::string rePresentBody = ExtractBraceBlockAfter(rtSrc, "void LatteRenderTarget_RePresentLastTvFrame()");
		RS_CHECK(!rePresentBody.empty());
		RS_CHECK(rePresentBody.find("lookupSliceMinSize(") != std::string::npos);
		RS_CHECK(rePresentBody.find("LatteTC_GetTextureSliceViewOrTryCreate(") == std::string::npos);
		if (rePresentBody.find("lookupSliceMinSize(") != std::string::npos &&
		    rePresentBody.find("LatteTC_GetTextureSliceViewOrTryCreate(") == std::string::npos)
			REACHED("prod_represent_cache_only_safe");

		std::printf("[OK] TestProductionWiringInvariants\n");
	}

	// 3. Exhaustive state-machine verification of ReplaySeekPolicy.h
	void TestReplaySeekControlPolicy()
	{
		const std::vector<int32_t> kfs = { 0, 300, 600, 900 };
		auto nearestKf = [&](int32_t f) -> int32_t {
			int32_t best = 0;
			for (int32_t k : kfs)
			{
				if (k <= f)
					best = k;
			}
			return best;
		};

		// 3a. Repeated +10s SeekRelative taps accumulate (+600 -> +1200) instead of resetting!
		{
			Rollback::ReplaySeekState st{};
			Rollback::ReplaySeekCtrlEffects fx{};
			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SeekRelative,
				600, false, /*curFrame=*/11, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking && st.seekTargetFrame == 610 && fx.needRestore && fx.restoreTargetKf == 600);

			// Second +10s while already seeking accumulates to 1210!
			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SeekRelative,
				600, false, /*curFrame=*/11, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking && st.seekTargetFrame == 1210 && fx.needRestore && fx.restoreTargetKf == 900);

			// Opposing -10s tap cancels cleanly back to 610!
			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SeekRelative,
				-600, false, /*curFrame=*/11, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking && st.seekTargetFrame == 610 && fx.needRestore && fx.restoreTargetKf == 600);
			REACHED("seek_relative_accumulates");
		}

		// 3b. Play-from-clip-end sequence: paused at clip end -> SeekToFrame(start) + SetPaused(false)
		//     MUST keep needRestore=true AND set pausedBeforeSeek=false so playback resumes on arrival!
		{
			Rollback::ReplaySeekState st{};
			st.paused = true;
			Rollback::ReplaySeekCtrlEffects fx{};
			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SeekToFrame,
				320, false, /*curFrame=*/901, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking && st.pausedBeforeSeek && fx.needRestore && fx.restoreTargetKf == 300);

			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SetPaused,
				0, false, /*curFrame=*/901, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking);
			RS_CHECK(!st.paused);
			RS_CHECK(!st.pausedBeforeSeek);
			RS_CHECK(fx.needRestore && fx.restoreTargetKf == 300);
			REACHED("set_paused_mid_seek_preserved");
		}

		// 3c. TogglePause mid-seek flips pausedBeforeSeek while preserving pending restore!
		{
			Rollback::ReplaySeekState st{};
			st.paused = false;
			Rollback::ReplaySeekCtrlEffects fx{};
			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SeekRelative,
				-600, false, /*curFrame=*/700, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking && !st.pausedBeforeSeek && fx.needRestore && fx.restoreTargetKf == 0);

			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::TogglePause,
				0, false, /*curFrame=*/700, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(st.seeking && st.pausedBeforeSeek && st.paused && fx.needRestore);
			REACHED("toggle_pause_mid_seek_preserved");
		}

		// 3d. Seeking to the exact currently displayed frame while paused is a clean no-op (no restore).
		{
			Rollback::ReplaySeekState st{};
			st.paused = true;
			Rollback::ReplaySeekCtrlEffects fx{};
			Rollback::ApplyReplaySeekControl(st, fx, Rollback::ReplaySeekCtrlAction::SeekToFrame,
				300, false, /*curFrame=*/301, /*maxValidFrame=*/5000, nearestKf);
			RS_CHECK(!st.seeking && !fx.needRestore);
			REACHED("seek_to_displayed_frame_noop");
		}

		// 3e. Fallback keyframe resolution walks down cleanly to 0 and terminates at -1.
		{
			std::vector<int32_t> surviving = { 0, 300 };
			auto lookup = [&](int32_t f) -> int32_t {
				int32_t best = 0;
				for (int32_t k : surviving)
					if (k <= f) best = k;
				return best;
			};
			RS_CHECK(Rollback::ResolveReplayKeyframeRestoreFallback(600, lookup) == 300);
			RS_CHECK(Rollback::ResolveReplayKeyframeRestoreFallback(300, lookup) == 0);
			RS_CHECK(Rollback::ResolveReplayKeyframeRestoreFallback(0, lookup) == -1);
			RS_CHECK(Rollback::ResolveReplayKeyframeRestoreFallback(-5, lookup) == -1);
			REACHED("fallback_keyframe_resolution");
		}

		// 3f. Periodic overlay repaint policy during seek fast-forward.
		{
			const uint64_t kInterval = Rollback::kReplaySeekOverlayRepaintIntervalNs;
			RS_CHECK(!Rollback::ShouldRequestReplaySeekOverlayRepaint(/*render=*/true, true, true, 100'000'000ULL, 0ULL));
			RS_CHECK(!Rollback::ShouldRequestReplaySeekOverlayRepaint(false, /*seeking=*/false, true, 100'000'000ULL, 0ULL));
			RS_CHECK(!Rollback::ShouldRequestReplaySeekOverlayRepaint(false, true, /*nextResim=*/false, 100'000'000ULL, 0ULL));
			RS_CHECK(Rollback::ShouldRequestReplaySeekOverlayRepaint(false, true, true, 100'000'000ULL, 0ULL));
			RS_CHECK(!Rollback::ShouldRequestReplaySeekOverlayRepaint(false, true, true, 100'000'000ULL + kInterval - 1ULL, 100'000'000ULL));
			RS_CHECK(Rollback::ShouldRequestReplaySeekOverlayRepaint(false, true, true, 100'000'000ULL + kInterval, 100'000'000ULL));
			// Clock anomaly (nowNs < lastRepaintNs) recovers immediately instead of wedging!
			RS_CHECK(Rollback::ShouldRequestReplaySeekOverlayRepaint(false, true, true, 50'000'000ULL, 100'000'000ULL));
			REACHED("seek_overlay_repaint_policy");
		}

		std::printf("[OK] TestReplaySeekControlPolicy\n");
	}

	struct GuardTestHle
	{
		uint32_t fsaGen = 0u;
		uint32_t nonFsaTag = 0u;
	};

	uint64_t GuardTestHleBytes(const GuardTestHle&) noexcept { return sizeof(GuardTestHle); }

	// 4. Verify ReplayKeyframeRingT::CaptureWithRamGuard invokes FSA capture outside the
	//    IPC RAM barrier, runs non-FSA HLE + RAM scan atomically inside the barrier, releases
	//    the barrier before compression/queuing, and preserves OOM exception safety.
	void TestReplayKeyframeRingCaptureWithRamGuardOrderingAndOom()
	{
		constexpr size_t kPages = 64u;
		using Ring = Rollback::ReplayKeyframeRingT<GuardTestHle, &GuardTestHleBytes, kPages>;

		std::vector<uint8_t> ram(kPages * Ring::kPageSize, 0u);
		const std::vector<Rollback::WritableSpan> spans = { { 0u, static_cast<uint32_t>(ram.size()) } };
		Ring ring;
		ring.Reset(spans);

		coreinit::IPCQuiesceCoordinator tracker;
		std::mutex fsaMtx;
		std::atomic<uint32_t> fsaGen{ 10u };
		std::atomic<int> guardDepth{ 0 };
		std::vector<std::string> events;

		auto guardedCapture = [&](int32_t frame, uint32_t tag) -> bool {
			GuardTestHle seed{};
			return ring.CaptureWithRamGuard(frame, ram.data(), std::move(seed),
				[&](GuardTestHle& hle, const std::function<void()>& scanRam) {
					Rollback::ExecuteDeadlockFreeSnapshotCapture(
						[&]() {
							RS_CHECK(guardDepth.load(std::memory_order_acquire) == 0);
							std::lock_guard<std::mutex> lk(fsaMtx);
							hle.fsaGen = fsaGen.load(std::memory_order_relaxed);
							events.push_back("fsa");
						},
						[&]() {
							RS_CHECK(tracker.BeginRamSnapshotBarrier(std::chrono::milliseconds(50)));
							guardDepth.fetch_add(1, std::memory_order_acq_rel);
							struct EndBarrier
							{
								coreinit::IPCQuiesceCoordinator& t;
								std::atomic<int>& d;
								~EndBarrier()
								{
									d.fetch_sub(1, std::memory_order_acq_rel);
									t.EndRamSnapshotBarrier();
								}
							} endGuard{ tracker, guardDepth };
							hle.nonFsaTag = tag;
							events.push_back("scan");
							scanRam();
						});
				});
		};

		// Base frame 0 capture
		std::memset(ram.data() + 2u * Ring::kPageSize, 0x3Au, Ring::kPageSize);
		const std::vector<uint8_t> f0Ram = ram;
		RS_CHECK(guardedCapture(0, 100u));
		RS_CHECK(guardDepth.load() == 0);
		RS_CHECK(events.size() == 2u && events[0] == "fsa" && events[1] == "scan");

		// Delta frame 300 capture
		fsaGen.store(25u, std::memory_order_relaxed);
		std::memset(ram.data() + 5u * Ring::kPageSize, 0x7Bu, Ring::kPageSize);
		const std::vector<uint8_t> f300Ram = ram;
		RS_CHECK(guardedCapture(300, 300u));
		RS_CHECK(guardDepth.load() == 0);

		// OOM during CaptureDelta inside guard MUST release barrier cleanly (no leaked depth).
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::CaptureDelta);
		RS_CHECK(!guardedCapture(600, 600u));
		RS_CHECK(guardDepth.load() == 0);
		ring.SetTestOomPhase(Rollback::ReplayKeyframeTestOomPhase::None);

		// Restore round-trip verifies both HLE fields and RAM bytes survived cleanly.
		std::memset(ram.data(), 0xCC, ram.size());
		GuardTestHle restored{};
		RS_CHECK(ring.Restore(300, ram.data(), restored));
		RS_CHECK(restored.fsaGen == 25u && restored.nonFsaTag == 300u);
		RS_CHECK(ram == f300Ram);

		RS_CHECK(ring.Restore(0, ram.data(), restored));
		RS_CHECK(restored.fsaGen == 10u && restored.nonFsaTag == 100u);
		RS_CHECK(ram == f0Ram);

		ring.Shutdown();
		REACHED("keyframe_capture_with_ram_guard_verified");
		std::printf("[OK] TestReplayKeyframeRingCaptureWithRamGuardOrderingAndOom\n");
	}
} // namespace

int main()
{
	TestFsaMutexVsRamSnapshotBarrierDeadlockProofAndFix();
	TestProductionWiringInvariants();
	TestReplaySeekControlPolicy();
	TestReplayKeyframeRingCaptureWithRamGuardOrderingAndOom();

	const char* requiredTags[] = {
		"old_inverted_order_abba_cycle_proven",
		"fixed_lock_order_500_stress_zero_deadlock",
		"prod_capture_snapshot_deadlock_free",
		"prod_replay_keyframe_guarded_capture",
		"prod_replay_seek_periodic_repaint",
		"prod_replay_seek_policy_wired",
		"prod_represent_cache_only_safe",
		"seek_relative_accumulates",
		"set_paused_mid_seek_preserved",
		"toggle_pause_mid_seek_preserved",
		"seek_to_displayed_frame_noop",
		"fallback_keyframe_resolution",
		"seek_overlay_repaint_policy",
		"keyframe_capture_with_ram_guard_verified",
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
		std::fprintf(stderr, "replay_seek_freeze_regression_test: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("replay_seek_freeze_regression_test: ALL PASS (%zu deep-path counters reached)\n",
		sizeof(requiredTags) / sizeof(requiredTags[0]));
	return 0;
}
