// Red-before-fix / green-after-fix regression suite for the Waiting-Room (PracticeScene)
// -> Ranked CSS restore deadlock, Match 2+ GPU drain race, aborted PracticeScene staging,
// exitPracticeToCss failure handling, and honest RankedOnStageSelect() boundary.

#include "Cafe/HW/Latte/Core/LatteCacheInvalidatePolicy.h"
#include "Cafe/Rollback/RollbackBaseRestorePolicy.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define WR_CHECK(expr) Check((expr), #expr, __LINE__)

	// 1. RestoreBaseSnapshot RAII active-freeze guard + phase ordering invariant
	void TestRestoreBaseSnapshotActiveGuardAndOrdering()
	{
		// 1a. Starting from inactive (PracticeScene free-running):
		//     Freezes active=true immediately; early return/error restores active=false + calls clock sync.
		{
			std::atomic<bool> active{ false };
			int syncCalls = 0;
			{
				Rollback::ScopedBaseRestoreActiveFreeze guard(active, false, [&]() noexcept {
					++syncCalls;
				});
				WR_CHECK(active.load(std::memory_order_seq_cst));
				WR_CHECK(guard.WillRestoreInactiveOnExit());
				// Simulate failure (early return false without Commit())
			}
			WR_CHECK(!active.load(std::memory_order_seq_cst));
			WR_CHECK(syncCalls == 1);
		}

		// 1b. Starting from inactive, committing on success:
		//     active remains true and clock-sync-to-inactive is NOT invoked.
		{
			std::atomic<bool> active{ false };
			int syncCalls = 0;
			{
				Rollback::ScopedBaseRestoreActiveFreeze guard(active, false, [&]() noexcept {
					++syncCalls;
				});
				WR_CHECK(active.load(std::memory_order_seq_cst));
				guard.Commit();
				WR_CHECK(!guard.WillRestoreInactiveOnExit());
			}
			WR_CHECK(active.load(std::memory_order_seq_cst));
			WR_CHECK(syncCalls == 0);
		}

		// 1c. Starting from already-active (gameplay rollback -> CSS restore):
		//     Failure leaves active=true and does not call inactive sync.
		{
			std::atomic<bool> active{ true };
			int syncCalls = 0;
			{
				Rollback::ScopedBaseRestoreActiveFreeze guard(active, true, [&]() noexcept {
					++syncCalls;
				});
				WR_CHECK(active.load(std::memory_order_seq_cst));
				WR_CHECK(!guard.WillRestoreInactiveOnExit());
			}
			WR_CHECK(active.load(std::memory_order_seq_cst));
			WR_CHECK(syncCalls == 0);
		}

		// 1d. Strict ordering invariant: active freeze -> host VSync drain -> TCL idle ->
		//     LatteCP idle fence -> IPC quiesce -> RAM restore -> GPU cache invalidate -> HLE restore.
		WR_CHECK(Rollback::IsValidBaseRestorePhaseOrder(
			static_cast<uint8_t>(Rollback::BaseRestorePhase::FreezeActive),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::DrainHostVsync),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::WaitTclGpuIdle),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::DrainLatteCpIdleFence),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::QuiesceIpc),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::RestoreBaseRam),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::InvalidateGpuCaches),
			static_cast<uint8_t>(Rollback::BaseRestorePhase::CommitAndRestoreHle)));
		// Reject old broken order where FreezeActive ran after RestoreBaseRam!
		WR_CHECK(!Rollback::IsValidBaseRestorePhaseOrder(6, 1, 2, 3, 4, 5, 7, 8));
		// Reject missing CP idle fence before RAM restore!
		WR_CHECK(!Rollback::IsValidBaseRestorePhaseOrder(0, 1, 2, 5, 3, 4, 6, 7));
	}

	// 2. Multi-threaded concurrency torture reproducing BOTH:
	//    (a) Match 1 VSync-vs-BaseRamRestore race (LatteTiming_HandleTimedVsync mutating
	//        guest wait/run queues while g_baseRam.Restore runs), and
	//    (b) Match 2+ TCL.cpp:344 early-return race (s_hostSubmittedMarker > 0 &&
	//        s_hostCompletedMarker >= hostTarget causes TCL_WaitGpuIdle to return as soon
	//        as ringbuffer readIndex == writeIndex while LatteThread is STILL executing an
	//        indirect command buffer + IT_EVENT_WRITE_EOP writing guest RAM).
	void TestConcurrentVsyncAndMatch2CpIdleDrain()
	{
		std::atomic<bool> stopLatte{ false };
		std::atomic<bool> rollbackActive{ false };
		std::atomic<bool> inRamRestore{ false };
		std::atomic<uint64_t> vsyncDuringRestore{ 0 };
		std::atomic<uint64_t> gpuRamWriteDuringRestore{ 0 };

		// Simulated TCL state on Match 2+: hostTarget > 0 and hostCompleted == hostTarget!
		std::atomic<uint64_t> hostSubmitted{ 42 };
		std::atomic<uint64_t> hostCompleted{ 42 };
		std::atomic<uint32_t> rbWriteIdx{ 0 };
		std::atomic<uint32_t> rbReadIdx{ 0 };

		// Simulated LatteAsyncCommands CP idle fence (acknowledged ONLY at top-level idle!)
		std::atomic<uint64_t> cpIdleReqGen{ 0 };
		std::atomic<uint64_t> cpIdleDoneGen{ 0 };

		std::atomic<uint64_t> guestRetireMarker{ 0 };
		std::atomic<uint64_t> guestVsyncQueue{ 0 };

		std::thread latteThread([&]() {
			while (!stopLatte.load(std::memory_order_acquire))
			{
				const uint32_t r = rbReadIdx.load(std::memory_order_relaxed);
				const uint32_t w = rbWriteIdx.load(std::memory_order_acquire);
				if (r != w)
				{
					// Pop packet from ringbuffer FIRST (mirroring LatteCP_ProcessRingbuffer):
					// now readIndex == writeIndex while indirect CB + EOP are STILL executing!
					rbReadIdx.store(w, std::memory_order_release);
					for (int step = 0; step < 32; ++step)
					{
						if (inRamRestore.load(std::memory_order_acquire))
							gpuRamWriteDuringRestore.fetch_add(1, std::memory_order_relaxed);
						guestRetireMarker.fetch_add(1, std::memory_order_relaxed);
						std::this_thread::yield();
					}
					continue;
				}
				// Top-level idle point (mirroring LatteCP_readU32Deprc):
				// 1. Timed VSync checks Rollback::IsActive()
				if (!rollbackActive.load(std::memory_order_acquire))
				{
					if (inRamRestore.load(std::memory_order_acquire))
						vsyncDuringRestore.fetch_add(1, std::memory_order_relaxed);
					guestVsyncQueue.fetch_add(1, std::memory_order_relaxed);
				}
				// 2. Acknowledge CP idle fence strictly after all popped packets & VSync
				const uint64_t req = cpIdleReqGen.load(std::memory_order_acquire);
				const uint64_t done = cpIdleDoneGen.load(std::memory_order_relaxed);
				if (req != done)
					cpIdleDoneGen.store(req, std::memory_order_release);
				std::this_thread::yield();
			}
		});

		constexpr int kIterations = 40;
		for (int iter = 0; iter < kIterations; ++iter)
		{
			// Submit a free-running Match 2+ command buffer while rollbackActive == false.
			rbWriteIdx.fetch_add(1, std::memory_order_release);

			// Execute RestoreBaseSnapshot sequence:
			// Step 1: Freeze rollbackActive = true via RAII guard BEFORE draining GPU & RAM restore.
			Rollback::ScopedBaseRestoreActiveFreeze guard(rollbackActive, false, []() noexcept {});

			// Step 2: Simulate TCL::Rollback_WaitGpuIdle(true) on Match 2+ (returns early when
			// hostSubmitted > 0 && hostCompleted >= hostSubmitted && rbReadIdx == rbWriteIdx).
			while ((hostSubmitted.load(std::memory_order_acquire) > 0 &&
			        hostCompleted.load(std::memory_order_acquire) < hostSubmitted.load(std::memory_order_acquire)) ||
			       rbReadIdx.load(std::memory_order_acquire) != rbWriteIdx.load(std::memory_order_acquire))
			{
				std::this_thread::yield();
			}

			// Step 3: Wait on top-level LatteCP idle fence (closes Match 2+ indirect CB + EOP race
			// AND ensures any in-flight timed VSync that started before active=true has exited).
			const uint64_t targetGen = cpIdleReqGen.fetch_add(1, std::memory_order_acq_rel) + 1u;
			const auto t0 = std::chrono::steady_clock::now();
			while (LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(
			           cpIdleDoneGen.load(std::memory_order_acquire),
			           targetGen,
			           true,
			           static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
			               std::chrono::steady_clock::now() - t0).count()),
			           2000u))
			{
				std::this_thread::yield();
			}
			WR_CHECK(cpIdleDoneGen.load(std::memory_order_acquire) >= targetGen);

			// Step 4: Bulk guest RAM restore window.
			inRamRestore.store(true, std::memory_order_seq_cst);
			for (int k = 0; k < 20; ++k)
				std::this_thread::yield();
			inRamRestore.store(false, std::memory_order_seq_cst);

			// Commit on even iterations, simulate OOM failure on odd iterations to verify RAII!
			if ((iter & 1) == 0)
			{
				guard.Commit();
				WR_CHECK(rollbackActive.load(std::memory_order_seq_cst));
				// Simulate DisengageGameplayMatchRollback returning to free-running CSS/Practice.
				rollbackActive.store(false, std::memory_order_seq_cst);
			}
		}

		stopLatte.store(true, std::memory_order_release);
		latteThread.join();

		WR_CHECK(vsyncDuringRestore.load(std::memory_order_acquire) == 0u);
		WR_CHECK(gpuRamWriteDuringRestore.load(std::memory_order_acquire) == 0u);
		WR_CHECK(!rollbackActive.load(std::memory_order_acquire));
	}

	// 3. Fix #2: exitPracticeToCss() == false aborts pre-match BEFORE StartAfterPreMatch / RankedOnStageSelect;
	//    and HookLaunchMelee aborted PracticeScene staging ALWAYS returns AbortAndReturnToCss (never Passthrough).
	void TestWaitingRoomStateMachineHardening()
	{
		using namespace Smash4Online;

		// 3a. exitPracticeToCss() == false MUST abort pre-match across BOTH CharPick and StageStrike.
		WR_CHECK(ResolvePracticeExitToPreMatchAction(false, true, false, true) ==
		         PracticeExitPreMatchAction::AbortPreMatch);
		WR_CHECK(ResolvePracticeExitToPreMatchAction(false, true, true, true) ==
		         PracticeExitPreMatchAction::AbortPreMatch);
		WR_CHECK(ResolvePracticeExitToPreMatchAction(false, false, true, true) ==
		         PracticeExitPreMatchAction::AbortPreMatch);
		WR_CHECK(ResolvePracticeExitToPreMatchAction(false, false, false, false) ==
		         PracticeExitPreMatchAction::AbortPreMatch);

		// Healthy exits continue cleanly to CharPick or StageStrike.
		WR_CHECK(ResolvePracticeExitToPreMatchAction(true, true, true, true) ==
		         PracticeExitPreMatchAction::StartAfterPreMatch);
		WR_CHECK(ResolvePracticeExitToPreMatchAction(true, false, true, true) ==
		         PracticeExitPreMatchAction::ReenterStageSelectAfterCss);
		WR_CHECK(ResolvePracticeExitToPreMatchAction(true, false, false, false) ==
		         PracticeExitPreMatchAction::StartAfterPreMatch);

		// 3b. HookLaunchMelee PracticeScene staging:
		//     Valid staging launches PracticeScene.
		WR_CHECK(ResolveLaunchMeleePracticeStagingAction(true, false, false, true, true) ==
		         LaunchMeleePracticeAction::LaunchPractice);
		//     Aborted non-room OR room staging (!launchAllowed) MUST abort & return to CSS (NEVER Passthrough).
		WR_CHECK(ResolveLaunchMeleePracticeStagingAction(true, false, false, false, true) ==
		         LaunchMeleePracticeAction::AbortAndReturnToCss);
		//     Invalid guest scene pointers during staging MUST abort & return to CSS (NEVER Passthrough).
		WR_CHECK(ResolveLaunchMeleePracticeStagingAction(true, false, false, true, false) ==
		         LaunchMeleePracticeAction::AbortAndReturnToCss);
		//     Cancel/MatchFound cleared awaitingPracticeLaunch and armed pendingExitPracticeToCss before
		//     HookLaunchMelee fired -> MUST STILL suppress vanilla LaunchMelee!
		WR_CHECK(ResolveLaunchMeleePracticeStagingAction(false, true, false, false, true) ==
		         LaunchMeleePracticeAction::AbortAndReturnToCss);
		//     Normal real match launch (State::LaunchingMatch) passes through to LaunchMelee!
		WR_CHECK(ResolveLaunchMeleePracticeStagingAction(false, false, true, false, true) ==
		         LaunchMeleePracticeAction::Passthrough);
		WR_CHECK(ResolveLaunchMeleePracticeStagingAction(false, true, true, false, true) ==
		         LaunchMeleePracticeAction::Passthrough);
	}

	// 4. Fix #3: RankedOnStageSelect() gates on cssUpdateFrame >= 5 AND live swap boundary,
	//    and opponent name stays masked until committed (zero opponent-name dodge window).
	void TestHonestBeforeStageSelectAndZeroDodgeNameMask()
	{
		using namespace Smash4Online;

		// 4a. Waiting Room -> Ranked CSS exit (armCssFrame = 0, armBootSwap = 100):
		//     Frame 0..4 stay uncommitted (beforeStageSelect=true) AND peer name stays masked!
		for (uint32_t f = 0u; f < kRankedCharPickCommitMinCssFrames; ++f)
		{
			WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
				true, true, false, true, f, 0u, 100u + f, 100u));
		}
		//     Frame 1 frozen (Dolor / report-427): cssUpdateFrame == 1, bootSwapCount == armBootSwap.
		WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
			true, true, false, true, 1u, 0u, 100u, 100u));
		//     Frame 5 BEFORE a live swap boundary completed (bootSwapCount == armBootSwap): still false!
		WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
			true, true, false, true, 5u, 0u, 100u, 100u));
		//     Frame 5 AFTER a live swap boundary completed (bootSwapCount > armBootSwap): COMMITS!
		WR_CHECK(ShouldCommitRankedCharPickRatedBoundary(
			true, true, false, true, 5u, 0u, 101u, 100u));
		//     Once committed, returns false (idempotent one-shot).
		WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
			true, true, true, true, 6u, 0u, 102u, 100u));

		// 4b. Direct-from-CSS queue (player never entered Waiting Room: armCssFrame = 1200, armBootSwap = 5000):
		//     Must still wait 5 fresh CSS ticks + swap boundary before unmasking & committing!
		for (uint32_t d = 0u; d < kRankedCharPickCommitMinCssFrames; ++d)
		{
			WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
				true, true, false, true, 1200u + d, 1200u, 5000u + d, 5000u));
		}
		WR_CHECK(ShouldCommitRankedCharPickRatedBoundary(
			true, true, false, true, 1205u, 1200u, 5001u, 5000u));

		// 4c. Non-Ranked or off-CSS never triggers Ranked commit.
		WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
			true, false, false, true, 10u, 0u, 110u, 100u));
		WR_CHECK(!ShouldCommitRankedCharPickRatedBoundary(
			true, true, false, false, 10u, 0u, 110u, 100u));

		// 4d. Zero-dodge name mask: masked ("????") before frame 5 commit, unmasked after commit
		//     (unless user opted into permanent blind visibility).
		const bool maskBeforeCommit = ShouldMaskRankedCharPickPeerName(true, true, false);
		WR_CHECK(maskBeforeCommit);
		WR_CHECK(ResolveMaskedRankedPeerName(true, maskBeforeCommit, "Tavops", "Opponent") == "????");

		const bool maskAfterCommit = ShouldMaskRankedCharPickPeerName(true, true, true);
		WR_CHECK(!maskAfterCommit);
		WR_CHECK(ResolveMaskedRankedPeerName(true, maskAfterCommit, "Tavops", "Opponent") == "Tavops");
		// Permanent blind visibility stays masked even after commit.
		WR_CHECK(ResolveMaskedRankedPeerName(true, true || maskAfterCommit, "Tavops", "Opponent") == "????");
		// Non-Ranked room/direct CharPick is never masked by Ranked pre-commit gate.
		WR_CHECK(!ShouldMaskRankedCharPickPeerName(true, false, false));
	}

	// 5. Bug #492: RoomWatch exit must disengage gameplay rollback AFTER BaseSnapshot restore
	//    (and on every early-error / skipped-restore path so menus never stay at g_active == true
	//    and run at 2-4x speed), and must trigger a Room 4-panel CSS rebuild whenever BaseSnapshot
	//    was captured in a different CSS mode (e.g. 2-panel Direct 1v1 before joining a 3P-8P Room).
	void TestRoomWatchExitRollbackDisengageAndCssRebuild()
	{
		using namespace Smash4Online;

		// 5a. RoomWatch exit after BaseSnapshot restore with 1v1 BaseSnapshot into active Room:
		//     BaseSnapshot restore unconditionally leaves rollback active=true; post-restore
		//     plan MUST disengage rollback AFTER restore AND trigger Room 4-panel CSS rebuild.
		{
			std::atomic<bool> rollbackActive{ true };
			{
				Rollback::ScopedBaseRestoreActiveFreeze guard(rollbackActive, true, []() noexcept {});
				guard.Commit();
			}
			// BaseSnapshot restore leaves rollbackActive == true!
			WR_CHECK(rollbackActive.load(std::memory_order_seq_cst));

			const RoomWatchExitPostRestorePlan plan = ResolveRoomWatchExitPostRestorePlan(
				/*hadLeftCss=*/true,
				/*restoreAttempted=*/true,
				/*restoreSucceeded=*/true,
				/*rollbackActiveNow=*/rollbackActive.load(std::memory_order_acquire),
				/*inRoomSessionMode=*/true,
				/*baseSnapshotCssBuiltForRoom=*/false);
			WR_CHECK(plan.disengageRollbackAfterRestore);
			WR_CHECK(plan.stopMatchDriveKeepAwake);
			WR_CHECK(plan.needCssModeRebuild);
			WR_CHECK(!plan.onCssLiveAfterRestore);
			WR_CHECK(!plan.markCssEntryLive);
			WR_CHECK(!plan.restoreNameTagNow);
			WR_CHECK(plan.armCssSceneReplace);

			if (plan.disengageRollbackAfterRestore)
				rollbackActive.store(false, std::memory_order_seq_cst);
			WR_CHECK(!rollbackActive.load(std::memory_order_seq_cst));
		}

		// 5b. RoomWatch exit after BaseSnapshot restore when BaseSnapshot ALREADY matches Room CSS:
		//     Must still disengage rollback AFTER restore, and stays live on Room CSS without rebuild.
		{
			const RoomWatchExitPostRestorePlan plan = ResolveRoomWatchExitPostRestorePlan(
				/*hadLeftCss=*/true,
				/*restoreAttempted=*/true,
				/*restoreSucceeded=*/true,
				/*rollbackActiveNow=*/true,
				/*inRoomSessionMode=*/true,
				/*baseSnapshotCssBuiltForRoom=*/true);
			WR_CHECK(plan.disengageRollbackAfterRestore);
			WR_CHECK(plan.stopMatchDriveKeepAwake);
			WR_CHECK(!plan.needCssModeRebuild);
			WR_CHECK(plan.onCssLiveAfterRestore);
			WR_CHECK(plan.markCssEntryLive);
			WR_CHECK(plan.restoreNameTagNow);
			WR_CHECK(!plan.armCssSceneReplace);
		}

		// 5c. RoomWatch exit when player left room while watching and BaseSnapshot was Room CSS:
		//     Must rebuild 1v1 CSS cleanly instead of keeping stale Room CSS.
		{
			const RoomWatchExitPostRestorePlan plan = ResolveRoomWatchExitPostRestorePlan(
				/*hadLeftCss=*/true,
				/*restoreAttempted=*/true,
				/*restoreSucceeded=*/true,
				/*rollbackActiveNow=*/true,
				/*inRoomSessionMode=*/false,
				/*baseSnapshotCssBuiltForRoom=*/true);
			WR_CHECK(plan.disengageRollbackAfterRestore);
			WR_CHECK(plan.needCssModeRebuild);
			WR_CHECK(!plan.onCssLiveAfterRestore);
			WR_CHECK(plan.armCssSceneReplace);
		}

		// 5d. Early-error path: RestoreBaseSnapshot fails while rollbackActive was already true.
		//     ScopedBaseRestoreActiveFreeze preserves active=true on failure when wasActive=true;
		//     post-restore plan MUST STILL disengage rollback so menus never remain stuck at 2-4x speed,
		//     and arm a scene replace back to CSS.
		{
			std::atomic<bool> rollbackActive{ true };
			{
				Rollback::ScopedBaseRestoreActiveFreeze guard(rollbackActive, true, []() noexcept {});
				// Simulate restore failure (no Commit())
			}
			WR_CHECK(rollbackActive.load(std::memory_order_seq_cst));

			const RoomWatchExitPostRestorePlan plan = ResolveRoomWatchExitPostRestorePlan(
				/*hadLeftCss=*/true,
				/*restoreAttempted=*/true,
				/*restoreSucceeded=*/false,
				/*rollbackActiveNow=*/rollbackActive.load(std::memory_order_acquire),
				/*inRoomSessionMode=*/true,
				/*baseSnapshotCssBuiltForRoom=*/false);
			WR_CHECK(plan.disengageRollbackAfterRestore);
			WR_CHECK(plan.stopMatchDriveKeepAwake);
			WR_CHECK(plan.armCssSceneReplace);
			if (plan.disengageRollbackAfterRestore)
				rollbackActive.store(false, std::memory_order_seq_cst);
			WR_CHECK(!rollbackActive.load(std::memory_order_seq_cst));
		}

		// 5e. Missing BaseSnapshot while off CSS, or still on CSS with/without active rollback:
		{
			const RoomWatchExitPostRestorePlan noBasePlan = ResolveRoomWatchExitPostRestorePlan(
				true, false, false, true, true, false);
			WR_CHECK(noBasePlan.disengageRollbackAfterRestore);
			WR_CHECK(noBasePlan.stopMatchDriveKeepAwake);
			WR_CHECK(noBasePlan.armCssSceneReplace);

			const RoomWatchExitPostRestorePlan onCssActivePlan = ResolveRoomWatchExitPostRestorePlan(
				false, false, false, true, true, false);
			WR_CHECK(onCssActivePlan.disengageRollbackAfterRestore);
			WR_CHECK(onCssActivePlan.stopMatchDriveKeepAwake);
			WR_CHECK(!onCssActivePlan.armCssSceneReplace);

			const RoomWatchExitPostRestorePlan onCssIdlePlan = ResolveRoomWatchExitPostRestorePlan(
				false, false, false, false, true, false);
			WR_CHECK(!onCssIdlePlan.disengageRollbackAfterRestore);
			WR_CHECK(!onCssIdlePlan.stopMatchDriveKeepAwake);
			WR_CHECK(!onCssIdlePlan.armCssSceneReplace);
		}

		// 5f. Structural wiring regression on Smash4Session.cpp RoomWatch exit block:
		//     - DisengageGameplayMatchRollback MUST run AFTER RestoreBaseSnapshotPreservingSaveData
		//       (never only before it, which caused RestoreBaseSnapshot to leave g_active == true).
		//     - ResolveRoomWatchExitPostRestorePlan and ArmPendingOnlineCssReplace MUST be wired
		//       so stale 2-panel 1v1 BaseSnapshots trigger a Room 4-panel CSS rebuild.
		{
			const std::string sessionPath =
				std::string(CEMU_REPO_ROOT_DIR) + "/src/Cafe/Online/Smash4/Smash4Session.cpp";
			std::ifstream ifs(sessionPath);
			WR_CHECK(ifs.good());
			if (ifs.good())
			{
				std::ostringstream oss;
				oss << ifs.rdbuf();
				const std::string src = oss.str();
				const size_t startPos = src.find("Smash4Spectate::ConsumePendingRoomWatchExit");
				WR_CHECK(startPos != std::string::npos);
				if (startPos != std::string::npos)
				{
					const size_t endPos = src.find("// 3. Process pending Match Launch", startPos);
					WR_CHECK(endPos != std::string::npos && endPos > startPos);
					if (endPos != std::string::npos && endPos > startPos)
					{
						const std::string block = src.substr(startPos, endPos - startPos);
						const size_t restorePos = block.find("RestoreBaseSnapshotPreservingSaveData");
						const size_t firstDisengagePos = block.find("DisengageGameplayMatchRollback");
						const size_t lastDisengagePos = block.rfind("DisengageGameplayMatchRollback");
						WR_CHECK(restorePos != std::string::npos);
						WR_CHECK(firstDisengagePos != std::string::npos);
						WR_CHECK(lastDisengagePos != std::string::npos);
						// Rollback disengage must occur strictly AFTER BaseSnapshot restore.
						WR_CHECK(firstDisengagePos > restorePos);
						WR_CHECK(lastDisengagePos > restorePos);
						// RoomWatch exit must consult the shared post-restore plan and arm CSS rebuild.
						WR_CHECK(block.find("ResolveRoomWatchExitPostRestorePlan") != std::string::npos);
						WR_CHECK(block.find("ArmPendingOnlineCssReplace") != std::string::npos);
					}
				}
			}
		}
	}

	// 6. #582 PreMatchOutcome::Mismatch abort cleanup: when PracticeScene is active/staged and
	//    exitPracticeToCss() fails, rollback MUST still be disengaged and stale matchId cleared.
	void TestPreMatchMismatchAbortCleanup()
	{
		using namespace Smash4Online;

		WR_CHECK(ShouldDisengageRollbackOnPreMatchMismatch(/*practiceActiveOrStaged=*/true, /*exitPracticeSucceeded=*/false));
		WR_CHECK(!ShouldDisengageRollbackOnPreMatchMismatch(/*practiceActiveOrStaged=*/true, /*exitPracticeSucceeded=*/true));
		WR_CHECK(!ShouldDisengageRollbackOnPreMatchMismatch(/*practiceActiveOrStaged=*/false, /*exitPracticeSucceeded=*/false));
		WR_CHECK(!ShouldDisengageRollbackOnPreMatchMismatch(/*practiceActiveOrStaged=*/false, /*exitPracticeSucceeded=*/true));

		const std::string sessionPath =
			std::string(CEMU_REPO_ROOT_DIR) + "/src/Cafe/Online/Smash4/Smash4Session.cpp";
		std::ifstream ifs(sessionPath);
		WR_CHECK(ifs.good());
		if (ifs.good())
		{
			std::ostringstream oss;
			oss << ifs.rdbuf();
			const std::string src = oss.str();
			const size_t pos = src.find("if (pm == PreMatchOutcome::Mismatch)");
			WR_CHECK(pos != std::string::npos);
			if (pos != std::string::npos)
			{
				const std::string block = src.substr(pos, std::min<size_t>(1200u, src.size() - pos));
				WR_CHECK(block.find("ShouldDisengageRollbackOnPreMatchMismatch") != std::string::npos);
				WR_CHECK(block.find("DisengageGameplayMatchRollback") != std::string::npos);
				WR_CHECK(block.find("TerminateDiagnostics::UpdateMatchId(\"\", 0)") != std::string::npos);
			}
		}
	}
	// 7. LOTM#276: RoomWatch exit / sit-out / watching -> active CSS token (`CssCoin`) loss regression.
	//    Retail cross_f.rpx CursorManager::syncFromCssSelectionBlock (0x0289FBD4) computes
	//    CssCoin::setVisible(coins[s], (padSlots[s] != 0xFF) || (fid != 0xFF)) for Human (kind=2)
	//    slots (0x0289FD28..0x0289FDE8), and CssCursor::update (0x0289D034) skips heldCoin whenever
	//    !CssCoin::isVisible(heldCoin). Hardcoding WriteCssPadSlotsToGuest(0, ...) on RoomWatch exit
	//    wipes padSlots[1..3]=0xFF, and skipping padSlot binding before CommitSlotEntry on
	//    watching/sittingOut -> active leaves Slots 1..3 with an open card, live cursor, and
	//    permanently hidden CssCoin.
	void TestRoomWatchExitSlotRestoreAndCssCoinAttachment()
	{
		using namespace Smash4Online;

		// 7a. ResolveRoomWatchExitRestoreSlot: 1v1 always 0; Room uses authoritative localSlot 0..3
		//     (never hardcoding 0), -1 for benched (>= 4) or unassigned, fallback to lastRoomLocalSlot
		//     only when RoomSnapshot is not yet inRoom.
		WR_CHECK(ResolveRoomWatchExitRestoreSlot(false, false, -1, -1) == 0);
		WR_CHECK(ResolveRoomWatchExitRestoreSlot(false, true, 2, 3) == 0);
		for (int s = 0; s < 4; ++s)
		{
			WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, true, s, 0) == s);
			WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, true, s, -1) == s);
			WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, false, -1, s) == s);
		}
		WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, true, 4, 1) == -1);
		WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, true, 7, 2) == -1);
		WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, true, -1, 1) == -1);
		WR_CHECK(ResolveRoomWatchExitRestoreSlot(true, false, -1, -1) == -1);

		// 7b. ResolveRoomWatchExitPostRestorePlan: BOTH needCssModeRebuild == false AND true in Room
		//     mode MUST set resetRoomSlotTransitionOnRestore == true so HookCssUpdate re-runs full
		//     -1 -> localSlot cursor/pad/coin/nametag attachment after BaseSnapshot rewind.
		{
			const RoomWatchExitPostRestorePlan noRebuildRoom = ResolveRoomWatchExitPostRestorePlan(
				true, true, true, true, /*inRoomSessionMode=*/true, /*baseSnapshotCssBuiltForRoom=*/true);
			WR_CHECK(!noRebuildRoom.needCssModeRebuild);
			WR_CHECK(noRebuildRoom.resetRoomSlotTransitionOnRestore);

			const RoomWatchExitPostRestorePlan rebuildRoom = ResolveRoomWatchExitPostRestorePlan(
				true, true, true, true, /*inRoomSessionMode=*/true, /*baseSnapshotCssBuiltForRoom=*/false);
			WR_CHECK(rebuildRoom.needCssModeRebuild);
			WR_CHECK(rebuildRoom.resetRoomSlotTransitionOnRestore);

			const RoomWatchExitPostRestorePlan noRebuild1v1 = ResolveRoomWatchExitPostRestorePlan(
				true, true, true, true, /*inRoomSessionMode=*/false, /*baseSnapshotCssBuiltForRoom=*/false);
			WR_CHECK(!noRebuild1v1.needCssModeRebuild);
			WR_CHECK(!noRebuild1v1.resetRoomSlotTransitionOnRestore);
		}

		// 7c. Retail cross_f.rpx CursorManager::syncFromCssSelectionBlock (0x0289FBD4) +
		//     CssCursor::update (0x0289D020) model across ALL slots 0..3:
		//     proves hidden/detached coin bug reproduction AND structural recovery on
		//     RoomWatch exit (needCssModeRebuild=false/true), watching -> active, sittingOut -> active.
		struct RetailCssSim
		{
			std::array<uint8_t, 4> kind{ 1u, 1u, 1u, 1u };
			std::array<uint8_t, 4> fid{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			std::array<uint8_t, 4> holderSlot{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			std::array<uint8_t, 4> padSlots{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			std::array<bool, 4> cursorActive{ false, false, false, false };
			std::array<uint32_t, 4> cursorHeldCoin{ 0u, 0u, 0u, 0u };
			std::array<uint32_t, 4> coinPtr{ 0x20001000u, 0x20001100u, 0x20001200u, 0x20001300u };
			std::array<bool, 4> coinVisible{ false, false, false, false };

			// Exact mirror of cross_f.rpx 0x0289FBD4..0x028A00C4
			void SyncFromCssSelectionBlock()
			{
				for (int s = 0; s < 4; ++s)
					cursorHeldCoin[s] = 0u;
				for (int s = 0; s < 4; ++s)
				{
					bool wantVis = false;
					if (kind[s] == 0u)
						wantVis = true;
					else if (kind[s] == 2u)
						wantVis = (padSlots[s] != 0xFFu) || (fid[s] != 0xFFu); // 0x0289FD28..0x0289FD48
					coinVisible[s] = wantVis; // 0x0289FDE8
				}
				for (int s = 0; s < 4; ++s)
				{
					const uint8_t h = holderSlot[s];
					if (h < 4u && cursorActive[h])
						cursorHeldCoin[h] = coinPtr[s]; // 0x028A0034..0x028A0050
				}
			}

			void CommitSlotEntry(int s, bool heldEmpty, uint8_t k, uint8_t f)
			{
				kind[s] = k;
				fid[s] = f;
				holderSlot[s] = (heldEmpty && k == 2u && f == 0xFFu) ? static_cast<uint8_t>(s) : 0xFFu;
				SyncFromCssSelectionBlock();
			}

			// Exact mirror of CssCursor::update (0x0289D028..0x0289D03C): renders held token iff non-null & visible
			bool CursorDrawsHeldToken(int s) const
			{
				if (!cursorActive[s] || cursorHeldCoin[s] == 0u)
					return false;
				return cursorHeldCoin[s] == coinPtr[s] && coinVisible[s];
			}
		};

		// First prove the old bug reproduces LOTM#276 on Slots 1..3:
		for (int slot = 1; slot < 4; ++slot)
		{
			RetailCssSim sim;
			sim.cursorActive[slot] = true;
			sim.kind[slot] = 2u;
			sim.fid[slot] = 0xFFu;
			sim.holderSlot[slot] = static_cast<uint8_t>(slot);
			// Old buggy RoomWatch exit hardcoded WriteCssPadSlotsToGuest(0, true) -> padSlots[slot] = 0xFF!
			sim.padSlots = { 0u, 0xFFu, 0xFFu, 0xFFu };
			// Any remote panel commit triggers syncFromCssSelectionBlock across all 4 slots:
			sim.CommitSlotEntry(0, false, 2u, 4u);
			WR_CHECK(sim.kind[slot] == 2u);
			WR_CHECK(sim.cursorActive[slot]);
			WR_CHECK(sim.cursorHeldCoin[slot] == sim.coinPtr[slot]); // non-null heldCoin fooled old predicate!
			WR_CHECK(!sim.coinVisible[slot]);                        // HIDDEN by 0x0289FD28..0x0289FDE8!
			WR_CHECK(!sim.CursorDrawsHeldToken(slot));
			WR_CHECK(!IsRoomActiveHumanCssCoinHealthy(
				sim.kind[slot], sim.fid[slot], sim.holderSlot[slot], slot,
				sim.cursorActive[slot], sim.cursorHeldCoin[slot], sim.coinPtr[slot],
				sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));

			// New predicate immediately detects hidden/unbound coin even when coinHeld == true && lastCommittedKind == 2:
			WR_CHECK(ShouldRebindLocalRoomSlotAfterSitOut(
				22u, false, false, false, sim.kind[slot], sim.fid[slot],
				/*coinHeld=*/true, /*lastCommittedKind=*/2u,
				sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));
			WR_CHECK(ShouldRecoverUnheldEmptyRoomCoin(
				true, slot, false, sim.kind[slot], sim.fid[slot],
				/*coinHeld=*/true, false, 30u,
				sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));

			// Fixed AttachLocalRoomSlotHeldCoin binds padSlots[slot] BEFORE CommitSlotEntry:
			sim.padSlots.fill(0xFFu);
			sim.padSlots[slot] = 12u;
			sim.cursorActive[slot] = true;
			sim.CommitSlotEntry(slot, /*heldEmpty=*/true, /*kind=*/2u, /*fid=*/0xFFu);
			WR_CHECK(sim.CursorDrawsHeldToken(slot));
			WR_CHECK(IsRoomActiveHumanCssCoinHealthy(
				sim.kind[slot], sim.fid[slot], sim.holderSlot[slot], slot,
				sim.cursorActive[slot], sim.cursorHeldCoin[slot], sim.coinPtr[slot],
				sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));
			// Once healthy, recovery predicates immediately settle to false (no 60Hz churn):
			WR_CHECK(!ShouldRebindLocalRoomSlotAfterSitOut(
				23u, false, false, false, sim.kind[slot], sim.fid[slot],
				true, 2u, sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));
			WR_CHECK(!ShouldRecoverUnheldEmptyRoomCoin(
				true, slot, false, sim.kind[slot], sim.fid[slot],
				true, false, 30u, sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));
		}

		// Prove watching -> active & sittingOut -> active across ALL slots 0..3
		// for BOTH active-cursor and inactive-cursor initial states:
		for (int slot = 0; slot < 4; ++slot)
		{
			for (bool wasCursorActive : { false, true })
			{
				RetailCssSim sim;
				sim.cursorActive[slot] = wasCursorActive;
				sim.padSlots.fill(0xFFu);
				// While watching / sittingOut, commitRoomPanel sets Empty (kind=1):
				sim.CommitSlotEntry(slot, false, 1u, 0xFFu);
				WR_CHECK(!sim.coinVisible[slot]);
				WR_CHECK(sim.cursorHeldCoin[slot] == 0u);
				WR_CHECK(ShouldRebindLocalRoomSlotAfterSitOut(
					22u, false, false, false, sim.kind[slot], sim.fid[slot],
					false, 1u, sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));

				// AttachLocalRoomSlotHeldCoin: bind padSlot -> activate cursor -> CommitSlotEntry(heldEmpty=true, 2, 0xFF)
				sim.padSlots.fill(0xFFu);
				sim.padSlots[slot] = 0u;
				sim.cursorActive[slot] = true;
				sim.CommitSlotEntry(slot, true, 2u, 0xFFu);
				WR_CHECK(sim.CursorDrawsHeldToken(slot));
				WR_CHECK(IsRoomActiveHumanCssCoinHealthy(
					sim.kind[slot], sim.fid[slot], sim.holderSlot[slot], slot,
					sim.cursorActive[slot], sim.cursorHeldCoin[slot], sim.coinPtr[slot],
					sim.coinVisible[slot], sim.padSlots[slot] != 0xFFu));
			}
		}

		// 7d. 1v1 CSS RSO-INV-5 untouched:
		{
			const auto cold1v1 = BuildOnlineCssEntryPadSlots(0, /*slotAlreadyHuman=*/false, LocalPadSource::Vpad, 0u, 0u);
			for (size_t i = 0; i < cold1v1.size(); ++i)
				WR_CHECK(cold1v1[i] == 0xFFu);
			const auto human1v1 = BuildOnlineCssEntryPadSlots(0, /*slotAlreadyHuman=*/true, LocalPadSource::Vpad, 0u, 0u);
			WR_CHECK(human1v1[0] == 0u);
			for (size_t i = 1; i < human1v1.size(); ++i)
				WR_CHECK(human1v1[i] == 0xFFu);
			WR_CHECK(!ShouldRecoverUnheldEmptyRoomCoin(false, 0, false, 2u, 0xFFu, false, false, 30u, false, false));
		}

		// 7e. Structural wiring on Smash4Session.cpp RoomWatch exit block:
		//     - Must NEVER hardcode WriteCssPadSlotsToGuest(0, ...) on RoomWatch exit.
		//     - Must resolve authoritative localSlot via ResolveRoomWatchExitRestoreSlot.
		//     - Must reset g_lastRoomLocalSlot = -1 via rwPlan.resetRoomSlotTransitionOnRestore
		//       (covering BOTH needCssModeRebuild == false and true in Rooms).
		{
			const std::string sessionPath =
				std::string(CEMU_REPO_ROOT_DIR) + "/src/Cafe/Online/Smash4/Smash4Session.cpp";
			std::ifstream ifs(sessionPath);
			WR_CHECK(ifs.good());
			if (ifs.good())
			{
				std::ostringstream oss;
				oss << ifs.rdbuf();
				const std::string src = oss.str();
				const size_t startPos = src.find("Smash4Spectate::ConsumePendingRoomWatchExit");
				WR_CHECK(startPos != std::string::npos);
				if (startPos != std::string::npos)
				{
					const size_t endPos = src.find("// 3. Process pending Match Launch", startPos);
					WR_CHECK(endPos != std::string::npos && endPos > startPos);
					if (endPos != std::string::npos && endPos > startPos)
					{
						const std::string block = src.substr(startPos, endPos - startPos);
						WR_CHECK(block.find("WriteCssPadSlotsToGuest(0,") == std::string::npos);
						WR_CHECK(block.find("ResolveRoomWatchExitRestoreSlot(") != std::string::npos);
						WR_CHECK(block.find("resetRoomSlotTransitionOnRestore") != std::string::npos);
					}
				}
			}
		}

		// 7f. Structural wiring on Smash4Css.cpp watching/sittingOut -> active coin attachment:
		//     - Must inspect live CssCoin visibility (IsLocalCoinVisibleForSlot) and guest
		//       GameState+0x4AC pad slot binding (IsLocalPadSlotBoundForSlot).
		//     - Must route sit-out/watching return & empty-coin recovery through
		//       AttachLocalRoomSlotHeldCoin so GameState+0x4AC[localSlot] is written BEFORE
		//       kVaCommitSlotEntry.
		{
			const std::string cssPath =
				std::string(CEMU_REPO_ROOT_DIR) + "/src/Cafe/Online/Smash4/Smash4Css.cpp";
			std::ifstream ifs(cssPath);
			WR_CHECK(ifs.good());
			if (ifs.good())
			{
				std::ostringstream oss;
				oss << ifs.rdbuf();
				const std::string src = oss.str();
				WR_CHECK(src.find("IsLocalCoinVisibleForSlot(") != std::string::npos);
				WR_CHECK(src.find("IsLocalPadSlotBoundForSlot(") != std::string::npos);
				WR_CHECK(src.find("AttachLocalRoomSlotHeldCoin(") != std::string::npos);
				const size_t fnPos = src.find("static void AttachLocalRoomSlotHeldCoin(");
				WR_CHECK(fnPos != std::string::npos);
				if (fnPos != std::string::npos)
				{
					const size_t fnEnd = src.find("PoyoBridge::GuestHookAction HookCssCoinMoveToward", fnPos);
					WR_CHECK(fnEnd != std::string::npos && fnEnd > fnPos);
					if (fnEnd != std::string::npos && fnEnd > fnPos)
					{
						const std::string fnBody = src.substr(fnPos, fnEnd - fnPos);
						const size_t padPos = fnBody.find("WriteCssPadSlotsToGuestWithPad(");
						const size_t curPos = fnBody.find("EnsureLocalRoomCursorActive(");
						const size_t commitPos = fnBody.find("kVaCommitSlotEntry");
						WR_CHECK(padPos != std::string::npos);
						WR_CHECK(curPos != std::string::npos);
						WR_CHECK(commitPos != std::string::npos);
						WR_CHECK(padPos < commitPos);
						WR_CHECK(curPos < commitPos);
					}
				}
			}
		}
	}
}

int main()
{
	TestRestoreBaseSnapshotActiveGuardAndOrdering();
	TestConcurrentVsyncAndMatch2CpIdleDrain();
	TestWaitingRoomStateMachineHardening();
	TestHonestBeforeStageSelectAndZeroDodgeNameMask();
	TestRoomWatchExitRollbackDisengageAndCssRebuild();
	TestPreMatchMismatchAbortCleanup();
	TestRoomWatchExitSlotRestoreAndCssCoinAttachment();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuWaitingRoomRestoreRegressionTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuWaitingRoomRestoreRegressionTest PASSED\n");
	return 0;
}
