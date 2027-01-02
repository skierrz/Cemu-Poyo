#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include <filesystem>
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"
#endif

namespace Smash4Online::Detail
{
	struct SssPeerTimeoutGraceState
	{
		std::chrono::steady_clock::time_point expiredSince{};
		uint64_t lastTickMs{ 0u };
		// INVARIANT-TIMING(9s wall-clock grace past 0s turn timer regardless of menu FPS so waiting peer never aborts before acting peer's auto-action packet arrives)
		static constexpr int64_t kGraceMs = kSssPeerTimeoutGraceMs;

		void Reset() noexcept
		{
			expiredSince = {};
			lastTickMs = 0u;
		}

		bool TickAndShouldAbort(bool peerTimerExpiredNow, int64_t extraGraceMs = 0) noexcept
		{
			const uint64_t nowMs = Smash4Online::HostDisplayMonotonicNowMs();
			const uint64_t frameGapMs = (lastTickMs > 0u && nowMs >= lastTickMs) ? (nowMs - lastTickMs) : 0u;
			lastTickMs = nowMs;
			if (!peerTimerExpiredNow)
			{
				expiredSince = {};
				return false;
			}
			const auto now = std::chrono::steady_clock::now();
			const auto& disp = Smash4Online::GlobalHostDisplayTransitionState();
			if (Smash4Online::ShouldPauseSssTimeoutForHostDisplayStall(
			        nowMs,
			        disp.lastTransitionEndMs.load(std::memory_order_acquire),
			        disp.lastStallMs.load(std::memory_order_acquire),
			        frameGapMs))
			{
				// Pause/extend grace across F11 fullscreen swapchain recreate stalls (#214).
				expiredSince = now;
				return false;
			}
			if (expiredSince.time_since_epoch().count() == 0)
			{
				expiredSince = now;
				return false;
			}
			return std::chrono::duration_cast<std::chrono::milliseconds>(now - expiredSince).count() >= (kGraceMs + extraGraceMs);
		}
	};

	static SssPeerTimeoutGraceState s_sssPeerTimeout{};
	static SssAbortReturnTracker s_sssAbortReturn{};

	void ResetSssAbortReturnTracker() noexcept
	{
		s_sssAbortReturn.Reset();
	}

	void BeginSssReturnToCssRetry() noexcept
	{
		s_sssAbortReturn.Begin();
	}

	void PopStageSelectSceneToCssGuest(PoyoBridge::GuestHookContext& ctx, uint32_t seqThis) noexcept
	{
		g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		ClearStuckFadeOutIfNeeded(ctx);
		const uint32_t seqMgr = (seqThis >= 0x10000000u && memory_isAddressRangeAccessible(seqThis, 4u))
			? ReadBE32(seqThis)
			: 0u;
		const bool seqMgrOk = IsValidGuestSceneManagerVa(seqMgr) &&
		                      memory_isAddressRangeAccessible(seqMgr, 0x15Cu);
		const uint32_t curScene = seqMgrOk ? ReadBE32(seqMgr + 0x44u) : 0u;
		const uint8_t curIsExiting = (curScene >= 0x10000000u && memory_isAddressRangeAccessible(curScene + 0x51u, 1u))
			? ReadU8(curScene + 0x51u)
			: 0u;
		uint32_t topSeqState = 0xFFFFFFFFu;
		if (seqThis >= 0x10000000u && memory_isAddressRangeAccessible(seqThis + 0xA0u, 0x48u))
		{
			const uint32_t stackIdx = ReadBE32(seqThis + 0xE0u);
			if (stackIdx < 16u)
				topSeqState = ReadBE32(seqThis + 0xA0u + stackIdx * 4u);
		}
		const SssReturnToCssAction action = ResolveSssReturnToCssAction(
			seqThis, seqMgrOk ? seqMgr : 0u, curScene, curIsExiting, topSeqState,
			g_hasPopScene, g_hasStateStackReplaceTop);
		cemuLog_log(LogType::Force,
			"[Smash4Online] PopStageSelectSceneToCssGuest: action={} seq=0x{:08x} mgr=0x{:08x} cur=0x{:08x} exit={} topState={}",
			static_cast<unsigned>(action), seqThis, seqMgr, curScene,
			static_cast<unsigned>(curIsExiting), topSeqState);
		if (action == SssReturnToCssAction::None)
		{
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			return;
		}

		switch (action)
		{
		case SssReturnToCssAction::PopChildViaRetailBack:
			// Match retail StageSelectScene B-back (0x02176DB8 -> 0x02176DDC): clear StateQueue,
			// write result=1 (SSS -> CSS), and pop StageSelectScene. On pop completion,
			// MeleeLocalSequenceScene::Update(2) transitions cleanly to State 1 with +0xE8=4
			// (return from StageSelect) and EnterState(1) invokes PushCSS.
			if (g_hasStateQueueClear)
				PoyoBridge::CallGuest(ctx, kVaStateQueueClear, seqThis + 0x8Cu);
			if (IsGuestWritable(seqThis + 0x8Cu, 0x14u))
			{
				WriteBE32(seqThis + 0x8Cu + 0x0Cu, 1u);
				WriteU8(seqThis + 0x8Cu + 0x10u, 1u);
			}
			PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
			break;
		case SssReturnToCssAction::PopChildAndReplaceState1:
			if (g_hasStateQueueClear)
				PoyoBridge::CallGuest(ctx, kVaStateQueueClear, seqThis + 0x8Cu);
			PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
			PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, seqThis + 0xA0u, 1u);
			break;
		case SssReturnToCssAction::SetResult1OnExitingChild:
			if (IsGuestWritable(seqThis + 0x8Cu, 0x14u))
			{
				WriteBE32(seqThis + 0x8Cu + 0x0Cu, 1u);
				WriteU8(seqThis + 0x8Cu + 0x10u, 1u);
			}
			break;
		case SssReturnToCssAction::RequestState1Direct:
			if (g_hasStateQueueClear)
				PoyoBridge::CallGuest(ctx, kVaStateQueueClear, seqThis + 0x8Cu);
			if (IsGuestWritable(seqThis + 0xE8u, 4u))
				WriteBE32(seqThis + 0xE8u, 4u);
			PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, seqThis + 0xA0u, 1u);
			break;
		case SssReturnToCssAction::None:
			break;
		}
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
	}

	static bool RecoverLiveCssDirectlyIfStillOnTop(PoyoBridge::GuestHookContext& ctx, uint32_t seqThis, uint32_t cssThis) noexcept
	{
		if (cssThis < 0x10000000u || seqThis < 0x10000000u || !memory_isAddressRangeAccessible(seqThis, 4u))
			return false;
		const uint32_t seqMgr = ReadBE32(seqThis);
		if (!IsValidGuestSceneManagerVa(seqMgr) || !memory_isAddressRangeAccessible(seqMgr + 0x44u, 4u))
			return false;
		const uint32_t curScene = ReadBE32(seqMgr + 0x44u);
		if (curScene != cssThis)
			return false;
		const uint8_t curIsExiting = memory_isAddressRangeAccessible(cssThis + 0x51u, 1u)
			? ReadU8(cssThis + 0x51u)
			: 1u;
		const uint32_t cssNextState = memory_isAddressRangeAccessible(cssThis + 336u, 4u)
			? ReadBE32(cssThis + 336u)
			: 0u;
		if (curIsExiting != 0u || cssNextState != 3u)
			return false;
		if (IsGuestWritable(cssThis + 464u, 1u))
			WriteU8(cssThis + 464u, 0u);
		ClearStuckFadeOutIfNeeded(ctx);
		g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		s_sssAbortReturn.Reset();
		{
			std::lock_guard lk(g_mtx);
			g_onCssLive = true;
			g_onlineCssLock = false;
		}
		TransitionPhase(MatchLifecyclePhase::CssInteractive);
		BumpFilterSnapEpoch();
		return true;
	}

	void HandleSssPeerLeftToCss(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		s_sssPeerTimeout.Reset();
		CloseS4ssSocket();
		g_onlineMenuTransitionState.sssPreBuildSetup.store(false, std::memory_order_release);
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLocksDirty.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_s4ssLocalCursorValid.store(false, std::memory_order_release);
		g_s4ssLocalCursorX.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorY.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorPage.store(0xFFu, std::memory_order_relaxed);
		g_postStrikeCharPick.popSssToCss.store(false, std::memory_order_release);
		uint32_t seqThis = 0u;
		uint32_t cssThis = 0u;
		bool wasInRoom = false;
		bool wasRanked = false;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			seqThis = g_seqSceneThis;
			cssThis = g_cssSceneThis;
			wasInRoom = g_inRoomSessionMode;
			wasRanked = g_activeSetup.rankedMode;
			searchMode = g_activeSearchMode;
			g_sssEnterTransition.Reset();
			g_sssAnyonePicksCoord.Clear();
			g_sssTurnDecidedAck.Reset();
			g_sssPageSyncCrdt.Clear();
		}
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		ClearMsbtOverride("MmelStage_49");
		ClearMsbtOverride("MmelStage_50");
		ClearMsbtOverride("MmelStage_51");
		ClearMsbtOverride("MmenButton_cmn_16");
		ClearMsbtOverride("MmenButton_cmn_19");
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::Extensions::SetRankedSssEngaged(false);
			ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
			ForGloryOnline::Extensions::ClearRankedSssSet();
		}
#endif
		if (ShouldRunRoomOrRankedSssLeaveCleanup(wasInRoom, searchMode))
		{
			{
				std::lock_guard lk(g_mtx);
				g_hasPendingNetHandover = false;
				g_pendingNetHandover = {};
				g_hasActiveHandover = false;
				g_activeHandover = {};
				g_directPeerConnected = false;
				g_directOpponentName.clear();
				g_rankedOpponentName.clear();
				g_activeConnectCode.clear();
				g_directRandomStagePoolKey.clear();
				g_pairedRematchState = PairedRematchState::Idle;
				g_pairedOpponentName.clear();
				g_pairedPeerEverHeardOnCss = false;
				g_pairedLastPeerRxAt = {};
				g_cssLast1v1HideP2 = -1;
				g_lastCommittedPanel[1] = {};
				g_cssMsbtRefreshPending = true;
				g_pendingReenterStageSelectAfterCss = false;
				g_pendingBo3NextGame = false;
				g_bo3LastWinnerSlot = -1;
				g_postStrikeCharPick.active = false;
				g_postStrikeCharPick.winnerSlot = -1;
				g_postStrikeCharPick.game = 0u;
				g_postStrikeCharPick.handover = {};
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				SetTransientCssErrorLocked(
					wasInRoom ? "A player disconnected during stage select" : "Opponent disconnected during stage strike",
					5);
			}
			if (!wasInRoom)
				g_forceClear1v1P2Panel.store(true, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
				ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
			}
#endif
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (ShouldCallRankedPeerGoneOnSssTimeout(wasRanked, wasInRoom))
					BrawlOnlineCore::RankedOnPeerGone(false);
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			if (wasRanked && !wasInRoom)
				ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
			TransitionPhase(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssClear);
			cemuLog_log(LogType::Force,
				"[Smash4Online] Room/Ranked SSS peer-leave cleanup complete (inRoom={}, ranked={}) -> returning to CSS",
				wasInRoom ? 1 : 0, wasRanked ? 1 : 0);
		}
		else
		{
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::StageSetupEnd();
			DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/true);
		}
		if (RecoverLiveCssDirectlyIfStillOnTop(ctx, seqThis, cssThis))
			return;
		s_sssAbortReturn.Begin();
		PopStageSelectSceneToCssGuest(ctx, seqThis);
	}

	void FailOpenStalledSssEnterToCss(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		s_sssPeerTimeout.Reset();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLocksDirty.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_s4ssLocalCursorValid.store(false, std::memory_order_release);
		g_s4ssLocalCursorX.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorY.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorPage.store(0xFFu, std::memory_order_relaxed);
		g_postStrikeCharPick.popSssToCss.store(false, std::memory_order_release);
		uint32_t seqThis = 0u;
		uint32_t cssThis = 0u;
		bool wasInRoom = false;
		bool wasRanked = false;
		{
			std::lock_guard lk(g_mtx);
			seqThis = g_seqSceneThis;
			cssThis = g_cssSceneThis;
			wasInRoom = g_inRoomSessionMode;
			wasRanked = g_activeSetup.rankedMode;
			g_sssEnterTransition.Reset();
			g_pendingReenterStageSelectAfterCss = false;
			g_pendingBo3NextGame = false;
			g_bo3LastWinnerSlot = -1;
			g_postStrikeCharPick.active = false;
			g_postStrikeCharPick.winnerSlot = -1;
			g_postStrikeCharPick.game = 0u;
			g_postStrikeCharPick.handover = {};
			g_sssAnyonePicksCoord.Clear();
			g_sssTurnDecidedAck.Reset();
			g_sssPageSyncCrdt.Clear();
			g_hasPendingNetHandover = false;
			g_pendingNetHandover = {};
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_rankedOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedOpponentName.clear();
			g_pairedPeerEverHeardOnCss = false;
			g_pairedLastPeerRxAt = {};
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_cssMsbtRefreshPending = true;
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			SetTransientCssErrorLocked("Stage Select transition timed out - returned to CSS", 5);
		}
		const SssFailOpenTeardownPlan plan = ResolveSssFailOpenTeardownPlan(wasRanked, wasInRoom);
		if (plan.sendPeerLeaveBurstBeforeClose)
			SendS4ssPeerLeaveBurst();
		CloseS4ssSocket();
		if (plan.clearPreBuildSetup)
			g_onlineMenuTransitionState.sssPreBuildSetup.store(false, std::memory_order_release);
		if (!wasInRoom)
			g_forceClear1v1P2Panel.store(true, std::memory_order_release);
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		ClearMsbtOverride("MmelStage_49");
		ClearMsbtOverride("MmelStage_50");
		ClearMsbtOverride("MmelStage_51");
		ClearMsbtOverride("MmenButton_cmn_16");
		ClearMsbtOverride("MmenButton_cmn_19");
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::Extensions::SetRankedSssEngaged(false);
			ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
			ForGloryOnline::Extensions::ClearRankedSssSet();
			ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
			ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
		}
#endif
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			if (plan.reportRankedPeerGoneBeforeSessionEnd)
				BrawlOnlineCore::RankedOnPeerGone(false);
			BrawlOnlineCore::StageSetupEnd();
			BrawlOnlineCore::NotifyMatchSessionEnded();
		}
		if (plan.clearPostSetRankedChatAndLeave)
			ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
		if (RecoverLiveCssDirectlyIfStillOnTop(ctx, seqThis, cssThis))
			return;
		TransitionPhase(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssClear);
		s_sssAbortReturn.Begin();
		PopStageSelectSceneToCssGuest(ctx, seqThis);
	}

	static void AbortStageStrikeOnPeerTimeoutToCss(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		s_sssPeerTimeout.Reset();
		CloseS4ssSocket();
		g_onlineMenuTransitionState.sssPreBuildSetup.store(false, std::memory_order_release);
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLocksDirty.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_s4ssLocalCursorValid.store(false, std::memory_order_release);
		g_s4ssLocalCursorX.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorY.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorPage.store(0xFFu, std::memory_order_relaxed);
		g_postStrikeCharPick.popSssToCss.store(false, std::memory_order_release);
		uint32_t seqThis = 0u;
		bool wasRanked = false;
		bool wasInRoom = false;
		{
			std::lock_guard lk(g_mtx);
			seqThis = g_seqSceneThis;
			wasRanked = g_activeSetup.rankedMode;
			wasInRoom = g_inRoomSessionMode;
			g_sssEnterTransition.Reset();
			g_sssAnyonePicksCoord.Clear();
			g_sssTurnDecidedAck.Reset();
			g_sssPageSyncCrdt.Clear();
			g_hasPendingNetHandover = false;
			g_pendingNetHandover = {};
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_rankedOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedOpponentName.clear();
			g_pairedPeerEverHeardOnCss = false;
			g_pairedLastPeerRxAt = {};
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_cssMsbtRefreshPending = true;
			g_pendingReenterStageSelectAfterCss = false;
			g_pendingBo3NextGame = false;
			g_bo3LastWinnerSlot = -1;
			g_postStrikeCharPick.active = false;
			g_postStrikeCharPick.winnerSlot = -1;
			g_postStrikeCharPick.game = 0u;
			g_postStrikeCharPick.handover = {};
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			SetTransientCssErrorLocked("Opponent timed out during stage strike", 5);
		}
		g_forceClear1v1P2Panel.store(true, std::memory_order_release);
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		ClearMsbtOverride("MmelStage_49");
		ClearMsbtOverride("MmelStage_50");
		ClearMsbtOverride("MmelStage_51");
		ClearMsbtOverride("MmenButton_cmn_16");
		ClearMsbtOverride("MmenButton_cmn_19");
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
			ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
			ForGloryOnline::Extensions::SetRankedSssEngaged(false);
			ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
			ForGloryOnline::Extensions::ClearRankedSssSet();
		}
#endif
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			if (ShouldCallRankedPeerGoneOnSssTimeout(wasRanked, wasInRoom))
				BrawlOnlineCore::RankedOnPeerGone(false);
			BrawlOnlineCore::StageSetupEnd();
			BrawlOnlineCore::NotifyMatchSessionEnded();
		}
		TransitionPhase(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssClear);
		cemuLog_log(LogType::Force, "[Smash4Online] Stage strike peer timeout (!myTurn, 0s + 5s wall-clock grace) -> returning to CSS");
		s_sssAbortReturn.Begin();
		PopStageSelectSceneToCssGuest(ctx, seqThis);
	}

	bool Is4xmSssCompactHeader() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (smash4_online::plugins::mod_ruleset_v304::is_canonical_4xm_manifest(
		        ForGloryOnline::Extensions::ResolveActiveManifestSha256()))
			return true;
		if (const char* mk = std::getenv("FORGLORY_MOD_KEY"); mk && mk[0])
		{
			std::string low;
			for (const unsigned char* p = reinterpret_cast<const unsigned char*>(mk); *p; ++p)
				low.push_back((*p >= 'A' && *p <= 'Z') ? static_cast<char>(*p - 'A' + 'a') : static_cast<char>(*p));
			if (low == "vanilla" || low == "smash4" || low == "default")
				return false;
			if (low.rfind("4xm", 0) == 0)
				return true;
		}
		if (const char* md = std::getenv("FORGLORY_MOD_DIR"); md && md[0])
		{
			std::error_code ec;
			const std::filesystem::path dir(md);
			if (std::filesystem::is_directory(dir, ec))
			{
				for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
				{
					if (ec)
						break;
					if (!entry.is_regular_file(ec))
						continue;
					std::string name = entry.path().filename().string();
					for (char& ch : name)
						if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
					if (name.rfind("patch_4xm", 0) == 0 && name.size() >= 13u &&
					    name.compare(name.size() - 4u, 4u, ".asm") == 0)
						return true;
				}
			}
		}
#endif
		return false;
	}

	std::string FormatSssHeaderText(const BrawlOnlineCore::StageSetupView& ss)
	{
		if (!ss.active)
			return "Stage Select";
		if (ss.decidedStage != 0xFFFF)
			return "Stage selected!";
		if (ss.anyonePicks)
		{
			if (ss.isDoubles)
				return "2v2 - Pick a Stage";
			return ss.freePickAllStages ? "Direct 1v1 - Pick a Stage" : "Anyone Picks";
		}
		char buf[64]{};
		const char* actor = FormatSssActorSlotLabel(ss.actorSlot);
		if (ss.type == BrawlOnlineCore::StageStepType::Strike)
		{
			if (ss.myTurn)
			{
				const char* verb = ss.isStriking ? "Strike" : "Ban";
				const char* noun = ss.isStriking ? ((ss.count == 1) ? "starter" : "starters")
				                                 : ((ss.count == 1) ? "stage" : "stages");
				std::snprintf(buf, sizeof(buf), "%s: %s %u %s (%us)",
					actor, verb, static_cast<unsigned>(ss.count), noun, static_cast<unsigned>(ss.seconds));
			}
			else
			{
				const char* verb = ss.isStriking ? "strike" : "ban";
				std::snprintf(buf, sizeof(buf), "Wait for %s to %s (%us)",
					actor, verb, static_cast<unsigned>(ss.seconds));
			}
		}
		else if (ss.type == BrawlOnlineCore::StageStepType::Pick)
		{
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: Counterpick stage (%us)", actor, static_cast<unsigned>(ss.seconds));
			else
				std::snprintf(buf, sizeof(buf), "Wait for %s to pick (%us)", actor, static_cast<unsigned>(ss.seconds));
		}
		else
		{
			std::snprintf(buf, sizeof(buf), "Stage Select");
		}
		return std::string(buf);
	}

	bool IsStageInList(const std::vector<uint8_t>& list, uint8_t stageId) noexcept
	{
		return std::find(list.begin(), list.end(), stageId) != list.end();
	}


	void RefreshStageIconLocks(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis) noexcept
	{
		(void)sssThis;
		if (!g_hasLumenMcGetChild || !g_hasLumenMcSetLabel || !g_hasLumenMcGotoAndStop || !g_hasLumenMcReleaseHandle)
			return;
		const uint32_t lockHandleVa = VaLockHandleScratch();
		if (lockHandleVa == 0u || !memory_isAddressRangeAccessible(lockHandleVa, 8))
			return;
		uint32_t gridPtr = 0;
		{
			std::lock_guard lk(g_mtx);
			gridPtr = g_sssIconGridPtr;
		}
		if (gridPtr < 0x10000000u || !memory_isAddressRangeAccessible(gridPtr + 44u, 8))
			return;
		const uint32_t begin = ReadBE32(gridPtr + 44u);
		const uint32_t end = ReadBE32(gridPtr + 48u);
		if (begin < 0x10000000u || end <= begin || (end - begin) > 128u * 16u || ((end - begin) % 16u) != 0u)
			return;

		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		for (uint32_t entry = begin; entry < end; entry += 16u)
		{
			if (!memory_isAddressRangeAccessible(entry, 16u))
				break;
			const uint8_t uiStageId = ReadU8(entry);
			const bool isLegal = ss.active && (ss.freePickAllStages || IsStageInList(ss.selectable, uiStageId));
			std::memset(memory_getPointerFromVirtualOffset(lockHandleVa), 0, 8);
			PoyoBridge::CallGuest(ctx, kVaLumenMcGetChild, entry + 4u, lockHandleVa, kVaStrLock);
			if (ReadBE32(lockHandleVa) != 0u)
			{
				PoyoBridge::CallGuest(ctx, kVaLumenMcSetLabel, lockHandleVa, isLegal ? kVaStrOff : kVaStrOn);
				PoyoBridge::CallGuest(ctx, kVaLumenMcGotoAndStop, lockHandleVa);
			}
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, lockHandleVa, 2u);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}


	bool IsOmegaAllowedForStage(const BrawlOnlineCore::StageSetupView& ss, uint8_t stageId) noexcept
	{
		return IsStageOmegaAllowed(ss.freePickAllStages, ss.alternateStages, ss.omegaStages, stageId);
	}

	std::string FormatSssBarTitle(const BrawlOnlineCore::StageSetupView& ss)
	{
		if (!ss.active)
			return "Stage Select";
		if (ss.decidedStage != 0xFFFF)
			return "Stage Selected!";
		if (ss.anyonePicks)
		{
			if (ss.isDoubles)
				return "2v2 - Pick a Stage";
			return ss.freePickAllStages ? "Direct 1v1 - Pick a Stage" : "Anyone Picks";
		}
		char buf[64]{};
		const char* actor = FormatSssActorSlotLabel(ss.actorSlot);
		if (ss.type == BrawlOnlineCore::StageStepType::Strike)
		{
			const char* verb = ss.isStriking ? "Strike" : "Ban";
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: %s %u", actor, verb, static_cast<unsigned>(ss.count));
			else
				std::snprintf(buf, sizeof(buf), "Wait: %s %s %u", actor, verb, static_cast<unsigned>(ss.count));
			return buf;
		}
		if (ss.type == BrawlOnlineCore::StageStepType::Ban)
		{
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: Ban %u", actor, static_cast<unsigned>(ss.count));
			else
				std::snprintf(buf, sizeof(buf), "Wait: %s Ban %u", actor, static_cast<unsigned>(ss.count));
			return buf;
		}
		if (ss.type == BrawlOnlineCore::StageStepType::Pick)
		{
			if (ss.bayoClauseActive)
				return ss.myTurn ? "Bayo Clause: Pick any stage" : "Opponent picking any stage (Bayo Clause)";
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: Pick Stage", actor);
			else
				std::snprintf(buf, sizeof(buf), "Wait: %s Pick", actor);
			return buf;
		}
		return "Stage Select";
	}

	void FormatSssHeaderSlots(const BrawlOnlineCore::StageSetupView& ss,
	                          std::string& outTitle,
	                          std::string& outTimer)
	{
		const std::string baseTitle = FormatSssBarTitle(ss);
		if (ss.active && ss.anyonePicks)
		{
			FormatAnyonePicksHeaderSlots(
				ss.isDoubles, ss.freePickAllStages, ss.decidedStage != 0xFFFF, Is4xmSssCompactHeader(),
				outTitle, outTimer);
			return;
		}
		const std::string rawTimer = (ss.active && ss.decidedStage == 0xFFFF)
			? (std::to_string(ss.seconds) + "s")
			: "1v1";
		if (Is4xmSssCompactHeader())
		{
			// 4xM's custom stage_select.lm moves the stage preview image directly over
			// title_group/rule (MmelRule_36 + player icon). Fold the countdown cleanly
			// into MmelStage_55 on the dark upper-left canvas and blank MmelRule_36.
			outTitle = (ss.active && ss.decidedStage == 0xFFFF)
				? (baseTitle + " (" + rawTimer + ")")
				: baseTitle;
			outTimer.clear();
			return;
		}
		outTitle = baseTitle;
		outTimer = rawTimer;
	}

	void SampleLocalSssCursorFromGuest(uint32_t sssThis) noexcept
	{
		// Verified USA v304 cross_f.rpx StageSelectScene offsets:
		//   *(sssThis + 0x160) = CursorObj* (0x022462A8, 0x022448E8, 0x022451A8)
		//     +0x08 = cursorMode (0=Normal, 1=Omega, 2=MyMusic; 0x0298C948 / 0x022453D8)
		//     +0x10 = cursorX (f32 in 0..1920; 0x0298C724 / 0x03301E2C)
		//     +0x14 = cursorY (f32 in 0..1080; 0x0298C724 / 0x03301E34)
		//   *(sssThis + 0x18C) = pageIndex (u32 0..2: Normal / Extra / Custom; 0x02245168 / 0x02245690)
		if (sssThis < 0x10000000u || !memory_isAddressRangeAccessible(sssThis + 0x160u, 0x30u))
			return;
		const uint32_t pageIdx = ReadBE32(sssThis + 0x18Cu);
		const uint8_t pageByte = (pageIdx <= 2u) ? static_cast<uint8_t>(pageIdx) : 0xFFu;
		g_s4ssLocalCursorPage.store(pageByte, std::memory_order_relaxed);
		if (pageByte <= 2u && g_sssAnyonePicksActive.load(std::memory_order_acquire))
		{
			bool turned = false;
			{
				std::lock_guard lk(g_mtx);
				turned = g_sssPageSyncCrdt.ObserveLocalPage(pageByte);
			}
			if (turned)
				SendS4ssPacket();
		}

		const uint32_t cursorPtr = ReadBE32(sssThis + 0x160u);
		if (cursorPtr < 0x10000000u || !memory_isAddressRangeAccessible(cursorPtr + 0x08u, 0x30u))
			return;
		// Explicitly suppress My Music (StageFormController +0x30 = allowMyMusic) on ALL online SSS
		// so pressing Y never opens client-side My Music or stalls/desyncs online stage select.
		WriteU8(cursorPtr + 0x30u, 0u);
		uint32_t cursorMode = ReadBE32(cursorPtr + 0x08u);
		if (cursorMode == 2u)
		{
			WriteBE32(cursorPtr + 0x08u, 0u);
			cursorMode = 0u;
		}
		g_s4ssLocalIsOmega.store((cursorMode == 1u) ? 1u : 0u, std::memory_order_relaxed);

#if defined(ENABLE_4GLORY_PLUGIN)
		const bool rankedSssActive = IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive();
		const bool rankedSssReady = rankedSssActive && ForGloryOnline::Extensions::IsRankedSssSceneReadyForOverlay();
		if (!ShouldSampleLocalSssCursorForBroadcast(rankedSssActive, rankedSssReady))
		{
			g_s4ssLocalCursorValid.store(false, std::memory_order_release);
			return;
		}
		if (rankedSssActive && ForGloryOnline::Extensions::CanLocalSlotActOnRankedSss())
		{
			uint16_t hovId = 0xFFFFu;
			bool hovOmega = false;
			if (ForGloryOnline::Extensions::GetRankedSssHoveredStage(hovId, hovOmega) &&
			    hovId > 0u && hovId < 0xFFu)
			{
				const uint8_t hov8 = static_cast<uint8_t>(hovId & 0xFFu);
				const uint8_t omega8 = hovOmega ? 1u : 0u;
				g_s4ssLocalHoverStage.store(hov8, std::memory_order_relaxed);
				g_s4ssLocalIsOmega.store(omega8, std::memory_order_relaxed);
			}
		}
#endif

		const float cx = ReadBEFloat(cursorPtr + 0x10u);
		const float cy = ReadBEFloat(cursorPtr + 0x14u);
		const int16_t encX = EncodeSssCursorCoord(cx, kSssLumenWidth);
		const int16_t encY = EncodeSssCursorCoord(cy, kSssLumenHeight);
		if (encX >= 0 && encY >= 0 && !(encX == 0 && encY == 0))
		{
			g_s4ssLocalCursorX.store(encX, std::memory_order_relaxed);
			g_s4ssLocalCursorY.store(encY, std::memory_order_relaxed);
			g_s4ssLocalCursorValid.store(true, std::memory_order_release);
		}
	}

	bool ShouldFinishOnlineStageStrikeNow(uint16_t& outStage, int8_t& outForm) noexcept
	{
		if (g_sssAnyonePicksActive.load(std::memory_order_acquire))
		{
			std::lock_guard lk(g_mtx);
			if (g_sssAnyonePicksCoord.active && g_sssAnyonePicksCoord.decided && g_sssAnyonePicksCoord.readyToFinish)
			{
				outStage = g_sssAnyonePicksCoord.decidedStage;
				outForm = static_cast<int8_t>(g_sssAnyonePicksCoord.decidedForm);
				return true;
			}
			return false;
		}
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (ss.active && ss.decidedStage != 0xFFFFu)
		{
			outStage = ss.decidedStage;
			outForm = -1;
			return true;
		}
		return false;
	}

	static void SubmitAnyonePicksLocalPick(PoyoBridge::GuestHookContext& ctx,
	                                       uint32_t sssThis,
	                                       uint8_t rawStageId,
	                                       uint8_t stageForm) noexcept
	{
		uint8_t concreteStage = rawStageId;
		bool wasRandom = false;
		const auto ssForm = BrawlOnlineCore::StageSetupCurrent();
		if (concreteStage == 0u)
		{
			wasRandom = true;
			std::lock_guard lk(g_mtx);
			if (!g_directRandomStagePool.IsInitialized())
			{
				std::vector<uint16_t> fallbackPool(ssForm.selectable.begin(), ssForm.selectable.end());
				fallbackPool = FilterStagePoolByUnownedDlcStages(fallbackPool, GetLocalUnownedDlcStageMask());
				g_directRandomStagePool.Init(
					g_activeSetup.matchSeed, fallbackPool, Is4xmSssCompactHeader(), ssForm.linkedStages);
			}
			concreteStage = g_directRandomStagePool.DrawNext();
		}
		if (concreteStage == 0u || concreteStage == 0xFFu)
		{
			PlayUiSfx(ctx, 3u);
			return;
		}

		bool accepted = false;
		bool hostDecidedNow = false;
		bool hostReadyNow = false;
		uint8_t pickedBy = 0u;
		const uint8_t effForm = ResolveAnyonePicksStageForm(
			wasRandom,
			ssForm.freePickAllStages,
			ssForm.alternateStages,
			ssForm.omegaStages,
			concreteStage,
			(stageForm != 0u) ? 1u : 0u);
		{
			std::lock_guard lk(g_mtx);
			accepted = g_sssAnyonePicksCoord.SubmitLocalPick(concreteStage, effForm);
			if (accepted && g_sssAnyonePicksCoord.isHost && g_sssAnyonePicksCoord.decided)
			{
				hostDecidedNow = true;
				hostReadyNow = g_sssAnyonePicksCoord.readyToFinish;
				pickedBy = g_sssAnyonePicksCoord.pickedBySlot;
				g_activeSetup.stageForm = g_sssAnyonePicksCoord.decidedForm;
			}
		}
		if (!accepted)
			return;

		PlayUiSfx(ctx, 1u);
		if (hostDecidedNow)
		{
			(void)BrawlOnlineCore::StageSetupForceDecided(pickedBy, concreteStage);
			SendS4ssPacket();
			SendS4ssPacket();
			const auto next = BrawlOnlineCore::StageSetupCurrent();
			std::string title;
			std::string timer;
			FormatSssHeaderSlots(next, title, timer);
			UpdateSssHeaderNative(ctx, sssThis, next);
			{
				std::lock_guard lk(g_mtx);
				g_sssLastHeaderText = title;
				g_sssLastTimerText = timer;
			}
			cemuLog_log(LogType::Force, "[Smash4Online] AnyonePicks Host latched stage={} [{}] form={} random={} readyNow={}",
				static_cast<unsigned>(concreteStage), Smash4StageShortName(concreteStage),
				static_cast<unsigned>(effForm), wasRandom ? 1 : 0, hostReadyNow ? 1 : 0);
			if (hostReadyNow)
				FinishOnlineStageStrike(concreteStage, static_cast<int8_t>(effForm));
		}
		else
		{
			SendS4ssPacket();
			SendS4ssPacket();
			cemuLog_log(LogType::Force, "[Smash4Online] AnyonePicks Guest proposed stage={} [{}] form={} random={} (awaiting Host kFlagDecided)",
				static_cast<unsigned>(concreteStage), Smash4StageShortName(concreteStage),
				static_cast<unsigned>(effForm), wasRandom ? 1 : 0);
		}
	}

	void UpdateSssHeaderNative(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis, const BrawlOnlineCore::StageSetupView& ss) noexcept
	{
		std::string title;
		std::string timer;
		FormatSssHeaderSlots(ss, title, timer);
		const uint32_t titleVa = WriteMsbtPoolUtf16Be(kSssHeaderPoolSlot, title);
		const uint32_t timerVa = WriteMsbtPoolUtf16Be(kSssHeaderPoolSlot + 1u, timer);
		SetMsbtOverride("MmelStage_55", title);
		SetMsbtOverride("MmelRule_36", timer);

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];

		uint32_t hdrDoc = 0;
		uint32_t hdrTextId = 0;
		{
			std::lock_guard lk(g_mtx);
			hdrDoc = g_sssHeaderDoc;
			hdrTextId = g_sssHeaderTextId;
		}
		if (hdrDoc >= 0x10000000u && titleVa != 0u && memory_isAddressRangeAccessible(hdrDoc, 16))
			PoyoBridge::CallGuest(ctx, 0x028954F4u, hdrDoc, hdrTextId, titleVa);

		if (g_hasLumenSetTextUtf16BySlot && timerVa != 0u && sssThis >= 0x10000000u &&
		    memory_isAddressRangeAccessible(sssThis + 0x214u, 4))
		{
			const uint32_t titleGroup = ReadBE32(sssThis + 0x214u);
			if (titleGroup >= 0x10000000u && memory_isAddressRangeAccessible(titleGroup + 0x2Cu, 4))
			{
				const uint32_t lumen = ReadBE32(titleGroup + 0x2Cu);
				if (lumen >= 0x10000000u)
					PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, lumen, 30u, timerVa);
			}
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}

	static uint8_t ComputeTurnBasedSssRemotePeerMaskLocked(int localSlot) noexcept
	{
		uint8_t mask = 0u;
		const auto& hoRef = g_hasPendingNetHandover ? g_pendingNetHandover : g_activeHandover;
		if (g_hasPendingNetHandover || g_hasActiveHandover)
		{
			for (const auto& p : hoRef.players)
			{
				if (!p.isLocal && !p.isBot && p.slot >= 0 && p.slot < 4)
					mask |= static_cast<uint8_t>(1u << p.slot);
			}
		}
		else
		{
			for (int s = 0; s < 4; ++s)
			{
				if (s != localSlot && g_activeSetup.players[s].active && !g_activeSetup.players[s].isCpu)
					mask |= static_cast<uint8_t>(1u << s);
			}
		}
		if (localSlot >= 0 && localSlot < 4)
			mask &= static_cast<uint8_t>(~(1u << localSlot));
		return mask;
	}

	// #300/#275: Arm non-blocking bounded decided-stage ACK wait (50ms spaced S4SS retransmits up to
	// 600ms until peer returns kS4ssFlagDecidedAck) and optional ~500ms selected-stage highlight beat
	// before leaving SSS. Returns true only when safe to finish immediately.
	static bool ArmTurnBasedDecidedAckOrFinishImmediately(
		uint16_t stageId,
		int8_t stageForm,
		bool localDecided,
		uint64_t minDisplayBeatMs = 0ull) noexcept
	{
		if (!localDecided && minDisplayBeatMs == 0ull)
			return true;
		const uint64_t nowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		bool shouldSendInitial = false;
		bool canFinishNow = false;
		const auto ssCur = BrawlOnlineCore::StageSetupCurrent();
		{
			std::lock_guard lk(g_mtx);
			const auto& hoRef = g_hasPendingNetHandover ? g_pendingNetHandover : g_activeHandover;
			const int localSlot = std::clamp(hoRef.localSlot, 0, 3);
			const uint8_t peerMask = localDecided ? ComputeTurnBasedSssRemotePeerMaskLocked(localSlot) : 0u;
			const uint8_t effForm = ResolveDecidedStageForm(
				ssCur.freePickAllStages,
				ssCur.alternateStages,
				ssCur.omegaStages,
				static_cast<uint8_t>(stageId & 0xFFu),
				g_activeSetup.stageForm,
				stageForm);
			g_activeSetup.stageForm = effForm;
			if (peerMask == 0u && minDisplayBeatMs == 0ull)
			{
				g_sssTurnDecidedAck.Reset();
				canFinishNow = true;
			}
			else
			{
				const uint64_t maxWaitMs = localDecided
					? TurnBasedSssDecidedAckState::kDefaultMaxWaitMs
					: std::max<uint64_t>(minDisplayBeatMs, 550ull);
				if (!g_sssTurnDecidedAck.active || g_sssTurnDecidedAck.decidedStage != stageId)
				{
					g_sssTurnDecidedAck.Arm(
						static_cast<uint8_t>(localSlot),
						peerMask,
						stageId,
						effForm,
						nowMs,
						localDecided,
						maxWaitMs,
						TurnBasedSssDecidedAckState::kDefaultResendIntervalMs,
						minDisplayBeatMs);
					(void)g_sssTurnDecidedAck.ShouldSendNow(nowMs);
					shouldSendInitial = true;
				}
			}
		}
		if (shouldSendInitial)
			SendS4ssPacket();
		return canFinishNow;
	}

	static bool TickTurnBasedDecidedAckAndFinish(uint16_t& outStage, int8_t& outForm) noexcept
	{
		const uint64_t nowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		bool isActive = false;
		bool shouldSend = false;
		bool shouldFinish = false;
		uint16_t stageId = 0xFFFFu;
		uint8_t stageForm = 0u;
		bool allAcked = false;
		uint64_t elapsedMs = 0ull;
		{
			std::lock_guard lk(g_mtx);
			if (!g_sssTurnDecidedAck.active)
				return false;
			isActive = true;
			shouldFinish = g_sssTurnDecidedAck.ShouldFinishNow(nowMs);
			if (shouldFinish)
			{
				stageId = g_sssTurnDecidedAck.decidedStage;
				stageForm = g_sssTurnDecidedAck.decidedForm;
				allAcked = g_sssTurnDecidedAck.AllPeersAcked();
				elapsedMs = (nowMs >= g_sssTurnDecidedAck.startMs) ? (nowMs - g_sssTurnDecidedAck.startMs) : 0ull;
				g_sssTurnDecidedAck.Reset();
			}
			else
			{
				shouldSend = g_sssTurnDecidedAck.ShouldSendNow(nowMs);
			}
		}
		if (shouldSend)
			SendS4ssPacket();
		if (shouldFinish && stageId != 0xFFFFu)
		{
			cemuLog_log(LogType::Force,
				"[Smash4S4SS] Turn-based decided-stage ACK wait finished (stage={}, form={}, acked={}, waitMs={})",
				static_cast<unsigned>(stageId), static_cast<unsigned>(stageForm),
				allAcked ? 1 : 0, static_cast<unsigned long long>(elapsedMs));
			outStage = stageId;
			outForm = static_cast<int8_t>(stageForm);
			return true;
		}
		(void)isActive;
		return false;
	}

	void FinishOnlineStageStrike(uint16_t decidedStage, int8_t decidedStageForm)
	{
		if (!g_inOnlineStageStrike.exchange(false, std::memory_order_acq_rel))
			return;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			// Disengage live SSS hooks/overlay immediately while keeping strike DSR history intact
			// across Bo3/Bo5 games (full ClearRankedSssSet runs when the set concludes or aborts).
			ForGloryOnline::Extensions::SetRankedSssEngaged(false);
			ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
		}
#endif
		// Courtesy packet before closing UDP socket (after bounded ACK wait / spaced retransmits).
		SendS4ssPacket();
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLocksDirty.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_s4ssLocalCursorValid.store(false, std::memory_order_release);
		g_s4ssLocalCursorX.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorY.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorPage.store(0xFFu, std::memory_order_relaxed);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		s_sssAbortReturn.Reset();
		// CRITICAL: Always close "S4SS" UDP socket BEFORE GekkoNet binds ho.localPort!
		CloseS4ssSocket();
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		ClearMsbtOverride("MmelStage_49");
		ClearMsbtOverride("MmelStage_50");
		ClearMsbtOverride("MmelStage_51");
		ClearMsbtOverride("MmenButton_cmn_16");
		ClearMsbtOverride("MmenButton_cmn_19");

		bool hasHo = false;
		bool inRoomNow = false;
		int prevWinnerSlot = -1;
		bool isDesyncReplay = false;
		BrawlOnlineCore::MatchHandover ho{};
		MatchSetup setup{};
		const auto ssNow = BrawlOnlineCore::StageSetupCurrent();
		{
			std::lock_guard lk(g_mtx);
			g_sssAnyonePicksCoord.Clear();
			g_sssTurnDecidedAck.Reset();
			g_sssPageSyncCrdt.Clear();
			inRoomNow = g_inRoomSessionMode;
			prevWinnerSlot = g_bo3LastWinnerSlot;
			isDesyncReplay = g_desyncDetectedInGame;
			hasHo = g_hasPendingNetHandover;
			if (hasHo)
			{
				ho = g_pendingNetHandover;
				g_hasPendingNetHandover = false;
				g_activeHandover = ho;
				g_hasActiveHandover = true;
			}
			g_activeSetup.stageId = static_cast<uint8_t>(decidedStage);
			g_activeSetup.stageForm = ResolveDecidedStageForm(
				ssNow.freePickAllStages,
				ssNow.alternateStages,
				ssNow.omegaStages,
				static_cast<uint8_t>(decidedStage & 0xFFu),
				g_activeSetup.stageForm,
				decidedStageForm);
			setup = g_activeSetup;
		}
		uint32_t activeHumanCount = 0u;
		for (const auto& p : setup.players)
		{
			if (p.active && !p.isCpu)
				++activeHumanCount;
		}
		if (hasHo && ShouldEnterPostStrikeBo3CharCounterpick(
		                 setup.rankedMode, inRoomNow, ssNow.game, prevWinnerSlot, isDesyncReplay, activeHumanCount))
		{
			const uint64_t nextSeed = ComputeBo3NextGameMatchSeed(
				Fnv1a64(ho.matchId), ssNow.game, setup.stageId, setup.stageForm);
			{
				std::lock_guard lk(g_mtx);
				g_activeSetup.matchSeed = nextSeed;
				g_postStrikeCharPick.active = true;
				g_postStrikeCharPick.winnerSlot = prevWinnerSlot;
				g_postStrikeCharPick.game = ssNow.game;
				g_postStrikeCharPick.handover = ho;
			}
			g_postStrikeCharPick.popSssToCss.store(true, std::memory_order_release);
			BumpFilterSnapEpoch();
			TransitionPhase(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssBo3Next);
			cemuLog_log(LogType::Force,
				"[Smash4Online] {} Bo3 Game {} stage={} [{}] form={} decided -> returning to CSS for winner-first character counterpick (winnerSlot={})",
				setup.rankedMode ? "Ranked" : "Room",
				ssNow.game, decidedStage, Smash4StageShortName(static_cast<uint8_t>(decidedStage)),
				static_cast<unsigned>(setup.stageForm), prevWinnerSlot);
			{
				const std::string fields =
					std::string("{\"stage\":") + std::to_string(static_cast<unsigned>(decidedStage)) +
					",\"stage_name\":" + ForGloryOnline::Hygiene::JsonEscapeString(Smash4StageShortName(static_cast<uint8_t>(decidedStage))) +
					",\"form\":" + std::to_string(static_cast<unsigned>(setup.stageForm)) +
					",\"game\":" + std::to_string(static_cast<unsigned>(ssNow.game)) +
					",\"winner_slot\":" + std::to_string(prevWinnerSlot) +
					",\"bo3_char_counterpick\":true}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"sss_confirm",
					Rollback::GetBootSwapCount(),
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
			return;
		}
		if (hasHo && !isDesyncReplay && ssNow.game >= 2u)
		{
			const uint64_t nextSeed = ComputeBo3NextGameMatchSeed(
				Fnv1a64(ho.matchId), ssNow.game, setup.stageId, setup.stageForm);
			{
				std::lock_guard lk(g_mtx);
				g_activeSetup.matchSeed = nextSeed;
			}
			setup.matchSeed = nextSeed;
		}
		cemuLog_log(LogType::Force, "[Smash4Online] Stage Strike COMPLETE -> decidedStage={} [{}] form={} (hasNetHandover={}) - launching match!",
			decidedStage, Smash4StageShortName(static_cast<uint8_t>(decidedStage)),
			static_cast<unsigned>(setup.stageForm), hasHo ? 1 : 0);
		{
			const std::string fields =
				std::string("{\"stage\":") + std::to_string(static_cast<unsigned>(decidedStage)) +
				",\"stage_name\":" + ForGloryOnline::Hygiene::JsonEscapeString(Smash4StageShortName(static_cast<uint8_t>(decidedStage))) +
				",\"form\":" + std::to_string(static_cast<unsigned>(setup.stageForm)) +
				",\"has_handover\":" + (hasHo ? "true" : "false") + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"sss_confirm",
				Rollback::GetBootSwapCount(),
				GetCurrentSceneName(),
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}

		if (hasHo)
		{
			PublishRollbackSlotPadTypesFromSetup(setup);
			const auto slotPadTypes = ExtractSlotPadTypesFromSetup(setup);
			const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
#if defined(ENABLE_4GLORY_PLUGIN)
			(void)StampLocalHandshakeSetupKeyBlobForLaunch(setup, ho.localSlot, gcMask);
#endif
			if (auto err = ConfigureGameplayNetForActiveEngine(ho, gcMask, &slotPadTypes))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Post-strike netplay configure failed: {}", *err);
				BrawlOnlineCore::NotifyMatchSessionEnded();
				TransitionPhase(MatchLifecyclePhase::CssInteractive);
				return;
			}
			// Adopt persistent pre-match relay / start fresh NAT punch immediately when S4SS
			// completes (0ms unbind gap before BattleScene loads; #278/#280).
			if (setup.startNetSession && !Rollback::IsNetConnected())
				(void)Rollback::StartPreMatchAsync(30000);
		}
		RequestMatchLaunch(setup);
	}

	PoyoBridge::GuestHookAction HookStageSelectCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const bool striking = g_inOnlineStageStrike.load(std::memory_order_acquire);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		s_sssAbortReturn.Reset();
		{
			std::lock_guard lk(g_mtx);
			++g_stageSelectCtorHits;
			g_lastObservedStageId = ReadU8(kVaCssSelectionBlock + kCssStageBlockOff);
			g_sssSceneThis = ctx.gpr[3];
			g_sssLastHeaderText.clear();
			g_sssDumpedStageTable = false;
			g_sssBottomBarHiddenCount = 0u;
			s_sssPeerTimeout.Reset();
			if (striking)
				g_currentScene = "StageSelectScene";
		}
		if (striking)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			const bool rankedPluginOwnsHeader = IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive();
#else
			const bool rankedPluginOwnsHeader = false;
#endif
			if (!rankedPluginOwnsHeader)
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				std::string title;
				std::string timer;
				FormatSssHeaderSlots(ss, title, timer);
				SetMsbtOverride("MmelStage_55", title);
				SetMsbtOverride("MmelRule_36", timer);
			}
			g_sssLocksDirty.store(true, std::memory_order_release);
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] StageSelectScene::ctor (0x0223FE40) entered (hits={}, striking={})",
			g_stageSelectCtorHits, striking ? 1 : 0);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageSelectInit(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t sssThis = ctx.gpr[3];
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_sssSceneThis = sssThis;
			if (g_inOnlineStageStrike.load(std::memory_order_acquire))
				g_currentScene = "StageSelectScene";
		}
		g_sssLifecycle.store(SssSceneLifecycle::Live, std::memory_order_release);
		if (g_inOnlineStageStrike.load(std::memory_order_acquire) && BrawlOnlineCore::IsAvailable())
		{
			BrawlOnlineCore::StageSetupRefreshStepTimer();
			s_sssPeerTimeout.Reset();
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			PoyoBridge::GuestHookAction extAct{};
			if (ForGloryOnline::Extensions::TryHandleRankedSssHook(kVaStageSelectV11Init, ctx, extAct))
				return extAct;
		}
#endif
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageSelectFinalize(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t sssThis = ctx.gpr[3];
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		s_sssAbortReturn.Reset();
		// Preserve AwaitingState2* across the dying SSS's v15_Finalize so EnterState2 still re-engages RankedSss.
		const SssSceneLifecycle curLc = g_sssLifecycle.load(std::memory_order_acquire);
		if (curLc == SssSceneLifecycle::Live)
			g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			if (g_sssSceneThis == sssThis || sssThis == 0u)
			{
				g_sssSceneThis = 0u;
				g_sssIconGridPtr = 0u;
			}
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			PoyoBridge::GuestHookAction extAct{};
			if (ForGloryOnline::Extensions::TryHandleRankedSssHook(kVaStageSelectV15Finalize, ctx, extAct))
				return extAct;
		}
#endif
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookEnterState2(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const SssSceneLifecycle prevLc = g_sssLifecycle.exchange(SssSceneLifecycle::Inactive, std::memory_order_acq_rel);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_cssSceneThis = 0u;
			g_onCssLive = false;
			g_sssEnterTransition.MarkEnterState2Seen(Smash4MonotonicNowMs());
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (prevLc == SssSceneLifecycle::AwaitingState2ReengageRanked && IsForGloryMode())
			ForGloryOnline::Extensions::SetRankedSssEngaged(true);
#else
		(void)prevLc;
#endif
		cemuLog_log(LogType::Force, "[Smash4Online] EnterState2_StageSelect (0x02176FF0) entered (seqThis=0x{:08x}, striking={})",
			ctx.gpr[3], g_inOnlineStageStrike.load(std::memory_order_acquire) ? 1 : 0);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookShouldEnterStageSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			ctx.gpr[3] = 1u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageIconGridSetup(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t gridPtr = ctx.gpr[3];
		const uint32_t vecPtr = ctx.gpr[6];
		{
			std::lock_guard lk(g_mtx);
			g_sssIconGridPtr = gridPtr;
		}
		if (vecPtr >= 0x10000000u && memory_isAddressRangeAccessible(vecPtr + 4u, 8))
		{
			const uint32_t begin = ReadBE32(vecPtr + 4u);
			const uint32_t end = ReadBE32(vecPtr + 8u);
			if (begin >= 0x10000000u && end > begin && (end - begin) <= 128u)
			{
				std::string ids;
				for (uint32_t i = 0; i < (end - begin); ++i)
				{
					if (i) ids += ",";
					ids += std::to_string(ReadU8(begin + i));
				}
				cemuLog_log(LogType::Force, "[Smash4Online] StageIconGrid::setupIcons (grid=0x{:08x} n={}) uiStageIds: [{}]",
					gridPtr, end - begin, ids);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageParamGetMaxPlayers(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t uiStageId = ctx.gpr[4];
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
		{
			const bool inPool = (uiStageId < 256u) &&
				ForGloryOnline::Extensions::IsStageInRankedSssPool(static_cast<uint16_t>(uiStageId));
			ctx.gpr[3] = inPool ? 8u : 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
#endif
		if (g_logMsbtLabels)
		{
			std::lock_guard lk(g_mtx);
			if (g_sssLoggedMaxPIds.size() < 80 && g_sssLoggedMaxPIds.insert(uiStageId).second)
				cemuLog_log(LogType::Force, "[Smash4Online] StageParamMgr::getMaxPlayers queried uiStageId={}", uiStageId);
		}
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active || ss.freePickAllStages)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const bool isLegal = (uiStageId < 256u) && IsStageInList(ss.selectable, static_cast<uint8_t>(uiStageId));
		ctx.gpr[3] = isLegal ? 8u : 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookStageSelectCanSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ShouldSuppressStageSelectInputWhileReturning(
		        s_sssAbortReturn.IsSuppressingStageSelect(), g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			PoyoBridge::GuestHookAction extAct{};
			if (ForGloryOnline::Extensions::TryHandleRankedSssHook(0x02245840u, ctx, extAct))
				return extAct;
		}
#endif
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t uiStageId = ctx.gpr[4];
		const uint32_t isNormal = ctx.gpr[5]; // verified in sub_022464EC / sub_02245BCC: 1 = Normal, 0 = Omega
		g_s4ssLocalHoverStage.store(static_cast<uint8_t>(uiStageId & 0xFFu), std::memory_order_relaxed);
		g_s4ssLocalIsOmega.store(isNormal == 0u ? 1u : 0u, std::memory_order_relaxed);
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		const uint8_t localUnownedDlcStages = GetLocalUnownedDlcStageMask();
		const bool blockedByLocalDlc =
			(uiStageId != 0u) && (uiStageId < 256u) &&
			IsStageUnownedByDlcMask(static_cast<uint16_t>(uiStageId), localUnownedDlcStages);
		if (ss.active && ss.freePickAllStages)
		{
			const bool ok = ss.myTurn && (uiStageId < 255u) && !blockedByLocalDlc;
			ctx.gpr[3] = ok ? 1u : 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		const bool allowForm = (isNormal != 0u) ||
			((uiStageId < 256u) && IsOmegaAllowedForStage(ss, static_cast<uint8_t>(uiStageId)));
		const bool isDsr = (uiStageId < 256u) && IsStageInList(ss.dsrLocked, static_cast<uint8_t>(uiStageId));
		const bool isRandomInAnyone = ss.anyonePicks && (uiStageId == 0u);
		const bool ok = ss.active && ss.myTurn && allowForm && !isDsr && !blockedByLocalDlc &&
		                (isRandomInAnyone || ((uiStageId < 256u) && IsStageInList(ss.selectable, static_cast<uint8_t>(uiStageId))));
		ctx.gpr[3] = ok ? 1u : 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookStageSelectDecideStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ShouldSuppressStageSelectInputWhileReturning(
		        s_sssAbortReturn.IsSuppressingStageSelect(), g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)))
			return PoyoBridge::GuestHookAction::Return;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			PoyoBridge::GuestHookAction extAct{};
			if (ForGloryOnline::Extensions::TryHandleRankedSssHook(0x02245B18u, ctx, extAct))
				return extAct;
		}
#endif
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t sssThis = ctx.gpr[3];
		const uint8_t stageId = static_cast<uint8_t>(ctx.gpr[4] & 0xFFu);
		const uint8_t isNormal = static_cast<uint8_t>(ctx.gpr[5] & 0xFFu); // 1 = Normal, 0 = Omega
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return PoyoBridge::GuestHookAction::RunOriginal;
		uint16_t readyStage = 0xFFFFu;
		int8_t readyForm = -1;
		if (ShouldFinishOnlineStageStrikeNow(readyStage, readyForm))
		{
			FinishOnlineStageStrike(readyStage, readyForm);
			return PoyoBridge::GuestHookAction::Return;
		}
		if (ss.anyonePicks)
		{
			const bool isRandomTile = (stageId == 0u);
			const bool blockedByLocalDlc =
				!isRandomTile && IsStageUnownedByDlcMask(stageId, GetLocalUnownedDlcStageMask());
			const bool allowStage = !blockedByLocalDlc && (ss.freePickAllStages
				? (stageId < 255u)
				: (isRandomTile || IsStageInList(ss.selectable, stageId)));
			const bool allowForm = (isNormal != 0u) || ss.freePickAllStages ||
			                       (isRandomTile ? ss.alternateStages : IsOmegaAllowedForStage(ss, stageId));
			if (!allowStage || !allowForm)
			{
				{
					std::lock_guard lk(g_mtx);
					++g_sssIllegalClickRejects;
				}
				PlayUiSfx(ctx, 3u);
				return PoyoBridge::GuestHookAction::Return;
			}
			const uint8_t pickedForm = (isNormal == 0u) ? 1u : 0u;
			SubmitAnyonePicksLocalPick(ctx, sssThis, stageId, pickedForm);
			return PoyoBridge::GuestHookAction::Return;
		}
		if (ss.decidedStage != 0xFFFF)
		{
			FinishOnlineStageStrike(ss.decidedStage);
			return PoyoBridge::GuestHookAction::Return;
		}
		const bool isRandomTile = ss.freePickAllStages && (stageId == 0u);
		const bool blockedByLocalDlc =
			!isRandomTile && IsStageUnownedByDlcMask(stageId, GetLocalUnownedDlcStageMask());
		const bool allowForm = (isNormal != 0u) || IsOmegaAllowedForStage(ss, stageId);
		const bool isDsr = !isRandomTile && IsStageInList(ss.dsrLocked, stageId);
		const bool stageAllowed = !blockedByLocalDlc && (ss.freePickAllStages ? (stageId < 255u) : IsStageInList(ss.selectable, stageId));
		const bool isLegal = ss.myTurn && allowForm && !isDsr && stageAllowed;
		if (!isLegal)
		{
			{
				std::lock_guard lk(g_mtx);
				++g_sssIllegalClickRejects;
				if (isDsr)
					SetTransientCssErrorLocked("Locked by DSR", 2);
			}
			cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene::decideStage REJECTED (stage={} isNormal={} dsr={} myTurn={} rejects={})",
				static_cast<unsigned>(stageId), static_cast<unsigned>(isNormal), isDsr ? 1 : 0, ss.myTurn ? 1 : 0, g_sssIllegalClickRejects);
			PlayUiSfx(ctx, 3u); // error SFX
			return PoyoBridge::GuestHookAction::Return;
		}
		uint8_t chosenStage = stageId;
		if (isRandomTile)
		{
			std::lock_guard lk(g_mtx);
			if (!g_directRandomStagePool.IsInitialized())
			{
				std::vector<uint16_t> fallbackPool(ss.selectable.begin(), ss.selectable.end());
				fallbackPool = FilterStagePoolByUnownedDlcStages(fallbackPool, GetLocalUnownedDlcStageMask());
				g_directRandomStagePool.Init(
					g_activeSetup.matchSeed, fallbackPool, Is4xmSssCompactHeader(), ss.linkedStages);
			}
			chosenStage = g_directRandomStagePool.DrawNext();
			if (chosenStage == 0u || chosenStage == 0xFFu)
				chosenStage = 1u;
		}
		const uint8_t pickedForm = ResolveAnyonePicksStageForm(
			isRandomTile,
			ss.freePickAllStages, ss.alternateStages, ss.omegaStages, chosenStage,
			(isNormal == 0u) ? 1u : 0u);
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup.stageForm = pickedForm;
		}
		g_s4ssLocalIsOmega.store(pickedForm, std::memory_order_relaxed);
		if (!BrawlOnlineCore::StageSetupAct(chosenStage))
		{
			PlayUiSfx(ctx, 3u);
			return PoyoBridge::GuestHookAction::Return;
		}
		SendS4ssPacket();
		PlayUiSfx(ctx, 1u); // confirm SFX
		RefreshStageIconLocks(ctx, sssThis);
		const auto next = BrawlOnlineCore::StageSetupCurrent();
		std::string title;
		std::string timer;
		FormatSssHeaderSlots(next, title, timer);
		UpdateSssHeaderNative(ctx, sssThis, next);
		{
			std::lock_guard lk(g_mtx);
			g_sssLastHeaderText = title;
			g_sssLastTimerText = timer;
		}
		cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene::decideStage ACCEPTED strike/pick stage={} (remaining={}, decided={})",
			static_cast<unsigned>(stageId), next.selectable.size(), next.decidedStage);
		if (next.decidedStage != 0xFFFF)
			FinishOnlineStageStrike(next.decidedStage);
		return PoyoBridge::GuestHookAction::Return;
	}

	// Offline Local Random Stage Switch family-weighted selector (USA v304 StageRandom::PickRandomStage
	// at 0x030197FC): applies active ModRulesetConfig::ranked_linked_stages over live appState Random
	// Stage Switch masks (Mask A +0xF4 Normal / Mask B +0x104 Omega), honoring all user toggles,
	// unlocked/DLC state, and player-count limits while skipping online/replay/spectate/custom stages.
	PoyoBridge::GuestHookAction HookStageRandomPickStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const bool isReplayNow = Rollback::IsReplayPlaybackActive();
		const bool isSpectateEnabled = Smash4Spectate::IsEnabled();
		const bool isSpectatePlayback = Smash4Spectate::IsActiveMatchPlayback();
		if (ShouldBypassOfflineRandomStageHook(
		        g_inOnlineStageStrike.load(std::memory_order_acquire),
		        ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
		        IsCliReplayModeEnabled(),
		        isReplayNow,
		        isSpectateEnabled,
		        isSpectatePlayback,
		        false,
		        false,
		        false))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t checkMin20 = ctx.gpr[5];
		if (checkMin20 != 0u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		// Read live retail GlobalModeId (0x104882A8, appState + 0x68): Training Mode is 11u
		// (SingleTrainingSeqCtrlScene -> CharacterSelectTrainingScene -> StageSelectScene -> MeleeScene),
		// whereas Local VS Smash is 0x01 (4P), 0x31 (49 Special), or 0x32 (50 8P).
		const uint32_t liveGlobalMode = memory_isAddressRangeAccessible(kVaGlobalModeId, 4u)
			? ReadBE32(kVaGlobalModeId)
			: ForGloryOnline::Hygiene::kGlobalModeLocal4pSmash;
		{
			std::lock_guard lk(g_mtx);
			if (ShouldBypassOfflineRandomStageHook(
			        false, false, false, false, false, false,
			        g_onlineCssSession, g_inRoomSessionMode, g_hasActiveHandover,
			        ForGloryOnline::Hygiene::IsTrainingModeScene(g_currentScene),
			        liveGlobalMode))
				return PoyoBridge::GuestHookAction::RunOriginal;
		}

		const bool isNormal = (ctx.gpr[3] != 0u);
		const uint32_t playerCount = ctx.gpr[4];
		constexpr uint32_t kAppStateVa = 0x10488240u;
		const uint32_t switchMaskVa = kAppStateVa + (isNormal ? 0xF4u : 0x104u);
		const uint32_t histMaskVa = kAppStateVa + (isNormal ? 0xA4u : 0xB4u);
		if (!memory_isAddressRangeAccessible(switchMaskVa, 16u) ||
		    !memory_isAddressRangeAccessible(histMaskVa, 16u) ||
		    !memory_isAddressRangeAccessible(0x102F7188u, 4u) ||
		    !memory_isAddressRangeAccessible(0x1034069Cu, 4u))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t stageDataMgrPtr = ReadBE32(0x102F7188u);
		const uint32_t stageUnlockMgrPtr = ReadBE32(0x1034069Cu);
		if (stageDataMgrPtr < 0x10000000u || stageUnlockMgrPtr < 0x10000000u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		std::array<uint32_t, 4> switchMask{};
		std::array<uint32_t, 4> histMask{};
		uint32_t histSwitchOverlap = 0u;
		for (size_t i = 0u; i < 4u; ++i)
		{
			switchMask[i] = ReadBE32(switchMaskVa + static_cast<uint32_t>(i * 4u));
			histMask[i] = ReadBE32(histMaskVa + static_cast<uint32_t>(i * 4u));
			histSwitchOverlap |= (switchMask[i] & histMask[i]);
		}

		const std::vector<uint8_t> switchIds =
			smash4_online::extract_stage_ids_from_ram_mask(switchMask, smash4_online::kDefaultOfflineMaxStageId);
		if (switchIds.empty())
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const uint32_t savedR6 = ctx.gpr[6];

		// Keep retail's played-stage history mask non-empty when exhausted so custom-stage
		// probability computation in StageSelectScene::decideStage (0x0301A598) never sees 0.
		if (histSwitchOverlap == 0u)
			(void)PoyoBridge::CallGuest(ctx, 0x02FFB76Cu, kAppStateVa, isNormal ? 1u : 0u);

		std::vector<uint8_t> candidates;
		candidates.reserve(switchIds.size());
		for (uint8_t sid : switchIds)
		{
			const uint32_t internalId =
				PoyoBridge::CallGuest(ctx, 0x030A89CCu, stageDataMgrPtr + 4u, static_cast<uint32_t>(sid), 1u) & 0xFFu;
			if (internalId == 0xFFu)
				continue;
			const uint32_t vsValid =
				PoyoBridge::CallGuest(ctx, 0x0301BA8Cu, internalId, 4u);
			if (vsValid == 0u)
				continue;
			const uint32_t unlocked =
				PoyoBridge::CallGuest(ctx, 0x02948858u, stageUnlockMgrPtr + 4u, static_cast<uint32_t>(sid));
			if (unlocked == 0u)
				continue;
			const uint32_t maxPlayers =
				PoyoBridge::CallGuest(ctx, 0x030A9354u, stageDataMgrPtr + 4u, static_cast<uint32_t>(sid), isNormal ? 1u : 0u);
			if (maxPlayers < playerCount)
				continue;
			candidates.push_back(sid);
		}

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
		ctx.gpr[6] = savedR6;

		if (candidates.empty())
			return PoyoBridge::GuestHookAction::RunOriginal;

		std::vector<std::vector<uint8_t>> rawLinkedStages;
		std::vector<uint8_t> omegaStages;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			rawLinkedStages = ForGloryOnline::Extensions::GetActiveModRulesetLinkedStages();
			omegaStages = ForGloryOnline::Extensions::GetActiveModRulesetOmegaStages();
		}
		else
#endif
		if (!Is4xmSssCompactHeader())
		{
			rawLinkedStages = { { 1u, 48u }, { 2u, 43u, 31u, 49u } };
			omegaStages = { 43u, 31u, 49u };
		}
		const std::vector<std::vector<uint8_t>> linkedStages =
			ScopeOfflineRandomLinkedStages(isNormal, rawLinkedStages, omegaStages);

		uint64_t freshSeed = static_cast<uint64_t>(SteadyNowMs()) ^ (isNormal ? 0x4E4F524D414C01ULL : 0x4F4D4547410002ULL);
		if (memory_isAddressRangeAccessible(0x105759D0u, 16u))
		{
			const uint64_t r0 = ReadBE32(0x105759D0u);
			const uint64_t r1 = ReadBE32(0x105759D4u);
			const uint64_t r2 = ReadBE32(0x105759D8u);
			const uint64_t r3 = ReadBE32(0x105759DCu);
			freshSeed ^= ((r0 << 32u) | r1) ^ ((r2 << 32u) | r3);
		}

		uint8_t picked = smash4_online::kNoStageId;
		{
			std::lock_guard lk(g_mtx);
			picked = g_offlineRandomStageSelector.draw(isNormal, candidates, linkedStages, freshSeed);
		}
		if (picked == 0u || picked == smash4_online::kNoStageId)
			return PoyoBridge::GuestHookAction::RunOriginal;

		ctx.gpr[3] = static_cast<uint32_t>(picked);
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookStageSelectBlockCancel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ShouldSuppressStageSelectInputWhileReturning(
		        s_sssAbortReturn.IsSuppressingStageSelect(), g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			PoyoBridge::GuestHookAction extAct{};
			const uint32_t hookVa = ctx.pc ? *ctx.pc : 0u;
			if (hookVa != 0u && ForGloryOnline::Extensions::TryHandleRankedSssHook(hookVa, ctx, extAct))
				return extAct;
		}
#endif
		if (g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void HideSssNativeChrome(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis,
	                         bool hideWholeBtnGroup, bool hideRuleOn4xm = false,
	                         bool hideCustomTab = false) noexcept
	{
		++g_sssBottomBarHiddenCount;
		const bool hideSssNow = (g_sssBottomBarHiddenCount <= 30u || (g_sssBottomBarHiddenCount % 15u) == 0u);
		const uint32_t childNameVa = VaSssChildNameScratch();
		const uint32_t handleVa = VaSssHandleScratch();
		const uint32_t rootHandleVa = VaSssRootHandleScratch();
		if (!(hideSssNow && g_hasLumenMcSetVisible && g_hasLayoutGetMovieClip && g_hasLumenMcReleaseHandle &&
		      sssThis >= 0x10000000u &&
		      childNameVa != 0u && memory_isAddressRangeAccessible(childNameVa, 32u) &&
		      handleVa != 0u && memory_isAddressRangeAccessible(handleVa, 8u) &&
		      memory_isAddressRangeAccessible(sssThis + 0x214u, 4u)))
		{
			return;
		}
		const uint32_t layoutUi = ReadBE32(sssThis + 0x214u);
		if (layoutUi < 0x10000000u)
			return;

		const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
		static constexpr const char* kAllHideNames[5] = {
			"btn_group", "btn_group_eight", "btn_group_mymusic",
			"return_btn", "return_btn_2"
		};
		static constexpr const char* kReturnOnlyHideNames[3] = {
			"btn_group_mymusic", "return_btn", "return_btn_2"
		};
		const char* const* hideList = hideWholeBtnGroup ? kAllHideNames : kReturnOnlyHideNames;
		const size_t hideListCount = hideWholeBtnGroup ? 5u : 3u;
		for (size_t i = 0u; i < hideListCount; ++i)
		{
			const char* name = hideList[i];
			char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(childNameVa));
			std::memset(nmDst, 0, 32u);
			std::strncpy(nmDst, name, 31u);
			std::memset(memory_getPointerFromVirtualOffset(handleVa), 0, 8u);
			PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, handleVa, childNameVa);
			if (ReadBE32(handleVa) != 0u)
				PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, handleVa, 0u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, handleVa, 2u);
		}
		if (g_hasLumenMcGetChildByPath && rootHandleVa != 0u && memory_isAddressRangeAccessible(rootHandleVa, 8u))
		{
			char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(childNameVa));
			// In 2-Page Free-Pick mode (Direct / Free-Play Rooms), hide ONLY btn_group/btn_3
			// (Custom Stages tab) while keeping btn_1 ("Legal"), btn_2 ("All Stages"), X Omega, and Random!
			if (!hideWholeBtnGroup && hideCustomTab)
			{
				std::memset(nmDst, 0, 32u);
				std::strncpy(nmDst, "btn_group", 31u);
				std::memset(memory_getPointerFromVirtualOffset(rootHandleVa), 0, 8u);
				PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, rootHandleVa, childNameVa);
				if (ReadBE32(rootHandleVa) != 0u)
				{
					std::memset(nmDst, 0, 32u);
					std::strncpy(nmDst, "btn_3", 31u);
					std::memset(memory_getPointerFromVirtualOffset(handleVa), 0, 8u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, handleVa, rootHandleVa, childNameVa);
					if (ReadBE32(handleVa) != 0u)
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, handleVa, 0u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, handleVa, 2u);
				}
				PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, rootHandleVa, 2u);
			}
			std::memset(nmDst, 0, 32u);
			std::strncpy(nmDst, "title_group", 31u);
			std::memset(memory_getPointerFromVirtualOffset(rootHandleVa), 0, 8u);
			PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, rootHandleVa, childNameVa);
			if (ReadBE32(rootHandleVa) != 0u)
			{
				const bool hideRuleSlot = (hideWholeBtnGroup || hideRuleOn4xm) && Is4xmSssCompactHeader();
				static constexpr const char* kRetNames[3] = { "return_btn", "return_btn_2", "rule" };
				const size_t hideCount = hideRuleSlot ? 3u : 2u;
				for (size_t i = 0u; i < hideCount; ++i)
				{
					const char* rn = kRetNames[i];
					std::memset(nmDst, 0, 32u);
					std::strncpy(nmDst, rn, 31u);
					std::memset(memory_getPointerFromVirtualOffset(handleVa), 0, 8u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, handleVa, rootHandleVa, childNameVa);
					if (ReadBE32(handleVa) != 0u)
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, handleVa, 0u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, handleVa, 2u);
				}
			}
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, rootHandleVa, 2u);
		}
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
	}

	PoyoBridge::GuestHookAction HookStageSelectUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t sssThis = ctx.gpr[3];
		if (s_sssAbortReturn.IsSuppressingStageSelect())
		{
			ClearStuckFadeOutIfNeeded(ctx);
			if (s_sssAbortReturn.TickAndShouldRetry())
			{
				uint32_t seqThis = 0u;
				{
					std::lock_guard lk(g_mtx);
					seqThis = g_seqSceneThis;
				}
				cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene abort return retry #{} (seqThis=0x{:08x})",
					s_sssAbortReturn.retryCount, seqThis);
				PopStageSelectSceneToCssGuest(ctx, seqThis);
			}
			return PoyoBridge::GuestHookAction::Return;
		}
		if (g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;
		const SssSceneLifecycle sssLc = g_sssLifecycle.load(std::memory_order_acquire);
		if (sssLc == SssSceneLifecycle::AwaitingState2 ||
		    sssLc == SssSceneLifecycle::AwaitingState2ReengageRanked)
			return PoyoBridge::GuestHookAction::RunOriginal;
		g_sssLifecycle.store(SssSceneLifecycle::Live, std::memory_order_release);
		bool iconGridReady = false;
		{
			std::lock_guard lk(g_mtx);
			g_sssSceneThis = sssThis;
			g_sssEnterTransition.Reset();
			iconGridReady = (g_sssIconGridPtr != 0u);
		}
		if (iconGridReady)
		{
			const uint32_t prevFrames = g_sssUpdateFrames.load(std::memory_order_relaxed);
			if (prevFrames < UINT32_MAX)
				g_sssUpdateFrames.store(prevFrames + 1u, std::memory_order_release);
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
		{
			if (g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				{
					std::lock_guard lk(g_mtx);
					g_currentScene = "StageSelectScene";
				}
				// Belt-and-suspenders: keep Smash 4's "B Go Back (Hold)" hidden across intro
				// timeline ticks while letting RankedSssPlugin manage btn_group & title_group.
				HideSssNativeChrome(ctx, sssThis, /*hideWholeBtnGroup=*/false);
				if (PumpS4ssSocket())
					g_sssPendingSfx.store(1, std::memory_order_release);
				if (g_sssPeerLeftRemote.exchange(false, std::memory_order_acq_rel))
				{
					HandleSssPeerLeftToCss(ctx);
					return PoyoBridge::GuestHookAction::Return;
				}
				const auto ssNow = BrawlOnlineCore::StageSetupCurrent();
				uint16_t ackReadyStage = 0xFFFFu;
				int8_t ackReadyForm = -1;
				if (TickTurnBasedDecidedAckAndFinish(ackReadyStage, ackReadyForm))
				{
					FinishOnlineStageStrike(ackReadyStage, ackReadyForm);
					return g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)
						? PoyoBridge::GuestHookAction::Return
						: PoyoBridge::GuestHookAction::RunOriginal;
				}
				bool awaitingTurnAck = false;
				{
					std::lock_guard lk(g_mtx);
					awaitingTurnAck = g_sssTurnDecidedAck.active;
				}
				if (!awaitingTurnAck && ssNow.active && ssNow.decidedStage != 0xFFFF)
				{
					uint8_t decForm = 0u;
					{
						std::lock_guard lk(g_mtx);
						decForm = g_activeSetup.stageForm;
					}
					if (ArmTurnBasedDecidedAckOrFinishImmediately(
					        ssNow.decidedStage, static_cast<int8_t>(decForm),
					        /*localDecided=*/false, kRankedSssSelectedStageHighlightBeatMs))
					{
						FinishOnlineStageStrike(ssNow.decidedStage, static_cast<int8_t>(decForm));
						return g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)
							? PoyoBridge::GuestHookAction::Return
							: PoyoBridge::GuestHookAction::RunOriginal;
					}
					awaitingTurnAck = true;
				}
				// P0-2: Waiting peer never silently mutates Ranked SSS on 30s expiry; gate strictly
				// on RankedSssPlugin's authoritative waiting_peer_timed_out() plus bounded 5s
				// wall-clock grace (never CoreBackend's separate timer or FPS-dependent frame count).
				const bool rankedWaitingPeerExpired =
					!awaitingTurnAck && ssNow.active && !ssNow.anyonePicks &&
					ForGloryOnline::Extensions::IsRankedSssWaitingPeerTimedOut();
				if (s_sssPeerTimeout.TickAndShouldAbort(rankedWaitingPeerExpired))
				{
					AbortStageStrikeOnPeerTimeoutToCss(ctx);
					return PoyoBridge::GuestHookAction::Return;
				}
			}
			PoyoBridge::GuestHookAction extAct{};
			if (ForGloryOnline::Extensions::TryHandleRankedSssHook(0x02246218u, ctx, extAct))
			{
				// Sample local SSS cursor POST-StageCursor::Tick (which ran inside call_original
				// of 0x02246218u) and keep Hero Preview + BLASTZONES synced to active remote hover
				// (opponent's turn) or selected stage (~0.5s highlight beat).
				if (g_inOnlineStageStrike.load(std::memory_order_acquire))
				{
					uint16_t ackStage = 0xFFFFu;
					uint8_t ackForm = 0u;
					bool ackActiveNow = false;
					{
						std::lock_guard lk(g_mtx);
						if (g_sssTurnDecidedAck.active && g_sssTurnDecidedAck.decidedStage != 0xFFFFu)
						{
							ackActiveNow = true;
							ackStage = g_sssTurnDecidedAck.decidedStage;
							ackForm = g_sssTurnDecidedAck.decidedForm;
						}
					}
					if (ackActiveNow)
					{
						(void)ForGloryOnline::Extensions::SyncRankedSssDecidedStagePreview(
							ctx, sssThis, ackStage, ackForm != 0u);
					}
					else if (!ForGloryOnline::Extensions::CanLocalSlotActOnRankedSss())
					{
						std::array<bool, 4> rhValid{};
						std::array<uint8_t, 4> rhStage{};
						std::array<uint8_t, 4> rhOmega{};
						std::array<uint64_t, 4> rhLastMs{};
						{
							std::lock_guard lk(g_mtx);
							for (int s = 0; s < 4; ++s)
							{
								rhValid[s] = g_s4ssRemoteHover[s].valid;
								rhStage[s] = g_s4ssRemoteHover[s].stageId;
								rhOmega[s] = g_s4ssRemoteHover[s].isOmega;
								rhLastMs[s] = (g_s4ssRemoteHover[s].lastHoverMs != 0ull)
									? g_s4ssRemoteHover[s].lastHoverMs
									: g_s4ssRemoteHover[s].lastCursorMs;
							}
						}
						const uint64_t nowMs = static_cast<uint64_t>(
							std::chrono::duration_cast<std::chrono::milliseconds>(
								std::chrono::steady_clock::now().time_since_epoch()).count());
						const auto target = ResolveActiveRemoteSssHoverTarget(
							true,
							false,
							false,
							ForGloryOnline::Extensions::GetRankedSssActiveTurnSlot(),
							ForGloryOnline::Extensions::GetRankedSssLocalSlot(),
							rhValid, rhStage, rhOmega, rhLastMs, nowMs);
						if (target.valid)
						{
							(void)ForGloryOnline::Extensions::SyncRankedSssRemoteHoverPreview(
								ctx, sssThis, target.stageId, target.isOmega);
						}
					}
					const uint8_t prevHov = g_s4ssLocalHoverStage.load(std::memory_order_relaxed);
					const uint8_t prevOmg = g_s4ssLocalIsOmega.load(std::memory_order_relaxed);
					SampleLocalSssCursorFromGuest(sssThis);
					const bool hoverChanged =
						(g_s4ssLocalHoverStage.load(std::memory_order_relaxed) != prevHov) ||
						(g_s4ssLocalIsOmega.load(std::memory_order_relaxed) != prevOmg);
					if (hoverChanged || (++g_s4ssFrameTick % 3u) == 0u)
						SendS4ssPacket();
				}
				return extAct;
			}
		}
#endif
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;

		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "StageSelectScene";
		}

		SampleLocalSssCursorFromGuest(sssThis);

		auto ss = BrawlOnlineCore::StageSetupCurrent();
		// In Direct 1v1 / Free-Play Room freePickAllStages mode, hide ONLY return_btn /
		// return_btn_2 / btn_group_mymusic (and title_group/rule on 4xM) while preserving
		// crisp native Smash 4 btn_group (X Omega toggle, page turns, Random).
		HideSssNativeChrome(ctx, sssThis,
		                    /*hideWholeBtnGroup=*/!ss.freePickAllStages,
		                    /*hideRuleOn4xm=*/ss.freePickAllStages,
		                    /*hideCustomTab=*/false);

		if (PumpS4ssSocket())
		{
			g_sssLocksDirty.store(true, std::memory_order_release);
			g_sssPendingSfx.store(1, std::memory_order_release);
		}

		if (g_sssPeerLeftRemote.exchange(false, std::memory_order_acq_rel))
		{
			HandleSssPeerLeftToCss(ctx);
			return PoyoBridge::GuestHookAction::Return;
		}

		bool hostAwaitingAck = false;
		if (ss.anyonePicks)
		{
			uint8_t syncTargetPage = 0xFFu;
			bool needPageSync = false;
			{
				std::lock_guard lk(g_mtx);
				needPageSync = g_sssPageSyncCrdt.ConsumePendingSync(syncTargetPage);
			}
			if (needPageSync && syncTargetPage <= 2u && g_hasSssChangePage &&
#if defined(ENABLE_4GLORY_PLUGIN)
			    !(IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive()) &&
#endif
			    sssThis >= 0x10000000u && memory_isAddressRangeAccessible(sssThis + 0x18Cu, 4u))
			{
				const uint32_t curPage = ReadBE32(sssThis + 0x18Cu);
				if (curPage != static_cast<uint32_t>(syncTargetPage))
				{
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5];
					PoyoBridge::CallGuest(ctx, kVaStageSelectChangePage, sssThis, static_cast<uint32_t>(syncTargetPage), 0u);
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					const uint32_t afterPage = ReadBE32(sssThis + 0x18Cu);
					const uint8_t afterByte = (afterPage <= 2u) ? static_cast<uint8_t>(afterPage) : 0xFFu;
					g_s4ssLocalCursorPage.store(afterByte, std::memory_order_relaxed);
					{
						std::lock_guard lk(g_mtx);
						g_sssPageSyncCrdt.OnNativeSyncApplied(afterByte);
					}
				}
			}
			if (g_sssPendingRandomTrigger.exchange(false, std::memory_order_acq_rel))
			{
				// START always triggers a legal random stage pick: always request Normal (0u)
				// so an earlier [X] Omega toggle never forces Omega onto BF/SV/T&C/Lylat, while
				// ResolveAnyonePicksStageForm still forces Omega (1u) for explicit Omega stages.
				SubmitAnyonePicksLocalPick(ctx, sssThis, 0u, ResolveStartRandomTriggerRequestedForm());
				if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
					return PoyoBridge::GuestHookAction::RunOriginal;
			}
			{
				std::lock_guard lk(g_mtx);
				if (g_sssAnyonePicksCoord.active && g_sssAnyonePicksCoord.isHost &&
				    g_sssAnyonePicksCoord.decided && !g_sssAnyonePicksCoord.readyToFinish)
				{
					(void)g_sssAnyonePicksCoord.TickHostAckWaitMs(SteadyNowMs());
					hostAwaitingAck = !g_sssAnyonePicksCoord.readyToFinish;
				}
			}
		}

		const uint32_t sendCadence = hostAwaitingAck ? 2u : 3u;
		if ((++g_s4ssFrameTick % sendCadence) == 0u)
			SendS4ssPacket();

		ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return PoyoBridge::GuestHookAction::RunOriginal;

		uint16_t readyStage = 0xFFFFu;
		int8_t readyForm = -1;
		if (TickTurnBasedDecidedAckAndFinish(readyStage, readyForm))
		{
			FinishOnlineStageStrike(readyStage, readyForm);
			return g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)
				? PoyoBridge::GuestHookAction::Return
				: PoyoBridge::GuestHookAction::RunOriginal;
		}
		bool awaitingTurnAckRegular = false;
		{
			std::lock_guard lk(g_mtx);
			awaitingTurnAckRegular = g_sssTurnDecidedAck.active;
		}
		if (!awaitingTurnAckRegular && ShouldFinishOnlineStageStrikeNow(readyStage, readyForm))
		{
			FinishOnlineStageStrike(readyStage, readyForm);
			return g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)
				? PoyoBridge::GuestHookAction::Return
				: PoyoBridge::GuestHookAction::RunOriginal;
		}

		// Enforce turn timeout on Ranked / turn-based strikes only (never in Direct / Anyone-Picks!).
		if (!awaitingTurnAckRegular && !ss.anyonePicks && ss.myTurn && ss.seconds == 0 && !ss.selectable.empty())
		{
			s_sssPeerTimeout.Reset();
			const uint8_t autoStage = ss.selectable[0];
			if (BrawlOnlineCore::StageSetupAct(autoStage))
			{
				SendS4ssPacket();
				g_sssLocksDirty.store(true, std::memory_order_release);
				g_sssPendingSfx.store(1, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4Online] Stage strike timeout -> auto-acted stage={}", static_cast<unsigned>(autoStage));
				ss = BrawlOnlineCore::StageSetupCurrent();
				if (ss.decidedStage != 0xFFFF)
				{
					if (ArmTurnBasedDecidedAckOrFinishImmediately(ss.decidedStage, -1, /*localDecided=*/true))
					{
						FinishOnlineStageStrike(ss.decidedStage);
						return g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire)
							? PoyoBridge::GuestHookAction::Return
							: PoyoBridge::GuestHookAction::RunOriginal;
					}
				}
			}
		}
		else if (!awaitingTurnAckRegular && !ss.anyonePicks && !ss.myTurn && ss.seconds == 0)
		{
			int64_t extraGraceMs = 0;
			{
				std::lock_guard lk(g_mtx);
				if (g_inRoomSessionMode && g_roomRules.casual.show_results)
					extraGraceMs = static_cast<int64_t>(smash4_online::kViewingResultsS4ssExtraGraceMs);
			}
			if (s_sssPeerTimeout.TickAndShouldAbort(true, extraGraceMs))
			{
				AbortStageStrikeOnPeerTimeoutToCss(ctx);
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		else
		{
			s_sssPeerTimeout.Reset();
		}

		const int sfx = g_sssPendingSfx.exchange(-1, std::memory_order_acq_rel);
		if (sfx >= 0)
			PlayUiSfx(ctx, static_cast<uint32_t>(sfx));

		if (g_sssLocksDirty.exchange(false, std::memory_order_acq_rel))
			RefreshStageIconLocks(ctx, sssThis);

		std::string title;
		std::string timer;
		FormatSssHeaderSlots(ss, title, timer);
		bool hdrChanged = false;
		{
			std::lock_guard lk(g_mtx);
			if (title != g_sssLastHeaderText || timer != g_sssLastTimerText)
			{
				g_sssLastHeaderText = title;
				g_sssLastTimerText = timer;
				hdrChanged = true;
			}
		}
		if (hdrChanged)
			UpdateSssHeaderNative(ctx, sssThis, ss);

		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

#if defined(ENABLE_4GLORY_PLUGIN)
	namespace
	{
		void OnRankedSssLocalAction(uint8_t actorSlot, uint16_t stageId, bool isOmega)
		{
			const uint8_t s8 = static_cast<uint8_t>(stageId & 0xFFu);
			const bool coreAvailable = BrawlOnlineCore::IsAvailable();
			bool acted = true;
			if (coreAvailable)
			{
				acted = BrawlOnlineCore::StageSetupAct(s8);
				if (!acted)
				{
					const auto ssDbg = BrawlOnlineCore::StageSetupCurrent();
					cemuLog_log(LogType::Force,
						"[Smash4S4SS] StageSetupAct REJECTED local Ranked SSS action (actor=P{}, stage={}, omega={}, game={}, myTurn={}, selectableCount={}, decided={})",
						static_cast<int>(actorSlot) + 1, static_cast<unsigned>(s8), isOmega ? 1 : 0,
						static_cast<unsigned>(ssDbg.game), ssDbg.myTurn ? 1 : 0,
						ssDbg.selectable.size(), static_cast<unsigned>(ssDbg.decidedStage));
				}
			}
			if (!ShouldBroadcastRankedSssLocalAction(coreAvailable, acted))
				return;
			g_s4ssLocalHoverStage.store(s8, std::memory_order_relaxed);
			g_s4ssLocalIsOmega.store(isOmega ? 1u : 0u, std::memory_order_relaxed);
			SendS4ssPacket();
		}

		void OnRankedSssStageDecided(uint16_t stageId, uint8_t stageForm)
		{
			const int8_t effForm = (stageForm == smash4_online::stage_strike::kStageFormOmega) ? 1 : 0;
			int localSlotSnap = 0;
			{
				std::lock_guard lk(g_mtx);
				g_activeSetup.stageForm = static_cast<uint8_t>(effForm);
				const auto& hoRef = g_hasPendingNetHandover ? g_pendingNetHandover : g_activeHandover;
				localSlotSnap = std::clamp(hoRef.localSlot, 0, 3);
			}
			bool localDecided = false;
			if (BrawlOnlineCore::IsAvailable())
			{
				const auto ssBefore = BrawlOnlineCore::StageSetupCurrent();
				const auto actions = BrawlOnlineCore::StageSetupGetActions();
				if (ssBefore.active && ssBefore.decidedStage != stageId && stageId != 0u && stageId != 0xFFFFu)
				{
					(void)BrawlOnlineCore::StageSetupForceDecided(
						static_cast<uint8_t>(localSlotSnap), static_cast<uint8_t>(stageId & 0xFFu));
					localDecided = true;
				}
				else if (!actions.empty())
				{
					localDecided = (actions.back().actorSlot == static_cast<uint8_t>(localSlotSnap));
				}
			}
			if (ArmTurnBasedDecidedAckOrFinishImmediately(
			        stageId, effForm, localDecided, kRankedSssSelectedStageHighlightBeatMs))
				FinishOnlineStageStrike(stageId, effForm);
		}

		smash4_online::stage_strike::RankedStageRulesetConfig BuildModAgnosticSssRulesetConfig(
			const MatchSetup& setup,
			bool inRoom,
			const RoomRulesConfig& rr,
			const BrawlOnlineCore::StageSetupView& ss,
			const std::vector<uint16_t>& startersArg,
			const std::vector<uint16_t>& counterpicksArg)
		{
			using namespace smash4_online::stage_strike;
			const std::string gameSlug = ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug();
			const auto officialMode = setup.teamBattle
				? smash4_online::OfficialPlayMode::kDoubles2v2
				: (setup.rankedMode
					? smash4_online::OfficialPlayMode::kRanked1v1
					: smash4_online::OfficialPlayMode::kUnranked1v1);
			const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(gameSlug, officialMode);
			const auto& offRuleset = official.ruleset;

			std::vector<uint16_t> effStarters;
			std::vector<uint16_t> effCps;
			ResolveEffectiveRoomStagelist(
				inRoom, rr.starters, rr.counterpicks, startersArg, counterpicksArg,
				effStarters, effCps);
			if (effStarters.empty() && !inRoom)
			{
				effStarters.reserve(offRuleset.starters.size());
				for (uint8_t s : offRuleset.starters)
					effStarters.push_back(s);
			}
			if (effCps.empty() && !inRoom)
			{
				effCps.reserve(offRuleset.counterpicks.size());
				for (uint8_t c : offRuleset.counterpicks)
					effCps.push_back(c);
			}

			const bool isVanillaRanked1v1 = IsVanillaRanked1v1BayoClauseEligible(
				setup.rankedMode,
				setup.teamBattle,
				inRoom,
				Is4xmSssCompactHeader(),
				gameSlug,
				ForGloryOnline::CoreBackend::GetActiveModName());
			if (effStarters.empty() && effCps.empty())
			{
				auto cfg = offRuleset.to_ranked_stage_ruleset_config(inRoom ? 1 : -1);
				cfg.allow_omega_fd_alias = (!setup.rankedMode) && ss.alternateStages;
				cfg.enable_bayo_stage_clause = isVanillaRanked1v1;
				return cfg;
			}

			auto isOmegaEntry = [&](uint16_t sid) -> bool {
				const uint8_t s8 = static_cast<uint8_t>(sid & 0xFFu);
				if (inRoom)
					return std::find(ss.omegaStages.begin(), ss.omegaStages.end(), s8) != ss.omegaStages.end();
				if (std::find(ss.omegaStages.begin(), ss.omegaStages.end(), s8) != ss.omegaStages.end())
					return true;
				return std::find(offRuleset.omega_stages.begin(), offRuleset.omega_stages.end(), s8) !=
				       offRuleset.omega_stages.end();
			};

			RankedStageRulesetConfig cfg{};
			cfg.stage_pool_id = inRoom ? 1 : -1;
			cfg.ban_count = inRoom ? rr.bans : offRuleset.bans;
			cfg.dsr_mode = inRoom
				? (rr.dsr ? StrikeDsrMode::kModified : StrikeDsrMode::kNone)
				: offRuleset.effective_dsr_mode();
			cfg.linked_stages.clear();
			const auto& linkedSrc = inRoom ? ss.linkedStages : offRuleset.linked_stages;
			for (const auto& grp : linkedSrc)
			{
				if (grp.size() < 2u)
					continue;
				std::vector<uint16_t> g16;
				g16.reserve(grp.size());
				for (uint8_t sid : grp)
					g16.push_back(sid);
				cfg.linked_stages.push_back(std::move(g16));
			}
			// Owner-locked policy: Ranked NEVER allows dynamic Omega toggling; Rooms allow Y-toggle
			// on Pick ONLY when alternateStages is enabled.
			cfg.allow_omega_fd_alias = (!setup.rankedMode) && ss.alternateStages;
			cfg.enable_bayo_stage_clause = isVanillaRanked1v1;
			cfg.require_post_pick_char_counterpick = false;
			if (inRoom && rr.stageChoice == 2u && !rr.strikes.empty())
				cfg.strike_pattern = rr.strikes;
			else if (!offRuleset.strikes.empty())
				cfg.strike_pattern = offRuleset.strikes;

			auto pushStage = [&](uint16_t sid, bool isStarter) {
				RankedStageEntry e{};
				e.stage_id = sid;
				e.ui_stage_id = sid;
				e.is_starter = isStarter;
				e.is_final_destination = (sid == 2u);
				e.is_omega = isOmegaEntry(sid);
				e.short_name = Smash4StageShortName(static_cast<uint8_t>(sid & 0xFFu));
				e.display_name = e.short_name;
				cfg.stages.push_back(std::move(e));
			};
			for (uint16_t s : effStarters)
				pushStage(s, true);
			for (uint16_t c : effCps)
			{
				const bool dup = std::any_of(cfg.stages.begin(), cfg.stages.end(),
					[&](const RankedStageEntry& e) { return e.stage_id == c && e.is_omega == isOmegaEntry(c); });
				if (!dup)
					pushStage(c, false);
			}
			for (uint8_t om : offRuleset.omega_stages)
			{
				if (inRoom)
					break;
				const bool dup = std::any_of(cfg.stages.begin(), cfg.stages.end(),
					[&](const RankedStageEntry& e) { return e.stage_id == om && e.is_omega; });
				if (!dup)
					pushStage(om, false);
			}
			return cfg;
		}

		void MountRankedSssPluginForStrike(const MatchSetup& setup,
		                                   int localPort,
		                                   bool inRoom,
		                                   const RoomRulesConfig& rr,
		                                   const BrawlOnlineCore::StageSetupView& ss,
		                                   const std::vector<uint16_t>& starters,
		                                   const std::vector<uint16_t>& counterpicks,
		                                   bool beginSetup)
		{
			if (!IsForGloryMode() || !ForGloryOnline::Extensions::IsArmed())
				return;

			ForGloryOnline::Extensions::SetRankedSssStageDecidedCallback(&OnRankedSssStageDecided);
			ForGloryOnline::Extensions::SetRankedSssLocalActionCallback(&OnRankedSssLocalAction);

			const bool effectiveInRoom = inRoom && !setup.rankedMode;
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto rk = BrawlOnlineCore::GetRankedRankInfo();
			const auto rm = (effectiveInRoom && BrawlOnlineCore::IsAvailable())
				? BrawlOnlineCore::GetRoomSnapshot()
				: BrawlOnlineCore::RoomSnapshot{};

			uint8_t bestOf = setup.rankedMode ? 3u : ((rr.bestOf >= 3u) ? rr.bestOf : 3u);
			std::array<uint8_t, 2> winsCopy = { 0u, 0u };
			uint32_t localRememberedMiiSlot = kMiiSlotInvalid;
			{
				std::lock_guard lk(g_mtx);
				winsCopy[0] = static_cast<uint8_t>(std::min<uint32_t>(g_setWins[0], 7u));
				winsCopy[1] = static_cast<uint8_t>(std::min<uint32_t>(g_setWins[1], 7u));
				localRememberedMiiSlot = g_rememberedMiiSlot;
			}
			if (effectiveInRoom && rm.set.active)
			{
				winsCopy[0] = rm.set.score[0];
				winsCopy[1] = rm.set.score[1];
				if (rm.set.bestOf >= 3u)
					bestOf = rm.set.bestOf;
			}

			auto parseEnvRating = [](const char* key, int32_t& outRating) noexcept -> bool {
				const char* v = std::getenv(key);
				if (!v || !v[0])
					return false;
				char* end = nullptr;
				const long parsed = std::strtol(v, &end, 10);
				if (end == v || parsed < 0 || parsed > 10000)
					return false;
				outRating = static_cast<int32_t>(parsed);
				return true;
			};

			auto buildCard = [&](uint8_t slotIdx, uint8_t sideIdx) {
				smash4_online::stage_strike::RankedSssPlayerCardInput card{};
				const auto& ps = setup.players[slotIdx];
				card.port_index = slotIdx;
				card.fighter_id = (ps.fighterId != 0xFFu) ? ps.fighterId : 0u;
				card.costume_id = ps.costumeId;
				card.is_random_locked = ShouldShowSssCardAsRandom(ps);
				card.mii_slot = kMiiSlotInvalid;
				if (!card.is_random_locked &&
				    static_cast<int>(slotIdx) == localPort &&
				    IsMiiUiFighter(static_cast<uint8_t>(card.fighter_id & 0xFFu)))
				{
					uint32_t liveCssSlot = kMiiSlotInvalid;
					const uint32_t cssSb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
					if (memory_isAddressRangeAccessible(cssSb + 0x18u + 0x40u, 4u))
						liveCssSlot = ReadBE32(cssSb + 0x18u + 0x40u);
					card.mii_slot = ResolveRankedSssCardMiiSlot(
						true, false, card.fighter_id, localRememberedMiiSlot, liveCssSlot,
						[](uint32_t cand, uint8_t cls) noexcept {
							return ForGloryOnline::Extensions::IsSystemDataMiiSlotMatchingClass(cand, cls);
						});
				}
				if (!card.is_random_locked)
				{
					const char* fn = CanonicalSmash4FighterNameWithCostume(
						static_cast<uint8_t>(card.fighter_id & 0xFFu), card.costume_id);
					if (fn && fn[0])
						card.fighter_name = fn;
				}
				if (!ps.displayName.empty())
					card.display_name = ps.displayName;
				else if (!ps.connectCode.empty())
					card.display_name = ps.connectCode;
				else if (!ps.nametag.empty())
					card.display_name = ps.nametag;
				else
					card.display_name = "P" + std::to_string(static_cast<unsigned>(slotIdx + 1u));
				card.set_wins = winsCopy[sideIdx & 1u];
				card.set_best_of = bestOf;

				if (setup.rankedMode)
				{
					int32_t envRating = -1;
					const bool hasEnvRating =
						(slotIdx == 0u && parseEnvRating("FORGLORY_RANKED_P1_RATING", envRating)) ||
						(slotIdx == 1u && parseEnvRating("FORGLORY_RANKED_P2_RATING", envRating));
					if (hasEnvRating)
					{
						card.rating = envRating;
						card.sets_to_place = (envRating == 0) ? 5u : 0u;
						card.is_placing = (envRating == 0);
						card.rank_tier = smash4_online::stage_strike::rank_tier_from_rating(envRating, card.sets_to_place);
						card.rank_division = smash4_online::stage_strike::rank_division_from_rating(envRating, card.sets_to_place);
					}
					else if (static_cast<int>(slotIdx) == localPort)
					{
						const int32_t rating = (rk.state == 2u && rk.rating > 0.0f)
							? static_cast<int32_t>(rk.rating + 0.5f)
							: static_cast<int32_t>(acc.rankedRating + 0.5f);
						const uint8_t setsToPlace = (rk.setsPlayed < 5u && rating <= 0)
							? static_cast<uint8_t>(5u - std::min<uint32_t>(rk.setsPlayed, 5u))
							: 0u;
						card.rating = rating;
						card.sets_to_place = setsToPlace;
						card.is_placing = (setsToPlace > 0u || rating <= 0);
						card.rank_tier = smash4_online::stage_strike::rank_tier_from_rating(rating, setsToPlace);
						card.rank_division = smash4_online::stage_strike::rank_division_from_rating(rating, setsToPlace);
					}
					else
					{
						// Opponent rating unknown prior to match result -> render Unplaced ('?')
						// 4Glory-globe emblem when RankedOpponentVisibility == Full (omitted in Name-Only/Blind).
						card.rating = 0;
						card.sets_to_place = 5u;
						card.is_placing = true;
						card.rank_tier = smash4_online::stage_strike::RankTier::kUnplaced;
						card.rank_division = 0u;
					}
				}
				return card;
			};

			const auto rulesetCfg = BuildModAgnosticSssRulesetConfig(setup, effectiveInRoom, rr, ss, starters, counterpicks);
			// Resolve 2v2 Teams plan BEFORE aligning first-striker seed so Side 1 captain slots >= 2
			// (e.g. {0,1} vs {2,3} where Side 1 captain is slot 2) align identically across peers.
			std::array<ForGloryOnline::Teams2v2SeatInput, 4> seats{};
			for (size_t s = 0u; s < 4u; ++s)
			{
				seats[s].active = setup.players[s].active;
				seats[s].team = setup.players[s].teamId;
			}
			const auto teamsPlan = setup.teamBattle
				? ForGloryOnline::ResolveTeams2v2StageStrikePlan(seats)
				: ForGloryOnline::Teams2v2StageStrikePlan{};

			uint64_t seed = (setup.matchSeed != 0ull) ? setup.matchSeed : 0x534D345355533330ULL;
			// Align RankedSssPlugin's deterministic first-striker coin flip with BrawlOnlineCore's
			// authoritative Game 1 actorSlot so S4SS strikes and Hero-Preview turns never desync.
			const int desiredFirstSide = ResolveRankedSssFirstStrikerSide(
				ss.active,
				ss.actorSlot,
				teamsPlan.valid,
				teamsPlan.valid ? teamsPlan.SideOfSlot(ss.actorSlot) : -1);
			if (desiredFirstSide == 0 || desiredFirstSide == 1)
			{
				while (smash4_online::stage_strike::deterministic_first_striker_side(seed) != static_cast<uint8_t>(desiredFirstSide))
					++seed;
			}

			if (teamsPlan.valid)
			{
				std::array<smash4_online::stage_strike::RankedSssPlayerCardInput, 4> cards{};
				for (uint8_t s = 0u; s < 4u; ++s)
				{
					const int side = teamsPlan.SideOfSlot(static_cast<int>(s));
					cards[s] = buildCard(s, static_cast<uint8_t>(side >= 0 ? side : 0));
				}
				if (beginSetup || !ForGloryOnline::Extensions::HasRankedSssSetState())
				{
					(void)ForGloryOnline::Extensions::BeginRankedSssSet2v2(
						seed,
						static_cast<uint8_t>(std::clamp(localPort, 0, 3)),
						teamsPlan,
						cards,
						&rulesetCfg,
						rulesetCfg.allow_omega_fd_alias,
						setup.rankedMode);
				}
				else
				{
					(void)ForGloryOnline::Extensions::UpdateRankedSss2v2Cards(teamsPlan, cards);
					ForGloryOnline::Extensions::SetRankedSssEngaged(true);
				}
				return;
			}

			// 1v1 Ranked or 2-player Room stage striking.
			const auto vis = ForGloryOnline::Extensions::ResolveRankedOpponentVisibilityFromEnv();
			const auto p1Card = buildCard(0u, 0u);
			const auto p2Card = buildCard(1u, 1u);
			if (beginSetup || !ForGloryOnline::Extensions::HasRankedSssSetState())
			{
				ForGloryOnline::Extensions::RankedSssSetParams params{};
				params.sessionSeed = seed;
				params.localSide = static_cast<uint8_t>(std::clamp(localPort, 0, 1));
				params.isRankedSet = setup.rankedMode;
				params.allowOmegaFdAlias = rulesetCfg.allow_omega_fd_alias;
				params.showOwnRanking = acc.showRank;
				params.visibility = vis;
				params.p1 = p1Card;
				params.p2 = p2Card;
				params.customRuleset = rulesetCfg;
				(void)ForGloryOnline::Extensions::BeginRankedSssSetEx(params);
			}
			else
			{
				(void)ForGloryOnline::Extensions::UpdateRankedSssSetCards(p1Card, p2Card, vis);
				ForGloryOnline::Extensions::SetRankedSssEngaged(true);
			}
		}
	} // namespace
#endif

	void EnterStageSelectForStrike(const MatchSetup& setup, int localPort,
	                               const std::vector<uint16_t>& starters,
	                               const std::vector<uint16_t>& counterpicks,
	                               bool beginSetup,
	                               bool directAnyonePicks)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		bool inRoom = false;
		RoomRulesConfig rr{};
		uint8_t remoteSlotMask = 0u;
		std::string randomPoolSessionKey;
		{
			std::lock_guard lk(g_mtx);
			g_sssTurnDecidedAck.Reset();
			inRoom = g_inRoomSessionMode;
			rr = g_roomRules;
			const auto& hoRef = g_hasPendingNetHandover ? g_pendingNetHandover : g_activeHandover;
			if (g_hasPendingNetHandover || g_hasActiveHandover)
			{
				for (const auto& p : hoRef.players)
				{
					if (!p.isLocal && !p.isBot && p.slot >= 0 && p.slot < 4)
						remoteSlotMask |= static_cast<uint8_t>(1u << p.slot);
				}
			}
			else
			{
				for (int s = 0; s < 4; ++s)
				{
					if (s != localPort && setup.players[s].active && !setup.players[s].isCpu)
						remoteSlotMask |= static_cast<uint8_t>(1u << s);
				}
			}
			randomPoolSessionKey = !g_activeConnectCode.empty()
				? ("direct:" + g_activeConnectCode)
				: ("match:" + g_activeMatchId);
		}
		const bool effectiveInRoom = inRoom && !setup.rankedMode;
		const StageSelectBranch sssBranch = ResolveStageSelectBranch(
			setup.rankedMode, directAnyonePicks, inRoom, rr.stageChoice, !rr.starters.empty());
		const bool effectiveDirectAnyone = (sssBranch == StageSelectBranch::DirectAnyonePicks);
		const bool isDoublesMatch = setup.teamBattle;
		const bool effectiveBeginSetup = beginSetup || !BrawlOnlineCore::StageSetupIsActive();
		if (effectiveBeginSetup)
		{
			if (inRoom && (rr.hasExplicitStageExtras || !rr.omegaStages.empty() || !rr.linkedStages.empty()))
				BrawlOnlineCore::RoomSetStageExtras(rr.omegaStages, rr.linkedStages, true);
			if (sssBranch == StageSelectBranch::DirectAnyonePicks)
			{
				BrawlOnlineCore::StageSetupBeginCustom(
					localPort, 0u,
					starters, counterpicks,
					{}, 0u, false, true, true, true, isDoublesMatch);
			}
			else if (sssBranch == StageSelectBranch::RoomAnyonePicks)
			{
				const auto& effStarters = !rr.starters.empty() ? rr.starters : starters;
				const auto& effCps = !rr.counterpicks.empty() ? rr.counterpicks : counterpicks;
				BrawlOnlineCore::StageSetupBeginCustom(
					localPort, rr.bestOf == 1u ? 0u : rr.bestOf,
					effStarters, effCps,
					{}, 0u, false, true, true, true, isDoublesMatch);
			}
			else if (sssBranch == StageSelectBranch::RoomLoserPicksAll)
			{
				// Default Room stageChoice=0 (LoserPicks): enter Regular SSS with all stages + Omega unlocked.
				// Free Play (bestOf <= 1) lets anyone pick on Game 1; sets (Bo3/Bo5/Bo7) let Host pick Game 1
				// and the previous game's loser pick Game 2+.
				const auto& effStarters = !rr.starters.empty() ? rr.starters : starters;
				const auto& effCps = !rr.counterpicks.empty() ? rr.counterpicks : (!counterpicks.empty() ? counterpicks : effStarters);
				const bool game1Anyone = (rr.bestOf <= 1u);
				BrawlOnlineCore::StageSetupBeginCustom(
					localPort, rr.bestOf == 1u ? 0u : rr.bestOf,
					effStarters, effCps,
					{}, 0u, rr.dsr, game1Anyone, true, true, isDoublesMatch);
			}
			else if (sssBranch == StageSelectBranch::RoomCustomStarters)
			{
				const bool isStrikeMode = (rr.stageChoice == 2u);
				if (isStrikeMode)
					EnsureValidStrikesForStarters(rr);
				const std::vector<uint8_t> effectiveStrikes = isStrikeMode ? rr.strikes : std::vector<uint8_t>{};
				std::vector<uint16_t> effStarters;
				std::vector<uint16_t> effCps;
				ResolveEffectiveRoomStagelist(
					true, rr.starters, rr.counterpicks, starters, counterpicks,
					effStarters, effCps);
				BrawlOnlineCore::StageSetupBeginCustom(localPort, rr.bestOf == 1u ? 0u : rr.bestOf,
					effStarters, effCps,
					effectiveStrikes, rr.bans, rr.dsr, false, rr.alternateStages, false, isDoublesMatch);
			}
			else
			{
				if (isDoublesMatch)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
					{
						const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
							ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug(),
							smash4_online::OfficialPlayMode::kDoubles2v2);
						const auto& r = official.ruleset;
						std::vector<uint16_t> effS = starters;
						if (effS.empty())
						{
							effS.reserve(r.starters.size());
							for (uint8_t sid : r.starters)
								effS.push_back(sid);
						}
						std::vector<uint16_t> effCp = counterpicks;
						if (effCp.empty())
						{
							auto pushUnique = [&](uint16_t sid) {
								if (std::find(effCp.begin(), effCp.end(), sid) == effCp.end())
									effCp.push_back(sid);
							};
							for (uint8_t sid : r.starters)
								pushUnique(sid);
							for (uint8_t sid : r.counterpicks)
								pushUnique(sid);
							for (uint8_t sid : r.omega_stages)
								pushUnique(sid);
						}
						const std::vector<uint8_t> effStrikes = !r.strikes.empty()
							? r.strikes
							: std::vector<uint8_t>{ 1u, 2u, 1u };
						// Keep alternateStages strictly for dynamic Y-toggle Omega (Rooms / Direct).
						// Explicit Omega counterpicks in omegaStages launch in Omega form directly.
						const bool altStages = false;
						BrawlOnlineCore::StageSetupBeginCustom(
							localPort,
							r.best_of > 0u ? r.best_of : 3u,
							effS,
							effCp,
							effStrikes,
							r.bans,
							r.effective_dsr_mode() != smash4_online::stage_strike::StrikeDsrMode::kNone,
							false,
							altStages,
							false,
							true);
					}
					else
#endif
					{
						const bool is4xm = Is4xmSssCompactHeader();
						BrawlOnlineCore::StageSetupBeginCustom(
							localPort, 3u, starters, counterpicks,
							{ 1u, 2u, 1u }, is4xm ? 3u : 1u, true, false, is4xm, false, true);
					}
				}
				else
				{
					BrawlOnlineCore::StageSetupBegin(localPort, starters, counterpicks);
				}
			}
		}
		if (setup.rankedMode)
			BrawlOnlineCore::RankedOnStageSelect();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() && setup.teamBattle)
		{
			std::array<ForGloryOnline::Teams2v2SeatInput, 4> seats{};
			for (size_t s = 0u; s < 4u; ++s)
			{
				seats[s].active = setup.players[s].active;
				seats[s].team = setup.players[s].teamId;
			}
			const auto teamsPlan = ForGloryOnline::ResolveTeams2v2StageStrikePlan(seats);
			if (teamsPlan.valid)
				ForGloryOnline::CoreBackend::StageSetupConfigureTeams2v2(teamsPlan);
		}
#endif
		{
			std::string activeSlug;
			std::string activeModName;
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				activeSlug = ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug();
				activeModName = ForGloryOnline::CoreBackend::GetActiveModName();
			}
#endif
			const bool isVanillaRanked1v1 = IsVanillaRanked1v1BayoClauseEligible(
				setup.rankedMode,
				setup.teamBattle,
				effectiveInRoom,
				Is4xmSssCompactHeader(),
				activeSlug,
				activeModName);
			const uint8_t effP1Fid = ShouldShowSssCardAsRandom(setup.players[0]) ? 0u : setup.players[0].fighterId;
			const uint8_t effP2Fid = ShouldShowSssCardAsRandom(setup.players[1]) ? 0u : setup.players[1].fighterId;
			const int bayoPickerSide = ResolveVanillaRankedBayoClausePickerSide(
				isVanillaRanked1v1, effP1Fid, effP2Fid);
			BrawlOnlineCore::StageSetupSetBayoClause(bayoPickerSide);
		}
		BrawlOnlineCore::StageSetupRefreshStepTimer();
		s_sssPeerTimeout.Reset();
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		const bool isAnyonePicks = effectiveDirectAnyone || ss.anyonePicks;
		std::vector<uint16_t> randomPoolStages = inRoom
			? BuildS4rmCappedRoomStagePool(rr.starters, rr.counterpicks)
			: BuildStageRandomPoolUnion(starters, counterpicks);
		if (randomPoolStages.empty() && inRoom)
			randomPoolStages = BuildStageRandomPoolUnion(starters, counterpicks);
		randomPoolStages = FilterStagePoolByUnownedDlcStages(randomPoolStages, GetLocalUnownedDlcStageMask());

#if defined(ENABLE_4GLORY_PLUGIN)
		if (!ShouldMountRankedSssForStageSelect(effectiveDirectAnyone, isAnyonePicks, ss.freePickAllStages))
		{
			if (IsForGloryMode())
			{
				ForGloryOnline::Extensions::SetRankedSssEngaged(false);
				ForGloryOnline::Extensions::ClearRankedSssSet();
				// Keep Direct 1v1 / Free-Play Room stage select on 100% native Smash 4
				// Normal + Extra grids so stage thumbnails, [X] Omega Form, and ? Random render
				// natively with zero unpopulated <=16 type1 white-square slots.
				ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
			}
		}
		else
		{
			if (IsForGloryMode())
				ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
			MountRankedSssPluginForStrike(setup, localPort, effectiveInRoom, rr, ss, starters, counterpicks, effectiveBeginSetup);
		}
		const bool rankedPluginOwnsHeader = IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive();
#else
		const bool rankedPluginOwnsHeader = false;
#endif
		uint32_t hdrSlot = UINT32_MAX;
		if (!rankedPluginOwnsHeader)
		{
			std::string title;
			std::string timer;
			FormatSssHeaderSlots(ss, title, timer);
			SetMsbtOverride("MmelStage_55", title);
			SetMsbtOverride("MmelRule_36", timer);
			std::lock_guard mlk(g_msbtMtx);
			if (auto it = g_msbtOverrides.find("MmelStage_55"); it != g_msbtOverrides.end())
				hdrSlot = it->second.slotIdx;
		}
		const bool is4xm = Is4xmSssCompactHeader();
		std::string poolSig = randomPoolSessionKey + (inRoom ? "|room|" : "|direct|") + (is4xm ? "4xm|" : "van|");
		for (uint16_t sid : randomPoolStages)
			poolSig += std::to_string(sid) + ",";
		poolSig += "|lk:";
		for (const auto& grp : ss.linkedStages)
		{
			for (uint8_t sid : grp)
				poolSig += std::to_string(static_cast<unsigned>(sid)) + ".";
			poolSig += ";";
		}

		// Ensure an untouched controller is resolved before locking StageSelectScene
		// cursor control (e.g. Room Guest who entered via S4CP auto-lock without prior CSS input).
		SeedInitialLocalPadSourceIfUnchosen();
		const LocalOnlinePadBinding lockedPad = LoadLocalOnlinePadBinding();
		// Lock StageSelectScene cursor control strictly to the single active local controller
		// (supports VPAD 0..1, KPAD ch 0..6, and GameCube Adapter #1/#2 ports 0..7).
		g_sssLockedPadSource.store(static_cast<uint8_t>(lockedPad.source), std::memory_order_release);
		g_sssLockedGcPort.store(static_cast<uint32_t>(lockedPad.gcPort & 7u), std::memory_order_release);
		g_sssLockedKpadChannel.store(static_cast<uint32_t>(lockedPad.kpadChannel), std::memory_order_release);
		g_sssLockedVpadChannel.store(static_cast<uint32_t>(lockedPad.vpadChannel & 1u), std::memory_order_release);
		// Sync retail GameState + 0x4C4 (read by StageSelectSceneBase 0x022410FC) so native
		// UiPadManager locks cleanly to our exact padSlot (0, 2..8, 9..16) and shows authentic glyphs,
		// or leaves all pads enabled (-1) when unchosen so cold-boot Guests can promote any controller.
		if (IsGuestWritable(kVaCssSelectionBlock + kCssStageSelectPadSlotOff, 4u))
		{
			const uint32_t sssGuestPadSlot = lockedPad.explicitlyChosen
				? static_cast<uint32_t>(static_cast<int32_t>(ResolveRetailPadSlot(lockedPad)))
				: 0xFFFFFFFFu;
			WriteBE32(kVaCssSelectionBlock + kCssStageSelectPadSlotOff, sssGuestPadSlot);
		}
		g_s4ssLocalCursorValid.store(false, std::memory_order_release);
		g_s4ssLocalCursorX.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorY.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorPage.store(0xFFu, std::memory_order_relaxed);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		s_sssAbortReturn.Reset();
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(isAnyonePicks, std::memory_order_release);

		{
			std::lock_guard lk(g_mtx);
			g_sssStartNeedRelease = true;
			g_sssPrevPlusHeld = true;
			if (isAnyonePicks)
			{
				const uint8_t clampedSlot = static_cast<uint8_t>(std::clamp(localPort, 0, 3));
				g_sssAnyonePicksCoord.Reset(clampedSlot, remoteSlotMask);
				g_sssPageSyncCrdt.Reset(clampedSlot);
			}
			else
			{
				g_sssAnyonePicksCoord.Clear();
				g_sssPageSyncCrdt.Clear();
			}
			if ((isAnyonePicks || ss.freePickAllStages) &&
			    (g_directRandomStagePoolKey != poolSig || !g_directRandomStagePool.IsInitialized()))
			{
				g_directRandomStagePool.Init(setup.matchSeed, randomPoolStages, is4xm, ss.linkedStages);
				g_directRandomStagePoolKey = poolSig;
			}
			g_activeSetup = setup;
			g_sssSceneThis = 0;
			g_sssIconGridPtr = 0;
			g_sssHeaderDoc = 0;
			g_sssHeaderTextId = 0;
			g_sssHeaderPoolSlot = hdrSlot;
			g_sssLastHeaderText.clear();
			g_sssLastTimerText.clear();
			g_sssDumpedStageTable = false;
			g_sssLoggedMaxPIds.clear();
			g_sssLoggedTitleTexts.clear();
			g_sssLoggedUtf16Texts.clear();
			g_sssIllegalClickRejects = 0;
			g_onCssLive = false;
			g_sssEnterTransition.Reset();
		}
		g_inOnlineStageStrike.store(true, std::memory_order_release);
		g_sssLocksDirty.store(true, std::memory_order_release);
		TransitionPhase(MatchLifecyclePhase::StageStriking);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		g_pendingEnterStageSelect.store(true, std::memory_order_release);
		BumpFilterSnapEpoch();
		std::vector<uint16_t> loggedStarters;
		std::vector<uint16_t> loggedCounterpicks;
		ResolveEffectiveRoomStagelist(
			effectiveInRoom, rr.starters, rr.counterpicks, starters, counterpicks,
			loggedStarters, loggedCounterpicks);
		cemuLog_log(LogType::Force, "[Smash4Online] EnterStageSelectForStrike (localPort={}, starters={}, counterpicks={}, directAnyone={}, freePickAll={}, remoteMask=0x{:x}) -> armed State::StageStriking",
			localPort, loggedStarters.size(), loggedCounterpicks.size(), effectiveDirectAnyone ? 1 : 0,
			ss.freePickAllStages ? 1 : 0, static_cast<unsigned>(remoteSlotMask));
		{
			const std::string fields =
				std::string("{\"local_port\":") + std::to_string(localPort) +
				",\"starters\":" + std::to_string(loggedStarters.size()) +
				",\"counterpicks\":" + std::to_string(loggedCounterpicks.size()) +
				",\"direct_anyone\":" + (effectiveDirectAnyone ? "true" : "false") +
				",\"free_pick_all\":" + (ss.freePickAllStages ? "true" : "false") + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"sss_enter",
				Rollback::GetBootSwapCount(),
				GetCurrentSceneName(),
				true,
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}
	}

	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks,
	                     bool enterStageSelect,
	                     bool rankedMode,
	                     bool directAnyonePicks,
	                     bool teamBattle)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		if (enterStageSelect && g_seqSceneThis >= 0x10000000u && Rollback::HasBaseSnapshot())
		{
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			bool hasKc = false;
			SnapshotLocalKeyConfigAndNameTagForMatch(0, /*projectForNetplay=*/false, hasKc, liveKc, liveTag);
			MatchSetup s{};
			uint8_t fid = g_rememberedFighterId;
			uint8_t cid = g_rememberedCostumeId;
			uint32_t remMiiSlot = g_rememberedMiiSlot;
			(void)ReadLocalCssPick(fid, cid);
			s.stageId = 1;
			s.stageForm = 0;
			s.bgmId = 0xFF;
			s.stockCount = 2;
			s.timeMinutes = 6;
			s.pauseEnabled = false;
			s.autoSkipResults = ResolveDefaultAutoSkipResults();
			s.rankedMode = rankedMode;
			s.teamBattle = teamBattle;
			s.startNetSession = false;
			s.allowCustomMiiSize = GetActiveOnlineCustomMiiSize();
			s.players[0].active = true;
			s.players[0].isCpu = false;
			s.players[0].fighterId = (fid != 0xFFu) ? fid : 4u;
			s.players[0].costumeId = cid;
			s.players[0].padSlot = 0;
			s.players[0].teamId = 0u;
			s.players[0].nametag = !liveTag.empty() ? liveTag : "P1";
			if (hasKc) { s.players[0].hasKeyConfig = true; s.players[0].keyConfig = liveKc; }
			PopulateLocalPlayerMiiForSlot(0u, s.allowCustomMiiSize, remMiiSlot, s.players[0]);
			s.players[1].active = true;
			s.players[1].isCpu = true;
			s.players[1].cpuLevel = 3;
			s.players[1].fighterId = (s.players[0].fighterId == 4u) ? 12u : 4u;
			s.players[1].costumeId = 0;
			s.players[1].padSlot = -1;
			s.players[1].teamId = teamBattle ? 0u : 1u;
			s.players[1].nametag = "P2";
			if (teamBattle)
			{
				s.players[2].active = true;
				s.players[2].isCpu = true;
				s.players[2].cpuLevel = 3;
				s.players[2].fighterId = 10u;
				s.players[2].costumeId = 0;
				s.players[2].padSlot = -1;
				s.players[2].teamId = 1u;
				s.players[2].nametag = "P3";
				s.players[3].active = true;
				s.players[3].isCpu = true;
				s.players[3].cpuLevel = 3;
				s.players[3].fighterId = 19u;
				s.players[3].costumeId = 0;
				s.players[3].padSlot = -1;
				s.players[3].teamId = 1u;
				s.players[3].nametag = "P4";
			}
			{
				std::lock_guard lk(g_mtx);
				g_hasPendingNetHandover = false;
			}
			CloseS4ssSocket();
			EnterStageSelectForStrike(s, localPort, starters, counterpicks, true, directAnyonePicks);
			return;
		}
		BrawlOnlineCore::StageSetupBegin(localPort, starters, counterpicks);
		cemuLog_log(LogType::Force, "[Smash4Online] StageSetup started (localPort={}, starters={}, counterpicks={}, enterSss={})",
			localPort, starters.size(), counterpicks.size(), enterStageSelect ? 1 : 0);
	}

	bool StageSetupAct(uint8_t stageId)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		if (g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			bool anyoneActive = false;
			bool accepted = false;
			bool hostDecidedNow = false;
			bool hostReadyNow = false;
			uint8_t pickedBy = 0u;
			{
				std::lock_guard lk(g_mtx);
				anyoneActive = g_sssAnyonePicksCoord.active;
				if (anyoneActive)
				{
					accepted = g_sssAnyonePicksCoord.SubmitLocalPick(stageId, 0u);
					if (accepted && g_sssAnyonePicksCoord.isHost && g_sssAnyonePicksCoord.decided)
					{
						hostDecidedNow = true;
						hostReadyNow = g_sssAnyonePicksCoord.readyToFinish;
						pickedBy = g_sssAnyonePicksCoord.pickedBySlot;
						g_activeSetup.stageForm = g_sssAnyonePicksCoord.decidedForm;
					}
				}
			}
			if (anyoneActive)
			{
				if (accepted)
				{
					if (hostDecidedNow)
					{
						(void)BrawlOnlineCore::StageSetupForceDecided(pickedBy, stageId);
						SendS4ssPacket();
						SendS4ssPacket();
						if (hostReadyNow)
							FinishOnlineStageStrike(stageId, 0);
					}
					else
					{
						SendS4ssPacket();
						SendS4ssPacket();
					}
				}
				cemuLog_log(LogType::Force, "[Smash4Online] StageSetupAct(anyonePicks, stageId={} [{}]) -> {}",
					stageId, Smash4StageShortName(stageId), accepted ? "accepted" : "refused");
				return accepted;
			}
		}
		const auto before = BrawlOnlineCore::StageSetupCurrent();
		const bool ok = BrawlOnlineCore::StageSetupAct(stageId);
		if (ok && g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
			{
				const bool isOmega = IsStageInList(before.omegaStages, stageId);
				if (ForGloryOnline::Extensions::IsRankedSss2v2TeamsActive())
				{
					const bool isPickStep = (before.type == BrawlOnlineCore::StageStepType::Pick);
					(void)ForGloryOnline::Extensions::SubmitLocalRankedSss2v2Action(stageId, isPickStep, isOmega);
				}
				else if (before.actorSlot < 2)
				{
					(void)ForGloryOnline::Extensions::ApplyRemoteRankedSss1v1Action(
						static_cast<uint8_t>(before.actorSlot), stageId, isOmega);
				}
			}
#endif
			SendS4ssPacket();
			g_sssLocksDirty.store(true, std::memory_order_release);
			g_sssPendingSfx.store(1, std::memory_order_release);
			const auto next = BrawlOnlineCore::StageSetupCurrent();
			if (next.decidedStage != 0xFFFF)
			{
				const bool isRankedBeat =
#if defined(ENABLE_4GLORY_PLUGIN)
					IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive();
#else
					false;
#endif
				const uint64_t beatMs = isRankedBeat ? kRankedSssSelectedStageHighlightBeatMs : 0ull;
				if (ArmTurnBasedDecidedAckOrFinishImmediately(next.decidedStage, -1, /*localDecided=*/true, beatMs))
					FinishOnlineStageStrike(next.decidedStage);
			}
		}
		cemuLog_log(LogType::Force, "[Smash4Online] StageSetupAct(stageId={} [{}]) -> {}",
			stageId, Smash4StageShortName(stageId), ok ? "accepted" : "refused");
		return ok;
	}

	void StageSetupEnd()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_s4ssLocalCursorValid.store(false, std::memory_order_release);
		g_s4ssLocalCursorX.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorY.store(-1, std::memory_order_relaxed);
		g_s4ssLocalCursorPage.store(0xFFu, std::memory_order_relaxed);
		{
			std::lock_guard lk(g_mtx);
			g_sssAnyonePicksCoord.Clear();
			g_sssPageSyncCrdt.Clear();
		}
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		ClearMsbtOverride("MmelStage_49");
		ClearMsbtOverride("MmelStage_50");
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::StageSetupEnd();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::Extensions::SetRankedSssEngaged(false);
			ForGloryOnline::Extensions::ConfigureTwoPageFreePickSss(false, {});
			ForGloryOnline::Extensions::ClearRankedSssSet();
		}
#endif
	}


} // namespace Smash4Online
