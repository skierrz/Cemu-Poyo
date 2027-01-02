#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

namespace Smash4Online::Detail
{

	// ---- Dynamic CODE_CAVE scratch arena ----
	std::atomic<uint32_t> g_scratchArenaBaseVa{ 0u };
	static std::mutex g_scratchArenaMtx;
	static MEMPTR<void> g_scratchArenaMemPtr{ nullptr };

	bool AllocateScratchArena() noexcept
	{
		ReleaseScratchArena();
		std::lock_guard lk(g_scratchArenaMtx);
		constexpr uint32_t kPageIsolateAlign = 16384u; // 16 KiB alignment & size rounding (4K x86 / 16K ARM64 CoW isolation)
		const uint32_t alignBytes = std::max<uint32_t>(kScratchArenaAlignment, kPageIsolateAlign);
		const uint32_t paddedBytes = (kScratchArenaTotalBytes + alignBytes - 1u) & ~(alignBytes - 1u);
		MEMPTR<void> mem = RPLLoader_AllocateCodeCaveMem(alignBytes, paddedBytes);
		const uint32_t base = mem.GetMPTR();
		if (base == 0u || !memory_isAddressRangeAccessible(base, kScratchArenaTotalBytes))
		{
			if (base != 0u)
				RPLLoader_ReleaseCodeCaveMem(mem);
			g_scratchArenaMemPtr = nullptr;
			g_scratchArenaBaseVa.store(0u, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4Online] Failed to allocate {} KiB dynamic CODE_CAVE scratch arena",
				kScratchArenaTotalBytes / 1024u);
			return false;
		}
		std::memset(memory_getPointerFromVirtualOffset(base), 0, kScratchArenaTotalBytes);
		g_scratchArenaMemPtr = mem;
		g_scratchArenaBaseVa.store(base, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] Allocated {} KiB dynamic CODE_CAVE scratch arena at 0x{:08x}..0x{:08x}",
			kScratchArenaTotalBytes / 1024u, base, base + kScratchArenaTotalBytes);
		return true;
	}

	void ReleaseScratchArena() noexcept
	{
		std::lock_guard lk(g_scratchArenaMtx);
		const uint32_t base = g_scratchArenaBaseVa.exchange(0u, std::memory_order_acq_rel);
		if (g_scratchArenaMemPtr.GetMPTR() != 0u)
		{
			RPLLoader_ReleaseCodeCaveMem(g_scratchArenaMemPtr);
			g_scratchArenaMemPtr = nullptr;
		}
		if (base != 0u)
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Released dynamic CODE_CAVE scratch arena at 0x{:08x}", base);
		}
	}

	// ---- Global state ----
	std::mutex g_mtx;
	std::atomic<bool> g_enabled{ false };
	std::atomic<bool> g_eligible{ false };
	std::atomic<bool> g_activeMatchPauseEnabled{ false };
	std::atomic<bool> g_inMeleeScene{ false };
	std::atomic<uint32_t> g_outputShaderStageFlags{ 0u };
	std::atomic<bool> g_currentSceneIsResult{ false };

	void ClearOutputShaderStageFlags() noexcept
	{
		g_outputShaderStageFlags.store(
			OnlinePlugin::kOutputStageFlagContextValid,
			std::memory_order_release);
	}

	void UpdateOutputShaderStageFlagsFromGuest() noexcept
	{
		const bool stageMgrLive =
			memory_isAddressRangeAccessible(kVaStageManagerGlobalPtr, 4u) &&
			ReadBE32(kVaStageManagerGlobalPtr) >= 0x10000000u;
		const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool inResult = g_currentSceneIsResult.load(std::memory_order_acquire);
		const bool inLiveBattle = inMelee && !inPractice && stageMgrLive && !inResult;
		const uint32_t internalStageId =
			(inLiveBattle && memory_isAddressRangeAccessible(kAddrStageSetup, 4u))
				? ReadBE32(kAddrStageSetup)
				: 0xFFFFFFFFu;
		static_assert(OnlinePlugin::kOutputStageFlagLiveBattle == (1u << 0));
		static_assert(OnlinePlugin::kOutputStageFlagFinalDestination == (1u << 1));
		static_assert(OnlinePlugin::kOutputStageFlagContextValid == (1u << 2));
		static_assert(kInternalStageIdFinalDestination == 0x01u);
		const uint32_t flags = ComputeOutputShaderStageFlags(
			inMelee, inPractice, stageMgrLive, inResult, internalStageId);
		g_outputShaderStageFlags.store(flags, std::memory_order_release);
	}

	std::atomic<bool> g_coreInited{ false };
	std::atomic<State> g_state{ State::Disabled };
	std::atomic<MatchLifecyclePhase> g_lifecyclePhase{ MatchLifecyclePhase::Disabled };
	ExitDisposition g_exitDisposition = ExitDisposition::None;

	void TransitionPhaseLocked(MatchLifecyclePhase next, ExitDisposition disp) noexcept
	{
		g_lifecyclePhase.store(next, std::memory_order_release);
		g_state.store(MatchLifecyclePhaseToState(next), std::memory_order_release);
		ForGloryOnline::TerminateDiagnostics::UpdatePhase(MatchLifecyclePhaseToString(next));
		if ((next == MatchLifecyclePhase::CssInteractive || next == MatchLifecyclePhase::Disabled) && !g_hasActiveHandover)
			ForGloryOnline::TerminateDiagnostics::UpdateMatchId("", 0u);
		if (disp != ExitDisposition::None ||
		    next == MatchLifecyclePhase::CssInteractive ||
		    next == MatchLifecyclePhase::LaunchingMatch ||
		    next == MatchLifecyclePhase::Disabled)
		{
			g_exitDisposition = disp;
		}
		if (next == MatchLifecyclePhase::StageStriking ||
		    next == MatchLifecyclePhase::LaunchingMatch ||
		    next == MatchLifecyclePhase::InMatchActive ||
		    next == MatchLifecyclePhase::MatchEndedPendingExit ||
		    next == MatchLifecyclePhase::ViewingResults ||
		    next == MatchLifecyclePhase::ReturningToCss)
		{
			g_onCssLive = false;
			BumpFilterSnapEpoch();
		}
		if (next == MatchLifecyclePhase::LaunchingMatch)
		{
			g_viewingResultsFrames = 0u;
			g_viewingResultsBo3 = false;
			g_viewingResultsPendingRoomReturn = false;
			g_resultSingleViewerAppliedSceneVa.store(0u, std::memory_order_release);
			g_recordedResultForGame = 0u;
			g_finalizeWinnerSeen = false;
			g_matchEndedSeen = false;
			g_matchResultWallMs = 0u;
			g_resultUpdateTicks = 0u;
			g_gameEndSlowMoCompleted = false;
			g_peerDisconnectedLatched = false;
			g_midMatchPeerDisconnectedThisGame = false;
			g_disconnectCountdownFrames = 0;
			g_lrasHoldFrames = 0;
			g_lrasLastSimFrame = UINT64_MAX;
			g_lrasAbortSimFrame = -1;
			g_remoteLrasAbortLatched = false;
		}
		else if (next == MatchLifecyclePhase::MatchEndedPendingExit)
		{
			g_peerDisconnectedLatched = false;
			g_remoteLrasAbortLatched = false;
			g_disconnectCountdownFrames = 0;
			g_lrasHoldFrames = 0;
		}
		else if (next == MatchLifecyclePhase::ViewingResults)
		{
			g_viewingResultsFrames = 0u;
			g_resultSingleViewerAppliedSceneVa.store(0u, std::memory_order_release);
			g_peerDisconnectedLatched = false;
			g_remoteLrasAbortLatched = false;
			g_disconnectCountdownFrames = 0;
			g_lrasHoldFrames = 0;
		}
		if (ShouldClearPauseQuitHintOnPhase(next))
			g_pauseQuitHintFrames.store(0, std::memory_order_release);
		if (g_bootJoinCurtainIsMatchLaunch && ShouldDisarmMatchLaunchCurtainOnPhase(next))
		{
			g_bootJoinCurtainActive.store(false, std::memory_order_release);
			g_bootJoinCurtainIsMatchLaunch = false;
			g_bootJoinCurtainFading = false;
			g_bootJoinCurtainLabel.clear();
		}
		if (next != MatchLifecyclePhase::StageStriking)
		{
			g_onlineMenuTransitionState.sssPreBuildSetup.store(false, std::memory_order_release);
		}
		if (next == MatchLifecyclePhase::RoomWatching)
		{
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_roomBarFocused = false;
			BumpFilterSnapEpoch();
		}
		if (next == MatchLifecyclePhase::Searching ||
		    next == MatchLifecyclePhase::CharPick ||
		    next == MatchLifecyclePhase::StageStriking ||
		    next == MatchLifecyclePhase::LaunchingMatch ||
		    next == MatchLifecyclePhase::InMatchActive ||
		    next == MatchLifecyclePhase::MatchEndedPendingExit ||
		    next == MatchLifecyclePhase::ViewingResults ||
		    next == MatchLifecyclePhase::ReturningToCss ||
		    next == MatchLifecyclePhase::RoomWatching)
		{
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		}
		else if (next == MatchLifecyclePhase::Disabled)
		{
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(false);
		}
	}

	void TransitionPhase(MatchLifecyclePhase next, ExitDisposition disp) noexcept
	{
		std::lock_guard lk(g_mtx);
		TransitionPhaseLocked(next, disp);
	}
	std::string g_currentScene;
	uint32_t g_seqSceneThis = 0;
	uint32_t g_sceneMgrThis = 0;
	uint32_t g_baseSnapshotSeqSceneThis = 0;
	uint32_t g_baseSnapshotSceneMgrThis = 0;
	uint32_t g_baseSnapshotCssSceneThis = 0;
	bool g_baseSnapshotCssBuiltForRoom = false;
	std::atomic<uint64_t> g_baseSnapshotBootFrame{ 0u };
	std::atomic<bool> g_visitedOffline3dBeforeBaseSnapshot{ false };
	ForGloryOnline::DesyncReport::PreFrame0ForensicsView g_preFrame0Forensics{};
	uint64_t g_cssEnteredBootFrame = 0;
	bool g_seenCssEnterState = false;
	bool g_pendingBaseCapture = false;
	BaseSnapshotCaptureBackoff g_baseCaptureBackoff{};
	bool g_pendingLaunch = false;
	std::atomic<bool> g_pendingForceLaunchGuest{ false };
	std::atomic<bool> g_pendingEnterPractice{ false };
	PracticeQueueAckState g_practiceQueueAck{};
	WaitingRoomRuntimeState g_waitingRoomState{};
	std::atomic<bool> g_awaitingPracticeLaunch{ false };
	std::atomic<bool> g_inPracticeQueue{ false };
	std::atomic<bool> g_practiceFighterActivated{ false };
	std::atomic<bool> g_pendingExitPracticeToCss{ false };
	PostStrikeCharPickState g_postStrikeCharPick{};
	std::atomic<bool> g_forceClear1v1P2Panel{ false };
	std::atomic<bool> g_awaitingEnterState3{ false };
	PendingOnlineMenuTransitionState g_onlineMenuTransitionState{};
	std::atomic<SssSceneLifecycle> g_sssLifecycle{ SssSceneLifecycle::Inactive };
	bool g_hasReplaceSceneIfNamed = false;
	bool g_hasResetAndReplaceScene = false;
	bool g_hasScenePush = false;
	bool g_hasStateQueueClear = false;
	bool g_hasStateQueuePush = false;
	bool g_hasPracticeUpdateMatchState = false;
	bool g_hasPracticeActivateHelpers = false;
	bool g_hasStageInitCore = false;
	bool g_hasFadeMgrFinishImmediate = false;
	bool g_hasFadeMgrFadeImmediate = false;
	bool g_hasFadeMgrFadeInFast = false;
	bool g_hasFadeMgrFadeOutFast = false;
	bool g_hasHomeButtonSetLock = false;
	bool g_hasPopupManagerForceClose = false;
	bool g_hasBattleHudClosePause = false;
	bool g_hasApplyCustomSlotEquipment = false;
	bool g_hasResultInitControllersHook = false;
	bool g_hasResultIsPerPlayerReadyHook = false;
	bool g_hasResultCanSaveReplayHook = false;
	std::atomic<uint32_t> g_resultSingleViewerAppliedSceneVa{ 0u };
	uint32_t g_viewingResultsFrames = 0u;
	bool g_viewingResultsBo3 = false;
	bool g_viewingResultsPendingRoomReturn = false;
	bool g_hasOsSleepMsWrapper = false;
	std::atomic<bool> g_bootToOnlinePending{ false };
	std::atomic<bool> g_bootToOnlineWantWifiView{ false };
	std::atomic<bool> g_returnToOnlineMenuOnExit{ false };
	std::atomic<int> g_practiceCancelHoldFrames{ 0 };
	std::atomic<bool> g_bootJoinCurtainActive{ false };
	bool g_bootJoinCurtainIsMatchLaunch = false;
	bool g_bootJoinCurtainFading = false;
	std::chrono::steady_clock::time_point g_bootJoinCurtainArmedAt{};
	std::chrono::steady_clock::time_point g_bootJoinCurtainFadeStartAt{};
	std::string g_bootJoinCurtainLabel;

	void ArmBootJoinCurtain(const char* label) noexcept
	{
		std::lock_guard lk(g_mtx);
		const auto now = std::chrono::steady_clock::now();
		g_bootJoinCurtainArmedAt = now;
		g_bootJoinCurtainFadeStartAt = {};
		g_bootJoinCurtainIsMatchLaunch = false;
		g_bootJoinCurtainFading = false;
		g_bootJoinCurtainLabel = (label && label[0]) ? std::string(label) : std::string("Entering Online CSS...");
		g_bootJoinCurtainActive.store(true, std::memory_order_release);
	}

	void ArmMatchLaunchTransitionCurtain() noexcept
	{
		std::lock_guard lk(g_mtx);
		const auto now = std::chrono::steady_clock::now();
		if (g_bootJoinCurtainActive.load(std::memory_order_acquire) && g_bootJoinCurtainIsMatchLaunch && !g_bootJoinCurtainFading)
			return;
		g_bootJoinCurtainArmedAt = now;
		g_bootJoinCurtainFadeStartAt = {};
		g_bootJoinCurtainIsMatchLaunch = true;
		g_bootJoinCurtainFading = false;
		g_bootJoinCurtainLabel.clear();
		g_bootJoinCurtainActive.store(true, std::memory_order_release);
	}

	void ClearMatchLaunchTransitionCurtain() noexcept
	{
		if (!g_bootJoinCurtainActive.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(g_mtx);
		if (!g_bootJoinCurtainIsMatchLaunch)
			return;
		g_bootJoinCurtainActive.store(false, std::memory_order_release);
		g_bootJoinCurtainIsMatchLaunch = false;
		g_bootJoinCurtainFading = false;
		g_bootJoinCurtainLabel.clear();
	}

	void DisarmMatchLaunchCurtainIfTimedOut() noexcept
	{
		if (!g_bootJoinCurtainActive.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(g_mtx);
		if (!g_bootJoinCurtainIsMatchLaunch)
			return;
		const auto now = std::chrono::steady_clock::now();
		if (now >= g_bootJoinCurtainArmedAt)
		{
			const uint64_t elapsedMs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(now - g_bootJoinCurtainArmedAt).count());
			if (elapsedMs >= kMatchLaunchCurtainMaxHoldMs)
			{
				g_bootJoinCurtainActive.store(false, std::memory_order_release);
				g_bootJoinCurtainIsMatchLaunch = false;
				g_bootJoinCurtainFading = false;
				g_bootJoinCurtainLabel.clear();
			}
		}
	}

	void BeginBootJoinCurtainFadeOut() noexcept
	{
		if (!g_bootJoinCurtainActive.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(g_mtx);
		if (!g_bootJoinCurtainFading)
		{
			g_bootJoinCurtainFading = true;
			g_bootJoinCurtainFadeStartAt = std::chrono::steady_clock::now();
		}
	}

	void ClearBootJoinCurtain() noexcept
	{
		g_bootJoinCurtainActive.store(false, std::memory_order_release);
		std::lock_guard lk(g_mtx);
		g_bootJoinCurtainIsMatchLaunch = false;
		g_bootJoinCurtainFading = false;
		g_bootJoinCurtainLabel.clear();
	}

	bool IsCssVisualRefreshSuppressedDuringTransition() noexcept
	{
		return ShouldSuppressCssVisualRefreshDuringTransition(
			g_state.load(std::memory_order_acquire),
			g_pendingForceLaunchGuest.load(std::memory_order_acquire),
			g_awaitingEnterState3.load(std::memory_order_acquire),
			g_awaitingPracticeLaunch.load(std::memory_order_acquire),
			g_onlineMenuTransitionState.sssPreBuildSetup.load(std::memory_order_acquire));
	}

	EffectiveHandicapPolicy GetActiveOnlineHandicapPolicy() noexcept
	{
		if (Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive())
		{
			std::lock_guard lk(g_mtx);
			return ResolveReplayHandicapPolicy(g_replayRuleOverrides);
		}
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoom = false;
		bool hasHandicapOverride = false;
		bool hasRulesetHandicapPolicy = false;
		bool roomHandicap = false;
		uint16_t roomMaxPct = 0u;
		{
			std::lock_guard lk(g_mtx);
			searchMode = g_activeSearchMode;
			inRoom = g_inRoomSessionMode;
			hasHandicapOverride = g_roomRules.hasHandicapPolicyOverride;
			hasRulesetHandicapPolicy = g_roomRules.hasRulesetHandicapPolicy;
			roomHandicap = g_roomRules.handicap;
			roomMaxPct = g_roomRules.handicapMaxPercent;
		}
		uint8_t modMode = 0u;
		uint16_t modMaxPct = 0u;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			if (inRoom || searchMode == BrawlOnlineCore::SearchMode::Direct)
				ForGloryOnline::Extensions::GetDefaultOnlineRoomHandicapPolicy(modMode, modMaxPct);
			else
				ForGloryOnline::Extensions::GetDefaultOnlineHandicapPolicy(modMode, modMaxPct);
		}
#endif
		const bool modAllows = (modMode == 2u);
		if (inRoom)
		{
			return ResolveEffectiveRoomHandicapPolicy(
				hasHandicapOverride, roomHandicap, roomMaxPct, hasRulesetHandicapPolicy, modAllows, modMaxPct);
		}
		// Strictly separate Direct handicap cap (30%) from Ranked/Unranked/Twos Queue cap (0%).
		if (searchMode == BrawlOnlineCore::SearchMode::Direct)
		{
			if (!modAllows)
				return { 0u, 0u };
			const uint16_t req = (modMaxPct > 0u) ? modMaxPct : kMaxDirectHandicapPct;
			return ResolveEffectiveHandicapPolicy(searchMode, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, req);
		}
		return ResolveEffectiveHandicapPolicy(searchMode, /*inRoom=*/false, modAllows, kMaxQueueHandicapPct);
	}

	bool GetActiveOnlineCustomMiiSize() noexcept
	{
		bool inRoom = false;
		bool hasRoomOverride = false;
		bool roomCustomMiiSize = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			hasRoomOverride = g_roomRules.hasCustomMiiSizeOverride;
			roomCustomMiiSize = g_roomRules.customMiiSize;
		}
		bool modDefault = false;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			modDefault = ForGloryOnline::Extensions::GetDefaultOnlineCustomMiiSize();
#endif
		return ResolveOnlineCustomMiiSize(modDefault, inRoom, hasRoomOverride, roomCustomMiiSize);
	}
	std::atomic<int32_t> g_activeMenuViewId{ -1 };
	std::atomic<uint32_t> g_activeMenuViewVtbl{ 0u };
	std::atomic<uint32_t> g_wifiHiddenBtnMask{ 0u };
	bool g_hasLayoutCtrlGetRootHandle = false;
	bool g_hasLumenMcDtor = false;
	std::atomic<uint32_t> g_pendingReplaceSceneNameVa{ 0 };
	bool g_pendingOnSimStartEngage = false;
	uint32_t g_unpausedTickCount = 0;
	bool g_pendingReturnToCss = false;
	bool g_pendingSaltyRunback = false;
	std::atomic<bool> g_pendingResultsNetDetach{ false };
	MatchSetup g_activeSetup{};
	MatchSetup g_queuedSetup{};
	uint8_t g_rememberedFighterId = 4u; // Mario CSS ID 4 (never Mii Brawler 0)
	uint8_t g_rememberedCostumeId = 0;
	uint32_t g_rememberedMiiSlot = 0xFFFFFFFFu;
	PrePracticeCssPickState g_prePracticeCssPick{};
#if defined(ENABLE_4GLORY_PLUGIN)
	smash4_online::CssMiiSpecialsOverride g_cssMiiSpecialsOverride{};
	smash4_online::MiiSpecialsPrefs g_miiSpecialsPrefs{};
	bool g_miiSpecialsPrefsLoaded = false;
	smash4_online::FighterLoadoutsStore g_fighterLoadoutsStore{};
	bool g_fighterLoadoutsLoaded = false;
	smash4_online::CssFighterLoadoutOverride g_cssFighterLoadoutOverride{};
	bool g_cssLoadoutGuestWritePending = false;
	std::atomic<bool> g_roomRulesCasualBtnHovered{ false };
	NativeRuleModalEditTracker g_nativeRuleModalEdits{};
	bool g_cssMiiSpecialsBaselineLoaded = false;
	std::string g_cssMiiSpecialsActiveCreateIdHex;
	std::array<uint8_t, 4> g_cssMiiSpecialsActiveBaseline{ 0u, 0u, 0u, 0u };
	CssMiiSpecialsPickerState g_cssMiiSpecialsPicker{};
	bool g_cssMiiSpecialsGuestWritePending = false;
	std::vector<PendingCssMiiSpecialsUiEvent> g_pendingCssMiiSpecialsEvents;
	std::atomic<bool> g_cssMiiSpecialsPickerOrQueueActive{ false };
	std::array<OfflineCssMiiSlotState, kMaxOfflineMiiSpecialsSlots> g_offlineCssMiiSlots{};
	std::atomic<bool> g_offlineCssMiiActive{ false };
	std::atomic<bool> g_offlineCssMiiHasVisibleBadge{ false };
	std::atomic<bool> g_offlineCssAnyPickerOpen{ false };
	OfflineCssSceneKind g_offlineCssSceneKind = OfflineCssSceneKind::None;
	uint32_t g_offlineCssSceneThis = 0u;
	bool g_offlineCssHasTeamFlag = false;
#endif
	uint8_t g_rememberedRoomHandicapIdx = 0u;
	RoomHandicapCssTracker g_roomHandicapCssTracker{};
	bool g_hasRememberedPick = false;
	bool g_restoredPickThisVisit = false;
	bool g_restoredPickActive = false;
	std::string g_rememberedNameTag;
	uint8_t g_rememberedNameTagIdx = 120u;
	std::atomic<bool> g_restoredNameTagThisCssVisit{ false };
	CssVisitMiiRestoreState g_cssVisitMiiRestore{};
	CssCoinPositionSyncState g_cssCoinPosSync{};
	std::atomic<uint64_t> g_activeMatchSeedAtomic{ 0 };
	std::array<bool, 3> g_prevInMatchPlus{};
	bool g_prevLocalNetPlus = false;
	bool g_hasRememberedKeyConfig = false;
	std::array<uint8_t, 60> g_rememberedKeyConfig{};
	bool g_testKeyConfigOverride = false;
	std::array<uint8_t, 60> g_testKeyConfig{};
	std::atomic<uint8_t> g_gcSlotMask{ 0u };
	std::atomic<uint8_t> g_activeHumanSlotMask{ 0u };
	std::atomic<uint8_t> g_activeLocalSource{ static_cast<uint8_t>(LocalPadSource::Vpad) };
	std::atomic<uint32_t> g_activeLocalGcPort{ 0u };
	std::atomic<bool> g_localSourceExplicitlyChosen{ false };
	LocalOnlinePadRuntimeState g_localOnlinePadState{};
	std::atomic<uint8_t> g_connectedPhysicalGcPortMask{ 0u };
	std::atomic<uint8_t> g_activePhysicalGcInputMask{ 0u };
	ForGloryOnline::Hygiene::OnlinePersistentTagOverlay g_persistentTagOverlay{};
	TagPersistenceSyncState g_tagPersistenceSync{};
	std::atomic<uint32_t> g_activeTagRumbleMask{ 0xFFFFFFFFu };
	std::atomic<bool> g_onSimStartReached{ false };
	std::atomic<uint32_t> g_preFrame0StageUpdateTicks{ 0u };
	std::atomic<bool> g_hasStageUpdateMainHook{ false };
	PreFrame0LaunchSyncState g_preFrame0LaunchSync{};
	std::atomic<uint32_t> g_mainLoopStepClampLogCount{ 0u };
	std::atomic<bool> g_hasCssSetNameTagIdxHook{ false };
	std::atomic<uint32_t> g_lastPrimaryHoldCanonical{ 0u };
	std::atomic<uint32_t> g_pendingCssSfx{ 0u };
	PracticeCancelSfxCueQueue g_practiceCancelSfx{};
	int g_roomRulesTab = 0; // 0=RULES, 1=MORE RULES, 2=MATCH SETUP, 3=STAGE SWITCH, 4=ITEMS, 5=LOCAL
	int g_roomStageSwitchCursor = 0;
	std::string g_roomRulesToast;
	std::chrono::steady_clock::time_point g_roomRulesToastUntil{};
	std::string g_lastSyncedRulesSig;
	bool g_rulesSigInitialized = false;
	bool g_receivedServerRoomRules = false;
	std::vector<BrawlOnlineCore::RoomRulesetEntry> g_availableRulesets;
	int g_selectedRulesetIdx = 0;
	int g_lastRoomLocalSlot = -1;
	bool g_returningFromRoomMatch = false;
	uint32_t g_roomSlotTransitionFrame = 0;
	bool g_cssCoinEntrySnapPending = true;
	bool g_panelP1McForced = false;
	// Persistence state (flushed off-hook on OnFrameBoundary / Shutdown)
	std::string g_onlineDir;
	std::string g_loadedPickUid;
	bool g_loadedPickAttempted = false;
	std::atomic<bool> g_hideRoomCode{ false };
	std::string g_loadedHideRoomCodeUid;
	bool g_loadedHideRoomCodeAttempted = false;
	bool g_pendingSavePick = false;
	uint8_t g_pendingSavePickFid = 0xFFu;
	uint8_t g_pendingSavePickCid = 0u;
	uint8_t g_lastSavedPickFid = 0xFFu;
	uint8_t g_lastSavedPickCid = 0u;
	std::string g_lastSavedPickUid;
	// Pending kVaCommitSlotEntry requests issued outside PoyoBridge hook context (e.g. START auto-drop, X/Y team shade)
	bool g_pendingLocalCommit = false;
	int g_pendingLocalCommitSlot = 0;
	uint8_t g_pendingLocalCommitFid = 0xFFu;
	uint8_t g_pendingLocalCommitCid = 0u;
	uint8_t g_pendingLocalCommitTeam = 0u;
	// Online menu logged-out / update-required banner
	bool g_onlineMenuBlockedNotice = false;
	std::string g_onlineMenuBannerText;
	std::chrono::steady_clock::time_point g_onlineMenuBannerUntil{};
	// Direct face2 Hold-A kick state
	int g_directKickHoldSlot = -1;
	int g_directKickHoldFrames = 0;
	// Room R-release guard (avoid cycling teams if R was part of L+R+A+START)
	bool g_roomShortcutRBlocked = false;
	uint32_t g_panelLumenDoc = 0;
	std::array<uint32_t, 4> g_panelNametagObj{};
	std::array<std::string, 4> g_panelTexts{};
	std::array<uint8_t, 4> g_panelPortraits{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };

	std::array<CommittedPanelState, 4> g_lastCommittedPanel{};
	std::array<bool, 4> g_prevRoomOccupied{};
	bool g_hasCommitSlotEntry = false;
	bool g_hasCursorMgrActivate = false;
	bool g_hasCursorMgrDeactivate = false;
	bool g_hasCssCoinSetPos = false;
	bool g_hasCssCoinSetFighterId = false;
	bool g_hasPanelMgrGetFighterIconPos = false;
	bool g_hasPanelMgrGetFighterIconSize = false;
	bool g_hasPanelMgrHasFighterIcon = false;
	bool g_hasPadMgrGetPad = false;
	bool g_hasCssBtn03ClickRules = false;
	bool g_hasLumenMcCopyHandle = false;
	bool g_hasLumenMcSetVisible = false;
	bool g_hasLumenGetRoot = false;
	bool g_hasLumenWrapRoot = false;
	bool g_hasLumenReleaseRawRoot = false;
	bool g_hasLumenMcGetChildByPath = false;
	bool g_hasLayoutGetMovieClip = false;
	bool g_hasLumenTimelineTransform = false;
	bool g_hasLumenTimelineFlush = false;
	bool g_hasLumenSetAlpha = false;
	bool g_hasBtn02Refresh = false;
	bool g_hasCssSetupStockStepper = false;
	bool g_hasCssBtnSetEnabled = false;
	bool g_hasNativePopup = false;
	std::atomic<bool> g_inNativeRuleFlow{ false };
	std::atomic<bool> g_pendingOpenNativeRules{ false };

	PendingNativePopup g_pendingNativePopup{};
	std::atomic<bool> g_nativePopupOpen{ false };
	std::atomic<bool> g_nativePopupDrainRelease{ false };
	NativePopupPurpose g_activeNativePopupPurpose = NativePopupPurpose::None;
	std::string g_pendingUpdateRequiredVersion;
	SceneReplaceFadeState g_sceneReplaceFadeState{};
	std::atomic<bool> g_pendingCloseNativePopup{ false };
	std::atomic<uint32_t> g_btn08Widget{ 0u };
	std::atomic<uint32_t> g_btn08RefreshEpoch{ 0u };
	uint32_t g_btn08LastRepurposedWidget = 0u;
	uint32_t g_btn08LastRepurposedEpoch = 0u;
	std::string g_btn08LastRepurposedLine2;
	std::string g_cssHeaderLine1;
	std::string g_cssHeaderLine2;
	std::array<uint32_t, 4> g_panelNothingCtrWidgets{};
	uint32_t g_panelNothingCtrCount = 0u;
	std::array<uint32_t, 4> g_panelWinWidgets{};
	uint32_t g_panelWinCount = 0u;
	std::array<uint16_t, 4> g_panelLastWins{ 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
	std::array<uint16_t, 4> g_roomLocalSessionWins{};
	std::array<std::string, 4> g_roomLocalSessionWinNames{};
	std::string g_roomLocalSessionWinsCode;
	std::atomic<uint32_t> g_activeMenuViewThis{ 0u };
	uint32_t g_sssBottomBarHiddenCount = 0u;
	thread_local bool g_inCommitSlotEntry = false;
	thread_local bool g_inPanelTextWrite = false;

	std::array<SourceInputState, 3> g_srcInput{}; // 0=VPAD, 1=KPAD, 2=GC
	std::atomic<uint8_t> g_resetInputEdgesMask{ 0u };
	std::atomic<uint32_t> g_modalCloseDrainMask{ 0u };
	ModalInputCrossSourceDeduper g_modalCrossSourceDeduper{};

	// Layer C: Search/mode HUD + Direct/Room code prompt state
	BrawlOnlineCore::SearchMode g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
	std::string g_activeConnectCode;
	DeferredMatchmakingQueueGate<BrawlOnlineCore::SearchMode> g_deferredQueue;
	bool g_pendingOnlineMenuIntent = false;
	bool g_pendingDirectPromptOnCss = false;
	std::chrono::steady_clock::time_point g_searchStartedAt{};
	std::atomic<uint64_t> g_playInSwitchEnteredMs{ 0ull };
	CodePromptKind g_codePrompt = CodePromptKind::None;
	std::string g_codePromptError;
	std::string g_quickChatBanner;
	std::chrono::steady_clock::time_point g_quickChatUntil{};
	bool g_hasSceneReqSetName = false;
	bool g_hasMenuTearDown = false;
	bool g_hasPopScene = false;
	bool g_hasMenuSeqTransition = false;
	bool g_hasMenuBtnSeqUpdate = false;
	bool g_hasMenuBtnSwitchView = false;
	bool g_hasCssBaseFinalize = false;
	bool g_hasSetTeamRules = false;
	bool g_hasGetGameState = false;
	bool g_hasResolveAppState = false;
	bool g_hasStateLrasDone = false;
	bool g_hasMenuCommonSwitchMode = false;
	bool g_hasMenuCommonLoadSync = false;
	bool g_hasSoundMgrSetMenuBgmFlag = false;
	bool g_hasSoundMgrPlayBgmGroup = false;
	bool g_hasSoundMgrSetOnlineAllowDlcBgm = false;
	bool g_hasSoundSeMgrStopAllBanks = false;
	bool g_hasSoundSeMgrUnpauseAll = false;
	bool g_hasCssBaseIsFirstEntry = false;
	bool g_hasUnlockIsFighterAvailable = false;
	bool g_hasUnlockIsStageAvailable = false;
	std::atomic<bool> g_dlcEntitlementProbed{ false };
	std::atomic<uint8_t> g_localMissingDlcFighterMask{ 0u };
	std::atomic<uint8_t> g_localUnownedDlcStageMask{ 0u };
	MeleeIntroAbortGate g_meleeIntroAbortGate{};
	std::atomic<bool> g_pendingMenuSeqToCss{ false };
	std::atomic<bool> g_pendingMenuViewExit{ false };
	// Test-only mock room state (zero effect unless smash4_mock_room_state is called)
	bool g_mockRoomActive = false;
	BrawlOnlineCore::RoomSnapshot g_mockRoomSnapshot{};
	// Per-panel Room CSS Lumen text bindings & live state tracking
	std::array<std::string, 4> g_lastPanelNameText{};
	std::array<std::string, 4> g_lastPanelStatusText{};

	std::vector<PanelLumenBinding> g_panelLumenBindings;
	std::unordered_set<std::string> g_loggedCssTextCalls;
	int8_t g_activePanelWidgetSlot = -1;
	int g_cssLastTeamModeApplied = -1; // -1=unknown, 0=FFA, 1=Teams
	int g_cssLastHeaderCanEdit = -1;   // -1=unknown, 0=locked/guest, 1=editable/host
	uint64_t g_cssLastRulesSyncSig = 0u;
	std::atomic<bool> g_cssNativeRulesDirty{ false };
	uint32_t g_liveAppStateVa = 0;     // Resolved via sub_02868080(sub_0300266C(0x104D162C))
	uint32_t g_cssMockVersion = 0;
	uint32_t g_cssLastMockVersionApplied = 0;
	uint8_t g_lastReportedRoomCoinFid = 0xFF;
	uint8_t g_lastReportedRoomCoinCid = 0;
	bool g_lastReportedRoomCoinPlaced = false;
	bool g_lastReportedRoomReady = false;
	bool g_pendingRoomKickSync = false;
	// Milestone 3 & Full Online CSS state: Rooms, Stage Striking, QuickChat, Controller Keypad & CSS Lock
	bool g_onlineCssSession = false;
	bool g_onCssLive = false;
	bool g_cssExitingToMenu = false;
	InPlaceLauncherHandoffState g_inPlaceLauncherHandoff{};
	OnlineCssEntryLifecycle g_cssEntryLifecycle{};

	void ArmPendingOnlineCssReplace(uint32_t sceneNameVa) noexcept
	{
		std::string prevScene;
		BrawlOnlineCore::SearchMode modeSnap = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoomSnap = false;
		if (sceneNameVa == kVaMeleeLocalSeqSceneName)
		{
			g_returnToOnlineMenuOnExit.store(false, std::memory_order_release);
			g_onlineMenuTransitionState.ClearMainMenuOpenFlow();
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
			std::lock_guard lk(g_mtx);
			prevScene = g_currentScene;
			modeSnap = g_activeSearchMode;
			inRoomSnap = g_inRoomSessionMode;
			g_cssEntryLifecycle.ArmEntry(Rollback::GetBootSwapCount());
			g_wasOnCss = false;
			g_cssExitingToMenu = false;
		}
		g_pendingReplaceSceneNameVa.store(sceneNameVa, std::memory_order_release);
		if (sceneNameVa == kVaMeleeLocalSeqSceneName && prevScene == "MenuButtonSequenceScene")
		{
			const std::string fields =
				std::string("{\"action\":\"enter_online_css\",\"mode\":") +
				std::to_string(static_cast<int>(modeSnap)) +
				",\"in_room\":" + (inRoomSnap ? "true" : "false") + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"menu_click",
				Rollback::GetBootSwapCount(),
				prevScene,
				true,
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}
	}
	bool g_cssAutoJoinedThisEntry = false;
	bool g_onlineCssLock = false;
	bool g_localCoinPlaced = false;
	uint8_t g_localLiveFighterId = 0xFF;
	uint8_t g_localLiveCostumeId = 0;
	uint32_t g_cssSceneThis = 0;
	uint32_t g_cssUpdateFrame = 0;
	bool g_cssBuiltForRoom = false;
	uint8_t g_cssLastPanelOccMask = 0xFFu;
	uint8_t g_cssLastPanelHidePromptMask = 0xFFu;
	uint8_t g_cssLastPanelWinVisMask = 0xFFu;
	uint8_t g_cssLastPanelClosedMask = 0xFFu;
	int8_t g_cssLast1v1HideP2 = -1;
	uint32_t g_cssLastRoomLockSig = 0u;
	bool g_cssReadyBannerShown = false;
	bool g_cssLumenTextDirty = false;
	bool g_cssMsbtRefreshPending = false;
	uint32_t g_cssLastSearchSecRendered = UINT32_MAX;
	int g_cssLastCharPickSecRendered = -1;
	bool g_cssHadTransientErrRendered = false;
	bool g_roomOptHasTeams = false;
	BrawlOnlineCore::RoomTeamsMode g_roomOptTeamsMode = BrawlOnlineCore::RoomTeamsMode::Ffa;
	bool g_roomOptHasVis = false;
	BrawlOnlineCore::RoomVisibility g_roomOptVisibility = BrawlOnlineCore::RoomVisibility::Public;
	std::string g_cssLastRoomRenderKey;
	std::string g_cssLastRankedRenderKey;

	BrawlOnlineCore::RoomSnapshot GetEffectiveRoomSnapshot()
	{
		bool charPickActive = false;
		int charPickLocalSlot = -1;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				return g_mockRoomSnapshot;
			charPickActive = g_charPickActive;
			charPickLocalSlot = g_charPickHandover.localSlot;
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			auto snap = BrawlOnlineCore::GetRoomSnapshot();
			if (snap.inRoom && snap.localSlot < 0)
			{
				snap.localSlot = ResolveEffectiveRoomLocalSlot(
					snap.inRoom, snap.localSlot, charPickActive, charPickLocalSlot);
			}
			return snap;
		}
		return {};
	}

	// True room slot ordering (panelIdx == roomSlot), matching PPOnline so P1..P4 match identically on every screen.

	bool g_inRoomSessionMode = false;


	std::vector<BoundLumenText> g_cssBoundLumenTexts;
	bool g_roomLocalReady = false;
	bool g_wasOnCss = false;
	bool g_inTwosPartyMode = false;
	bool g_directPeerConnected = false;
	std::string g_directOpponentName;
	bool g_pairedCssPeerActive = false;
	std::string g_pairedCssOpponentName;
	bool g_pairedCssLocalReady = false;
	bool g_pairedCssRemoteReady = false;
	std::atomic<int> g_cssDisconnectHoldFrames{ 0 };
	std::atomic<bool> g_quickChatOpen{ false };
	std::string g_rankedOpponentName;
	bool g_roomBarFocused = false;
	int g_roomBarFocusIdx = 0; // 0=Rules, 1=Teams, 2=Vis, 3=SitOut, 4..7=Slots P1..P4
	int g_roomKickHoldFrames = 0;
	int g_roomKickHoldSlot = -1;
	RoomRulesConfig g_roomRules{};
	ReplayRuleOverrides g_replayRuleOverrides{};
	int g_withFriendsCursor = 0;
	int g_roomRulesCursor = 0;
	int g_pingPopupCursor = 1;
	int g_pingPopupGuardFrames = 0;
	std::string g_keypadSuggestionFull;
	std::string g_keypadGhostSuffix;
	uint32_t g_keypadSuggestIndex = 0u;


	SavedOfflineRules g_savedOfflineRules{};

	std::atomic<uint32_t> g_pingCheckThresholdMs{ 180u };
	bool g_pingCheckActive = false;
	uint32_t g_pingCheckMeasuredMs = 0;
	uint8_t g_pingCheckMyAnswer = 0;   // 0=none, 1=play, 2=cancel
	uint8_t g_pingCheckPeerAnswer = 0; // 0=none, 1=play, 2=cancel
	std::chrono::steady_clock::time_point g_pingCheckOpenedAt{};
	BrawlOnlineCore::MatchHandover g_pingCheckHandover{};
	MatchSetup g_pingCheckSetup{};
	bool g_pingCheckEnableCharPick = false;
	bool g_pingCheckSkipStageStrike = false;

	bool g_charPickActive = false;
	bool g_charPickMyLocked = false;
	bool g_charPickPeerLocked = false;
	std::array<S4cpPeerSlotPick, 8> g_charPickPeerSlots{};
	uint8_t g_charPickExpectedPeerMask = 0u;
	uint8_t g_charPickLockedPeerMask = 0u;
	int g_charPickWinnerSlot = -1; // -1 = Game 1 blind, >=0 = Game 2+ winner-first
	uint8_t g_charPickPeerFighter = 0xFF;
	uint8_t g_charPickPeerCostume = 0;
	uint8_t g_charPickPeerPortColor = 0xFF;
	bool g_charPickPeerHasHandicap = false;
	uint8_t g_charPickPeerHandicapIdx = 0;
	bool g_charPickPeerHasKeyConfig = false;
	std::array<uint8_t, 60> g_charPickPeerKeyConfig{};
	std::string g_charPickPeerNametag;
	PlayerSetup g_charPickPeerMii{};
	std::atomic<bool> g_restoredPortColorThisCssVisit{ false };
	std::string g_charPickPeerName;
	std::chrono::steady_clock::time_point g_charPickDeadline{};
	BrawlOnlineCore::MatchHandover g_charPickHandover{};
	bool g_charPickSkipStageStrike = false;
	bool g_rankedCharPickRatedCommitted = false;
	uint32_t g_rankedCharPickArmCssFrame = 0u;
	uint64_t g_rankedCharPickArmBootSwap = 0u;
	std::atomic<bool> g_rankedCharPickPreCommitMask{ false };
	bool g_pendingEnableCharPick = false;
	bool g_pendingSkipPingCheck = false;
	bool g_injectedEnableCharPick = false;
	bool g_injectedSkipPingCheck = false;

	bool g_desyncDetectedInGame = false;
	int g_desyncCountdownFrames = 0;
	uint32_t g_desyncRecoveryCount = 0;
	std::atomic<bool> g_testDesyncTrigger{ false };
	std::atomic<int> g_pauseQuitHintFrames{ 0 };
	uint64_t g_lastChatSerial = 0;
	uint64_t g_lastSeenChatLineId = 0;
	std::string g_keypadText;
	int g_keypadRow = 0;
	int g_keypadCol = 0;
	bool g_keypadOpenedFromCss = false;
	std::vector<std::string> g_recentCodes;
	int g_recentCodeIdx = 0;
	std::string g_onlineCssTransientError;
	std::chrono::steady_clock::time_point g_onlineCssErrorUntil{};
	// Controller edge/repeat tracking (deduplicated once per bootSwapCount)
	uint64_t g_lastVpadTickFrame = UINT64_MAX;
	bool g_pendingReturnToMenusFromLocked = false;
	uint8_t g_lastLauncherJoinSeq = 0;
	uint8_t g_lastLauncherCreateSeq = 0;
	uint8_t g_lastLauncherDirectSeq = 0;
	bool g_launcherSeqInitialized = false;
	BootCurtainArmedIpcSig g_lastBootCurtainArmedIpcSig{};
	uint32_t g_stageSelectCtorHits = 0;
	uint32_t g_friendListCtorHits = 0;
	uint32_t g_disabledBtnBlockHits = 0;
	uint32_t g_cssOfflineBtnSuppressedHits = 0;
	uint32_t g_cssOfflineExitBlockedHits = 0;
	uint8_t g_lastObservedStageId = 0xFF;
	std::string g_activeMatchId;
	uint32_t g_activeGameNumber = 0;
	uint16_t g_roomMatchSeq = 0u;
	std::string g_lastReportedRoomScene;
	uint8_t g_lastReportedRoomScreen = 0xFF;

	// Layer C Phase 4: MatchResult winner tracking, Bo3 progression, LRAS & disconnect state

	MatchResultSummary g_lastMatchResult{};
	std::array<uint16_t, 8> g_setWins{};
	uint32_t g_recordedResultForGame = 0;
	bool g_hasActiveHandover = false;
	BrawlOnlineCore::MatchHandover g_activeHandover{};
	bool g_hasInjectedTestHandover = false;
	bool g_injectedSkipStageStrike = false;
	BrawlOnlineCore::MatchHandover g_injectedTestHandover{};
	bool g_pendingBo3NextGame = false;
	int g_bo3LastWinnerSlot = -1;
	PairedRematchState g_pairedRematchState = PairedRematchState::Idle;
	uint32_t g_pairedRematchCount = 0u;
	uint8_t g_randomPickMask = 0u;
	uint8_t g_randomCostumePrefMask = 0u;
	std::array<uint8_t, 8> g_randomSlotWireBytes{};
	uint8_t g_pairedAllPeersUnownedDlcStageMask = 0u;
	std::string g_offlineLaunchRandomSessionId;
	uint32_t g_saltyRunbackCount = 0u;
	uint8_t g_pairedLastStageId = 0xFFu;
	std::string g_pairedOpponentName;
	std::chrono::steady_clock::time_point g_pairedLastPeerRxAt{};
	bool g_pairedPeerEverHeardOnCss = false;
	std::atomic<bool> g_shutdownDisconnectSent{ false };
	HoldZDisconnectTracker g_holdZTracker{};
	std::array<CssHoldZTracker, 3> g_pairedUnlockedHoldZ{};
	uint64_t g_matchResultWallMs = 0u;
	uint32_t g_resultUpdateTicks = 0u;
	bool g_gameEndSlowMoCompleted = false;
	std::atomic<bool> g_preMatchWaitingPeer{ false };
	std::atomic<uint64_t> g_preMatchWaitElapsedMs{ 0u };
	bool g_pendingClearHandoverOnReturn = false;
	bool g_pendingReenterStageSelectAfterCss = false;
	SssEnterTransitionTracker g_sssEnterTransition{};
	std::atomic<bool> g_pendingLrasAbort{ false };
	std::atomic<bool> g_pendingMeleeAbortFlags{ false };
	std::atomic<bool> g_loggedUnpausedAbort{ false };
	std::atomic<bool> g_loggedLrasFadeAbort{ false };
	std::atomic<bool> g_abortingToCss{ false };
	std::atomic<uint32_t> g_battleCtrlThis{ 0 };
	std::atomic<uint32_t> g_matchCtrlThis{ 0 };
	std::atomic<uint32_t> g_liveMatchFrameCached{ 0 };


	std::mutex g_gpTraceMtx;
	std::array<GameplayTraceEntry, 64> g_gpTraceRing{};
	int32_t g_lastLoggedChkFrame = -1;

	std::atomic<uint32_t> g_lastInMatchVpadHold{ 0 };
	uint64_t g_abortReturnDeadlineFrame = 0;
	int g_lrasHoldFrames = 0;
	uint64_t g_lrasLastSimFrame = UINT64_MAX;
	int32_t g_lrasAbortSimFrame = -1;
	bool g_remoteLrasAbortLatched = false;
	bool g_peerDisconnectedLatched = false;
	bool g_midMatchPeerDisconnectedThisGame = false;
	int g_disconnectCountdownFrames = 0;
	bool g_finalizeWinnerSeen = false;
	bool g_matchEndedSeen = false;

	// Layer C Phase 3: Native StageSelectScene stage striking & real-time P2P "S4SS" UDP sync state
	std::atomic<bool> g_inOnlineStageStrike{ false };
	std::atomic<bool> g_pendingEnterStageSelect{ false };
	std::atomic<bool> g_sssLocksDirty{ false };
	std::atomic<int> g_sssPendingSfx{ -1 };
	uint32_t g_sssSceneThis = 0;
	uint32_t g_sssIconGridPtr = 0;
	std::atomic<uint32_t> g_sssUpdateFrames{ 0u };
	uint32_t g_sssHeaderDoc = 0;
	uint32_t g_sssHeaderTextId = 0;
	uint32_t g_sssHeaderPoolSlot = UINT32_MAX;
	std::string g_sssLastHeaderText;
	std::string g_sssLastTimerText;
	bool g_sssDumpedStageTable = false;
	std::unordered_set<uint32_t> g_sssLoggedMaxPIds;
	std::unordered_set<std::string> g_sssLoggedTitleTexts;
	std::unordered_set<std::string> g_sssLoggedUtf16Texts;
	bool g_logMsbtLabels = false;
	bool g_hasBuildMatchFromCss = false;
	bool g_hasStateStackReplaceTop = false;
	bool g_hasEnterState2 = false;
	bool g_hasSssChangePage = false;
	std::atomic<bool> g_sssPeerLeftRemote{ false };
	SssPageSyncCrdt g_sssPageSyncCrdt{};
	bool g_hasLumenSetTextUtf16BySlot = false;
	bool g_hasUiSfxPlay = false;
	bool g_hasUiSfxSetPitch = false;
	bool g_hasUiSfxRelease = false;
	bool g_hasLumenMcGetChild = false;
	bool g_hasLumenMcSetLabel = false;
	bool g_hasLumenMcGotoAndStop = false;
	bool g_hasLumenMcReleaseHandle = false;
	bool g_hasPendingNetHandover = false;
	BrawlOnlineCore::MatchHandover g_pendingNetHandover{};
	uint32_t g_sssIllegalClickRejects = 0;


	std::array<RemoteSssHover, 4> g_s4ssRemoteHover{};
	std::atomic<uint8_t> g_s4ssLocalHoverStage{ 0xFF };
	std::atomic<uint8_t> g_s4ssLocalIsOmega{ 0 };
	std::atomic<bool> g_s4ssLocalCursorValid{ false };
	std::atomic<int16_t> g_s4ssLocalCursorX{ -1 };
	std::atomic<int16_t> g_s4ssLocalCursorY{ -1 };
	std::atomic<uint8_t> g_s4ssLocalCursorPage{ 0xFF };
	std::atomic<bool> g_sssAnyonePicksActive{ false };
	std::atomic<bool> g_sssPendingRandomTrigger{ false };
	std::atomic<uint8_t> g_sssLockedPadSource{ 0 };
	std::atomic<uint32_t> g_sssLockedGcPort{ 0 };
	std::atomic<uint32_t> g_sssLockedKpadChannel{ 0 };
	std::atomic<uint32_t> g_sssLockedVpadChannel{ 0 };

	LocalOnlinePadBinding LoadLocalOnlinePadBinding() noexcept
	{
		return LocalOnlinePadBinding::Unpack(g_localOnlinePadState.binding.load(std::memory_order_acquire));
	}

	bool StoreLocalOnlinePadBinding(const LocalOnlinePadBinding& binding, bool allowCssCursorRebind) noexcept
	{
		LocalOnlinePadBinding norm = binding;
		norm.gcPort &= 7u;
		if (norm.kpadChannel > 6u)
			norm.kpadChannel = 6u;
		norm.vpadChannel &= 1u;
		const uint32_t packedNew = norm.Pack();
		const uint32_t packedOld = g_localOnlinePadState.binding.exchange(packedNew, std::memory_order_acq_rel);
		const LocalOnlinePadBinding oldB = LocalOnlinePadBinding::Unpack(packedOld);
		g_activeLocalSource.store(static_cast<uint8_t>(norm.source), std::memory_order_release);
		g_activeLocalGcPort.store(static_cast<uint32_t>(norm.gcPort), std::memory_order_release);
		g_localSourceExplicitlyChosen.store(norm.explicitlyChosen, std::memory_order_release);
		if (norm.source == LocalPadSource::Kpad)
			Rollback::SetActiveLocalKpadChannel(static_cast<uint32_t>(norm.kpadChannel));
		const bool padSlotChanged = (ResolveRetailPadSlot(norm) != ResolveRetailPadSlot(oldB));
		if (allowCssCursorRebind && padSlotChanged)
			g_localOnlinePadState.bindingEpoch.fetch_add(1u, std::memory_order_acq_rel);
		return padSlotChanged || (packedNew != packedOld);
	}

	void ResetLocalOnlinePadBinding() noexcept
	{
		g_localOnlinePadState.Reset();
		g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::Vpad), std::memory_order_release);
		g_activeLocalGcPort.store(0u, std::memory_order_release);
		g_localSourceExplicitlyChosen.store(false, std::memory_order_release);
		g_sssLockedPadSource.store(0u, std::memory_order_release);
		g_sssLockedGcPort.store(0u, std::memory_order_release);
		g_sssLockedKpadChannel.store(0u, std::memory_order_release);
		g_sssLockedVpadChannel.store(0u, std::memory_order_release);
		Rollback::SetActiveLocalKpadChannel(0u);
	}
	bool g_sssStartNeedRelease = true;
	bool g_sssPrevPlusHeld = false;
	AnyonePicksCoordinator g_sssAnyonePicksCoord{};
	TurnBasedSssDecidedAckState g_sssTurnDecidedAck{};
	SeededRandomStagePool g_directRandomStagePool{};
	std::string g_directRandomStagePoolKey{};
	smash4_online::OfflineWeightedRandomStageSelector g_offlineRandomStageSelector{};
	uint32_t g_s4ssFrameTick = 0;


	const char* Smash4StageShortName(uint8_t stageId) noexcept
	{
		switch (stageId)
		{
		case 1:  return "BF";
		case 2:  return "FD";
		case 3:  return "MarioGal";
		case 4:  return "Mushroom";
		case 5:  return "MarioCir";
		case 6:  return "LuigiMan";
		case 7:  return "Delfino";
		case 8:  return "MarioCrB";
		case 9:  return "JungleH";
		case 10: return "Kongo64";
		case 11: return "Skyloft";
		case 12: return "BridgeEl";
		case 13: return "Pyrosph";
		case 14: return "Norfair";
		case 15: return "Woolly";
		case 16: return "YoshiIsl";
		case 17: return "Cave";
		case 18: return "Halberd";
		case 19: return "OGA";
		case 20: return "Lylat";
		case 21: return "Kalos";
		case 22: return "Stadium2";
		case 23: return "PortTown";
		case 24: return "Garden";
		case 25: return "Coliseum";
		case 26: return "CastleSg";
		case 27: return "Gamer";
		case 28: return "Onett";
		case 29: return "T&C";
		case 30: return "SV";
		case 31: return "Palutena";
		case 32: return "Skyworld";
		case 33: return "Wuhu";
		case 34: return "Pilot";
		case 35: return "WiiFit";
		case 36: return "Boxing";
		case 37: return "Gaur";
		case 38: return "Temple";
		case 39: return "DuckHunt";
		case 40: return "Wreck";
		case 41: return "75m";
		case 42: return "FlatZone";
		case 43: return "Wily";
		case 44: return "PacLand";
		case 45: return "Windy";
		case 46: return "Miiverse";
		case 47: return "BigBF";
		case 48: return "DL64";
		case 49: return "Suzaku";
		case 50: return "Peach64";
		case 51: return "Hyrule64";
		case 52: return "MarioMkr";
		case 53: return "Pirate";
		case 54: return "Midgar";
		case 55: return "Umbra";
		default: return "Stage";
		}
	}

	const char* Smash4FighterName(uint8_t fid) noexcept
	{
		return CanonicalSmash4FighterName(fid);
	}


	std::mutex g_msbtMtx;
	std::unordered_map<std::string, MsbtSlot> g_msbtOverrides;
	uint32_t g_msbtNextSlot = 0;
	std::unordered_set<std::string> g_loggedMsbtLabels;


	SelfTestState g_selfTest;

	// Lock-free bounded scene-load bake window (zero g_mtx on GPU thread; works offline and online).
	struct SceneLoadBakeWindow
	{
		static constexpr uint64_t kDurationMs = 2500u;
		std::atomic<uint64_t> untilMs{ 0u };
		std::atomic<bool> inCharaMakeEditor{ false };

		static uint64_t NowMs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		static bool MatchesTargetScene(const char* sceneName, size_t len) noexcept
		{
			if (!sceneName || len == 0u)
				return false;
			return ShouldArmSceneLoadSyncCompileForScene(std::string_view(sceneName, len));
		}

		void Arm(const char* sceneName, size_t len) noexcept
		{
			if (!MatchesTargetScene(sceneName, len))
				return;
			const uint64_t targetMs = NowMs() + kDurationMs;
			uint64_t prev = untilMs.load(std::memory_order_relaxed);
			while (prev < targetMs && !untilMs.compare_exchange_weak(
				       prev, targetMs, std::memory_order_release, std::memory_order_relaxed))
			{
			}
		}

		bool IsActive() const noexcept
		{
			const uint64_t deadlineMs = untilMs.load(std::memory_order_acquire);
			if (deadlineMs == 0u)
				return false;
			return NowMs() < deadlineMs;
		}

		void OnSceneChange(std::string_view targetScene) noexcept
		{
			const bool next = ResolveInCharaMakeEditorSceneOnSceneChange(
				targetScene, inCharaMakeEditor.load(std::memory_order_acquire));
			inCharaMakeEditor.store(next, std::memory_order_release);
		}

		void ResetCharaMakeEditor() noexcept
		{
			inCharaMakeEditor.store(false, std::memory_order_release);
		}

		bool IsInCharaMakeEditor() const noexcept
		{
			return inCharaMakeEditor.load(std::memory_order_acquire);
		}
	};

	SceneLoadBakeWindow g_sceneLoadBakeWindow{};

	void UpdateCharaMakeEditorSyncScene(std::string_view targetScene) noexcept
	{
		g_sceneLoadBakeWindow.OnSceneChange(targetScene);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsCharaMakeEditorSyncCompileScene(targetScene))
		{
			std::lock_guard lk(g_mtx);
			g_cssMiiSpecialsBaselineLoaded = false;
			g_cssMiiSpecialsOverride.clear();
			g_cssMiiSpecialsActiveCreateIdHex.clear();
			g_cssMiiSpecialsActiveBaseline = { 0u, 0u, 0u, 0u };
			for (auto& sl : g_offlineCssMiiSlots)
			{
				sl.baselineLoaded = false;
				sl.override.clear();
				sl.activeCreateIdHex.clear();
				sl.activeBaselineSpecials = { 0u, 0u, 0u, 0u };
			}
		}
#endif
	}

	void ResetCharaMakeEditorSyncScene() noexcept
	{
		g_sceneLoadBakeWindow.ResetCharaMakeEditor();
	}

	void ArmSceneLoadSyncCompileWindow(const char* sceneName, size_t len) noexcept
	{
		g_sceneLoadBakeWindow.Arm(sceneName, len);
	}

	bool IsSceneLoadSyncCompileWindowActive() noexcept
	{
		return g_sceneLoadBakeWindow.IsActive();
	}

	void InitDlcEntitlementFallbackFromEnv() noexcept
	{
		const bool envHasDlc = ParseLocalHasDlcFromEnv(std::getenv("FORGLORY_HAS_DLC"));
		const uint8_t initStageMask = envHasDlc ? 0u : kAllDlcStagesUnownedMask;
		g_dlcEntitlementProbed.store(false, std::memory_order_release);
		g_localMissingDlcFighterMask.store(envHasDlc ? 0u : kAllDlcFightersMissingMask, std::memory_order_release);
		g_localUnownedDlcStageMask.store(initStageMask, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::CoreBackend::SetLocalUnownedDlcStageMask(initStageMask);
#endif
	}

	uint8_t GetLocalMissingDlcFighterMask() noexcept
	{
		return g_localMissingDlcFighterMask.load(std::memory_order_acquire);
	}

	uint8_t GetLocalUnownedDlcStageMask() noexcept
	{
		return g_localUnownedDlcStageMask.load(std::memory_order_acquire);
	}

	bool HasFullRankedDlcEntitlement() noexcept
	{
		const bool envHasDlc = ParseLocalHasDlcFromEnv(std::getenv("FORGLORY_HAS_DLC"));
		return HasFullRankedDlcEntitlementFromState(envHasDlc, GetLocalUnownedDlcStageMask());
	}

	uint8_t GetLocalRandomWireByte() noexcept
	{
		return EncodeRandomSlotWireByte(GetLocalRandomCostumePrefByte(), GetLocalMissingDlcFighterMask());
	}

	void ProbeLocalDlcEntitlementFromGuestIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (g_dlcEntitlementProbed.load(std::memory_order_acquire))
			return;
		if (Rollback::IsResimulating() || g_inMeleeScene.load(std::memory_order_acquire))
			return;
		if (!g_hasUnlockIsFighterAvailable || !g_hasUnlockIsStageAvailable)
			return;
		if (!memory_isAddressRangeAccessible(kVaUnlockMgrGlobalPtr, 4u) ||
		    !memory_isAddressRangeAccessible(kVaDlcParamMgrGlobalPtr, 4u) ||
		    !memory_isAddressRangeAccessible(kVaStageParamMgrGlobalPtr, 4u))
		{
			return;
		}
		const uint32_t unlockMgr = ReadBE32(kVaUnlockMgrGlobalPtr);
		const uint32_t dlcParamMgr = ReadBE32(kVaDlcParamMgrGlobalPtr);
		const uint32_t stageParamMgr = ReadBE32(kVaStageParamMgrGlobalPtr);
		if (unlockMgr < 0x10000000u || dlcParamMgr < 0x10000000u || stageParamMgr < 0x10000000u)
			return;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		uint8_t missingFighters = 0u;
		for (uint8_t fid = kDlcFighterIdFirst; fid <= kDlcFighterIdLast; ++fid)
		{
			const uint32_t args[2] = { static_cast<uint32_t>(fid), 4u };
			const auto res = PoyoBridge::CallGuestFull(ctx, kVaUnlockIsFighterAvailable, args, 2u, nullptr, 0u);
			if ((res.r3 & 0xFFu) == 0u)
				missingFighters |= static_cast<uint8_t>(1u << (fid - kDlcFighterIdFirst));
		}
		uint8_t unownedStages = 0u;
		for (uint16_t sid = kDlcStageIdFirst; sid <= kDlcStageIdLast; ++sid)
		{
			const uint32_t args[2] = { static_cast<uint32_t>(sid), 4u };
			const auto res = PoyoBridge::CallGuestFull(ctx, kVaUnlockIsStageAvailable, args, 2u, nullptr, 0u);
			if ((res.r3 & 0xFFu) == 0u)
				unownedStages |= static_cast<uint8_t>(1u << (sid - kDlcStageIdFirst));
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;

		g_localMissingDlcFighterMask.store(missingFighters, std::memory_order_release);
		g_localUnownedDlcStageMask.store(unownedStages, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::CoreBackend::SetLocalUnownedDlcStageMask(unownedStages);
#endif
		g_dlcEntitlementProbed.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force,
			"[Smash4Online] Probed live AOC DLC ownership: missingFighterMask=0x{:02x} unownedStageMask=0x{:02x}",
			static_cast<unsigned>(missingFighters), static_cast<unsigned>(unownedStages));
	}

	void SetSoundMgrOnlineAllowDlcBgm(PoyoBridge::GuestHookContext& ctx, bool allow) noexcept
	{
		if (!g_hasSoundMgrSetOnlineAllowDlcBgm || Rollback::IsResimulating())
			return;
		if (!memory_isAddressRangeAccessible(kVaSoundMgrPtr, 4u))
			return;
		const uint32_t soundMgr = ReadBE32(kVaSoundMgrPtr);
		if (soundMgr < 0x10000000u || !memory_isAddressRangeAccessible(soundMgr + kSoundMgrOnlineAllowDlcBgmOff, 1u))
			return;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		PoyoBridge::CallGuest(ctx, kVaSoundMgrSetOnlineAllowDlcBgm, kVaSoundMgrPtr, allow ? 1u : 0u);
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool IsOnlineMode() noexcept
	{
		return ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode();
	}

	void SetOnlineMode(bool active) noexcept
	{
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(active);
	}

	bool IsActiveMatchPauseEnabled() noexcept
	{
		return g_activeMatchPauseEnabled.load(std::memory_order_acquire);
	}

	bool IsOnlineSessionActive() noexcept
	{
		const State st = g_state.load(std::memory_order_acquire);
		if (st == State::RankedCharPick ||
		    st == State::StageStriking ||
		    st == State::LaunchingMatch ||
		    st == State::InMatchRollback)
		{
			return true;
		}
		if (Rollback::IsNetConnected())
			return true;
		std::lock_guard lk(g_mtx);
		return g_pingCheckActive || g_charPickActive ||
		       (g_pairedRematchState == PairedRematchState::ActiveOnCss) ||
		       g_inRoomSessionMode || g_directPeerConnected;
	}

	bool ShouldForceSyncPipelineCompile() noexcept
	{
		// Keep upstream Cemu-Poyo async Vulkan/Metal pipeline compilation enabled everywhere for TV/DRC,
		// TrainingScene, PracticeScene, and 3D gameplay, while synchronously compiling tiny one-shot
		// offscreen color RTT bakes (<=1024x1024) during the bounded 2.5s Mii or MeleeScene bake window
		// or inside the in-game Mii Fighter Editor (CharaMake) so cold caches never drop fighter/Mii RTT bakes.
		if (g_sceneLoadBakeWindow.IsInCharaMakeEditor())
			return true;
		bool miiBakeActive = false;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			miiBakeActive = ForGloryOnline::Extensions::IsMiiOffscreenBakeWindowActive();
#endif
		return miiBakeActive || IsSceneLoadSyncCompileWindowActive();
	}

	bool ShouldForceFullFrameMiiCaptureSync() noexcept
	{
		return g_sceneLoadBakeWindow.IsInCharaMakeEditor();
	}

	uint32_t GetOutputShaderStageFlags() noexcept
	{
		return g_outputShaderStageFlags.load(std::memory_order_acquire);
	}

	const std::vector<StageCatalogEntry>& GetStageCatalog()
	{
		return DefaultStageCatalog();
	}


} // namespace Smash4Online
