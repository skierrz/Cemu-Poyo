#pragma once

// Internal shared state and cross-module declarations for the Smash 4 USA v304
// online plugin (src/Cafe/Online/Smash4/*). Not intended for external inclusion.

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/DesyncReportWriter.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/PeerUdpSocket.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4Persistence.h"
#include "Cafe/Online/Smash4/Smash4QueueGate.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "smash4_online/mii_sync.h"
#include "smash4_online/replay_format.h"
#endif
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

namespace Rollback
{
	void SetActiveLocalKpadChannel(uint32_t channel) noexcept;
}
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Rollback
{
	struct DesyncDigestV2Summary;
}

namespace Smash4Online::Detail
{
	using namespace Smash4Online::Addresses;

	// ---- Dynamic CODE_CAVE scratch arena (4xM / GraphicPack safe) ----
	extern std::atomic<uint32_t> g_scratchArenaBaseVa;
	bool AllocateScratchArena() noexcept;
	void ReleaseScratchArena() noexcept;

	inline uint32_t ScratchArenaBaseVa() noexcept
	{
		return g_scratchArenaBaseVa.load(std::memory_order_acquire);
	}
	inline uint32_t ResolveScratchVa(uint32_t offset) noexcept
	{
		const uint32_t base = ScratchArenaBaseVa();
		return (base != 0u && offset < kScratchArenaTotalBytes) ? (base + offset) : 0u;
	}
	inline uint32_t VaMsbtPoolBase() noexcept { return ResolveScratchVa(kOffMsbtPoolBase); }
	inline uint32_t VaSceneReqScratch() noexcept { return ResolveScratchVa(kOffSceneReqScratch); }
	inline uint32_t VaTeamRulesScratch() noexcept { return ResolveScratchVa(kOffTeamRulesScratch); }
	inline uint32_t VaSfxHandleScratch() noexcept { return ResolveScratchVa(kOffSfxHandleScratch); }
	inline uint32_t VaLockHandleScratch() noexcept { return ResolveScratchVa(kOffLockHandleScratch); }
	inline uint32_t VaSlotEntry92Scratch() noexcept { return ResolveScratchVa(kOffSlotEntry92Scratch); }
	inline uint32_t VaCpuDialHandleScratch() noexcept { return ResolveScratchVa(kOffCpuDialHandleScratch); }
	inline uint32_t VaWinLabelScratch() noexcept { return ResolveScratchVa(kOffWinLabelScratch); }
	inline uint32_t VaSssChildNameScratch() noexcept { return ResolveScratchVa(kOffSssChildNameScratch); }
	inline uint32_t VaSssHandleScratch() noexcept { return ResolveScratchVa(kOffSssHandleScratch); }
	inline uint32_t VaSssTmpHandleScratch() noexcept { return ResolveScratchVa(kOffSssTmpHandleScratch); }
	inline uint32_t VaSssRootHandleScratch() noexcept { return ResolveScratchVa(kOffSssRootHandleScratch); }
	inline uint32_t VaNothingTmpScratch() noexcept { return ResolveScratchVa(kOffNothingTmpScratch); }
	inline uint32_t VaNothingChildScratch() noexcept { return ResolveScratchVa(kOffNothingChildScratch); }
	inline uint32_t VaNothingNameScratch() noexcept { return ResolveScratchVa(kOffNothingNameScratch); }
	inline uint32_t VaBtn08ChildHandleScratch() noexcept { return ResolveScratchVa(kOffBtn08ChildHandleScratch); }
	inline uint32_t VaCssRuleBoolScratch() noexcept { return ResolveScratchVa(kOffCssRuleBoolScratch); }
	inline uint32_t VaNusPlayTempHandleScratch() noexcept { return ResolveScratchVa(kOffNusPlayTempHandleScratch); }
	inline uint32_t VaNusStopTempHandleScratch() noexcept { return ResolveScratchVa(kOffNusStopTempHandleScratch); }
	inline uint32_t VaCoinPosScratch() noexcept { return ResolveScratchVa(kOffCoinPosScratch); }
	inline uint32_t VaEquipSlotScratch() noexcept { return ResolveScratchVa(kOffEquipSlotScratch); }
	inline uint32_t VaPopupParamScratch() noexcept { return ResolveScratchVa(kOffPopupParamScratch); }

	inline bool IsForGloryMode() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		return LaunchSettings::IsForGloryEnabled();
#else
		return false;
#endif
	}

	inline const char* BrandName() noexcept
	{
		return IsForGloryMode() ? "4Glory" : "BrawlOnline";
	}

	// ---- Guest memory R/W helpers ----
	inline bool IsGuestWritable(uint32_t addr, uint32_t size) noexcept
	{
		return memory_isAddressRangeAccessible(addr, size);
	}

	inline void WriteU8(uint32_t addr, uint8_t val) noexcept
	{
		if (!IsGuestWritable(addr, 1))
			return;
		*reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(addr)) = val;
	}

	inline void WriteBE16(uint32_t addr, uint16_t val) noexcept
	{
		if (!IsGuestWritable(addr, 2))
			return;
		auto* p = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		p[0] = static_cast<uint8_t>((val >> 8) & 0xFFu);
		p[1] = static_cast<uint8_t>(val & 0xFFu);
	}

	inline void WriteBE32(uint32_t addr, uint32_t val) noexcept
	{
		if (!IsGuestWritable(addr, 4))
			return;
		auto* p = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		p[0] = static_cast<uint8_t>((val >> 24) & 0xFFu);
		p[1] = static_cast<uint8_t>((val >> 16) & 0xFFu);
		p[2] = static_cast<uint8_t>((val >> 8) & 0xFFu);
		p[3] = static_cast<uint8_t>(val & 0xFFu);
	}

	inline uint8_t ReadU8(uint32_t addr) noexcept
	{
		if (!memory_isAddressRangeAccessible(addr, 1))
			return 0;
		return *reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(addr));
	}

	inline uint16_t ReadBE16(uint32_t addr) noexcept
	{
		if (!memory_isAddressRangeAccessible(addr, 2))
			return 0;
		const auto* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
	}

	inline uint32_t ReadBE32(uint32_t addr) noexcept
	{
		if (!memory_isAddressRangeAccessible(addr, 4))
			return 0;
		const auto* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		return (static_cast<uint32_t>(p[0]) << 24) |
		       (static_cast<uint32_t>(p[1]) << 16) |
		       (static_cast<uint32_t>(p[2]) << 8) |
		       static_cast<uint32_t>(p[3]);
	}

	inline float ReadBEFloat(uint32_t addr) noexcept
	{
		const uint32_t bits = ReadBE32(addr);
		float v = 0.0f;
		std::memcpy(&v, &bits, sizeof(v));
		return v;
	}

	inline void WriteBEFloat(uint32_t addr, float v) noexcept
	{
		uint32_t bits = 0u;
		std::memcpy(&bits, &v, sizeof(bits));
		WriteBE32(addr, bits);
	}

	// ---- Internal shared structs ----
	struct CommittedPanelState
	{
		uint8_t kind = 0xFFu;
		uint8_t fid = 0xFFu;
		uint8_t cid = 0xFFu;
		uint8_t team = 0xFFu;
		uint32_t mockVer = UINT32_MAX;
	};

	enum class NativePopupPurpose : uint8_t
	{
		None = 0,
		OnlineMenuNotice = 1,
		RankedPingCheck = 2,
		UpdateRequiredConfirm = 3,
		UpdateRequiredNotice = 4,
		ConnectOnlineConfirm = 5,
	};

	struct PendingNativePopup
	{
		bool valid = false;
		uint32_t kind = 0;
		uint32_t focusBtn = 0;
		std::string bodyUtf8;
		NativePopupPurpose purpose = NativePopupPurpose::None;
	};

	struct SourceInputState
	{
		uint64_t lastTickFrame = UINT64_MAX;
		uint32_t prevHold = 0u;
		uint32_t prevDir = 0u;
		int dirHoldFrames = 0;
		int64_t dirLastTickUs = -1;
		int bHoldFramesWhileLocked = 0;
		bool ignoreLockedBReleaseUntilNeutral = false;
		int practiceCancelHoldFrames = 0;
		bool practiceWaitStartRelease = false;
		bool practiceBlockCssStart = false;
		bool lastFrameConsumedByModal = false;
		CssHoldZTracker holdZ{};
		CssHoldZClock holdZClock{};
	};

	struct PanelLumenBinding
	{
		uint32_t lumenDoc = 0;
		uint32_t textId = 0;
		uint32_t poolVa = 0;
		int8_t panelSlot = -1;
		bool isStatus = false;
	};

	struct BoundLumenText
	{
		uint32_t lumenDoc = 0;
		uint32_t textId = 0;
		uint32_t poolVa = 0;
	};

	struct SavedOfflineRules
	{
		bool saved = false;
		std::array<uint8_t, 0x18> live{};
		std::array<uint8_t, 0x18> backup{};
		std::array<uint8_t, 0x10> items{};
		uint32_t globalMode = 0;
	};

	struct MatchResultPlayer
	{
		int8_t kind = 2;
		uint16_t stocks = 0;
		uint16_t damagePercent = 0xFFFFu;
		uint8_t rank = 0xFF;
		uint32_t kos = 0;
		uint32_t falls = 0;
		uint16_t sds = 0;
		uint32_t elimFrame = 0;
	};

	struct MatchResultSummary
	{
		bool valid = false;
		bool isTeamBattle = false;
		uint8_t endReason = 0;
		uint8_t numWinners = 0;
		uint8_t winnerSlot = 0xFF;
		uint8_t winnerTeam = 0xFF;
		uint8_t displayWinnerSlot = 0xFF;
		uint8_t lastPlaceSlot = 0xFF;
		uint32_t gameNumber = 0;
		std::array<MatchResultPlayer, 8> players{};
	};

	struct GameplayTraceEntry
	{
		int32_t frame = -1;
		uint32_t checksum = 0;
		std::string desc;
	};

	struct RemoteSssHover
	{
		bool valid = false;
		uint8_t stageId = 0xFF;
		uint8_t isOmega = 0;
		int16_t cursorX = -1;
		int16_t cursorY = -1;
		bool hasCursor = false;
		uint8_t cursorPage = 0xFF;
		uint64_t lastCursorMs = 0;
		uint64_t lastHoverMs = 0;
	};

	enum class PreMatchOutcome : uint8_t
	{
		Ok = 0,
		Mismatch = 1,
		PendingPingCheck = 2,
	};

	struct SelfTestState
	{
		bool enabled = false;
		int stage = 0; // 0=wait_base, 1=game1_launching, 2=game1_running, 3=game2_launching, 4=game2_running, 5=done
		uint64_t game1ThrPostRestore = 0;
		uint64_t game1HashAt0 = 0;
		uint64_t game1ThrAt0 = 0;
		uint64_t game1VcycAt0 = 0;
		uint64_t game1HashAt60 = 0;
		uint64_t game2HashAt60 = 0;
	};

	struct MsbtSlot
	{
		uint32_t slotIdx = 0;
		std::string utf8;
	};

	// ---- Shared global state (defined in Smash4State.cpp) ----
	extern std::mutex g_mtx;
	extern std::atomic<bool> g_enabled;
	extern std::atomic<bool> g_eligible;
	extern std::atomic<bool> g_activeMatchPauseEnabled;
	extern std::atomic<bool> g_inMeleeScene;
	extern std::atomic<uint32_t> g_outputShaderStageFlags;
	extern std::atomic<bool> g_currentSceneIsResult;
	void UpdateOutputShaderStageFlagsFromGuest() noexcept;
	void ClearOutputShaderStageFlags() noexcept;
	extern std::atomic<bool> g_coreInited;
	void UpdateCharaMakeEditorSyncScene(std::string_view targetScene) noexcept;
	void ResetCharaMakeEditorSyncScene() noexcept;
	extern std::atomic<State> g_state;
	extern std::atomic<MatchLifecyclePhase> g_lifecyclePhase;
	extern ExitDisposition g_exitDisposition;
	void TransitionPhaseLocked(MatchLifecyclePhase next, ExitDisposition disp = ExitDisposition::None) noexcept;
	void TransitionPhase(MatchLifecyclePhase next, ExitDisposition disp = ExitDisposition::None) noexcept;
	extern std::string g_currentScene;
	extern uint32_t g_seqSceneThis;
	extern uint32_t g_sceneMgrThis;
	extern uint32_t g_baseSnapshotSeqSceneThis;
	extern uint32_t g_baseSnapshotSceneMgrThis;
	extern uint32_t g_baseSnapshotCssSceneThis;
	extern bool g_baseSnapshotCssBuiltForRoom;
	extern std::atomic<uint64_t> g_baseSnapshotBootFrame;
	extern std::atomic<bool> g_visitedOffline3dBeforeBaseSnapshot;
	extern ForGloryOnline::DesyncReport::PreFrame0ForensicsView g_preFrame0Forensics;
	extern uint64_t g_cssEnteredBootFrame;
	extern bool g_seenCssEnterState;
	extern bool g_pendingBaseCapture;
	extern BaseSnapshotCaptureBackoff g_baseCaptureBackoff;
	extern bool g_pendingLaunch;
	extern std::atomic<bool> g_pendingForceLaunchGuest;
	extern std::atomic<bool> g_pendingEnterPractice;
	extern std::atomic<bool> g_awaitingPracticeLaunch;
	extern std::atomic<bool> g_inPracticeQueue;
	extern std::atomic<bool> g_practiceFighterActivated;
	enum class SssSceneLifecycle : uint8_t
	{
		Inactive = 0,
		Live = 1,
		AwaitingState2 = 2,
		AwaitingState2ReengageRanked = 3,
	};

	struct PendingOnlineMenuTransitionState
	{
		std::atomic<bool> sssPreBuildSetup{ false };
		std::atomic<bool> openOnlineMenuFromMain{ false };
		std::atomic<bool> switchMenuToWifiView{ false };
		std::atomic<bool> fadeInAfterWifiViewSwitch{ false };

		void ClearMainMenuOpenFlow() noexcept
		{
			openOnlineMenuFromMain.store(false, std::memory_order_release);
			switchMenuToWifiView.store(false, std::memory_order_release);
			fadeInAfterWifiViewSwitch.store(false, std::memory_order_release);
		}

		void ResetAll() noexcept
		{
			sssPreBuildSetup.store(false, std::memory_order_release);
			ClearMainMenuOpenFlow();
		}
	};

	struct PracticeQueueAckState
	{
		std::atomic<bool> awaiting{ false };
	};

	struct WaitingRoomRuntimeState
	{
		std::atomic<bool> isRoomWaiting{ false };
		std::atomic<uint8_t> activatedFighterMask{ 0u };
		std::atomic<bool> exitPreserveTransport{ false };

		void ResetAll() noexcept
		{
			isRoomWaiting.store(false, std::memory_order_release);
			activatedFighterMask.store(0u, std::memory_order_release);
			exitPreserveTransport.store(false, std::memory_order_release);
		}
	};

	struct PostStrikeCharPickState
	{
		bool active = false;
		int winnerSlot = -1;
		uint32_t game = 0u;
		BrawlOnlineCore::MatchHandover handover{};
		std::atomic<bool> popSssToCss{ false };
	};

	extern PracticeQueueAckState g_practiceQueueAck;
	extern WaitingRoomRuntimeState g_waitingRoomState;
	extern std::atomic<bool> g_pendingExitPracticeToCss;
	extern PostStrikeCharPickState g_postStrikeCharPick;
	extern std::atomic<bool> g_forceClear1v1P2Panel;
	extern std::atomic<bool> g_awaitingEnterState3;
	extern PendingOnlineMenuTransitionState g_onlineMenuTransitionState;
	extern std::atomic<SssSceneLifecycle> g_sssLifecycle;
	extern bool g_hasReplaceSceneIfNamed;
	extern bool g_hasResetAndReplaceScene;
	extern bool g_hasScenePush;
	extern bool g_hasStateQueueClear;
	extern bool g_hasStateQueuePush;
	extern bool g_hasPracticeUpdateMatchState;
	extern bool g_hasPracticeActivateHelpers;
	extern bool g_hasStageInitCore;
	extern bool g_hasFadeMgrFinishImmediate;
	extern bool g_hasFadeMgrFadeImmediate;
	extern bool g_hasFadeMgrFadeInFast;
	extern bool g_hasFadeMgrFadeOutFast;
	extern bool g_hasHomeButtonSetLock;
	extern bool g_hasPopupManagerForceClose;
	extern bool g_hasBattleHudClosePause;
	extern bool g_hasApplyCustomSlotEquipment;
	extern bool g_hasResultInitControllersHook;
	extern bool g_hasResultIsPerPlayerReadyHook;
	extern bool g_hasResultCanSaveReplayHook;
	extern std::atomic<uint32_t> g_resultSingleViewerAppliedSceneVa;
	extern uint32_t g_viewingResultsFrames;
	extern bool g_viewingResultsBo3;
	extern bool g_viewingResultsPendingRoomReturn;
	void FinishPendingViewingResultsRoomReturn() noexcept;
	extern bool g_hasOsSleepMsWrapper;
	extern std::atomic<bool> g_bootToOnlinePending;
	extern std::atomic<bool> g_bootToOnlineWantWifiView;
	extern std::atomic<bool> g_returnToOnlineMenuOnExit;
	extern std::atomic<int> g_practiceCancelHoldFrames;
	extern std::atomic<bool> g_bootJoinCurtainActive;
	extern bool g_bootJoinCurtainIsMatchLaunch;
	extern bool g_bootJoinCurtainFading;
	extern std::chrono::steady_clock::time_point g_bootJoinCurtainArmedAt;
	extern std::chrono::steady_clock::time_point g_bootJoinCurtainFadeStartAt;
	extern std::string g_bootJoinCurtainLabel;
	void ArmBootJoinCurtain(const char* label) noexcept;
	void ArmMatchLaunchTransitionCurtain() noexcept;
	void ClearMatchLaunchTransitionCurtain() noexcept;
	void DisarmMatchLaunchCurtainIfTimedOut() noexcept;
	void BeginBootJoinCurtainFadeOut() noexcept;
	void ClearBootJoinCurtain() noexcept;
	bool IsCssVisualRefreshSuppressedDuringTransition() noexcept;
	bool HasActiveLocalCssSubWidget() noexcept;
	bool IsCssSubDialogOpenForSlot(int slotIdx) noexcept;
	EffectiveHandicapPolicy GetActiveOnlineHandicapPolicy() noexcept;
	extern std::atomic<int32_t> g_activeMenuViewId;
	extern std::atomic<uint32_t> g_activeMenuViewVtbl;
	extern std::atomic<uint32_t> g_wifiHiddenBtnMask;
	extern bool g_hasLayoutCtrlGetRootHandle;
	extern bool g_hasLumenMcDtor;
	extern std::atomic<uint32_t> g_pendingReplaceSceneNameVa;
	extern bool g_pendingOnSimStartEngage;
	extern uint32_t g_unpausedTickCount;
	extern bool g_pendingReturnToCss;
	extern bool g_pendingSaltyRunback;
	extern std::atomic<bool> g_pendingResultsNetDetach;
	extern MatchSetup g_activeSetup;
	extern MatchSetup g_queuedSetup;
	extern uint8_t g_rememberedFighterId;
	extern uint8_t g_rememberedCostumeId;
	extern uint32_t g_rememberedMiiSlot;
	extern PrePracticeCssPickState g_prePracticeCssPick;
#if defined(ENABLE_4GLORY_PLUGIN)
	struct PendingCssMiiSpecialsUiEvent
	{
		CssMiiSpecialsUiEventKind kind = CssMiiSpecialsUiEventKind::ToggleOpen;
		uint8_t rowIdx = 0u;
		int8_t delta = 0;
	};
	inline constexpr size_t kMaxPendingCssMiiSpecialsEvents = 16u;
	extern smash4_online::CssMiiSpecialsOverride g_cssMiiSpecialsOverride;
	extern smash4_online::MiiSpecialsPrefs g_miiSpecialsPrefs;
	extern bool g_miiSpecialsPrefsLoaded;
	extern smash4_online::FighterLoadoutsStore g_fighterLoadoutsStore;
	extern bool g_fighterLoadoutsLoaded;
	extern smash4_online::CssFighterLoadoutOverride g_cssFighterLoadoutOverride;
	extern bool g_cssLoadoutGuestWritePending;
	extern std::atomic<bool> g_roomRulesCasualBtnHovered;
	extern NativeRuleModalEditTracker g_nativeRuleModalEdits;
	extern bool g_cssMiiSpecialsBaselineLoaded;
	extern std::string g_cssMiiSpecialsActiveCreateIdHex;
	extern std::array<uint8_t, 4> g_cssMiiSpecialsActiveBaseline;
	extern CssMiiSpecialsPickerState g_cssMiiSpecialsPicker;
	extern bool g_cssMiiSpecialsGuestWritePending;
	extern std::vector<PendingCssMiiSpecialsUiEvent> g_pendingCssMiiSpecialsEvents;
	extern std::atomic<bool> g_cssMiiSpecialsPickerOrQueueActive;
	struct OfflineCssMiiSlotState
	{
		smash4_online::CssMiiSpecialsOverride override{};
		std::string activeCreateIdHex;
		std::array<uint8_t, 4> activeBaselineSpecials{ 0u, 0u, 0u, 0u };
		CssMiiSpecialsPickerState picker{};
		bool baselineLoaded = false;
		bool guestWritePending = false;
		uint8_t liveFighterId = 0xFFu;
		uint8_t liveSlotKind = 0u;
		bool coinPlaced = false;
		bool subDialogOpen = false;
		int32_t boundPadSlot = -1;
		float panelCenterNormX = -1.0f;
		std::vector<PendingCssMiiSpecialsUiEvent> pendingEvents;
	};
	extern std::array<OfflineCssMiiSlotState, kMaxOfflineMiiSpecialsSlots> g_offlineCssMiiSlots;
	extern std::atomic<bool> g_offlineCssMiiActive;
	extern std::atomic<bool> g_offlineCssMiiHasVisibleBadge;
	extern std::atomic<bool> g_offlineCssAnyPickerOpen;
	extern OfflineCssSceneKind g_offlineCssSceneKind;
	extern uint32_t g_offlineCssSceneThis;
	extern bool g_offlineCssHasTeamFlag;
#endif
	struct RoomHandicapCssTracker
	{
		uint8_t observedFid = 0xFFu;
		bool observedCoinHeld = true;
	};
	struct SceneReplaceFadeState
	{
		std::atomic<bool> roomRejectFadeClear{ false };
		std::atomic<bool> restoreMenuBgmOnCssPush{ false };
		std::atomic<bool> stopAllSeBanksOnCssPush{ false };
		std::atomic<bool> suppressCssEntryAnnouncer{ false };
	};
	extern uint8_t g_rememberedRoomHandicapIdx;
	extern RoomHandicapCssTracker g_roomHandicapCssTracker;
	extern bool g_hasRememberedPick;
	extern bool g_restoredPickThisVisit;
	extern bool g_restoredPickActive;
	extern std::string g_rememberedNameTag;
	extern uint8_t g_rememberedNameTagIdx;
	extern std::atomic<bool> g_restoredNameTagThisCssVisit;
	extern CssVisitMiiRestoreState g_cssVisitMiiRestore;
	extern CssCoinPositionSyncState g_cssCoinPosSync;
	extern std::atomic<uint64_t> g_activeMatchSeedAtomic;
	extern std::array<bool, 3> g_prevInMatchPlus;
	extern bool g_prevLocalNetPlus;
	extern bool g_hasRememberedKeyConfig;
	extern std::array<uint8_t, 60> g_rememberedKeyConfig;
	extern bool g_testKeyConfigOverride;
	extern std::array<uint8_t, 60> g_testKeyConfig;
	extern std::atomic<uint8_t> g_gcSlotMask;
	extern std::atomic<uint8_t> g_activeHumanSlotMask;
	struct LocalOnlinePadRuntimeState
	{
		std::atomic<uint32_t> binding{ LocalOnlinePadBinding{}.Pack() };
		std::atomic<uint64_t> bindingEpoch{ 0u };
		std::atomic<uint64_t> appliedCssCursorEpoch{ kUnappliedCssCursorEpoch };
		std::array<std::atomic<uint64_t>, 8> gcPortLastActiveFrame{};
		std::atomic<uint64_t> activePadLastActiveFrame{ 0u };

		void InvalidateAppliedCssCursorEpoch() noexcept
		{
			appliedCssCursorEpoch.store(kUnappliedCssCursorEpoch, std::memory_order_release);
		}

		void Reset() noexcept
		{
			binding.store(LocalOnlinePadBinding{}.Pack(), std::memory_order_release);
			bindingEpoch.store(0u, std::memory_order_release);
			appliedCssCursorEpoch.store(kUnappliedCssCursorEpoch, std::memory_order_release);
			activePadLastActiveFrame.store(0u, std::memory_order_release);
			for (auto& f : gcPortLastActiveFrame)
				f.store(0u, std::memory_order_release);
		}
	};

	struct TagPersistenceSyncState
	{
		std::optional<std::string> bootInitialTag;
		std::optional<std::string> queuedSaveTag;
		Smash4Persistence::TagSaveDedupTracker saveDedup{};
		bool userExplicitlyPickedTagThisBoot = false;
		bool currentTagIsBootSeeded = false;
		bool userExplicitlyClearedOfflineSlot0 = false;
		bool bootSeedAppliedToAppDbc = false;
		uint8_t bootSeededAppDbcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		std::string cloudSeedAppliedUid;
		int64_t cloudSeedAppliedRevision = -1;
		std::atomic<bool> profilesDirtyRefreshPending{ false };

		void Reset() noexcept
		{
			bootInitialTag.reset();
			queuedSaveTag.reset();
			saveDedup.Reset();
			userExplicitlyPickedTagThisBoot = false;
			currentTagIsBootSeeded = false;
			userExplicitlyClearedOfflineSlot0 = false;
			bootSeedAppliedToAppDbc = false;
			bootSeededAppDbcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
			cloudSeedAppliedUid.clear();
			cloudSeedAppliedRevision = -1;
			profilesDirtyRefreshPending.store(false, std::memory_order_release);
		}
	};

	extern std::atomic<uint8_t> g_activeLocalSource;
	extern std::atomic<uint32_t> g_activeLocalGcPort;
	extern std::atomic<bool> g_localSourceExplicitlyChosen;
	extern LocalOnlinePadRuntimeState g_localOnlinePadState;
	extern std::atomic<uint8_t> g_connectedPhysicalGcPortMask;
	extern std::atomic<uint8_t> g_activePhysicalGcInputMask;
	extern ForGloryOnline::Hygiene::OnlinePersistentTagOverlay g_persistentTagOverlay;
	extern TagPersistenceSyncState g_tagPersistenceSync;
	extern std::atomic<uint32_t> g_activeTagRumbleMask; // 0xFFFFFFFFu = no active tag; else +0x40F4 mask (0x0000F800)
	extern std::atomic<bool> g_onSimStartReached;
	extern std::atomic<uint32_t> g_preFrame0StageUpdateTicks;
	extern std::atomic<bool> g_hasStageUpdateMainHook;
	extern PreFrame0LaunchSyncState g_preFrame0LaunchSync;
	extern std::atomic<uint32_t> g_mainLoopStepClampLogCount;
	extern std::atomic<bool> g_hasCssSetNameTagIdxHook;
	extern std::atomic<uint32_t> g_lastPrimaryHoldCanonical;
	extern std::atomic<uint32_t> g_pendingCssSfx;
	struct PracticeCancelSfxCueQueue
	{
		std::atomic<uint64_t> packed{ 0u };

		void Enqueue(uint32_t seCode, int32_t pitchCents) noexcept
		{
			packed.store(PackPracticeHoldSfx(seCode, pitchCents), std::memory_order_release);
		}

		void Clear() noexcept
		{
			packed.store(0u, std::memory_order_release);
		}

		bool Drain(uint32_t& outSeCode, int32_t& outPitchCents) noexcept
		{
			const uint64_t raw = packed.exchange(0u, std::memory_order_acq_rel);
			if (raw == 0u)
				return false;
			UnpackPracticeHoldSfx(raw, outSeCode, outPitchCents);
			return outSeCode != 0u;
		}
	};
	extern PracticeCancelSfxCueQueue g_practiceCancelSfx;
	extern int g_roomRulesTab;
	extern int g_roomStageSwitchCursor;
	extern std::string g_roomRulesToast;
	extern std::chrono::steady_clock::time_point g_roomRulesToastUntil;
	extern std::string g_lastSyncedRulesSig;
	extern bool g_rulesSigInitialized;
	extern bool g_receivedServerRoomRules;
	extern std::vector<BrawlOnlineCore::RoomRulesetEntry> g_availableRulesets;
	extern int g_selectedRulesetIdx;
	extern int g_lastRoomLocalSlot;
	extern bool g_returningFromRoomMatch;
	extern uint32_t g_roomSlotTransitionFrame;
	extern bool g_cssCoinEntrySnapPending;
	extern bool g_panelP1McForced;
	extern std::string g_onlineDir;
	extern std::string g_loadedPickUid;
	extern bool g_loadedPickAttempted;
	extern std::atomic<bool> g_hideRoomCode;
	extern std::string g_loadedHideRoomCodeUid;
	extern bool g_loadedHideRoomCodeAttempted;
	extern bool g_pendingSavePick;
	extern uint8_t g_pendingSavePickFid;
	extern uint8_t g_pendingSavePickCid;
	extern uint8_t g_lastSavedPickFid;
	extern uint8_t g_lastSavedPickCid;
	extern std::string g_lastSavedPickUid;
	extern bool g_pendingLocalCommit;
	extern int g_pendingLocalCommitSlot;
	extern uint8_t g_pendingLocalCommitFid;
	extern uint8_t g_pendingLocalCommitCid;
	extern uint8_t g_pendingLocalCommitTeam;
	extern bool g_onlineMenuBlockedNotice;
	extern std::string g_onlineMenuBannerText;
	extern std::chrono::steady_clock::time_point g_onlineMenuBannerUntil;
	extern int g_directKickHoldSlot;
	extern int g_directKickHoldFrames;
	extern bool g_roomShortcutRBlocked;
	extern uint32_t g_panelLumenDoc;
	extern std::array<uint32_t, 4> g_panelNametagObj;
	extern std::array<std::string, 4> g_panelTexts;
	extern std::array<uint8_t, 4> g_panelPortraits;
	extern std::array<CommittedPanelState, 4> g_lastCommittedPanel;
	extern std::array<bool, 4> g_prevRoomOccupied;
	extern bool g_hasCommitSlotEntry;
	extern bool g_hasCursorMgrActivate;
	extern bool g_hasCursorMgrDeactivate;
	extern bool g_hasCssCoinSetPos;
	extern bool g_hasCssCoinSetFighterId;
	extern bool g_hasPanelMgrGetFighterIconPos;
	extern bool g_hasPanelMgrGetFighterIconSize;
	extern bool g_hasPanelMgrHasFighterIcon;
	extern bool g_hasPadMgrGetPad;
	extern bool g_hasCssBtn03ClickRules;
	extern bool g_hasLumenMcCopyHandle;
	extern bool g_hasLumenMcSetVisible;
	extern bool g_hasLumenGetRoot;
	extern bool g_hasLumenWrapRoot;
	extern bool g_hasLumenReleaseRawRoot;
	extern bool g_hasLumenMcGetChildByPath;
	extern bool g_hasLayoutGetMovieClip;
	extern bool g_hasLumenTimelineTransform;
	extern bool g_hasLumenTimelineFlush;
	extern bool g_hasLumenSetAlpha;
	extern bool g_hasBtn02Refresh;
	extern bool g_hasCssSetupStockStepper;
	extern bool g_hasCssBtnSetEnabled;
	extern bool g_hasNativePopup;
	extern std::atomic<bool> g_inNativeRuleFlow;
	extern std::atomic<bool> g_pendingOpenNativeRules;
	extern PendingNativePopup g_pendingNativePopup;
	extern std::atomic<bool> g_nativePopupOpen;
	extern std::atomic<bool> g_nativePopupDrainRelease;
	extern NativePopupPurpose g_activeNativePopupPurpose;
	extern std::string g_pendingUpdateRequiredVersion;
	extern SceneReplaceFadeState g_sceneReplaceFadeState;
	extern std::atomic<bool> g_pendingCloseNativePopup;
	extern std::atomic<uint32_t> g_btn08Widget;
	extern std::atomic<uint32_t> g_btn08RefreshEpoch;
	extern uint32_t g_btn08LastRepurposedWidget;
	extern uint32_t g_btn08LastRepurposedEpoch;
	extern std::string g_btn08LastRepurposedLine2;
	extern std::string g_cssHeaderLine1;
	extern std::string g_cssHeaderLine2;
	extern std::array<uint32_t, 4> g_panelNothingCtrWidgets;
	extern uint32_t g_panelNothingCtrCount;
	extern std::array<uint32_t, 4> g_panelWinWidgets;
	extern uint32_t g_panelWinCount;
	extern std::array<uint16_t, 4> g_panelLastWins;
	extern std::array<uint16_t, 4> g_roomLocalSessionWins;
	extern std::array<std::string, 4> g_roomLocalSessionWinNames;
	extern std::string g_roomLocalSessionWinsCode;
	extern std::atomic<uint32_t> g_activeMenuViewThis;
	extern uint32_t g_sssBottomBarHiddenCount;
	extern thread_local bool g_inCommitSlotEntry;
	extern thread_local bool g_inPanelTextWrite;
	extern std::array<SourceInputState, 3> g_srcInput;
	extern std::atomic<uint8_t> g_resetInputEdgesMask;
	extern std::atomic<uint32_t> g_modalCloseDrainMask;
	extern ModalInputCrossSourceDeduper g_modalCrossSourceDeduper;

	extern BrawlOnlineCore::SearchMode g_activeSearchMode;
	extern std::string g_activeConnectCode;
	extern DeferredMatchmakingQueueGate<BrawlOnlineCore::SearchMode> g_deferredQueue;
	extern bool g_pendingOnlineMenuIntent;
	extern bool g_pendingDirectPromptOnCss;
	extern std::chrono::steady_clock::time_point g_searchStartedAt;
	extern std::atomic<uint64_t> g_playInSwitchEnteredMs;
	extern CodePromptKind g_codePrompt;

	// Arms per-channel release draining across all VPAD/KPAD/GC channels BEFORE clearing
	// g_codePrompt -> CodePromptKind::None (or closing a custom modal/focus mode) so held
	// dismiss buttons (e.g. B on With Friends) can never leak into underlying Smash 4 menus.
	inline void ArmModalCloseDrainAllChannels() noexcept
	{
		g_modalCloseDrainMask.store(kAllModalCloseDrainMask, std::memory_order_release);
	}

	inline void ArmModalCloseDrainIfPromptOpenLocked() noexcept
	{
		if (g_codePrompt != CodePromptKind::None)
			g_modalCloseDrainMask.store(kAllModalCloseDrainMask, std::memory_order_release);
	}

	inline bool ConsumeModalCloseReleaseDrainAtomic(
		LocalPadSource src,
		int channelOrPort,
		uint32_t hold,
		uint32_t release) noexcept
	{
		const uint32_t bit = ModalCloseDrainBit(src, channelOrPort);
		if (bit == 0u)
			return false;
		if ((g_modalCloseDrainMask.load(std::memory_order_acquire) & bit) == 0u)
			return false;
		if (hold != 0u)
			return true;
		g_modalCloseDrainMask.fetch_and(~bit, std::memory_order_acq_rel);
		return (release != 0u);
	}
	extern std::string g_codePromptError;
	extern std::string g_quickChatBanner;
	extern std::chrono::steady_clock::time_point g_quickChatUntil;
	extern bool g_hasSceneReqSetName;
	extern bool g_hasMenuTearDown;
	extern bool g_hasPopScene;
	extern bool g_hasMenuSeqTransition;
	extern bool g_hasMenuBtnSeqUpdate;
	extern bool g_hasMenuBtnSwitchView;
	extern bool g_hasCssBaseFinalize;
	extern bool g_hasSetTeamRules;
	extern bool g_hasGetGameState;
	extern bool g_hasResolveAppState;
	extern bool g_hasStateLrasDone;
	extern bool g_hasMenuCommonSwitchMode;
	extern bool g_hasMenuCommonLoadSync;
	extern bool g_hasSoundMgrSetMenuBgmFlag;
	extern bool g_hasSoundMgrPlayBgmGroup;
	extern bool g_hasSoundMgrSetOnlineAllowDlcBgm;
	extern bool g_hasSoundSeMgrStopAllBanks;
	extern bool g_hasSoundSeMgrUnpauseAll;
	extern bool g_hasCssBaseIsFirstEntry;
	extern bool g_hasUnlockIsFighterAvailable;
	extern bool g_hasUnlockIsStageAvailable;
	extern std::atomic<bool> g_dlcEntitlementProbed;
	extern std::atomic<uint8_t> g_localMissingDlcFighterMask;
	extern std::atomic<uint8_t> g_localUnownedDlcStageMask;

	void InitDlcEntitlementFallbackFromEnv() noexcept;
	uint8_t GetLocalMissingDlcFighterMask() noexcept;
	uint8_t GetLocalUnownedDlcStageMask() noexcept;
	bool HasFullRankedDlcEntitlement() noexcept;
	uint8_t GetLocalRandomWireByte() noexcept;
	void ProbeLocalDlcEntitlementFromGuestIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept;
	void SetSoundMgrOnlineAllowDlcBgm(PoyoBridge::GuestHookContext& ctx, bool allow) noexcept;
	extern MeleeIntroAbortGate g_meleeIntroAbortGate;
	extern std::atomic<bool> g_pendingMenuSeqToCss;
	extern std::atomic<bool> g_pendingMenuViewExit;
	extern bool g_mockRoomActive;
	extern BrawlOnlineCore::RoomSnapshot g_mockRoomSnapshot;
	extern std::array<std::string, 4> g_lastPanelNameText;
	extern std::array<std::string, 4> g_lastPanelStatusText;
	extern std::vector<PanelLumenBinding> g_panelLumenBindings;
	extern std::unordered_set<std::string> g_loggedCssTextCalls;
	extern int8_t g_activePanelWidgetSlot;
	extern int g_cssLastTeamModeApplied;
	extern int g_cssLastHeaderCanEdit;
	extern uint64_t g_cssLastRulesSyncSig;
	extern std::atomic<bool> g_cssNativeRulesDirty;
	extern uint32_t g_liveAppStateVa;
	extern uint32_t g_cssMockVersion;
	extern uint32_t g_cssLastMockVersionApplied;
	extern uint8_t g_lastReportedRoomCoinFid;
	extern uint8_t g_lastReportedRoomCoinCid;
	extern bool g_lastReportedRoomCoinPlaced;
	extern bool g_lastReportedRoomReady;
	extern bool g_pendingRoomKickSync;
	extern bool g_onlineCssSession;
	extern bool g_onCssLive;
	extern bool g_cssExitingToMenu;
	extern InPlaceLauncherHandoffState g_inPlaceLauncherHandoff;
	extern OnlineCssEntryLifecycle g_cssEntryLifecycle;
	void ArmPendingOnlineCssReplace(uint32_t sceneNameVa) noexcept;
	extern bool g_cssAutoJoinedThisEntry;
	extern bool g_onlineCssLock;
	extern bool g_localCoinPlaced;
	extern uint8_t g_localLiveFighterId;
	extern uint8_t g_localLiveCostumeId;
	extern uint32_t g_cssSceneThis;
	extern uint32_t g_cssUpdateFrame;
	extern bool g_cssBuiltForRoom;
	extern uint8_t g_cssLastPanelOccMask;
	extern uint8_t g_cssLastPanelHidePromptMask;
	extern uint8_t g_cssLastPanelWinVisMask;
	extern uint8_t g_cssLastPanelClosedMask;
	extern int8_t g_cssLast1v1HideP2;
	extern uint32_t g_cssLastRoomLockSig;
	extern bool g_cssReadyBannerShown;
	extern bool g_cssLumenTextDirty;
	extern bool g_cssMsbtRefreshPending;
	extern uint32_t g_cssLastSearchSecRendered;
	extern int g_cssLastCharPickSecRendered;
	extern bool g_cssHadTransientErrRendered;
	extern bool g_roomOptHasTeams;
	extern BrawlOnlineCore::RoomTeamsMode g_roomOptTeamsMode;
	extern bool g_roomOptHasVis;
	extern BrawlOnlineCore::RoomVisibility g_roomOptVisibility;
	extern std::string g_cssLastRoomRenderKey;
	extern std::string g_cssLastRankedRenderKey;
	extern bool g_inRoomSessionMode;
	extern std::vector<BoundLumenText> g_cssBoundLumenTexts;
	extern bool g_roomLocalReady;
	extern bool g_wasOnCss;
	extern bool g_inTwosPartyMode;
	extern bool g_directPeerConnected;
	extern std::string g_directOpponentName;
	extern bool g_pairedCssPeerActive;
	extern std::string g_pairedCssOpponentName;
	extern bool g_pairedCssLocalReady;
	extern bool g_pairedCssRemoteReady;
	extern std::atomic<int> g_cssDisconnectHoldFrames;
	extern std::atomic<bool> g_quickChatOpen;
	extern std::string g_rankedOpponentName;
	extern bool g_roomBarFocused;
	extern int g_roomBarFocusIdx;
	extern int g_roomKickHoldFrames;
	extern int g_roomKickHoldSlot;
	extern RoomRulesConfig g_roomRules;
	extern ReplayRuleOverrides g_replayRuleOverrides;
	extern int g_withFriendsCursor;
	extern int g_roomRulesCursor;
	extern int g_pingPopupCursor;
	extern int g_pingPopupGuardFrames;
	extern std::string g_keypadSuggestionFull;
	extern std::string g_keypadGhostSuffix;
	extern uint32_t g_keypadSuggestIndex;
	extern SavedOfflineRules g_savedOfflineRules;

	extern std::atomic<uint32_t> g_pingCheckThresholdMs;
	extern bool g_pingCheckActive;
	extern uint32_t g_pingCheckMeasuredMs;
	extern uint8_t g_pingCheckMyAnswer;
	extern uint8_t g_pingCheckPeerAnswer;
	extern std::chrono::steady_clock::time_point g_pingCheckOpenedAt;
	extern BrawlOnlineCore::MatchHandover g_pingCheckHandover;
	extern MatchSetup g_pingCheckSetup;
	extern bool g_pingCheckEnableCharPick;
	extern bool g_pingCheckSkipStageStrike;

	struct S4cpPeerSlotPick
	{
		bool locked = false;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;
		uint8_t portColor = 0xFFu;
		uint8_t padType = 0u;
		bool hasHandicap = false;
		bool handicapLocked = false;
		uint8_t handicapIdx = 0u;
		bool hasKeyConfig = false;
		std::array<uint8_t, 60> keyConfig{};
		std::string nametag;
		bool hasCustomSpecials = false;
		bool customSpecialsLocked = false;
		std::array<uint8_t, 4> customSpecials{ 0u, 0u, 0u, 0u };
		PlayerSetup mii{};
	};

	extern bool g_charPickActive;
	extern bool g_charPickMyLocked;
	extern bool g_charPickPeerLocked;
	extern std::array<S4cpPeerSlotPick, 8> g_charPickPeerSlots;
	extern uint8_t g_charPickExpectedPeerMask;
	extern uint8_t g_charPickLockedPeerMask;
	extern int g_charPickWinnerSlot;
	extern uint8_t g_charPickPeerFighter;
	extern uint8_t g_charPickPeerCostume;
	extern uint8_t g_charPickPeerPortColor;
	extern bool g_charPickPeerHasHandicap;
	extern uint8_t g_charPickPeerHandicapIdx;
	extern bool g_charPickPeerHasKeyConfig;
	extern std::array<uint8_t, 60> g_charPickPeerKeyConfig;
	extern std::string g_charPickPeerNametag;
	extern PlayerSetup g_charPickPeerMii;
	extern std::atomic<bool> g_restoredPortColorThisCssVisit;
	extern std::string g_charPickPeerName;
	extern std::chrono::steady_clock::time_point g_charPickDeadline;
	extern BrawlOnlineCore::MatchHandover g_charPickHandover;
	extern bool g_charPickSkipStageStrike;
	extern bool g_rankedCharPickRatedCommitted;
	extern uint32_t g_rankedCharPickArmCssFrame;
	extern uint64_t g_rankedCharPickArmBootSwap;
	extern std::atomic<bool> g_rankedCharPickPreCommitMask;
	extern bool g_pendingEnableCharPick;
	extern bool g_pendingSkipPingCheck;
	extern bool g_injectedEnableCharPick;
	extern bool g_injectedSkipPingCheck;

	extern bool g_desyncDetectedInGame;
	extern int g_desyncCountdownFrames;
	extern uint32_t g_desyncRecoveryCount;
	extern std::atomic<bool> g_testDesyncTrigger;
	extern std::atomic<int> g_pauseQuitHintFrames;
	extern uint64_t g_lastChatSerial;
	extern uint64_t g_lastSeenChatLineId;
	extern std::string g_keypadText;
	extern int g_keypadRow;
	extern int g_keypadCol;
	extern bool g_keypadOpenedFromCss;
	extern std::vector<std::string> g_recentCodes;
	extern int g_recentCodeIdx;
	extern std::string g_onlineCssTransientError;
	extern std::chrono::steady_clock::time_point g_onlineCssErrorUntil;
	extern uint64_t g_lastVpadTickFrame;
	extern bool g_pendingReturnToMenusFromLocked;
	extern uint8_t g_lastLauncherJoinSeq;
	extern uint8_t g_lastLauncherCreateSeq;
	extern uint8_t g_lastLauncherDirectSeq;
	extern bool g_launcherSeqInitialized;
	struct BootCurtainArmedIpcSig
	{
		uint8_t joinSeq = 0;
		uint8_t createSeq = 0;
		uint8_t directSeq = 0;
		bool valid = false;

		constexpr bool Matches(uint8_t j, uint8_t c, uint8_t d) const noexcept
		{
			return valid && joinSeq == j && createSeq == c && directSeq == d;
		}
	};
	extern BootCurtainArmedIpcSig g_lastBootCurtainArmedIpcSig;
	extern uint32_t g_stageSelectCtorHits;
	extern uint32_t g_friendListCtorHits;
	extern uint32_t g_disabledBtnBlockHits;
	extern uint32_t g_cssOfflineBtnSuppressedHits;
	extern uint32_t g_cssOfflineExitBlockedHits;
	extern uint8_t g_lastObservedStageId;
	extern std::string g_activeMatchId;
	extern uint32_t g_activeGameNumber;
	extern uint16_t g_roomMatchSeq;
	extern std::string g_lastReportedRoomScene;
	extern uint8_t g_lastReportedRoomScreen;

	extern MatchResultSummary g_lastMatchResult;
	extern std::array<uint16_t, 8> g_setWins;
	extern uint32_t g_recordedResultForGame;
	extern bool g_hasActiveHandover;
	extern BrawlOnlineCore::MatchHandover g_activeHandover;
	extern bool g_hasInjectedTestHandover;
	extern bool g_injectedSkipStageStrike;
	extern BrawlOnlineCore::MatchHandover g_injectedTestHandover;
	extern bool g_pendingBo3NextGame;
	extern int g_bo3LastWinnerSlot;
	enum class PairedRematchState : uint8_t
	{
		Idle = 0,
		StayAfterGameEnd = 1,
		PendingCssEntry = 2,
		ActiveOnCss = 3,
	};

	extern PairedRematchState g_pairedRematchState;
	extern uint32_t g_pairedRematchCount;
	extern uint8_t g_randomPickMask;
	extern uint8_t g_randomCostumePrefMask;
	extern std::array<uint8_t, 8> g_randomSlotWireBytes;
	extern uint8_t g_pairedAllPeersUnownedDlcStageMask;
	extern std::string g_offlineLaunchRandomSessionId;
	extern uint32_t g_saltyRunbackCount;
	extern uint8_t g_pairedLastStageId;
	extern std::string g_pairedOpponentName;
	extern std::chrono::steady_clock::time_point g_pairedLastPeerRxAt;
	extern bool g_pairedPeerEverHeardOnCss;
	extern std::atomic<bool> g_shutdownDisconnectSent;
	extern HoldZDisconnectTracker g_holdZTracker;
	extern std::array<CssHoldZTracker, 3> g_pairedUnlockedHoldZ;
	extern uint64_t g_matchResultWallMs;
	extern uint32_t g_resultUpdateTicks;
	extern bool g_gameEndSlowMoCompleted;
	extern std::atomic<bool> g_preMatchWaitingPeer;
	extern std::atomic<uint64_t> g_preMatchWaitElapsedMs;
	extern bool g_pendingClearHandoverOnReturn;
	extern bool g_pendingReenterStageSelectAfterCss;
	extern SssEnterTransitionTracker g_sssEnterTransition;

	inline uint64_t Smash4MonotonicNowMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}
	extern std::atomic<bool> g_pendingLrasAbort;
	extern std::atomic<bool> g_pendingMeleeAbortFlags;
	extern std::atomic<bool> g_loggedUnpausedAbort;
	extern std::atomic<bool> g_loggedLrasFadeAbort;
	extern std::atomic<bool> g_abortingToCss;
	extern std::atomic<uint32_t> g_battleCtrlThis;
	extern std::atomic<uint32_t> g_matchCtrlThis;
	extern std::atomic<uint32_t> g_liveMatchFrameCached;

	extern std::mutex g_gpTraceMtx;
	extern std::array<GameplayTraceEntry, 64> g_gpTraceRing;
	extern int32_t g_lastLoggedChkFrame;
#if defined(ENABLE_4GLORY_PLUGIN)
	bool LookupFighterTelemetryForFrame(int32_t simFrame,
	                                    smash4_online::ReplayFighterTelemetryFrame& out);
	void ClearFighterTelemetryRing() noexcept;
#endif
	extern std::atomic<uint32_t> g_lastInMatchVpadHold;
	extern uint64_t g_abortReturnDeadlineFrame;
	extern int g_lrasHoldFrames;
	extern uint64_t g_lrasLastSimFrame;
	extern int32_t g_lrasAbortSimFrame;
	extern bool g_remoteLrasAbortLatched;
	extern bool g_peerDisconnectedLatched;
	extern bool g_midMatchPeerDisconnectedThisGame;
	extern int g_disconnectCountdownFrames;
	extern bool g_finalizeWinnerSeen;
	extern bool g_matchEndedSeen;

	extern std::atomic<bool> g_inOnlineStageStrike;
	extern std::atomic<bool> g_pendingEnterStageSelect;
	extern std::atomic<bool> g_sssLocksDirty;
	extern std::atomic<int> g_sssPendingSfx;
	extern uint32_t g_sssSceneThis;
	extern uint32_t g_sssIconGridPtr;
	extern std::atomic<uint32_t> g_sssUpdateFrames;
	extern uint32_t g_sssHeaderDoc;
	extern uint32_t g_sssHeaderTextId;
	extern uint32_t g_sssHeaderPoolSlot;
	extern std::string g_sssLastHeaderText;
	extern std::string g_sssLastTimerText;
	extern bool g_sssDumpedStageTable;
	extern std::unordered_set<uint32_t> g_sssLoggedMaxPIds;
	extern std::unordered_set<std::string> g_sssLoggedTitleTexts;
	extern std::unordered_set<std::string> g_sssLoggedUtf16Texts;
	extern bool g_logMsbtLabels;
	extern bool g_hasBuildMatchFromCss;
	extern bool g_hasStateStackReplaceTop;
	extern bool g_hasEnterState2;
	extern bool g_hasSssChangePage;
	extern std::atomic<bool> g_sssPeerLeftRemote;
	extern SssPageSyncCrdt g_sssPageSyncCrdt;
	extern bool g_hasLumenSetTextUtf16BySlot;
	extern bool g_hasUiSfxPlay;
	extern bool g_hasUiSfxSetPitch;
	extern bool g_hasUiSfxRelease;
	extern bool g_hasLumenMcGetChild;
	extern bool g_hasLumenMcSetLabel;
	extern bool g_hasLumenMcGotoAndStop;
	extern bool g_hasLumenMcReleaseHandle;
	extern bool g_hasPendingNetHandover;
	extern BrawlOnlineCore::MatchHandover g_pendingNetHandover;
	extern uint32_t g_sssIllegalClickRejects;

	extern std::array<RemoteSssHover, 4> g_s4ssRemoteHover;
	extern std::atomic<uint8_t> g_s4ssLocalHoverStage;
	extern std::atomic<uint8_t> g_s4ssLocalIsOmega;
	extern std::atomic<bool> g_s4ssLocalCursorValid;
	extern std::atomic<int16_t> g_s4ssLocalCursorX;
	extern std::atomic<int16_t> g_s4ssLocalCursorY;
	extern std::atomic<uint8_t> g_s4ssLocalCursorPage;
	extern std::atomic<bool> g_sssAnyonePicksActive;
	extern std::atomic<bool> g_sssPendingRandomTrigger;
	extern std::atomic<uint8_t> g_sssLockedPadSource;
	extern std::atomic<uint32_t> g_sssLockedGcPort;
	extern std::atomic<uint32_t> g_sssLockedKpadChannel;
	extern std::atomic<uint32_t> g_sssLockedVpadChannel;
	extern bool g_sssStartNeedRelease;
	extern bool g_sssPrevPlusHeld;
	extern AnyonePicksCoordinator g_sssAnyonePicksCoord;
	extern TurnBasedSssDecidedAckState g_sssTurnDecidedAck;
	extern SeededRandomStagePool g_directRandomStagePool;
	extern std::string g_directRandomStagePoolKey;
	extern smash4_online::OfflineWeightedRandomStageSelector g_offlineRandomStageSelector;
	extern uint32_t g_s4ssFrameTick;

	extern std::mutex g_msbtMtx;
	extern std::unordered_map<std::string, MsbtSlot> g_msbtOverrides;
	extern uint32_t g_msbtNextSlot;
	extern std::unordered_set<std::string> g_loggedMsbtLabels;
	extern SelfTestState g_selfTest;

	// ---- Smash4State.cpp ----
	BrawlOnlineCore::RoomSnapshot GetEffectiveRoomSnapshot();
	bool IsRankedOpponentBlind() noexcept;
	bool IsRankedOpponentNameMasked() noexcept;
	const char* Smash4StageShortName(uint8_t stageId) noexcept;
	const char* Smash4FighterName(uint8_t fid) noexcept;
	LocalOnlinePadBinding LoadLocalOnlinePadBinding() noexcept;
	bool StoreLocalOnlinePadBinding(const LocalOnlinePadBinding& binding, bool allowCssCursorRebind = true) noexcept;
	void ResetLocalOnlinePadBinding() noexcept;

	// ---- Smash4MatchSetup.cpp ----
	uint32_t Crc32Bytes(const uint8_t* data, size_t len) noexcept;
	uint64_t Fnv1a64Bytes(const uint8_t* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept;
	uint64_t Fnv1a64(const std::string& s) noexcept;
	uint32_t ComputeAction9Mask(const std::array<uint8_t, 60>& kc) noexcept;
	void WriteUtf16BeNametag(uint32_t slotBase, const std::string& utf8) noexcept;
	uint8_t ResolveFighterCostumeCount(uint8_t fighterId) noexcept;
	bool ResolveRandomRosterIncludesDlc() noexcept;
	void ResolveRandomFighters(MatchSetup& setup, std::string_view matchContext, uint32_t gameCounter = 0u) noexcept;
	uint8_t PickTeamColorCostume(uint8_t teamId, uint8_t baseCostume, uint8_t maxCostumes) noexcept;
	void ResolveColorClashes(MatchSetup& setup, bool enforceTeamColors = false) noexcept;
	uint32_t ReadLiveSubColorTableEntryCount(uint32_t fallbackCount = kDefaultFallbackSubColorTableCount) noexcept;
	void ApplyOnlineSameSkinSubColorsToGuestMatchPlayers(bool onlineMatchEnabled) noexcept;
	uint64_t ComputeMatchSetupKey(const MatchSetup& setup, uint8_t gcSlotMask) noexcept;
#if defined(ENABLE_4GLORY_PLUGIN)
	bool BuildLocalHandshakeSetupKeyBlob(const MatchSetup& setup, int localSlot, uint8_t gcSlotMask, std::vector<uint8_t>& out) noexcept;
	bool StampLocalHandshakeSetupKeyBlobForLaunch(const MatchSetup& setup, int localSlot, uint8_t gcSlotMask) noexcept;
	void ResetLocalCrossplayDigestCache() noexcept;
	bool LookupLocalCrossplayDigest(int32_t frame, Rollback::DesyncDigestV2Summary& out) noexcept;
#endif
	void WriteCssRuleBlock(bool writeTeamBattle, bool teamBattle, uint8_t stockCount, uint8_t timeMinutes,
	                       bool teamAttack, bool pauseEnabled, uint8_t style = 1u, uint8_t damageRatio = 10u,
	                       bool scoreDisplay = false, bool damageGauge = true, uint8_t handicapMode = 0u,
	                       bool customFighters = false, bool sdPenalty2 = false) noexcept;
	bool GetRoomRuleOverridesForMatch(uint8_t& styleOut, uint8_t& damageRatioOut, uint8_t& itemFreqOut,
	                                  bool& scoreDispOut, bool& damageGaugeOut, bool& pauseNormOut,
	                                  bool* customFightersOut = nullptr) noexcept;
	void InjectPreBuildMatchSetup(const MatchSetup& setup) noexcept;
	void ApplyPostBuildMatchSetup(const MatchSetup& setup, PoyoBridge::GuestHookContext* ctx = nullptr) noexcept;
	bool EnsureFighterLoadoutsLoadedLocked() noexcept;
	void SaveFighterLoadoutsLocked() noexcept;
	bool IsActiveSmash4GameModded() noexcept;
	bool ReadLocalCssFighterLoadout(uint8_t fighterId,
	                                std::array<uint8_t, 4>& specialsOut,
	                                smash4_online::EquipmentLoadout& equipOut,
	                                bool* specialsAuthoritativeOut = nullptr) noexcept;
	void CanonicalizeGuestKpadStateForMatch(const MatchSetup& setup) noexcept;
	uint8_t DetectActiveLocalNativeKpadPadType(uint8_t* outNormalizedWpadDevType = nullptr) noexcept;
	bool ReadLocalCssKeyConfig(std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept;
	bool ReadLocalCssKeyConfigForSlot(int localSlot, uint8_t& idxOut, std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept;
	bool IsSaveDataNameTagTableLoaded() noexcept;
	bool LookupSaveDataNameTagEntry(uint8_t preferredIdx, const std::string& expectedTagUtf8,
	                                uint8_t& resolvedIdxOut, std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out,
	                                uint32_t* rumbleMaskOut = nullptr) noexcept;
	bool SeedCloudTagsIntoGuestSaveDataRam(const Smash4Persistence::CloudTagsSeedFile& seed,
	                                       Smash4Persistence::CloudTagSeedApplyResult* resultOut = nullptr) noexcept;
	void TrySeedBootCloudTagsIntoSaveDataRam() noexcept;
	void WriteLocalCssSlotNameTagUtf16Be(int slotIdx, const std::string& utf8) noexcept;
	bool RestoreRememberedNameTagToCssSlot(int slotIdx) noexcept;
	bool IsCssNameTagTransitionPendingLocked() noexcept;
	bool CanPollLiveCssNameTagLocked(bool includeTestOverride = true) noexcept;
	void SnapshotLocalKeyConfigAndNameTagForMatch(int localCssSlot, bool projectForNetplay,
	                                              bool& hasKcOut, std::array<uint8_t, 60>& kcOut, std::string& tagOut) noexcept;
	void PopulateLocalPlayerMiiForSlot(uint32_t cssSlot, bool allowCustomSize, uint32_t rememberedMiiSlot,
	                                   PlayerSetup& dst, bool userSelectedMiiThisVisit = false) noexcept;
	uint32_t SnapshotGameplayState(std::string& descOut);
	MatchSetup BuildSetupFromHandover(const BrawlOnlineCore::MatchHandover& ho);
	void RecordMatchResultFromGuestLocked() noexcept;
	bool ApplyMeleeAbortFlags(uint32_t meleePausePtr) noexcept;

	// ---- Smash4PeerTransport.cpp ----
	uint64_t SteadyNowMs() noexcept;
	void CloseS4pgSocket() noexcept;
	void CloseS4cpSocket() noexcept;
	void ClearCachedConfirmedS4skEcho() noexcept;
	void SendS4pgAnswer(uint8_t answer, uint32_t rttMs) noexcept;
	void SetRememberedLocalPortColor(uint8_t col) noexcept;
	uint8_t GetRememberedLocalPortColor() noexcept;
	uint32_t ResolvePatchPortColorTableVa() noexcept;
	uint32_t ResolvePatchPortColorTableVaAndMax(uint8_t& outMaxCol) noexcept;
	uint8_t SnapshotLiveLocalPortColor(int localCssSlot, bool onCssLive) noexcept;
	void CloseS4ssSocket() noexcept;
	void StartS4ssSocket(const BrawlOnlineCore::MatchHandover& ho, uint32_t matchHash) noexcept;
	void SendS4ssPacket() noexcept;
	void SendS4ssPeerLeaveBurst() noexcept;
	bool PumpS4ssSocket() noexcept;
	void SendS4cpPacket() noexcept;
	void NotifyS4cpLocalUnlocked() noexcept;
	void NotifyS4cpLocalPayloadChanged() noexcept;
	void StartRankedCharPick(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                         int winnerSlot, bool skipStageStrike, bool preLockLocal = false) noexcept;
	void StartPairedRematchCss(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& prevSetup) noexcept;
	void DisconnectPairedRematch(bool sendPacket, const std::string& notice) noexcept;
	void SendShutdownDisconnectBurst() noexcept;
	void StartAfterPreMatch(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                        bool enableCharPick, bool skipStageStrike, bool preLockLocal = false) noexcept;
	void PumpS4pgSocket() noexcept;
	void PumpS4cpSocket() noexcept;
	PreMatchOutcome ExchangePreMatchPicks(const BrawlOnlineCore::MatchHandover& ho, MatchSetup& setup, uint8_t& gcSlotMaskOut,
	                                      bool enforceTeamColors, bool enableCharPick, bool skipPingCheck, bool skipStageStrike,
	                                      bool localNeedsRoomCharPick = false, bool* needRoomCharPickOut = nullptr) noexcept;

	// ---- Smash4LumenBridge.cpp ----
	void PlayUiSfxPitched(PoyoBridge::GuestHookContext& ctx, uint32_t seCode, int32_t pitchCents) noexcept;
	void PlayUiSfx(PoyoBridge::GuestHookContext& ctx, uint32_t seCode) noexcept;
	void WriteRawUtf16Be(uint32_t dstVa, std::string_view utf8, size_t maxChars) noexcept;
	void PrepareSlotEntry92(uint8_t* dst, int slotIdx, bool isLocalHeldEmpty, uint8_t kind,
	                        uint8_t fid, uint8_t cid, uint8_t team, uint32_t miiSlot = 0xFFFFFFFFu,
	                        int customSourceSlot = -1) noexcept;
	void ClearNonMiiCssSlotCustomMoveFields(uint32_t sb, uint8_t kind, uint8_t fid,
	                                        bool customFightersEnabled = false) noexcept;
	uint32_t WriteMsbtPoolUtf16Be(uint32_t slotIdx, std::string_view utf8) noexcept;
	uint32_t LookupMsbtOverrideGuestVa(uint32_t labelPtr) noexcept;
	void SeedDefaultBrawlOnlineMsbtOverrides();
	void QueueNativePopup(uint32_t kind, const std::string& bodyUtf8, uint32_t focusBtn, NativePopupPurpose purpose);
	void DrainAndPollNativePopup(PoyoBridge::GuestHookContext& ctx) noexcept;
	void UpdateSceneNameFromGuestArg(uint32_t strPtr) noexcept;
	void HidePanelNothingCtrNative(PoyoBridge::GuestHookContext& ctx, uint32_t w) noexcept;
	void SetPanelNothingCtrVisibleNative(PoyoBridge::GuestHookContext& ctx, uint32_t w, bool visible) noexcept;
	void ApplyPanelClosedDimmingNative(PoyoBridge::GuestHookContext& ctx, uint32_t nametagWidgetVa, bool closed) noexcept;
	uint32_t ResolveBtn08WidgetFromCssScene(uint32_t cssThis) noexcept;
	void ApplyNativeBtn08Repurpose(PoyoBridge::GuestHookContext& ctx, uint32_t widgetVa, const std::string& line2Utf8) noexcept;
	bool ShouldHidePanelPrompt(int slotIdx, bool inRoom);
	PoyoBridge::GuestHookAction HookReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookReturnOne(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookReturnVoid(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookMsbtGetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextUtf16(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextUtf16BySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextByLabelFmtBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextByLabelBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelNametagRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCpuDialRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCpuDialHitTest(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookBtn08CustomWidgetRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelNothingCtrCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelNothingSetVisible(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelCtrRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelWinCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelWinRefresh(PoyoBridge::GuestHookContext&, void*) noexcept;

	// ---- Smash4BootAndMenu.cpp ----
	bool ShouldBlockOnlineMenuAction(std::string& bannerOut);
	void HideDisabledWifiMenuTiles(PoyoBridge::GuestHookContext& ctx, uint32_t viewThis) noexcept;
	void ClearStuckFadeOutIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept;
	void StartRetailFadeInFastIfDark(PoyoBridge::GuestHookContext& ctx) noexcept;
	void ForceCloseStuckBattlePopupNoCtx() noexcept;
	void ClearStuckBattlePopupIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept;
	void ClearActiveBattlePauseAndPopupIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept;
	bool MaybePromptUpdateRequiredIfBlocked(bool allowRefresh = false) noexcept;
	bool MaybePromptMaintenanceIfBlocked(bool allowRefresh = false) noexcept;
	void ApplyWaitingRoomBattleModeToGuest() noexcept;
	void RestoreMeleeBattleModeInGuest(bool onlyIfWaitingRoomMode) noexcept;
	void EnsureMenuCommonFullModeIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept;
	void EnsureMenuBgmRestoredIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept;
	void StopAllSoundSeBanksIfAvailable(PoyoBridge::GuestHookContext& ctx, const char* reason, bool unpauseIfPaused = false) noexcept;
	bool TryConsumePendingSceneReplace(PoyoBridge::GuestHookContext& ctx) noexcept;
	PoyoBridge::GuestHookAction HookFriendListCtor(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookIsMenuButtonEnabled(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuBtnSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuSeqTransition(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuViewAddButtonEntry(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuViewUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuSetActive(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuDecideSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuCtrlDecide(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookBootSeqEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	bool SyncActiveLocalPadFromRetailUiPadManager() noexcept;

	// ---- Smash4Css.cpp ----
	int RoomSlotToPanelIdx(const BrawlOnlineCore::RoomSnapshot&, int roomSlot) noexcept;
	int PanelIdxToRoomSlot(const BrawlOnlineCore::RoomSnapshot&, int panelIdx) noexcept;
	bool IsRoomSlotOpen(const BrawlOnlineCore::RoomSnapshot& rm, int rslot) noexcept;
	std::string BuildNonRoomPanelDisplayName(int panelIdx);
	std::string BuildPanelDisplayName(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady);
	std::string BuildPanelStatusText(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady, bool localCoinPlaced);
	void EnsurePersistedPickLoaded(const std::string& uid);
	void EnsureHideRoomCodePrefLoaded(const std::string& uid);
	void FlushPendingSavedPick();
	void QueueSaveActiveNameTag(const std::string& tagUtf8);
	void FlushPendingSavedTag();
	void TrySeedBootInitialNameTagFromPersistence() noexcept;
	void ReconcileSaveDataProfilesIfDirty(bool allowDuringOnlineEntry = false) noexcept;
	void NotifySaveDataProfilesWritten() noexcept;
	void SetTransientCssErrorLocked(const std::string& msg, int seconds = 4);
	void PushRecentCodeLocked(const std::string& code);
	void SaveOfflineRulesIfNeeded() noexcept;
	void RestoreOfflineRulesIfSaved() noexcept;
	void ApplyOnlineCssRulesAndAutoJoin(bool clearRemoteSlots) noexcept;
	void UpdateOnlineCssMsbtOverrides();
	void ClearOnlineCssMsbtOverrides();
	bool IsLocalCoinHeldInHand() noexcept;
	bool IsLocalCoinHeldInHandForSlot(int slotIdx) noexcept;
	bool IsLocalCursorActiveForSlot(int slotIdx) noexcept;
	bool TryReadLocalCssCursorPos(float& outX, float& outY) noexcept;
	void WriteCssPadSlotsToGuest(int localSlot, bool slotAlreadyHuman = true) noexcept;
	void ClearCssPadSlotsToGuest() noexcept;
	void SyncNativeTeamMode(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle) noexcept;
	PoyoBridge::GuestHookAction HookOnlineCssPanelWinRefresh(PoyoBridge::GuestHookContext&, void*) noexcept;
	uint8_t ResolveFighterCostumeCount(uint8_t fighterId) noexcept;
	void RefreshSyncedRoomRulesSignatureSilently() noexcept;
	void SyncNativeRules(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle, const RoomRulesConfig& rules) noexcept;
	void RefreshBtn02EmblemNative(PoyoBridge::GuestHookContext& ctx, uint32_t cssThis) noexcept;
	void SyncCssHeaderRuleControls(PoyoBridge::GuestHookContext& ctx, uint32_t cssThis, bool canEditRules, bool isRoom) noexcept;
	void TriggerOnlineCssStart();
	void ExitRoomWaitingRoomToCss() noexcept;
	bool HasAllPracticeQueueCapabilities() noexcept;
	PoyoBridge::GuestHookAction HookCursorIdxToSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCursorMgrTryJoinPad(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCursorMgrActivateCursor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssOnMiiSelected(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssOnClickFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssUnselectFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssCoinMoveToward(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssNormalSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBtn02Click(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBtn08Click(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBtn03ClickRules(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssStockDecClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssStockIncClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBlockOfflineExitReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBlockOfflineExitVoid(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelNameClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssTeamFlagClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssFace2CollideClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelWidgetDispatch(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssRegisterSlotNametag(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelNameRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssTeamFlagUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelFrameUpdateTeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelFrameBuildLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssLumenSetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssOnReadyBannerPressed(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssIsReadyToFight(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssSetReadyBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssIsCostumeOccupied(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssDedupSlotCostume(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;

	// ---- Smash4RulesUi.cpp ----
	const char* StageChoiceToWire(uint8_t sc) noexcept;
	uint8_t StageChoiceFromWire(const std::string& s) noexcept;
	std::vector<std::vector<uint8_t>> ValidStrikePatternsForCount(size_t starterCount);
	void EnsureValidStrikesForStarters(RoomRulesConfig& cfg);
	std::string ComputeRoomRulesSignature(const BrawlOnlineCore::RoomSnapshot& room);
	void SyncGuestRulesFromRoomSnapshot(const BrawlOnlineCore::RoomSnapshot& room, bool allowToast);
	void ResetRoomRulesOverridesLocked() noexcept;
	void RefreshAvailableRulesets();
	void PushRoomRulesToWire(const RoomRulesConfig& cfg, bool pushStages, bool pushFormat);
	void WriteStageMask16(uint32_t baseVa, const std::vector<uint16_t>& ids) noexcept;
	std::vector<uint16_t> ReadStageMask16(uint32_t baseVa);
	uint8_t RoomStageChoiceToNative(uint8_t sc) noexcept;
	uint8_t NativeStageChoiceToRoom(uint8_t n) noexcept;
	void WriteRoomRulesToAppState(const RoomRulesConfig& cfg) noexcept;
	void SetNativeRuleMsbtOverrides();
	void ClearNativeRuleMsbtOverrides();
	void PrepareAndEnterNativeRules();
	bool IsRoomModeActive() noexcept;
	PoyoBridge::GuestHookAction HookRuleGuestNoWrite(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleGuestBlockEdit(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleViewIsRowEditable(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleViewSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleViewExitScene(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleStageSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleStageSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleItemSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleItemSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept;

	// ---- Smash4StageSelect.cpp ----
	bool Is4xmSssCompactHeader() noexcept;
	std::string FormatSssHeaderText(const BrawlOnlineCore::StageSetupView& ss);
	bool IsStageInList(const std::vector<uint8_t>& list, uint8_t stageId) noexcept;
	void RefreshStageIconLocks(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis) noexcept;
	std::string FormatSssBarTitle(const BrawlOnlineCore::StageSetupView& ss);
	void FormatSssHeaderSlots(const BrawlOnlineCore::StageSetupView& ss,
	                          std::string& outTitle,
	                          std::string& outTimer);
	void UpdateSssHeaderNative(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis, const BrawlOnlineCore::StageSetupView& ss) noexcept;
	void SampleLocalSssCursorFromGuest(uint32_t sssThis) noexcept;
	bool ShouldFinishOnlineStageStrikeNow(uint16_t& outStage, int8_t& outForm) noexcept;
	void FinishOnlineStageStrike(uint16_t decidedStage, int8_t decidedStageForm = -1);
	void PopStageSelectSceneToCssGuest(PoyoBridge::GuestHookContext& ctx, uint32_t seqThis) noexcept;
	void BeginSssReturnToCssRetry() noexcept;
	void ResetSssAbortReturnTracker() noexcept;
	void HandleSssPeerLeftToCss(PoyoBridge::GuestHookContext& ctx) noexcept;
	void FailOpenStalledSssEnterToCss(PoyoBridge::GuestHookContext& ctx) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectInit(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectFinalize(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookEnterState2(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookShouldEnterStageSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageIconGridSetup(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageParamGetMaxPlayers(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectCanSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectDecideStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageRandomPickStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectBlockCancel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;

	// ---- Smash4MatchHooks.cpp ----
	PoyoBridge::GuestHookAction HookSceneChange(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMainLoopSeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLaunchMelee(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnSimStart(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageManagerOnLoadComplete(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageManagerInitPostLoad(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookBattleScenePostMiiHudBust(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookSetSlotKeyConfig(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnEnterResult(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookUpdateResult(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookIsResultFinished(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCheckMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookFinalizeWinner(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookBattleCtrlMatchEndBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookBattleCtrlMatchEndWait(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	void ResetMatchEndGateLocked() noexcept;
	bool IsMatchEndResultEnteredLocked() noexcept;
	bool IsMatchEndInSuddenDeathLocked() noexcept;
	bool IsMatchEndPostKoDesyncSuppressedLocked(int32_t desyncFrame) noexcept;
	bool DoesMatchEndOutcomeAllowViewingResultsLocked() noexcept;
	void NotifyMatchEndResultOutcomeLocked(uint8_t endReason, uint8_t numWinners, bool isTeamBattle) noexcept;
	void CommitConfirmedMatchResultIfReadyLocked(bool forceOnExit = false) noexcept;
	bool EvaluateHostPostMatchDetachLocked(bool rollbackActive,
	                                       bool startNetSession,
	                                       bool aborting,
	                                       bool saltyRunback,
	                                       bool matchResultLatched,
	                                       bool peerDisconnected,
	                                       uint64_t stallMs,
	                                       uint64_t elapsedSinceMatchResultMs) noexcept;
	bool GetActiveOnlineCustomMiiSize() noexcept;
	PoyoBridge::GuestHookAction HookCheckLras(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookGetQuitState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMeleeSceneIntroWait(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookMeleeSceneStateBattle(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnExitResult(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookState5ReturnToCss(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookPushCss(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssFinalize(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMeleePauseUnpaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPauseUpdatePaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCanTakeSnapshot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPhotoSaveTaskStart(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPhotoSaveTaskRun(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPracticeUpdateMatchState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	void EmitVulkanShaderMatchSummaryOnce() noexcept;
	void EmitPostMatchTelemetryOnce(bool preMatchTimedOut = false) noexcept;
	void ResetModGraphicPackActivationDiagnostic() noexcept;
	void CheckAndLogModGraphicPackActivationOnce() noexcept;
	MatchSetup BuildSelfTestSetup();

	// ---- Smash4InputRouter.cpp ----
	void SeedInitialLocalPadSourceIfUnchosen() noexcept;
	void BumpFilterSnapEpoch() noexcept;
	bool IsRoomCodeCharAllowed(char c) noexcept;
	bool IsKeypadCellEnabled(CodePromptKind kind, int r, int c) noexcept;
	void UpdateKeypadSuggestion(uint8_t scrollMode);

	// ---- Smash4Session.cpp ----
	void EnsureBrawlOnlineCoreInit();
	bool IsSelfTestEnvSet();
	bool IsGameplayRollbackEnvSet();
	bool ResolveDefaultAutoSkipResults() noexcept;
	void ClearMatchSessionHandoverStateLocked() noexcept;

	// ---- Smash4Css.cpp ----
	ResolvedOnlineModeRules ResolveCurrentOnlineModeRules(BrawlOnlineCore::SearchMode mode) noexcept;
	void WriteCssMiiSpecialsToGuestSlot(uint32_t cssSlotIdx, const std::array<uint8_t, 4>& specials) noexcept;
	bool IsCssMiiSpecialsPickerOpenLocked() noexcept;
	bool IsCssMiiSpecialsPickerOpen() noexcept;
	void CloseCssMiiSpecialsPickerIfOpenLocked() noexcept;
	void CloseCssMiiSpecialsPickerIfOpen() noexcept;
	void ClearCssLumenWidgetCachesAndPickerLocked() noexcept;
	bool IsLocalCssCursorOverMiiSpecialsBadge(
		int localSlot,
		bool inRoomMode,
		bool hasTeamFlagTopLeft) noexcept;
	CssMiiSpecialsPickerStepResult HandleCssMiiSpecialsControllerInput(
		int localSlot,
		uint8_t localLiveFid,
		bool localCoinPlaced,
		bool canEdit,
		bool cursorOverBadge,
		uint32_t edgePress,
		uint32_t dirStep) noexcept;
#if defined(ENABLE_4GLORY_PLUGIN)
	smash4_online::CssMiiSpecialsOverride SnapshotCssMiiSpecialsOverride() noexcept;
	void TickOfflineCssMiiSpecialsOnCssUpdate(PoyoBridge::GuestHookContext& ctx, uint32_t cssThis) noexcept;
	void ClearOfflineCssMiiSpecialsRuntimeLocked(uint32_t cssThis = 0u) noexcept;
	void ResetAllOfflineCssMiiSpecialsLocked() noexcept;
	bool IsAnyOfflineCssMiiSpecialsPickerOpenLocked() noexcept;
	int FindOfflineCssMiiSlotForPad(int32_t padSlot,
	                                OfflineCssSceneKind& outSceneKind,
	                                bool& outHasTeamFlag,
	                                uint8_t& outSlotKind,
	                                bool& outCoinPlaced,
	                                uint8_t& outLiveFid,
	                                bool& outSubDialogOpen,
	                                bool& outPickerOpen,
	                                float& outPanelCenterNormX) noexcept;
	bool IsOfflineCssCursorOverMiiSpecialsBadge(int slotIdx,
	                                            OfflineCssSceneKind sceneKind,
	                                            bool hasTeamFlagTopLeft,
	                                            float panelCenterNormX) noexcept;
	CssMiiSpecialsPickerStepResult HandleOfflineCssMiiSpecialsControllerInput(
		int slotIdx,
		uint8_t liveFid,
		bool coinPlaced,
		bool canEdit,
		bool cursorOverBadge,
		uint32_t edgePress,
		uint32_t dirStep) noexcept;
	void CloseOfflineCssMiiSpecialsPickerForSlot(int slotIdx) noexcept;
	void ApplyOfflineCssMiiSpecialsToGuestMatchPlayers() noexcept;
#endif

	// ---- Smash4PeerTransport.cpp ----
	std::optional<std::string> ConfigureGameplayNetForActiveEngine(
		const BrawlOnlineCore::MatchHandover& ho,
		uint8_t gcMask,
		const std::array<uint8_t, 8>* slotPadTypes = nullptr);

	// ---- Smash4Replay.cpp ----
	std::string SerializeMatchSetupJson(const MatchSetup& s, uint8_t gcMask, const RoomRulesConfig* roomRules = nullptr);
	void DispatchPlaybackColdBootToCss(const char* curtainLabel) noexcept;
} // namespace Smash4Online::Detail
