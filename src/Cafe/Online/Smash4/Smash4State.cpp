#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#if defined(ENABLE_4GLORY_PLUGIN)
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
	std::atomic<bool> g_coreInited{ false };
	std::atomic<State> g_state{ State::Disabled };
	std::atomic<MatchLifecyclePhase> g_lifecyclePhase{ MatchLifecyclePhase::Disabled };
	ExitDisposition g_exitDisposition = ExitDisposition::None;

	void TransitionPhaseLocked(MatchLifecyclePhase next, ExitDisposition disp) noexcept
	{
		g_lifecyclePhase.store(next, std::memory_order_release);
		g_state.store(MatchLifecyclePhaseToState(next), std::memory_order_release);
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
		    next == MatchLifecyclePhase::ReturningToCss)
		{
			g_onCssLive = false;
			BumpFilterSnapEpoch();
		}
		if (next == MatchLifecyclePhase::LaunchingMatch)
		{
			g_recordedResultForGame = 0u;
			g_finalizeWinnerSeen = false;
			g_matchEndedSeen = false;
			g_matchResultWallMs = 0u;
			g_resultUpdateTicks = 0u;
			g_gameEndSlowMoCompleted = false;
			g_peerDisconnectedLatched = false;
			g_disconnectCountdownFrames = 0;
			g_lrasHoldFrames = 0;
			g_lrasLastSimFrame = UINT64_MAX;
		}
		else if (next == MatchLifecyclePhase::MatchEndedPendingExit)
		{
			g_peerDisconnectedLatched = false;
			g_disconnectCountdownFrames = 0;
			g_lrasHoldFrames = 0;
		}
		else if (next == MatchLifecyclePhase::CssInteractive)
		{
			g_exitDisposition = ExitDisposition::None;
		}
		if (next == MatchLifecyclePhase::Searching ||
		    next == MatchLifecyclePhase::CharPick ||
		    next == MatchLifecyclePhase::StageStriking ||
		    next == MatchLifecyclePhase::LaunchingMatch ||
		    next == MatchLifecyclePhase::InMatchActive ||
		    next == MatchLifecyclePhase::MatchEndedPendingExit ||
		    next == MatchLifecyclePhase::ReturningToCss)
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
	uint64_t g_cssEnteredBootFrame = 0;
	bool g_seenCssEnterState = false;
	bool g_pendingBaseCapture = false;
	bool g_pendingLaunch = false;
	std::atomic<bool> g_pendingForceLaunchGuest{ false };
	std::atomic<bool> g_pendingEnterPractice{ false };
	std::atomic<bool> g_awaitingPracticeLaunch{ false };
	std::atomic<bool> g_inPracticeQueue{ false };
	std::atomic<bool> g_practiceFighterActivated{ false };
	std::atomic<bool> g_pendingExitPracticeToCss{ false };
	std::atomic<bool> g_awaitingEnterState3{ false };
	std::atomic<SssSceneLifecycle> g_sssLifecycle{ SssSceneLifecycle::Inactive };
	bool g_hasReplaceSceneIfNamed = false;
	bool g_hasScenePush = false;
	bool g_hasStateQueueClear = false;
	bool g_hasStateQueuePush = false;
	bool g_hasPracticeUpdateMatchState = false;
	bool g_hasPracticeActivateHelpers = false;
	std::atomic<bool> g_bootToOnlinePending{ false };
	std::atomic<bool> g_bootToOnlineWantWifiView{ false };
	std::atomic<bool> g_bootJoinCurtainActive{ false };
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
		g_bootJoinCurtainFading = false;
		g_bootJoinCurtainLabel = (label && label[0]) ? std::string(label) : std::string("Entering Online CSS...");
		g_bootJoinCurtainActive.store(true, std::memory_order_release);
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
		g_bootJoinCurtainFading = false;
		g_bootJoinCurtainLabel.clear();
	}

	EffectiveHandicapPolicy GetActiveOnlineHandicapPolicy() noexcept
	{
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoom = false;
		bool roomHandicap = false;
		uint16_t roomMaxPct = 0u;
		bool hasRulesetCode = false;
		{
			std::lock_guard lk(g_mtx);
			searchMode = g_activeSearchMode;
			inRoom = g_inRoomSessionMode;
			roomHandicap = g_roomRules.handicap;
			roomMaxPct = g_roomRules.handicapMaxPercent;
			hasRulesetCode = !g_roomRules.rulesetCode.empty();
		}
		uint8_t modMode = 0u;
		uint16_t modMaxPct = 0u;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			ForGloryOnline::Extensions::GetDefaultOnlineHandicapPolicy(modMode, modMaxPct);
#endif
		const bool modAllows = (modMode == 2u);
		if (inRoom)
		{
			if (roomHandicap)
			{
				const uint16_t req = (roomMaxPct > 0u)
					? roomMaxPct
					: ((modAllows && modMaxPct > 0u) ? modMaxPct : kMaxRoomCustomHandicapPct);
				return ResolveEffectiveHandicapPolicy(searchMode, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, req);
			}
			if (!hasRulesetCode && modAllows)
			{
				const uint16_t req = (modMaxPct > 0u) ? modMaxPct : kMaxDirectHandicapPct;
				return ResolveEffectiveHandicapPolicy(searchMode, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, req);
			}
			return { 0u, 0u };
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
	bool g_hasRememberedPick = false;
	bool g_restoredPickThisVisit = false;
	bool g_restoredPickActive = false;
	std::string g_rememberedNameTag;
	uint8_t g_rememberedNameTagIdx = 120u;
	std::atomic<bool> g_restoredNameTagThisCssVisit{ false };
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
	std::atomic<uint32_t> g_lastPrimaryHoldCanonical{ 0u };
	std::atomic<uint32_t> g_pendingCssSfx{ 0u };
	int g_roomRulesTab = 0; // 0=RULES, 1=MORE RULES, 2=MATCH SETUP, 3=STAGE SWITCH, 4=ITEMS, 5=LOCAL
	int g_roomStageSwitchCursor = 0;
	std::string g_roomRulesToast;
	std::chrono::steady_clock::time_point g_roomRulesToastUntil{};
	std::string g_lastSyncedRulesSig;
	bool g_rulesSigInitialized = false;
	std::vector<BrawlOnlineCore::RoomRulesetEntry> g_availableRulesets;
	int g_selectedRulesetIdx = 0;
	int g_lastRoomLocalSlot = -1;
	uint32_t g_roomSlotTransitionFrame = 0;
	bool g_cssCoinEntrySnapPending = true;
	bool g_panelP1McForced = false;
	// Persistence state (flushed off-hook on OnFrameBoundary / Shutdown)
	std::string g_onlineDir;
	std::string g_loadedPickUid;
	bool g_loadedPickAttempted = false;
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
	uint32_t g_sssBottomBarHiddenCount = 0u;
	thread_local bool g_inCommitSlotEntry = false;
	thread_local bool g_inPanelTextWrite = false;

	std::array<SourceInputState, 3> g_srcInput{}; // 0=VPAD, 1=KPAD, 2=GC
	std::atomic<uint8_t> g_resetInputEdgesMask{ 0u };

	// Layer C: Search/mode HUD + Direct/Room code prompt state
	BrawlOnlineCore::SearchMode g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
	std::string g_activeConnectCode;
	DeferredMatchmakingQueueGate<BrawlOnlineCore::SearchMode> g_deferredQueue;
	bool g_pendingOnlineMenuIntent = false;
	bool g_pendingDirectPromptOnCss = false;
	std::chrono::steady_clock::time_point g_searchStartedAt{};
	CodePromptKind g_codePrompt = CodePromptKind::None;
	std::string g_codePromptError;
	std::string g_quickChatBanner;
	std::chrono::steady_clock::time_point g_quickChatUntil{};
	bool g_hasSceneReqSetName = false;
	bool g_hasMenuTearDown = false;
	bool g_hasPopScene = false;
	bool g_hasMenuSeqTransition = false;
	bool g_hasMenuBtnSeqUpdate = false;
	bool g_hasCssBaseFinalize = false;
	bool g_hasSetTeamRules = false;
	bool g_hasGetGameState = false;
	bool g_hasResolveAppState = false;
	bool g_hasStateLrasDone = false;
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
	bool g_cssHadTransientErrRendered = false;
	bool g_roomOptHasTeams = false;
	BrawlOnlineCore::RoomTeamsMode g_roomOptTeamsMode = BrawlOnlineCore::RoomTeamsMode::Ffa;
	bool g_roomOptHasVis = false;
	BrawlOnlineCore::RoomVisibility g_roomOptVisibility = BrawlOnlineCore::RoomVisibility::Public;
	std::string g_cssLastRoomRenderKey;

	BrawlOnlineCore::RoomSnapshot GetEffectiveRoomSnapshot()
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				return g_mockRoomSnapshot;
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			return BrawlOnlineCore::GetRoomSnapshot();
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
	int g_charPickWinnerSlot = -1; // -1 = Game 1 blind, >=0 = Game 2+ winner-first
	uint8_t g_charPickPeerFighter = 0xFF;
	uint8_t g_charPickPeerCostume = 0;
	uint8_t g_charPickPeerPortColor = 0xFF;
	bool g_charPickPeerHasKeyConfig = false;
	std::array<uint8_t, 60> g_charPickPeerKeyConfig{};
	std::string g_charPickPeerNametag;
	PlayerSetup g_charPickPeerMii{};
	std::atomic<bool> g_restoredPortColorThisCssVisit{ false };
	std::string g_charPickPeerName;
	std::chrono::steady_clock::time_point g_charPickDeadline{};
	BrawlOnlineCore::MatchHandover g_charPickHandover{};
	bool g_charPickSkipStageStrike = false;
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
	PairedRematchState g_pairedRematchState = PairedRematchState::Idle;
	uint32_t g_pairedRematchCount = 0u;
	uint8_t g_pairedLastStageId = 0xFFu;
	std::string g_pairedOpponentName;
	std::chrono::steady_clock::time_point g_pairedLastPeerRxAt{};
	HoldZDisconnectTracker g_holdZTracker{};
	uint64_t g_matchResultWallMs = 0u;
	uint32_t g_resultUpdateTicks = 0u;
	bool g_gameEndSlowMoCompleted = false;
	std::atomic<bool> g_preMatchWaitingPeer{ false };
	std::atomic<uint64_t> g_preMatchWaitElapsedMs{ 0u };
	bool g_pendingClearHandoverOnReturn = false;
	bool g_pendingReenterStageSelectAfterCss = false;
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
	bool g_peerDisconnectedLatched = false;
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
	bool g_sssStartNeedRelease = true;
	bool g_sssPrevPlusHeld = false;
	AnyonePicksCoordinator g_sssAnyonePicksCoord{};
	SeededRandomStagePool g_directRandomStagePool{};
	std::string g_directRandomStagePoolKey{};
	uint32_t g_s4ssFrameTick = 0;


	const char* Smash4StageShortName(uint8_t stageId) noexcept
	{
		switch (stageId)
		{
		case 1:  return "BF";
		case 2:  return "FD";
		case 3:  return "MarioGal";
		case 4:  return "Mushroom";
		case 5:  return "Delfino";
		case 6:  return "Mariocir";
		case 7:  return "MarioU";
		case 8:  return "LuigiMan";
		case 9:  return "JungleH";
		case 11: return "Kongo";
		case 12: return "Skyloft";
		case 13: return "BridgeEl";
		case 14: return "Temple";
		case 15: return "Pyrosph";
		case 16: return "Norfair";
		case 17: return "PortTown";
		case 18: return "Woolly";
		case 19: return "YoshiIsl";
		case 20: return "Lylat";
		case 21: return "Kalos";
		case 23: return "Halberd";
		case 24: return "Stadium2";
		case 25: return "Coliseum";
		case 26: return "CastleSg";
		case 27: return "FlatZone";
		case 28: return "Palutena";
		case 29: return "T&C";
		case 30: return "SV";
		case 31: return "Gaur";
		case 32: return "Boxing";
		case 33: return "Windy";
		case 34: return "Wuhu";
		case 35: return "Wily";
		case 36: return "Boxing";
		case 37: return "Xeno";
		case 38: return "Cave";
		case 39: return "DuckHunt";
		case 40: return "Pilot";
		case 41: return "Wreck";
		case 43: return "Onett";
		case 45: return "PacLand";
		case 47: return "BigBF";
		case 48: return "DL64";
		case 49: return "Suzaku";
		case 50: return "Midgar";
		case 51: return "Umbra";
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
		// Keep upstream Cemu-Poyo async Vulkan pipeline compilation enabled everywhere for TV/DRC
		// and main gameplay, while synchronously compiling tiny one-shot offscreen Mii face/HUD
		// color RTTs (<=1024x1024) during the bounded 2.5s Mii bake window so cold caches never
		// drop the sole Mii bust/face drawcall.
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			return ForGloryOnline::Extensions::IsMiiOffscreenBakeWindowActive();
#endif
		return false;
	}

	const std::vector<StageCatalogEntry>& GetStageCatalog()
	{
		static const std::vector<StageCatalogEntry> kCatalog = {
			// Default Starters (5)
			{ 1,  "BF",       "Battlefield",          true,  false },
			{ 2,  "FD",       "Final Destination",    true,  false },
			{ 20, "Lylat",    "Lylat Cruise",         true,  false },
			{ 29, "T&C",      "Town and City",        true,  false },
			{ 30, "SV",       "Smashville",           true,  false },
			// Default Counterpicks (2)
			{ 39, "DuckHunt", "Duck Hunt",            false, true  },
			{ 48, "DL64",     "Dream Land 64",        false, true  },
			// Additional toggleable (14)
			{ 46, "Umbra",    "Umbra Clock Tower",    false, false },
			{ 23, "Halberd",  "Halberd",              false, false },
			{ 5,  "Delfino",  "Delfino Plaza",        false, false },
			{ 26, "CastleSg", "Castle Siege",         false, false },
			{ 11, "Kongo64",  "Kongo Jungle 64",      false, false },
			{ 41, "Miiverse", "Miiverse",             false, false },
			{ 19, "YoshiIsl", "Yoshi's Island",       false, false },
			{ 12, "Skyloft",  "Skyloft",              false, false },
			{ 34, "Wuhu",     "Wuhu Island",          false, false },
			{ 21, "Kalos",    "Kalos Pokemon League", false, false },
			{ 24, "Stadium2", "Pokemon Stadium 2",    false, false },
			{ 3,  "MarioGal", "Mario Galaxy",         false, false },
			{ 8,  "LuigiMan", "Luigi's Mansion",      false, false },
			{ 6,  "MarioCir", "Mario Circuit",        false, false },
		};
		return kCatalog;
	}


} // namespace Smash4Online
