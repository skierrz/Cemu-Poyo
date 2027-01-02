#pragma once

// Layer A (Gameplay-Only Rollback) & Layer C (Native Online UI) controller for
// Super Smash Bros. for Wii U (USA Update v304 / cross_f.rpx hash 0xc80dd694).
//
// All guest hooks are gated by exact 4-instruction big-endian opcode signatures (sig4)
// and fail closed to whole-machine rollback if any signature mismatches (4xM / Project 4 safety).

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4CssChromePlan.h"
#include "Cafe/Online/Smash4/Smash4RoomCodeUi.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "input/api/GameCube/GCPadStatus.h"
#include "smash4_online/casual_rules.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/random_fighter_pool.h"
#include "smash4_online/room_rotation.h"
#include "smash4_online/weighted_random_stage_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace picojson
{
	class value;
	using object = std::map<std::string, value>;
}

namespace OnlinePlugin
{
	class IPlugin;
}

namespace Rollback
{
	struct PadInput;
}

namespace Smash4Online
{
	struct PlayerSetup
	{
		bool active = false;
		bool isCpu = false;
		uint8_t fighterId = 0xFF;  // Smash 4 CSS UI fighter ID (0 = Mario, 1 = Luigi, ...)
		uint8_t costumeId = 0;     // 0..7 (0..15 for Little Mac); for Random (0/200) carries 1-bit costume policy (0=Uniform, 1=RetailDefault70)
		bool isRandomPick = false; // True when player locked Random (0 or 200) prior to ResolveRandomFighters (hides rolled fighter on SSS)
		uint8_t randomCostumePref = 0; // Captured 1-bit Random costume preference (0=Uniform, 1=RetailDefault70) prior to ResolveRandomFighters
		uint8_t teamId = 0;        // 0..3
		uint8_t handicapIdx = 0;   // 0..30 (synced via S4MS for handicap-enabled mods like 4xM)
		uint8_t portColor = 0xFF;  // 0xFF=default, 0..64=opt-in mod CSS port color (synced via S4MS/S4CP)
		uint8_t cpuLevel = 0;
		int8_t padSlot = -1;       // 0..7/9..16 for human pads (9+s=HPAD GC, 2+ch=KPAD Wiimote/Nunchuk)
		uint8_t padType = 0;       // smash4_online::PadType (0=kGcc [GC/Pro/GamePad/Classic], 3=kWiimote, 4=kNunchuk)
		std::string nametag;       // Optional local Smash 4 custom nametag (UTF-8 up to 10 chars; empty -> native P1/P2)
		std::string displayName;   // 4Glory online display name (rendered under percent HUD & SSS)
		std::string connectCode;   // 4Glory online connect code (e.g. ABCD#123)
		bool hasKeyConfig = false;
		std::array<uint8_t, 60> keyConfig{};
		bool hasMii = false;
		uint8_t miiClass = 0;                 // 0=Brawler, 1=Swordfighter, 2=Gunner
		uint8_t miiVoice = 0;                 // 0..4
		uint16_t miiHatId = 0;                // 0..97
		uint16_t miiOutfitId = 0;             // 0..124
		uint8_t miiFavColor = 0;              // 0..11
		bool miiCustomSize = false;
		std::array<uint8_t, 96> miiStoreData{};
		bool hasCustomSpecials = false;
		std::array<uint8_t, 4> customSpecials{ 0, 0, 0, 0 };
		smash4_online::EquipmentLoadout equipment{};
	};

	struct MatchSetup
	{
		uint8_t stageId = 1;       // UI stage ID (1 = Battlefield)
		uint8_t stageForm = 0;     // 0 = normal, 1 = Omega
		uint8_t bgmId = 0xFF;      // 0xFF = default
		int8_t substageVariant = 0;
		uint8_t stockCount = 2;
		uint8_t timeMinutes = 6;
		bool teamBattle = false;
		bool teamAttack = true;
		bool pauseEnabled = false;
		bool autoSkipResults = true;
		bool saltyRunback = false;
		bool rankedMode = false;
		bool competitiveTimeoutTiebreak = false;
		bool startNetSession = false;
		bool allowCustomMiiSize = false;
		bool customSpecialsEnabled = false;
		smash4_online::RoomCasualRules casual{};
		uint64_t matchSeed = 0x534D345355533330ULL;
		std::array<PlayerSetup, 8> players{};
	};

	enum class State : uint8_t
	{
		Disabled = 0,
		Booting,
		LocalCssIdle,        // Base snapshot captured; zero-rollback native CSS/SSS
		Searching,           // Active BrawlOnline matchmaking search
		RankedCharPick,      // Ranked character-first pick phase (Game 1 blind 45s / Game 2+ winner-first)
		StageStriking,       // Native StageSelectScene stage striking & counterpicking
		LaunchingMatch,      // Base snapshot restored, MatchSetup injected, loading MeleeScene
		InMatchRollback,     // Active gameplay-only rollback (since BattleScene::OnSimStart)
		ViewingResults,      // Post-match native ResultScene (opt-in Casual Rooms, rollback disengaged)
		ReturningToCss,      // Disengaging rollback -> back to zero-rollback CSS
		RoomWatching,        // In-process RoomWatch (sit-out member watching live room match)
		PlayInSwitching,     // Matched on another mod (SM4M PlayIn 0x23) -> awaiting launcher relaunch
	};

	// Authoritative unified online match lifecycle phase (replaces scattered end-of-match /
	// return booleans with one phase enum + ExitDisposition + single TransitionPhase choke point).
	enum class MatchLifecyclePhase : uint8_t
	{
		Disabled = 0,
		Booting,
		CssInteractive,
		Searching,
		CharPick,
		StageStriking,
		LaunchingMatch,
		InMatchActive,
		MatchEndedPendingExit,
		ViewingResults,
		ReturningToCss,
		RoomWatching,
		PlayInSwitching,
	};

	enum class ExitDisposition : uint8_t
	{
		None = 0,
		ReturnToCssClear,
		ReturnToCssBo3Next,
		SaltyRunback,
		ReturnToCssStayPaired,
	};

	inline State MatchLifecyclePhaseToState(MatchLifecyclePhase phase) noexcept
	{
		switch (phase)
		{
		case MatchLifecyclePhase::Disabled:              return State::Disabled;
		case MatchLifecyclePhase::Booting:               return State::Booting;
		case MatchLifecyclePhase::CssInteractive:        return State::LocalCssIdle;
		case MatchLifecyclePhase::Searching:             return State::Searching;
		case MatchLifecyclePhase::CharPick:              return State::RankedCharPick;
		case MatchLifecyclePhase::StageStriking:         return State::StageStriking;
		case MatchLifecyclePhase::LaunchingMatch:        return State::LaunchingMatch;
		case MatchLifecyclePhase::InMatchActive:         return State::InMatchRollback;
		case MatchLifecyclePhase::MatchEndedPendingExit: return State::InMatchRollback;
		case MatchLifecyclePhase::ViewingResults:        return State::ViewingResults;
		case MatchLifecyclePhase::ReturningToCss:        return State::ReturningToCss;
		case MatchLifecyclePhase::RoomWatching:          return State::RoomWatching;
		case MatchLifecyclePhase::PlayInSwitching:       return State::PlayInSwitching;
		default:                                         return State::Disabled;
		}
	}

	inline const char* MatchLifecyclePhaseToString(MatchLifecyclePhase phase) noexcept
	{
		switch (phase)
		{
		case MatchLifecyclePhase::Disabled:              return "disabled";
		case MatchLifecyclePhase::Booting:               return "booting";
		case MatchLifecyclePhase::CssInteractive:        return "css_interactive";
		case MatchLifecyclePhase::Searching:             return "searching";
		case MatchLifecyclePhase::CharPick:              return "char_pick";
		case MatchLifecyclePhase::StageStriking:         return "stage_striking";
		case MatchLifecyclePhase::LaunchingMatch:        return "launching_match";
		case MatchLifecyclePhase::InMatchActive:         return "in_match_active";
		case MatchLifecyclePhase::MatchEndedPendingExit: return "match_ended_pending_exit";
		case MatchLifecyclePhase::ViewingResults:        return "viewing_results";
		case MatchLifecyclePhase::ReturningToCss:        return "returning_to_css";
		case MatchLifecyclePhase::RoomWatching:          return "room_watching";
		case MatchLifecyclePhase::PlayInSwitching:       return "play_in_switching";
		default:                                         return "unknown";
		}
	}

	// Sudden-Death-safe game-result predicate (RecordMatchResultFromGuestLocked defers on
	// endReason == 7 TIME! ties and allows numWinners == 2 for Team Battle).
	inline bool IsCurrentGameResultDecided(uint32_t activeGameNumber, uint32_t recordedResultForGame) noexcept
	{
		const uint32_t curGame = (activeGameNumber == 0u) ? 1u : activeGameNumber;
		return recordedResultForGame == curGame;
	}

	// Derived phase predicates (never independent writable booleans).
	inline bool IsOnCssInteractive(MatchLifecyclePhase phase, bool onCssLive, bool inMeleeScene) noexcept
	{
		return !inMeleeScene && onCssLive &&
		       (phase == MatchLifecyclePhase::CssInteractive ||
		        phase == MatchLifecyclePhase::Searching ||
		        phase == MatchLifecyclePhase::CharPick);
	}

	inline bool CanRouteOnlineCssInput(MatchLifecyclePhase phase,
	                                   bool onlineCssSession,
	                                   bool onCssLive,
	                                   bool inMeleeScene) noexcept
	{
		if (inMeleeScene || !onlineCssSession || !onCssLive)
			return false;
		return phase == MatchLifecyclePhase::Booting ||
		       phase == MatchLifecyclePhase::CssInteractive ||
		       phase == MatchLifecyclePhase::Searching ||
		       phase == MatchLifecyclePhase::CharPick;
	}

	inline bool CanStartMatchmaking(MatchLifecyclePhase phase,
	                                bool inMeleeScene,
	                                bool pendingBetweenGameTransition = false,
	                                bool hasUnfinishedRankedSet = false) noexcept
	{
		return !inMeleeScene &&
		       !pendingBetweenGameTransition &&
		       !hasUnfinishedRankedSet &&
		       (phase == MatchLifecyclePhase::Booting ||
		        phase == MatchLifecyclePhase::CssInteractive);
	}

	inline bool CanTriggerOnlineCssStart(MatchLifecyclePhase phase, bool inMeleeScene) noexcept
	{
		return !inMeleeScene &&
		       (phase == MatchLifecyclePhase::CssInteractive ||
		        phase == MatchLifecyclePhase::CharPick);
	}

	inline bool CanAcceptLauncherIpc(MatchLifecyclePhase phase,
	                                 bool inMeleeScene,
	                                 bool pendingBetweenGameTransition = false,
	                                 bool hasUnfinishedRankedSet = false) noexcept
	{
		return !inMeleeScene &&
		       !pendingBetweenGameTransition &&
		       !hasUnfinishedRankedSet &&
		       (phase == MatchLifecyclePhase::Booting ||
		        phase == MatchLifecyclePhase::CssInteractive ||
		        phase == MatchLifecyclePhase::Searching);
	}

	inline constexpr uint8_t NormalizeRoomBestOf(uint8_t bestOf) noexcept
	{
		return (bestOf == 3u || bestOf == 5u || bestOf == 7u) ? bestOf : 1u;
	}

	// Only sync live RoomSnapshot rules while idling on Room CSS with no active match flow.
	// Once a match begins (S4MS/S4RM -> CharPick -> StageStriking -> LaunchingMatch -> InMatch),
	// Host S4RM rules are authoritative and stale RoomSnapshot polls must never overwrite them.
	inline constexpr bool CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase phase,
	                                                        bool hasActiveMatch,
	                                                        bool charPickActive,
	                                                        bool inOnlineStageStrike) noexcept
	{
		if (hasActiveMatch || charPickActive || inOnlineStageStrike)
			return false;
		return phase == MatchLifecyclePhase::Booting ||
		       phase == MatchLifecyclePhase::CssInteractive;
	}

	// In Room mode, wait until native Room CSS is live and no scene replace is in flight before
	// taking a ready match, so S4MS/S4CP always enters on a valid CharacterSelectNormalScene.
	inline constexpr bool CanStartRoomMatchOnCss(bool inRoomMode,
	                                             bool onCssLive,
	                                             uint32_t cssSceneThis,
	                                             bool hasPendingSceneReplace) noexcept
	{
		if (!inRoomMode)
			return true;
		return !hasPendingSceneReplace && onCssLive && cssSceneThis >= 0x10000000u;
	}

	// Room rules must push to CoreBackend wire whenever the Host is in a room,
	// including during the CREATE_ROOM -> Room CSS transition window before
	// g_inRoomSessionMode flips true. Mock rooms and non-host Guests never push.
	inline constexpr bool ShouldPushRoomRulesToWire(bool inRoomSessionMode,
	                                                bool snapshotInRoom,
	                                                bool snapshotIsHost,
	                                                bool mockRoomActive) noexcept
	{
		if (mockRoomActive)
			return false;
		if (!inRoomSessionMode && !snapshotInRoom)
			return false;
		if (snapshotInRoom && !snapshotIsHost)
			return false;
		return true;
	}

	// Single Source of Truth for effective match pause permission across S4SK,
	// BuildSetupFromHandover, InjectPreBuildMatchSetup, HookOnSimStart, and
	// HookPauseUpdatePaused so Host and Guest never pass S4SK identically while
	// disagreeing on START stripping or MeleePause gating.
	inline constexpr bool ResolveEffectiveMatchPauseEnabled(bool inRoomSessionMode,
	                                                        bool roomRulesPauseNormal,
	                                                        bool setupPauseEnabled) noexcept
	{
		return inRoomSessionMode ? roomRulesPauseNormal : setupPauseEnabled;
	}

	// Verified retail cross_f.rpx MeleePause hook decision:
	// - State_Unpaused (0x02FC5D54): *(uint8_t*)(meleePause + 0x18E) = 0 prevents entering Pause.
	// - UpdatePaused (0x02FC5A24): *(uint8_t*)(meleePause + 0xD0) = 0 + global mask 0x10496A48 = 0
	//   with RunOriginal lets retail 0x02FC5A80..0x02FC5B10 cleanly unpause (NEVER skip UpdatePaused!).
	struct PauseHookDecision
	{
		bool blockPauseEntryFlag = false;
		bool forceUnpauseFlag = false;
		bool clearGlobalPauseMask = false;
		bool skipOriginal = false;
	};

	inline constexpr PauseHookDecision EvaluateOnlinePauseUnpausedHook(
		State state,
		bool inRoomSessionMode,
		bool roomRulesPauseNormal,
		bool setupPauseEnabled,
		bool rankedMode,
		bool startNetSession,
		bool isPlaybackActive = false) noexcept
	{
		PauseHookDecision d{};
		if (state == State::InMatchRollback)
		{
			const bool pauseAllowed = ResolveEffectiveMatchPauseEnabled(
				inRoomSessionMode, roomRulesPauseNormal, setupPauseEnabled);
			d.blockPauseEntryFlag = (rankedMode || startNetSession || isPlaybackActive) && !pauseAllowed;
		}
		return d;
	}

	inline constexpr PauseHookDecision EvaluateOnlinePauseUpdatePausedHook(
		State state,
		bool inRoomSessionMode,
		bool roomRulesPauseNormal,
		bool setupPauseEnabled,
		bool rankedMode,
		bool startNetSession,
		bool peerDisconnected,
		bool pendingMeleeAbort = false,
		bool isPlaybackActive = false) noexcept
	{
		PauseHookDecision d{};
		if (state == State::InMatchRollback)
		{
			if (peerDisconnected || pendingMeleeAbort)
			{
				d.forceUnpauseFlag = true;
				d.clearGlobalPauseMask = true;
				d.skipOriginal = false;
				return d;
			}
			const bool pauseAllowed = ResolveEffectiveMatchPauseEnabled(
				inRoomSessionMode, roomRulesPauseNormal, setupPauseEnabled);
			const bool blockPause = (rankedMode || startNetSession || isPlaybackActive) && !pauseAllowed;
			if (blockPause)
			{
				d.forceUnpauseFlag = true;
				d.clearGlobalPauseMask = true;
				d.skipOriginal = false;
			}
		}
		return d;
	}

	// In BuildSetupFromHandover, Host's g_roomRules is authoritative (matching S4RM
	// and GetRoomRuleOverridesForMatch), so a lagged RoomSnapshot must never revert
	// Host's handover rules (including pauseNormal). Guests may adopt valid snapshot
	// rules as initial defaults before Host S4RM arrives.
	inline constexpr bool ShouldAdoptRoomSnapshotRulesInHandover(bool inRoomSessionMode,
	                                                             bool snapshotRulesValid,
	                                                             bool snapshotIsHost) noexcept
	{
		return inRoomSessionMode && snapshotRulesValid && !snapshotIsHost;
	}

	inline bool CanDetectDisconnectOrLras(MatchLifecyclePhase phase,
	                                      uint32_t activeGameNumber,
	                                      uint32_t recordedResultForGame) noexcept
	{
		return phase == MatchLifecyclePhase::InMatchActive &&
		       !IsCurrentGameResultDecided(activeGameNumber, recordedResultForGame);
	}

	// Analog trigger threshold (43/255) matching Smash 4 retail, host gc_trigger_fix,
	// 4xM 1.8.2 Sm4shGccTriggers_v304, and 4xM dev native trigger fix so trigger-plugged
	// GCCs, PhobGCC analog triggers, and light-press triggers all register LRAS identically.
	inline constexpr uint8_t kGcLrasTriggerThreshold = 43u;

	inline constexpr bool IsGcLrasHeld(uint16_t buttons, uint8_t triggerL, uint8_t triggerR) noexcept
	{
		const bool hasA = (buttons & GameCube::BTN_A) != 0u;
		const bool hasStart = (buttons & GameCube::BTN_START) != 0u;
		const bool hasL = ((buttons & GameCube::BTN_L) != 0u) || (triggerL >= kGcLrasTriggerThreshold);
		const bool hasR = ((buttons & GameCube::BTN_R) != 0u) || (triggerR >= kGcLrasTriggerThreshold);
		return hasA && hasStart && hasL && hasR;
	}

	// Canonical / VPAD LRAS check: accepts both L+R+A+PLUS and ZL+ZR+A+PLUS (and mixed L/ZL + R/ZR)
	// across Pro Controller, ProGCC, and Wii U GamePad.
	inline constexpr bool IsVpadLrasHeld(uint32_t buttons) noexcept
	{
		constexpr uint32_t kVpadA = 0x8000u;
		constexpr uint32_t kVpadZL = 0x0080u;
		constexpr uint32_t kVpadZR = 0x0040u;
		constexpr uint32_t kVpadL = 0x0020u;
		constexpr uint32_t kVpadR = 0x0010u;
		constexpr uint32_t kVpadPlus = 0x0008u;
		const bool hasA = (buttons & kVpadA) != 0u;
		const bool hasPlus = (buttons & kVpadPlus) != 0u;
		const bool hasL = (buttons & (kVpadL | kVpadZL)) != 0u;
		const bool hasR = (buttons & (kVpadR | kVpadZR)) != 0u;
		return hasA && hasPlus && hasL && hasR;
	}

	// Slot-level in-match LRAS check across both native GameCube HPAD and mapped controllers
	// (Pro / GamePad / XInput / DualSense / Classic / Keyboard) riding 4Glory HPAD crossplay.
	// Because mapped controllers project 4 shoulders (L, R, ZL, ZR) onto 3 GC shoulders (L, R, Z)
	// where default ZL/ZR map to GC_Z (and custom binds can remap L/R to Jump/Grab), checking the
	// delay_frames-aligned local VPAD hold bitmask guarantees ZL+ZR+A+START, L+R+A+START, and mixed
	// shoulder chords trigger LRAS cleanly on the exact same simFrame as remote peers' GC wire
	// input (zero 1..D frame early RAM mutation while rollback is active).
	inline constexpr bool IsNativeKpadPadTypeU8(uint8_t padType) noexcept
	{
		return padType == 3u || padType == 4u; // PadType::kWiimote (3) or PadType::kNunchuk (4)
	}

	inline constexpr bool IsWiimoteRawLrasHeld(uint8_t kpadDevType, uint16_t kpadHold) noexcept
	{
		const uint8_t norm = Rollback::NormalizeKpadDevTypeForTitle(kpadDevType, false);
		if (norm == 1u) // kWAPDevFreestyle (Wiimote + Nunchuk): Z + C + A + Plus
		{
			constexpr uint16_t kNunchukLras = 0x2000u | 0x4000u | 0x0800u | 0x0010u;
			return (kpadHold & kNunchukLras) == kNunchukLras;
		}
		if (norm == 0u) // kWAPDevCore (Sideways Wiimote): A + B + 1 + 2 + Plus
		{
			constexpr uint16_t kSidewaysLras = 0x0800u | 0x0400u | 0x0200u | 0x0100u | 0x0010u;
			return (kpadHold & kSidewaysLras) == kSidewaysLras;
		}
		return false;
	}

	inline constexpr bool IsSlotLrasHeld(bool slotUsesGcTransport,
	                                     bool isLocalSlot,
	                                     bool localPadIsPhysicalGc,
	                                     uint16_t gcButtons,
	                                     uint8_t gcTriggerL,
	                                     uint8_t gcTriggerR,
	                                     uint32_t rollbackVpadButtons,
	                                     uint32_t delayedLocalMappedVpadButtons,
	                                     bool hasRawKpad = false,
	                                     uint8_t kpadDevType = 0u,
	                                     uint16_t kpadHold = 0u) noexcept
	{
		if (slotUsesGcTransport)
		{
			if (IsGcLrasHeld(gcButtons, gcTriggerL, gcTriggerR))
				return true;
			if (isLocalSlot && !localPadIsPhysicalGc && IsVpadLrasHeld(delayedLocalMappedVpadButtons))
				return true;
			return false;
		}
		if (hasRawKpad)
			return IsWiimoteRawLrasHeld(kpadDevType, kpadHold);
		return IsVpadLrasHeld(rollbackVpadButtons);
	}

	inline constexpr uint32_t kMiiSlotInvalid = 0xFFFFFFFFu;
	inline constexpr uint32_t kMaxValidMiiSlots = 99u;

	inline constexpr bool IsMiiUiFighter(uint8_t fighterId) noexcept
	{
		return fighterId >= 1u && fighterId <= 3u;
	}

	inline constexpr uint32_t ResolveEffectiveLocalMiiSlot(uint32_t liveCssMiiSlot,
	                                                       uint32_t rememberedMiiSlot) noexcept
	{
		if (liveCssMiiSlot < kMaxValidMiiSlots)
			return liveCssMiiSlot;
		if (rememberedMiiSlot < kMaxValidMiiSlots)
			return rememberedMiiSlot;
		return kMiiSlotInvalid;
	}

	inline void ClearPlayerMiiState(PlayerSetup& p) noexcept
	{
		p.hasMii = false;
		p.miiClass = 0u;
		p.miiVoice = 0u;
		p.miiHatId = 0u;
		p.miiOutfitId = 0u;
		p.miiFavColor = 0u;
		p.miiCustomSize = false;
		p.miiStoreData.fill(0u);
		p.customSpecials = { 0u, 0u, 0u, 0u };
	}

	// Bounded PlayIn cross-mod switch timeout (20s): prevents permanent softlock if launcher refuses/fails switchTo.
	inline constexpr uint64_t kPlayInSwitchTimeoutMs = 20000ull;

	inline constexpr bool ShouldTimeoutPlayInSwitch(MatchLifecyclePhase phase,
	                                                uint64_t elapsedMs,
	                                                uint64_t timeoutMs = kPlayInSwitchTimeoutMs) noexcept
	{
		return phase == MatchLifecyclePhase::PlayInSwitching && elapsedMs >= timeoutMs;
	}

	// Unconditional START/B cancel predicate while State::Searching or State::PlayInSwitching (works even with 0 QueueAcks).
	inline constexpr bool CanCancelSearchingByButton(MatchLifecyclePhase phase,
	                                                 bool inRoom,
	                                                 bool pairedRematchLocked,
	                                                 bool startEdgePress,
	                                                 bool bShortRelease,
	                                                 bool hasQueueAck) noexcept
	{
		(void)hasQueueAck;
		if (inRoom || pairedRematchLocked)
			return false;
		if (phase != MatchLifecyclePhase::Searching && phase != MatchLifecyclePhase::PlayInSwitching)
			return false;
		return startEdgePress || bShortRelease;
	}

	inline bool ShouldSuppressDisconnectUi(MatchLifecyclePhase phase,
	                                       uint32_t activeGameNumber,
	                                       uint32_t recordedResultForGame) noexcept
	{
		return phase == MatchLifecyclePhase::MatchEndedPendingExit ||
		       phase == MatchLifecyclePhase::ReturningToCss ||
		       IsCurrentGameResultDecided(activeGameNumber, recordedResultForGame);
	}

	inline ExitDisposition ComputeExitDisposition(bool bo3NextGame,
	                                              bool saltyRunback,
	                                              bool abortingToCss,
	                                              bool stayPairedRematch = false) noexcept
	{
		if (abortingToCss)
		{
			if (bo3NextGame)
				return ExitDisposition::ReturnToCssBo3Next;
			return stayPairedRematch ? ExitDisposition::ReturnToCssStayPaired : ExitDisposition::ReturnToCssClear;
		}
		if (bo3NextGame)
			return ExitDisposition::ReturnToCssBo3Next;
		if (saltyRunback)
			return ExitDisposition::SaltyRunback;
		if (stayPairedRematch)
			return ExitDisposition::ReturnToCssStayPaired;
		return ExitDisposition::ReturnToCssClear;
	}

	// Deterministic Match-End & Pre-xscene_result Rollback Detach Gate (#128 / O3).
	// Eliminates both pre-detach rollback-window stalls (peer quit freezing sim_frame
	// below anchor + 30) and post-detach Results deadlocks (P1 quit-out, No Contest
	// endReason == 9, or non-team numWinners != 1 while autoSkipResults == false).
	inline constexpr uint32_t kMeleeSceneResultScriptPtrOff = 0x3C8u;
	inline constexpr uint32_t kMeleeSceneResultWipeStartedOff = 0x3DCu;
	inline constexpr uint32_t kMeleeSceneResultWipePendingOff = 0x3ECu;

	inline constexpr uint8_t kEndReasonTimeUp = 1u;
	inline constexpr uint8_t kEndReasonGame = 2u;
	inline constexpr uint8_t kEndReasonSuddenDeathEvent = 7u;
	inline constexpr uint8_t kEndReasonNormalOrSdFinal = 8u;
	inline constexpr uint8_t kEndReasonNoContest = 9u;

	// INVARIANT-TIMING(result-detach): 8 confirmed frames ensure redundant gameplay inputs
	// flush through MeleeScene::onEnterResult before symmetric rollback detach; 30-frame/tick
	// ceiling guarantees bounded exit even if a disconnected peer freezes sim_frame at rollback_window.
	inline constexpr int32_t kResultDetachPeerAckBufferFrames = 8;
	inline constexpr int32_t kMaxResultDetachWaitFrames = 30;
	inline constexpr uint32_t kMinPostDetachResultTicks = 10u;
	inline constexpr uint32_t kMaxPostDetachAutoSkipTicks = 300u;
	inline constexpr uint32_t kVanillaGameEndSlowMoFrames = 110u;
	inline constexpr uint32_t kNativeNoResultFadeMaxTicks = 24u;
	inline constexpr uint64_t kMatchEndHostStallDetachMs = 1000u;
	inline constexpr uint64_t kMatchEndHostResultEnteredFallbackMs = 1500u;
	inline constexpr uint64_t kMatchEndHostWallClockFallbackMs = 5000u;
	inline constexpr uint32_t kMatchEndTailFlushFrames = 8u;

	// Exact mirror of retail BattleController::NeedsSuddenDeath (0x02FD1934) for MeleeLocalSequenceScene (mode 0/1).
	// Prevents arming MatchRuleSetup+0x18 bit 16 on Sudden Death ties (which would double-trigger 0x02FD29C0).
	inline constexpr bool IsRetailNeedsSuddenDeath(uint32_t rulesA14,
	                                               uint32_t flags18,
	                                               uint32_t inSuddenDeath58,
	                                               bool isTeamBattle,
	                                               uint8_t numWinners,
	                                               uint8_t numWinTeams) noexcept
	{
		// PPC bit 11 (0x00100000): Sudden Death disabled / disallowed
		if ((rulesA14 & 0x00100000u) != 0u)
			return false;
		// PPC bit 10 (0x00200000) && bit 26 (0x00000020): special mode without Sudden Death
		if (((rulesA14 & 0x00200000u) != 0u) && ((rulesA14 & 0x00000020u) != 0u))
			return false;
		// 0x02FD1998: rlwinm r11, flags18, 28, 30, 31 == 1
		if (((flags18 >> 4u) & 0x3u) == 1u)
			return false;
		// 0x02FD1A10: ruleSetup+0x58 != 0 means already in Sudden Death
		if (inSuddenDeath58 != 0u)
			return false;
		return isTeamBattle ? (numWinTeams > 1u) : (numWinners > 1u);
	}

	// Arm retail Smash 4's built-in no-results GAME!/TIME! path (MatchRuleSetup+0x18 bit 16 = 0x8000)
	// ONLY on online matches with autoSkipResults enabled when not aborting, not Salty Runback, and
	// not entering Sudden Death. Offline Local VS / Training stay 100% untouched.
	inline constexpr bool ShouldArmNativeNoResultGameEnd(bool startNetSession,
	                                                     bool autoSkipResults,
	                                                     bool abortingToCss,
	                                                     bool saltyRunback,
	                                                     bool needsSuddenDeath) noexcept
	{
		return startNetSession && autoSkipResults && !abortingToCss && !saltyRunback && !needsSuddenDeath;
	}

	// Keep retail BattleController::State_MatchEndWait (0x02FD7A34) in smooth slow(4) for at least
	// Vanilla Local VS's exact 110 frames (1.83s, matching xscene_result.xtal wait(30) + wait(80)),
	// then fall through to retail BattleHud::getActiveBanner() == -1 so banners are never cut short.
	inline constexpr bool ShouldHoldNativeNoResultWait(bool nativeNoResultArmed,
	                                                   bool abortingToCss,
	                                                   bool saltyRunback,
	                                                   uint32_t bcEndWaitFrames) noexcept
	{
		return nativeNoResultArmed && !abortingToCss && !saltyRunback &&
		       (bcEndWaitFrames < kVanillaGameEndSlowMoFrames);
	}

	// Suppress strictly post-KO desync alerts (desyncFrame > matchEndCandidateSimFrame) AFTER the
	// match outcome at matchEndCandidateSimFrame is already confirmed, protecting asymmetric
	// skip_results=1 vs skip_results=0 pairs without weakening gameplay desync detection on 0..K.
	inline constexpr bool ShouldSuppressPostMatchDesync(bool matchResultCommitted,
	                                                    int32_t matchEndCandidateSimFrame,
	                                                    int32_t desyncFrame) noexcept
	{
		return matchResultCommitted &&
		       matchEndCandidateSimFrame >= 0 &&
		       desyncFrame > matchEndCandidateSimFrame;
	}

	// Suppress strictly post-LRAS desync classification (desyncFrame >= lrasAbortSimFrame)
	// after local LRAS already mutated guest MeleePause RAM via ApplyMeleeAbortFlags,
	// while strictly preserving genuine pre-LRAS desync detection (desyncFrame < lrasAbortSimFrame).
	inline constexpr bool ShouldSuppressPostLrasDesync(bool localLrasAbort,
	                                                   int32_t lrasAbortSimFrame,
	                                                   int32_t desyncFrame) noexcept
	{
		return localLrasAbort &&
		       lrasAbortSimFrame >= 0 &&
		       desyncFrame >= lrasAbortSimFrame;
	}

	// Returns true when the recorded result for the active game is retail Pause -> End Battle
	// / No Contest (MatchResult+0x127D4 == kEndReasonNoContest == 9).
	inline constexpr bool IsNoContestMatchResult(bool resultValid,
	                                             uint32_t activeGameNumber,
	                                             uint32_t resultGameNumber,
	                                             uint8_t endReason) noexcept
	{
		return resultValid &&
		       endReason == kEndReasonNoContest &&
		       (activeGameNumber == 0u || resultGameNumber == activeGameNumber);
	}

	// Clear leaked disable_display_buffer_swap ([0x10423DCC]+0x2048, retail 0x03301314) on onExitResult
	// so video swaps can never stay frozen through scene teardown into CSS.
	inline constexpr bool ShouldClearDisplayBufferSwapDisable(uint32_t disableFlag) noexcept
	{
		return disableFlag != 0u;
	}

	inline constexpr bool ShouldDeferMatchResultLatch(uint8_t endReason,
	                                                  uint8_t numWinners,
	                                                  bool isTeamBattle,
	                                                  bool inMeleeScene,
	                                                  bool resultEntered,
	                                                  bool isExactTie = false,
	                                                  uint8_t numWinTeams = 1u,
	                                                  bool inSuddenDeath = false) noexcept
	{
		if (resultEntered || isExactTie || endReason == kEndReasonNoContest)
			return false;
		if (!inSuddenDeath && endReason == kEndReasonSuddenDeathEvent)
			return true;
		if (inMeleeScene && !inSuddenDeath)
		{
			if (!isTeamBattle && numWinners != 1u)
				return true;
			if (isTeamBattle && numWinTeams > 1u)
				return true;
		}
		return false;
	}

	inline constexpr bool ShouldTreatMatchWinnerValid(uint8_t endReason,
	                                                  uint8_t numWinners,
	                                                  bool isTeamBattle,
	                                                  uint8_t winnerSlot,
	                                                  bool isExactTie = false,
	                                                  uint8_t numWinTeams = 1u) noexcept
	{
		if (isExactTie || endReason == kEndReasonNoContest || winnerSlot >= 8u)
			return false;
		return isTeamBattle ? (numWinners >= 1u && numWinTeams == 1u) : (numWinners == 1u);
	}

	enum class UpdateResultAction : uint8_t
	{
		kHoldForRollbackDetach = 0, // Return early symmetrically (do NOT load xscene_result yet)
		kTriggerDetachAndHold = 1,  // Arm pendingResultsNetDetach and return early THIS frame
		kRunRetailResult = 2,       // Rollback detached: run retail 0x02FBC9F8 ("GAME!"/"TIME!" + slowdown)
		kSkipImmediate = 3,         // Aborting to CSS or Salty Runback: skip immediately
	};

	enum class IsResultFinishedAction : uint8_t
	{
		kReturnFalse = 0, // Hold result scene open (pre-detach barrier or "GAME!"/"TIME!" playing)
		kReturnTrue = 1,  // Finish result scene now (abort, salty runback, or autoSkip/peer-quit after banner)
		kRunOriginal = 2, // Let retail isResultFinished run (autoSkipResults == false, normal connected finish)
	};

	struct MatchEndResultGateState
	{
		bool match_end_candidate_seen = false;
		int32_t match_end_candidate_sim_frame = -1;
		bool match_result_committed = false;
		bool in_sudden_death_at_end = false;
		bool native_no_result_armed = false;
		bool native_fade_started = false;
		bool result_entered = false;
		int32_t result_entered_sim_frame = -1;
		bool detach_requested = false;
		uint32_t pre_result_slot71_wait_ticks = 0u;
		uint32_t pre_detach_wait_ticks = 0u;
		uint32_t post_detach_update_ticks = 0u;
		bool auto_skip_finished = false;
		bool has_result_outcome = false;
		uint8_t end_reason = 0u;
		uint8_t num_winners = 0u;
		bool is_team_battle = false;
		bool peer_disconnected_during_result = false;
		bool host_detach_triggered = false;

		constexpr void reset() noexcept
		{
			match_end_candidate_seen = false;
			match_end_candidate_sim_frame = -1;
			match_result_committed = false;
			in_sudden_death_at_end = false;
			native_no_result_armed = false;
			native_fade_started = false;
			result_entered = false;
			result_entered_sim_frame = -1;
			detach_requested = false;
			pre_result_slot71_wait_ticks = 0u;
			pre_detach_wait_ticks = 0u;
			post_detach_update_ticks = 0u;
			auto_skip_finished = false;
			has_result_outcome = false;
			end_reason = 0u;
			num_winners = 0u;
			is_team_battle = false;
			peer_disconnected_during_result = false;
			host_detach_triggered = false;
		}

		// Cancel unconfirmed speculative match-end / result-entry state during in-frame hooks
		// when current_sim_frame is strictly earlier than the recorded speculative frame.
		constexpr void on_sim_frame_observed(int32_t current_sim_frame) noexcept
		{
			if (match_end_candidate_seen && !match_result_committed &&
			    current_sim_frame >= 0 && current_sim_frame < match_end_candidate_sim_frame)
			{
				match_end_candidate_seen = false;
				match_end_candidate_sim_frame = -1;
				in_sudden_death_at_end = false;
				native_no_result_armed = false;
				pre_result_slot71_wait_ticks = 0u;
			}
			if (result_entered && !detach_requested &&
			    current_sim_frame >= 0 && current_sim_frame < result_entered_sim_frame)
			{
				result_entered = false;
				result_entered_sim_frame = -1;
				pre_detach_wait_ticks = 0u;
				native_fade_started = false;
			}
		}

		// Cancel unconfirmed speculative match-end / result-entry state right BEFORE CoW
		// restores snapshot target_sim_frame. Snapshots are captured BEFORE target_sim_frame
		// runs (saveFrame = prev + 1), so a 1-frame rollback with target_sim_frame == K
		// reverts all guest mutations performed on frame K (<=, NOT <).
		constexpr void on_rollback_restore(int32_t target_sim_frame) noexcept
		{
			if (match_end_candidate_seen && !match_result_committed &&
			    target_sim_frame >= 0 && target_sim_frame <= match_end_candidate_sim_frame)
			{
				match_end_candidate_seen = false;
				match_end_candidate_sim_frame = -1;
				in_sudden_death_at_end = false;
				native_no_result_armed = false;
				pre_result_slot71_wait_ticks = 0u;
			}
			if (result_entered && !detach_requested &&
			    target_sim_frame >= 0 && target_sim_frame <= result_entered_sim_frame)
			{
				result_entered = false;
				result_entered_sim_frame = -1;
				pre_detach_wait_ticks = 0u;
				native_fade_started = false;
			}
		}

		constexpr void on_finalize_winner(int32_t current_sim_frame,
		                                  bool /*is_resimulating*/,
		                                  bool in_sudden_death = false) noexcept
		{
			if (match_result_committed || current_sim_frame < 0)
				return;
			match_end_candidate_seen = true;
			match_end_candidate_sim_frame = current_sim_frame;
			if (in_sudden_death)
				in_sudden_death_at_end = true;
		}

		// Disarm any unconfirmed pre-Sudden-Death match-end candidate when BattleController
		// enters Sudden Death on a tie, so Sudden Death runs cleanly without premature latch
		// attempts or log spam, and arms fresh when Sudden Death itself concludes (#402).
		constexpr void on_sudden_death_entered() noexcept
		{
			if (match_result_committed)
				return;
			match_end_candidate_seen = false;
			match_end_candidate_sim_frame = -1;
			in_sudden_death_at_end = false;
			native_no_result_armed = false;
			pre_result_slot71_wait_ticks = 0u;
		}

		constexpr void on_native_no_result_armed(int32_t current_sim_frame, bool /*is_resimulating*/) noexcept
		{
			native_no_result_armed = true;
			if (!match_end_candidate_seen && !match_result_committed && current_sim_frame >= 0)
			{
				match_end_candidate_seen = true;
				match_end_candidate_sim_frame = current_sim_frame;
			}
		}

		constexpr void mark_native_fade_started() noexcept
		{
			native_fade_started = true;
		}

		constexpr void on_enter_result(int32_t current_sim_frame, bool is_resimulating) noexcept
		{
			if (!is_resimulating && !result_entered)
			{
				result_entered = true;
				result_entered_sim_frame = current_sim_frame;
			}
		}

		constexpr void on_result_outcome_observed(uint8_t observed_end_reason,
		                                          uint8_t observed_num_winners,
		                                          bool observed_is_team_battle) noexcept
		{
			has_result_outcome = true;
			end_reason = observed_end_reason;
			num_winners = observed_num_winners;
			is_team_battle = observed_is_team_battle;
		}

		constexpr bool should_commit_match_result(int32_t confirmed_sim_frame,
		                                          bool is_resimulating,
		                                          bool rollback_active,
		                                          bool force_on_exit = false,
		                                          bool peer_disconnected = false) const noexcept
		{
			if (match_result_committed)
				return false;
			if (is_resimulating)
				return false;
			if (force_on_exit)
				return true;
			if (!match_end_candidate_seen && !result_entered)
				return false;
			if (!rollback_active || peer_disconnected || peer_disconnected_during_result)
				return true;
			if (match_end_candidate_seen && match_end_candidate_sim_frame >= 0)
				return confirmed_sim_frame >= match_end_candidate_sim_frame;
			if (result_entered && result_entered_sim_frame >= 0)
				return confirmed_sim_frame >= result_entered_sim_frame;
			return false;
		}

		constexpr void mark_match_result_committed() noexcept
		{
			match_result_committed = true;
		}

		// Telemetry freeze/pause decision on MeleeScene::onEnterResult after calling
		// on_enter_result() and CommitConfirmedMatchResultIfReadyLocked().
		// - Committed match end -> permanently freeze combat telemetry.
		// - Unconfirmed speculative result entry (!is_resimulating && result_entered && !committed)
		//   -> pause non-destructively so rollback past a speculative KO cleanly resumes tracking.
		enum class TelemetryAction : uint8_t
		{
			kNone = 0,
			kPauseSpeculative = 1,
			kResumeAfterRollback = 2,
			kCommitFreeze = 3,
		};

		constexpr TelemetryAction resolve_on_enter_result_telemetry_action(bool is_resimulating) const noexcept
		{
			if (is_resimulating)
				return TelemetryAction::kNone;
			if (match_result_committed)
				return TelemetryAction::kCommitFreeze;
			if (result_entered)
				return TelemetryAction::kPauseSpeculative;
			return TelemetryAction::kNone;
		}

		// Telemetry resume decision after on_rollback_restore() runs.
		// Never un-freezes an already-committed match result; cleanly resumes combat telemetry
		// when a speculative KO/result entry is canceled by rollback rewind.
		constexpr TelemetryAction resolve_post_rollback_restore_telemetry_action(
			bool had_candidate_before_restore,
			bool had_result_entered_before_restore) const noexcept
		{
			if (match_result_committed)
				return TelemetryAction::kNone;
			const bool canceled_candidate = had_candidate_before_restore && !match_end_candidate_seen;
			const bool canceled_result = had_result_entered_before_restore && !result_entered;
			if (!result_entered && (canceled_result || canceled_candidate))
				return TelemetryAction::kResumeAfterRollback;
			return TelemetryAction::kNone;
		}

		static constexpr bool is_auto_skip_ready(uint32_t post_detach_ticks,
		                                         bool wipe_still_pending,
		                                         bool wipe_started_flag,
		                                         bool script_loaded) noexcept
		{
			if (post_detach_ticks >= kMaxPostDetachAutoSkipTicks)
				return true;
			if (post_detach_ticks < kMinPostDetachResultTicks)
				return false;
			if (wipe_started_flag)
				return true;
			if (script_loaded && !wipe_still_pending)
				return true;
			return false;
		}

		constexpr bool should_force_finish_after_banner(bool auto_skip_results,
		                                                bool peer_disconnected) const noexcept
		{
			if (auto_skip_results || peer_disconnected || peer_disconnected_during_result ||
			    (host_detach_triggered && !match_result_committed))
				return true;
			if (end_reason == kEndReasonNoContest)
				return true;
			if (has_result_outcome && !is_team_battle && num_winners != 1u)
				return true;
			return false;
		}

		// Host-side non-stalling match-end detach gate evaluated on OnFrameBoundary().
		// Guarantees bounded rollback detach after MatchResult latches even if any subset of
		// 2P/3P/4P peers detached early (or mixed 0.3.10 peer exited / packet loss occurred)
		// and PPC guest HookUpdateResult() never ticks again.
		constexpr bool should_host_force_detach(bool rollback_active,
		                                        bool start_net_session,
		                                        bool aborting_to_css,
		                                        bool salty_runback,
		                                        bool match_result_latched,
		                                        bool peer_disconnected,
		                                        uint64_t stall_ms,
		                                        uint64_t elapsed_since_match_result_ms) noexcept
		{
			if (!rollback_active || !start_net_session || aborting_to_css || salty_runback || !match_result_latched)
				return false;
			if (detach_requested)
				return true;
			if (peer_disconnected || stall_ms >= kMatchEndHostStallDetachMs)
			{
				peer_disconnected_during_result = true;
				detach_requested = true;
				host_detach_triggered = true;
				return true;
			}
			const bool entered_timeout = result_entered &&
				(elapsed_since_match_result_ms >= kMatchEndHostResultEnteredFallbackMs);
			const bool wall_timeout =
				(elapsed_since_match_result_ms >= kMatchEndHostWallClockFallbackMs);
			if (entered_timeout || wall_timeout)
			{
				detach_requested = true;
				host_detach_triggered = true;
				return true;
			}
			return false;
		}

		// Evaluated inside BattleController::State_MatchEndBanner (0x02FD77EC, Slot 0x71).
		// - On the native no-results path (native_no_result_armed == true): returns kRunRetailResult
		//   immediately so 0x02FD29C0 ("GAME!"/"TIME!" + announcer + slow(4)) fires on Frame 1 with 0ms stall!
		// - On the Victory Results path (autoSkipResults == false, !native_no_result_armed): holds
		//   Slot 0x71 with slow(4) STILL ACTIVE until rollback detaches (eliminating the 1x full-speed
		//   HUD-less stall that previously occurred when 0x02FF8898(1) cleared slow(4) before HookUpdateResult).
		constexpr UpdateResultAction on_match_end_banner_state(bool rollback_active,
		                                                       bool is_resimulating,
		                                                       bool start_net_session,
		                                                       bool aborting_to_css,
		                                                       bool salty_runback,
		                                                       bool needs_sudden_death,
		                                                       int32_t current_sim_frame,
		                                                       int32_t confirmed_sim_frame,
		                                                       bool peer_disconnected = false) noexcept
		{
			if (peer_disconnected)
				peer_disconnected_during_result = true;
			if (native_no_result_armed || aborting_to_css || salty_runback || needs_sudden_death ||
			    !rollback_active || !start_net_session)
			{
				return UpdateResultAction::kRunRetailResult;
			}
			if (detach_requested)
				return UpdateResultAction::kTriggerDetachAndHold;
			if (!is_resimulating && !match_end_candidate_seen)
			{
				match_end_candidate_seen = true;
				match_end_candidate_sim_frame = current_sim_frame;
			}
			if (!is_resimulating && pre_result_slot71_wait_ticks < static_cast<uint32_t>(kMaxResultDetachWaitFrames))
				++pre_result_slot71_wait_ticks;
			const int32_t anchor = match_end_candidate_seen ? match_end_candidate_sim_frame : current_sim_frame;
			const bool peer_acked = (confirmed_sim_frame >= anchor + kResultDetachPeerAckBufferFrames);
			const bool sim_ceiling_hit = (current_sim_frame >= anchor + kMaxResultDetachWaitFrames);
			const bool tick_ceiling_hit = (pre_result_slot71_wait_ticks >= static_cast<uint32_t>(kMaxResultDetachWaitFrames));
			const bool peer_gone_or_no_contest =
				peer_disconnected_during_result || (end_reason == kEndReasonNoContest);
			if (!is_resimulating && (peer_acked || sim_ceiling_hit || tick_ceiling_hit || peer_gone_or_no_contest))
			{
				detach_requested = true;
				return UpdateResultAction::kTriggerDetachAndHold;
			}
			return UpdateResultAction::kHoldForRollbackDetach;
		}

		constexpr UpdateResultAction on_update_result(bool rollback_active,
		                                              bool is_resimulating,
		                                              bool start_net_session,
		                                              bool aborting_to_css,
		                                              bool salty_runback,
		                                              int32_t current_sim_frame,
		                                              int32_t confirmed_sim_frame,
		                                              bool auto_skip_results,
		                                              bool wipe_still_pending,
		                                              bool wipe_started_flag,
		                                              bool script_loaded,
		                                              bool peer_disconnected = false,
		                                              bool native_fade_complete = true) noexcept
		{
			if (peer_disconnected)
				peer_disconnected_during_result = true;

			if (aborting_to_css || salty_runback)
			{
				auto_skip_finished = true;
				return UpdateResultAction::kSkipImmediate;
			}

			if (rollback_active && start_net_session)
			{
				if (!is_resimulating && !result_entered)
				{
					result_entered = true;
					result_entered_sim_frame = current_sim_frame;
				}
				if (detach_requested)
					return UpdateResultAction::kTriggerDetachAndHold;
				if (!is_resimulating && pre_detach_wait_ticks < static_cast<uint32_t>(kMaxResultDetachWaitFrames))
					++pre_detach_wait_ticks;
				// When native Slot 0x71 GAME! already played (~110f past KO), anchor on the KO frame
				// so confirmed_sim_frame >= anchor + 8 is already satisfied and detach completes in 0ms!
				const int32_t anchor =
					(native_no_result_armed && match_end_candidate_seen && match_end_candidate_sim_frame >= 0)
						? match_end_candidate_sim_frame
						: (result_entered ? result_entered_sim_frame : current_sim_frame);
				const bool peer_acked = (confirmed_sim_frame >= anchor + kResultDetachPeerAckBufferFrames);
				const bool sim_ceiling_hit = (current_sim_frame >= anchor + kMaxResultDetachWaitFrames);
				const bool tick_ceiling_hit = (pre_detach_wait_ticks >= static_cast<uint32_t>(kMaxResultDetachWaitFrames));
				const bool peer_gone_or_no_contest =
					peer_disconnected_during_result || (end_reason == kEndReasonNoContest);
				if (!is_resimulating && (peer_acked || sim_ceiling_hit || tick_ceiling_hit || peer_gone_or_no_contest))
				{
					detach_requested = true;
					return UpdateResultAction::kTriggerDetachAndHold;
				}
				return UpdateResultAction::kHoldForRollbackDetach;
			}

			if (!is_resimulating && post_detach_update_ticks < kMaxPostDetachAutoSkipTicks)
				++post_detach_update_ticks;
			if (native_no_result_armed)
			{
				if (native_fade_complete || post_detach_update_ticks >= kNativeNoResultFadeMaxTicks)
					auto_skip_finished = true;
				return UpdateResultAction::kRunRetailResult;
			}
			if (should_force_finish_after_banner(auto_skip_results, peer_disconnected) &&
			    is_auto_skip_ready(post_detach_update_ticks, wipe_still_pending, wipe_started_flag, script_loaded))
			{
				auto_skip_finished = true;
			}
			return UpdateResultAction::kRunRetailResult;
		}

		constexpr IsResultFinishedAction on_is_result_finished(bool rollback_active,
		                                                       bool start_net_session,
		                                                       bool aborting_to_css,
		                                                       bool salty_runback,
		                                                       bool auto_skip_results,
		                                                       bool wipe_still_pending,
		                                                       bool wipe_started_flag,
		                                                       bool script_loaded,
		                                                       bool peer_disconnected = false,
		                                                       bool native_fade_complete = true) const noexcept
		{
			if (aborting_to_css || salty_runback)
				return IsResultFinishedAction::kReturnTrue;
			if (rollback_active && start_net_session)
				return IsResultFinishedAction::kReturnFalse;
			if (native_no_result_armed)
			{
				if (auto_skip_finished || native_fade_complete ||
				    post_detach_update_ticks >= kNativeNoResultFadeMaxTicks)
				{
					return IsResultFinishedAction::kReturnTrue;
				}
				return IsResultFinishedAction::kReturnFalse;
			}
			if (!should_force_finish_after_banner(auto_skip_results, peer_disconnected))
				return IsResultFinishedAction::kRunOriginal;
			if (auto_skip_finished ||
			    is_auto_skip_ready(post_detach_update_ticks, wipe_still_pending, wipe_started_flag, script_loaded))
			{
				return IsResultFinishedAction::kReturnTrue;
			}
			return IsResultFinishedAction::kReturnFalse;
		}
	};

	// Legacy helper retained for backward-compatible unit tests; live MeleeScene::updateResult
	// and isResultFinished are governed by MatchEndResultGateState (zero wall-clock gating).
	inline constexpr uint32_t kMinGameEndSlowMoMs = 2400u;
	inline constexpr uint32_t kMinGameEndWaitTicks = 135u;
	inline constexpr uint32_t kMaxGameEndWaitTicks = 180u;

	inline bool ShouldCompleteAutoSkipResults(bool abortingToCss,
	                                          uint64_t elapsedSinceMatchResultMs,
	                                          uint32_t resultUpdateTicks,
	                                          bool resultWipeStillPending) noexcept
	{
		if (abortingToCss)
			return true;
		if (resultUpdateTicks >= kMaxGameEndWaitTicks)
			return true;
		if (elapsedSinceMatchResultMs < kMinGameEndSlowMoMs && resultUpdateTicks < kMinGameEndWaitTicks)
			return false;
		if (resultWipeStillPending && elapsedSinceMatchResultMs < kMinGameEndSlowMoMs)
			return false;
		return true;
	}

	// Slippi / Brawl Online style persistent opponent pairing after Unranked & Direct 1v1 matches.
	// Players remain connected on CSS between games until either player Holds Z (48f) to disconnect
	// or Holds B to leave CSS (or peer drops).
	inline constexpr int kHoldZDisconnectFrames = 48;

	inline bool ShouldStayPairedAfterMatch(bool rankedMode,
	                                       bool inRoomMode,
	                                       BrawlOnlineCore::SearchMode mode,
	                                       bool hasActiveHandover,
	                                       bool peerDisconnected,
	                                       bool desyncAborted) noexcept
	{
		if (rankedMode || inRoomMode || !hasActiveHandover || peerDisconnected || desyncAborted)
			return false;
		return mode == BrawlOnlineCore::SearchMode::Unranked ||
		       mode == BrawlOnlineCore::SearchMode::Direct;
	}

	// Authoritative gate for posting completed public casual games (Unranked 1v1 and 2v2 Doubles)
	// to POST /v1/ranked/report-game for hidden matchmaking MMR.
	// Strictly excludes Ranked (owned by RankedOnGameResult), Rooms, Direct, Offline/Training,
	// Replays, Spectate, and No-Contest / invalid-winner endings.
	inline constexpr bool ShouldReportPublicCasualGameResult(
		bool startNetSession,
		bool rankedMode,
		bool inRoomMode,
		bool mockRoomActive,
		bool hasActiveHandover,
		BrawlOnlineCore::SearchMode mode,
		bool validWinner,
		uint8_t endReason,
		bool replayPlaybackActive,
		bool spectatePlaybackActive) noexcept
	{
		if (!startNetSession || rankedMode || inRoomMode || mockRoomActive ||
		    !hasActiveHandover || !validWinner ||
		    replayPlaybackActive || spectatePlaybackActive ||
		    endReason == kEndReasonNoContest)
		{
			return false;
		}
		return mode == BrawlOnlineCore::SearchMode::Unranked ||
		       mode == BrawlOnlineCore::SearchMode::Twos;
	}

	// Authoritative Return-to-CSS handover preservation helper shared across 1c-bis (Results net detach)
	// and step 5 (g_pendingReturnToCss disengage). When 1c-bis already transitioned StayAfterGameEnd ->
	// PendingCssEntry (or pendingBo3NextGame -> pendingReenterStageSelectAfterCss) on the same or
	// preceding frame, step 5 MUST preserve that state instead of clearing the handover!
	inline constexpr void ResolveReturnToCssPreservation(
		bool pendingBo3NextGame,
		bool pendingReenterStageSelectAfterCss,
		bool abortingNow,
		bool desyncDetectedInGame,
		bool stayAfterGameEnd,
		bool pendingCssEntry,
		bool shouldStayPairedOnAbort,
		bool& outBo3NextGame,
		bool& outStayPairedNext) noexcept
	{
		outBo3NextGame = (pendingBo3NextGame || pendingReenterStageSelectAfterCss) &&
		                 (!abortingNow || desyncDetectedInGame);
		outStayPairedNext = !outBo3NextGame &&
		                    (stayAfterGameEnd || pendingCssEntry ||
		                     (abortingNow && shouldStayPairedOnAbort));
	}

	struct HoldZDisconnectTracker
	{
		int holdFrames = 0;

		void Reset() noexcept { holdFrames = 0; }

		bool Tick(bool zHeld, bool pairedActive) noexcept
		{
			if (!pairedActive || !zHeld)
			{
				holdFrames = 0;
				return false;
			}
			if (++holdFrames >= kHoldZDisconnectFrames)
			{
				holdFrames = 0;
				return true;
			}
			return false;
		}

		float Progress() const noexcept
		{
			if (holdFrames <= 0)
				return 0.0f;
			const float p = static_cast<float>(holdFrames) / static_cast<float>(kHoldZDisconnectFrames);
			return (p > 1.0f) ? 1.0f : p;
		}
	};

	inline void ComputeRematchStageAndSeed(
		uint64_t baseSeed,
		uint32_t rematchIndex,
		const std::vector<uint16_t>& stages,
		uint8_t prevStageId,
		uint8_t& outStageId,
		uint64_t& outSeed,
		const std::vector<std::vector<uint8_t>>& linkedStages = {}) noexcept
	{
		uint64_t s = baseSeed ^ (static_cast<uint64_t>(rematchIndex) * 0x9E3779B97F4A7C15ULL);
		s ^= (s >> 30);
		s *= 0xBF58476D1CE4E5B9ULL;
		s ^= (s >> 27);
		s *= 0x94D049BB133111EBULL;
		s ^= (s >> 31);
		outSeed = (s != 0u) ? s : 0x534D345355533330ULL;

		static constexpr uint8_t kDefaultStages[5] = { 1u, 2u, 20u, 29u, 30u };
		std::vector<uint8_t> pool;
		if (!stages.empty())
		{
			pool.reserve(stages.size());
			for (uint16_t st : stages)
			{
				if (st > 0u && st < 0xFFu)
					pool.push_back(static_cast<uint8_t>(st));
			}
		}
		if (pool.empty())
			pool.assign(std::begin(kDefaultStages), std::end(kDefaultStages));

		// Draw from the two-level family + variant shuffle bag keyed on (baseSeed, rematchIndex)
		// so Unranked G1 (index 0) and rematches G2..GN (index 1..N-1) cycle every legal family
		// and linked variant evenly with zero back-to-back same-family repeats. If a caller
		// passed a prevStageId outside the bag sequence whose family matches this slot, fall back
		// to deterministic prev-family avoidance so no same-family transition ever occurs.
		uint8_t picked = smash4_online::draw_weighted_stage_from_bag_index(
			baseSeed, rematchIndex, pool, linkedStages);
		if (prevStageId != smash4_online::kNoStageId)
		{
			const auto buckets = smash4_online::build_stage_family_buckets(pool, linkedStages);
			if (buckets.size() > 1u)
			{
				const size_t prevFam = smash4_online::find_stage_family_index(buckets, prevStageId);
				const size_t pickedFam = smash4_online::find_stage_family_index(buckets, picked);
				if (prevFam != smash4_online::kNoStageFamily && pickedFam == prevFam)
				{
					picked = smash4_online::draw_weighted_stage_deterministic(
						baseSeed, rematchIndex, pool, linkedStages, prevStageId);
				}
			}
		}
		outStageId = picked;
	}

	inline constexpr uint64_t kAbortReturnFallbackDeadlineFrames = 180u;

	inline bool ShouldArmAbortReturnFallback(MatchLifecyclePhase phase,
	                                         bool inMeleeScene,
	                                         bool abortingToCss) noexcept
	{
		return abortingToCss && (phase == MatchLifecyclePhase::ReturningToCss || inMeleeScene);
	}

	// USA v304 MenuCommonMgr (*[0x102F900C]) restoration policy:
	// SystemIngameCallScene::OnEnter (0x0224A960) switches MenuCommonMgr to minimalMode=1
	// (destroying MenuBackgroundController); SystemIngameCallScene::OnExit (0x0224A9D8)
	// calls MenuCommonMgr::SwitchMode(mgr, 0) (0x0309BC84) to recreate it before menus.
	// If a forced SceneReplace bypasses SystemIngameCallScene::OnExit, MenuCommonMgr stays
	// at (state=2, minimalMode=1), causing MenuButtonSequenceScene (0x0299C0D8) to crash
	// reading NULL+0x20 when opening menus.
	enum class MenuCommonRestoreAction : uint8_t
	{
		None = 0,
		SwitchToFullMode = 1, // MenuCommonMgr::SwitchMode(mgr, 0) at 0x0309BC84
		LoadSyncFullMode = 2, // MenuCommonMgr::LoadSync(mgr, 0) at 0x0309BFAC
	};

	inline constexpr MenuCommonRestoreAction ResolveMenuCommonRestoreAction(
		uint32_t state,
		uint8_t minimalMode) noexcept
	{
		if (state == 2u)
			return (minimalMode != 0u) ? MenuCommonRestoreAction::SwitchToFullMode
			                           : MenuCommonRestoreAction::None;
		return MenuCommonRestoreAction::LoadSyncFullMode;
	}

	// MeleePause (USA v304) quit pipeline state functions:
	// State_LrasDone (0x02FC6300) -> State_CheckLRAS (0x02FC6374) ->
	// State_BeginQuit (0x02FC647C) -> State_QuitEnd (0x02FC6570).
	inline constexpr bool IsMeleePauseInQuitPipeline(uint32_t stateFn) noexcept
	{
		return stateFn == 0x02FC6300u || stateFn == 0x02FC6374u ||
		       stateFn == 0x02FC647Cu || stateFn == 0x02FC6570u;
	}

	// Clear PauseMgr mask (0x10496A48) ONLY before entering MeleePause's quit pipeline.
	// Once inside State_CheckLRAS (0x02FC6374), BattleFreeze::Set(1, 2) intentionally
	// sets bit 2 on 0x10496A48 to freeze battle tasks during teardown.
	inline constexpr bool ShouldClearGlobalPauseMaskOnAbort(uint32_t curStateFn) noexcept
	{
		return !IsMeleePauseInQuitPipeline(curStateFn);
	}

	// USA v304 BattleHud (*[0x1033BCB4]) -> PauseMenu (+0x77C) state machine (+0xD0/+0xD8):
	// PauseMenu::Update (0x02677820) returns immediately only in state 17 (Inactive).
	// PauseMenu::Close (0x02679864) writes nextState = 17 and hides pause_mc; checking
	// nextState == 17 prevents duplicate same-frame BattleHud::ClosePause calls.
	inline constexpr bool ShouldCloseActiveBattlePauseMenu(
		uint32_t pauseMenuCurState,
		uint32_t pauseMenuNextState) noexcept
	{
		constexpr uint32_t kInactive = 17u;
		constexpr uint32_t kNoPending = 0xFFFFFFFFu;
		if (pauseMenuNextState == kInactive)
			return false;
		if (pauseMenuCurState != kInactive)
			return true;
		return pauseMenuNextState != kNoPending;
	}

	// USA v304 global PopupManager (*[0x102F7070]) persists across MeleeScene -> CSS.
	// Retail MeleeScene::onExitBattle (0x02FBA478) never closes PopupManager; when a match
	// aborts after native PauseMenu opens "End the battle?" (MmenPopup_226), ForceClose
	// (0x02882250, +0xAF1 = 1) dismisses any opening/interactive popup (states 1..3) silently
	// without touching already-closing popups (states 4..6) or host-owned CSS/menu popups.
	inline constexpr bool ShouldForceCloseStuckBattlePopup(
		uint32_t popupState,
		uint8_t requestCloseHard,
		bool hostNativePopupOpen) noexcept
	{
		if (hostNativePopupOpen)
			return false;
		return popupState >= 1u && popupState <= 3u && requestCloseHard == 0u;
	}

	// Clear the in-match "Hold L+R+A+START to quit" toast whenever leaving active gameplay.
	inline constexpr bool ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase next) noexcept
	{
		return next == MatchLifecyclePhase::ReturningToCss ||
		       next == MatchLifecyclePhase::ViewingResults ||
		       next == MatchLifecyclePhase::CssInteractive ||
		       next == MatchLifecyclePhase::MatchEndedPendingExit ||
		       next == MatchLifecyclePhase::Disabled;
	}

	// Bounded ViewingResults exit ceilings so neither Bo3 sets nor AFK Free-Play rooms can stall forever.
	inline constexpr bool ShouldAutoExitViewingResults(bool isBo3Next, uint32_t viewingFrames) noexcept
	{
		const uint32_t maxFrames = isBo3Next ? smash4_online::kViewingResultsBo3MaxFrames
		                                     : smash4_online::kViewingResultsFreePlayMaxFrames;
		return viewingFrames >= maxFrames;
	}

	// Returns remaining seconds (>0) for the whisper-quiet Bo3 next-game cue on ResultScene
	// once <= 10s remain, or 0 when hidden (Free-Play or early in Bo3).
	inline constexpr int ComputeViewingResultsCountdownSeconds(bool isBo3Next, uint32_t viewingFrames) noexcept
	{
		if (!isBo3Next || viewingFrames >= smash4_online::kViewingResultsBo3MaxFrames)
			return 0;
		const uint32_t remFrames = smash4_online::kViewingResultsBo3MaxFrames - viewingFrames;
		if (remFrames > smash4_online::kViewingResultsBo3CountdownShowFrames)
			return 0;
		return static_cast<int>((remFrames + 59u) / 60u);
	}

	// Retail MeleeViewResultScene (USA v304) coupled slot invariant:
	//   setupResultData (0x02180C54) sets this->0x150 = isReplay(ruleSetup) and, for each slot,
	//   slot->0x344 = (isHuman && !this->0x150) ? padSlot : -1.
	//   initControllers (0x02181DCC) then calls isPerPlayerReadyMode (0x02181D68):
	//     - If != 0: allocates slot->0x340 for every slot with slot->0x344 != -1.
	//     - If == 0: populates all 26 all-port pollers in this->0x300 and leaves slot->0x340 == NULL.
	//   Two unguarded retail dereferences rely solely on (slot->0x344 != -1 ==> slot->0x340 != NULL):
	//     1. updateStatsScroll (0x02188690): 0x021886E4 checks slot->0x344 != -1, then 0x0218870C reads *(slot->0x340).
	//     2. 0x021879E4: 0x02187A38 checks slot->0x344 != -1, then 0x02187A48 reads *(slot->0x340).
	// Setting this->0x150 = 1 and clearing slot[i]->0x344 = -1 (and slot[i]->0x340 = 0) at
	// initControllers (0x02181DCC) entry enforces the exact retail single-viewer invariant across
	// 0x02181D68, 0x02186DD8 (canSaveReplay), 0x02181FA4, 0x02183D14, 0x02187A38, and 0x021886E4.
	struct ResultSceneSingleViewerInitOutcome
	{
		bool applied = false;
		uint32_t clearedSlots = 0u;
	};

	inline constexpr bool ShouldApplyResultSceneSingleViewerInit(MatchLifecyclePhase phase) noexcept
	{
		return phase == MatchLifecyclePhase::ViewingResults;
	}

	inline constexpr bool ShouldOverrideResultIsPerPlayerReadyMode(
		MatchLifecyclePhase phase,
		bool hasInitControllersHook,
		bool singleViewerAppliedForScene) noexcept
	{
		return phase == MatchLifecyclePhase::ViewingResults &&
		       hasInitControllersHook &&
		       singleViewerAppliedForScene;
	}

	struct ResultSceneSlotControllerPair
	{
		uint32_t ctrlPtr = 0u;
		uint32_t padId = 0xFFFFFFFFu;
	};

	inline constexpr bool VerifyResultSceneSlotControllerInvariant(
		bool isPerPlayerReadyMode,
		const ResultSceneSlotControllerPair* slots,
		uint32_t slotCount) noexcept
	{
		if (slotCount == 0u)
			return true;
		if (!slots)
			return false;
		const uint32_t n = (slotCount > Addresses::kResultSceneMaxSlots)
			? Addresses::kResultSceneMaxSlots
			: slotCount;
		for (uint32_t i = 0u; i < n; ++i)
		{
			// Retail 0x021886E4..0x0218870C and 0x02187A38..0x02187A48 unconditionally
			// dereference *(uint32_t*)slot.ctrlPtr whenever slot.padId != -1.
			if (!isPerPlayerReadyMode &&
			    slots[i].padId != Addresses::kResultSceneNoPadId &&
			    slots[i].ctrlPtr == 0u)
			{
				return false;
			}
		}
		return true;
	}

	template <typename IsAccessibleFn, typename ReadBE32Fn, typename WriteU8Fn, typename WriteBE32Fn>
	inline ResultSceneSingleViewerInitOutcome ApplyResultSceneSingleViewerInit(
		MatchLifecyclePhase phase,
		uint32_t sceneVa,
		IsAccessibleFn&& isAccessible,
		ReadBE32Fn&& readBE32,
		WriteU8Fn&& writeU8,
		WriteBE32Fn&& writeBE32) noexcept
	{
		ResultSceneSingleViewerInitOutcome out{};
		if (!ShouldApplyResultSceneSingleViewerInit(phase))
			return out;
		if (sceneVa < 0x10000000u ||
		    sceneVa > (UINT32_MAX - Addresses::kResultSceneMinAccessibleBytes) ||
		    !isAccessible(sceneVa, Addresses::kResultSceneMinAccessibleBytes))
		{
			return out;
		}
		const uint32_t slotsBase = readBE32(sceneVa + Addresses::kResultSceneSlotsPtrOff);
		const uint32_t rawSlotCount = readBE32(sceneVa + Addresses::kResultSceneSlotCountOff);
		const uint32_t slotCount = (rawSlotCount > Addresses::kResultSceneMaxSlots)
			? Addresses::kResultSceneMaxSlots
			: rawSlotCount;
		if (slotCount > 0u)
		{
			const uint32_t totalSlotBytes = slotCount * Addresses::kResultSceneSlotStride;
			if (slotsBase < 0x10000000u ||
			    slotsBase > (UINT32_MAX - totalSlotBytes) ||
			    !isAccessible(slotsBase, totalSlotBytes))
			{
				// Fail closed: never set this->0x150 = 1 if slot->0x344 cannot be cleared to -1.
				return out;
			}
		}
		writeU8(sceneVa + Addresses::kResultSceneIsSingleViewerOff, 1u);
		for (uint32_t i = 0u; i < slotCount; ++i)
		{
			const uint32_t slotVa = slotsBase + i * Addresses::kResultSceneSlotStride;
			writeBE32(slotVa + Addresses::kResultSceneSlotCtrlPtrOff, 0u);
			writeBE32(slotVa + Addresses::kResultSceneSlotPadIdOff, Addresses::kResultSceneNoPadId);
		}
		out.applied = true;
		out.clearedSlots = slotCount;
		return out;
	}

	// Scope post-SceneReplace PopupManager battle cleanup strictly to transitions leaving MeleeScene
	// so non-battle SceneReplace (from MenuButtonSequenceScene or CSS) never clobbers retail popups.
	inline constexpr bool ShouldCleanupBattlePopupOnSceneReplace(
		std::string_view curScene,
		bool targetIsCssOrMenu) noexcept
	{
		return targetIsCssOrMenu && curScene == "MeleeScene";
	}

	// BattleHud::ClosePause (0x028FB6B0) null-checks *(battleHud + 0x77C) but unconditionally
	// dispatches via r12 = *(battleHud + 0x98); r0 = *(r12 + 0x84); bctrl (0x028FB6FC).
	inline constexpr bool IsBattleHudClosePauseVtableValid(
		uint32_t vtablePtr,
		bool vfnSlotAccessible,
		uint32_t vfnAddr,
		bool vfnTargetAccessible) noexcept
	{
		return vtablePtr >= 0x10000000u &&
		       vfnSlotAccessible &&
		       vfnAddr >= 0x02000000u &&
		       (vfnAddr & 3u) == 0u &&
		       vfnTargetAccessible;
	}

	struct BattleAbortUiCleanupPlan
	{
		bool closeBattleHudPause = false;
		bool forceClosePopupMgr = false;
	};

	inline constexpr BattleAbortUiCleanupPlan ResolveBattleAbortUiCleanup(
		bool isResimulating,
		bool inActiveBattleScene,
		bool hasBattleHudClosePause,
		bool battleHudLive,
		uint32_t pauseMenuCurState,
		uint32_t pauseMenuNextState,
		bool hasPopupManagerForceClose,
		bool popupMgrLive,
		uint32_t popupState,
		uint8_t requestCloseHard,
		bool hostNativePopupOpen) noexcept
	{
		BattleAbortUiCleanupPlan plan{};
		if (isResimulating)
			return plan;
		if (inActiveBattleScene && hasBattleHudClosePause && battleHudLive)
			plan.closeBattleHudPause = ShouldCloseActiveBattlePauseMenu(pauseMenuCurState, pauseMenuNextState);
		if (hasPopupManagerForceClose && popupMgrLive)
			plan.forceClosePopupMgr = ShouldForceCloseStuckBattlePopup(popupState, requestCloseHard, hostNativePopupOpen);
		return plan;
	}

	// INVARIANT-TIMING(retail MeleeScene State_IntroWait -> State_Battle lasts ~206 frames
	// from Frame 0 across READY/3-2-1-GO; cap at 270 frames = 4.5s so stalled mod intros still abort).
	inline constexpr uint32_t kMaxIntroAbortDeferFrames = 270u;

	inline constexpr bool ShouldDeferMeleeAbortDuringIntro(
		bool inIntroWait,
		uint32_t introDeferFrames) noexcept
	{
		return inIntroWait && introDeferFrames < kMaxIntroAbortDeferFrames;
	}

	// Unified MeleeScene::State_IntroWait (0x02FB11F4) -> State_Battle (0x02FB1304) abort gate.
	// State_IntroWait does not poll MeleePause::getQuitCode; freezing BattleFreeze during
	// State_IntroWait stalls fighter entrance completion and deadlocks native exit.
	struct MeleeIntroAbortGate
	{
		std::atomic<bool> inIntroWait{ false };
		std::atomic<uint32_t> deferFrames{ 0u };
		std::atomic<bool> loggedDefer{ false };

		void Reset() noexcept
		{
			inIntroWait.store(false, std::memory_order_release);
			deferFrames.store(0u, std::memory_order_release);
			loggedDefer.store(false, std::memory_order_release);
		}

		void OnIntroWaitTick() noexcept
		{
			inIntroWait.store(true, std::memory_order_release);
		}

		bool OnBattleEntered(uint32_t& outDeferredFrames) noexcept
		{
			const bool wasIntro = inIntroWait.exchange(false, std::memory_order_acq_rel);
			outDeferredFrames = deferFrames.exchange(0u, std::memory_order_acq_rel);
			loggedDefer.store(false, std::memory_order_release);
			return wasIntro;
		}

		bool IsDeferring() const noexcept
		{
			return ShouldDeferMeleeAbortDuringIntro(
				inIntroWait.load(std::memory_order_acquire),
				deferFrames.load(std::memory_order_acquire));
		}

		bool StepPendingAbortHostTick(bool& outFirstLog) noexcept
		{
			outFirstLog = false;
			if (!inIntroWait.load(std::memory_order_acquire))
				return false;
			const uint32_t cur = deferFrames.fetch_add(1u, std::memory_order_acq_rel);
			if (cur < kMaxIntroAbortDeferFrames)
			{
				bool expected = false;
				if (loggedDefer.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
					outFirstLog = true;
				return true;
			}
			return false;
		}
	};

	// Pre-match connect failure abort action selector (#261/#259):
	// When PreMatchConnectState::Failed happens before Frame-0 rollback ever engages while
	// MeleeScene::State_IntroWait is still active, MeleePause abort flags would either be
	// deferred (~1s of offline match play) or deadlock BattleFreeze. Replacing directly back
	// to MeleeLocalSequenceScene exits cleanly on the next main-loop seam with 0 offline frames.
	enum class PreMatchFailAbortAction : uint8_t
	{
		ApplyPauseAbortFlags = 0,
		DirectSceneReplaceToCss = 1,
	};

	inline constexpr PreMatchFailAbortAction ResolvePreMatchConnectFailAbortAction(
		bool inIntroWait,
		bool hasBattleCtrl) noexcept
	{
		if (inIntroWait || !hasBattleCtrl)
			return PreMatchFailAbortAction::DirectSceneReplaceToCss;
		return PreMatchFailAbortAction::ApplyPauseAbortFlags;
	}

	// S4PG Ranked high-ping check threshold negotiation (#235):
	// Packs the local ping-check threshold into unused upper bits of PingProbePacket::seq
	// during S4PG kind=2 summary exchange (legacy 0.3.20 clients mask rx.seq & 0xFFu).
	inline constexpr uint32_t kS4pgSeqAckMask = 0x000000FFu;
	inline constexpr uint32_t kS4pgSeqFlagHasThreshold = 0x00000100u;
	inline constexpr uint32_t kS4pgSeqThresholdShift = 16u;

	inline constexpr uint32_t PackS4pgSummarySeq(uint8_t ackMask, uint32_t localThresholdMs) noexcept
	{
		const uint32_t clamped = (localThresholdMs > 0xFFFFu) ? 0xFFFFu : localThresholdMs;
		return static_cast<uint32_t>(ackMask) |
		       kS4pgSeqFlagHasThreshold |
		       (clamped << kS4pgSeqThresholdShift);
	}

	inline constexpr void UnpackS4pgSummarySeq(uint32_t seq,
	                                           uint8_t& outAckMask,
	                                           bool& outHasThreshold,
	                                           uint32_t& outThresholdMs) noexcept
	{
		outAckMask = static_cast<uint8_t>(seq & kS4pgSeqAckMask);
		outHasThreshold = (seq & kS4pgSeqFlagHasThreshold) != 0u;
		outThresholdMs = outHasThreshold ? ((seq >> kS4pgSeqThresholdShift) & 0xFFFFu) : 0u;
	}

	struct RankedPingNegotiationResult
	{
		bool enterPingCheck = false;
		bool promptLocalUser = false;
		bool autoAcceptForPeer = false;
		uint32_t effectiveThresholdMs = 0u;
	};

	inline constexpr RankedPingNegotiationResult EvaluateRankedPingCheckNegotiation(
		uint32_t agreedRttMs,
		uint32_t myThresholdMs,
		bool peerHasThreshold,
		uint32_t peerThresholdMs) noexcept
	{
		RankedPingNegotiationResult res{};
		const bool myActive = (myThresholdMs > 0u);
		const bool peerActive = (peerHasThreshold && peerThresholdMs > 0u);
		if (myActive && peerActive)
			res.effectiveThresholdMs = (myThresholdMs < peerThresholdMs) ? myThresholdMs : peerThresholdMs;
		else if (myActive)
			res.effectiveThresholdMs = myThresholdMs;
		else if (peerActive)
			res.effectiveThresholdMs = peerThresholdMs;
		else
			res.effectiveThresholdMs = 0u;

		const bool localExceeded = myActive && (agreedRttMs >= myThresholdMs);
		const bool peerExceeded = peerActive && (agreedRttMs >= peerThresholdMs);
		if (localExceeded)
		{
			res.enterPingCheck = true;
			res.promptLocalUser = true;
			res.autoAcceptForPeer = false;
		}
		else if (peerExceeded)
		{
			// Peer's threshold is lower than ours: stay on S4PG and auto-accept immediately
			// so the peer never stalls waiting 20s on a closed S4PG socket.
			res.enterPingCheck = true;
			res.promptLocalUser = false;
			res.autoAcceptForPeer = true;
		}
		return res;
	}

	// Host display / swapchain transition stall tracker (#214, e.g. F11 fullscreen toggle on SSS).
	// Lock-free header-only singleton so CemuWxGui (MainWindow::SetFullScreen) can record
	// swapchain stall windows without adding cross-library link coupling.
	struct HostDisplayTransitionState
	{
		std::atomic<uint64_t> lastTransitionEndMs{ 0u };
		std::atomic<uint64_t> lastStallMs{ 0u };
		std::atomic<uint64_t> transitionEpoch{ 0u };

		void RecordTransition(uint64_t nowMs, uint64_t stallMs) noexcept
		{
			lastStallMs.store(stallMs, std::memory_order_release);
			lastTransitionEndMs.store(nowMs, std::memory_order_release);
			transitionEpoch.fetch_add(1u, std::memory_order_acq_rel);
		}

		void Reset() noexcept
		{
			lastTransitionEndMs.store(0u, std::memory_order_release);
			lastStallMs.store(0u, std::memory_order_release);
			transitionEpoch.store(0u, std::memory_order_release);
		}
	};

	inline HostDisplayTransitionState& GlobalHostDisplayTransitionState() noexcept
	{
		static HostDisplayTransitionState s_state{};
		return s_state;
	}

	inline uint64_t HostDisplayMonotonicNowMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	inline void NoteHostDisplayTransitionStall(uint64_t stallMs) noexcept
	{
		GlobalHostDisplayTransitionState().RecordTransition(HostDisplayMonotonicNowMs(), stallMs);
	}

	inline constexpr bool ShouldPauseSssTimeoutForHostDisplayStall(
		uint64_t nowMs,
		uint64_t lastTransitionEndMs,
		uint64_t lastStallMs,
		uint64_t frameGapMs) noexcept
	{
		if (frameGapMs >= 500ull)
			return true;
		if (lastTransitionEndMs == 0ull || nowMs < lastTransitionEndMs)
			return false;
		const uint64_t graceMs = (lastStallMs + 2000ull > 4000ull) ? (lastStallMs + 2000ull) : 4000ull;
		return (nowMs - lastTransitionEndMs) <= graceMs;
	}

	// Ranked modes (1v1, 2v2, or any future Ranked mode) NEVER allow manual LRAS
	// (in-match or pre-match handshake) and NEVER display the Start-to-LRAS quit hint.
	// Automatic system aborts (peer disconnect 90f timeout / fatal desync abort / clean teardown)
	// remain active so Ranked sets recover cleanly if a peer disconnects or crashes.
	inline constexpr bool IsManualLrasAllowedForMatch(bool rankedMode) noexcept
	{
		return !rankedMode;
	}

	inline constexpr bool ShouldShowPauseQuitHintForMatch(bool rankedMode, bool pauseEnabled) noexcept
	{
		return !rankedMode && !pauseEnabled;
	}

	// Self-contained pure lifecycle state machine for deterministic unit testing and invariant checks.
	struct MatchLifecycleModel
	{
		MatchLifecyclePhase phase = MatchLifecyclePhase::Booting;
		ExitDisposition disposition = ExitDisposition::None;
		bool onCssLive = false;
		bool inMeleeScene = false;
		bool abortingToCss = false;
		bool hasActiveHandover = false;
		bool peerDisconnectedLatched = false;
		int disconnectCountdownFrames = 0;
		int lrasHoldFrames = 0;
		uint32_t activeGameNumber = 0u;
		uint32_t recordedResultForGame = 0u;
		bool quitBannerShown = false;

		void Transition(MatchLifecyclePhase next, ExitDisposition disp = ExitDisposition::None) noexcept
		{
			phase = next;
			if (disp != ExitDisposition::None || next == MatchLifecyclePhase::CssInteractive || next == MatchLifecyclePhase::LaunchingMatch)
				disposition = disp;
			if (next == MatchLifecyclePhase::StageStriking ||
			    next == MatchLifecyclePhase::LaunchingMatch ||
			    next == MatchLifecyclePhase::InMatchActive ||
			    next == MatchLifecyclePhase::MatchEndedPendingExit ||
			    next == MatchLifecyclePhase::ReturningToCss)
			{
				onCssLive = false;
			}
			if (next == MatchLifecyclePhase::LaunchingMatch)
			{
				abortingToCss = false;
				peerDisconnectedLatched = false;
				disconnectCountdownFrames = 0;
				lrasHoldFrames = 0;
				recordedResultForGame = 0u;
				quitBannerShown = false;
			}
			else if (next == MatchLifecyclePhase::MatchEndedPendingExit)
			{
				peerDisconnectedLatched = false;
				disconnectCountdownFrames = 0;
				lrasHoldFrames = 0;
			}
			else if (next == MatchLifecyclePhase::CssInteractive)
			{
				inMeleeScene = false;
				abortingToCss = false;
				peerDisconnectedLatched = false;
				disconnectCountdownFrames = 0;
				lrasHoldFrames = 0;
				disposition = ExitDisposition::None;
			}
		}

		bool OnMatchResultDecided(uint32_t gameNum, bool bo3NextGame, bool saltyRunback, uint8_t endReason = 8u) noexcept
		{
			if (abortingToCss || endReason == 7u)
				return false;
			const uint32_t gn = (gameNum == 0u) ? 1u : gameNum;
			if (recordedResultForGame == gn)
				return false;
			activeGameNumber = gn;
			recordedResultForGame = gn;
			Transition(MatchLifecyclePhase::MatchEndedPendingExit,
			           ComputeExitDisposition(bo3NextGame, saltyRunback, false));
			return true;
		}

		bool OnPeerDisconnectObserved() noexcept
		{
			if (!CanDetectDisconnectOrLras(phase, activeGameNumber, recordedResultForGame))
				return false;
			peerDisconnectedLatched = true;
			disconnectCountdownFrames = 90;
			return true;
		}

		bool OverlayShowsPeerDisconnected(bool liveNetPeerDisconnected) const noexcept
		{
			return !ShouldSuppressDisconnectUi(phase, activeGameNumber, recordedResultForGame) &&
			       (peerDisconnectedLatched || liveNetPeerDisconnected);
		}

		void ExecuteReturnToCss(bool inRoomMode) noexcept
		{
			const bool bo3Next = (disposition == ExitDisposition::ReturnToCssBo3Next);
			const bool stayPaired = (disposition == ExitDisposition::ReturnToCssStayPaired);
			const bool clearHandover = !bo3Next && !stayPaired;
			if (peerDisconnectedLatched && !inRoomMode &&
			    !IsCurrentGameResultDecided(activeGameNumber, recordedResultForGame))
			{
				quitBannerShown = true;
			}
			if (clearHandover)
				hasActiveHandover = false;
			Transition(MatchLifecyclePhase::ReturningToCss, disposition);
		}

		bool TryStartMatchmaking() noexcept
		{
			if (!CanStartMatchmaking(phase, inMeleeScene))
				return false;
			Transition(MatchLifecyclePhase::Searching);
			return true;
		}

		bool TryTriggerOnlineCssStart() noexcept
		{
			if (!CanTriggerOnlineCssStart(phase, inMeleeScene))
				return false;
			return true;
		}

		bool TryAcceptLauncherIpc() const noexcept
		{
			return CanAcceptLauncherIpc(phase, inMeleeScene);
		}
	};

	// Called once after RPLLoader_Link() (from RollbackGameOpt::ApplyBootPatches) to verify sig4
	// signatures and install Layer A guest hooks when USA v304 is loaded and gameplay rollback is enabled.
	void OnTitleLoaded();

	// Called at every frame swap boundary on g_idleLoopFiber[0] (off all guest fiber stacks).
	void OnFrameBoundary(int32_t& coreIndex);

	// Rollback confirmation / rewind hooks (forwarded from Smash4Plugin) driving speculative-safe
	// MatchResult latching and pre-xscene_result symmetric rollback detach.
	void OnRollbackConfirmedFrame(int32_t confirmedFrame) noexcept;
	void OnRollbackBeforeRestore(int32_t targetSimFrame) noexcept;

	// Eligibility & current state diagnostics.
	bool IsGameplayRollbackEnabled();
	bool IsGameplayRollbackEligible();
	bool IsActiveMatchPauseEnabled() noexcept;
	bool IsOnlineSessionActive() noexcept;
	bool ShouldForceSyncPipelineCompile() noexcept;
	bool ShouldForceFullFrameMiiCaptureSync() noexcept;

	// Pure S4CP peer Mii sync hold predicate: when a locked peer picked a Mii Fighter (1..3)
	// in S4CP (stay-paired rematch or Ranked char-pick), wait up to graceMs (450ms, matching S4MS)
	// for the companion S4MP packet with matching mii_class before advancing to match launch.
	inline constexpr uint64_t kS4cpPeerMiiGraceMs = 450u;
	inline constexpr bool ShouldWaitForS4cpPeerMii(bool peerLocked,
	                                               uint8_t peerFighterId,
	                                               bool peerHasMii,
	                                               uint8_t peerMiiClass,
	                                               uint64_t waitElapsedMs,
	                                               uint64_t graceMs = kS4cpPeerMiiGraceMs) noexcept
	{
		if (!peerLocked || peerFighterId < 1u || peerFighterId > 3u)
			return false;
		const uint8_t expectedClass = static_cast<uint8_t>(peerFighterId - 1u);
		if (peerHasMii && peerMiiClass == expectedClass)
			return false;
		return waitElapsedMs < graceMs;
	}

	// Pure S4CP peer handicap sync hold predicate (#322): when handicapMode == 2 and
	// maxHandicapPct > 0, wait up to graceMs (300ms) for a locked peer's companion S4HC
	// packet before launching so Room/Direct S4CP handicap changes never fall back to stale S4MS 0%.
	inline constexpr uint64_t kS4cpPeerHandicapGraceMs = 300u;
	inline constexpr bool ShouldWaitForS4cpPeerHandicap(bool handicapEnabled,
	                                                    bool peerLocked,
	                                                    bool peerHasLockedHandicap,
	                                                    uint64_t waitElapsedMs,
	                                                    uint64_t graceMs = kS4cpPeerHandicapGraceMs) noexcept
	{
		if (!handicapEnabled || !peerLocked || peerHasLockedHandicap)
			return false;
		return waitElapsedMs < graceMs;
	}

	inline constexpr bool IsRandomOrUnselectedUiFighter(uint8_t fighterId) noexcept
	{
		return fighterId == 0u || fighterId == 200u || fighterId == 0xFFu;
	}

	// Pure S4CP peer custom specials sync hold predicate (#393): when Room Custom Fighters
	// is enabled and a locked peer picked a concrete non-Mii fighter, wait up to graceMs (300ms)
	// for the peer's locked S4CS packet (kS4csFlagCharPickLocked) before advancing out of S4CP
	// so prior-fighter unlocked S4CS previews or {0,0,0,0} defaults can never cause a silent desync.
	inline constexpr uint64_t kS4cpPeerCustomSpecialsGraceMs = 300u;
	inline constexpr bool ShouldWaitForS4cpPeerCustomSpecials(bool customFightersEnabled,
	                                                          bool peerLocked,
	                                                          uint8_t peerFighterId,
	                                                          bool peerHasLockedCustomSpecials,
	                                                          uint64_t waitElapsedMs,
	                                                          uint64_t graceMs = kS4cpPeerCustomSpecialsGraceMs) noexcept
	{
		if (!customFightersEnabled || !peerLocked || peerHasLockedCustomSpecials)
			return false;
		if (IsMiiUiFighter(peerFighterId) || IsRandomOrUnselectedUiFighter(peerFighterId))
			return false;
		return waitElapsedMs < graceMs;
	}

	// Resolves canonical clamped non-Mii custom specials [0..2] at lock-in (manual START,
	// S4CP countdown auto-lock, and S4CP wire send). Always returns {0,0,0,0} when Custom
	// Fighters is OFF or for Mii / Random / unselected slots so stale CSS slot bytes never bleed.
	inline constexpr std::array<uint8_t, 4> ResolveS4cpLockedNonMiiCustomSpecials(
		bool customFightersEnabled,
		uint8_t fighterId,
		bool hasLiveGuestSpecials,
		const std::array<uint8_t, 4>& liveGuestSpecials) noexcept
	{
		std::array<uint8_t, 4> out{ 0u, 0u, 0u, 0u };
		if (!customFightersEnabled || !hasLiveGuestSpecials ||
		    IsMiiUiFighter(fighterId) || IsRandomOrUnselectedUiFighter(fighterId))
		{
			return out;
		}
		for (size_t i = 0u; i < 4u; ++i)
			out[i] = (liveGuestSpecials[i] <= 2u) ? liveGuestSpecials[i] : 0u;
		return out;
	}

	// Applies a buffered peer S4CS payload onto dstCustomSpecials once the slot's resolved
	// fighterId is known (safe against S4CS arriving before S4MS when switching Mii -> non-Mii).
	inline constexpr bool ApplyDeferredPeerCustomSpecialsForSlot(
		uint8_t fighterId,
		bool hasPeerCustomSpecials,
		const std::array<uint8_t, 4>& peerCustomSpecials,
		std::array<uint8_t, 4>& dstCustomSpecials) noexcept
	{
		if (!hasPeerCustomSpecials || IsMiiUiFighter(fighterId) || IsRandomOrUnselectedUiFighter(fighterId))
			return false;
		for (size_t i = 0u; i < 4u; ++i)
			dstCustomSpecials[i] = (peerCustomSpecials[i] <= 2u) ? peerCustomSpecials[i] : 0u;
		return true;
	}

	// Returns true once a Room Guest has received both Host S4MS (slot 0) and Host S4RM
	// without Host advertising Custom Fighters (S4MS flag or S4CS), regardless of packet arrival order.
	inline constexpr bool ShouldClearGuestCustomFightersAfterHostPreMatch(
		bool isGuest,
		bool receivedHostS4ms,
		bool receivedHostS4rm,
		bool hostAdvertisedCustomSpecials,
		bool receivedHostS4cs) noexcept
	{
		return isGuest && receivedHostS4ms && receivedHostS4rm &&
		       !hostAdvertisedCustomSpecials && !receivedHostS4cs;
	}

	// Top-level SceneReplace target sanitizer (#320):
	// MenuButtonSequenceScene (0x100CCAE0) is a child sub-scene owned by MenuSequenceScene (0x10004590).
	// Passing 0x100CCAE0 directly to SceneManager::replaceScene bypasses MenuSequenceScene and MenuCommonMgr
	// setup and freezes on a permanent black screen. Always route menu-return replaces through MenuSequenceScene.
	inline constexpr uint32_t kVaMenuSequenceSceneNameConst = 0x10004590u;
	inline constexpr uint32_t kVaMenuButtonSeqSceneNameConst = 0x100CCAE0u;
	inline constexpr uint32_t kVaMeleeLocalSeqSceneNameConst = 0x100CCB20u;

	inline constexpr uint32_t SanitizePendingSceneReplaceTargetVa(uint32_t sceneNameVa) noexcept
	{
		if (sceneNameVa == kVaMenuButtonSeqSceneNameConst)
			return kVaMenuSequenceSceneNameConst;
		return sceneNameVa;
	}

	// Returns true when a forced SceneReplace exits an in-match scene (MeleeScene/PracticeScene)
	// directly to MeleeLocalSequenceScene or MenuSequenceScene, or exits stacked offline
	// Training/Stage/Sound/MyMusic scenes directly to MeleeLocalSequenceScene, bypassing retail
	// State5_ReturnToCSS (0x02177420..0x0217743C) so menu BGM is restored on arrival (#321, #346).
	inline bool ShouldArmMenuBgmRestoreOnSceneReplace(
		std::string_view curScene,
		uint32_t nextSceneVa) noexcept
	{
		const uint32_t targetVa = SanitizePendingSceneReplaceTargetVa(nextSceneVa);
		if (targetVa == kVaMenuSequenceSceneNameConst)
			return curScene == "MeleeScene" || curScene == "PracticeScene";
		if (targetVa != kVaMeleeLocalSeqSceneNameConst)
			return false;
		return curScene == "MeleeScene" ||
		       curScene == "PracticeScene" ||
		       curScene == "CharacterSelectTrainingScene" ||
		       curScene == "SingleTrainingSeqCtrlScene" ||
		       curScene == "StageSelectScene" ||
		       curScene == "OptionSoundScene" ||
		       curScene == "OptionViewMyMusicScene";
	}

	inline constexpr bool IsRootSequenceSceneReplaceTargetVa(uint32_t nextSceneVa) noexcept
	{
		const uint32_t sanitized = SanitizePendingSceneReplaceTargetVa(nextSceneVa);
		return sanitized == kVaMeleeLocalSeqSceneNameConst ||
		       sanitized == kVaMenuSequenceSceneNameConst;
	}

	// Returns true when SceneReplace leaves MeleeScene or PracticeScene for CSS or Menu,
	// bypassing retail BattleScene::PrepareExit (0x02FF3E38 -> SoundSeMgr::StopAllBanks 0x031277D8)
	// and State 0x70 unpause (0x02FF5EF0 -> SoundSeMgr::UnpauseAll 0x03127034).
	inline bool ShouldStopAllSeBanksOnSceneReplace(
		std::string_view curScene,
		uint32_t nextSceneVa,
		bool isResimulating) noexcept
	{
		if (isResimulating || !IsRootSequenceSceneReplaceTargetVa(nextSceneVa))
			return false;
		return curScene == "MeleeScene" || curScene == "PracticeScene";
	}

	// Returns true when an online/replay/spectate match exits back toward CSS and must
	// stop all SoundSeMgr banks (0x031277D8) so permanently resident snd_se_narration_common
	// (groupMask 0x1) and Results/CSS-shared snd_se_narration_characall* (groupMask 0x2400A)
	// voices cannot leak across the transition into CSS. Always false for offline local Smash
	// and during rollback resimulation.
	inline constexpr bool ShouldStopAllSeBanksOnMatchExit(
		bool isOnlineSessionOrPlayback,
		bool isResimulating) noexcept
	{
		return isOnlineSessionOrPlayback && !isResimulating;
	}

	// Validates SceneManager parent-scene pointer vector [mgr+0x38 .. mgr+0x3C) matching
	// USA v304 0x033BA41C..0x033BA428 (MEM2 pointer array, 4-byte aligned, non-empty).
	inline constexpr bool HasValidStackedParentScenes(
		uint32_t stackBegin,
		uint32_t stackEnd) noexcept
	{
		return stackBegin >= 0x10000000u &&
		       stackEnd > stackBegin &&
		       ((stackEnd - stackBegin) & 3u) == 0u;
	}

	// Mirrors retail USA v304 SceneManager::isTransitioning (0x033B91D8) plus queued request
	// count (mgr+0x28) and pending replace/pop/resetAndReplace latches (mgr+0x159..0x15B).
	// Never enqueue a host SceneReplace while SceneManager is already mid-push/pop/replace (#586).
	inline constexpr bool IsSceneManagerTransitionInFlight(
		uint32_t pendingReqCount,
		uint32_t enterDelayFrames,
		uint32_t exitDelayFrames,
		uint32_t transitionOp,
		uint8_t replacePending,
		uint8_t popPending,
		uint8_t resetReplacePending) noexcept
	{
		return pendingReqCount != 0u ||
		       enterDelayFrames != 0u ||
		       exitDelayFrames != 0u ||
		       transitionOp != 0u ||
		       replacePending != 0u ||
		       popPending != 0u ||
		       resetReplacePending != 0u;
	}

	// Mirrors retail USA v304 BattleResourceManager (*[0x102F9028]) embedded MultitaskEngine (+0x80)
	// state (0x033FC540..0x033FC9A8). Worker thread increments runningCount (+0x4C) before
	// decrementing queuedCount (+0x00) under mutex +0x1C, so all three are zero iff idle (#586).
	inline constexpr bool IsBattleResourceMultitaskBusy(
		uint32_t queuedCount,
		uint32_t runningCount,
		uint32_t currentTaskVa) noexcept
	{
		return queuedCount != 0u || runningCount != 0u || currentTaskVa != 0u;
	}

	// Unified scene-replace quiescence gate:
	// - NEVER replace while MeleeLocalSequenceScene is mid-loading (even on room rejection).
	// - NEVER replace while SceneManager has an in-flight push/pop/replace transition (#586).
	// - NEVER replace while BattleResourceManager's MultitaskEngine has queued/running tasks,
	//   because MeleeLocalSequenceScene::OnExit (0x02176A04 -> 0x02A4C788 -> 0x030C2958) destroys
	//   FighterResource std::map nodes out from under Core 2 (0x030C0828 -> 0x0289A004) (#586).
	// - For non-reject replaces on live Online CSS, also wait for the 25-frame CSS settle window.
	//   (Room-reject aborts pause HookCssUpdate via CanRunLiveOnlineCssUpdate once armed, so they
	//   rely on the real retail SceneManager + MultitaskEngine + curSceneObj invariants above.)
	inline bool ShouldDeferSceneReplaceForQuiescence(
		std::string_view curScene,
		bool onCssLive,
		uint32_t cssUpdateFrame,
		bool roomRejectAbort,
		bool sceneMgrTransitionInFlight,
		bool battleResMultitaskBusy) noexcept
	{
		if (curScene == "MeleeLocalSequenceScene")
			return true;
		if (sceneMgrTransitionInFlight || battleResMultitaskBusy)
			return true;
		if (!roomRejectAbort && curScene == "CharacterSelectNormalScene" &&
		    onCssLive && cssUpdateFrame < 25u) // INVARIANT-TIMING(CSS entry settle)
			return true;
		return false;
	}

	inline bool NeedsStackUnwindForRootSceneReplace(
		std::string_view curScene,
		uint32_t nextSceneVa,
		bool hasResetAndReplaceScene,
		bool hasStackedParentScenes) noexcept
	{
		if (!hasResetAndReplaceScene)
			return false;
		if (!IsRootSequenceSceneReplaceTargetVa(nextSceneVa))
			return false;
		if (curScene == "MenuButtonSequenceScene" ||
		    curScene == "MeleeScene" ||
		    curScene == "PracticeScene")
			return false;
		if (hasStackedParentScenes)
			return true;
		return curScene == "CharacterSelectTrainingScene" ||
		       curScene == "SingleTrainingSeqCtrlScene";
	}

	enum class PendingSceneReplaceAction : uint8_t
	{
		Defer = 0,           // Keep pending target armed until curSceneObj != 0 && isExiting == 0
		ReplaceScene = 1,    // Invoke SceneManager::replaceScene (0x033B9F18)
		ResetAndReplace = 2  // Invoke SceneManager::resetAndReplaceScene (0x033BA394)
	};

	// Retail SceneManager::resetAndReplaceScene (0x033BA394) unwinds stacked parent scenes
	// in [mgr+0x38 .. mgr+0x3C) in LIFO order (v+0x3C cleanup + v+0x44 finalize + destroy)
	// before spawning a clean root sequence scene (MeleeLocalSequenceScene / MenuSequenceScene).
	// Because 0x033BA3B4 no-ops when mgr+0x44->isExiting != 0 (or crashes on null mgr+0x44),
	// defer WITHOUT consuming the pending target when a stack unwind is required while
	// curSceneObj == 0 or isExiting != 0 instead of falling back to non-unwinding replaceScene (#346).
	inline PendingSceneReplaceAction ResolvePendingSceneReplaceAction(
		std::string_view curScene,
		uint32_t nextSceneVa,
		bool hasResetAndReplaceScene,
		bool hasStackedParentScenes,
		bool curSceneObjValid,
		bool currentSceneExiting) noexcept
	{
		if (!NeedsStackUnwindForRootSceneReplace(
		        curScene, nextSceneVa, hasResetAndReplaceScene, hasStackedParentScenes))
			return PendingSceneReplaceAction::ReplaceScene;
		if (!curSceneObjValid || currentSceneExiting)
			return PendingSceneReplaceAction::Defer;
		return PendingSceneReplaceAction::ResetAndReplace;
	}

	inline bool ShouldUseResetAndReplaceScene(
		std::string_view curScene,
		uint32_t nextSceneVa,
		bool hasResetAndReplaceScene,
		bool hasStackedParentScenes,
		bool currentSceneExiting) noexcept
	{
		return ResolvePendingSceneReplaceAction(
			curScene, nextSceneVa, hasResetAndReplaceScene,
			hasStackedParentScenes, /*curSceneObjValid=*/!currentSceneExiting,
			currentSceneExiting) == PendingSceneReplaceAction::ResetAndReplace;
	}

	// Never switch MenuCommonMgr to full mode BEFORE SceneManager::resetAndReplaceScene unwinds
	// stacked parent scenes: if SystemIngameCallScene is stacked, its OnExit (0x0224A9D8) frees
	// the 3D in-game heap [0x102F9E3C] before calling MenuCommonMgr::SwitchMode(mgr, 0).
	// Post-unwind restoration runs in PushCSS (for MeleeLocalSequenceScene) and MenuButtonOpenView (#346).
	inline constexpr bool ShouldRestoreMenuCommonBeforeSceneReplace(
		uint32_t nextSceneVa,
		bool useResetAndReplace) noexcept
	{
		if (useResetAndReplace)
			return false;
		return SanitizePendingSceneReplaceTargetVa(nextSceneVa) == kVaMenuSequenceSceneNameConst;
	}
	State GetState();
	MatchLifecyclePhase GetMatchLifecyclePhase() noexcept;
	const char* StateToString(State s);
	std::string GetCurrentSceneName();
	uint8_t GetActiveHumanSlotMask();
	uint8_t GetGcSlotMask();
	bool IsLocalPreferringGcAdapter();
	void SetLocalInputDelay(int delay);
	void SetTestKeyConfig(bool enabled, const std::array<uint8_t, 60>& kc);

	// Gameplay-state desync detection, deterministic stage clock & PRNG re-seeding.
	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept;
	uint32_t ComputeGameplayChecksum(int32_t simFrame);
	std::string DescribeGameplayState();
	std::string LookupGameplayChecksumTrace(int32_t simFrame);
	void ReseedMatchPrngNow();
	void ReseedMatchPrngWithSalt(uint64_t salt);
	inline constexpr uint32_t kCanonicalMatchFrameAtUnpaused12 = 17u;
	void CanonicalizePreFrame0MatchTimers() noexcept;
	uint32_t CanonicalizeMiiHudBustResidualMotionsAtState6A(uint32_t battleScenePtr) noexcept;

	// Read local player's current CSS selection (slot 0) from 0x1048BDCC.
	bool ReadLocalCssPick(uint8_t& fighterIdOut, uint8_t& costumeIdOut);

	// Queue an atomic Base-Snapshot restore + MatchSetup injection + LaunchMelee transition.
	bool RequestMatchLaunch(const MatchSetup& setup);
	void RequestReturnToCss();

	// Matchmaking controls (BrawlOnlineCore).
	bool StartMatchmaking(BrawlOnlineCore::SearchMode mode, const std::string& connectCode = {});
	void CancelMatchmaking();
	void DisconnectPairedPeerStayOnCss(bool remoteInitiated) noexcept;

	// Layer C Native Online UI helpers: synthetic NNID/FPD identity + runtime MSBT patching.
	uint32_t GetSyntheticPrincipalId();
	std::string GetSyntheticAccountId();
	void SetMsbtOverride(const std::string& label, const std::string& utf8Text);
	void ClearMsbtOverride(const std::string& label);

	// Non-intrusive BrawlOnline CSS HUD + controller-driven With Friends / Keypad / Room Rules / Ping Check UI (rendered by LatteOverlay).
	enum class CodePromptKind : uint8_t
	{
		None = 0,
		WithFriendsMenu = 1,   // 3-choice selector: Direct 1v1 / Create Room / Join Room
		DirectConnectCode = 2, // Controller-driven keypad for opponent connect code (e.g. ABCD#123)
		JoinRoomCode = 3,      // Controller-driven keypad for 6-character room code (2-9, A-Z except I/O)
		RoomRulesModal = 4,    // Host/guest Room Rules & Set Format modal (6 tabs: RULES/MORE/MATCH/STAGES/ITEMS/LOCAL)
		RankedPingPopup = 5,   // Ranked high-ping confirmation popup (PLAY / CANCEL)
		RulesetCode = 6,       // Controller-driven keypad for 6-char consonant ruleset code
	};

	struct StageCatalogEntry
	{
		uint16_t stageId = 0;
		const char* shortName = "";
		const char* fullName = "";
		bool defaultStarter = false;
		bool defaultCounterpick = false;
	};
	const std::vector<StageCatalogEntry>& GetStageCatalog();

	struct RoomRulesConfig
	{
		uint8_t style = 1;         // 0=Time, 1=Stock, 2=Coin
		uint8_t stocks = 2;        // 1..99
		uint8_t timeMinutes = 6;   // 0=Infinite, 1..99
		uint8_t damageRatio = 10;  // x10 (5..20 => 0.5x..2.0x)
		bool teamAttack = true;
		bool pauseNormal = false;  // false=Hold/Off, true=Normal
		bool scoreDisplay = false;
		bool damageGauge = true;
		uint8_t itemFrequency = 0; // 0=Off, 1=Low, 2=Medium, 3=High (retail Smash 4 scale)
		bool hazards = false;
		bool stockControl = false;
		bool customFighters = false;
		bool handicap = false;
		uint16_t handicapMaxPercent = 0u;
		bool hasHandicapPolicyOverride = false;
		bool hasRulesetHandicapPolicy = false;
		std::array<uint32_t, 3> itemSwitchMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		bool customMiiSize = false;
		bool hasCustomMiiSizeOverride = false;
		uint8_t bestOf = 1;        // 1=FreePlay, 3=Bo3, 5=Bo5, 7=Bo7
		uint8_t stageChoice = 0;   // 0=LoserPicks, 1=LoserPicksList, 2=StageStrike, 3=RandomLegal, 4=AnyonePicks
		uint8_t bans = 1;          // 0..3
		bool dsr = false;
		bool alternateStages = false;
		std::vector<uint8_t> strikes{ 1, 2, 1 };
		std::vector<uint16_t> starters{ 1, 2, 20, 29, 30 };
		std::vector<uint16_t> counterpicks{ 48 };
		std::vector<uint16_t> omegaStages;
		std::vector<std::vector<uint8_t>> linkedStages;
		bool hasExplicitStageExtras = false;
		std::string rulesetCode;
		std::string rulesetName;
		bool rulesetCustom = false;
		uint8_t rotationPolicy = 0; // 0=Manual, 1=WinnerStays, 2=LoserStays, 3=RoundRobin
		uint8_t activeSeatCap = 0;  // 0=Auto (2 for rotation, 4 for Manual/Teams), or 2..4
		uint8_t maxWinStreak = 0;   // 0=Unlimited, 1..9 (WinnerStays only)
		smash4_online::RoomCasualRules casual{};
	};

	struct RoomBenchStripEntry
	{
		uint8_t slot = 0xFFu;
		std::string displayName;
		uint8_t queuePosition = 0u; // 1=Up Next, 2..6=Queue #2..#6, 0=Voluntary sit-out / Manual bench
		bool watching = false;
		bool voluntarySitOut = false;
		bool isHost = false;
		bool isLocal = false;
		bool isUpNext = false;
	};

	struct RoomBenchStripLayout
	{
		bool visible = false;
		bool liftedAboveBottomTicker = false;
		float barX0 = 0.0f;
		float barY0 = 0.0f;
		float barX1 = 0.0f;
		float barY1 = 0.0f;
		float modeTagW = 0.0f;
		size_t maxVisibleChips = 0u;
		size_t overflowCount = 0u;
	};

	struct RoomRotationOutcomeSummary
	{
		uint8_t outcomeKind = 0u;
		uint8_t winnerMask = 0u;
		uint8_t forfeiterMask = 0u;
		uint8_t winnerTeam = 0xFFu;
		std::array<uint8_t, 4> placements{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
	};

	struct OverlayHudState
	{
		bool active = false;
		State state = State::Disabled;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool onlineCssSession = false; // True when entered CSS via Online menus (For Fun / For Glory / Direct / Room)
		bool onOnlineCss = false;      // True when live on CharacterSelectBaseScene inside an Online session (accepting CSS input)
		bool cssSceneVisible = false;  // True while CharacterSelectBaseScene is visibly on screen (including CSS -> SSS fade-out)
		bool sssSceneLive = false;     // True only once StageSelectScene lifecycle is Live (never while fading out of CSS)
		bool inRoomMode = false;       // True for 4-panel Room CSS
		bool inNativeRoomRules = false; // True while inside native Smash 4 RuleSequenceScene during a Room
		bool hideRoomCode = false;     // Streamer-safe Hide/Show toggle (masks KFQB7X -> ****** across UI)
		bool inPracticeQueue = false;  // True while practicing in Online Training (PracticeScene) during queue
		float practiceCancelHoldProgress = 0.0f; // 0.0..1.0 Hold-START cancel progress in PracticeScene
		bool cssLocked = false;        // True while searching or locked-in ready on CSS (edits blocked)
		bool localCoinPlaced = false;  // True when P1 has coin placed on a fighter (not held in hand)
		uint8_t localFighterId = 0xFF;
		uint8_t localCostumeId = 0;
		uint32_t searchElapsedSecs = 0;

		std::string accountTag;      // e.g. "Player (ABCD#123)"
		std::string accountName;     // e.g. "Player"
		std::string connectCode;     // Own connect code e.g. "ABCD#123"
		std::string targetCode;      // Direct target connect code
		float rankedRating = 0.0f;
		bool showRank = true;
		uint32_t rankedSetsPlayed = 0;
		bool rankedRatingReady = false;
		bool loggedIn = false;

		std::string modeLabel;       // e.g. "RANKED 1V1", "UNRANKED 1V1", "DIRECT 1V1", "ROOM"
		std::string statusLine;      // Exact BrawlOnline single-line status (white)
		std::string errorLine;       // Exact BrawlOnline error status (red)
		std::string opponentName;
		std::string opponentCode;
		int opponentPingMs = -1;

		std::string roomSummary;     // e.g. "Room KFQB [2/4, 1 ready]"
		BrawlOnlineCore::RoomSnapshot roomSnapshot{};
		RoomRulesConfig roomRules{};
		uint8_t roomRotationPolicy = 0u;
		uint8_t roomActiveSeatCap = 4u;
		uint8_t roomMaxWinStreak = 0u;
		uint8_t roomWinStreakSlot = 0xFFu;
		uint8_t roomWinStreakCount = 0u;
		std::string roomWinStreakHolderName;
		std::vector<RoomBenchStripEntry> roomBenchEntries;
		bool roomLocalReady = false;
		bool roomBarFocused = false;
		int roomBarFocusIdx = 0;     // 0=Rules, 1=Teams, 2=Vis, 3=SitOut, 4..7=Slots P1..P4
		float roomKickHoldProgress = 0.0f; // 0..1 while holding A on an occupied slot (48f kick)

		std::string stageStrikeLine; // e.g. "Strike 1 starter (28s): BF, FD, SV, T&C, Lylat"
		std::string spectateLine;    // e.g. "Live spectate stream active"
		bool roomWatchActive = false;
		bool roomWatchOfferVisible = false;
		bool roomWatchOfferReady = false;
		bool roomWatchOfferDisabled = false;
		std::string roomWatchOfferLabel;
		std::string quickChatBanner; // transient QuickChat message banner
		bool quickChatOpen = false;
		int quickChatGroup = 0;
		std::array<std::string, 4> quickChatGroupPhrases{};
		uint64_t quickChatSinceMs = 0;
		uint64_t quickChatLastPressMs = 0;
		uint64_t quickChatNowMs = 0;
		uint64_t quickChatOpenMs = 3000;
		uint8_t quickChatPortSlot = 0;
		std::string quickChatErrorNotice;
		std::vector<BrawlOnlineCore::ChatMessageView> recentChatLines;
		bool chatActive = false;
		bool matchEnding = false;
		bool chatIsRoom = false;
		bool chatIsSpectate = false;
		uint32_t spectateViewerCount = 0u;
		bool spectateChatOver = false;
		std::vector<BrawlOnlineCore::ChatMemberView> spectateViewersList;
		bool spectateViewersMore = false;
		uint64_t chatSerial = 0;
		uint64_t chatGroupNumber = 0;
		uint64_t chatLastMessageMs = 0;
		std::string chatCode;
		std::vector<BrawlOnlineCore::ChatMemberView> chatMembers;
		bool rankedBlindActive = false;

		// In-match online HUD & disconnect state (rendered ONLY when state == InMatchRollback && inMatchNet)
		bool inMatchNet = false;
		int rollbackDepth = 0;
		int inputDelay = 0;
		uint32_t setGameNumber = 1;
		uint16_t setWinsP1 = 0;
		uint16_t setWinsP2 = 0;
		bool peerDisconnected = false;
		int disconnectCountdownFrames = 0;
		struct HudPlayerBadge
		{
			bool active = false;
			uint8_t slot = 0;
			uint8_t teamId = 0;
			bool isTeamBattle = false;
			std::string displayName;
			std::string connectCode;
		};
		std::array<HudPlayerBadge, 8> matchHudPlayers{};
		uint8_t matchHudPlayerCount = 0;
		struct SlowPeerOsdLine
		{
			std::string text;
			float alpha = 1.0f;
			uint32_t colorArgb = 0xFFFFFF30u;
		};
		std::vector<SlowPeerOsdLine> slowPeerOsdNotices;

		// Controller-driven modal state (With Friends / Keypad / Room Rules / Ranked Ping Check)
		CodePromptKind codePrompt = CodePromptKind::None;
		std::string codePromptTitle;
		std::string codePromptHint;
		std::string codePromptError;
		int withFriendsCursor = 0;   // 0=Direct 1v1, 1=Create Room, 2=Join Room
		int roomRulesCursor = 0;     // row cursor inside active tab
		int roomRulesTab = 0;        // 0=RULES, 1=MORE RULES, 2=MATCH SETUP, 3=STAGE SWITCH, 4=ITEMS, 5=LOCAL
		int roomStageSwitchCursor = 0;
		std::string roomRulesToast;
		std::vector<BrawlOnlineCore::RoomRulesetEntry> availableRulesets;
		int selectedRulesetIdx = 0;
		bool roomSetActive = false;
		bool roomSetPaused = false;
		bool roomSetCanResume = false;
		bool roomSetFinished = false;
		uint8_t roomSetWinner = 0xFF;
		std::array<uint8_t, 2> roomSetScore{};
		uint32_t roomSetGame = 1;
		int localInputDelay = 2;     // 0..9 frames
		int pingPopupCursor = 1;     // 0=PLAY, 1=CANCEL (default CANCEL)
		bool pingCheckMySubmitted = false;
		bool pingCheckWaitingPeer = false;
		std::string keypadText;
		std::string keypadGhostSuffix;
		std::string keypadSuggestionFull;
		int keypadCursorRow = 0;
		int keypadCursorCol = 0;
		std::vector<std::string> recentCodes;
		int recentCodeIdx = 0;
		// Online menu blocked / update notice
		bool onlineMenuBlockedNotice = false;
		std::string onlineMenuBannerText;
		// Room Bar & Panel state for visible native-styled Room CSS overlay (no invisible MINUS trap!)
		std::array<uint16_t, 4> roomSlotWins{};
		std::array<bool, 4> roomSlotReady{};
		std::array<bool, 4> roomSlotSitOut{};
		std::array<bool, 4> roomSlotWatching{};
		std::array<uint8_t, 4> roomSlotTeams{};
		std::array<bool, 4> roomSlotOccupied{};
		std::array<bool, 4> roomSlotOpen{};
		std::array<bool, 4> roomSlotIsHost{};
		std::array<std::string, 4> roomPanelNames{};
		std::array<std::string, 4> roomPanelBadges{};
		std::string roomRulesSummaryTag;
		std::string roomHostTag;
		std::string roomBarHoverTooltip;
		int roomKickHoldSlot = -1;

		// Mod-agnostic CSS header layout & live text (driven by mounted chara.lm geometry).
		CssChromePlan cssChromePlan{};
		std::string cssHeaderLine1;
		std::string cssHeaderLine2;
		std::string cssDirectStatusPill;
		bool cssHeaderCanCycleVis = false;
		bool is4xmCompactCss = false;

		// Wave 2: Ranked ping check, char-first pick, 2v2 party, Stage Select cards/DSR/hovers, desync & pause hint
		bool inTwosPartyMode = false;
		bool directPeerConnected = false;
		bool pairedCssPeerActive = false;
		bool cssDisconnectPillActive = false;
		float cssDisconnectHoldProgress = 0.0f;
		uint32_t pingCheckRttMs = 0;
		int pingCheckSecondsLeft = 0;
		bool charPickActive = false;
		int charPickTurnSlot = -1;
		int charPickWinnerSlot = -1;
		int charPickLocalSlot = 0;
		bool charPickMyLocked = false;
		bool charPickPeerLocked = false;
		int charPickSeconds = 0;
		std::string charPickPeerName;
		std::string charPickWinnerFighter;
		std::string charPickStatusStrip;
		bool desyncDetectedInGame = false;
		uint32_t desyncRecoveryCount = 0;
		int desyncCountdownFrames = 0;
		int pauseQuitHintFrames = 0;
		bool localPadIsGc = false;
		bool hasPortColorPatch = false;
		float rankedRatingChange = 0.0f;

		// Unranked / Direct 1v1 stay-paired rematch state & Hold-Z disconnect chrome
		bool pairedRematchActive = false;
		bool pairedLocalReady = false;
		bool pairedPeerReady = false;
		uint8_t pairedPeerFighterId = 0xFFu;
		uint8_t pairedPeerCostumeId = 0u;
		float holdZDisconnectProgress = 0.0f;
		uint32_t pairedGamesPlayed = 0u;

		// Minimal in-match HUD telemetry gate (default OFF -> top-left Ping only) + async pre-match & stall wait OSD
		bool showAdvancedNetStats = false;
		float liveJitterMs = 0.0f;
		std::string liveNetRoute;
		uint64_t liveSimFrame = 0u;
		uint64_t liveStallMs = 0u;
		bool preMatchWaitingPeer = false;
		uint32_t preMatchWaitSeconds = 0u;
		bool hasRankedRatingChange = false;
		std::array<std::string, 4> sssPlayerNames{};
		std::array<std::string, 4> sssFighterNames{};
		std::array<bool, 4> sssSlotActive{};
		std::string sssDsrLockedText;
		std::string sssRemoteHoverText;
		std::string sssLegendText;
		int sssRemoteHoverStageId = -1;
		int sssRemoteHoverSlot = -1;
		std::vector<uint8_t> sssStruckStages;
		std::vector<uint8_t> sssDsrLockedStages;

		// Independent Stage Select cursors (Direct 1v1, Rooms, and Ranked SSS)
		struct SssCursorOverlayState
		{
			bool active = false;
			int localSlot = 0;
			bool localValid = false;
			float localNormX = -1.0f;
			float localNormY = -1.0f;
			uint8_t localPage = 0xFFu;
			bool teamBattle = false;
			bool rankedModal = false;
			bool drawerOpen = false;
			bool isLocalTurn = true;
			int activeTurnSlot = -1; // 0..3 when a specific slot/captain holds the turn, -1 when anyone-picks/none
			std::array<uint8_t, 4> slotTeamIds{ 0u, 1u, 2u, 3u };
			uint64_t nowMs = 0u;
			struct RemoteCursor
			{
				bool valid = false;
				float normX = -1.0f;
				float normY = -1.0f;
				uint8_t page = 0xFFu;
				uint64_t lastSeenMs = 0u;
				bool isOmega = false;
			};
			std::array<RemoteCursor, 4> remotes{};
		};
		SssCursorOverlayState sssCursors{};

		// Muted dark transition curtain during launcher join-room.json CSS boot
		float bootJoinCurtainAlpha = 0.0f;
		std::string bootJoinCurtainLabel;

		// Multi-mod queueing (search-games.json CSS toggle + SM4M PlayIn 0x23 Switch Curtain)
		bool cssMultiModAvailable = false;
		bool cssMultiModOnlyThis = false;
		std::string cssMultiModSummary;
		bool playInSwitchCurtainActive = false;
		std::string playInSwitchModName;
		std::string playInSwitchOpponentTag;
		std::string playInSwitchModeLabel;

		// Live CSS Mii Fighter Specials (1111..3333) native card-bound badge & picker state
		// (hidden for non-Mii / unplaced coin)
		bool cssMiiSpecialsVisible = false;
		bool cssMiiSpecialsReadOnly = false;
		bool cssMiiSpecialsPickerOpen = false;
		bool cssMiiSpecialsBadgeHovered = false; // True when local CSS hand cursor hovers [Wrench 2122]
		uint8_t cssMiiSpecialsClass = 0u;        // 0=Brawler, 1=Swordfighter, 2=Gunner
		int cssMiiSpecialsPanelSlot = 0;         // 0..1 in 1v1, 0..3 in 4-panel Room CSS
		bool cssMiiSpecialsHasTeamFlag = false;  // True in Teams Room or 2v2 Unranked (top-left Red/Blue Team ribbon)
		std::array<uint8_t, 4> cssMiiSpecials{ 0u, 0u, 0u, 0u };
		uint8_t cssMiiSpecialsFocusedSlot = 0u;  // 0..3 active row inside card-bound picker

		// Opt-in Room ViewingResults status (Bo3 countdown cue) & All-Fighter CSS Loadout Editor state
		bool viewingResultsActive = false;
		int viewingResultsCountdownSec = 0;
		bool cssLoadoutIsAllFighter = false;     // True when card-bound editor is active for any fighter / equipment
		uint8_t cssLoadoutFighterId = 0xFFu;     // Active CSS fighter ID (1..58)
		bool cssLoadoutSpecialsAllowed = false;  // True when Specials tab is editable
		bool cssLoadoutEquipTabVisible = false;  // True when Equipment tab is shown (PlayerCustom or HostGlobal)
		bool cssLoadoutEquipReadOnly = false;    // True when HostGlobal overrides local equipment
		uint8_t cssLoadoutEquipStatCap = 200u;   // Room stat cap (0..200)
		uint8_t cssLoadoutActiveTab = 0u;        // 0=Specials, 1=Equipment, 2=Presets
		uint8_t cssLoadoutFocusedRow = 0u;       // Focused row in active tab
		smash4_online::EquipmentLoadout cssLoadoutEquipment{};
		std::string cssLoadoutBadgeSuffix;       // Compact badge suffix e.g. "SLAJ", "+40/0/-10", "2B"
		std::vector<smash4_online::FighterSavedLoadoutPreset> cssLoadoutPresets;
		bool roomRulesCasualBtnHovered = false;  // Hover highlight for screen-matched Casual & Special button in RuleViewRuleScene

		// Offline Local Smash (Normal 1P-4P, Melee8 1P-4P) & Training Mode (1P) CSS Mii Specials state
		// (strictly separate from online CSS state; zero online chrome or hooks bleed into offline play)
		enum class OfflineCssSceneKind : uint8_t
		{
			None = 0,
			Normal = 1,   // CharacterSelectNormalScene (4P Local Smash)
			Melee8 = 2,   // CharacterSelectMelee8Scene (8P Local Smash, local slots 0..3)
			Training = 3, // CharacterSelectTrainingScene (Training Mode, slot 0)
		};
		struct OfflineCssMiiSpecialsHudSlot
		{
			bool visible = false;
			bool pickerOpen = false;
			bool badgeHovered = false;
			uint8_t miiClass = 0u;          // 0=Brawler, 1=Swordfighter, 2=Gunner
			int panelSlot = 0;              // 0..3
			float panelCenterNormX = -1.0f; // Live Lumen card center X / 1920.0f when available, else < 0
			std::array<uint8_t, 4> specials{ 0u, 0u, 0u, 0u };
			uint8_t focusedSlot = 0u;       // 0..3 active row inside card-bound picker
		};
		OfflineCssSceneKind offlineCssSceneKind = OfflineCssSceneKind::None;
		bool offlineCssMiiSpecialsHasTeamFlag = false;
		std::array<OfflineCssMiiSpecialsHudSlot, 4> offlineCssMiiSpecials{};
	};
	using OfflineCssSceneKind = OverlayHudState::OfflineCssSceneKind;
	using OfflineCssMiiSpecialsHudSlot = OverlayHudState::OfflineCssMiiSpecialsHudSlot;
	inline constexpr size_t kMaxOfflineMiiSpecialsSlots = 4u;
	// Verified USA Update v304 cross_f.rpx primary scene vtables stored at cssThis + 0x54.
	inline constexpr uint32_t kVaVtableCssNormal = 0x100088B8u;
	inline constexpr uint32_t kVaVtableCssMelee8 = 0x10008694u;
	inline constexpr uint32_t kVaVtableCssTraining = 0x1000B188u;
	OverlayHudState GetOverlayHudState();

	// Render-thread-safe UI events enqueued by mouse clicks/hover and drained on the 60 Hz PPC CSS thread.
	enum class CssMiiSpecialsUiEventKind : uint8_t
	{
		ToggleOpen = 0, // Click on [Wrench 2122] badge
		Close = 1,      // Click outside open card-bound picker
		SelectRow = 2,  // Focus row 0..3 inside open picker
		CycleRow = 3,   // Cycle move 1 <-> 2 <-> 3 on row 0..3 (delta -1 / +1)
		HoverTick = 4,  // Play subtle native hover tick SFX on mouse hover-enter
		SelectTab = 5,  // Switch all-fighter loadout editor tab (0=Specials, 1=Equipment, 2=Presets)
		AdjustStat = 6, // Adjust Atk/Def/Spd (rowIdx 0..2, delta +/-10)
		CycleBonus = 7, // Cycle equipment bonus slot (rowIdx 0..2, delta -1/+1)
		LoadPreset = 8, // Apply saved fighter preset at rowIdx
		SavePreset = 9, // Save current fighter loadout as a named preset
		DeletePreset = 10, // Delete saved fighter preset at rowIdx
		ResetDefault = 11, // Reset current fighter specials/equipment to neutral 1111 / 0/0/0
	};

	bool EnqueueCssMiiSpecialsUiEvent(CssMiiSpecialsUiEventKind kind, uint8_t rowIdx = 0u, int delta = 0) noexcept;
	bool EnqueueOfflineCssMiiSpecialsUiEvent(int slotIdx, CssMiiSpecialsUiEventKind kind, uint8_t rowIdx = 0u, int delta = 0) noexcept;
	void RequestOpenRoomCasualRulesModal() noexcept;
	void SetRoomRulesCasualButtonHovered(bool hovered) noexcept;
	void SetRoomRulesModalCursor(int row) noexcept;

	// Handles direct slot cycling click on row (0..3) of the live CSS Mii Specials UI.
	// Strictly no-op when locked/READY, unplaced, non-Mii, non-CSS, or while rollback is active.
	bool HandleCssMiiSpecialsClick(uint8_t slotIdx, int delta) noexcept;

	// Official Super Smash Bros. for Wii U (USA) retail English Mii Fighter special move names
	// indexed by [miiClass 0..2][specialSlot 0..3][moveIdx 0..2] (36 total moves).
	inline constexpr const char* CssMiiSpecialMoveName(uint8_t miiClass,
	                                                   uint8_t specialSlot,
	                                                   uint8_t moveIdx) noexcept
	{
		constexpr const char* kRetailMoveNames[3][4][3] = {
			// 0: Mii Brawler
			{
				{ "Shot Put", "Ultimate Uppercut", "Exploding Side Kick" },
				{ "Onslaught", "Burning Dropkick", "Headache Maker" },
				{ "Soaring Axe Kick", "Helicopter Kick", "Piston Punch" },
				{ "Head-On Assault", "Feint Jump", "Foot Flurry" },
			},
			// 1: Mii Swordfighter
			{
				{ "Gale Strike", "Shuriken of Light", "Blurring Blade" },
				{ "Airborne Assault", "Slash Launcher", "Chakram" },
				{ "Stone Scabbard", "Skyward Slash Dash", "Hero's Spin" },
				{ "Blade Counter", "Reversal Slash", "Power Thrust" },
			},
			// 2: Mii Gunner
			{
				{ "Charge Blast", "Laser Blaze", "Grenade Launch" },
				{ "Flame Pillar", "Stealth Burst", "Gunner Missile" },
				{ "Lunar Launch", "Cannon Uppercut", "Arm Rocket" },
				{ "Echo Reflector", "Bomb Drop", "Absorbing Vortex" },
			},
		};
		const uint8_t cls = (miiClass <= 2u) ? miiClass : 0u;
		const uint8_t slot = (specialSlot < 4u) ? specialSlot : 0u;
		const uint8_t idx = (moveIdx <= 2u) ? moveIdx : 0u;
		return kRetailMoveNames[cls][slot][idx];
	}

	inline constexpr bool ShouldShowCssMiiSpecialsPill(bool onOnlineCss,
	                                                   bool cssSceneVisible,
	                                                   bool inPracticeQueue,
	                                                   bool inMatchNet,
	                                                   bool sssSceneLive,
	                                                   CodePromptKind codePrompt,
	                                                   float bootCurtainAlpha,
	                                                   bool localCoinPlaced,
	                                                   uint8_t localFighterId,
	                                                   bool localSittingOut,
	                                                   bool subWidgetOpen) noexcept
	{
		if (!onOnlineCss || !cssSceneVisible || inPracticeQueue || inMatchNet || sssSceneLive)
			return false;
		if (codePrompt != CodePromptKind::None || bootCurtainAlpha > 0.05f)
			return false;
		if (!localCoinPlaced || localSittingOut || subWidgetOpen)
			return false;
		return IsMiiUiFighter(localFighterId);
	}

	// Single-source-of-truth input gate shared by PPC controller router and PPC-thread UI event drain.
	inline constexpr bool CanProcessCssMiiSpecialsInput(bool onOnlineCss,
	                                                    bool cssSceneVisible,
	                                                    bool bootCurtainActive,
	                                                    bool locked,
	                                                    bool localSittingOut,
	                                                    uint8_t slotKind,
	                                                    bool localCoinPlaced,
	                                                    uint8_t localFighterId,
	                                                    CodePromptKind codePrompt,
	                                                    bool quickChatOpen,
	                                                    bool subWidgetOpen,
	                                                    bool rollbackActive,
	                                                    bool rollbackResimulating) noexcept
	{
		if (!onOnlineCss || !cssSceneVisible || bootCurtainActive || locked || localSittingOut)
			return false;
		if (codePrompt != CodePromptKind::None || quickChatOpen || subWidgetOpen)
			return false;
		if (rollbackActive || rollbackResimulating)
			return false;
		if (slotKind != 2u || !localCoinPlaced)
			return false;
		return IsMiiUiFighter(localFighterId);
	}

	// Classifies an offline CSS scene from its retail USA v304 primary vtable (cssThis + 0x54)
	// when available, falling back to scene name when vtable == 0 (unit tests).
	// Strictly rejects all other CSS subclasses (Classic, All-Star, Stadium, Smash Tour, etc.)
	// and non-CSS scenes.
	inline constexpr OfflineCssSceneKind ClassifyOfflineCssScene(
		std::string_view sceneName,
		uint32_t cssVtable = 0u) noexcept
	{
		if (cssVtable != 0u)
		{
			if (cssVtable == kVaVtableCssNormal)
				return OfflineCssSceneKind::Normal;
			if (cssVtable == kVaVtableCssMelee8)
				return OfflineCssSceneKind::Melee8;
			if (cssVtable == kVaVtableCssTraining)
				return OfflineCssSceneKind::Training;
			return OfflineCssSceneKind::None;
		}
		if (sceneName == "CharacterSelectNormalScene")
			return OfflineCssSceneKind::Normal;
		if (sceneName == "CharacterSelectMelee8Scene")
			return OfflineCssSceneKind::Melee8;
		if (sceneName == "CharacterSelectTrainingScene")
			return OfflineCssSceneKind::Training;
		return OfflineCssSceneKind::None;
	}

	// Returns true when a SceneManager transition leaves the Offline Local Smash / Training Mode
	// loop (CSS <-> Rules <-> StageSelect <-> Melee/Training <-> Result) and therefore MUST reset
	// all cached offline Mii Specials overrides so stale specials never leak into Main Menu,
	// Event Match, Master/Crazy Orders, Mii Fighter Test, Stage Builder, Smash Tour, or Online.
	inline constexpr bool ShouldResetOfflineCssMiiSpecialsOnSceneChange(
		std::string_view targetScene) noexcept
	{
		if (targetScene.empty())
			return false;
		const bool keepInOfflineLoop =
			targetScene == "CharacterSelectNormalScene" ||
			targetScene == "CharacterSelectMelee8Scene" ||
			targetScene == "CharacterSelectTrainingScene" ||
			targetScene == "MeleeLocalSequenceScene" ||
			targetScene == "SingleTrainingSeqCtrlScene" ||
			targetScene == "StageSelectScene" ||
			targetScene == "MeleeScene" ||
			targetScene == "TrainingScene" ||
			targetScene == "MeleeViewResultScene" ||
			targetScene == "ResultScene" ||
			targetScene == "MeleeViewClearGetterScene" ||
			targetScene == "RuleSequenceScene" ||
			targetScene == "RuleViewRuleScene" ||
			targetScene == "RuleViewRuleSpScene" ||
			targetScene == "RuleViewItemSwitchScene" ||
			targetScene == "RuleViewStageSwitchScene";
		return !keepInOfflineLoop;
	}

	inline constexpr int MaxOfflineMiiSpecialsSlots(OfflineCssSceneKind kind) noexcept
	{
		switch (kind)
		{
		case OfflineCssSceneKind::Normal:
		case OfflineCssSceneKind::Melee8:
			return 4;
		case OfflineCssSceneKind::Training:
			return 1;
		case OfflineCssSceneKind::None:
		default:
			return 0;
		}
	}

	inline constexpr bool ShouldShowOfflineCssMiiSpecialsPill(OfflineCssSceneKind sceneKind,
	                                                          int slotIdx,
	                                                          bool onlineCssSession,
	                                                          bool inMeleeScene,
	                                                          bool inRuleFlow,
	                                                          bool nativePopupOpen,
	                                                          CodePromptKind codePrompt,
	                                                          uint8_t slotKind,
	                                                          bool coinPlaced,
	                                                          uint8_t fighterId,
	                                                          bool subDialogOpen) noexcept
	{
		if (onlineCssSession || sceneKind == OfflineCssSceneKind::None)
			return false;
		if (slotIdx < 0 || slotIdx >= MaxOfflineMiiSpecialsSlots(sceneKind))
			return false;
		if (inMeleeScene || inRuleFlow || nativePopupOpen || codePrompt != CodePromptKind::None)
			return false;
		if (slotKind != 2u || !coinPlaced || subDialogOpen)
			return false;
		return IsMiiUiFighter(fighterId);
	}

	inline constexpr bool CanProcessOfflineCssMiiSpecialsInput(OfflineCssSceneKind sceneKind,
	                                                           int slotIdx,
	                                                           bool onlineCssSession,
	                                                           bool inMeleeScene,
	                                                           bool inRuleFlow,
	                                                           bool nativePopupOpen,
	                                                           CodePromptKind codePrompt,
	                                                           uint8_t slotKind,
	                                                           bool coinPlaced,
	                                                           uint8_t fighterId,
	                                                           bool subDialogOpen,
	                                                           bool rollbackActive,
	                                                           bool rollbackResimulating) noexcept
	{
		if (rollbackActive || rollbackResimulating)
			return false;
		return ShouldShowOfflineCssMiiSpecialsPill(
			sceneKind, slotIdx, onlineCssSession, inMeleeScene, inRuleFlow,
			nativePopupOpen, codePrompt, slotKind, coinPlaced, fighterId, subDialogOpen);
	}

	// Offline/Training READY TO FIGHT! banner suppression gate: strictly hides the banner while
	// ANY local player's Mii Specials picker is open on an eligible offline CSS scene, and never
	// interferes with online CSS or non-CSS scenes.
	inline constexpr bool ShouldHideOfflineCssReadyBanner(bool onlineCssSession,
	                                                      OfflineCssSceneKind sceneKind,
	                                                      bool anyOfflinePickerOpen) noexcept
	{
		return !onlineCssSession &&
		       sceneKind != OfflineCssSceneKind::None &&
		       anyOfflinePickerOpen;
	}

	// Writes an active offline/Training Mii Specials override into a single MatchPlayerSetup slot
	// buffer (0x10472888 + slot * 0x3A0) strictly when the slot is an active Human Mii Fighter
	// matching the override's Mii class (1=Brawler, 2=Swordfighter, 3=Gunner). Never touches CPU,
	// Absent, non-Mii fighters, equipment/stats, or system_data.bin.
	inline bool ApplyOfflineMiiSpecialsToMatchPlayerBuf(
		uint8_t* mpSlot,
		size_t stride,
		const smash4_online::CssMiiSpecialsOverride& ov) noexcept
	{
		if (mpSlot == nullptr || stride < (smash4_online::guest_layout::kMpCustomSpecialsOff + 4u))
			return false;
		if (!ov.active || !IsMiiUiFighter(ov.fighter_id))
			return false;
		const uint8_t playerType = mpSlot[smash4_online::guest_layout::kMpPlayerTypeOff];
		const uint8_t cssFid = mpSlot[smash4_online::guest_layout::kMpCssFighterRawOff];
		const uint8_t isMii = mpSlot[smash4_online::guest_layout::kMpIsMiiOff];
		if (playerType != smash4_online::guest_layout::kMpTypeHuman ||
		    isMii == 0u ||
		    cssFid != ov.fighter_id)
		{
			return false;
		}
		const auto clamped = smash4_online::clamp_mii_specials(ov.specials);
		for (size_t i = 0u; i < 4u; ++i)
			mpSlot[smash4_online::guest_layout::kMpCustomSpecialsOff + i] = clamped[i];
		return true;
	}

	// Applies active offline/Training Mii Specials overrides across a full MatchPlayerSetup table
	// (up to 8 entries) by matching each entry's retail CSS port index (mpSlot[kMpPortIndexOff],
	// written by BuildMatchFromCSS 0x03012D34 from CssSlotEntry+0x98). Handles both contiguous
	// (P1+P2) and packed non-contiguous layouts (e.g. P1 + P3 with P2 empty in 4P/8P Local Smash).
	inline uint32_t ApplyOfflineMiiSpecialsToMatchPlayerTable(
		uint8_t* mpTable,
		size_t entryCount,
		size_t stride,
		const std::array<smash4_online::CssMiiSpecialsOverride, kMaxOfflineMiiSpecialsSlots>& overrides) noexcept
	{
		if (mpTable == nullptr || stride < (smash4_online::guest_layout::kMpCustomSpecialsOff + 4u))
			return 0u;
		uint32_t applied = 0u;
		for (size_t mpIdx = 0u; mpIdx < entryCount; ++mpIdx)
		{
			uint8_t* mpSlot = mpTable + mpIdx * stride;
			const uint8_t cssPort = mpSlot[smash4_online::guest_layout::kMpPortIndexOff];
			if (cssPort >= kMaxOfflineMiiSpecialsSlots)
				continue;
			if (ApplyOfflineMiiSpecialsToMatchPlayerBuf(mpSlot, stride, overrides[cssPort]))
				++applied;
		}
		return applied;
	}

	// Canonical Smash4InputRouter button bit masks used by CssMiiSpecialsPickerState.
	inline constexpr uint32_t kCssMiiPickerBtnA     = 0x8000u;
	inline constexpr uint32_t kCssMiiPickerBtnB     = 0x4000u;
	inline constexpr uint32_t kCssMiiPickerBtnLeft  = 0x0800u;
	inline constexpr uint32_t kCssMiiPickerBtnRight = 0x0400u;
	inline constexpr uint32_t kCssMiiPickerBtnUp    = 0x0200u;
	inline constexpr uint32_t kCssMiiPickerBtnDown  = 0x0100u;
	inline constexpr uint32_t kCssMiiPickerBtnZR    = 0x0040u;
	inline constexpr uint32_t kCssMiiPickerBtnPlus  = 0x0008u;
	inline constexpr uint32_t kCssMiiPickerDpadMask =
		kCssMiiPickerBtnLeft | kCssMiiPickerBtnRight | kCssMiiPickerBtnUp | kCssMiiPickerBtnDown;

	// Returns true when FilterCanonicalMenuInput must advance past the CSS entry gate into
	// edge tracking and modal/native-rule routing (including RuleViewRuleScene where onCss=false).
	inline constexpr bool ShouldRouteCanonicalInputPastCssGate(
		bool onCss,
		bool inNativeRuleFlow,
		CodePromptKind prompt) noexcept
	{
		return onCss || inNativeRuleFlow || (prompt != CodePromptKind::None);
	}

	// Tracks host edits made inside the in-room Casual & Special Rules modal while native
	// RuleViewRuleScene is open so retail RuleViewRuleScene::exit_scene cannot silently revert
	// Custom Fighters, SD Penalty, Score Display, or Damage Gauge back to stale widget state.
	struct NativeRuleModalEditTracker
	{
		bool customFightersEdited = false;
		uint8_t customFightersGuestAtEdit = 0u;
		bool sdPenaltyEdited = false;
		uint8_t sdPenaltyGuestAtEdit = 0xFFu;
		bool scoreDisplayEdited = false;
		uint8_t scoreDisplayGuestAtEdit = 0u;
		bool damageGaugeEdited = false;
		uint8_t damageGaugeGuestAtEdit = 1u;

		constexpr void Reset() noexcept
		{
			customFightersEdited = false;
			customFightersGuestAtEdit = 0u;
			sdPenaltyEdited = false;
			sdPenaltyGuestAtEdit = 0xFFu;
			scoreDisplayEdited = false;
			scoreDisplayGuestAtEdit = 0u;
			damageGaugeEdited = false;
			damageGaugeGuestAtEdit = 1u;
		}

		constexpr void RecordCustomFightersEdit(uint8_t guestByteBeforeEdit) noexcept
		{
			if (!customFightersEdited)
			{
				customFightersEdited = true;
				customFightersGuestAtEdit = guestByteBeforeEdit;
			}
		}

		constexpr void RecordSdPenaltyEdit(uint8_t guestByteBeforeEdit) noexcept
		{
			if (!sdPenaltyEdited)
			{
				sdPenaltyEdited = true;
				sdPenaltyGuestAtEdit = guestByteBeforeEdit;
			}
		}

		constexpr void RecordScoreDisplayEdit(uint8_t guestByteBeforeEdit) noexcept
		{
			if (!scoreDisplayEdited)
			{
				scoreDisplayEdited = true;
				scoreDisplayGuestAtEdit = guestByteBeforeEdit;
			}
		}

		constexpr void RecordDamageGaugeEdit(uint8_t guestByteBeforeEdit) noexcept
		{
			if (!damageGaugeEdited)
			{
				damageGaugeEdited = true;
				damageGaugeGuestAtEdit = guestByteBeforeEdit;
			}
		}

		constexpr void ResolveExitValues(uint8_t liveCustomByte,
		                                 uint8_t liveSdByte,
		                                 uint8_t liveScoreByte,
		                                 uint8_t liveDamageGaugeByte,
		                                 bool& ioCustomFighters,
		                                 bool& ioSdPenalty2,
		                                 bool& ioScoreDisplay,
		                                 bool& ioDamageGauge) const noexcept
		{
			if (!customFightersEdited || liveCustomByte != customFightersGuestAtEdit)
				ioCustomFighters = (liveCustomByte != 0u);
			if (!sdPenaltyEdited || liveSdByte != sdPenaltyGuestAtEdit)
				ioSdPenalty2 = (liveSdByte == 0xFEu);
			if (!scoreDisplayEdited || liveScoreByte != scoreDisplayGuestAtEdit)
				ioScoreDisplay = (liveScoreByte != 0u);
			if (!damageGaugeEdited || liveDamageGaugeByte != damageGaugeGuestAtEdit)
				ioDamageGauge = (liveDamageGaugeByte != 0u);
		}
	};

	// Retail Smash 4 Wii U Lumen CSS canvas dimensions (matching PanelMgr & Cursor stateObj+0x78/+0x7C).
	inline constexpr float kCssLumenCanvasWidth = 1920.0f;
	inline constexpr float kCssLumenCanvasHeight = 1080.0f;

	struct CssMiiSpecialsRect
	{
		float x0 = 0.0f;
		float y0 = 0.0f;
		float x1 = 0.0f;
		float y1 = 0.0f;

		constexpr float Width() const noexcept { return x1 - x0; }
		constexpr float Height() const noexcept { return y1 - y0; }
		constexpr bool Contains(float px, float py, float pad = 0.0f) const noexcept
		{
			return px >= (x0 - pad) && px <= (x1 + pad) &&
			       py >= (y0 - pad) && py <= (y1 + pad);
		}
		constexpr bool Overlaps(const CssMiiSpecialsRect& other, float pad = 0.0f) const noexcept
		{
			return (x0 - pad) < other.x1 && (x1 + pad) > other.x0 &&
			       (y0 - pad) < other.y1 && (y1 + pad) > other.y0;
		}
	};

	struct CssMiiSpecialsRowLayout
	{
		CssMiiSpecialsRect rowRect{};
		CssMiiSpecialsRect leftArrowRect{};
		CssMiiSpecialsRect rightArrowRect{};
	};

	struct CssMiiSpecialsLayout
	{
		CssMiiSpecialsRect cardRect{};        // Full retail CSS card face bounds (portrait + tag bar, excluding right drop-shadow)
		CssMiiSpecialsRect portraitRect{};    // Portrait frame strictly above the Tag bar divider
		CssMiiSpecialsRect badgeRect{};       // Idle interactive [Wrench 2122] badge (top-left in 1v1/FFA; top-center in Teams/2v2)
		CssMiiSpecialsRect badgeLockedRect{}; // Compact [2122] locked readout (no wrench cue, same anchor as badgeRect)
		CssMiiSpecialsRect openBadgeRect{};   // Live [Wrench 2122] header badge while 4-row picker is open (identical to badgeRect)
		CssMiiSpecialsRect pickerRect{};      // Card-bound 4-row picker symmetrically inset inside portrait frame
		std::array<CssMiiSpecialsRowLayout, 4> rows{};
	};

	// Returns true whenever retail Smash 4 renders the top-left "Red Team" / "Blue Team" / "Green Team"
	// clickable ribbon on CSS cards (Teams/Random/Rainbow Rooms or 2v2 Unranked party/queue).
	inline constexpr bool CssHasTopLeftTeamFlag(
		bool inRoomMode,
		BrawlOnlineCore::RoomTeamsMode roomTeamsMode,
		bool inTwosPartyMode,
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked) noexcept
	{
		if (inRoomMode)
			return roomTeamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa;
		return inTwosPartyMode || (searchMode == BrawlOnlineCore::SearchMode::Twos);
	}

	// Retail Smash 4 CSS top-left "Red Team" / "Blue Team" / "Green Team" clickable ribbon bounds
	// calibrated against live 4P Teams CSS captures (covers visual ribbon + bottom-left diagonal tail/shadow).
	inline constexpr CssMiiSpecialsRect ComputeCssNativeTeamFlagRect(
		bool inRoomMode,
		int panelSlot,
		float gx,
		float gy,
		float gw,
		float gh,
		float sc) noexcept
	{
		constexpr float kCardBaseX0 = 0.0320f;
		constexpr float kCardWidthNorm = 0.2210f;
		constexpr float kCard1v1P2X0 = 0.7380f;
		constexpr float kCard4pStride = 0.2354f;
		constexpr float kPortraitTopNorm = 0.5935f;

		float normX0 = kCardBaseX0;
		if (!inRoomMode)
		{
			normX0 = (panelSlot == 1) ? kCard1v1P2X0 : kCardBaseX0;
		}
		else
		{
			const int clampedSlot = (panelSlot < 0) ? 0 : ((panelSlot > 3) ? 3 : panelSlot);
			normX0 = kCardBaseX0 + static_cast<float>(clampedSlot) * kCard4pStride;
		}

		const float cardX0 = gx + normX0 * gw;
		const float cardW = kCardWidthNorm * gw;
		const float portraitY0 = gy + kPortraitTopNorm * gh;
		return {
			cardX0,
			portraitY0 - 4.0f * sc,
			cardX0 + cardW * 0.315f,
			portraitY0 + 46.0f * sc
		};
	}

	// Pure retail Smash 4 CSS card-bound geometry for 1v1 (2-panel), 2v2 Teams, and 4-panel Room CSS.
	// Calibrated directly against 1920x1080, 1280x720, and 4P Teams retail Smash 4 Wii U CSS captures:
	// - Visible card face width = 0.2210*gw (from left black border at 0.0320 to right black border inner
	//   edge at 0.2530, excluding the ~10px right drop-shadow so pickerRect centers symmetrically inside
	//   the red card face with zero right-edge overhang); 1v1 cards sit at x=0.0320 (P1) and x=0.7380 (P2);
	//   4-panel cards sit at x=0.0320 + slot*0.2354.
	// - Portrait frame spans y=0.5935 (below READY TO FIGHT!) to y=0.8574 (Tag bar divider).
	// - When hasTeamFlagTopLeft == false (1v1 / FFA Room): [Wrench 2122] badge sits in the top-left
	//   corner of the card, clear of Mii face/chest/arm cannon, top-right P1 + costume ring, and nameplate.
	// - When hasTeamFlagTopLeft == true (Teams Room / 2v2 Unranked): idle, locked, AND open badges share
	//   ONE fixed non-face anchor in the top-center slot between the native "Red Team" / "Blue Team"
	//   ribbon and top-right P1..P4 emblem (above the Mii's eyebrows/eyes, zero teleport on open/close,
	//   and strictly clear of teamFlag even with the +8px Lumen hit-test margin).
	// - Open 4-row picker sits symmetrically inset inside the card interior, cleanly below the native
	//   team ribbon tail in Teams/2v2 (portraitY0 + 55*sc) and strictly above the bottom Tag bar divider.
	inline constexpr CssMiiSpecialsLayout ComputeCssMiiSpecialsLayout(
		bool inRoomMode,
		int panelSlot,
		float gx,
		float gy,
		float gw,
		float gh,
		float sc,
		bool hasTeamFlagTopLeft = false) noexcept
	{
		constexpr float kCardBaseX0 = 0.0320f;
		constexpr float kCardWidthNorm = 0.2210f;
		constexpr float kCard1v1P2X0 = 0.7380f;
		constexpr float kCard4pStride = 0.2354f;
		constexpr float kPortraitTopNorm = 0.5935f;
		constexpr float kPortraitBottomNorm = 0.8574f;
		constexpr float kCardBottomNorm = 0.9685f;

		float normX0 = kCardBaseX0;
		if (!inRoomMode)
		{
			normX0 = (panelSlot == 1) ? kCard1v1P2X0 : kCardBaseX0;
		}
		else
		{
			const int clampedSlot = (panelSlot < 0) ? 0 : ((panelSlot > 3) ? 3 : panelSlot);
			normX0 = kCardBaseX0 + static_cast<float>(clampedSlot) * kCard4pStride;
		}

		const float cardX0 = gx + normX0 * gw;
		const float cardX1 = gx + (normX0 + kCardWidthNorm) * gw;
		const float cardW = cardX1 - cardX0;
		const float portraitY0 = gy + kPortraitTopNorm * gh;
		const float portraitY1 = gy + kPortraitBottomNorm * gh;
		const float cardY1 = gy + kCardBottomNorm * gh;

		// Compact [Wrench 2122] badge: top-left in 1v1/FFA, or fixed top-center slot between native
		// Team ribbon and P1..P4 in Teams/2v2 (identical idle & open rect - zero teleport, zero face overlap).
		const float badgeH = 26.0f * sc;
		const float rawBadgeW = 82.0f * sc;
		const float maxBadgeW = cardW * 0.31f;
		const float badgeW = (rawBadgeW < maxBadgeW) ? rawBadgeW : maxBadgeW;
		const float rawLockedW = 60.0f * sc;
		const float maxLockedW = cardW * 0.24f;
		const float lockedW = (rawLockedW < maxLockedW) ? rawLockedW : maxLockedW;

		const float badgeX0 = hasTeamFlagTopLeft
			? (cardX0 + (cardW - badgeW) * 0.5f)
			: (cardX0 + 7.0f * sc);
		const float badgeY0 = hasTeamFlagTopLeft
			? (portraitY0 + 7.0f * sc)
			: (portraitY0 + 6.0f * sc);
		const float lockedX0 = hasTeamFlagTopLeft
			? (cardX0 + (cardW - lockedW) * 0.5f)
			: badgeX0;

		// Card-bound 4-row picker symmetrically inset inside the card interior (~5px red card margin
		// on both left and right strictly inside the black card outline), cleanly below the native
		// team ribbon tail in Teams/2v2 and strictly above the bottom Tag bar divider.
		const float pickerInsetX = 8.0f * sc;
		const float pickerX0 = cardX0 + pickerInsetX;
		const float pickerX1 = cardX1 - pickerInsetX;
		const float pickerY0 = hasTeamFlagTopLeft
			? (portraitY0 + 55.0f * sc)
			: (badgeY0 + badgeH + 3.0f * sc);
		const float pickerY1 = portraitY1 - 2.0f * sc;

		CssMiiSpecialsLayout out{};
		out.cardRect = { cardX0, portraitY0, cardX1, cardY1 };
		out.portraitRect = { cardX0, portraitY0, cardX1, portraitY1 };
		out.badgeRect = { badgeX0, badgeY0, badgeX0 + badgeW, badgeY0 + badgeH };
		out.badgeLockedRect = { lockedX0, badgeY0, lockedX0 + lockedW, badgeY0 + badgeH };
		out.openBadgeRect = out.badgeRect;
		out.pickerRect = { pickerX0, pickerY0, pickerX1, pickerY1 };

		const float padX = 5.0f * sc;
		const float padY = 4.5f * sc;
		const float rowGap = 3.0f * sc;
		const float pickerH = pickerY1 - pickerY0;
		const float rowH = (pickerH - 2.0f * padY - 3.0f * rowGap) * 0.25f;
		const float rx0 = pickerX0 + padX;
		const float rx1 = pickerX1 - padX;
		const float dirColW = 34.0f * sc;
		const float arrowW = 18.0f * sc;

		for (size_t r = 0u; r < 4u; ++r)
		{
			const float ry0 = pickerY0 + padY + static_cast<float>(r) * (rowH + rowGap);
			const float ry1 = ry0 + rowH;
			const float leftAx0 = rx0 + dirColW;
			const float leftAx1 = leftAx0 + arrowW;
			const float rightAx1 = rx1 - 2.0f * sc;
			const float rightAx0 = rightAx1 - arrowW;
			out.rows[r].rowRect = { rx0, ry0, rx1, ry1 };
			out.rows[r].leftArrowRect = { leftAx0, ry0 + 2.0f * sc, leftAx1, ry1 - 2.0f * sc };
			out.rows[r].rightArrowRect = { rightAx0, ry0 + 2.0f * sc, rightAx1, ry1 - 2.0f * sc };
		}
		return out;
	}

	// Hit-tests Smash 4's native CSS hand cursor position (1920x1080 Lumen canvas) against the
	// local player's [Wrench 2122] badge with an ergonomic +8px (@1080p) hand-tip margin.
	// In Teams/2v2 CSS, strictly excludes the native top-left team-flag rect so HookCssTeamFlagClick
	// is 100% unobstructed.
	inline bool HitTestCssMiiSpecialsBadgeByLumenCursor(
		bool inRoomMode,
		int panelSlot,
		float lumenX,
		float lumenY,
		bool hasTeamFlagTopLeft = false) noexcept
	{
		if (!std::isfinite(lumenX) || !std::isfinite(lumenY))
			return false;
		if ((std::fabs(lumenX) < 0.5f && std::fabs(lumenY) < 0.5f) ||
		    lumenX < 0.0f || lumenX > kCssLumenCanvasWidth ||
		    lumenY < 0.0f || lumenY > kCssLumenCanvasHeight)
		{
			return false;
		}
		if (hasTeamFlagTopLeft)
		{
			const auto teamFlag = ComputeCssNativeTeamFlagRect(
				inRoomMode, panelSlot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight, 1.5f);
			if (teamFlag.Contains(lumenX, lumenY))
				return false;
		}
		const auto layout = ComputeCssMiiSpecialsLayout(
			inRoomMode, panelSlot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight, 1.5f, hasTeamFlagTopLeft);
		return layout.badgeRect.Contains(lumenX, lumenY, 8.0f);
	}

	// Card-bound Mii Specials geometry for Offline Local Smash (4P Normal, 8P Melee8 slots 0..3)
	// and Training Mode (slot 0). Reuses the exact calibrated 4-panel Normal geometry for Normal CSS,
	// anchors Training Mode cleanly on the live Lumen card center (CursorManager + 0x54) with a
	// centered-left fallback, and gives Melee8's narrow 8-panel cards a legible clamped picker width.
	inline CssMiiSpecialsLayout ComputeOfflineCssMiiSpecialsLayout(
		OfflineCssSceneKind sceneKind,
		int panelSlot,
		float gx,
		float gy,
		float gw,
		float gh,
		float sc,
		bool hasTeamFlagTopLeft = false,
		float panelCenterNormX = -1.0f) noexcept
	{
		const int clampedSlot = (panelSlot < 0) ? 0 : ((panelSlot > 3) ? 3 : panelSlot);
		const bool effectiveTeamFlag = (sceneKind != OfflineCssSceneKind::Training) && hasTeamFlagTopLeft;

		if (sceneKind == OfflineCssSceneKind::Normal)
		{
			return ComputeCssMiiSpecialsLayout(
				/*inRoomMode=*/true, clampedSlot, gx, gy, gw, gh, sc, effectiveTeamFlag);
		}

		constexpr float kCardWidth4pNorm = 0.2210f;
		constexpr float kCardWidth8pNorm = 0.1110f;
		constexpr float kCardBaseX0Norm = 0.0320f;
		constexpr float kCard8pStrideNorm = 0.1177f;
		constexpr float kTrainingDefaultX0Norm = 0.2674f;
		constexpr float kPortraitTopNorm = 0.5935f;
		constexpr float kPortraitBottomNorm = 0.8574f;
		constexpr float kCardBottomNorm = 0.9685f;

		const bool isMelee8 = (sceneKind == OfflineCssSceneKind::Melee8);
		const float cardWidthNorm = isMelee8 ? kCardWidth8pNorm : kCardWidth4pNorm;
		const bool hasLiveCenter = std::isfinite(panelCenterNormX) &&
			panelCenterNormX >= 0.04f && panelCenterNormX <= 0.96f;

		float normX0 = isMelee8
			? (kCardBaseX0Norm + static_cast<float>(clampedSlot) * kCard8pStrideNorm)
			: kTrainingDefaultX0Norm;
		if (hasLiveCenter)
		{
			normX0 = std::clamp(panelCenterNormX - cardWidthNorm * 0.5f, 0.01f, 0.99f - cardWidthNorm);
		}

		const float cardX0 = gx + normX0 * gw;
		const float cardX1 = gx + (normX0 + cardWidthNorm) * gw;
		const float cardW = cardX1 - cardX0;
		const float portraitY0 = gy + kPortraitTopNorm * gh;
		const float portraitY1 = gy + kPortraitBottomNorm * gh;
		const float cardY1 = gy + kCardBottomNorm * gh;

		const float badgeH = 26.0f * sc;
		const float rawBadgeW = 82.0f * sc;
		const float maxBadgeW = cardW * (isMelee8 ? 0.78f : 0.31f);
		const float badgeW = (rawBadgeW < maxBadgeW) ? rawBadgeW : maxBadgeW;
		const float rawLockedW = 60.0f * sc;
		const float maxLockedW = cardW * (isMelee8 ? 0.62f : 0.24f);
		const float lockedW = (rawLockedW < maxLockedW) ? rawLockedW : maxLockedW;

		const float badgeX0 = (effectiveTeamFlag || isMelee8)
			? (cardX0 + (cardW - badgeW) * 0.5f)
			: (cardX0 + 7.0f * sc);
		const float badgeY0 = effectiveTeamFlag
			? (portraitY0 + (isMelee8 ? 34.0f : 7.0f) * sc)
			: (portraitY0 + 6.0f * sc);
		const float lockedX0 = (effectiveTeamFlag || isMelee8)
			? (cardX0 + (cardW - lockedW) * 0.5f)
			: badgeX0;

		float pickerX0 = cardX0 + 8.0f * sc;
		float pickerX1 = cardX1 - 8.0f * sc;
		if (isMelee8)
		{
			const float minPickerW = 310.0f * sc;
			if ((pickerX1 - pickerX0) < minPickerW)
			{
				const float cx = (cardX0 + cardX1) * 0.5f;
				pickerX0 = cx - minPickerW * 0.5f;
				pickerX1 = cx + minPickerW * 0.5f;
				const float minX = gx + 10.0f * sc;
				const float maxX = gx + gw - 10.0f * sc;
				if (pickerX0 < minX)
				{
					pickerX1 += (minX - pickerX0);
					pickerX0 = minX;
				}
				if (pickerX1 > maxX)
				{
					pickerX0 -= (pickerX1 - maxX);
					pickerX1 = maxX;
				}
				if (pickerX0 < minX)
					pickerX0 = minX;
			}
		}
		const float pickerY0 = effectiveTeamFlag
			? (portraitY0 + (isMelee8 ? (badgeY0 - portraitY0 + badgeH + 3.0f * sc) : 55.0f * sc))
			: (badgeY0 + badgeH + 3.0f * sc);
		const float pickerY1 = portraitY1 - 2.0f * sc;

		CssMiiSpecialsLayout out{};
		out.cardRect = { cardX0, portraitY0, cardX1, cardY1 };
		out.portraitRect = { cardX0, portraitY0, cardX1, portraitY1 };
		out.badgeRect = { badgeX0, badgeY0, badgeX0 + badgeW, badgeY0 + badgeH };
		out.badgeLockedRect = { lockedX0, badgeY0, lockedX0 + lockedW, badgeY0 + badgeH };
		out.openBadgeRect = out.badgeRect;
		out.pickerRect = { pickerX0, pickerY0, pickerX1, pickerY1 };

		const float padX = 5.0f * sc;
		const float padY = 4.5f * sc;
		const float rowGap = 3.0f * sc;
		const float pickerH = pickerY1 - pickerY0;
		const float rowH = (pickerH - 2.0f * padY - 3.0f * rowGap) * 0.25f;
		const float rx0 = pickerX0 + padX;
		const float rx1 = pickerX1 - padX;
		const float dirColW = 34.0f * sc;
		const float arrowW = 18.0f * sc;

		for (size_t r = 0u; r < 4u; ++r)
		{
			const float ry0 = pickerY0 + padY + static_cast<float>(r) * (rowH + rowGap);
			const float ry1 = ry0 + rowH;
			const float leftAx0 = rx0 + dirColW;
			const float leftAx1 = leftAx0 + arrowW;
			const float rightAx1 = rx1 - 2.0f * sc;
			const float rightAx0 = rightAx1 - arrowW;
			out.rows[r].rowRect = { rx0, ry0, rx1, ry1 };
			out.rows[r].leftArrowRect = { leftAx0, ry0 + 2.0f * sc, leftAx1, ry1 - 2.0f * sc };
			out.rows[r].rightArrowRect = { rightAx0, ry0 + 2.0f * sc, rightAx1, ry1 - 2.0f * sc };
		}
		return out;
	}

	inline bool HitTestOfflineCssMiiSpecialsBadgeByLumenCursor(
		OfflineCssSceneKind sceneKind,
		int panelSlot,
		float lumenX,
		float lumenY,
		bool hasTeamFlagTopLeft = false,
		float panelCenterNormX = -1.0f) noexcept
	{
		if (sceneKind == OfflineCssSceneKind::None ||
		    panelSlot < 0 || panelSlot >= MaxOfflineMiiSpecialsSlots(sceneKind))
		{
			return false;
		}
		if (!std::isfinite(lumenX) || !std::isfinite(lumenY))
			return false;
		if ((std::fabs(lumenX) < 0.5f && std::fabs(lumenY) < 0.5f) ||
		    lumenX < 0.0f || lumenX > kCssLumenCanvasWidth ||
		    lumenY < 0.0f || lumenY > kCssLumenCanvasHeight)
		{
			return false;
		}
		if (sceneKind == OfflineCssSceneKind::Normal && hasTeamFlagTopLeft)
		{
			const auto teamFlag = ComputeCssNativeTeamFlagRect(
				true, panelSlot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight, 1.5f);
			if (teamFlag.Contains(lumenX, lumenY))
				return false;
		}
		const auto layout = ComputeOfflineCssMiiSpecialsLayout(
			sceneKind, panelSlot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight,
			1.5f, hasTeamFlagTopLeft, panelCenterNormX);
		return layout.badgeRect.Contains(lumenX, lumenY, 8.0f);
	}

	// Bitmask of controller buttons that must be stripped from Smash 4 CSS while the Mii Specials
	// picker is closed (including on same-frame sub-polls where newFrame == false, e.g. 1000 Hz GC
	// polling): always strips D-Pad (quick-open shortcut) and strips A while hovering [Wrench 2122]
	// so multi-poll A presses never leak to Smash 4 CSS (cycling costume) before newFrame opens the picker.
	inline constexpr uint32_t ComputeCssMiiSpecialsClosedStripMask(bool cursorOverBadge) noexcept
	{
		return kCssMiiPickerDpadMask | (cursorOverBadge ? kCssMiiPickerBtnA : 0u);
	}

	// Non-colliding open/strip mask for Room All-Fighter Loadout Editor vs Mii-only CSS picker:
	// - In Room All-Fighter Loadout mode, Z/ZR (kCssMiiPickerBtnZR) opens the card-bound drawer
	//   alongside badge-hover + A, leaving D-Pad 100% free for Quick Chat with zero collision.
	// - In Mii-only 1v1/Offline mode, preserves existing D-Pad + badge-hover A trigger.
	inline constexpr uint32_t ResolveCssLoadoutClosedOpenTriggerMask(
		bool useAllFighterEditor,
		bool cursorOverBadge) noexcept
	{
		if (useAllFighterEditor)
			return kCssMiiPickerBtnZR | (cursorOverBadge ? kCssMiiPickerBtnA : 0u);
		return ComputeCssMiiSpecialsClosedStripMask(cursorOverBadge);
	}

	// Drains held modal-close frames AND the final falling-edge release bit on the exact frame the
	// player releases A/B/START after closing a modal/picker so zero release edges reach Smash 4.
	inline constexpr bool ShouldDrainModalCloseReleaseFrame(
		bool& lastFrameConsumedByModal,
		uint32_t hold,
		uint32_t release) noexcept
	{
		if (!lastFrameConsumedByModal)
			return false;
		if (hold == 0u)
		{
			lastFrameConsumedByModal = false;
			return (release != 0u);
		}
		return true;
	}

	enum class CssMiiSpecialsPickerAction : uint8_t
	{
		None = 0,
		Open = 1,
		Close = 2,
		HoverEnter = 3,
		MoveRow = 4,
		CycleMove = 5,
	};

	struct CssMiiSpecialsPickerStepResult
	{
		CssMiiSpecialsPickerAction action = CssMiiSpecialsPickerAction::None;
		bool consumedInput = false;        // True when controller input must be swallowed from CSS
		bool armCloseReleaseDrain = false; // True when closing via A/B/START so release won't bleed into CSS
		bool closedByCancelB = false;      // True when closed via B (cancel SFX), false via A/START (confirm SFX)
		uint8_t rowIdx = 0u;               // Active row 0..3
		int cycleDelta = 0;                // -1 or +1 when action == CycleMove
	};

	// Pure, single-source-of-truth state machine for the native CSS Mii Specials card-bound picker.
	// Guarantees Ready-lock immutability, fail-closed auto-close when leaving CSS/Mii/editable state,
	// clean hover-enter edge SFX, and zero-bleed open/navigate/cycle/close transitions.
	struct CssMiiSpecialsPickerState
	{
		bool open = false;
		bool handHoveredBadge = false;
		uint8_t focusedRow = 0u; // 0..3 (Neutral, Side, Up, Down)

		constexpr void Reset() noexcept
		{
			open = false;
			handHoveredBadge = false;
			focusedRow = 0u;
		}

		constexpr bool EnforceEditable(bool canEdit) noexcept
		{
			if (canEdit)
				return false;
			const bool wasOpen = open;
			open = false;
			handHoveredBadge = false;
			return wasOpen;
		}

		constexpr bool UpdateHandHover(bool canEdit, bool cursorOverBadge) noexcept
		{
			if (!canEdit || open)
			{
				handHoveredBadge = false;
				return false;
			}
			const bool entered = (!handHoveredBadge && cursorOverBadge);
			handHoveredBadge = cursorOverBadge;
			return entered;
		}

		constexpr CssMiiSpecialsPickerStepResult StepController(
			bool canEdit,
			bool cursorOverBadge,
			uint32_t edgePress,
			uint32_t dirStep,
			uint8_t currentFocusedRow) noexcept
		{
			CssMiiSpecialsPickerStepResult res{};
			if (!canEdit)
			{
				(void)EnforceEditable(false);
				return res;
			}

			focusedRow = static_cast<uint8_t>(currentFocusedRow & 3u);

			if (!open)
			{
				// Hand cursor hovering [Wrench 2122] + A opens card-bound picker cleanly.
				if (cursorOverBadge && ((edgePress & kCssMiiPickerBtnA) != 0u))
				{
					open = true;
					handHoveredBadge = false;
					res.action = CssMiiSpecialsPickerAction::Open;
					res.consumedInput = true;
					res.rowIdx = focusedRow;
					return res;
				}
				// Quick D-Pad shortcut pops the card-bound picker open immediately without dragging hand.
				if ((edgePress & kCssMiiPickerDpadMask) != 0u)
				{
					open = true;
					handHoveredBadge = false;
					res.action = CssMiiSpecialsPickerAction::Open;
					res.consumedInput = true;
					res.rowIdx = focusedRow;
					return res;
				}
				if (UpdateHandHover(true, cursorOverBadge))
				{
					res.action = CssMiiSpecialsPickerAction::HoverEnter;
					res.rowIdx = focusedRow;
				}
				return res;
			}

			// Picker is OPEN: swallow all controller inputs so CSS cursor stays parked cleanly.
			handHoveredBadge = false;
			res.consumedInput = true;
			res.rowIdx = focusedRow;

			// A / B / START closes cleanly back to portrait (with release-drain so CSS never sees button!).
			if ((edgePress & (kCssMiiPickerBtnA | kCssMiiPickerBtnB | kCssMiiPickerBtnPlus)) != 0u)
			{
				open = false;
				res.action = CssMiiSpecialsPickerAction::Close;
				res.armCloseReleaseDrain = true;
				res.closedByCancelB = ((edgePress & kCssMiiPickerBtnB) != 0u);
				return res;
			}

			// Up / Down (stick or D-Pad) moves between the 4 special rows with wrap-around.
			if ((dirStep & kCssMiiPickerBtnUp) != 0u)
			{
				focusedRow = static_cast<uint8_t>((focusedRow + 3u) & 3u);
				res.action = CssMiiSpecialsPickerAction::MoveRow;
				res.rowIdx = focusedRow;
				return res;
			}
			if ((dirStep & kCssMiiPickerBtnDown) != 0u)
			{
				focusedRow = static_cast<uint8_t>((focusedRow + 1u) & 3u);
				res.action = CssMiiSpecialsPickerAction::MoveRow;
				res.rowIdx = focusedRow;
				return res;
			}

			// Left / Right (stick or D-Pad) cycles 1 <-> 2 <-> 3 on the active row.
			if ((dirStep & kCssMiiPickerBtnLeft) != 0u)
			{
				res.action = CssMiiSpecialsPickerAction::CycleMove;
				res.rowIdx = focusedRow;
				res.cycleDelta = -1;
				return res;
			}
			if ((dirStep & kCssMiiPickerBtnRight) != 0u)
			{
				res.action = CssMiiSpecialsPickerAction::CycleMove;
				res.rowIdx = focusedRow;
				res.cycleDelta = +1;
				return res;
			}

			return res;
		}

		constexpr CssMiiSpecialsPickerStepResult StepUiEvent(
			bool canEdit,
			CssMiiSpecialsUiEventKind kind,
			uint8_t rowIdx,
			int delta,
			uint8_t currentFocusedRow) noexcept
		{
			CssMiiSpecialsPickerStepResult res{};
			if (!canEdit)
			{
				(void)EnforceEditable(false);
				return res;
			}

			focusedRow = static_cast<uint8_t>(currentFocusedRow & 3u);
			res.rowIdx = focusedRow;

			switch (kind)
			{
			case CssMiiSpecialsUiEventKind::ToggleOpen:
				if (!open)
				{
					open = true;
					handHoveredBadge = false;
					res.action = CssMiiSpecialsPickerAction::Open;
				}
				else
				{
					open = false;
					handHoveredBadge = false;
					res.action = CssMiiSpecialsPickerAction::Close;
					res.closedByCancelB = true;
				}
				return res;
			case CssMiiSpecialsUiEventKind::Close:
				if (open)
				{
					open = false;
					handHoveredBadge = false;
					res.action = CssMiiSpecialsPickerAction::Close;
					res.closedByCancelB = true;
				}
				return res;
			case CssMiiSpecialsUiEventKind::HoverTick:
				if (!open)
					res.action = CssMiiSpecialsPickerAction::HoverEnter;
				return res;
			case CssMiiSpecialsUiEventKind::SelectRow:
				if (open && rowIdx < 4u)
				{
					focusedRow = rowIdx;
					res.action = CssMiiSpecialsPickerAction::MoveRow;
					res.rowIdx = focusedRow;
				}
				return res;
			case CssMiiSpecialsUiEventKind::CycleRow:
				if (rowIdx < 4u && delta != 0)
				{
					focusedRow = rowIdx;
					res.action = CssMiiSpecialsPickerAction::CycleMove;
					res.rowIdx = focusedRow;
					res.cycleDelta = (delta > 0) ? +1 : -1;
				}
				return res;
			default:
				return res;
			}
		}
	};

	// Atomically enforces fail-closed picker shutdown AND drains any pending mouse UI events
	// queued by the render thread so stale ToggleOpen/CycleRow events can never survive across
	// HookOnSimStart, HookCssFinalize, Rules entry, BaseSnapshot restore, Stage Striking,
	// Practice Queue, Shutdown, or native popups.
	template <typename PendingQueueT>
	inline bool CloseCssMiiSpecialsPickerAndClearQueue(
		CssMiiSpecialsPickerState& picker,
		PendingQueueT& pendingEvents) noexcept
	{
		const bool hadState = picker.open || picker.handHoveredBadge || !pendingEvents.empty();
		(void)picker.EnforceEditable(false);
		pendingEvents.clear();
		return hadState;
	}

	// Single source of truth for resetting all cached guest CSS Lumen widget pointers and
	// closing the modal Mii Specials picker + pending mouse queue across CSS finalize,
	// PrepareAndEnterNativeRules, RestoreBaseSnapshot, scene replace, and Shutdown.
	template <typename BoundTextVecT, typename BindingVecT, typename PendingQueueT>
	inline bool ResetCssLumenWidgetCachesAndPickerState(
		std::atomic<uint32_t>& btn08Widget,
		uint32_t& btn08LastRepurposedWidget,
		uint32_t& btn08LastRepurposedEpoch,
		std::string& btn08LastRepurposedLine2,
		std::array<uint32_t, 4>& panelNothingCtrWidgets,
		uint32_t& panelNothingCtrCount,
		std::array<uint32_t, 4>& panelWinWidgets,
		uint32_t& panelWinCount,
		std::array<uint16_t, 4>& panelLastWins,
		std::array<uint32_t, 4>& panelNametagObj,
		uint32_t& panelLumenDoc,
		std::array<std::string, 4>& panelTexts,
		BoundTextVecT& cssBoundLumenTexts,
		BindingVecT& panelLumenBindings,
		CssMiiSpecialsPickerState& picker,
		PendingQueueT& pendingEvents) noexcept
	{
		btn08Widget.store(0u, std::memory_order_release);
		btn08LastRepurposedWidget = 0u;
		btn08LastRepurposedEpoch = 0u;
		btn08LastRepurposedLine2.clear();
		panelNothingCtrWidgets.fill(0u);
		panelNothingCtrCount = 0u;
		panelWinWidgets.fill(0u);
		panelWinCount = 0u;
		panelLastWins.fill(0xFFFFu);
		panelNametagObj.fill(0u);
		panelLumenDoc = 0u;
		panelTexts.fill({});
		cssBoundLumenTexts.clear();
		panelLumenBindings.clear();
		return CloseCssMiiSpecialsPickerAndClearQueue(picker, pendingEvents);
	}

	// Controller input hooks called from VPADRead, _KPADRead, and GameCubeAdapter::SampleEffectivePorts
	// so Online CSS, With Friends, Keypad, Room Bar, Room Rules, Ping Check, Stage Striking, and QuickChat
	// are 100% controller-operable across GamePad, Pro Controller, and GameCube Adapter.
	enum class LocalPadSource : uint8_t
	{
		Vpad = 0,
		Kpad = 1,
		GameCube = 2,
	};

	// Per-pad-channel modal-close release drain bitmask (17 bits):
	//   bits 0..1  = VPAD channels 0..1
	//   bits 2..8  = KPAD channels 0..6
	//   bits 9..16 = GameCube adapter global ports 0..7
	// Armed atomically BEFORE clearing g_codePrompt -> CodePromptKind::None on EVERY modal close
	// path (controller B/A/START, ImGui Escape, mouse click, or programmatic close) so dismissing
	// any custom modal on ANY menu (Online Menu, Main Menu, CSS, SSS) consumes held buttons and
	// release edges cleanly across VPAD, KPAD, and 1000 Hz GC HPAD polling with zero double-back.
	inline constexpr uint32_t kAllModalCloseDrainMask = (1u << 17u) - 1u;

	inline constexpr uint32_t ModalCloseDrainBit(LocalPadSource src, int channelOrPort) noexcept
	{
		switch (src)
		{
		case LocalPadSource::Vpad:
			return (channelOrPort >= 0 && channelOrPort < 2)
				? (1u << static_cast<uint32_t>(channelOrPort))
				: 0u;
		case LocalPadSource::Kpad:
			return (channelOrPort >= 0 && channelOrPort < 7)
				? (1u << (2u + static_cast<uint32_t>(channelOrPort)))
				: 0u;
		case LocalPadSource::GameCube:
			return (channelOrPort >= 0 && channelOrPort < 8)
				? (1u << (9u + static_cast<uint32_t>(channelOrPort)))
				: 0u;
		default:
			return 0u;
		}
	}

	// Pure single-step state transition for a pad channel's modal-close release drain bit.
	// - Bit unset: returns false immediately (zero steady-state overhead).
	// - Any digital button still held (hold != 0): keeps bit set and returns true (suppresses input).
	// - All digital buttons released (hold == 0): clears bit and returns (release != 0),
	//   suppressing falling-edge release frames while unpressed channels clear silently with zero lag.
	inline constexpr bool ConsumeModalCloseReleaseDrainBit(
		uint32_t& drainMask,
		LocalPadSource src,
		int channelOrPort,
		uint32_t hold,
		uint32_t release) noexcept
	{
		const uint32_t bit = ModalCloseDrainBit(src, channelOrPort);
		if (bit == 0u || (drainMask & bit) == 0u)
			return false;
		if (hold != 0u)
			return true;
		drainMask &= ~bit;
		return (release != 0u);
	}

	// In 4Glory crossplay mode (Smash4CrossplayHpad), every human slot uses canonical
	// HPAD GC mode (padSlot = 9 + slot, gcSlotMask bit set) regardless of whether the
	// local host uses a GameCube adapter, GamePad (VPAD), Pro Controller, or keyboard
	// (SampleLocalHostPad maps VPAD/Pro/KB inputs cleanly to GameCube::PadStatus).
	inline constexpr bool ResolveLocalIsGcForNetplay(bool isForGloryMode, LocalPadSource activeSource) noexcept
	{
		return isForGloryMode || (activeSource == LocalPadSource::GameCube);
	}

	// Single authoritative local online controller binding covering all 26 retail Smash 4
	// PadManager device slots (0=VPAD0, 2..8=KPAD ch 0..6, 9..16=HPAD GC Ports 1..8).
	struct LocalOnlinePadBinding
	{
		LocalPadSource source = LocalPadSource::Vpad;
		uint8_t gcPort = 0u;      // 0..7 (Adapter #1 ports 0..3, Adapter #2 ports 4..7)
		uint8_t kpadChannel = 0u; // 0..6 (Pro / Classic / Wiimote / XInput / SDL ch 0..6)
		uint8_t vpadChannel = 0u; // 0..1 (VPAD ch 0..1)
		bool explicitlyChosen = false;

		constexpr bool operator==(const LocalOnlinePadBinding&) const noexcept = default;

		constexpr uint32_t Pack() const noexcept
		{
			const uint32_t srcBits = static_cast<uint32_t>(source) & 0x3u;
			const uint32_t gcBits = static_cast<uint32_t>(gcPort & 0x7u);
			const uint32_t kpBits = static_cast<uint32_t>(kpadChannel <= 6u ? kpadChannel : 6u) & 0x7u;
			const uint32_t vpBits = static_cast<uint32_t>(vpadChannel & 0x1u);
			const uint32_t expBit = explicitlyChosen ? 1u : 0u;
			return srcBits | (gcBits << 2u) | (kpBits << 5u) | (vpBits << 8u) | (expBit << 9u);
		}

		static constexpr LocalOnlinePadBinding Unpack(uint32_t bits) noexcept
		{
			LocalOnlinePadBinding b{};
			const uint8_t rawSrc = static_cast<uint8_t>(bits & 0x3u);
			b.source = (rawSrc <= static_cast<uint8_t>(LocalPadSource::GameCube))
				? static_cast<LocalPadSource>(rawSrc)
				: LocalPadSource::Vpad;
			b.gcPort = static_cast<uint8_t>((bits >> 2u) & 0x7u);
			const uint8_t rawKp = static_cast<uint8_t>((bits >> 5u) & 0x7u);
			b.kpadChannel = (rawKp <= 6u) ? rawKp : 6u;
			b.vpadChannel = static_cast<uint8_t>((bits >> 8u) & 0x1u);
			b.explicitlyChosen = ((bits >> 9u) & 0x1u) != 0u;
			return b;
		}
	};

	// Maps a LocalOnlinePadBinding to retail Smash 4 USA v304 PadManager device index (0..25):
	//   0      = VPAD 0 (retail Smash 4 PadManager slot 1 is a dummy stub at 0x10575884)
	//   2..8   = KPAD 0..6 (Pro / Wiimote / Classic / mapped ch 0..6)
	//   9..16  = HPAD 0..7 (GC Adapter #1 Ports 1..4 = 9..12; Adapter #2 Ports 5..8 = 13..16)
	inline constexpr int8_t ResolveRetailPadSlot(const LocalOnlinePadBinding& binding) noexcept
	{
		switch (binding.source)
		{
		case LocalPadSource::GameCube:
			return static_cast<int8_t>(9u + (binding.gcPort & 7u));
		case LocalPadSource::Kpad:
			return static_cast<int8_t>(2u + ((binding.kpadChannel <= 6u) ? binding.kpadChannel : 6u));
		case LocalPadSource::Vpad:
		default:
			return 0;
		}
	}

	// Maps a physical (LocalPadSource, channelOrGcPort) directly to its retail Smash 4 PadManager
	// slot index (0=VPAD0, 2..8=KPAD0..6, 9..16=HPAD0..7), or -1 if out of range.
	inline constexpr int32_t ResolveOfflineRetailPadSlot(LocalPadSource src, int channelOrGcPort) noexcept
	{
		switch (src)
		{
		case LocalPadSource::Vpad:
			return (channelOrGcPort == 0) ? 0 : -1;
		case LocalPadSource::Kpad:
			return (channelOrGcPort >= 0 && channelOrGcPort <= 6) ? (2 + channelOrGcPort) : -1;
		case LocalPadSource::GameCube:
			return (channelOrGcPort >= 0 && channelOrGcPort <= 7) ? (9 + channelOrGcPort) : -1;
		default:
			return -1;
		}
	}

	// Decodes a retail Smash 4 PadManager device index (e.g. UiPadManager::getActivePad()
	// at *(0x102F7348)->+0x04->+0x84) back into LocalOnlinePadBinding.
	// Returns false for dummy/3DS/invalid slots (1, 17..25, <0, >=26).
	inline constexpr bool DecodeRetailPadSlot(int32_t padSlot, LocalOnlinePadBinding& out) noexcept
	{
		if (padSlot == 0)
		{
			out = LocalOnlinePadBinding{ LocalPadSource::Vpad, 0u, 0u, 0u, true };
			return true;
		}
		if (padSlot >= 2 && padSlot <= 8)
		{
			out = LocalOnlinePadBinding{ LocalPadSource::Kpad, 0u, static_cast<uint8_t>(padSlot - 2), 0u, true };
			return true;
		}
		if (padSlot >= 9 && padSlot <= 16)
		{
			out = LocalOnlinePadBinding{ LocalPadSource::GameCube, static_cast<uint8_t>(padSlot - 9), 0u, 0u, true };
			return true;
		}
		return false;
	}

	// Sentinel for LocalOnlinePadRuntimeState::appliedCssCursorEpoch indicating guest
	// cursor[localSlot]->+0x04/+0x38 has not yet been confirmed to match host binding
	// (e.g. cold boot, fresh CSS entry, or right after RestoreBaseSnapshot rewinds RAM).
	inline constexpr uint64_t kUnappliedCssCursorEpoch = ~uint64_t{ 0u };

	// Decides whether retail UiPadManager::getActivePad() (*(0x102F7348)->+0x04->+0x84)
	// should be adopted into LocalOnlinePadBinding.
	// Retail UiPadManager initializes +0x84 = 0 (VPAD 0) at cold boot before any human
	// presses a button (and +0x88 is GetPadTypeIcon(0), not an input-pressed flag).
	// Never promote unchosen cold-boot default padSlot == 0 to explicitlyChosen = true:
	// when a human actually presses VPAD 0, FilterVpadInput -> FilterCanonicalMenuInput
	// already marks {Vpad, vpadChannel=0, explicitlyChosen=true}. Rejecting unchosen
	// padSlot == 0 lets SeedInitialLocalPadSourceIfUnchosen() run ResolveInitialLocalPadSource()
	// and select connected WUP-028 GC (9..16) or mapped KPAD (2..8) before CursorManager::Init
	// and BaseSnapshot capture.
	inline constexpr bool ShouldAdoptRetailUiPadSlot(
		int32_t activePadSlot,
		const LocalOnlinePadBinding& prev,
		LocalOnlinePadBinding& outDecoded) noexcept
	{
		if (!DecodeRetailPadSlot(activePadSlot, outDecoded))
			return false;
		if (activePadSlot == 0)
		{
			return prev.explicitlyChosen &&
			       prev.source == LocalPadSource::Vpad &&
			       prev.vpadChannel == 0u;
		}
		return true;
	}

	// Pure reconciliation predicate for live Online CSS cursor[localSlotIdx] against
	// host LocalOnlinePadBinding. Returns true whenever the local cursor is active
	// (cursor->+0x04 != 0) and either host bindingEpoch is unapplied/changed OR live
	// guest cursor->+0x38 disagrees with wantPadSlot (e.g. after BaseSnapshot rewind).
	// Intentionally independent of lockedNow so Ranked Blind Pick and Game 2+ waiting
	// players are already bound to their active GC/Pro/VPAD pad when CSS returns.
	// Steady state is a 2-word guest RAM check with zero guest calls.
	inline constexpr bool ShouldRebindLiveOnlineCssCursor(
		int localSlotIdx,
		bool cursorActive,
		int32_t guestCursorPadSlot,
		int32_t wantPadSlot,
		uint64_t livePadEpoch,
		uint64_t appliedCssCursorEpoch) noexcept
	{
		if (localSlotIdx < 0 || localSlotIdx >= 4)
			return false;
		if (!cursorActive)
			return false;
		if (wantPadSlot < 0 || wantPadSlot >= 26)
			return false;
		return (livePadEpoch != appliedCssCursorEpoch) || (guestCursorPadSlot != wantPadSlot);
	}

	// Retail Smash 4 leaves g_wpadTable[ch].wpadInfo.batteryLevel == 0 (5% -> triggers the
	// "Wii Remote battery is running low" popup on CSS) and g_wpadTable[ch].connected == 0
	// until WPADConnectCallback(ch, 0) executes in the current guest RAM image.
	// Guard CSS pad-slot writes and live cursor rebinds so a KPAD slot (padSlot 2..8) is
	// never bound before guest WPAD connect has committed batteryLevel = FULL (4).
	inline constexpr bool IsRetailPadSlotKpad(int32_t padSlot) noexcept
	{
		return padSlot >= 2 && padSlot <= 8;
	}

	inline constexpr bool CanBindCssCursorToPadSlot(
		int32_t padSlot,
		bool guestWpadChannelConnected) noexcept
	{
		if (IsRetailPadSlotKpad(padSlot))
			return guestWpadChannelConnected;
		return true;
	}

	inline constexpr int32_t ResolveSafeCssEntryPadSlot(
		int32_t desiredPadSlot,
		bool guestWpadChannelConnected) noexcept
	{
		if (IsRetailPadSlotKpad(desiredPadSlot) && !guestWpadChannelConnected)
			return 0;
		return desiredPadSlot;
	}

	// Minimum frames the current local pad must remain idle before a deliberate digital button
	// rising edge on another port/channel is permitted to claim Online CSS / Practice ownership.
	// Prevents plugged-in Port 1 stick drift, accidental bumps, or a stuck secondary controller
	// with a statically held button from stealing focus or permanently deadlocking P1.
	inline constexpr uint64_t kOnlinePadSwitchIdleFrames = 15u;

	inline constexpr bool HasDigitalRisingEdge(uint32_t currentButtons, uint32_t prevButtons) noexcept
	{
		return (currentButtons & ~prevButtons) != 0u;
	}

	inline constexpr bool CanSwitchOnlineActivePad(
		bool currentPadConnected,
		bool currentPadActiveNow,
		uint64_t currentFrame,
		uint64_t currentPadLastActiveFrame,
		bool candidateDigitalRisingEdge) noexcept
	{
		if (!candidateDigitalRisingEdge)
			return false;
		if (!currentPadConnected)
			return true;
		if (currentPadActiveNow)
			return false;
		if (currentPadLastActiveFrame == 0u || currentFrame < currentPadLastActiveFrame)
			return true;
		return (currentFrame - currentPadLastActiveFrame) >= kOnlinePadSwitchIdleFrames;
	}

	inline constexpr bool CanSwitchOnlineActivePad(
		bool currentPadConnected,
		bool currentPadActiveNow,
		uint64_t currentFrame,
		uint64_t currentPadLastActiveFrame,
		uint32_t candidateCurrentButtons,
		uint32_t candidatePrevButtons) noexcept
	{
		return CanSwitchOnlineActivePad(
			currentPadConnected,
			currentPadActiveNow,
			currentFrame,
			currentPadLastActiveFrame,
			HasDigitalRisingEdge(candidateCurrentButtons, candidatePrevButtons));
	}

	struct OnlinePadActivitySample
	{
		uint32_t risingButtons = 0u;
		bool digitalRisingEdge = false; // (cur & ~prev) != 0u
		bool stickMotionDelta = false;  // stick/c-stick/trigger moved >= delta threshold from anchor
		bool activeDelta = false;       // digitalRisingEdge || stickMotionDelta
	};

	// Per-source/per-port rising-edge + motion-delta tracker for Online CSS / Modals / Practice.
	// Prevents statically held buttons or tilted/drifting sticks on a secondary controller from
	// triggering pad switches or endlessly refreshing activePadLastActiveFrame.
	struct OnlinePadEdgeTracker
	{
		static constexpr float kCanonicalStickDeltaThreshold = 0.10f;
		static constexpr int kGcStickDeltaThreshold = 12;
		static constexpr int kGcTriggerDeltaThreshold = 24;

		uint32_t prevButtons = 0u;
		float anchorLx = 0.0f;
		float anchorLy = 0.0f;
		float anchorRx = 0.0f;
		float anchorRy = 0.0f;
		uint8_t anchorGcStickX = 128u;
		uint8_t anchorGcStickY = 128u;
		uint8_t anchorGcCStickX = 128u;
		uint8_t anchorGcCStickY = 128u;
		uint8_t anchorGcTriggerL = 0u;
		uint8_t anchorGcTriggerR = 0u;

		void Reset() noexcept
		{
			prevButtons = 0u;
			anchorLx = 0.0f;
			anchorLy = 0.0f;
			anchorRx = 0.0f;
			anchorRy = 0.0f;
			anchorGcStickX = 128u;
			anchorGcStickY = 128u;
			anchorGcCStickX = 128u;
			anchorGcCStickY = 128u;
			anchorGcTriggerL = 0u;
			anchorGcTriggerR = 0u;
		}

		OnlinePadActivitySample ObserveCanonical(uint32_t hold, float lx, float ly, float rx, float ry) noexcept
		{
			OnlinePadActivitySample out{};
			const uint32_t rising = hold & ~prevButtons;
			prevButtons = hold;
			out.risingButtons = rising;
			out.digitalRisingEdge = (rising != 0u);

			auto sanitizeAxis = [](float v) noexcept -> float {
				return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
			};
			const float slx = sanitizeAxis(lx);
			const float sly = sanitizeAxis(ly);
			const float srx = sanitizeAxis(rx);
			const float sry = sanitizeAxis(ry);

			bool moved = false;
			if (std::fabs(slx - anchorLx) >= kCanonicalStickDeltaThreshold)
			{
				anchorLx = slx;
				moved = true;
			}
			if (std::fabs(sly - anchorLy) >= kCanonicalStickDeltaThreshold)
			{
				anchorLy = sly;
				moved = true;
			}
			if (std::fabs(srx - anchorRx) >= kCanonicalStickDeltaThreshold)
			{
				anchorRx = srx;
				moved = true;
			}
			if (std::fabs(sry - anchorRy) >= kCanonicalStickDeltaThreshold)
			{
				anchorRy = sry;
				moved = true;
			}
			out.stickMotionDelta = moved;
			out.activeDelta = out.digitalRisingEdge || out.stickMotionDelta;
			return out;
		}

		OnlinePadActivitySample ObserveGc(bool connected,
		                                  uint16_t buttons,
		                                  uint8_t stickX, uint8_t stickY,
		                                  uint8_t cStickX, uint8_t cStickY,
		                                  uint8_t triggerL, uint8_t triggerR) noexcept
		{
			if (!connected)
			{
				Reset();
				return {};
			}
			OnlinePadActivitySample out{};
			const uint32_t masked = static_cast<uint32_t>(buttons & 0x0FFFu);
			const uint32_t rising = masked & ~prevButtons;
			prevButtons = masked;
			out.risingButtons = rising;
			out.digitalRisingEdge = (rising != 0u);

			bool moved = false;
			auto checkByteDelta = [&moved](uint8_t cur, uint8_t& anchor, int threshold) noexcept {
				if (std::abs(static_cast<int>(cur) - static_cast<int>(anchor)) >= threshold)
				{
					anchor = cur;
					moved = true;
				}
			};
			checkByteDelta(stickX, anchorGcStickX, kGcStickDeltaThreshold);
			checkByteDelta(stickY, anchorGcStickY, kGcStickDeltaThreshold);
			checkByteDelta(cStickX, anchorGcCStickX, kGcStickDeltaThreshold);
			checkByteDelta(cStickY, anchorGcCStickY, kGcStickDeltaThreshold);
			checkByteDelta(triggerL, anchorGcTriggerL, kGcTriggerDeltaThreshold);
			checkByteDelta(triggerR, anchorGcTriggerR, kGcTriggerDeltaThreshold);

			out.stickMotionDelta = moved;
			out.activeDelta = out.digitalRisingEdge || out.stickMotionDelta;
			return out;
		}
	};

	struct InitialLocalPadSelection
	{
		LocalPadSource source = LocalPadSource::Vpad;
		uint32_t gcPort = 0u;
		uint32_t kpadChannel = 0u;
	};

	// Resolves the initial local pad source before any explicit human button/stick input
	// (e.g. cold-boot launcher join-room.json handoff directly to Online CSS or Practice):
	// - Preserves explicit human choice when already made (all 8 GC ports 0..7 & KPAD ch 0..6).
	// - Prefers a connected physical WUP-028 GameCube port (0..7 across Adapter #1 & #2).
	// - Uses first configured KPAD channel (0..6) when no VPAD0 is configured.
	// - Defaults to VPAD0 otherwise (including headless CI where CEMU_GC_ADAPTER=0).
	inline constexpr InitialLocalPadSelection ResolveInitialLocalPadSource(
		bool hasExplicitHumanInput,
		LocalPadSource currentSource,
		uint32_t currentGcPort,
		bool hasPhysicalGc,
		uint32_t firstPhysicalGcPort,
		bool hasConfiguredVpad0,
		bool hasConfiguredKpad,
		uint32_t currentKpadChannel = 0u,
		uint32_t firstConfiguredKpadChannel = 0u) noexcept
	{
		if (hasExplicitHumanInput)
			return { currentSource, currentGcPort & 7u, (currentKpadChannel <= 6u) ? currentKpadChannel : 6u };
		if (hasPhysicalGc)
			return { LocalPadSource::GameCube, firstPhysicalGcPort & 7u, 0u };
		if (!hasConfiguredVpad0 && hasConfiguredKpad)
			return { LocalPadSource::Kpad, 0u, (firstConfiguredKpadChannel <= 6u) ? firstConfiguredKpadChannel : 6u };
		return { LocalPadSource::Vpad, 0u, 0u };
	}

	// Resolves the local controller locked for StageSelectScene cursor control.
	// Ensures a connected physical GameCube controller is selected instead of stale VPAD default
	// when a player reaches Stage Select without prior CSS button input (e.g. S4CP auto-lock).
	inline constexpr InitialLocalPadSelection ResolveStageSelectPadLock(
		bool hasExplicitHumanInput,
		LocalPadSource currentSource,
		uint32_t currentGcPort,
		bool hasPhysicalGc,
		uint32_t firstPhysicalGcPort,
		bool hasConfiguredVpad0,
		bool hasConfiguredKpad,
		uint32_t currentKpadChannel = 0u,
		uint32_t firstConfiguredKpadChannel = 0u) noexcept
	{
		return ResolveInitialLocalPadSource(
			hasExplicitHumanInput, currentSource, currentGcPort,
			hasPhysicalGc, firstPhysicalGcPort, hasConfiguredVpad0, hasConfiguredKpad,
			currentKpadChannel, firstConfiguredKpadChannel);
	}

	// On StageSelectScene, if no local input source was explicitly chosen prior to entering SSS
	// (e.g. cold-boot Room join + S4CP auto-lock), allow a deliberate digital GC button press
	// (never analog stick drift) to promote the lock to that GameCube port.
	inline constexpr bool ShouldPromoteUnchosenGcOnStageSelect(
		bool sourceExplicitlyChosen,
		LocalPadSource lockedSource,
		bool portConnected,
		uint16_t buttons) noexcept
	{
		return !sourceExplicitlyChosen &&
		       lockedSource != LocalPadSource::GameCube &&
		       portConnected &&
		       buttons != 0u;
	}

	// Returns true ONLY when FilterGCAdapterPorts must neutralize secondary GameCube ports
	// (online CSS, modal prompts, or online stage strike). Offline local 2P-8P Smash always
	// returns false so ports 2..8 remain completely unblocked.
	inline constexpr bool ShouldFilterGcAdapterBlockSecondaryPorts(
		bool onlineCssSession,
		bool modalPromptOpen,
		bool inStageStrike) noexcept
	{
		return onlineCssSession || modalPromptOpen || inStageStrike;
	}

	// Returns true when an inactive (non-selected) GameCube port must be neutralized rather than
	// leaking raw inputs / BTN_START into guest nn_hpad: covers Online CSS, modals, Stage Strike,
	// AND Online Practice Queue (matching EvaluatePadChannelOnlineRoute for VPAD/KPAD).
	inline constexpr bool ShouldNeutralizeInactiveGcPort(
		bool blockOthers,
		bool inPracticeQueue) noexcept
	{
		return blockOthers || inPracticeQueue;
	}

	inline constexpr bool ShouldInjectCssAutoJoinA(LocalPadSource callSrc,
	                                               uint32_t callGcPort,
	                                               LocalPadSource primarySrc,
	                                               uint32_t primaryGcPort,
	                                               bool inAutoJoinWindow,
	                                               bool slotAlreadyJoined,
	                                               uint32_t hold,
	                                               uint32_t callChannel = 0u,
	                                               uint32_t primaryChannel = 0u) noexcept
	{
		bool isPrimary = (primarySrc == callSrc);
		if (isPrimary)
		{
			if (callSrc == LocalPadSource::GameCube)
				isPrimary = ((callGcPort & 7u) == (primaryGcPort & 7u));
			else if (callSrc == LocalPadSource::Kpad)
				isPrimary = (((callChannel <= 6u) ? callChannel : 6u) ==
				             ((primaryChannel <= 6u) ? primaryChannel : 6u));
			else
				isPrimary = ((callChannel & 1u) == (primaryChannel & 1u));
		}
		return isPrimary && inAutoJoinWindow && !slotAlreadyJoined && hold == 0u;
	}

	// Canonicalize active non-CPU human pad slots and gcSlotMask before computing S4SK:
	// - When NO active human slot uses native Wiimote/Nunchuk (3/4), preserves exact legacy
	//   padSlot assignment (GC -> 9+s, non-GC slot 0 -> VPAD0 (0), non-GC s>0 -> s+1 KPAD ch s-1).
	// - When ANY active human slot uses native Wiimote/Nunchuk (3/4), native slots (3/4) and
	//   coexisting non-GC Pro slots (s>0 when !isForGloryMode) share a single sequential
	//   non-colliding KPAD channel allocator (padSlot 2..8, up to Wii U's 7-channel hardware
	//   limit; 8th slot falls back cleanly to HPAD 9+s) so native KPAD and Pro never collide on ch 0.
	// - In 4Glory mode, all remaining human slots (GC/Pro/GamePad/Classic) bind to HPAD GCC (9 + s).
	inline void CanonicalizeHumanPadSlotsForMatch(MatchSetup& setup, bool isForGloryMode, uint8_t& gcSlotMaskInOut) noexcept
	{
		bool hasAnyNativeKpad = false;
		for (int s = 0; s < 8; ++s)
		{
			const auto& p = setup.players[s];
			if (p.active && !p.isCpu && IsNativeKpadPadTypeU8(p.padType))
			{
				hasAnyNativeKpad = true;
				break;
			}
		}

		uint8_t nextKpadCh = 0u;
		for (int s = 0; s < 8; ++s)
		{
			auto& p = setup.players[s];
			if (!p.active || p.isCpu)
				continue;
			if (IsNativeKpadPadTypeU8(p.padType))
			{
				if (nextKpadCh < 7u)
				{
					gcSlotMaskInOut &= static_cast<uint8_t>(~(1u << s));
					p.padSlot = static_cast<int8_t>(2 + nextKpadCh);
					++nextKpadCh;
					continue;
				}
				// Hardware limit: max 7 KPAD channels (0..6); 8th slot falls back cleanly to HPAD.
				p.padType = 0u;
				gcSlotMaskInOut |= static_cast<uint8_t>(1u << s);
				p.padSlot = static_cast<int8_t>(9 + s);
				continue;
			}
			if (isForGloryMode)
				gcSlotMaskInOut |= static_cast<uint8_t>(1u << s);
			if ((gcSlotMaskInOut & (1u << s)) != 0u)
			{
				p.padSlot = static_cast<int8_t>(9 + s);
			}
			else if (s == 0)
			{
				p.padSlot = 0;
			}
			else if (!hasAnyNativeKpad)
			{
				p.padSlot = static_cast<int8_t>(s + 1);
			}
			else if (nextKpadCh < 7u)
			{
				p.padType = 2u; // PadType::kPro (legacy virtual URCC on non-colliding KPAD channel)
				p.padSlot = static_cast<int8_t>(2 + nextKpadCh);
				++nextKpadCh;
			}
			else
			{
				p.padType = 0u;
				gcSlotMaskInOut |= static_cast<uint8_t>(1u << s);
				p.padSlot = static_cast<int8_t>(9 + s);
			}
		}
	}

	inline std::array<uint8_t, 8> ExtractSlotPadTypesFromSetup(const MatchSetup& setup) noexcept
	{
		std::array<uint8_t, 8> padTypes{};
		for (size_t s = 0u; s < 8u; ++s)
		{
			const auto& p = setup.players[s];
			if (p.active && !p.isCpu)
				padTypes[s] = p.padType;
		}
		return padTypes;
	}

	inline void PublishRollbackSlotPadTypesFromSetup(const MatchSetup& setup) noexcept
	{
		uint8_t activeHumanMask = 0u;
		std::array<uint8_t, 8> padTypes{};
		for (size_t s = 0u; s < 8u; ++s)
		{
			const auto& p = setup.players[s];
			if (p.active && !p.isCpu)
			{
				activeHumanMask |= static_cast<uint8_t>(1u << s);
				padTypes[s] = p.padType;
			}
		}
		Rollback::SetActiveRollbackSlotPadTypes(activeHumanMask, padTypes);
	}

	// Deterministic Frame-0 guest KPAD canonicalization helper (USA v304 cross_f.rpx):
	// Seals 0x10575700 + ch*0x24 (connected=+0x01, 11-frame warmup=+0x08, battery=+0x20),
	// 0x105757FC + ch*4 (last decoded KPADStatus_t* = 0), and inner PadKpad object fields
	// (+0x00/+0x04/+0x7C/+0x87/+0x89/+0x90/+0x94/+0x98/+0xA0..0xFA0) while preserving all
	// PadBase/PadKpad vtable pointers (+0x08..+0x7B, +0x8C). Returns active virtual channel mask.
	inline uint8_t CanonicalizeGuestKpadStateBuffers(
		const MatchSetup& setup,
		uint8_t* kpadStateTable252,
		uint8_t* kpadLastDecodedPtrs28,
		const std::array<uint8_t*, 7>& padKpadObjects) noexcept
	{
		auto putBe32 = [](uint8_t* dst, uint32_t v) noexcept {
			dst[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			dst[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			dst[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			dst[3] = static_cast<uint8_t>(v & 0xFFu);
		};

		std::array<bool, 7> chActive{};
		std::array<uint32_t, 7> chKind{ 3u, 3u, 3u, 3u, 3u, 3u, 3u };
		uint8_t activeVirtualChMask = 0u;
		for (size_t s = 0u; s < 8u; ++s)
		{
			const auto& p = setup.players[s];
			if (!p.active || p.isCpu)
				continue;
			if (p.padSlot < 2 || p.padSlot > 8)
				continue;
			const size_t ch = static_cast<size_t>(p.padSlot - 2);
			chActive[ch] = true;
			activeVirtualChMask |= static_cast<uint8_t>(1u << ch);
			if (p.padType == 3u)
				chKind[ch] = 3u; // Sideways Wiimote
			else if (p.padType == 4u)
				chKind[ch] = 4u; // Wiimote + Nunchuk
			else
				chKind[ch] = 6u; // Legacy Pro (URCC)
		}

		// Pure HPAD/GC matches do not use virtual KPAD channels; leave guest KPAD state
		// untouched so host Pro/Classic/Wiimote controllers stay connected across CSS return.
		if (activeVirtualChMask == 0u)
			return 0u;

		for (size_t ch = 0u; ch < 7u; ++ch)
		{
			if (kpadStateTable252 != nullptr)
			{
				uint8_t* ent = kpadStateTable252 + ch * 0x24u;
				std::memset(ent, 0, 0x24u);
				ent[0x00u] = 1u; // allowConnect (initialized by PadKpad startup)
				ent[0x01u] = chActive[ch] ? 1u : 0u; // connected
				putBe32(ent + 0x08u, chActive[ch] ? 0x0Bu : 0u); // warmupCounter (11 = ready on Frame 0)
				ent[0x20u] = 4u; // WPADBatteryLevel::FULL (0x03371338 / 0x03371390)
			}
			if (kpadLastDecodedPtrs28 != nullptr)
			{
				putBe32(kpadLastDecodedPtrs28 + ch * 4u, 0u);
			}
			if (uint8_t* pk = padKpadObjects[ch]; pk != nullptr)
			{
				putBe32(pk + 0x00u, 0u);          // buttons
				putBe32(pk + 0x04u, 0u);          // prevButtons
				putBe32(pk + 0x7Cu, chKind[ch]);  // PadKpad::kind (3=Sideways, 4=Nunchuk, 6=Pro)
				pk[0x87u] = 0u;                   // validSampleFlag
				pk[0x89u] = 1u;                   // sidewaysDpadRotate (ctor default at 0x033710C4)
				putBe32(pk + 0x90u, 0u);          // readCount
				putBe32(pk + 0x94u, 0xFFFFFFFFu); // sampleIdx = -1
				putBe32(pk + 0x98u, 0u);          // batteryPollCounter (0..600 -> WPADGetInfoAsync)
				std::memset(pk + 0xA0u, 0, 0xF00u); // 16 x 0xF0B KPADStatus_t ring
			}
		}
		return activeVirtualChMask;
	}

	// Canonical retail Smash 4 USA v304 (0x1014F2C0) default 60-byte KeyConfig slices:
	//   GC            [0x00..0x0B]: L, R, Z, DUp, DSide, DDown, A, B, CStick, Y, X, TapJump (ABSmash = kc[0x3B] bit 6)
	//   Sideways Wii  [0x0C..0x13]: 1, 2, 1+2, A, B, A+B, D-Up, Minus (0x030B7B58)
	//   Nunchuk       [0x14..0x20]: 1, 2, 1+2, A, B, A+B, Z, C, DUp, DSide, DDown, ShakeSmash, TapJump (ABSmash = bit 5)
	//   Pro/GP/Classic[0x21..0x2D]: L, R, ZL, ZR, DUp, DSide, DDown, A, B, RStick, X, Y, TapJump (ABSmash = bit 4; 0x030B7330)
	//   3DS/Aux       [0x2E..0x3A]: ZL, L, R, ZR, DUp, DSide, DDown, A, B, RStick, X, Y, TapJump (ABSmash = bit 7; 0x030B6F7C)
	// Verified directly against USA v304 cross_f.rpx 0x1014F2C0, BattleMapper dispatch (0x030B8F60),
	// PadGc::update (0x03458730), BattleMapper::GC (0x030B76E8), and BattleMapper::VPAD/Pro/Classic (0x030B7330).
	inline constexpr std::array<uint8_t, 12> kDefaultSmash4KeyConfigGcSlice = {
		0x03u, 0x03u, 0x04u, 0x0Au, 0x0Bu, 0x0Cu, 0x00u, 0x01u, 0x05u, 0x02u, 0x02u, 0x01u
	};
	inline constexpr std::array<uint8_t, 13> kDefaultSmash4KeyConfigProSlice = {
		0x03u, 0x03u, 0x04u, 0x04u, 0x0Au, 0x0Bu, 0x0Cu, 0x00u, 0x01u, 0x05u, 0x02u, 0x02u, 0x01u
	};
	inline constexpr std::array<uint8_t, 13> kDefaultSmash4KeyConfigClassicSlice = {
		0x04u, 0x03u, 0x03u, 0x04u, 0x0Au, 0x0Bu, 0x0Cu, 0x00u, 0x01u, 0x05u, 0x02u, 0x02u, 0x01u
	};

	inline constexpr void ProjectFourShouldersToGcSlice(
		uint8_t srcL, uint8_t srcR, uint8_t srcZL, uint8_t srcZR,
		uint8_t defL, uint8_t defR, uint8_t defZL, uint8_t defZR,
		uint8_t& outGcL, uint8_t& outGcR, uint8_t& outGcZ) noexcept
	{
		const bool zlEdited = (srcZL != defZL);
		const bool zrEdited = (srcZR != defZR);
		// Retail Smash 4 Pro/GamePad defaults: L=Shield(03), R=Shield(03), ZL=Grab(04), ZR=Grab(04).
		// When unedited or only L/R edited, preserve retail parity (L->GC L, R->GC R, ZL/ZR->GC Z).
		// When ZL/ZR are explicitly customized (e.g. triggers-as-shield ProGCC), honor trigger priority
		// while preserving distinct L/R bindings into the remaining GC shoulder slot.
		outGcL = zlEdited ? srcZL : srcL;
		if (zrEdited)
		{
			outGcR = srcZR;
			outGcZ = srcR;
		}
		else
		{
			outGcR = srcR;
			outGcZ = srcZR;
		}
		// Duplicate-slot backfill: whenever all 4 source shoulders span <= 3 distinct actions,
		// guarantee every distinct action is represented in {outGcL, outGcR, outGcZ} so
		// ComputeMappedShoulderRouting routes every shoulder losslessly (including L=Jump + ZL=Grab).
		const std::array<uint8_t, 4> want = { srcL, srcR, srcZL, srcZR };
		for (uint8_t act : want)
		{
			if (act == 0x0Du)
				continue;
			if (act == outGcL || act == outGcR || act == outGcZ)
				continue;
			if (outGcZ == 0x0Du || outGcZ == outGcR || outGcZ == outGcL)
				outGcZ = act;
			else if (outGcR == 0x0Du || outGcR == outGcL)
				outGcR = act;
			else if (outGcL == 0x0Du)
				outGcL = act;
		}
		(void)defL;
		(void)defR;
	}

	// When all 4 source shoulders bind 4 distinct actions (exceeding the 3 GC shoulder slots L/R/Z),
	// keep actions unique to shoulders inside {kc[0x00], kc[0x01], kc[0x02]} by spilling a shoulder
	// action that ALSO exists on a face/D-pad button in kc[0x03..0x0A] onto that face/D-pad button.
	// Never alters <= 3-action shoulder layouts.
	inline void SpillFourthShoulderToFaceOrDpadSlot(
		std::array<uint8_t, 60>& kc,
		uint8_t srcL,
		uint8_t srcR,
		uint8_t srcZL,
		uint8_t srcZR) noexcept
	{
		constexpr std::array<uint8_t, 7> kExtraKcIdx = {
			0x09u, 0x0Au, 0x06u, 0x07u, 0x03u, 0x04u, 0x05u
		};
		auto onExtraButton = [&](uint8_t act) noexcept -> bool {
			for (uint8_t idx : kExtraKcIdx)
			{
				if (kc[idx] == act)
					return true;
			}
			return false;
		};
		const std::array<uint8_t, 4> want = { srcL, srcR, srcZL, srcZR };
		for (uint8_t act : want)
		{
			if (act == 0x0Du) // Smash 4 "None" (unbound) maps cleanly to 0u in ComputeMappedShoulderRouting
				continue;
			if (act == kc[0x00u] || act == kc[0x01u] || act == kc[0x02u])
				continue;
			if (onExtraButton(act))
				continue;
			// Prefer spilling Z, then R, then L when its current action is already duplicated on a face/D-pad button.
			constexpr std::array<uint8_t, 3> kGcShoulderIdx = { 0x02u, 0x01u, 0x00u };
			for (uint8_t sIdx : kGcShoulderIdx)
			{
				if (onExtraButton(kc[sIdx]))
				{
					kc[sIdx] = act;
					break;
				}
			}
		}
	}

	inline Rollback::MappedShoulderRouting ComputeMappedShoulderRouting(
		const std::array<uint8_t, 60>& projectedKc,
		bool useClassicSlice = false) noexcept
	{
		const uint8_t gcL = projectedKc[0x00u];
		const uint8_t gcR = projectedKc[0x01u];
		const uint8_t gcZ = projectedKc[0x02u];
		const uint8_t srcL  = useClassicSlice ? projectedKc[0x2Fu] : projectedKc[0x21u];
		const uint8_t srcR  = useClassicSlice ? projectedKc[0x30u] : projectedKc[0x22u];
		const uint8_t srcZL = useClassicSlice ? projectedKc[0x2Eu] : projectedKc[0x23u];
		const uint8_t srcZR = useClassicSlice ? projectedKc[0x31u] : projectedKc[0x24u];

		auto actionForBit = [&](uint16_t gcBit) noexcept -> uint8_t {
			if (gcBit == GameCube::BTN_L) return gcL;
			if (gcBit == GameCube::BTN_R) return gcR;
			return gcZ;
		};
		struct FallbackSlot
		{
			uint8_t kcIdx;
			uint16_t gcBit;
		};
		constexpr std::array<FallbackSlot, 7> kExtraSlots = {{
			{ 0x09u, GameCube::BTN_Y },
			{ 0x0Au, GameCube::BTN_X },
			{ 0x06u, GameCube::BTN_A },
			{ 0x07u, GameCube::BTN_B },
			{ 0x03u, GameCube::BTN_UP },
			{ 0x04u, GameCube::BTN_LEFT },
			{ 0x05u, GameCube::BTN_DOWN },
		}};
		auto pickSlot = [&](uint8_t wantAct, uint16_t pref, uint16_t alt1, uint16_t alt2) noexcept -> uint16_t {
			// Explicit Smash 4 "None" action (0x0D) emits 0u (no GC button) directly rather than
			// aliasing onto another shoulder or synthesizing a dummy trigger press.
			if (wantAct == 0x0Du)
				return 0u;
			if (actionForBit(pref) == wantAct) return pref;
			if (actionForBit(alt1) == wantAct) return alt1;
			if (actionForBit(alt2) == wantAct) return alt2;
			for (const auto& extra : kExtraSlots)
			{
				if (projectedKc[extra.kcIdx] == wantAct)
					return extra.gcBit;
			}
			return pref;
		};

		Rollback::MappedShoulderRouting r{};
		r.gcBitForL  = pickSlot(srcL,  GameCube::BTN_L, GameCube::BTN_R, GameCube::BTN_Z);
		r.gcBitForR  = pickSlot(srcR,  GameCube::BTN_R, GameCube::BTN_L, GameCube::BTN_Z);
		r.gcBitForZL = pickSlot(srcZL, GameCube::BTN_Z, GameCube::BTN_L, GameCube::BTN_R);
		r.gcBitForZR = pickSlot(srcZR, GameCube::BTN_Z, GameCube::BTN_R, GameCube::BTN_L);
		return r;
	}

	inline bool IsProKeyConfigSliceEdited(const std::array<uint8_t, 60>& kc) noexcept
	{
		if ((kc[0x3Bu] & 0x10u) == 0u)
			return true;
		for (size_t i = 0u; i < kDefaultSmash4KeyConfigProSlice.size(); ++i)
		{
			if (kc[0x21u + i] != kDefaultSmash4KeyConfigProSlice[i])
				return true;
		}
		return false;
	}

	inline bool IsClassicKeyConfigSliceEdited(const std::array<uint8_t, 60>& kc) noexcept
	{
		// USA v304 cross_f.rpx 0x030C8A00 / 0x030C8A10: Classic Controller A+B Smash is bit 7 (0x80).
		if ((kc[0x3Bu] & 0x80u) == 0u)
			return true;
		for (size_t i = 0u; i < kDefaultSmash4KeyConfigClassicSlice.size(); ++i)
		{
			if (kc[0x2Eu + i] != kDefaultSmash4KeyConfigClassicSlice[i])
				return true;
		}
		return false;
	}

	// Deterministic projection of a VPAD/KPAD (GamePad / Pro / Classic / Xbox / PS / Keyboard)
	// KeyConfig slice into the GC HPAD slice (kc[0x00..0x0B] + kc[0x3B] bit 6) before S4MS/S4CP/S4SK
	// when 4Glory canonicalizes all human slots to HPAD (padSlot = 9 + slot).
	// Leaves kc[0x00..0x0B] untouched when src == GameCube, or when the player left the
	// Pro/GamePad/Classic tabs at factory defaults and explicitly customized the GameCube tab.
	inline bool ProjectActiveControllerKeyConfigToGc(std::array<uint8_t, 60>& kc, LocalPadSource src) noexcept
	{
		if (src == LocalPadSource::GameCube)
			return false;

		const bool proEdited = IsProKeyConfigSliceEdited(kc);
		const bool classicEdited = (src == LocalPadSource::Kpad) && IsClassicKeyConfigSliceEdited(kc);
		bool gcEdited = ((kc[0x3Bu] & 0x40u) == 0u);
		for (size_t i = 0u; i < kDefaultSmash4KeyConfigGcSlice.size(); ++i)
		{
			if (kc[i] != kDefaultSmash4KeyConfigGcSlice[i])
			{
				gcEdited = true;
				break;
			}
		}
		if (!proEdited && !classicEdited && gcEdited)
			return false;

		const bool useClassic = (!proEdited && classicEdited);
		if (useClassic)
		{
			ProjectFourShouldersToGcSlice(
				kc[0x2Fu], kc[0x30u], kc[0x2Eu], kc[0x31u],
				kDefaultSmash4KeyConfigClassicSlice[1], kDefaultSmash4KeyConfigClassicSlice[2],
				kDefaultSmash4KeyConfigClassicSlice[0], kDefaultSmash4KeyConfigClassicSlice[3],
				kc[0x00u], kc[0x01u], kc[0x02u]);
			kc[0x03u] = kc[0x32u]; // D-Up
			kc[0x04u] = kc[0x33u]; // D-Side
			kc[0x05u] = kc[0x34u]; // D-Down
			kc[0x06u] = kc[0x35u]; // A
			kc[0x07u] = kc[0x36u]; // B
			kc[0x08u] = kc[0x37u]; // R-Stick -> C-Stick
			kc[0x09u] = kc[0x39u]; // Y -> GC Y
			kc[0x0Au] = kc[0x38u]; // X -> GC X
			kc[0x0Bu] = kc[0x3Au]; // Tap Jump
			SpillFourthShoulderToFaceOrDpadSlot(kc, kc[0x2Fu], kc[0x30u], kc[0x2Eu], kc[0x31u]);
			// USA v304 cross_f.rpx 0x030C8A00: Classic Controller A+B Smash is bit 7 (0x80),
			// whereas bit 5 (0x20) is Wii Remote + Nunchuk A+B Smash (0x030C86A8).
			if ((kc[0x3Bu] & 0x80u) != 0u)
				kc[0x3Bu] |= 0x40u;
			else
				kc[0x3Bu] &= static_cast<uint8_t>(~0x40u);
			return true;
		}

		ProjectFourShouldersToGcSlice(
			kc[0x21u], kc[0x22u], kc[0x23u], kc[0x24u],
			kDefaultSmash4KeyConfigProSlice[0], kDefaultSmash4KeyConfigProSlice[1],
			kDefaultSmash4KeyConfigProSlice[2], kDefaultSmash4KeyConfigProSlice[3],
			kc[0x00u], kc[0x01u], kc[0x02u]);
		kc[0x03u] = kc[0x25u]; // D-Up
		kc[0x04u] = kc[0x26u]; // D-Side
		kc[0x05u] = kc[0x27u]; // D-Down
		kc[0x06u] = kc[0x28u]; // A
		kc[0x07u] = kc[0x29u]; // B
		kc[0x08u] = kc[0x2Au]; // R-Stick -> C-Stick
		kc[0x09u] = kc[0x2Cu]; // Y -> GC Y (PadGc bit 8 -> 0x030C8388 -> kc[0x09])
		kc[0x0Au] = kc[0x2Bu]; // X -> GC X (PadGc bit 7 -> 0x030C83A0 -> kc[0x0A])
		kc[0x0Bu] = kc[0x2Du]; // Tap Jump
		SpillFourthShoulderToFaceOrDpadSlot(kc, kc[0x21u], kc[0x22u], kc[0x23u], kc[0x24u]);
		if ((kc[0x3Bu] & 0x10u) != 0u)
			kc[0x3Bu] |= 0x40u;
		else
			kc[0x3Bu] &= static_cast<uint8_t>(~0x40u);
		return true;
	}

	inline bool ResolveLocalKeyConfigForNetplay(std::array<uint8_t, 60>& kcInOut,
	                                            bool isForGloryMode,
	                                            LocalPadSource activeSrc,
	                                            uint8_t localPadType = 0u) noexcept
	{
		if (!isForGloryMode || IsNativeKpadPadTypeU8(localPadType))
		{
			// Native Sideways Wiimote and Wiimote + Nunchuk slots run directly on PadKpad
			// and read kc[0x0C..0x13] / kc[0x14..0x20] + kc[0x3B] bit 5 natively without GC projection.
			Rollback::ResetActiveMappedShoulderRouting();
			return false;
		}
		const bool useClassic = (activeSrc == LocalPadSource::Kpad) &&
		                        !IsProKeyConfigSliceEdited(kcInOut) &&
		                        IsClassicKeyConfigSliceEdited(kcInOut);
		const bool projected = ProjectActiveControllerKeyConfigToGc(kcInOut, activeSrc);
		if (projected)
			Rollback::SetActiveMappedShoulderRouting(ComputeMappedShoulderRouting(kcInOut, useClassic));
		else
			Rollback::ResetActiveMappedShoulderRouting();
		return projected;
	}

	// Returns true when an active Smash 4 control tag explicitly disabled rumble in its
	// retail +0x40F4 be32 bitmask (sub_03021790: GC=0x8000, Wiimote=0x4000, Nunchuk=0x2000,
	// GamePad/Pro=0x1000, Classic/Aux=0x0800) for the local player's active controller source.
	inline constexpr bool IsActiveTagRumbleMutedForSource(bool hasActiveTag,
	                                                      uint32_t rumbleMask,
	                                                      LocalPadSource activeSrc,
	                                                      uint8_t kpadDevType = 31u) noexcept
	{
		if (!hasActiveTag)
			return false;
		uint32_t bit = 0x00001000u;
		if (activeSrc == LocalPadSource::GameCube)
		{
			bit = 0x00008000u;
		}
		else if (activeSrc == LocalPadSource::Kpad)
		{
			const uint8_t norm = Rollback::NormalizeKpadDevTypeForTitle(kpadDevType, false);
			if (norm == 0u)      bit = 0x00004000u; // Sideways Wiimote
			else if (norm == 1u) bit = 0x00002000u; // Wiimote + Nunchuk
			else if (norm == 2u) bit = 0x00000800u; // Classic Controller
			else                 bit = 0x00001000u; // Pro Controller (URCC)
		}
		return (rumbleMask & bit) == 0u;
	}

	// Host-level global rumble mute for the local player's active tag MUST apply ONLY during
	// active Online sessions (Online CSS, Stage Strike, Practice Queue, Launching/InMatchRollback).
	// In Offline Local Smash (1P-8P) and Training Mode, retail Smash 4 natively enforces each
	// port's own NameTag rumble setting per controller without Slot 0 muting P2-P8.
	inline constexpr bool ShouldApplyLocalTagHostRumbleMute(bool onlineMode,
	                                                        bool inOnlineStageStrike,
	                                                        State state,
	                                                        bool inPracticeQueue,
	                                                        bool hasActiveTag,
	                                                        uint32_t rumbleMask,
	                                                        LocalPadSource activeSrc,
	                                                        uint8_t kpadDevType = 31u) noexcept
	{
		const bool onlineActive =
			onlineMode || inOnlineStageStrike || inPracticeQueue ||
			state == State::Searching || state == State::RankedCharPick ||
			state == State::StageStriking ||
			state == State::LaunchingMatch || state == State::InMatchRollback;
		if (!onlineActive)
			return false;
		return IsActiveTagRumbleMutedForSource(hasActiveTag, rumbleMask, activeSrc, kpadDevType);
	}

	bool IsActiveTagRumbleMutedForCurrentPad() noexcept;

	// Verified USA v304 ui_character_db char_id (0..58, 200=Random) display names,
	// matching libs/smash4_online/src/vfs_assets.cpp (kUsaV304Fighters).
	inline constexpr const char* CanonicalSmash4FighterName(uint8_t fid) noexcept
	{
		switch (fid)
		{
		case 0: case 200: return "Random";
		case 1:  return "Mii Brawler";
		case 2:  return "Mii Swordfighter";
		case 3:  return "Mii Gunner";
		case 4:  return "Mario";
		case 5:  return "Donkey Kong";
		case 6:  return "Link";
		case 7:  return "Samus";
		case 8:  return "Yoshi";
		case 9:  return "Kirby";
		case 10: return "Fox";
		case 11: return "Pikachu";
		case 12: return "Luigi";
		case 13: return "Captain Falcon";
		case 14: return "Ness";
		case 15: return "Peach";
		case 16: return "Bowser";
		case 17: return "Zelda";
		case 18: return "Sheik";
		case 19: return "Marth";
		case 20: return "Mr. Game & Watch";
		case 21: return "Ganondorf";
		case 22: return "Falco";
		case 23: return "Wario";
		case 24: return "Meta Knight";
		case 25: return "Pit";
		case 26: return "Zero Suit Samus";
		case 27: return "Olimar";
		case 28: return "Diddy Kong";
		case 29: return "King Dedede";
		case 30: return "Ike";
		case 31: return "Lucario";
		case 32: return "R.O.B.";
		case 33: return "Toon Link";
		case 34: return "Charizard";
		case 35: return "Sonic";
		case 36: return "Dr. Mario";
		case 37: return "Rosalina & Luma";
		case 38: return "Wii Fit Trainer";
		case 39: return "Little Mac";
		case 40: return "Villager";
		case 41: return "Palutena";
		case 42: return "Robin";
		case 43: return "Duck Hunt";
		case 44: return "Bowser Jr.";
		case 45: return "Shulk";
		case 46: return "Jigglypuff";
		case 47: return "Lucina";
		case 48: return "Dark Pit";
		case 49: return "Greninja";
		case 50: return "Pac-Man";
		case 51: return "Mega Man";
		case 52: return "Mewtwo";
		case 53: return "Ryu";
		case 54: return "Lucas";
		case 55: return "Roy";
		case 56: return "Cloud";
		case 57: return "Bayonetta";
		case 58: return "Corrin";
		case 219: return "Giga Bowser";
		case 220: return "Wario-Man";
		case 221: return "Giga Mac";
		default: return "Fighter";
		}
	}

	// Costume-aware USA v304 fighter name for Koopaling alts (Bowser Jr. fid=44, cid 1..7)
	// and Alph (Olimar fid=27, cid 4..7); delegates all other fighters to CanonicalSmash4FighterName.
	inline constexpr const char* CanonicalSmash4FighterNameWithCostume(uint8_t fid, uint8_t costumeId) noexcept
	{
		if (fid == 44u)
		{
			switch (costumeId)
			{
			case 0u: return "Bowser Jr.";
			case 1u: return "Larry";
			case 2u: return "Roy";
			case 3u: return "Wendy";
			case 4u: return "Iggy";
			case 5u: return "Morton";
			case 6u: return "Lemmy";
			case 7u: return "Ludwig";
			default: return "Bowser Jr.";
			}
		}
		if (fid == 27u && costumeId >= 4u && costumeId <= 7u)
			return "Alph";
		return CanonicalSmash4FighterName(fid);
	}

	// INVARIANT-TIMING(9s wall-clock grace past 0s turn timer so Game 2+ scene-load skew never
	// causes the waiting peer to abort before the acting peer's authoritative 30s auto-action arrives)
	inline constexpr int64_t kSssPeerTimeoutGraceMs = 9000;

	inline constexpr bool ShouldBroadcastRankedSssLocalAction(bool coreAvailable,
	                                                          bool stageSetupActSucceeded) noexcept
	{
		return !coreAvailable || stageSetupActSucceeded;
	}

	// Resolves local SaveData Mii slot (0..98) for Ranked SSS portrait lookup (/vol/save/common/texture/mtex_%02u_00.tex).
	// Strictly scoped to the local player (remote SaveData Mii indices never map onto local mtex files).
	template <typename ClassMatchFn>
	inline uint32_t ResolveRankedSssCardMiiSlot(bool isLocalPlayer,
	                                            bool isRandomLocked,
	                                            uint16_t fighterId,
	                                            uint32_t rememberedMiiSlot,
	                                            uint32_t liveCssMiiSlot,
	                                            ClassMatchFn&& classMatches) noexcept
	{
		constexpr uint32_t kInvalid = 0xFFFFFFFFu;
		if (!isLocalPlayer || isRandomLocked || fighterId < 1u || fighterId > 3u)
			return kInvalid;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);
		if (rememberedMiiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots &&
		    classMatches(rememberedMiiSlot, expectedClass))
		{
			return rememberedMiiSlot;
		}
		if (liveCssMiiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots &&
		    classMatches(liveCssMiiSlot, expectedClass))
		{
			return liveCssMiiSlot;
		}
		return kInvalid;
	}

	// Only arm the bounded 2.5s sync Vulkan pipeline compile window on MeleeScene (never
	// TrainingScene or PracticeScene, where sync compiles stall the PPC thread and starve AX audio).
	inline constexpr bool ShouldArmSceneLoadSyncCompileForScene(std::string_view sceneName) noexcept
	{
		return sceneName == "MeleeScene";
	}

	// True for Smash 4's in-game Mii Fighter Editor scenes (CharaMake*, excluding playable
	// CharaMakeTrialScene), where RenderManager::Capture bakes one-shot 1920x1080 Mii CSS
	// portraits (mtex_%02d_00.tex) and FFLInitCharModelGPUStep bakes face-mask RTTs.
	inline constexpr bool IsCharaMakeEditorSyncCompileScene(std::string_view sceneName) noexcept
	{
		return sceneName.size() >= 9u &&
		       sceneName.substr(0u, 9u) == "CharaMake" &&
		       sceneName != "CharaMakeTrialScene";
	}

	inline constexpr bool ResolveInCharaMakeEditorSceneOnSceneChange(
		std::string_view targetScene,
		bool currentInCharaMakeEditor) noexcept
	{
		if (targetScene == "SystemIngameCallScene" ||
		    (targetScene.size() >= 6u && targetScene.substr(0u, 6u) == "Common"))
		{
			return currentInCharaMakeEditor;
		}
		return IsCharaMakeEditorSyncCompileScene(targetScene);
	}

	inline bool IsValidCssFighterIconPos(float fx, float fy) noexcept
	{
		if (!std::isfinite(fx) || !std::isfinite(fy))
			return false;
		// Reject (0,0) uninitialized values and retail PanelMgr::getFighterIconPos not-found
		// sentinel (-1.0f, -1.0f) at 0x028C0B64..0x028C0B74 as well as CssCoin::ctor (-100,-100)
		// and Cursor::update parked (-10000,-10000) offscreen sentinels.
		if (std::fabs(fx) < 0.5f && std::fabs(fy) < 0.5f)
			return false;
		if (std::fabs(fx + 1.0f) < 0.01f && std::fabs(fy + 1.0f) < 0.01f)
			return false;
		return fx >= 0.0f && fx <= 1920.0f && fy >= 0.0f && fy <= 1080.0f;
	}

	inline bool IsValidCssFighterIconSize(float fw, float fh) noexcept
	{
		return std::isfinite(fw) && std::isfinite(fh) &&
		       fw >= 8.0f && fw <= 600.0f &&
		       fh >= 8.0f && fh <= 600.0f;
	}

	// Retail LocalCssBlock[slot]+0x18 placed-fighter state check (matches 0x0204F5F8..0x0204F614):
	// kind == 2 (Human), fighterId != 0xFF, and holderSlot == 0xFF (not held in hand).
	inline constexpr bool IsCssSlotRememberedPlaced(uint8_t kind, uint8_t fighterId, uint8_t holderSlot) noexcept
	{
		return kind == 2u && fighterId != 0xFFu && holderSlot == 0xFFu;
	}

	// Checks whether a placed CSS coin lies within its fighter's live PanelMgr roster tile rect
	// (mod-agnostic across Vanilla, 4xM 1.8.2, 4xM Dev, and custom chara.lm rosters). Returns false
	// if the coin drifted onto (-1,-1), (-100,-100), (-10000,-10000), or the bottom portrait card.
	inline bool IsPlacedCoinInsideFighterTileRect(
		float coinX,
		float coinY,
		float tileCenterX,
		float tileCenterY,
		float tileW,
		float tileH) noexcept
	{
		if (!IsValidCssFighterIconPos(coinX, coinY) || !IsValidCssFighterIconPos(tileCenterX, tileCenterY))
			return false;
		const float halfW = IsValidCssFighterIconSize(tileW, tileH) ? (tileW * 0.5f + 18.0f) : 72.0f;
		const float halfH = IsValidCssFighterIconSize(tileW, tileH) ? (tileH * 0.5f + 18.0f) : 56.0f;
		return std::fabs(coinX - tileCenterX) <= halfW &&
		       std::fabs(coinY - tileCenterY) <= halfH;
	}

	inline constexpr bool ShouldSyncPlacedCoinToTile(
		bool alreadySyncedSameFid,
		bool onlyIfOffTile,
		bool coinInsideTileRect) noexcept
	{
		if (!alreadySyncedSameFid)
			return true;
		return onlyIfOffTile && !coinInsideTileRect;
	}

	// Per-CSS-visit custom Mii restoration & explicit user-selection latch replacing
	// the brittle 45-frame cutoff. When the player explicitly picks a Mii via
	// MiiSelectWindow (onMiiSelected 0x0204CB30), userSelectedSlot latches so Game 2+
	// eager-restore never clobbers their new pick (including switching back to slot 0/1/2).
	struct CssVisitMiiRestoreState
	{
		static constexpr uint32_t kNoUserSelectedSlot = 0xFFFFFFFFu;
		std::atomic<bool> restored{ false };
		std::atomic<uint32_t> userSelectedSlot{ kNoUserSelectedSlot };

		void Reset() noexcept
		{
			restored.store(false, std::memory_order_release);
			userSelectedSlot.store(kNoUserSelectedSlot, std::memory_order_release);
		}
		bool IsRestored() const noexcept { return restored.load(std::memory_order_acquire); }
		void MarkRestored() noexcept { restored.store(true, std::memory_order_release); }
		void MarkUserSelected(uint32_t slot) noexcept
		{
			userSelectedSlot.store(slot, std::memory_order_release);
			restored.store(true, std::memory_order_release);
		}
		bool HasUserSelected() const noexcept
		{
			return userSelectedSlot.load(std::memory_order_acquire) != kNoUserSelectedSlot;
		}
		uint32_t UserSelectedSlot() const noexcept
		{
			return userSelectedSlot.load(std::memory_order_acquire);
		}
	};

	// #395: Never clear cursor->heldCoin (+0x20) or issue plugin-driven kVaCommitSlotEntry
	// while a native CSS sub-dialog (MiiSelectWindow / CustomFighterSelectWindow at
	// cssThis + 0x18C + slot*4) is open, because onMiiSelected (0x0204CB30) dereferences
	// cursor->heldCoin without a null check (CssCoin::getPos NULL+0x10 crash).
	inline constexpr bool ShouldClearStaleHeldCoinForSlot(uint8_t kind,
	                                                      uint8_t fid,
	                                                      uint8_t holderSlot,
	                                                      bool subDialogOpenForSlot) noexcept
	{
		if (subDialogOpenForSlot)
			return false;
		return (kind == 2u && fid != 0xFFu && holderSlot == 0xFFu);
	}

	inline constexpr bool ShouldDeferGuestCommitSlotEntry(bool anyCssSubDialogOpen) noexcept
	{
		return anyCssSubDialogOpen;
	}

	inline constexpr uint32_t ResolveMiiSelectedCoinPtr(uint32_t curHeldCoin,
	                                                    uint32_t slotCoin) noexcept
	{
		if (curHeldCoin >= 0x10000000u)
			return curHeldCoin;
		if (slotCoin >= 0x10000000u)
			return slotCoin;
		return 0u;
	}

	// Fail-closed guard for CharacterSelectSceneBase::onMiiSelected (0x0204CB30):
	// if cursor->heldCoin remains null/invalid even after attempting CursorManager recovery,
	// aborting before RunOriginal prevents a guaranteed NULL+0x10 read at CssCoin::getPos (0x028A2AF4).
	inline constexpr bool ShouldAbortMiiSelectedNullCoin(uint32_t effectiveHeldCoin) noexcept
	{
		return effectiveHeldCoin < 0x10000000u;
	}

	// #373: Retail PauseMenu State 4 -> State 6 spawns PhotoSaveTask::Start (0x02652EB8) ->
	// PhotoSaveTask::Run (0x02652904) without checking CanTakeSnapshot (0x02677778). Cancel the
	// task immediately as finished/failed (running=0, finished=1, result=-1) for both offline and
	// online play so State 6 destroys the task and restores interactive Pause (State 3) cleanly.
	inline constexpr bool ShouldInterceptPhotoSaveTaskStart() noexcept
	{
		return true;
	}

	inline bool CompleteCancelledPhotoSaveTaskBytes(uint8_t* taskBuf, size_t taskLen) noexcept
	{
		if (!taskBuf || taskLen < 0x14u)
			return false;
		taskBuf[0x01u] = 0u;
		taskBuf[0x03u] = 1u;
		taskBuf[0x10u] = 0xFFu;
		taskBuf[0x11u] = 0xFFu;
		taskBuf[0x12u] = 0xFFu;
		taskBuf[0x13u] = 0xFFu;
		return true;
	}

	// #393: Friend Room Custom Fighters toggle (strictly Rooms-only; always OFF in Ranked/Unranked/Direct).
	inline constexpr bool ResolveEffectiveRoomCustomFighters(bool inRoomSessionMode,
	                                                         bool roomCustomFighters) noexcept
	{
		return inRoomSessionMode && roomCustomFighters;
	}

	inline constexpr bool ShouldClearNonMiiCssSlotCustomMoves(uint8_t kind,
	                                                          uint8_t fid,
	                                                          bool customFightersEnabled) noexcept
	{
		if (kind == 1u)
			return true;
		if (fid >= 1u && fid <= 3u)
			return false;
		return !customFightersEnabled;
	}

	// Tracks per-slot PanelMgr::getFighterIconPos -> CssCoin::setPos alignment across CSS entry,
	// panel commits, and FFA <-> Team Battle rule switches so early (0,0) icon queries retry cleanly.
	struct CssCoinPositionSyncState
	{
		static constexpr uint8_t kDefaultRetryBudget = 45u;
		std::array<bool, 4> synced{ false, false, false, false };
		std::array<uint8_t, 4> syncedFid{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		std::array<uint8_t, 4> retryBudget{ kDefaultRetryBudget, kDefaultRetryBudget, kDefaultRetryBudget, kDefaultRetryBudget };

		void ResetAll() noexcept
		{
			synced.fill(false);
			syncedFid.fill(0xFFu);
			retryBudget.fill(kDefaultRetryBudget);
		}

		void InvalidateSlot(int slotIdx) noexcept
		{
			if (slotIdx < 0 || slotIdx >= 4)
				return;
			synced[slotIdx] = false;
			syncedFid[slotIdx] = 0xFFu;
			retryBudget[slotIdx] = kDefaultRetryBudget;
		}

		void MarkUnplaced(int slotIdx) noexcept
		{
			if (slotIdx < 0 || slotIdx >= 4)
				return;
			synced[slotIdx] = false;
			syncedFid[slotIdx] = 0xFFu;
			retryBudget[slotIdx] = kDefaultRetryBudget;
		}

		void RecordAttempt(int slotIdx, uint8_t fid, bool ok) noexcept
		{
			if (slotIdx < 0 || slotIdx >= 4)
				return;
			if (ok)
			{
				synced[slotIdx] = true;
				syncedFid[slotIdx] = fid;
				retryBudget[slotIdx] = 0u;
			}
			else
			{
				synced[slotIdx] = false;
				syncedFid[slotIdx] = 0xFFu;
				if (retryBudget[slotIdx] > 0u)
					--retryBudget[slotIdx];
			}
		}

		bool ShouldSyncSlot(int slotIdx, bool placed, uint8_t fid, bool forceRecheck) noexcept
		{
			if (slotIdx < 0 || slotIdx >= 4)
				return false;
			if (!placed || fid == 0xFFu)
			{
				MarkUnplaced(slotIdx);
				return false;
			}
			if (forceRecheck || (synced[slotIdx] && syncedFid[slotIdx] != fid))
				InvalidateSlot(slotIdx);
			if (synced[slotIdx] && syncedFid[slotIdx] == fid)
				return false;
			return retryBudget[slotIdx] > 0u;
		}
	};
	LocalPadSource GetActiveLocalPadSource();
	uint32_t GetActiveLocalGcPort();
	void SetActiveLocalGcPort(uint32_t port) noexcept;
	uint32_t GetActiveLocalKpadChannel();
	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);
	void FilterGCAdapterPortsForAdapter(uint32_t adapterIndex,
	                                    std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);
	void FilterSingleGcAdapterPort(uint32_t globalPort,
	                               GameCube::PadStatus& pad,
	                               uint8_t connectedPortMask);
	bool ApplyOfflineGcSubframePacket(uint32_t port, GameCube::PadStatus* samples,
	                                  size_t& inOutCount, size_t capacity);
	bool ShouldBlockSecondaryGcAdapter();

	// Resolves the real live online session input delay (0..6f) when in an active online
	// rollback match instead of reading settings.xml's stale hardcoded default (2f) in Auto mode.
	inline int ResolveLiveOnlineSessionInputDelay(
		bool inMatchRollback,
		bool netHudConnected,
		int netHudInputDelay,
		bool hasTransportDelay,
		int transportInputDelay,
		int fallbackEffectiveDelay) noexcept
	{
		if (inMatchRollback && netHudConnected && netHudInputDelay >= 0)
			return std::clamp<int>(netHudInputDelay, 0, 9);
		if (hasTransportDelay && transportInputDelay >= 0)
			return std::clamp<int>(transportInputDelay, 0, 9);
		return std::clamp<int>(fallbackEffectiveDelay, 0, 9);
	}

	void OpenCodePrompt(CodePromptKind kind);
	void ChooseWithFriendsOption(int optionIndex); // 0=Direct 1v1, 1=Create Room, 2=Join Room
	void SetKeypadText(const std::string& text);
	void KeypadAppendChar(char ch);
	void KeypadBackspace();
	void KeypadClear();
	void SubmitCodePrompt(const std::string& code);
	void CancelCodePrompt();
	void SetRoomRules(const RoomRulesConfig& rules);
	void SetRoomRulesTab(int tab);
	void CycleRoomRuleRow(int row, int delta);
	void RespondRankedPingCheck(bool accept);
	void SetPingCheckThresholdMs(uint32_t ms);
	void TriggerTestDesync(bool enabled);
	bool SendChatText(const std::string& text);
	void NotifyChatTyping(bool active);
	bool InjectPeerChatMessage(const std::string& sender, const std::string& code, const std::string& text, int color);
	bool ReportChatUser(const std::string& uid, const std::string& reason = {});
	void SetChatUserHidden(const std::string& uid, bool hidden);
	bool IsChatUserHidden(const std::string& uid);
	void SetChatForceOpen(bool open);
	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[8], const GameCube::PadStatus gcInputs[8],
	                            uint32_t checksum);
	bool StartReplayPlayback(const std::string& path, std::string& errOut);
	void SetRoomBarFocus(bool focused, int idx = 0);
	void TriggerRoomBarButton(int idx); // 0=Rules, 1=Teams, 2=Vis, 3=SitOut
	bool IsRoomCodeHidden() noexcept;
	void SetRoomCodeHidden(bool hidden);
	bool ToggleRoomCodeHidden();
	void ToggleStageSwitchEntry(uint16_t stageId);
	void SetStageSwitchCursor(int idx);
	void SelectRulesetByIndex(int idx);
	void TriggerRoomSetAction(bool resume);
	void AcceptKeypadSuggestion();
	void CycleKeypadSuggestion(int delta);

	// Milestone 3: Rooms (matching docs/design/rooms.md), Stage Striking, QuickChat & Spectate controls.
	void EnsureOnlineCoreInit();
	bool RoomCreate(bool isPublic = true, bool teams = false);
	bool RoomJoin(const std::string& roomCode);
	bool RoomLeave();
	void RoomSetReady(bool ready);
	bool RoomSetSlot(int slot0to3, bool open);
	bool RoomCycleVisibility();
	bool RoomCycleTeamsMode();
	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis);
	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode);
	bool RoomSetTeamColor(uint8_t team0to2);
	bool RoomSetSitOut(int slot0to7, bool sitOut);
	bool RoomSetWatching(bool watching);
	bool RoomSetRotation(uint8_t rotationPolicy, uint8_t activeSeatCap = 0u, uint8_t maxWinStreak = 0u);
	bool RoomKick(int slot0to7);
	bool StartRoomWatch();
	void StopRoomWatch();
	bool IsRoomWatchActive() noexcept;

	inline const char* BuildRoomRotationModeShortLabel(uint8_t rotationPolicy) noexcept
	{
		switch (rotationPolicy)
		{
		case 1u: return "WINNER STAYS";
		case 2u: return "LOSER STAYS";
		case 3u: return "ROUND ROBIN";
		default: return "BENCH";
		}
	}

	// Returns 1-based queue position (1 = Up Next, 2..6 = Queue #2..#6), or 0 if not in benchQueueSlots.
	inline uint8_t FindRoomSlotBenchQueuePos(const BrawlOnlineCore::RoomSnapshot& rm, int slot) noexcept
	{
		if (slot < 0 || slot >= 8)
			return 0u;
		for (size_t i = 0; i < rm.benchQueueSlots.size() && i < 8u; ++i)
		{
			if (static_cast<int>(rm.benchQueueSlots[i]) == slot)
				return static_cast<uint8_t>(i + 1u);
		}
		return 0u;
	}

	// Resolves localSlot across all 0..7 room slots for CSS panel click hooks without aliasing
	// benched members (slots 4..7) onto Panel 0.
	inline int ResolveRoomPanelClickLocalSlot(const BrawlOnlineCore::RoomSnapshot& rm) noexcept
	{
		return (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()))
			? rm.localSlot : -1;
	}

	// Builds deterministic ordered bench entries for the 8P Room CSS Bench Strip.
	// Queued fighters appear first in authoritative server rotation order (index 0 = Up Next),
	// followed by any remaining occupied sitting-out/watching bench members sorted by slot.
	inline std::vector<RoomBenchStripEntry> BuildRoomBenchEntries(const BrawlOnlineCore::RoomSnapshot& rm)
	{
		std::vector<RoomBenchStripEntry> out;
		if (!rm.inRoom || rm.slots.empty())
			return out;
		std::array<bool, 8> emitted{};
		auto appendSlot = [&](int s, uint8_t qPos, bool voluntary) {
			if (s < 0 || s >= static_cast<int>(rm.slots.size()) || s >= 8)
				return;
			if (emitted[static_cast<size_t>(s)])
				return;
			const auto& sl = rm.slots[static_cast<size_t>(s)];
			if (!sl.occupied)
				return;
			emitted[static_cast<size_t>(s)] = true;
			RoomBenchStripEntry e{};
			e.slot = static_cast<uint8_t>(s);
			e.displayName = !sl.name.empty() ? sl.name : ("Player " + std::to_string(s + 1));
			e.queuePosition = qPos;
			e.watching = sl.watching;
			e.voluntarySitOut = voluntary;
			e.isHost = sl.host || (rm.hostSlot == s);
			e.isLocal = (rm.localSlot == s);
			e.isUpNext = (qPos == 1u);
			out.push_back(std::move(e));
		};
		uint8_t nextPos = 1u;
		for (uint8_t qs : rm.benchQueueSlots)
		{
			if (qs < rm.slots.size() && rm.slots[qs].occupied && (rm.slots[qs].sittingOut || rm.slots[qs].watching))
			{
				appendSlot(static_cast<int>(qs), nextPos, false);
				++nextPos;
			}
		}
		for (int s = 0; s < static_cast<int>(rm.slots.size()) && s < 8; ++s)
		{
			const auto& sl = rm.slots[static_cast<size_t>(s)];
			if (!sl.occupied || emitted[static_cast<size_t>(s)])
				continue;
			if (sl.sittingOut || sl.watching || s >= 4)
			{
				const bool voluntary = (rm.rotationPolicy != 0u) && sl.sittingOut && !sl.watching;
				appendSlot(s, 0u, voluntary);
			}
		}
		return out;
	}

	// Computes collision-free full-width flush-bottom 16:9 layout for the unified 8P Room CSS
	// Ticker Bar (Bench Strip on left + optional RoomWatch offer on right).
	// Hidden automatically in plain 1v1/2v2/4P Manual rooms when no bench/sit-out or RoomWatch
	// offer is active, during live gameplay, RoomWatch, and modal prompts; lifts cleanly above
	// BottomTickerFallback on custom CSS mods so zero overlap ever occurs.
	inline RoomBenchStripLayout ComputeRoomBenchStripLayout(
		bool onOnlineCss,
		bool inRoomMode,
		bool inRoom,
		bool inMatchOrWatch,
		bool modalOrChatOpen,
		uint8_t rotationPolicy,
		size_t benchEntryCount,
		CssChromePlacementMode chromeMode,
		float gx,
		float gy,
		float gw,
		float gh,
		float sc,
		bool showRoomWatchOffer = false) noexcept
	{
		RoomBenchStripLayout lay{};
		if (!onOnlineCss || !inRoomMode || !inRoom || inMatchOrWatch || modalOrChatOpen)
			return lay;
		if (rotationPolicy == 0u && benchEntryCount == 0u && !showRoomWatchOffer)
			return lay;

		lay.visible = true;
		lay.liftedAboveBottomTicker = (chromeMode == CssChromePlacementMode::BottomTickerFallback);
		// Full-width flush-bottom 40px ticker bar at 1080p (y = 1040..1080, x = 0..1920):
		// starts strictly below all 4 native card corner icons and ends flush at viewport bottom
		// with zero card bleed underneath and zero left/right overhang.
		const float barH = std::clamp(std::round(gh * (40.0f / 1080.0f)), 26.0f, 64.0f);
		lay.barX0 = gx;
		lay.barX1 = gx + gw;
		if (lay.liftedAboveBottomTicker)
		{
			lay.barY1 = gy + 0.946f * gh;
			lay.barY0 = lay.barY1 - barH;
		}
		else
		{
			lay.barY1 = gy + gh;
			lay.barY0 = lay.barY1 - barH;
		}
		const float barW = std::max(120.0f, lay.barX1 - lay.barX0);
		lay.modeTagW = std::clamp(176.0f * sc, 116.0f, barW * 0.28f);
		const float availChipsW = std::max(0.0f, barW - lay.modeTagW - 24.0f * sc);
		const float minChipW = std::clamp(124.0f * sc, 88.0f, 220.0f);
		const size_t fitCount = (availChipsW > 0.0f) ? static_cast<size_t>(availChipsW / minChipW) : 0u;
		const size_t capChips = std::clamp<size_t>(fitCount, 1u, 6u);
		if (benchEntryCount <= capChips)
		{
			lay.maxVisibleChips = benchEntryCount;
			lay.overflowCount = 0u;
		}
		else
		{
			const size_t keep = (capChips > 1u) ? (capChips - 1u) : 1u;
			lay.maxVisibleChips = keep;
			lay.overflowCount = benchEntryCount - keep;
		}
		return lay;
	}

	// Deterministic converter from Smash 4 MatchResult / abort state to RoomMatchOutcome wire payload.
	inline RoomRotationOutcomeSummary ResolveRoomRotationMatchOutcome(
		bool teamBattle,
		const std::array<PlayerSetup, 8>& players,
		uint8_t winnerSlot,
		uint8_t winnerTeam,
		bool validWinner,
		bool isNoContest,
		bool isDisconnectForfeit,
		uint8_t forfeiterMask,
		const std::array<uint8_t, 4>& rawRanks) noexcept
	{
		RoomRotationOutcomeSummary out{};
		if (isNoContest)
		{
			out.outcomeKind = static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kNoContestOrAbort);
			return out;
		}
		if (isDisconnectForfeit)
		{
			out.outcomeKind = static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kDisconnectForfeit);
			out.forfeiterMask = forfeiterMask;
			for (uint8_t s = 0u; s < 4u; ++s)
			{
				if (!players[s].active)
					continue;
				if ((forfeiterMask & static_cast<uint8_t>(1u << s)) != 0u)
				{
					out.placements[s] = 3u;
				}
				else
				{
					out.winnerMask |= static_cast<uint8_t>(1u << s);
					out.placements[s] = 0u;
					if (teamBattle && out.winnerTeam == 0xFFu && players[s].teamId <= 1u)
						out.winnerTeam = players[s].teamId;
				}
			}
			return out;
		}
		out.outcomeKind = static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kNormal);
		if (!validWinner)
		{
			for (uint8_t s = 0u; s < 4u; ++s)
				if (players[s].active)
					out.placements[s] = 0u;
			return out;
		}
		if (teamBattle)
		{
			uint8_t resolvedTeam = (winnerTeam <= 1u) ? winnerTeam : 0xFFu;
			if (resolvedTeam == 0xFFu && winnerSlot < 4u && players[winnerSlot].active && players[winnerSlot].teamId <= 1u)
				resolvedTeam = players[winnerSlot].teamId;
			out.winnerTeam = resolvedTeam;
			for (uint8_t s = 0u; s < 4u; ++s)
			{
				if (!players[s].active)
					continue;
				if (resolvedTeam <= 1u && players[s].teamId == resolvedTeam)
				{
					out.winnerMask |= static_cast<uint8_t>(1u << s);
					out.placements[s] = 0u;
				}
				else
				{
					out.placements[s] = 1u;
				}
			}
			return out;
		}
		if (winnerSlot < 4u && players[winnerSlot].active)
		{
			out.winnerMask = static_cast<uint8_t>(1u << winnerSlot);
			for (uint8_t s = 0u; s < 4u; ++s)
			{
				if (!players[s].active)
					continue;
				if (s == winnerSlot)
					out.placements[s] = 0u;
				else
					out.placements[s] = (rawRanks[s] > 0u && rawRanks[s] < 0xFFu) ? rawRanks[s] : 1u;
			}
		}
		return out;
	}

	// Pure BrawlOnline-clear Room CSS status line builder (unit-tested in CTest).
	inline std::string BuildRoomCssStatusLine(
		const BrawlOnlineCore::RoomSnapshot& rm,
		bool localReady,
		bool localCoinPlaced)
	{
		if (!rm.inRoom)
			return rm.statusText.empty() ? "Connecting to room..." : rm.statusText;
		if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()))
		{
			const auto& localSl = rm.slots[static_cast<size_t>(rm.localSlot)];
			if (localSl.watching)
				return "Watching match - Press B to return";
			if (localSl.sittingOut)
			{
				if (rm.rotationPolicy != 0u)
				{
					const uint8_t qPos = FindRoomSlotBenchQueuePos(rm, rm.localSlot);
					if (qPos == 1u)
						return "Up next - waiting for current match";
					if (qPos > 1u)
						return "In queue (#" + std::to_string(qPos) + ") - waiting for your turn";
					return "Sitting out - Press START to join queue";
				}
				return "Sitting out - Press START to play";
			}
		}
		int activePlaying = 0;
		bool hasTeam0 = false;
		bool hasTeam1 = false;
		bool hasTeam2 = false;
		for (const auto& sl : rm.slots)
		{
			if (!sl.occupied || sl.sittingOut || sl.watching)
				continue;
			++activePlaying;
			if (sl.team == 0u) hasTeam0 = true;
			else if (sl.team == 1u) hasTeam1 = true;
			else hasTeam2 = true;
		}
		if (activePlaying < 2)
			return "Need 2 players";
		if (rm.teams)
		{
			const int distinctTeams = (hasTeam0 ? 1 : 0) + (hasTeam1 ? 1 : 0) + (hasTeam2 ? 1 : 0);
			if (distinctTeams < 2)
				return "Need 2 teams";
		}
		if (!localReady)
			return localCoinPlaced ? "Press START to ready" : "Select your character";
		std::string waitingNames;
		int waitingCount = 0;
		for (int i = 0; i < static_cast<int>(rm.slots.size()); ++i)
		{
			const auto& sl = rm.slots[static_cast<size_t>(i)];
			if (!sl.occupied || sl.sittingOut || sl.watching || i == rm.localSlot)
				continue;
			if (sl.ready && !sl.inGame)
				continue;
			if (waitingCount > 0)
				waitingNames += ", ";
			waitingNames += !sl.name.empty() ? sl.name : ("Player " + std::to_string(i + 1));
			++waitingCount;
		}
		if (waitingCount > 0)
			return "Waiting on: " + waitingNames;
		return "Starting match...";
	}
	void EnterStageSelectForStrike(const MatchSetup& setup, int localPort,
	                               const std::vector<uint16_t>& starters = {},
	                               const std::vector<uint16_t>& counterpicks = {},
	                               bool beginSetup = true,
	                               bool directAnyonePicks = false);
	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters = {},
	                     const std::vector<uint16_t>& counterpicks = {},
	                     bool enterStageSelect = false,
	                     bool rankedMode = true,
	                     bool directAnyonePicks = false,
	                     bool teamBattle = false);
	bool StageSetupAct(uint8_t stageId);
	void StageSetupEnd();
	bool SendQuickChat(uint8_t group, uint8_t dir, std::string& sentTextOut);
	void AbortSpectate();

	// Trigger clean LRAS / quit-to-CSS abort (L+R+A+START held 15f or harness helper).
	void TriggerLras();

	// Inject a MatchHandover through the exact production path (S4MS -> S4SS -> GekkoNet -> MeleeScene).
	void InjectTestHandover(const BrawlOnlineCore::MatchHandover& ho, bool skipStageStrike = false,
	                        bool enableCharPick = false, bool skipPingCheck = false);

	// Configure post-match behavior for the active online match.
	void SetSaltyRunback(bool enabled);
	void SetAutoSkipResults(bool enabled);

	// Test-only mock room state injection for headless Room CSS verification (zero effect unless called).
	void SetMockRoomState(const BrawlOnlineCore::RoomSnapshot& snap);
	void ClearMockRoomState();

	// Telemetry snapshot for RollbackHarness (`smash4_status`).
	void FillHarnessStatusJson(picojson::object& out);

	// Mixes a per-game counter into a base match seed using SplitMix64 finalizer so
	// repeated Room games sharing the same matchId never lock onto the same starter stage or PRNG seed.
	// gameCounter == 0 returns baseSeed unchanged for backward compatibility with older peers.
	inline constexpr uint64_t MixMatchSeedWithGameCounter(uint64_t baseSeed, uint32_t gameCounter) noexcept
	{
		if (gameCounter == 0u)
			return (baseSeed != 0ull) ? baseSeed : 0x534D345355533330ULL;
		uint64_t s = baseSeed ^ (static_cast<uint64_t>(gameCounter) * 0x9E3779B97F4A7C15ULL);
		s ^= (s >> 30);
		s *= 0xBF58476D1CE4E5B9ULL;
		s ^= (s >> 27);
		s *= 0x94D049BB133111EBULL;
		s ^= (s >> 31);
		return (s != 0ull) ? s : 0x534D345355533330ULL;
	}

	// Deterministic starter stage selector shared by matchmaking handover and room rules sync.
	inline uint8_t SelectDeterministicStarterStage(const std::vector<uint16_t>& starters,
	                                               uint64_t matchSeed,
	                                               uint32_t gameCounter = 0u) noexcept
	{
		uint8_t valid[32]{};
		size_t count = 0u;
		for (uint16_t sid : starters)
		{
			if (sid < 0xFFu && count < std::size(valid))
				valid[count++] = static_cast<uint8_t>(sid);
		}
		if (count == 0u)
			return 1u;
		const uint64_t effectiveSeed = (gameCounter != 0u)
			? MixMatchSeedWithGameCounter(matchSeed, gameCounter)
			: matchSeed;
		return valid[static_cast<size_t>(effectiveSeed % static_cast<uint64_t>(count))];
	}

	// Family-weighted deterministic stage draw for Unranked Game 1 and fallback random launches.
	inline uint8_t SelectDeterministicWeightedStage(
		const std::vector<uint16_t>& stages,
		const std::vector<std::vector<uint8_t>>& linkedStages,
		uint64_t baseSeed,
		uint32_t gameIndex = 0u,
		uint8_t prevStageId = 0xFFu) noexcept
	{
		return smash4_online::draw_weighted_stage_deterministic_u16(
			baseSeed, gameIndex, stages, linkedStages, prevStageId);
	}

	// Family-weighted shuffle-bag sequence draw for Room stageChoice="random" keyed on
	// (baseSeed, roomMatchSeq) so Host and Guest always agree identically across sequential games
	// with zero back-to-back same-family repeats.
	inline uint8_t SelectRoomRandomBagStage(
		const std::vector<uint16_t>& stages,
		const std::vector<std::vector<uint8_t>>& linkedStages,
		uint64_t baseSeed,
		uint32_t roomMatchSeq) noexcept
	{
		const uint32_t drawIdx = (roomMatchSeq > 0u) ? (roomMatchSeq - 1u) : 0u;
		return smash4_online::draw_weighted_stage_from_bag_index_u16(
			baseSeed, drawIdx, stages, linkedStages);
	}

	// Family-weighted shuffle-bag sequence draw for Unranked Game 1 (gameIndex=0) and rematches
	// (gameIndex=1..N), sharing one canonical outer-family + inner-variant bag across the set.
	inline uint8_t SelectUnrankedRandomBagStage(
		const std::vector<uint16_t>& stages,
		const std::vector<std::vector<uint8_t>>& linkedStages,
		uint64_t baseSeed,
		uint32_t gameIndex = 0u) noexcept
	{
		return smash4_online::draw_weighted_stage_from_bag_index_u16(
			baseSeed, gameIndex, stages, linkedStages);
	}

	// Codepoint-safe UTF-8 truncator so multi-byte Japanese/Unicode player names are never
	// sliced mid-character when formatted for Smash 4 CSS panel headers.
	inline std::string TruncateUtf8Codepoints(std::string_view utf8, size_t maxCodepoints)
	{
		if (maxCodepoints == 0u || utf8.empty())
			return {};
		size_t cpCount = 0u;
		size_t bytePos = 0u;
		const size_t n = utf8.size();
		while (bytePos < n)
		{
			const uint8_t lead = static_cast<uint8_t>(utf8[bytePos]);
			size_t cpLen = 1u;
			if ((lead & 0x80u) == 0u)
				cpLen = 1u;
			else if ((lead & 0xE0u) == 0xC0u)
				cpLen = 2u;
			else if ((lead & 0xF0u) == 0xE0u)
				cpLen = 3u;
			else if ((lead & 0xF8u) == 0xF0u)
				cpLen = 4u;
			if (bytePos + cpLen > n)
				break;
			bool validCont = true;
			for (size_t k = 1u; k < cpLen; ++k)
			{
				if ((static_cast<uint8_t>(utf8[bytePos + k]) & 0xC0u) != 0x80u)
				{
					validCont = false;
					break;
				}
			}
			if (!validCont)
			{
				++bytePos;
				continue;
			}
			if (cpCount >= maxCodepoints)
				break;
			bytePos += cpLen;
			++cpCount;
		}
		return std::string(utf8.substr(0u, bytePos));
	}

	// Pure helper writing canonical pre-Frame-0 GameFrameTimer counters (+0x14 MatchFrameCounter
	// and +0x20 TotalFrameCounter) in big-endian into a 40-byte GameFrameTimer buffer.
	inline void CanonicalizeMatchFrameTimerBuffer(uint8_t* timerBase40Bytes) noexcept
	{
		if (!timerBase40Bytes)
			return;
		auto writeBe32 = [](uint8_t* dst, uint32_t v) noexcept {
			dst[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			dst[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			dst[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			dst[3] = static_cast<uint8_t>(v & 0xFFu);
		};
		writeBe32(timerBase40Bytes + 0x14u, kCanonicalMatchFrameAtUnpaused12);
		writeBe32(timerBase40Bytes + 0x20u, kCanonicalMatchFrameAtUnpaused12);
	}

	// Pure helper canonicalizing Smash 4's MainLoop timing struct [0x1042B99C..0x1042B9CB]
	// (48 bytes) before Frame-0 S0 capture so asymmetric pre-match VSync accumulation (e.g.
	// Mii FFL bake / PreMatchConnect wait) can never trigger a 2nd Scene::Update tick.
	// Preserves 60Hz config fields (0x1042B994/98/B0) and catchupEnabled (0x1042B9C9).
	inline void CanonicalizeMainLoopTimingBuffer(uint8_t* timingBase48Bytes) noexcept
	{
		if (!timingBase48Bytes)
			return;
		auto writeBe32 = [](uint8_t* dst, uint32_t v) noexcept {
			dst[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			dst[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			dst[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			dst[3] = static_cast<uint8_t>(v & 0xFFu);
		};
		writeBe32(timingBase48Bytes + 0x00u, 0u); // 0x1042B99C frameAccum
		writeBe32(timingBase48Bytes + 0x04u, 0u); // 0x1042B9A0 catchupCount
		writeBe32(timingBase48Bytes + 0x08u, 1u); // 0x1042B9A4 updateSteps
		writeBe32(timingBase48Bytes + 0x0Cu, 0u); // 0x1042B9A8 catchupSteps
		writeBe32(timingBase48Bytes + 0x10u, 1u); // 0x1042B9AC lastTotalSteps
		writeBe32(timingBase48Bytes + 0x28u, 0u); // 0x1042B9C4 vsyncCount
		timingBase48Bytes[0x2Eu] = 0u;            // 0x1042B9CA didCatchup
	}

	// Unconditionally pins post-MainLoopSeam timing fields in [0x1042B99C..0x1042B9CB]
	// (frameAccum=0, updateSteps=1, catchupSteps=0, vsyncCount=0, didCatchup=0) and
	// reports whether rawSteps != 1 or rawVsync != 0 had to be drained.
	inline bool PinMainLoopSeamTimingBuffer(
		uint8_t* timingBase48Bytes,
		uint32_t* outRawSteps = nullptr,
		uint32_t* outRawVsync = nullptr) noexcept
	{
		if (!timingBase48Bytes)
			return false;
		auto readBe32 = [](const uint8_t* src) noexcept -> uint32_t {
			return (static_cast<uint32_t>(src[0]) << 24u) |
			       (static_cast<uint32_t>(src[1]) << 16u) |
			       (static_cast<uint32_t>(src[2]) << 8u) |
			       static_cast<uint32_t>(src[3]);
		};
		auto writeBe32 = [](uint8_t* dst, uint32_t v) noexcept {
			dst[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			dst[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			dst[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			dst[3] = static_cast<uint8_t>(v & 0xFFu);
		};
		const uint32_t rawSteps = readBe32(timingBase48Bytes + 0x08u);
		const uint32_t rawVsync = readBe32(timingBase48Bytes + 0x28u);
		if (outRawSteps)
			*outRawSteps = rawSteps;
		if (outRawVsync)
			*outRawVsync = rawVsync;
		writeBe32(timingBase48Bytes + 0x00u, 0u); // 0x1042B99C frameAccum
		writeBe32(timingBase48Bytes + 0x08u, 1u); // 0x1042B9A4 updateSteps
		writeBe32(timingBase48Bytes + 0x0Cu, 0u); // 0x1042B9A8 catchupSteps
		writeBe32(timingBase48Bytes + 0x28u, 0u); // 0x1042B9C4 vsyncCount
		timingBase48Bytes[0x2Eu] = 0u;            // 0x1042B9CA didCatchup
		return rawSteps != 1u || rawVsync != 0u;
	}

	// Bounded post-set Ranked chat grace window (60s) keyed strictly by completed match_id so
	// both players can exchange GGs on post-set Ranked CSS without leaking across opponents.
	inline constexpr uint64_t kPostSetRankedChatGraceMs = 60000u;
	inline constexpr uint32_t kPostSetRankedChatGraceSec = 60u;

	struct PostSetRankedChatGrace
	{
		bool active = false;
		std::string matchId;
		uint64_t armedAtMs = 0u;
		uint64_t expiresAtMs = 0u;

		void Clear() noexcept
		{
			active = false;
			matchId.clear();
			armedAtMs = 0u;
			expiresAtMs = 0u;
		}

		bool Arm(std::string_view completedMatchId, uint64_t nowMs,
		         uint64_t durationMs = kPostSetRankedChatGraceMs) noexcept
		{
			if (completedMatchId.empty() || durationMs == 0u)
			{
				Clear();
				return false;
			}
			if (active && matchId == completedMatchId)
			{
				// Idempotent re-arm (e.g. Results detach followed by Return-to-CSS):
				// never extend the original deadline.
				return IsOpen(nowMs, completedMatchId);
			}
			active = true;
			matchId.assign(completedMatchId.data(), completedMatchId.size());
			armedAtMs = nowMs;
			expiresAtMs = (UINT64_MAX - nowMs < durationMs) ? UINT64_MAX : (nowMs + durationMs);
			return true;
		}

		bool IsOpen(uint64_t nowMs, std::string_view expectedMatchId = {}) const noexcept
		{
			if (!active || matchId.empty())
				return false;
			if (nowMs >= expiresAtMs)
				return false;
			if (!expectedMatchId.empty() && matchId != expectedMatchId)
				return false;
			return true;
		}

		bool ExpireIfElapsed(uint64_t nowMs) noexcept
		{
			if (!active)
				return false;
			if (nowMs >= expiresAtMs)
			{
				Clear();
				return true;
			}
			return false;
		}
	};

	inline constexpr bool ShouldArmPostSetRankedChatGrace(
		bool wasRanked, bool inRoom, bool bo3Next, bool stayPaired,
		bool wasAborted, bool wasDesyncAbort, bool gameResultDecided,
		bool hasMatchId) noexcept
	{
		return wasRanked && !inRoom && !bo3Next && !stayPaired &&
		       !wasAborted && !wasDesyncAbort && gameResultDecided &&
		       hasMatchId;
	}

	// Chat (T) is active ONLY in multi-peer contexts (Rooms, active match/stage-strike handover,
	// live online matches, or an active match-keyed post-set Ranked grace window), never solo on
	// Unranked/Ranked/2v2 CSS.
	inline constexpr bool ResolveOnlineChatActive(
		bool inRoom, bool hasActiveHandover, bool inMatchNet, bool inMatchWithPlayers,
		bool postSetRankedGraceActive = false) noexcept
	{
		return inRoom || hasActiveHandover || inMatchNet || inMatchWithPlayers || postSetRankedGraceActive;
	}

	// Spectator Chat mode applies ONLY to standalone Live Spectate playback clients
	// (`Smash4Spectate::IsStandaloneCliMode()`). Active players streaming/uploading their own match
	// (`spectateUploading == true`) and in-process RoomWatch members (who share Room Chat inside
	// the room) MUST NEVER switch into public Spectator Chat mode (#396, Phase A2).
	inline constexpr bool ResolveOnlineChatIsSpectate(
		bool standaloneSpectateEnabled, bool spectateUploading, bool spectateWatching) noexcept
	{
		(void)spectateUploading;
		(void)spectateWatching;
		return standaloneSpectateEnabled;
	}

	// Room-only pre-match peer packets (`S4RM`, `S4IM`) may ONLY be accepted while in an
	// active Room session (`inRoomMode == true`), by a non-host guest (`localSlot != 0`),
	// from Room Host slot 0 (`senderSlot == 0`). Non-room peers (Ranked/Unranked/2v2/Direct)
	// must NEVER be allowed to inject room rules, stage pools, or item masks.
	inline constexpr bool ShouldAcceptInboundRoomPreMatchPacket(
		bool inRoomMode, uint8_t localSlot, uint8_t senderSlot) noexcept
	{
		return inRoomMode && localSlot != 0u && senderSlot == 0u;
	}

	// S4MS room-rules expectation bit (reserved[1] & 0x08) is strictly Room-only;
	// non-room peers must never arm `expectRoomRules`.
	inline constexpr bool ShouldExpectHostRoomRulesFromS4ms(
		bool inRoomMode, uint8_t localSlot, uint8_t senderSlot, uint8_t reservedFlags) noexcept
	{
		return ShouldAcceptInboundRoomPreMatchPacket(inRoomMode, localSlot, senderSlot) &&
		       ((reservedFlags & 0x08u) != 0u);
	}

	// Minimum simulation frame (>120f) and single-retry cap for mid-match desync recovery.
	// Deterministic early / Frame-0 / zero-rollback desyncs never auto-replay; Free-Play Rooms
	// (bestOf == 0) always return cleanly to Room CSS even if stageSetupActive is still true.
	inline constexpr uint64_t kDesyncReplayMinSimFrame = 121u;
	inline constexpr uint32_t kMaxMidMatchDesyncRetries = 1u;

	inline constexpr bool ShouldReplayStageOnDesync(
		bool isDesyncAbort, bool rankedNow, bool inRoomNow,
		uint8_t roomBestOf, bool stageSetupActive, uint32_t desyncRecoveryCount,
		uint64_t simFrame = UINT64_MAX, uint64_t rollbacksTriggered = 1u) noexcept
	{
		(void)stageSetupActive;
		const bool eligibleMode = rankedNow || (inRoomNow && roomBestOf >= 3u);
		const bool isMidMatchWithRollbacks =
			(simFrame >= kDesyncReplayMinSimFrame) && (rollbacksTriggered > 0u);
		return isDesyncAbort &&
		       eligibleMode &&
		       isMidMatchWithRollbacks &&
		       (desyncRecoveryCount <= kMaxMidMatchDesyncRetries);
	}

	// Resimulation-safe abort banner countdown stepper (P0-1): decrements strictly on live
	// frames (!isResimulating) so rollback resimulation bursts never burn down a 90-frame
	// desync/disconnect banner in 14..34 live frames.
	inline constexpr bool StepAbortBannerCountdown(int& countdownFrames, bool isResimulating) noexcept
	{
		if (isResimulating)
			return false;
		if (countdownFrames > 0)
			--countdownFrames;
		return countdownFrames <= 0;
	}

	// Deterministic fresh matchSeed for the single allowed mid-match DesyncReplay retry.
	inline constexpr uint64_t NextDesyncReplaySeed(uint64_t prevSeed, uint32_t retryIndex) noexcept
	{
		uint64_t z = prevSeed + 0x9E3779B97F4A7C15ULL * (static_cast<uint64_t>(retryIndex) + 1ULL);
		z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31u);
	}

	// Derives a fresh numeric session_id matchId string for DesyncReplay transport reconfiguration
	// without mutating the canonical handover matchId used for post-match telemetry.
	inline std::string BuildDesyncReplaySessionMatchId(std::string_view baseMatchId, uint32_t retryIndex)
	{
		uint64_t baseNum = 0u;
		bool hasDigits = false;
		for (char c : baseMatchId)
		{
			if (c < '0' || c > '9')
			{
				hasDigits = false;
				break;
			}
			hasDigits = true;
			baseNum = baseNum * 10u + static_cast<uint64_t>(c - '0');
			if (baseNum > 0xFFFFFFFFULL)
				baseNum &= 0xFFFFFFFFULL;
		}
		if (!hasDigits || baseNum == 0u)
		{
			uint64_t h = 14695981039346656037ULL;
			for (unsigned char c : baseMatchId)
			{
				h ^= c;
				h *= 1099511628211ULL;
			}
			baseNum = (h & 0x7FFFFFFFULL) | 1ULL;
		}
		uint32_t nextId = static_cast<uint32_t>((baseNum ^ (0x51A7B3D1u * (retryIndex + 1u))) & 0xFFFFFFFFu);
		if (nextId == 0u || nextId == static_cast<uint32_t>(baseNum & 0xFFFFFFFFu))
			nextId = static_cast<uint32_t>((baseNum + 1u) & 0xFFFFFFFFu);
		if (nextId == 0u)
			nextId = 1u;
		return std::to_string(nextId);
	}

	// Advances active game number for OnSimStart engage without inflating g1 -> g2 -> g3
	// on DesyncReplay retries (P0-1).
	inline constexpr uint32_t ResolveNextActiveGameNumber(uint32_t currentGameNumber, bool isDesyncReplayRetry) noexcept
	{
		if (isDesyncReplayRetry && currentGameNumber > 0u)
			return currentGameNumber;
		return currentGameNumber + 1u;
	}

	// 2P-4P Room S4MS negotiation (#296): if any Room member was launched before picking a fighter
	// (e.g. still booting when Host pressed Start Match) and all peers advertise S4CP capability,
	// route all peers cleanly into character pick instead of forcing Mario and timing out in S4SS.
	inline constexpr bool ResolveRoomCharPickNegotiation(
		bool inRoom, size_t playerCount,
		bool localNeedsPick, bool anyPeerNeedsPick, bool allPeersCapable) noexcept
	{
		return inRoom && playerCount >= 2u && playerCount <= 4u &&
		       allPeersCapable && (localNeedsPick || anyPeerNeedsPick);
	}

	// Multi-peer S4CP lock mask check (#296): all expected remote slots in a 2P/3P/4P Room
	// must lock their fighter before S4CP advances to Stage Select / match launch.
	inline constexpr bool AreAllExpectedS4cpPeersLocked(
		uint8_t expectedPeerMask, uint8_t lockedPeerMask) noexcept
	{
		return expectedPeerMask != 0u && ((lockedPeerMask & expectedPeerMask) == expectedPeerMask);
	}

	// Selects the authoritative peer Mii source for a remote slot in S4CP (#296):
	// In 3P/4P Rooms (playerCount > 2), NEVER fall back to legacy 2P singleton legacy2pMii
	// when slotMii is absent - otherwise Slot 2 would inherit Slot 1's Mii FFL/outfit/specials
	// and exit Mii grace wait before Slot 2's own S4MP packet arrives.
	inline const PlayerSetup* ResolveS4cpPeerMiiSource(
		size_t playerCount,
		bool useSlot,
		const PlayerSetup& slotMii,
		const PlayerSetup& legacy2pMii) noexcept
	{
		if (useSlot && slotMii.hasMii)
			return &slotMii;
		if (playerCount <= 2u && legacy2pMii.hasMii)
			return &legacy2pMii;
		return nullptr;
	}

	// Room S4CP pre-lock policy: when entering S4CP because the remote peer started without a
	// locked pick (needRoomCharPick=true), an already-locked local peer (localNeedsRoomCharPick=false)
	// enters pre-locked so both peers advance to Stage Select as soon as the unlocked peer locks.
	inline constexpr bool ShouldPreLockRoomCharPick(
		bool needRoomCharPick, bool localNeedsRoomCharPick) noexcept
	{
		return needRoomCharPick && !localNeedsRoomCharPick;
	}

	// Canonical 4Glory 6-character room code alphabet matching libs/smash4_online/src/matchmaking_client.cpp
	// kRoomAlphabet = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ" (digits 2-9 and A-Z excluding I, O).
	inline constexpr size_t kJoinRoomCodeMaxLen = 6u;

	inline constexpr bool IsJoinRoomCodeCharAllowed(char c) noexcept
	{
		const char u = (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
		return (u >= '2' && u <= '9') ||
		       (u >= 'A' && u <= 'Z' && u != 'I' && u != 'O');
	}

	inline constexpr bool IsConsonantRulesetCharAllowed(char c) noexcept
	{
		const char u = (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
		switch (u)
		{
		case 'B': case 'C': case 'D': case 'F': case 'G':
		case 'H': case 'J': case 'K': case 'L': case 'M':
		case 'N': case 'P': case 'Q': case 'R': case 'S':
		case 'T': case 'V': case 'W': case 'X': case 'Z':
			return true;
		default:
			return false;
		}
	}

	inline constexpr bool IsKeypadCharEnabledForPrompt(CodePromptKind kind, char ch) noexcept
	{
		if (ch == '<' || ch == '!' || ch == '+')
			return true;
		if (kind == CodePromptKind::JoinRoomCode)
			return IsJoinRoomCodeCharAllowed(ch);
		if (kind == CodePromptKind::RulesetCode)
			return IsConsonantRulesetCharAllowed(ch);
		return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '#';
	}

	inline constexpr size_t KeypadMaxLenForPrompt(CodePromptKind kind, bool isDirectAppend = false) noexcept
	{
		if (kind == CodePromptKind::JoinRoomCode)
			return kJoinRoomCodeMaxLen;
		if (kind == CodePromptKind::RulesetCode)
			return 6u;
		return isDirectAppend ? 10u : 12u;
	}

	// Minimum CSS update frame before Room localSlot CommitSlotEntry transition or
	// cursor0 recovery may fire (after Smash 4's CSS intro activates CursorManager::cursors[0]).
	inline constexpr uint32_t kRoomCssCursorReadyFrame = 22u;

	inline constexpr bool ShouldCommitRoomLocalSlotTransition(
		bool inRoom, int localSlot, int lastRoomLocalSlot, uint32_t cssF) noexcept
	{
		return inRoom &&
		       localSlot >= 0 && localSlot < 4 &&
		       localSlot != lastRoomLocalSlot &&
		       cssF >= kRoomCssCursorReadyFrame;
	}

	// Resolve the physical Smash 4 Wii U PadManager device index (0x1057581C[0..25],
	// verified in USA v304 PadManager::Init 0x03372014..0x033720EC):
	//   0      = VPAD 0 (Wii U GamePad)
	//   2..8   = KPAD 0..6 (Pro Controller / Wii Remote / Classic / mapped ch 0..6)
	//   9..16  = HPAD 0..7 (GameCube Adapter Ports 1..8)
	inline constexpr int8_t ResolveLocalPracticePadSlot(
		LocalPadSource src, uint32_t gcPort, uint32_t kpadChannel = 0u) noexcept
	{
		LocalOnlinePadBinding b{};
		b.source = src;
		b.gcPort = static_cast<uint8_t>(gcPort & 7u);
		b.kpadChannel = static_cast<uint8_t>((kpadChannel <= 6u) ? kpadChannel : 6u);
		return ResolveRetailPadSlot(b);
	}

	// Build the 8-slot appState + 0xB58 + s*12 + 0 pad-slot table when returning to CSS
	// from a netplay match: bind retSlot to the local player's real physical padSlot and
	// clear all non-local slots to 0xFF so CharacterSelectNormalScene activates cursors[retSlot] cleanly.
	inline constexpr std::array<uint8_t, 8> BuildPostMatchCssPadSlots(
		int retSlot, LocalPadSource activeSrc, uint32_t activeGcPort,
		uint32_t activeKpadChannel = 0u) noexcept
	{
		std::array<uint8_t, 8> slots{ 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		const int clampedSlot = (retSlot >= 0 && retSlot < 8) ? retSlot : 0;
		slots[static_cast<size_t>(clampedSlot)] =
			static_cast<uint8_t>(ResolveLocalPracticePadSlot(activeSrc, activeGcPort, activeKpadChannel));
		return slots;
	}

	// Build the 8-slot pad-slot table for Room CSS: when localSlot is 0..3, bind ONLY
	// localSlot to the active physical padSlot and clear every other slot to 0xFF;
	// when localSlot < 0 (Guest awaiting RoomReply), leave all slots 0xFF so
	// CursorManager::Init never binds cursor 0 onto Host's Slot 0 prematurely.
	inline constexpr std::array<uint8_t, 8> BuildRoomCssPadSlots(
		int localSlot, LocalPadSource activeSrc, uint32_t activeGcPort,
		uint32_t activeKpadChannel = 0u) noexcept
	{
		if (localSlot < 0 || localSlot >= 8)
			return { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		return BuildPostMatchCssPadSlots(localSlot, activeSrc, activeGcPort, activeKpadChannel);
	}

	// Build the 8-slot pad-slot table written BEFORE CursorManager::Init (0x0289E98C):
	// Retail Smash 4 invariant: GameState+0x4AC[s] may hold a physical padSlot ONLY when
	// LocalCssBlock[s].kind == 2 (Human). Pre-binding an Empty (kind==1) slot causes
	// CursorManager::Init to increment activeCursorCount without calling commitSlotEntry(kind=2),
	// saturating 1v1 maxCursors==1 and permanently trapping CursorManager::tryJoinAllPads.
	inline constexpr std::array<uint8_t, 8> BuildOnlineCssEntryPadSlots(
		int localSlot,
		bool slotAlreadyHuman,
		LocalPadSource activeSrc,
		uint32_t activeGcPort,
		uint32_t activeKpadChannel = 0u) noexcept
	{
		if (localSlot < 0 || localSlot >= 8 || !slotAlreadyHuman)
			return { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		return BuildPostMatchCssPadSlots(localSlot, activeSrc, activeGcPort, activeKpadChannel);
	}

	// Resolve which native CursorManager::cursors[idx] belongs to the local player:
	// 1v1 modes always use cursor 0; Room mode uses localSlot (0..3), or -1 while
	// awaiting RoomReply (never falling back to Slot 0 on a Guest!).
	inline constexpr int ResolveLocalCssCursorIdx(bool inRoom, int roomLocalSlot) noexcept
	{
		if (!inRoom)
			return 0;
		return (roomLocalSlot >= 0 && roomLocalSlot < 4) ? roomLocalSlot : -1;
	}

	// Checks whether the local room member is sitting out or watching across ALL room slots
	// (0..7, including 5P-8P overflow sit-out slots 4..7 that have no visual 0..3 CSS cursor).
	inline bool IsLocalRoomMemberSittingOutOrWatching(
		bool inRoom,
		int roomLocalSlot,
		const std::vector<BrawlOnlineCore::RoomSlotInfo>& slots) noexcept
	{
		if (!inRoom || roomLocalSlot < 0 || roomLocalSlot >= static_cast<int>(slots.size()))
			return false;
		const auto& sl = slots[static_cast<size_t>(roomLocalSlot)];
		return sl.sittingOut || sl.watching;
	}

	// Suppresses active-fighter match-end / lobby-return teardown hooks (HookMeleeOnExitResult,
	// HookState5ReturnToCss, Smash4Session doReturn, HookPushCss returningToCssNow) whenever
	// the client is watching a match in in-process RoomWatch mode.
	inline constexpr bool ShouldSuppressActiveFighterMatchTeardown(bool roomWatchActive) noexcept
	{
		return roomWatchActive;
	}

	// Reconcile local CSS ready/lock latches against authoritative room slot flags.
	// Whenever the local player is sitting out, watching, reconnecting (roomJoining), or the
	// authoritative backend/server snapshot says local ready is false (e.g. brief disconnect
	// rejoin or new-guest host unready), both g_roomLocalReady and g_onlineCssLock MUST clear
	// immediately so local CSS UI and server truth never diverge.
	inline constexpr bool ReconcileRoomLocalReadyAndCssLock(
		bool inRoom,
		int localSlot,
		bool localSittingOut,
		bool localWatching,
		bool charPickActive,
		bool& roomLocalReady,
		bool& onlineCssLock,
		bool roomJoining = false,
		bool authoritativeLocalReady = true) noexcept
	{
		const bool mustClear =
			roomJoining ||
			(localSlot >= 0 && (localSittingOut || localWatching || !authoritativeLocalReady));
		if (!inRoom || !mustClear)
			return false;
		bool changed = false;
		if (roomLocalReady)
		{
			roomLocalReady = false;
			changed = true;
		}
		if (!charPickActive && onlineCssLock)
		{
			onlineCssLock = false;
			changed = true;
		}
		return changed;
	}

	enum class RoomCssStartAction : uint8_t
	{
		ProceedNormal = 0,
		UnSitOut = 1,
		Block = 2,
	};

	// Decide what pressing START on Online CSS should do in Room mode:
	// 1) Block during post-strike char pick or while actively watching RoomWatch (never flip
	//    g_roomLocalReady / g_onlineCssLock locally while watching).
	// 2) If sitting out, ALWAYS un-sit-out BEFORE checking `locked` (so even a stale ready/lock
	//    latch can never deadlock START un-sit-out).
	// 3) Otherwise block if already locked/ready, else proceed to normal coin/ready lock.
	inline constexpr RoomCssStartAction ResolveRoomCssStartAction(
		bool inRoom,
		bool localSittingOut,
		bool localWatching,
		bool locked,
		bool postStrikePending) noexcept
	{
		if (postStrikePending)
			return RoomCssStartAction::Block;
		if (inRoom && localWatching)
			return RoomCssStartAction::Block;
		if (inRoom && localSittingOut)
			return RoomCssStartAction::UnSitOut;
		if (locked)
			return RoomCssStartAction::Block;
		return RoomCssStartAction::ProceedNormal;
	}

	// Resolve effective local room slot when RankedCharPick / Room S4CP is active and
	// the RoomSnapshot has not yet hydrated localSlot (e.g. Guest jumping straight from
	// joining -> kMatchFound before RoomReply arrives).
	inline constexpr int ResolveEffectiveRoomLocalSlot(
		bool inRoom, int roomLocalSlot, bool charPickActive, int charPickLocalSlot) noexcept
	{
		if (inRoom && roomLocalSlot >= 0 && roomLocalSlot < 8)
			return roomLocalSlot;
		if (charPickActive && charPickLocalSlot >= 0 && charPickLocalSlot < 8)
			return charPickLocalSlot;
		return roomLocalSlot;
	}

	// Resolve entry92[3] (holderSlot) for PrepareSlotEntry92 / CSS::commitSlotEntry:
	// when a local slot holds its own empty coin, holderSlot MUST equal slotIdx (0..3)
	// so CursorManager::syncCoins places coin[slotIdx] into cursors[slotIdx] (P1..P4).
	inline constexpr uint8_t ResolveSlotEntryHolderSlot(int slotIdx, bool isLocalHeldEmpty) noexcept
	{
		return (isLocalHeldEmpty && slotIdx >= 0 && slotIdx < 8)
			? static_cast<uint8_t>(slotIdx)
			: 0xFFu;
	}

	// Populate the base 92-byte CSS::commitSlotEntry (0x0290ADA4) payload.
	// Retail cross_f.rpx (0x028BA354..0x028BA3D4) checks:
	//   *(int32_t*)(slotEntry92 + 0x40) != -1  OR
	//   (*(uint8_t*)(LocalCssBlock + 0x45A) != 0 && *(int32_t*)(slotEntry92 + 0x38) != 0x40)
	// and renders the grey O custom-moves ring ("equip_mc") when true.
	// Non-Mii fighters and Empty slots MUST set dst[0x3C..0x43] to 0xFF and BE32(dst + 0x38) = 0x40.
	inline void ClearNonMiiCssSelectionCustomMoveFields(uint8_t* sel92,
	                                                    uint8_t kind,
	                                                    uint8_t fid) noexcept
	{
		if (!sel92)
			return;
		if (kind == 1u || fid < 1u || fid > 3u)
		{
			sel92[0x38u] = 0x00u;
			sel92[0x39u] = 0x00u;
			sel92[0x3Au] = 0x00u;
			sel92[0x3Bu] = 0x40u;
			std::memset(sel92 + 0x3Cu, 0xFF, 8u);
		}
	}

	struct NonMiiCustomMoveFields
	{
		bool active = false;
		std::array<uint8_t, 4> specials{};      // entry92[0x0C..0x0F]
		std::array<uint8_t, 12> customSetIds{}; // entry92[0x38..0x43] (setIdx BE32, slotId BE32, saveSlot BE32)
	};

	// Extract live non-Mii custom specials (+0x0C..+0x0F) and custom set IDs (+0x38..+0x43) from
	// an existing 92-byte CSS selection entry when Room Custom Fighters is enabled and the source
	// slot holds the same Human non-Mii fighter (#393).
	inline NonMiiCustomMoveFields ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(
		const uint8_t* srcEntry92,
		bool customFightersEnabled,
		uint8_t targetKind,
		uint8_t targetFid) noexcept
	{
		NonMiiCustomMoveFields out{};
		if (!srcEntry92 || !customFightersEnabled ||
		    targetKind != 2u || targetFid == 0xFFu ||
		    (targetFid >= 1u && targetFid <= 3u))
		{
			return out;
		}
		if (srcEntry92[0x06u] != 2u || srcEntry92[0x02u] != targetFid)
			return out;
		for (size_t i = 0u; i < 4u; ++i)
		{
			const uint8_t sp = srcEntry92[0x0Cu + i];
			out.specials[i] = (sp <= 2u) ? sp : 0u;
		}
		std::memcpy(out.customSetIds.data(), srcEntry92 + 0x38u, 12u);
		out.active = true;
		return out;
	}

	inline void InitSlotEntry92Base(uint8_t* dst,
	                                int slotIdx,
	                                bool isLocalHeldEmpty,
	                                uint8_t kind,
	                                uint8_t fid,
	                                uint8_t cid,
	                                uint8_t team,
	                                uint8_t handicap = 0u,
	                                const NonMiiCustomMoveFields* preservedCustomMoves = nullptr) noexcept
	{
		if (!dst)
			return;
		std::memset(dst, 0, 92);
		dst[0] = handicap;
		dst[1] = 0u;
		dst[2] = fid;
		dst[3] = ResolveSlotEntryHolderSlot(slotIdx, isLocalHeldEmpty);
		dst[4] = cid;
		dst[5] = team;
		dst[6] = kind;
		dst[7] = fid;
		dst[8] = cid;
		dst[9] = static_cast<uint8_t>(slotIdx);
		// dst[0x10..0x15] (equipStats[3]) remain 0.
		dst[22] = 0xFFu;
		dst[23] = 0xFFu;
		dst[24] = 0xFFu;
		if (kind == 1u || fid < 1u || fid > 3u)
		{
			ClearNonMiiCssSelectionCustomMoveFields(dst, kind, fid);
			std::memset(dst + 0x3Cu, 0xFF, 8u);
		}
		if (preservedCustomMoves && preservedCustomMoves->active &&
		    kind == 2u && fid != 0xFFu && !(fid >= 1u && fid <= 3u))
		{
			for (size_t i = 0u; i < 4u; ++i)
				dst[0x0Cu + i] = (preservedCustomMoves->specials[i] <= 2u) ? preservedCustomMoves->specials[i] : 0u;
			std::memcpy(dst + 0x38u, preservedCustomMoves->customSetIds.data(), 12u);
		}
	}

	// Gate CursorManager::tryJoinPad / CursorManager::activateCursor so a Room player can
	// ONLY activate cursors[localSlot] (never Slot 0 or another player's cursor) and never
	// activates a cursor while awaiting RoomReply or sitting out.
	inline constexpr bool CanActivateRoomCssCursor(
		bool inRoom, int roomLocalSlot, bool localSittingOut, uint32_t requestedCursorIdx) noexcept
	{
		if (!inRoom)
			return requestedCursorIdx == 0u;
		return roomLocalSlot >= 0 && roomLocalSlot < 4 &&
		       !localSittingOut &&
		       requestedCursorIdx == static_cast<uint32_t>(roomLocalSlot);
	}

	// Guard CursorManager::tryJoinPad / CursorManager::activateCursor across the entire
	// online Room CSS scene lifecycle, including CharacterSelectNormalScene::onEnter /
	// CursorManager::Init before frame 1 sets g_onCssLive (g_cssSceneThis != 0).
	inline constexpr bool ShouldGuardRoomCssCursorActivation(
		bool inRoomSessionMode,
		bool onlineCssSession,
		bool onCssLive,
		uint32_t cssSceneThis) noexcept
	{
		return inRoomSessionMode && onlineCssSession && (onCssLive || cssSceneThis != 0u);
	}

	struct RoomCharPickPanelResolution
	{
		bool inCharPickMatch = false;
		bool locked = false;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;
		int matchSlot = -1;
	};

	// Resolve a remote Room CSS panel's CharPick state strictly from its own participant entry
	// in MatchHandover + per-match-slot peer picks (g_charPickPeerSlots), preventing P2's pick
	// from ever bleeding onto P3/P4 in 3P+ rooms or onto non-participating room members.
	inline RoomCharPickPanelResolution ResolveRoomCharPickPanelState(
		const BrawlOnlineCore::RoomSlotInfo& roomSlot,
		const BrawlOnlineCore::MatchHandover& handover,
		const std::array<bool, 8>& peerLocked,
		const std::array<uint8_t, 8>& peerFighter,
		const std::array<uint8_t, 8>& peerCostume,
		int roomActiveRemoteCount) noexcept
	{
		RoomCharPickPanelResolution out{};
		auto eqAsciiCaseInsensitive = [](const std::string& a, const std::string& b) -> bool {
			if (a.size() != b.size() || a.empty())
				return false;
			for (size_t i = 0; i < a.size(); ++i)
			{
				const unsigned char ca = static_cast<unsigned char>(a[i]);
				const unsigned char cb = static_cast<unsigned char>(b[i]);
				const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32u) : ca;
				const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32u) : cb;
				if (la != lb)
					return false;
			}
			return true;
		};

		int matchedSlot = -1;
		// 1. Exact case-insensitive connectCode match (unambiguous across all room sizes).
		if (!roomSlot.code.empty())
		{
			for (const auto& p : handover.players)
			{
				if (p.isLocal || p.slot < 0 || p.slot >= 8)
					continue;
				if (eqAsciiCaseInsensitive(p.connectCode, roomSlot.code))
				{
					matchedSlot = p.slot;
					break;
				}
			}
		}
		// 2. Unique displayName fallback when connectCode is absent (guest accounts).
		if (matchedSlot < 0 && !roomSlot.name.empty())
		{
			int nameMatches = 0;
			int candidateSlot = -1;
			for (const auto& p : handover.players)
			{
				if (p.isLocal || p.slot < 0 || p.slot >= 8)
					continue;
				if (p.displayName == roomSlot.name)
				{
					++nameMatches;
					candidateSlot = p.slot;
				}
			}
			if (nameMatches == 1)
				matchedSlot = candidateSlot;
		}
		// 3. Strictly-2P anonymous fallback ONLY when there is exactly 1 remote participant
		//    in the handover AND exactly 1 active non-sitting-out remote slot in the room.
		if (matchedSlot < 0 && handover.players.size() == 2u && roomActiveRemoteCount == 1)
		{
			for (const auto& p : handover.players)
			{
				if (!p.isLocal && p.slot >= 0 && p.slot < 8)
				{
					matchedSlot = p.slot;
					break;
				}
			}
		}

		if (matchedSlot < 0 || matchedSlot >= 8)
			return out;
		out.inCharPickMatch = true;
		out.matchSlot = matchedSlot;
		out.locked = peerLocked[static_cast<size_t>(matchedSlot)];
		out.fighterId = peerFighter[static_cast<size_t>(matchedSlot)];
		out.costumeId = peerCostume[static_cast<size_t>(matchedSlot)];
		return out;
	}

	// Gate CSS fighter click / unselect handlers so a Room player can ONLY mutate their own
	// localSlot (never Slot 0 on a Guest or any other player's slot).
	inline constexpr bool CanEditRoomCssSlot(bool inRoom, int roomLocalSlot, uint32_t targetSlot) noexcept
	{
		if (!inRoom)
			return targetSlot == 0u;
		return roomLocalSlot >= 0 && roomLocalSlot < 4 &&
		       targetSlot == static_cast<uint32_t>(roomLocalSlot);
	}

	// Choose the initial fighter/costume to commit into newLocalSlot on Room localSlot
	// transitions (-1 -> 0..3 on join, or 1..3 -> 0 on Host-leave promotion):
	// - Promotion from an owned oldLocalSlot preserves the local player's own live pick
	//   (or keeps coin held in hand if oldCoinHeld) and NEVER inherits stale remote data
	//   from newLocalSlot (e.g. departing Host's Slot 0 fighter).
	// - Initial join (-1 -> newLocalSlot) uses the local player's remembered pick if any,
	//   or starts with coin held (0xFF) if none.
	inline constexpr void ResolveRoomSlotTransitionInitFighter(
		int oldLocalSlot,
		int newLocalSlot,
		uint8_t oldSlotKind,
		uint8_t oldSlotFid,
		uint8_t oldSlotCid,
		bool oldCoinHeld,
		bool hasRememberedPick,
		uint8_t rememberedFid,
		uint8_t rememberedCid,
		bool mockActive,
		uint8_t& outFid,
		uint8_t& outCid) noexcept
	{
		outFid = 0xFFu;
		outCid = 0u;
		if (oldLocalSlot >= 0 && oldLocalSlot < 4 && oldLocalSlot != newLocalSlot)
		{
			if (!oldCoinHeld && oldSlotKind == 2u && oldSlotFid != 0xFFu)
			{
				outFid = oldSlotFid;
				outCid = oldSlotCid;
			}
			return;
		}
		if (hasRememberedPick && !mockActive && rememberedFid != 0xFFu)
		{
			outFid = rememberedFid;
			outCid = rememberedCid;
		}
	}

	// Preserve a Room player's exact fighter, costume, and Mii slot across post-match
	// CSS return (-1 -> localSlot 0..3 for both Host and Guest), while keeping cold
	// Room join cleanly coin-in-hand (0xFF).
	inline constexpr void ResolveRoomSlotTransitionRememberedPick(
		bool returningFromRoomMatch,
		bool hasRememberedPick,
		uint8_t rememberedFid,
		uint8_t rememberedCid,
		uint32_t rememberedMiiSlot,
		bool& outHasRemPick,
		uint8_t& outRemFid,
		uint8_t& outRemCid,
		uint32_t& outMiiSlot) noexcept
	{
		outHasRemPick = false;
		outRemFid = 0xFFu;
		outRemCid = 0u;
		outMiiSlot = 0xFFFFFFFFu;
		if (returningFromRoomMatch && hasRememberedPick && rememberedFid != 0xFFu)
		{
			outHasRemPick = true;
			outRemFid = rememberedFid;
			outRemCid = rememberedCid;
			outMiiSlot = rememberedMiiSlot;
		}
	}

	// Resolve a remote slot's initial fighter/costume in BuildMatchSetupFromHandoff
	// without flashing kDefaultRosterFighterIds (Mario/Luigi/Sheik/Meta Knight) when
	// synced Room state or live CSS already holds the remote player's real pick.
	inline constexpr void ResolveRemoteHandoffInitialFighter(
		bool hasRoomSyncedPick,
		uint8_t roomSyncedFid,
		uint8_t roomSyncedCid,
		uint8_t liveCssKind,
		uint8_t liveCssFid,
		uint8_t liveCssCid,
		uint8_t defaultFallbackFid,
		uint8_t& outFid,
		uint8_t& outCid) noexcept
	{
		if (hasRoomSyncedPick && roomSyncedFid != 0xFFu)
		{
			outFid = roomSyncedFid;
			outCid = roomSyncedCid;
			return;
		}
		if (liveCssKind == 2u && liveCssFid != 0xFFu)
		{
			outFid = liveCssFid;
			outCid = liveCssCid;
			return;
		}
		outFid = defaultFallbackFid;
		outCid = 0u;
	}

	// Resolve how non-local Room CSS slots (especially Slot 0 for Guests) should be seeded
	// during Match -> CSS return (HookPushCss) before cssF >= 22 transition runs so stale
	// Slot 0 Mario never flashes.
	inline constexpr void ResolveRoomPostMatchOtherSlotSeed(
		bool slotPresent,
		bool occupied,
		bool sittingOut,
		bool watching,
		uint8_t roomFid,
		uint8_t roomCid,
		uint32_t gameNumber,
		uint8_t roomStatus,
		uint8_t& outKind,
		uint8_t& outFid,
		uint8_t& outCid) noexcept
	{
		if (slotPresent &&
		    occupied && !sittingOut && !watching && roomFid != 0xFFu)
		{
			(void)gameNumber;
			(void)roomStatus;
			outKind = 2u;
			outFid = roomFid;
			outCid = roomCid;
			return;
		}
		outKind = 1u;
		outFid = 0xFFu;
		outCid = 0u;
	}

	struct OnlineCssOtherSlotSeed
	{
		uint8_t kind = 1u;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;
		uint8_t team = 0u;
	};

	// Resolve how a non-local CSS slot (0..7) should be seeded during HookPushCss and
	// ApplyOnlineCssRulesAndAutoJoin(true). In an active Room, active occupied remote
	// slots (0..3) preserve their authoritative fighter/costume/team via
	// ResolveRoomPostMatchOtherSlotSeed so Match -> CSS returns do not flash opponents
	// blank/Empty before cssF == 18; empty, sitting-out, watching, out-of-range (4..7),
	// or non-room (1v1/2v2) slots clear cleanly to Empty (kind=1, 0xFF, 0).
	inline constexpr OnlineCssOtherSlotSeed ResolveOnlineCssOtherSlotSeed(
		bool isRoom,
		bool inRoom,
		uint32_t slot,
		bool slotPresent,
		bool occupied,
		bool sittingOut,
		bool watching,
		uint8_t roomFid,
		uint8_t roomCid,
		bool wantTeams,
		uint8_t roomTeam,
		uint32_t gameNumber,
		uint8_t roomStatus) noexcept
	{
		OnlineCssOtherSlotSeed out{};
		if (!isRoom || !inRoom || slot >= 4u || !slotPresent)
			return out;
		ResolveRoomPostMatchOtherSlotSeed(
			true, occupied, sittingOut, watching,
			roomFid, roomCid, gameNumber, roomStatus,
			out.kind, out.fighterId, out.costumeId);
		out.team = (wantTeams && occupied) ? roomTeam : 0u;
		return out;
	}

	struct CssEntryCoinState
	{
		bool coinPlaced = false;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;
	};

	// Resolve the local coin placement state observed on CSS entry (firstFrame) so
	// HookCssUpdate can publish g_onCssLive = true and g_localCoinPlaced atomically
	// under g_mtx with zero cross-thread window showing stale coinPlaced=false.
	inline constexpr CssEntryCoinState ResolveOnlineCssEntryCoinState(
		int localSlot,
		bool localSittingOutOrWatching,
		uint8_t slotKind,
		uint8_t slotFid,
		uint8_t slotHolder,
		uint8_t slotCid) noexcept
	{
		CssEntryCoinState out{};
		if (localSlot >= 0 && localSlot < 4 && !localSittingOutOrWatching &&
		    IsCssSlotRememberedPlaced(slotKind, slotFid, slotHolder))
		{
			out.coinPlaced = true;
			out.fighterId = slotFid;
			out.costumeId = slotCid;
		}
		return out;
	}

	struct RoomCssLockBroadcastDecision
	{
		bool shouldSend = false;
		uint8_t reportFid = 0xFFu;
		uint8_t reportCid = 0u;
		uint32_t lockSig = 0u;
	};

	inline constexpr uint32_t ComputeRoomCssLocalLockSignature(
		bool localReady,
		uint32_t gameNumber,
		uint8_t reportFid,
		uint8_t reportCid,
		uint8_t stocks) noexcept
	{
		const uint32_t sig =
			(localReady ? 0x80000000u : 0u) ^
			((gameNumber & 0xFFu) << 20) ^
			(static_cast<uint32_t>(reportFid) << 12) ^
			(static_cast<uint32_t>(reportCid) << 4) ^
			static_cast<uint32_t>(stocks & 0x0Fu);
		// Reserve 0u as the explicit uninitialized / force-resync sentinel.
		return (sig == 0u) ? 1u : sig;
	}

	// Single-source decision for Room CSS local fighter/costume/ready broadcast in
	// HookCssUpdate. Eliminates the cross-thread swap-loop vs HookCssUpdate race where
	// OnSwap could observe g_onCssLive=true with stale g_localCoinPlaced=false and emit
	// a spurious 0xFF/0 wipe to mm.
	inline constexpr RoomCssLockBroadcastDecision ResolveRoomCssLockBroadcast(
		bool inRoom,
		int localRoomSlot,
		bool mockActive,
		bool coinPlaced,
		uint8_t liveFid,
		uint8_t canonicalLiveCid,
		bool localReady,
		uint32_t gameNumber,
		uint8_t stocks,
		bool lastReportedCoinPlaced,
		uint8_t lastReportedFid,
		uint8_t lastReportedCid,
		bool lastReportedReady,
		uint32_t lastLockSig) noexcept
	{
		RoomCssLockBroadcastDecision out{};
		if (!inRoom || localRoomSlot < 0 || localRoomSlot >= 4 || mockActive)
			return out;
		out.reportFid = coinPlaced ? liveFid : 0xFFu;
		out.reportCid = coinPlaced ? canonicalLiveCid : 0u;
		out.lockSig = ComputeRoomCssLocalLockSignature(
			localReady, gameNumber, out.reportFid, out.reportCid, stocks);
		out.shouldSend =
			(out.lockSig != lastLockSig) ||
			(coinPlaced != lastReportedCoinPlaced) ||
			(out.reportFid != lastReportedFid) ||
			(out.reportCid != lastReportedCid) ||
			(localReady != lastReportedReady);
		return out;
	}

	// Remote occupied Room players' picked fighters render in their respective Room slots
	// on Game 1+ whenever they are not sitting out or watching (no blind-pick blank cards).
	inline constexpr bool ShouldRenderRemoteRoomSlotFighter(
		bool occupied,
		bool sittingOut,
		bool watching,
		uint8_t fighterId,
		uint32_t /*gameNumber*/,
		uint8_t /*roomStatus*/) noexcept
	{
		return occupied && !sittingOut && !watching && fighterId != 0xFFu;
	}

	// Determine fighter/costume to broadcast in RoomMemberState (0x27): broadcast the live
	// localSlot pick when placed, 0xFF when unselected/holding coin (never leaking stale
	// default Mario), and fall back to remembered fighter only if already locked ready.
	inline constexpr void ResolveRoomMemberBroadcastFighter(
		bool coinPlaced,
		uint8_t liveFid,
		uint8_t liveCid,
		bool localReady,
		uint8_t fallbackFid,
		uint8_t fallbackCid,
		uint8_t& outFid,
		uint8_t& outCid) noexcept
	{
		if (coinPlaced && liveFid != 0xFFu)
		{
			outFid = liveFid;
			outCid = liveCid;
			return;
		}
		if (localReady && fallbackFid != 0xFFu)
		{
			outFid = fallbackFid;
			outCid = fallbackCid;
			return;
		}
		outFid = 0xFFu;
		outCid = 0u;
	}

	// BrawlOnline online_menu.cpp:1189, 5283 parity:
	// Only permit READY TO FIGHT! banner and START lock-in when it is actually the local
	// player's turn to lock in (never while waiting for the Game 2+ winner to pick first,
	// never during an active post-strike transition, and never while already locked).
	inline constexpr bool ComputeOnlineCssMayLock(
		bool charPickActive,
		bool pairedRematchActive,
		bool postStrikePending,
		int charPickWinnerSlot,
		int charPickLocalSlot,
		bool charPickMyLocked,
		bool charPickPeerLocked,
		bool passThroughSss) noexcept
	{
		if (passThroughSss || postStrikePending)
			return false;
		if (!charPickActive)
			return true;
		if (charPickMyLocked)
			return false;
		if (pairedRematchActive)
			return true;
		if (charPickWinnerSlot >= 0 && charPickLocalSlot != charPickWinnerSlot && !charPickPeerLocked)
			return false;
		return true;
	}

	// Gate native READY TO FIGHT! banner so Guests awaiting RoomReply or sitting out never
	// see a false banner, and active players see it only when their own slot's coin is placed,
	// it is actually their turn to lock in (mayLock == true), and the modal Mii Specials picker
	// is not open over the P1 card.
	inline constexpr bool ShouldShowOnlineCssReadyBanner(
		bool inRoom,
		int roomLocalSlot,
		bool localSittingOut,
		bool coinPlaced,
		bool onlineLocked,
		bool roomLocalReady,
		bool mayLock = true,
		bool miiSpecialsPickerOpen = false,
		bool roomJoining = false) noexcept
	{
		if (!coinPlaced || onlineLocked || roomLocalReady || !mayLock || miiSpecialsPickerOpen)
			return false;
		if (inRoom && (roomLocalSlot < 0 || roomLocalSlot >= 4 || localSittingOut || roomJoining))
			return false;
		return true;
	}

	// Only write cursor0 stateObj+0x14 = 9 (fighter-selected state) when cursor0 is already
	// active (curState != 0u); never clobber an inactive/uninitialized cursor before spawn.
	inline constexpr bool ShouldSyncLocalCursor0SelectedState(uint32_t curCursor0State) noexcept
	{
		return curCursor0State != 0u;
	}

	// Periodic Room CSS self-heal for localSlotIdx >= 0 (both Host slot 0 and Guests 1..3):
	// Split cursor re-activation from empty-slot coin recovery so an active moving cursor
	// (whose stateObj+0x14 can momentarily read 0) NEVER calls CommitSlotEntry(..., 0xFF)
	// and deselects an already-picked fighter (#182).
	inline constexpr bool ShouldRebindInactiveRoomLocalCursor(
		bool inRoom,
		int localSlotIdx,
		bool localSittingOutOrWatching,
		uint8_t kind0,
		bool cursorActive,
		bool mockActive,
		uint32_t cssF) noexcept
	{
		if (!inRoom || localSlotIdx < 0 || localSlotIdx >= 4 || localSittingOutOrWatching || mockActive)
			return false;
		if (kind0 != 2u || cssF < kRoomCssCursorReadyFrame || (cssF % 15u) != 0u)
			return false;
		return !cursorActive;
	}

	// Structural retail cross_f.rpx CursorManager::syncFromCssSelectionBlock (0x0289FBD4)
	// + CssCursor::update (0x0289D020) active Human Room slot CssCoin health invariant:
	// an active Human slot (kind==2) is healthy iff EITHER a fighter is cleanly placed
	// (liveFid != 0xFF && holderSlot == 0xFF) OR the local cursor actively holds the slot's
	// own visible CssCoin with GameState+0x4AC[localSlot] bound (so 0x0289FD28..0x0289FDE8
	// never hides the coin via CssCoin::setVisible(coin, 0)).
	inline constexpr bool IsRoomActiveHumanCssCoinHealthy(
		uint8_t kind,
		uint8_t liveFid,
		uint8_t holderSlot,
		int localSlot,
		bool cursorActive,
		uint32_t heldCoinPtr,
		uint32_t expectedCoinPtr,
		bool coinVisible,
		bool padSlotBound) noexcept
	{
		if (kind != 2u || localSlot < 0 || localSlot >= 4)
			return false;
		if (liveFid != 0xFFu && holderSlot == 0xFFu)
			return true;
		if (liveFid != 0xFFu)
			return false;
		return cursorActive &&
		       heldCoinPtr >= 0x10000000u &&
		       heldCoinPtr == expectedCoinPtr &&
		       coinVisible &&
		       padSlotBound &&
		       holderSlot == static_cast<uint8_t>(localSlot);
	}

	inline constexpr bool ShouldRecoverUnheldEmptyRoomCoin(
		bool inRoom,
		int localSlotIdx,
		bool localSittingOutOrWatching,
		uint8_t kind0,
		uint8_t liveFid,
		bool coinHeld,
		bool mockActive,
		uint32_t cssF,
		bool coinVisible = true,
		bool padSlotBound = true) noexcept
	{
		if (!inRoom || localSlotIdx < 0 || localSlotIdx >= 4 || localSittingOutOrWatching || mockActive)
			return false;
		if (kind0 != 2u || cssF < kRoomCssCursorReadyFrame || (cssF % 15u) != 0u)
			return false;
		return (liveFid == 0xFFu && (!coinHeld || !coinVisible || !padSlotBound));
	}

	// Backward-compatible combined predicate: returns true only when an active Human slot has
	// no selected fighter and an unheld coin, OR when cursor is inactive while unselected.
	// Never returns true to wipe an already-selected fighter (liveFid != 0xFF).
	inline constexpr bool ShouldSelfHealRoomLocalCursor(
		bool inRoom,
		int localSlotIdx,
		bool localSittingOutOrWatching,
		uint8_t kind0,
		uint8_t liveFid,
		bool coinHeld,
		uint32_t cursor0State,
		bool mockActive,
		uint32_t cssF) noexcept
	{
		if (!inRoom || localSlotIdx < 0 || localSlotIdx >= 4 || localSittingOutOrWatching || mockActive)
			return false;
		if (kind0 != 2u || cssF < kRoomCssCursorReadyFrame || (cssF % 15u) != 0u)
			return false;
		if (liveFid != 0xFFu)
			return false;
		return (!coinHeld) || (cursor0State == 0u);
	}

	// Canonical deterministic 96-bit item switch mask written to appState +0xE8/+0xEC/+0xF0.
	// Prevents items desync (#174) when Host enables items after an items-off session or across
	// peers with different local SaveData item switches.
	inline constexpr std::array<uint32_t, 3> ResolveEffectiveOnlineItemSwitchMask(
		uint8_t itemFrequency,
		const std::array<uint32_t, 3>& roomMask) noexcept
	{
		if (itemFrequency == 0u)
			return { 0u, 0u, 0u };
		return roomMask;
	}

	// Retail PracticeScene exit CSS state (#189): restoring BaseSnapshot returns native CSS
	// with P1's coin held in hand (liveFid=0xFF, coinPlaced=false, pendingLocalCommit=false),
	// preventing hand/coin desynchronization on 4xM / Vanilla queue back-out.
	struct PracticeExitCssState
	{
		bool localCoinPlaced = false;
		uint8_t localLiveFighterId = 0xFFu;
		uint8_t localLiveCostumeId = 0u;
		bool pendingLocalCommit = false;
	};

	inline constexpr PracticeExitCssState ResolvePracticeExitCssState() noexcept
	{
		return PracticeExitCssState{};
	}

	// Retail Smash 4 CharacterSelectBase::setupUiInput (0x0204ED88) GlobalUiInput action masks:
	// Confirm (action 1) = A only (0x10), Cancel (action 2) = B only (0x20).
	// Sub-scenes whose dtor runs ScopedUiKeyAssign::dtor (0x0290946C -> "default": 0x90 / 0x120)
	// or SceneBase::onStart (0x03097FCC -> 0x90 / 0x5120) clobber action 2 to include Y (0x100),
	// causing CSS::handleCancelInput (0x0205268C) to unselect fighters when Y is pressed before
	// CSS::handleCostumeCycle (0x02052A70) can run.
	constexpr uint32_t kCssUiActionMaskConfirm = 0x00000010u; // A only
	constexpr uint32_t kCssUiActionMaskCancel  = 0x00000020u; // B only

	inline constexpr bool ShouldNormalizeCssUiInputActionMasks(
		bool onOnlineCssLive,
		bool nativePopupOpen,
		bool inNativeRuleFlow,
		bool anyCssSubDialogOpen,
		uint32_t curConfirmMask,
		uint32_t curCancelMask) noexcept
	{
		if (!onOnlineCssLive || nativePopupOpen || inNativeRuleFlow || anyCssSubDialogOpen)
			return false;
		if (curConfirmMask == 0u && curCancelMask == 0u)
			return false;
		return (curConfirmMask != kCssUiActionMaskConfirm) || (curCancelMask != kCssUiActionMaskCancel);
	}

	// When a local Room player is active (NOT sittingOut && NOT watching) and has no placed coin,
	// determine whether HookCssUpdate must immediately re-bind GameState+0x4AC[localSlot],
	// activate cursors[localSlot], and call CommitSlotEntry(kind=2, isLocalHeldEmpty=true, fid=0xFF)
	// so retail CursorManager::syncFromCssSelectionBlock (0x0289FBD4) shows coins[localSlot]
	// and attaches it to cursor+0x20 (covering sitOut/watching -> active and RoomWatch return).
	inline constexpr bool ShouldRebindLocalRoomSlotAfterSitOut(
		uint32_t cssF,
		bool mockActive,
		bool localSittingOutOrWatching,
		bool coinPlaced,
		uint8_t kind0,
		uint8_t liveFid,
		bool coinHeld,
		uint8_t lastCommittedKind,
		bool coinVisible = true,
		bool padSlotBound = true) noexcept
	{
		if (cssF < kRoomCssCursorReadyFrame || mockActive || localSittingOutOrWatching || coinPlaced)
			return false;
		if (kind0 != 2u)
			return true;
		if (liveFid == 0xFFu && (!coinVisible || !padSlotBound))
			return true;
		return (liveFid == 0xFFu && !coinHeld && lastCommittedKind != 2u);
	}

	// Only active interactive CSS/search/char-pick states permit live CSS nametag/KeyConfig
	// polling or clearing. LaunchingMatch, InMatchRollback, ReturningToCss, StageStriking,
	// Booting, and Disabled must NEVER poll guest appState+0xB58 (which holds BaseSnapshot's
	// "No Name" 120 after RestoreBaseSnapshot).
	inline constexpr bool IsInteractiveCssNameTagState(State s) noexcept
	{
		return s == State::LocalCssIdle ||
		       s == State::Searching ||
		       s == State::RankedCharPick;
	}

	// Determines whether HookCssUpdate may run live online CSS state sync (setting g_onCssLive,
	// advancing g_cssUpdateFrame, syncing nametag/KeyConfig, port colors, and Lumen panels).
	// Returns false during match launch/gameplay/return/stage-strike or any pending scene/launch
	// handoff (including the post-RestoreBaseSnapshot -> LaunchMelee CSS pop window).
	// State::Booting remains allowed so cold-boot CSS initializes normally before BaseSnapshot capture.
	inline constexpr bool CanRunLiveOnlineCssUpdate(State curState,
	                                                bool pendingForceLaunchGuest,
	                                                bool awaitingEnterState3,
	                                                bool awaitingPracticeLaunch,
	                                                bool inPracticeQueue,
	                                                bool inOnlineStageStrike,
	                                                bool pendingReplaceScene) noexcept
	{
		if (curState == State::LaunchingMatch ||
		    curState == State::InMatchRollback ||
		    curState == State::ReturningToCss ||
		    curState == State::StageStriking ||
		    curState == State::Disabled)
			return false;
		if (pendingForceLaunchGuest || awaitingEnterState3 || awaitingPracticeLaunch ||
		    inPracticeQueue || inOnlineStageStrike || pendingReplaceScene)
			return false;
		return true;
	}

	// ---- Direct 1v1 Anyone-Picks Stage Select, Seeded Random Pool, S4SS Cursor Sync & Input Isolation ----
	inline constexpr bool IsDirectAnyonePicksMode(BrawlOnlineCore::SearchMode mode, bool inRoom) noexcept
	{
		return !inRoom && mode == BrawlOnlineCore::SearchMode::Direct;
	}

	inline constexpr bool ShouldEnterStageSelectForMode(
		BrawlOnlineCore::SearchMode mode, bool inRoom, uint8_t roomStageChoice, bool skipStageStrike) noexcept
	{
		if (skipStageStrike)
			return false;
		if (mode == BrawlOnlineCore::SearchMode::Ranked || IsDirectAnyonePicksMode(mode, inRoom))
			return true;
		// Room stageChoice: 0=LoserPicks, 1=LoserPicksList, 2=StageStrike, 3=RandomLegal, 4=AnyonePicks.
		// Only explicit RandomLegal (3) skips Stage Select Screen.
		return inRoom && (roomStageChoice == 0u || roomStageChoice == 1u || roomStageChoice == 2u || roomStageChoice == 4u);
	}

	inline constexpr bool ShouldMountRankedSssForStageSelect(
		bool directAnyonePicks, bool anyonePicks, bool freePickAllStages) noexcept
	{
		return !directAnyonePicks && !anyonePicks && !freePickAllStages;
	}

	// Authoritative Stage Select setup branch selector:
	// Ranked (rankedMode == true) ALWAYS enters Ranked 1-2-1 stage striking and mounts
	// RankedSssPlugin, even if g_inRoomSessionMode was previously true with default
	// stageChoice == 0 (LoserPicks) or stageChoice == 4 (AnyonePicks).
	enum class StageSelectBranch : uint8_t
	{
		RankedStrike = 0,
		DirectAnyonePicks,
		RoomAnyonePicks,
		RoomLoserPicksAll,
		RoomCustomStarters,
	};

	inline constexpr StageSelectBranch ResolveStageSelectBranch(
		bool rankedMode,
		bool directAnyonePicks,
		bool inRoom,
		uint8_t roomStageChoice,
		bool hasRoomStarters) noexcept
	{
		if (rankedMode)
			return StageSelectBranch::RankedStrike;
		if (directAnyonePicks && !inRoom)
			return StageSelectBranch::DirectAnyonePicks;
		if (inRoom)
		{
			if (roomStageChoice == 4u)
				return StageSelectBranch::RoomAnyonePicks;
			if (roomStageChoice == 0u)
				return StageSelectBranch::RoomLoserPicksAll;
			if (hasRoomStarters)
				return StageSelectBranch::RoomCustomStarters;
		}
		return StageSelectBranch::RankedStrike;
	}

	// BrawlOnline-parity in-match Ping status dot color thresholds:
	//   < 0 ms       -> Unknown (unconnected / awaiting first sample)
	//   0..59 ms     -> Green
	//   60..109 ms   -> Yellow
	//   >= 110 ms    -> Red
	enum class PingDotColor : uint8_t
	{
		Unknown = 0,
		Green,
		Yellow,
		Red,
	};

	inline constexpr PingDotColor ResolveInMatchPingDotColor(int pingMs) noexcept
	{
		if (pingMs < 0)
			return PingDotColor::Unknown;
		if (pingMs < 60)
			return PingDotColor::Green;
		if (pingMs < 110)
			return PingDotColor::Yellow;
		return PingDotColor::Red;
	}

	inline std::string FormatInMatchPingText(int pingMs)
	{
		if (pingMs < 0)
			return "-- ms";
		if (pingMs == 0)
			return "<1 ms";
		return std::to_string(pingMs) + " ms";
	}

	// Cemu ScreenPosition enum values mirrored for pure layout testing:
	// 0=Disabled, 1=TopLeft, 2=TopCenter, 3=TopRight, 4=BottomLeft, 5=BottomCenter, 6=BottomRight.
	inline constexpr int ResolveEffectiveCemuNotificationPosition(int configuredPos, bool onlinePluginActive) noexcept
	{
		if (onlinePluginActive && configuredPos == 1)
			return 6;
		return configuredPos;
	}

	enum class PeerWaitKind : uint8_t
	{
		None = 0,
		Connecting = 1,       // Pre-match async peer handshake / connect
		FrameZeroBarrier = 2, // In-match Frame-0 barrier waiting for peer first frame
		MidMatchStall = 3,    // In-match peer stall above flicker threshold
	};

	inline constexpr uint64_t kFrameZeroBarrierWaitThresholdMs = 250u;
	inline constexpr uint64_t kMidMatchPeerStallThresholdMs = 450u;

	inline constexpr PeerWaitKind ResolvePeerWaitState(
		bool preMatchWaitingPeer,
		uint32_t preMatchWaitSeconds,
		bool inMatchRollbackActive,
		bool inMatchNet,
		bool peerDisconnected,
		bool desyncDetectedInGame,
		uint64_t liveSimFrame,
		uint64_t liveStallMs,
		uint32_t& outWaitSeconds) noexcept
	{
		outWaitSeconds = 0u;
		if (preMatchWaitingPeer)
		{
			outWaitSeconds = preMatchWaitSeconds;
			return PeerWaitKind::Connecting;
		}
		if (!inMatchRollbackActive || !inMatchNet || peerDisconnected || desyncDetectedInGame)
			return PeerWaitKind::None;
		if (liveSimFrame == 0u && liveStallMs >= kFrameZeroBarrierWaitThresholdMs)
		{
			outWaitSeconds = static_cast<uint32_t>(liveStallMs / 1000u);
			return PeerWaitKind::FrameZeroBarrier;
		}
		if (liveSimFrame > 0u && liveStallMs >= kMidMatchPeerStallThresholdMs)
		{
			outWaitSeconds = static_cast<uint32_t>(liveStallMs / 1000u);
			return PeerWaitKind::MidMatchStall;
		}
		return PeerWaitKind::None;
	}

	inline std::string FormatPeerWaitOsdText(
		PeerWaitKind kind,
		std::string_view peerName,
		bool rankedBlindActive,
		int pingMs,
		uint32_t waitSeconds)
	{
		if (kind == PeerWaitKind::None)
			return {};

		std::string cleanName;
		if (!rankedBlindActive)
		{
			cleanName.reserve(std::min<size_t>(peerName.size(), 32u));
			for (char ch : peerName)
			{
				const unsigned char u = static_cast<unsigned char>(ch);
				if (u < 0x20u || u == 0x7Fu)
					continue;
				cleanName.push_back(ch);
				if (cleanName.size() >= 32u)
					break;
			}
			while (!cleanName.empty() && cleanName.front() == ' ')
				cleanName.erase(cleanName.begin());
			while (!cleanName.empty() && cleanName.back() == ' ')
				cleanName.pop_back();
		}
		if (cleanName.empty())
			cleanName = "opponent";

		const char* prefix = (kind == PeerWaitKind::Connecting) ? "Connecting to " : "Waiting for ";
		if (pingMs >= 0)
			return std::string(prefix) + cleanName + " (" + std::to_string(pingMs) + " ms)";
		if (waitSeconds > 0u)
			return std::string(prefix) + cleanName + "... (" + std::to_string(waitSeconds) + "s)";
		return std::string(prefix) + cleanName + "...";
	}

	struct BottomRightOsdLayout
	{
		float waitAnchorX = 0.0f;      // Right edge (px) of frameless peer-wait text
		float waitAnchorY = 0.0f;      // Bottom edge (px) of frameless peer-wait text
		float cemuNotifAnchorX = 0.0f; // Right edge (px) for Cemu bottom-right notifications (pivot x=1)
		float cemuNotifAnchorY = 0.0f; // Bottom edge (px) for Cemu bottom-right notifications (pivot y=1)
		float reservedHeightPx = 0.0f; // Vertical clearance subtracted from Cemu bottom-right anchor
	};

	inline BottomRightOsdLayout ComputeBottomRightOsdLayout(
		float winW,
		float winH,
		float dpiScale,
		float waitTextHeightPx,
		bool waitOsdActive) noexcept
	{
		BottomRightOsdLayout out{};
		const float safeWinW = (std::isfinite(winW) && winW > 0.0f) ? winW : 1280.0f;
		const float safeWinH = (std::isfinite(winH) && winH > 0.0f) ? winH : 720.0f;
		const float sc = std::clamp(std::isfinite(dpiScale) ? dpiScale : 1.0f, 0.5f, 4.0f);

		float gw = safeWinW;
		float gh = safeWinW * (9.0f / 16.0f);
		if (gh > safeWinH)
		{
			gh = safeWinH;
			gw = safeWinH * (16.0f / 9.0f);
		}
		const float gx = (safeWinW - gw) * 0.5f;
		const float gy = (safeWinH - gh) * 0.5f;

		const float marginX = std::max(14.0f, std::round(18.0f * sc));
		const float marginY = std::max(14.0f, std::round(16.0f * sc));
		out.waitAnchorX = std::round(gx + gw - marginX);
		out.waitAnchorY = std::round(gy + gh - marginY);

		const float cleanH = (std::isfinite(waitTextHeightPx) && waitTextHeightPx > 0.0f) ? waitTextHeightPx : 0.0f;
		if (waitOsdActive && cleanH > 0.0f)
		{
			const float stackGap = std::max(6.0f, std::round(8.0f * sc));
			const float letterboxBottom = std::max(0.0f, safeWinH - (gy + gh));
			out.reservedHeightPx = std::round(letterboxBottom + cleanH + stackGap);
		}
		out.cemuNotifAnchorX = std::round(safeWinW - marginX);
		out.cemuNotifAnchorY = std::round(std::max(marginY, safeWinH - marginY - out.reservedHeightPx));
		return out;
	}

	inline constexpr const char* ResolveMatchTelemetryMode(
		bool rankedMode,
		bool inRoomMode,
		bool inTwosPartyMode,
		BrawlOnlineCore::SearchMode searchMode,
		bool teamBattle,
		int activePlayers) noexcept
	{
		if (rankedMode || searchMode == BrawlOnlineCore::SearchMode::Ranked)
			return "ranked";
		if (inRoomMode)
			return "with_friends";
		if (inTwosPartyMode || searchMode == BrawlOnlineCore::SearchMode::Twos ||
		    searchMode == BrawlOnlineCore::SearchMode::Teams)
			return "for_glory_team";
		if (searchMode == BrawlOnlineCore::SearchMode::Direct)
			return "direct";
		if (teamBattle)
			return "for_glory_team";
		if (activePlayers > 2)
			return "for_glory_smash";
		return "for_glory_1v1";
	}

	inline constexpr const char* ResolveMatchTelemetryEndReason(
		bool desyncDetected,
		bool peerDisconnected,
		bool localLrasAbort,
		bool matchEndedNormally,
		bool preMatchTimedOut,
		bool endedNoContest = false,
		bool confirmedLrasAbort = false) noexcept
	{
		if (preMatchTimedOut)
			return "timeout";
		if (desyncDetected)
			return "desync";
		if (endedNoContest)
			return "lras";
		if (confirmedLrasAbort && !matchEndedNormally)
			return "lras";
		if (peerDisconnected && !matchEndedNormally)
			return "disconnect";
		if (localLrasAbort && !matchEndedNormally)
			return "lras";
		if (matchEndedNormally)
			return "complete";
		return "unknown";
	}

	inline constexpr uint64_t ComputeAvgRollbackDepthX100(
		uint64_t rollbacksTriggered,
		uint64_t rollbackFramesTotal) noexcept
	{
		if (rollbacksTriggered == 0u)
			return 0u;
		const uint64_t scaled = (rollbackFramesTotal * 100u + (rollbacksTriggered / 2u)) / rollbacksTriggered;
		return (scaled > 6000u) ? 6000u : scaled;
	}

	// Instant CSS token-to-hand snap predicate:
	// On Online CSS entry (initial 60f window, Room localSlot transition window, or whenever a
	// newly spawned coin sits at (0,0) far from the active hand), snap the coin directly into the
	// Structural CSS entry coin-to-hand snap predicate (zero magic frame-window heuristics):
	// snaps whenever CursorManager::activateCursor left cursor->0x41 uninitialized, whenever
	// CursorManager::coinSync spawned the coin at (0, 0), or on the first held-coin arrival
	// for the current CSS visit / Room slot assignment (entrySnapPending). Once settled inside
	// the hand, later B-recalls off a fighter portrait keep the retail pull animation.
	inline bool ShouldSnapHeldCoinToHandOnCssEntry(
		bool onOnlineCss,
		bool entrySnapPending,
		bool cursorCoinInitFlag,
		bool coinMoving,
		float coinX,
		float coinY,
		float targetX,
		float targetY) noexcept
	{
		if (!onOnlineCss)
			return false;
		if (!std::isfinite(coinX) || !std::isfinite(coinY) ||
		    !std::isfinite(targetX) || !std::isfinite(targetY))
			return false;
		// Never snap toward an uninitialized (0, 0) hand before Cursor::init places the hand.
		if (std::fabs(targetX) < 0.5f && std::fabs(targetY) < 0.5f)
			return false;
		const float dx = targetX - coinX;
		const float dy = targetY - coinY;
		if ((dx * dx + dy * dy) <= 1.0f)
			return false;
		const bool coinAtOrigin = (std::fabs(coinX) < 1.0f && std::fabs(coinY) < 1.0f);
		return coinAtOrigin || !cursorCoinInitFlag ||
			(entrySnapPending && (coinMoving || (dx * dx + dy * dy) > 16.0f));
	}

	inline void FormatAnyonePicksHeaderSlots(
		bool isDoubles, bool freePickAllStages, bool isDecided, bool is4xmCompact,
		std::string& outTitle, std::string& outTimer)
	{
		if (is4xmCompact)
		{
			// 4xM stage_select.lm has a compact upper-left header lane before the central preview.
			// Keep titles <= 14 chars and leave outTimer empty so text NEVER collides with stage art.
			if (isDecided)
				outTitle = "Stage Selected";
			else if (isDoubles)
				outTitle = "2v2 Stage";
			else
				outTitle = freePickAllStages ? "Pick a Stage" : "Anyone Picks";
			outTimer.clear();
			return;
		}

		// Vanilla title_group/mode fits <= 16 chars cleanly with zero horizontal squishing;
		// title_group/rule (MmelRule_36) is a ~35px badge beside the silhouette icon showing "1v1"/"2v2".
		// Keep outTitle free of a redundant "2v2" prefix so "2v2" appears once cleanly on the right!
		if (isDecided)
			outTitle = "Stage Selected!";
		else
			outTitle = freePickAllStages ? "Pick a Stage" : "Anyone Picks";

		outTimer = isDoubles ? "2v2" : "1v1";
	}

	// Port-colored in 1v1/FFA (0=Red, 1=Blue, 2=Yellow, 3=Green);
	// Team-colored in 2v2 Teams (team 0=Red, 1=Blue, 2=Green, 3=Yellow -> palette index 0,1,3,2).
	inline constexpr int ResolveSssCursorColorIndex(int slot, bool teamBattle, uint8_t teamId) noexcept
	{
		if (!teamBattle)
			return (slot >= 0 && slot < 4) ? slot : 0;
		switch (teamId)
		{
		case 0u: return 0; // Red team
		case 1u: return 1; // Blue team
		case 2u: return 3; // Green team (palette index 3 = #27AE60)
		case 3u: return 2; // Yellow team (palette index 2 = #F0B429)
		default: return 0;
		}
	}

	// Owner-locked v0.3.6 Handicap / Turbo Mode Policy (inclusive of Singles 1v1 & Doubles 2v2):
	// - Ranked & Unranked (1v1 & 2v2 / Twos): 0% hard-enforced (disabled).
	// - Direct (1v1 & 2v2): capped at <= 30% (discrete 0..30).
	// - Rooms / Custom rulesets (Singles & Doubles): 0..80% (80% enables 4xM Turbo Mode).
	struct EffectiveHandicapPolicy
	{
		uint8_t handicapMode = 0u;    // 0=Off, 2=On/Custom
		uint16_t maxHandicapPct = 0u; // Discrete 0..300 in 10% steps
	};

	// Verified USA v304 cross_f.rpx 0x100B0258 (0x028E2170: cmplwi r11, 0xD) retail handicap table:
	// CSS slot byte sb+0x18+0x00 stores index 0..12 mapping to these exact starting damage values.
	inline constexpr std::array<uint16_t, 13> kRetailHandicapDamageTable = {
		0u, 10u, 20u, 30u, 40u, 50u, 60u, 80u, 100u, 125u, 150u, 200u, 300u
	};
	inline constexpr uint8_t kMaxRetailHandicapIdx = 12u;

	inline constexpr uint16_t RetailHandicapDamageForIdx(uint8_t idx) noexcept
	{
		return (idx < kRetailHandicapDamageTable.size()) ? kRetailHandicapDamageTable[idx] : 0u;
	}

	// Backward- and forward-compatible .sm4rep ReplayPlayerMeta::player_flags upper nibble (bits 4..7)
	// packing for per-slot retail handicapIdx (0..12). Lower bits (bit 0 = local, bit 1 = CPU) remain untouched.
	inline constexpr uint8_t kReplayPlayerFlagHandicapShift = 4u;
	inline constexpr uint8_t kReplayPlayerFlagHandicapMask = 0xF0u;

	inline constexpr uint8_t PackReplayPlayerHandicapFlags(uint8_t baseFlags, uint8_t rawHandicapIdx) noexcept
	{
		const uint8_t clamped = (rawHandicapIdx > kMaxRetailHandicapIdx) ? kMaxRetailHandicapIdx : rawHandicapIdx;
		return static_cast<uint8_t>((baseFlags & ~kReplayPlayerFlagHandicapMask) |
		                            ((clamped & 0x0Fu) << kReplayPlayerFlagHandicapShift));
	}

	inline constexpr uint8_t UnpackReplayPlayerHandicapIdx(uint8_t playerFlags) noexcept
	{
		const uint8_t idx = static_cast<uint8_t>((playerFlags >> kReplayPlayerFlagHandicapShift) & 0x0Fu);
		return (idx > kMaxRetailHandicapIdx) ? kMaxRetailHandicapIdx : idx;
	}

	inline constexpr uint8_t ClampRetailHandicapIdx(uint8_t rawIdx, uint16_t maxHandicapPct) noexcept
	{
		if (maxHandicapPct == 0u)
			return 0u;
		uint8_t maxIdx = 0u;
		for (size_t i = 0u; i < kRetailHandicapDamageTable.size(); ++i)
		{
			if (kRetailHandicapDamageTable[i] <= maxHandicapPct)
				maxIdx = static_cast<uint8_t>(i);
			else
				break;
		}
		return (rawIdx > maxIdx) ? maxIdx : rawIdx;
	}

	// Policy cap percentage steps (0..300% in 10% increments) used for ruleset cap snapping & S4RM wire.
	inline constexpr std::array<uint16_t, 31> kFourXmHandicapOptions = {
		  0u,  10u,  20u,  30u,  40u,  50u,  60u,  70u,  80u,  90u,
		100u, 110u, 120u, 130u, 140u, 150u, 160u, 170u, 180u, 190u,
		200u, 210u, 220u, 230u, 240u, 250u, 260u, 270u, 280u, 290u,
		300u
	};
	inline constexpr uint16_t kMaxQueueHandicapPct = 0u;
	inline constexpr uint16_t kMaxDirectHandicapPct = 300u;
	inline constexpr uint16_t kMaxRoomCustomHandicapPct = 300u;
	inline constexpr uint16_t kTurboHandicapPct = 80u;

	inline constexpr EffectiveHandicapPolicy ResolveEffectiveHandicapPolicy(
		BrawlOnlineCore::SearchMode mode,
		bool inRoom,
		bool modOrRulesetEnabled,
		uint16_t requestedMaxPct) noexcept
	{
		if (!modOrRulesetEnabled)
			return { 0u, 0u };
		uint16_t modeCap = kMaxQueueHandicapPct;
		if (inRoom)
			modeCap = kMaxRoomCustomHandicapPct;
		else if (mode == BrawlOnlineCore::SearchMode::Direct)
			modeCap = kMaxDirectHandicapPct;
		else
			modeCap = kMaxQueueHandicapPct; // Ranked, Unranked, Twos (1v1 & 2v2) -> 0% hard-enforced!

		if (modeCap == 0u || requestedMaxPct == 0u)
			return { 0u, 0u };
		const uint16_t target = (requestedMaxPct < modeCap) ? requestedMaxPct : modeCap;
		uint16_t snapped = 0u;
		for (uint16_t opt : kFourXmHandicapOptions)
		{
			if (opt <= target)
				snapped = opt;
		}
		if (snapped == 0u)
			return { 0u, 0u };
		return { 2u, snapped };
	}

	// Mode-aware default online rules:
	// - When a non-vanilla mod ruleset overlay is active (e.g. 4xM 1.8.2): use mod defaults (4 stock, 8 min).
	// - Vanilla Unranked 1v1: 3 stocks, 8 minutes.
	// - Vanilla Ranked 1v1 (and Twos / Direct defaults): 2 stocks, 6 minutes.
	inline constexpr void ResolveDefaultOnlineModeRules(
		BrawlOnlineCore::SearchMode mode,
		bool modOverlayActive,
		uint8_t modStocks,
		uint8_t modTimeMinutes,
		uint8_t& outStocks,
		uint8_t& outTimeMinutes) noexcept
	{
		if (modOverlayActive)
		{
			outStocks = (modStocks >= 1u && modStocks <= 99u) ? modStocks : 4u;
			outTimeMinutes = (modTimeMinutes <= 99u) ? modTimeMinutes : 8u;
			return;
		}
		if (mode == BrawlOnlineCore::SearchMode::Unranked)
		{
			outStocks = 3u;
			outTimeMinutes = 8u;
			return;
		}
		outStocks = 2u;
		outTimeMinutes = 6u;
	}

	struct ResolvedOnlineModeRules
	{
		uint8_t stocks = 2u;
		uint8_t timeMinutes = 6u;
		bool teamAttack = true;
		bool pauseAllowed = false;
	};

	// Unified SSOT resolver shared by CSS (Effective1v1Rules, ApplyOnlineCssRulesAndAutoJoin)
	// AND Match Launch (BuildMatchSetup) so CSS rules and launched match rules NEVER diverge:
	// - Unlisted custom mod overlays (modOverlayActive == true without a dedicated non-vanilla
	//   official game entry matching activeGameSlug) preserve mod_ruleset.json defaults.
	// - Official modes (Ranked 1v1, Unranked 1v1, Direct 1v1, Doubles 2v2) use the live backend
	//   official ruleset (Vanilla Unranked 2s/6m, Vanilla Doubles 3s/8m, 4xM 4s/8m, plus any
	//   live GM PUT /v1/gm/rulesets/official/{game}/{mode} overrides).
	// - Non-ForGlory fallback delegates to ResolveDefaultOnlineModeRules.
	inline ResolvedOnlineModeRules ResolveEffectiveOnlineModeRules(
		BrawlOnlineCore::SearchMode mode,
		bool isForGloryMode,
		bool modOverlayActive,
		uint8_t modStocks,
		uint8_t modTimeMinutes,
		bool modTeamAttack,
		bool modPauseAllowed,
		std::string_view activeGameSlug,
		bool hasOfficialEntry,
		std::string_view officialGame,
		uint8_t officialStocks,
		uint8_t officialTimeMinutes,
		bool officialTeamAttack,
		bool officialPauseAllowed) noexcept
	{
		ResolvedOnlineModeRules out{};
		out.teamAttack = modTeamAttack;
		out.pauseAllowed = modPauseAllowed;
		const bool isOfficialMode =
			(mode == BrawlOnlineCore::SearchMode::Ranked ||
			 mode == BrawlOnlineCore::SearchMode::Unranked ||
			 mode == BrawlOnlineCore::SearchMode::Direct ||
			 mode == BrawlOnlineCore::SearchMode::Twos);

		if (isForGloryMode && isOfficialMode && hasOfficialEntry)
		{
			const bool isDedicatedNonVanillaOfficialGame =
				!activeGameSlug.empty() &&
				activeGameSlug != "smash4" &&
				activeGameSlug != "vanilla" &&
				officialGame == activeGameSlug;
			if (modOverlayActive && !isDedicatedNonVanillaOfficialGame)
			{
				out.stocks = (modStocks >= 1u && modStocks <= 99u) ? modStocks : 4u;
				out.timeMinutes = (modTimeMinutes <= 99u) ? modTimeMinutes : 8u;
				out.teamAttack = modTeamAttack;
				out.pauseAllowed = modPauseAllowed;
				return out;
			}
			out.stocks = (officialStocks >= 1u && officialStocks <= 99u) ? officialStocks : 2u;
			out.timeMinutes = (officialTimeMinutes <= 99u) ? officialTimeMinutes : 6u;
			out.teamAttack = officialTeamAttack;
			out.pauseAllowed = officialPauseAllowed;
			return out;
		}
		ResolveDefaultOnlineModeRules(mode, modOverlayActive, modStocks, modTimeMinutes, out.stocks, out.timeMinutes);
		return out;
	}

	// Authoritative online Mii size policy:
	// - In a Room with an explicit room ruleset override (e.g. customMiiSize set in custom ruleset / S4RM):
	//   honor the room override.
	// - Otherwise use the active mod ruleset default (true on 4xM; false on Vanilla and unlisted custom mods).
	inline constexpr bool ResolveOnlineCustomMiiSize(
		bool modDefaultCustomMiiSize,
		bool inRoom,
		bool hasRoomCustomMiiSizeOverride,
		bool roomCustomMiiSize) noexcept
	{
		if (inRoom && hasRoomCustomMiiSizeOverride)
			return roomCustomMiiSize;
		return modDefaultCustomMiiSize;
	}

	// PreMatchRoomRulesPacket (S4RM) wire flag bits for explicit room custom Mii size override.
	inline constexpr uint8_t kS4rmFlagHasCustomMiiSizeOverride = 0x40u;
	inline constexpr uint8_t kS4rmFlagCustomMiiSize = 0x80u;

	inline constexpr uint8_t PackS4rmCustomMiiSizeFlags(
		bool hasOverride,
		bool customMiiSize) noexcept
	{
		uint8_t bits = 0u;
		if (hasOverride)
			bits |= kS4rmFlagHasCustomMiiSizeOverride;
		if (hasOverride && customMiiSize)
			bits |= kS4rmFlagCustomMiiSize;
		return bits;
	}

	inline constexpr void UnpackS4rmCustomMiiSizeFlags(
		uint8_t flags,
		bool& outHasOverride,
		bool& outCustomMiiSize) noexcept
	{
		outHasOverride = (flags & kS4rmFlagHasCustomMiiSizeOverride) != 0u;
		outCustomMiiSize = outHasOverride && ((flags & kS4rmFlagCustomMiiSize) != 0u);
	}

	// PreMatchRoomRulesPacket (S4RM) bans byte bit-packing for authoritative Host room handicap policy:
	//   bits 0..2 (0x07): bans (0..5)
	//   bit  3    (0x08): hasExplicitHandicapPolicy (0=legacy packet without handicap policy)
	//   bits 4..7 (0xF0): 4-bit code mapped via kS4rmHandicapWirePctTable (0=Off, 1..8=10..80% legacy
	//                     exact match, 9..15=100,120,150,180,200,250,300%; old <=0.3.20 peers clamp >=9 to 80%).
	inline constexpr uint8_t kS4rmBansMask = 0x07u;
	inline constexpr uint8_t kS4rmBansFlagHasHandicapPolicy = 0x08u;
	inline constexpr uint8_t kS4rmBansHandicapShift = 4u;
	inline constexpr std::array<uint16_t, 16> kS4rmHandicapWirePctTable = {
		0u, 10u, 20u, 30u, 40u, 50u, 60u, 70u, 80u, 100u, 120u, 150u, 180u, 200u, 250u, 300u
	};

	inline constexpr EffectiveHandicapPolicy ResolveEffectiveRoomHandicapPolicy(
		bool hasHandicapOverride,
		bool roomHandicap,
		uint16_t roomMaxPct,
		bool hasExplicitRulesetHandicap,
		bool modAllows,
		uint16_t modMaxPct) noexcept
	{
		if (hasHandicapOverride)
		{
			if (!roomHandicap || roomMaxPct == 0u)
				return { 0u, 0u };
			return ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, roomMaxPct);
		}
		if (roomHandicap)
		{
			const uint16_t req = (roomMaxPct > 0u)
				? roomMaxPct
				: ((modAllows && modMaxPct > 0u) ? modMaxPct : kMaxRoomCustomHandicapPct);
			return ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, req);
		}
		if (!hasExplicitRulesetHandicap && modAllows)
		{
			const uint16_t req = (modMaxPct > 0u) ? modMaxPct : kMaxRoomCustomHandicapPct;
			return ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, req);
		}
		return { 0u, 0u };
	}

	inline constexpr uint8_t PackS4rmBansAndHandicap(
		uint8_t bans,
		bool hasHandicapPolicy,
		bool handicapEnabled,
		uint16_t maxHandicapPct) noexcept
	{
		const uint8_t clampedBans = (bans > 5u) ? 5u : bans;
		uint8_t wire = static_cast<uint8_t>(clampedBans & kS4rmBansMask);
		if (!hasHandicapPolicy)
			return wire;
		wire |= kS4rmBansFlagHasHandicapPolicy;
		const EffectiveHandicapPolicy pol = ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, handicapEnabled, maxHandicapPct);
		uint8_t code = 0u;
		if (pol.handicapMode == 2u && pol.maxHandicapPct > 0u)
		{
			for (size_t i = 1u; i < kS4rmHandicapWirePctTable.size(); ++i)
			{
				if (kS4rmHandicapWirePctTable[i] <= pol.maxHandicapPct)
					code = static_cast<uint8_t>(i);
				else
					break;
			}
		}
		wire |= static_cast<uint8_t>((code & 0x0Fu) << kS4rmBansHandicapShift);
		return wire;
	}

	inline constexpr void UnpackS4rmBansAndHandicap(
		uint8_t wireByte,
		uint8_t& outBans,
		bool& outHasHandicapPolicy,
		bool& outHandicapEnabled,
		uint16_t& outMaxHandicapPct) noexcept
	{
		const uint8_t rawBans = static_cast<uint8_t>(wireByte & kS4rmBansMask);
		outBans = (rawBans > 5u) ? 5u : rawBans;
		outHasHandicapPolicy = (wireByte & kS4rmBansFlagHasHandicapPolicy) != 0u;
		if (!outHasHandicapPolicy)
		{
			outHandicapEnabled = false;
			outMaxHandicapPct = 0u;
			return;
		}
		const uint8_t code = static_cast<uint8_t>((wireByte >> kS4rmBansHandicapShift) & 0x0Fu);
		if (code == 0u)
		{
			outHandicapEnabled = false;
			outMaxHandicapPct = 0u;
			return;
		}
		const uint16_t reqPct = kS4rmHandicapWirePctTable[code];
		const EffectiveHandicapPolicy pol = ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, reqPct);
		outHandicapEnabled = (pol.handicapMode == 2u && pol.maxHandicapPct > 0u);
		outMaxHandicapPct = outHandicapEnabled ? pol.maxHandicapPct : 0u;
	}

	inline constexpr uint8_t ClampHandicapIdxForPolicy(
		uint8_t rawIdx,
		EffectiveHandicapPolicy hcPol) noexcept
	{
		if (hcPol.handicapMode != 2u || hcPol.maxHandicapPct == 0u)
			return 0u;
		return ClampRetailHandicapIdx(rawIdx, hcPol.maxHandicapPct);
	}

	inline void ClampMatchSetupHandicapIndices(
		MatchSetup& setup,
		EffectiveHandicapPolicy hcPol) noexcept
	{
		for (auto& p : setup.players)
		{
			if (!p.active)
				continue;
			p.handicapIdx = ClampHandicapIdxForPolicy(p.handicapIdx, hcPol);
		}
	}

	// Resolves authoritative handicap policy during S4CP: prefers Host-synced S4RM/MatchSetup
	// policy when active so Host and Guest clamp S4HC indices identically (#322).
	inline constexpr EffectiveHandicapPolicy ResolveS4cpHandicapPolicy(
		EffectiveHandicapPolicy livePol,
		uint8_t setupHandicapMode,
		uint16_t setupMaxHandicapPct) noexcept
	{
		if (setupHandicapMode == 2u && setupMaxHandicapPct > 0u)
			return { setupHandicapMode, setupMaxHandicapPct };
		return livePol;
	}

	// Snapshots the local player's CSS handicap index for S4CP lock-in / live S4HC sync,
	// falling back to remembered Room handicap when CSS is not live and clamping to active policy.
	inline constexpr uint8_t ResolveS4cpLockedHandicapIdx(
		EffectiveHandicapPolicy hcPol,
		bool onCssLive,
		uint8_t liveSlotHandicapIdx,
		uint8_t rememberedHandicapIdx) noexcept
	{
		if (hcPol.handicapMode != 2u || hcPol.maxHandicapPct == 0u)
			return 0u;
		const uint8_t raw = onCssLive ? liveSlotHandicapIdx : rememberedHandicapIdx;
		return ClampHandicapIdxForPolicy(raw, hcPol);
	}

	inline constexpr uint32_t ComputeCrc32Ieee(const uint8_t* data, size_t len) noexcept
	{
		uint32_t crc = 0xFFFFFFFFu;
		for (size_t i = 0u; i < len; ++i)
		{
			crc ^= data[i];
			for (int b = 0; b < 8; ++b)
				crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
		}
		return ~crc;
	}

	// Companion handicap sync packet ("S4HC" v1, 16B) sent alongside S4CP whenever
	// handicapMode == 2 && maxHandicapPct > 0 so Room/Direct S4CP handicap edits sync
	// deterministically without colliding with S4CP portColor/ack/stage bits (#322).
	inline constexpr uint8_t kS4hcFlagCharPickLocked = 0x01u;

	struct alignas(4) PreMatchHandicapPacket
	{
		char magic[4];        // "S4HC"
		uint8_t version;      // 1
		uint8_t slot;         // 0..7
		uint8_t handicapIdx;  // 0..12 (clamped by receiver to active policy)
		uint8_t flags;        // bit0=charPickLocked
		uint32_t matchIdHash; // FNV-1a low 32 bits of matchId
		uint32_t crc32Be;     // big-endian IEEE CRC-32 over bytes [0..11]
	};
	static_assert(sizeof(PreMatchHandicapPacket) == 16);

	inline PreMatchHandicapPacket PackS4hcPacket(
		uint8_t slot,
		uint8_t handicapIdx,
		bool charPickLocked,
		uint32_t matchIdHash) noexcept
	{
		PreMatchHandicapPacket pkt{};
		pkt.magic[0] = 'S';
		pkt.magic[1] = '4';
		pkt.magic[2] = 'H';
		pkt.magic[3] = 'C';
		pkt.version = 1u;
		pkt.slot = (slot < 8u) ? slot : 0u;
		pkt.handicapIdx = handicapIdx;
		pkt.flags = charPickLocked ? kS4hcFlagCharPickLocked : 0u;
		pkt.matchIdHash = matchIdHash;
		const uint32_t crc = ComputeCrc32Ieee(reinterpret_cast<const uint8_t*>(&pkt), 12u);
		auto* crcDst = reinterpret_cast<uint8_t*>(&pkt.crc32Be);
		crcDst[0] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
		crcDst[1] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
		crcDst[2] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
		crcDst[3] = static_cast<uint8_t>(crc & 0xFFu);
		return pkt;
	}

	inline bool UnpackS4hcPacket(
		const uint8_t* raw,
		size_t rawLen,
		uint8_t localSlot,
		uint32_t expectedMatchHash,
		uint8_t& outSlot,
		uint8_t& outHandicapIdx,
		bool& outLocked) noexcept
	{
		if (!raw || rawLen != sizeof(PreMatchHandicapPacket))
			return false;
		if (raw[0] != 'S' || raw[1] != '4' || raw[2] != 'H' || raw[3] != 'C')
			return false;
		PreMatchHandicapPacket rx{};
		std::memcpy(&rx, raw, sizeof(rx));
		if (rx.version != 1u || rx.slot >= 8u || rx.slot == localSlot)
			return false;
		if (expectedMatchHash != 0u && rx.matchIdHash != expectedMatchHash)
			return false;
		const uint32_t rxCrc =
			(static_cast<uint32_t>(raw[12]) << 24u) |
			(static_cast<uint32_t>(raw[13]) << 16u) |
			(static_cast<uint32_t>(raw[14]) << 8u) |
			static_cast<uint32_t>(raw[15]);
		if (rxCrc != ComputeCrc32Ieee(raw, 12u))
			return false;
		outSlot = rx.slot;
		outHandicapIdx = rx.handicapIdx;
		outLocked = (rx.flags & kS4hcFlagCharPickLocked) != 0u;
		return true;
	}

	// Companion Friend Room Custom Fighters & non-Mii custom specials sync packet ("S4CS" v1, 16B).
	// Sent strictly when inRoomMode && customFighters is enabled (zero wire change when OFF,
	// preserving 100% compatibility with 0.3.28/0.3.29 clients).
	inline constexpr uint8_t kS4csFlagRoomCustomFightersOn = 0x01u;
	inline constexpr uint8_t kS4csFlagCharPickLocked = 0x02u;
	inline constexpr uint8_t kS4msFlagExpectCustomSpecials = 0x01u; // S4MS reserved[1] bit 0 (unused when bit1==0)

	inline constexpr uint8_t PackCustomSpecialsByte(const std::array<uint8_t, 4>& specials) noexcept
	{
		const uint8_t s0 = (specials[0] <= 2u) ? specials[0] : 0u;
		const uint8_t s1 = (specials[1] <= 2u) ? specials[1] : 0u;
		const uint8_t s2 = (specials[2] <= 2u) ? specials[2] : 0u;
		const uint8_t s3 = (specials[3] <= 2u) ? specials[3] : 0u;
		return static_cast<uint8_t>(s0 | (s1 << 2u) | (s2 << 4u) | (s3 << 6u));
	}

	inline constexpr std::array<uint8_t, 4> UnpackCustomSpecialsByte(uint8_t packed) noexcept
	{
		auto clampSp = [](uint8_t v) noexcept -> uint8_t { return (v <= 2u) ? v : 0u; };
		return {
			clampSp(static_cast<uint8_t>(packed & 0x03u)),
			clampSp(static_cast<uint8_t>((packed >> 2u) & 0x03u)),
			clampSp(static_cast<uint8_t>((packed >> 4u) & 0x03u)),
			clampSp(static_cast<uint8_t>((packed >> 6u) & 0x03u)),
		};
	}

	struct alignas(4) PreMatchCustomSpecialsPacket
	{
		char magic[4];        // "S4CS"
		uint8_t version;      // 1
		uint8_t slot;         // 0..7
		uint8_t flags;        // bit0=roomCustomFightersOn, bit1=charPickLocked
		uint8_t packedSp;     // 4x2-bit custom specials (0..2 each)
		uint32_t matchIdHash; // FNV-1a low 32 bits of matchId
		uint32_t crc32Be;     // big-endian IEEE CRC-32 over bytes [0..11]
	};
	static_assert(sizeof(PreMatchCustomSpecialsPacket) == 16);

	inline PreMatchCustomSpecialsPacket PackS4csPacket(
		uint8_t slot,
		bool roomCustomFightersOn,
		bool charPickLocked,
		const std::array<uint8_t, 4>& specials,
		uint32_t matchIdHash) noexcept
	{
		PreMatchCustomSpecialsPacket pkt{};
		pkt.magic[0] = 'S';
		pkt.magic[1] = '4';
		pkt.magic[2] = 'C';
		pkt.magic[3] = 'S';
		pkt.version = 1u;
		pkt.slot = (slot < 8u) ? slot : 0u;
		pkt.flags = static_cast<uint8_t>(
			(roomCustomFightersOn ? kS4csFlagRoomCustomFightersOn : 0u) |
			(charPickLocked ? kS4csFlagCharPickLocked : 0u));
		pkt.packedSp = PackCustomSpecialsByte(specials);
		pkt.matchIdHash = matchIdHash;
		const uint32_t crc = ComputeCrc32Ieee(reinterpret_cast<const uint8_t*>(&pkt), 12u);
		auto* crcDst = reinterpret_cast<uint8_t*>(&pkt.crc32Be);
		crcDst[0] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
		crcDst[1] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
		crcDst[2] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
		crcDst[3] = static_cast<uint8_t>(crc & 0xFFu);
		return pkt;
	}

	inline bool UnpackS4csPacket(
		const uint8_t* raw,
		size_t rawLen,
		uint8_t localSlot,
		uint32_t expectedMatchHash,
		uint8_t& outSlot,
		bool& outRoomCustomFightersOn,
		bool& outLocked,
		std::array<uint8_t, 4>& outSpecials) noexcept
	{
		if (!raw || rawLen != sizeof(PreMatchCustomSpecialsPacket))
			return false;
		if (raw[0] != 'S' || raw[1] != '4' || raw[2] != 'C' || raw[3] != 'S')
			return false;
		PreMatchCustomSpecialsPacket rx{};
		std::memcpy(&rx, raw, sizeof(rx));
		if (rx.version != 1u || rx.slot >= 8u || rx.slot == localSlot)
			return false;
		if (expectedMatchHash != 0u && rx.matchIdHash != expectedMatchHash)
			return false;
		const uint32_t rxCrc =
			(static_cast<uint32_t>(raw[12]) << 24u) |
			(static_cast<uint32_t>(raw[13]) << 16u) |
			(static_cast<uint32_t>(raw[14]) << 8u) |
			static_cast<uint32_t>(raw[15]);
		if (rxCrc != ComputeCrc32Ieee(raw, 12u))
			return false;
		outSlot = rx.slot;
		outRoomCustomFightersOn = (rx.flags & kS4csFlagRoomCustomFightersOn) != 0u;
		outLocked = (rx.flags & kS4csFlagCharPickLocked) != 0u;
		outSpecials = UnpackCustomSpecialsByte(rx.packedSp);
		return true;
	}

	// Single-source-of-truth S4SK setup-key hash shared by runtime pre-match sync and compiled tests.
	inline uint64_t ComputeMatchSetupKeyPure(
		const MatchSetup& setup,
		uint8_t gcSlotMask,
		const std::array<uint8_t, 32>& manifestSha256,
		uint8_t style,
		uint8_t damageRatio,
		uint8_t itemFrequency,
		bool scoreDisplay,
		bool damageGauge,
		bool pauseEnabled,
		EffectiveHandicapPolicy hcPol,
		const std::array<uint32_t, 3>& itemSwitchMask = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu }) noexcept
	{
		uint64_t h = 14695981039346656037ULL;
		auto mixU8 = [&](uint8_t v) { h ^= v; h *= 1099511628211ULL; };
		auto mixU32 = [&](uint32_t v) {
			mixU8(static_cast<uint8_t>((v >> 24u) & 0xFFu));
			mixU8(static_cast<uint8_t>((v >> 16u) & 0xFFu));
			mixU8(static_cast<uint8_t>((v >> 8u) & 0xFFu));
			mixU8(static_cast<uint8_t>(v & 0xFFu));
		};
		for (uint8_t b : manifestSha256)
			mixU8(b);

		const uint8_t handicapMode = hcPol.handicapMode;
		const uint16_t maxHandicapPct = hcPol.maxHandicapPct;
		mixU8(style);
		mixU8(damageRatio);
		mixU8(itemFrequency);
		if (itemFrequency > 0u)
		{
			mixU32(itemSwitchMask[0]);
			mixU32(itemSwitchMask[1]);
			mixU32(itemSwitchMask[2]);
		}
		mixU8(scoreDisplay ? 1u : 0u);
		mixU8(damageGauge ? 1u : 0u);
		mixU8(setup.customSpecialsEnabled ? 1u : 0u);
		mixU8(handicapMode);
		mixU8(static_cast<uint8_t>(maxHandicapPct & 0xFFu));
		mixU8(static_cast<uint8_t>((maxHandicapPct >> 8u) & 0xFFu));

		mixU8(setup.stageId);
		mixU8(setup.stageForm);
		mixU8(static_cast<uint8_t>(setup.substageVariant));
		mixU8(setup.stockCount);
		mixU8(setup.timeMinutes);
		mixU8(setup.teamBattle ? 1u : 0u);
		mixU8(setup.teamAttack ? 1u : 0u);
		mixU8(pauseEnabled ? 1u : 0u);
		mixU8(gcSlotMask);
		mixU32(static_cast<uint32_t>((setup.matchSeed >> 32u) & 0xFFFFFFFFu));
		mixU32(static_cast<uint32_t>(setup.matchSeed & 0xFFFFFFFFu));
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			const auto& p = setup.players[s];
			if (!p.active)
			{
				mixU8(0u);
				continue;
			}
			mixU8(1u);
			mixU8(static_cast<uint8_t>(s));
			mixU8(p.fighterId);
			mixU8(p.costumeId);
			mixU8(setup.teamBattle ? p.teamId : 0u);
			mixU8((handicapMode == 2u && maxHandicapPct > 0u) ? p.handicapIdx : 0u);
			mixU8(p.isCpu ? 1u : 0u);
			mixU8(static_cast<uint8_t>(p.padSlot));
			if (IsNativeKpadPadTypeU8(p.padType))
				mixU8(p.padType);
			mixU8(p.hasKeyConfig ? 1u : 0u);
			mixU32(p.hasKeyConfig ? ComputeCrc32Ieee(p.keyConfig.data(), p.keyConfig.size()) : 0u);
			if (p.fighterId >= 1u && p.fighterId <= 3u)
			{
				mixU8(p.hasMii ? 1u : 0u);
				if (p.hasMii)
				{
					mixU8(p.miiClass);
					mixU8(p.miiVoice);
					mixU8(static_cast<uint8_t>(p.miiHatId >> 8u));
					mixU8(static_cast<uint8_t>(p.miiHatId & 0xFFu));
					mixU8(static_cast<uint8_t>(p.miiOutfitId >> 8u));
					mixU8(static_cast<uint8_t>(p.miiOutfitId & 0xFFu));
					mixU8(p.miiFavColor);
					mixU8(p.miiCustomSize ? 1u : 0u);
					mixU32(ComputeCrc32Ieee(p.miiStoreData.data(), p.miiStoreData.size()));
				}
				for (uint8_t sp : p.customSpecials)
					mixU8(sp <= 2u ? sp : 0u);
			}
			else if (setup.customSpecialsEnabled)
			{
				for (uint8_t sp : p.customSpecials)
					mixU8(sp <= 2u ? sp : 0u);
			}
			// Strictly NO-OP when !setup.casual.has_non_default() or equipment_mode == Off
			if (setup.casual.equipment_mode != 0u)
			{
				const auto resolvedEq = setup.casual.resolve_slot_equipment(true, p.equipment);
				smash4_online::mix_slot_equipment_into_s4sk(h, setup.casual, static_cast<uint8_t>(s), resolvedEq);
			}
		}
		// Strictly NO-OP when !setup.casual.has_non_default() (default competitive S4SK stays bit-identical)
		smash4_online::mix_casual_rules_into_s4sk(h, setup.casual);
		return h;
	}

	// Copy all authoritative RoomCasualRules fields into a CoreBackend RoomRulesSnapshot.
	template <typename RoomSnapshotRulesT>
	inline void ApplyRoomCasualRulesToSnapshot(
		const smash4_online::RoomCasualRules& casual,
		RoomSnapshotRulesT& wr) noexcept
	{
		wr.showResults = casual.show_results;
		wr.sdPenalty2 = casual.sd_penalty_2;
		wr.suddenDeathMode = casual.sudden_death_mode;
		wr.equipmentMode = casual.equipment_mode;
		wr.allowEquipStats = casual.allow_equip_stats;
		wr.equipStatCap = casual.equip_stat_cap;
		wr.globalEquipAttack = casual.global_equipment.attack;
		wr.globalEquipDefense = casual.global_equipment.defense;
		wr.globalEquipSpeed = casual.global_equipment.speed;
		wr.globalEquipBonuses = casual.global_equipment.bonus_ids;
		wr.specialSmashEnabled = casual.special_smash.enabled;
		wr.specialVital = casual.special_smash.vital;
		wr.specialSize = casual.special_smash.size;
		wr.specialHead = casual.special_smash.head;
		wr.specialBody = casual.special_smash.body;
		wr.specialStatus = casual.special_smash.status;
		wr.specialWeight = casual.special_smash.weight;
		wr.specialSpeed = casual.special_smash.speed;
		wr.specialCamera = casual.special_smash.camera;
		wr.specialStaminaHp = casual.special_smash.stamina_hp;
	}

	// Merge legacy S4RM room rules into an existing CoreBackend RoomRulesSnapshot while
	// preserving authoritative RoomCasualRules so S4RM arriving after S4RC (or on Burst 2+)
	// never wipes Guest's showResults / equipment / Special Smash settings.
	template <typename RoomSnapshotRulesT, typename RoomRulesConfigT>
	inline RoomSnapshotRulesT MergeS4rmLegacyRulesIntoSnapshot(
		const RoomSnapshotRulesT& currentSnapshot,
		const RoomRulesConfigT& syncedGuestRules) noexcept
	{
		RoomSnapshotRulesT wr = currentSnapshot;
		wr.valid = true;
		wr.style = syncedGuestRules.style;
		wr.stocks = syncedGuestRules.stocks;
		wr.timeMinutes = syncedGuestRules.timeMinutes;
		wr.damageRatio = syncedGuestRules.damageRatio;
		wr.teamAttack = syncedGuestRules.teamAttack;
		wr.pauseNormal = syncedGuestRules.pauseNormal;
		wr.itemFrequency = syncedGuestRules.itemFrequency;
		wr.hazards = syncedGuestRules.hazards;
		wr.scoreDisplay = syncedGuestRules.scoreDisplay;
		wr.damageGauge = syncedGuestRules.damageGauge;
		wr.stockControl = syncedGuestRules.stockControl;
		wr.customFighters = syncedGuestRules.customFighters;
		wr.handicap = syncedGuestRules.handicap;
		wr.handicapMaxPercent = syncedGuestRules.handicapMaxPercent;
		wr.hasExplicitHandicap = syncedGuestRules.hasHandicapPolicyOverride ||
		                         syncedGuestRules.hasRulesetHandicapPolicy;
		wr.hasCustomMiiSizeOverride = syncedGuestRules.hasCustomMiiSizeOverride;
		wr.customMiiSize = syncedGuestRules.customMiiSize;
		wr.itemSwitchMask = syncedGuestRules.itemSwitchMask;
		ApplyRoomCasualRulesToSnapshot(syncedGuestRules.casual, wr);
		return wr;
	}

	// Apply a decoded peer S4EQ packet into MatchSetup under the currently active setup.casual policy.
	inline void ApplyRawS4eqPacketToSlot(
		MatchSetup& setup,
		const smash4_online::S4eqLoadoutPacket& eq) noexcept
	{
		if (eq.slot >= 8u)
			return;
		auto& dst = setup.players[eq.slot];
		dst.equipment = setup.casual.resolve_slot_equipment(true, eq.equipment);
		if (setup.customSpecialsEnabled)
		{
			for (size_t i = 0u; i < 4u; ++i)
				dst.customSpecials[i] = (eq.specials[i] <= 2u) ? eq.specials[i] : 0u;
			dst.hasCustomSpecials = true;
		}
	}

	// Apply authoritative Host S4RC casual rules and re-resolve BOTH cached out-of-order peer S4EQ
	// packets and Guest's own local CSS loadout so S4EQ -> S4RC arrival order never zeroes equipment
	// or causes S4SK divergence.
	inline void ApplyS4rcCasualRulesAndReResolveEquipment(
		MatchSetup& setup,
		uint8_t localSlot,
		smash4_online::RoomCasualRules rxCasual,
		const std::array<smash4_online::S4eqLoadoutPacket, 8>& rawEquipPkts,
		const std::array<bool, 8>& hasRawEquipPkt,
		bool hasLocalCssLoadout,
		const smash4_online::EquipmentLoadout& localCssEquip) noexcept
	{
		rxCasual.enforce_competitive_firewall(true);
		setup.casual = rxCasual;
		setup.autoSkipResults = !rxCasual.show_results;
		if (rxCasual.sudden_death_mode != 0u)
			setup.competitiveTimeoutTiebreak = false;

		for (size_t s = 0u; s < 8u; ++s)
		{
			auto& ps = setup.players[s];
			if (s == localSlot)
			{
				const smash4_online::EquipmentLoadout srcEq = hasLocalCssLoadout ? localCssEquip : ps.equipment;
				ps.equipment = rxCasual.resolve_slot_equipment(true, srcEq);
			}
			else if (hasRawEquipPkt[s])
			{
				ApplyRawS4eqPacketToSlot(setup, rawEquipPkts[s]);
			}
			else if (rxCasual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal))
			{
				if (ps.active)
					ps.equipment = rxCasual.resolve_slot_equipment(true, ps.equipment);
			}
			else if (rxCasual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kOff))
			{
				ps.equipment = {};
			}
			else
			{
				ps.equipment.canonicalize(rxCasual.equip_stat_cap);
			}
		}
	}

	// Pick the lowest unused "Set N" preset name so deleting Set 1 and saving never overwrites Set 2.
	inline std::string PickNextUnusedLoadoutPresetName(
		const std::vector<smash4_online::FighterSavedLoadoutPreset>& presets)
	{
		for (size_t idx = 1u; idx <= smash4_online::kMaxFighterLoadoutPresetsPerFighter; ++idx)
		{
			const std::string candidate = "Set " + std::to_string(idx);
			bool exists = false;
			for (const auto& existing : presets)
			{
				if (existing.name == candidate)
				{
					exists = true;
					break;
				}
			}
			if (!exists)
				return candidate;
		}
		return "Set " + std::to_string(smash4_online::kMaxFighterLoadoutPresetsPerFighter);
	}

	// Preserves live guest CSS premade custom specials (entry92[0x0C..0x0F]) unless the
	// 4Glory Loadout Editor holds authoritative specials (loaded from non-default saved
	// fighter_loadouts.json or actively edited/loaded/reset in the Loadout Editor).
	inline constexpr std::array<uint8_t, 4> ResolveRoomLocalNonMiiCustomSpecials(
		bool customSpecialsEnabled,
		uint8_t fighterId,
		const std::array<uint8_t, 4>& liveGuestSpecials,
		bool hasLoadout,
		bool loadoutSpecialsAuthoritative,
		const std::array<uint8_t, 4>& loadoutSpecials) noexcept
	{
		if (customSpecialsEnabled && !IsMiiUiFighter(fighterId) &&
		    hasLoadout && loadoutSpecialsAuthoritative)
		{
			return smash4_online::clamp_mii_specials(loadoutSpecials);
		}
		return liveGuestSpecials;
	}

	// Loads <Online>/fighter_loadouts.json at most once after onlineDir is populated.
	// Crucially does NOT latch loadedFlag=true when onlineDir is still empty at early boot.
	inline bool TryLoadFighterLoadoutsOnce(
		bool& loadedFlag,
		std::string_view onlineDir,
		smash4_online::FighterLoadoutsStore& store) noexcept
	{
		if (loadedFlag)
			return true;
		if (onlineDir.empty())
			return false;
		loadedFlag = true;
		smash4_online::FighterLoadoutsStore loaded{};
		if (smash4_online::load_fighter_loadouts_file(std::filesystem::path(onlineDir), loaded))
		{
			store = std::move(loaded);
			return true;
		}
		return false;
	}

	struct LoadoutPresetsViewport
	{
		size_t totalRows = 2u;   // 2 + min(presetCount, 8) -> 2..10
		size_t startRow = 0u;    // first visible row index (0..totalRows-visibleRows)
		size_t visibleRows = 2u; // min(totalRows, maxVisibleRows)
		bool hasMoreAbove = false;
		bool hasMoreBelow = false;
	};

	inline constexpr LoadoutPresetsViewport ComputeLoadoutPresetsViewport(
		size_t presetCount,
		size_t focusedRow,
		size_t currentScrollStart = 0u,
		size_t maxVisibleRows = 6u) noexcept
	{
		const size_t clampedPresets = (presetCount <= smash4_online::kMaxFighterLoadoutPresetsPerFighter)
			? presetCount
			: smash4_online::kMaxFighterLoadoutPresetsPerFighter;
		const size_t total = 2u + clampedPresets;
		const size_t vis = (maxVisibleRows == 0u)
			? total
			: ((total < maxVisibleRows) ? total : maxVisibleRows);
		const size_t maxStart = (total > vis) ? (total - vis) : 0u;
		const size_t foc = (focusedRow < total) ? focusedRow : (total - 1u);
		size_t start = (currentScrollStart <= maxStart) ? currentScrollStart : maxStart;
		if (foc < start)
			start = foc;
		else if (foc >= start + vis)
			start = foc - vis + 1u;
		if (start > maxStart)
			start = maxStart;
		return LoadoutPresetsViewport{
			total,
			start,
			vis,
			start > 0u,
			(start + vis) < total
		};
	}

	// 4xM match-wide 3-frame Input Buffer handicap table (verified against retail 0x100B0258,
	// 4xM 1.8.2 readme, and 4xM dev 12/27/2026):
	//   Match-wide 3f buffer: 10% (idx 1), 30% (idx 3), 50% (idx 5), 80% (idx 7),
	//                         125% (idx 9), 200% (idx 11), 300% (idx 12).
	//   Per-player 0f buffer: 0% (0), 20% (2, auto L-cancel), 40% (4, Turbo),
	//                         60% (6, auto L-cancel + Turbo), 100% (8), 150% (10).
	inline constexpr bool IsFourXmMatchWideBufferHandicapIdx(uint8_t handicapIdx) noexcept
	{
		switch (handicapIdx)
		{
		case 1u:  // 10%
		case 3u:  // 30%
		case 5u:  // 50%
		case 7u:  // 80%
		case 9u:  // 125%
		case 11u: // 200%
		case 12u: // 300%
			return true;
		default:
			return false;
		}
	}

	inline std::string FormatFourXmInputBufferWarning(bool modHandicapActive, uint8_t handicapIdx)
	{
		if (!modHandicapActive || !IsFourXmMatchWideBufferHandicapIdx(handicapIdx))
			return {};
		const unsigned pct = static_cast<unsigned>(RetailHandicapDamageForIdx(handicapIdx));
		return "Input Buffer " + std::to_string(pct) + "% is match-wide (affects all players)";
	}

	// Formal transition selector for MainLoopSeam entering native StageSelectScene.
	// Prevents dereferencing a finalized CSS scene (whose +0x1D4 readyBannerPtr is zeroed by
	// CharacterSelectBaseScene::finalize at 0x02050D74) or double-pushing StageSelectScene.
	enum class SssTransitionAction : uint8_t
	{
		None = 0,
		TriggerNativeCssExit,  // Live CSS with non-null readyBannerPtr and no live StageSelectScene
		PopTopSceneAndState2,  // Live StageSelectScene or CSS missing readyBanner -> PopScene(seqMgr) + RequestState(2)
		RequestState2Direct,   // Bare MeleeLocalSequenceScene (no CSS/SSS on top) -> RequestState(2)
	};

	inline constexpr SssTransitionAction ResolveSssTransitionAction(
		uint32_t seqThis,
		uint32_t seqMgr,
		uint32_t cssThis,
		uint32_t readyBannerPtr,
		bool sssLive,
		bool hasBuildMatchFromCss,
		bool hasStateStackReplaceTop,
		bool hasPopScene) noexcept
	{
		if (seqThis < 0x10000000u || !hasBuildMatchFromCss || !hasStateStackReplaceTop)
			return SssTransitionAction::None;
		if (!sssLive && cssThis >= 0x10000000u && readyBannerPtr >= 0x10000000u)
			return SssTransitionAction::TriggerNativeCssExit;
		if (sssLive || cssThis >= 0x10000000u)
		{
			if (seqMgr >= 0x01000000u && hasPopScene)
				return SssTransitionAction::PopTopSceneAndState2;
			return SssTransitionAction::None;
		}
		return SssTransitionAction::RequestState2Direct;
	}

	// Retail USA v304 CharacterSelectBaseScene::update (0x020532A4) ONLY invokes
	// checkReadyExit (0x02051D90 -> SetExitResult(2) -> 0x0204D778 cssThis+336=5) when:
	//   - cssThis->nextState (+336) == 3 (live interactive CSS, not intro/exiting),
	//   - sub_0205120C(cssThis) == 0 (*(0x102F72D8)+24 == 0, no active modal/sub-overlay),
	//   - cssThis+503 == 0, cssThis+473 == 0, and cssThis+916 == 0 (0x02051C80).
	// When any retail precondition is false, TriggerNativeCssExit can never complete;
	// fall straight through to PopTopSceneAndState2 instead.
	inline constexpr bool CanTriggerNativeCssReadyExit(
		uint32_t cssNextState,
		bool cssSubDialogBusy,
		uint8_t cssFlag503,
		uint8_t cssFlag473,
		uint8_t cssFlag916) noexcept
	{
		return cssNextState == 3u && !cssSubDialogBusy &&
		       cssFlag503 == 0u && cssFlag473 == 0u && cssFlag916 == 0u;
	}

	// Bounded wall-clock escalation state machine for CSS -> StageSelectScene entry.
	// Prevents any stalled TriggerNativeCssExit (readyBanner->mc44 race or blocked
	enum class SssSceneLifecycle : uint8_t
	{
		Inactive = 0,
		Live = 1,
		AwaitingState2 = 2,
		AwaitingState2ReengageRanked = 3,
	};

	// Preserve AwaitingState2ReengageRanked across watchdog State 2 retries so
	// HookEnterState2 always re-engages RankedSssPlugin after popping a live SSS.
	inline constexpr SssSceneLifecycle NextSssLifecycleForState2Retry(SssSceneLifecycle current) noexcept
	{
		return (current == SssSceneLifecycle::AwaitingState2ReengageRanked)
			? SssSceneLifecycle::AwaitingState2ReengageRanked
			: SssSceneLifecycle::AwaitingState2;
	}

	// While RankedSssPlugin is temporarily disengaged during a live-SSS pop/re-push,
	// defer pumping S4SS packets until HookEnterState2 restores engagement so remote
	// strike actions cannot advance BrawlOnlineCore without RankedSssPlugin.
	inline constexpr bool ShouldPumpS4ssDuringPreMountWatchdog(SssSceneLifecycle current) noexcept
	{
		return current != SssSceneLifecycle::AwaitingState2ReengageRanked;
	}

	struct SssFailOpenTeardownPlan
	{
		bool sendPeerLeaveBurstBeforeClose = true;
		bool clearPreBuildSetup = true;
		bool reportRankedPeerGoneBeforeSessionEnd = false;
		bool clearPostSetRankedChatAndLeave = false;
	};

	inline constexpr SssFailOpenTeardownPlan ResolveSssFailOpenTeardownPlan(
		bool wasRanked,
		bool wasInRoom) noexcept
	{
		const bool reportRanked = wasRanked && !wasInRoom;
		return SssFailOpenTeardownPlan{
			/*sendPeerLeaveBurstBeforeClose=*/true,
			/*clearPreBuildSetup=*/true,
			/*reportRankedPeerGoneBeforeSessionEnd=*/reportRanked,
			/*clearPostSetRankedChatAndLeave=*/reportRanked,
		};
	}

	// CharacterSelectBaseScene::update) or stalled EnterState(2) from trapping players
	// permanently behind the solid black "Stage Select..." pass-through curtain.
	enum class SssEnterEscalationAction : uint8_t
	{
		None = 0,
		EscalatePopToState2,
		RetryState2Direct,
		FailOpenToCss,
	};

	struct SssEnterTransitionTracker
	{
		enum class Phase : uint8_t
		{
			Idle = 0,
			NativeCssExitPending,
			PopToState2Pending,
			AwaitingSssMount,
			TimedOut,
		};

		static constexpr uint64_t kNativeExitEscalationMs = 2500ull;
		static constexpr uint64_t kState2RetryIntervalMs = 1500ull;
		static constexpr uint32_t kMaxState2Retries = 2u;
		static constexpr uint64_t kSssMountTimeoutMs = 5000ull;
		static constexpr uint64_t kReenterCssSettleWatchdogMs = 8000ull;

		Phase phase = Phase::Idle;
		uint64_t phaseStartedMs = 0ull;
		uint32_t state2Retries = 0u;
		uint64_t reenterCssArmedMs = 0ull;

		void Reset() noexcept
		{
			phase = Phase::Idle;
			phaseStartedMs = 0ull;
			state2Retries = 0u;
			reenterCssArmedMs = 0ull;
		}

		void ArmReenterCssWait(uint64_t nowMs) noexcept
		{
			reenterCssArmedMs = nowMs;
		}

		void ClearReenterCssWait() noexcept
		{
			reenterCssArmedMs = 0ull;
		}

		bool CheckReenterCssWatchdog(uint64_t nowMs, bool pausedInResultsOrMatch) noexcept
		{
			if (pausedInResultsOrMatch)
			{
				reenterCssArmedMs = nowMs;
				return false;
			}
			if (reenterCssArmedMs == 0ull || nowMs < reenterCssArmedMs)
			{
				reenterCssArmedMs = nowMs;
				return false;
			}
			return (nowMs - reenterCssArmedMs) >= kReenterCssSettleWatchdogMs;
		}

		void Begin(uint64_t nowMs, SssTransitionAction action) noexcept
		{
			state2Retries = 0u;
			phaseStartedMs = nowMs;
			if (action == SssTransitionAction::TriggerNativeCssExit)
				phase = Phase::NativeCssExitPending;
			else if (action == SssTransitionAction::PopTopSceneAndState2 ||
			         action == SssTransitionAction::RequestState2Direct)
				phase = Phase::PopToState2Pending;
			else
				phase = Phase::Idle;
		}

		void MarkEnterState2Seen(uint64_t nowMs) noexcept
		{
			if (phase == Phase::Idle)
				return;
			phase = Phase::AwaitingSssMount;
			phaseStartedMs = nowMs;
		}

		bool IsActive() const noexcept
		{
			return phase == Phase::NativeCssExitPending ||
			       phase == Phase::PopToState2Pending ||
			       phase == Phase::AwaitingSssMount;
		}

		bool IsTimedOut() const noexcept
		{
			return phase == Phase::TimedOut;
		}

		SssEnterEscalationAction Tick(uint64_t nowMs) noexcept
		{
			if (phase == Phase::Idle || phase == Phase::TimedOut)
				return SssEnterEscalationAction::None;
			if (nowMs < phaseStartedMs)
			{
				phaseStartedMs = nowMs;
				return SssEnterEscalationAction::None;
			}
			const uint64_t elapsed = nowMs - phaseStartedMs;
			if (phase == Phase::NativeCssExitPending)
			{
				if (elapsed >= kNativeExitEscalationMs)
				{
					phase = Phase::PopToState2Pending;
					phaseStartedMs = nowMs;
					state2Retries = 0u;
					return SssEnterEscalationAction::EscalatePopToState2;
				}
				return SssEnterEscalationAction::None;
			}
			if (phase == Phase::PopToState2Pending)
			{
				if (elapsed >= kState2RetryIntervalMs)
				{
					if (state2Retries < kMaxState2Retries)
					{
						++state2Retries;
						phaseStartedMs = nowMs;
						return SssEnterEscalationAction::RetryState2Direct;
					}
					phase = Phase::TimedOut;
					phaseStartedMs = nowMs;
					return SssEnterEscalationAction::FailOpenToCss;
				}
				return SssEnterEscalationAction::None;
			}
			// Phase::AwaitingSssMount
			if (elapsed >= kSssMountTimeoutMs)
			{
				phase = Phase::TimedOut;
				phaseStartedMs = nowMs;
				return SssEnterEscalationAction::FailOpenToCss;
			}
			return SssEnterEscalationAction::None;
		}
	};

	// Wall-clock ceiling for g_pendingReenterStageSelectAfterCss waiting on CSS settle
	// (after leaving MeleeScene / ViewingResults) before forcing StageSelect entry or fail-open.
	inline constexpr uint64_t kReenterSssAfterCssWatchdogMs = 8000ull;

	// True throughout any active match OR unfinished Ranked/Bo3 set transition (including
	// between-game Results, CSS pass-through, Stage Striking, and Ranked CharPick).
	// Prevents mid-set Update Required or Maintenance popups from interrupting a live set.
	inline constexpr bool IsInActiveOnlineMatchOrSet(
		State st,
		bool inMeleeScene,
		bool inOnlineStageStrike,
		bool pendingEnterSss,
		bool pendingReenterSss,
		bool pendingBo3NextGame,
		bool charPickActive,
		bool postStrikeCharPickActive,
		bool rankedHasUnfinishedSet) noexcept
	{
		if (inMeleeScene ||
		    st == State::InMatchRollback ||
		    st == State::LaunchingMatch ||
		    st == State::StageStriking ||
		    st == State::RankedCharPick ||
		    st == State::ViewingResults ||
		    st == State::ReturningToCss)
			return true;
		return inOnlineStageStrike || pendingEnterSss || pendingReenterSss ||
		       pendingBo3NextGame || charPickActive || postStrikeCharPickActive ||
		       rankedHasUnfinishedSet;
	}

	// USA v304 cross_f.rpx main() (0x02C775A0: addi r3, r1, 0x8; bl 0x023A6EF0) stack-allocates
	// AppSceneManager (seqMgr = ReadBE32(seqThis)) on Core 1's default main thread stack inside
	// Cemu's mmuRange_CEMU_AREA (0x0E000000..0x0FBFFFFF), strictly below MEM2 (0x10000000).
	// SceneManager pointers MUST therefore be validated with >= 0x01000000u (never >= 0x10000000u).
	inline constexpr uint32_t kGuestMinSceneManagerVa = 0x01000000u;

	inline constexpr bool IsValidGuestSceneManagerVa(uint32_t seqMgr) noexcept
	{
		return seqMgr >= kGuestMinSceneManagerVa;
	}

	// Formal transition selector for PopStageSelectSceneToCssGuest returning from StageSelectScene
	// to CharacterSelectNormalScene (Ranked Bo3 Game 2+ post-strike character counterpick, peer-left
	// abort, or peer-timeout abort).
	// Verified against USA v304 SceneManager::update (0x033B96B0), SceneManager::popScene (0x033BA150),
	// MeleeLocalSequenceScene::Update (0x02176C80 -> 0x02176DB8/0x02176DDC), and EnterState (0x02177468).
	enum class SssReturnToCssAction : uint8_t
	{
		None = 0,
		PopChildViaRetailBack,    // Live non-exiting child scene & topSeqState==2 -> StateQueue result=1 + PopScene (MeleeLocalSequenceScene::Update(2) transitions to State 1 with +0xE8=4)
		PopChildAndReplaceState1, // Live non-exiting child scene & topSeqState!=2 -> StateQueue clear + PopScene + StateStack::replaceTop(1)
		SetResult1OnExitingChild, // Already-exiting child scene & topSeqState==2 -> StateQueue result=1 only (never double-pop)
		RequestState1Direct,      // Already on MeleeLocalSequenceScene (curScene==seqThis) or exiting non-state-2 -> StateQueue clear + StateStack::replaceTop(1) (never pop MeleeLocalSequenceScene)
	};

	inline constexpr SssReturnToCssAction ResolveSssReturnToCssAction(
		uint32_t seqThis,
		uint32_t seqMgr,
		uint32_t curScene,
		uint8_t curIsExiting,
		uint32_t topSeqState,
		bool hasPopScene,
		bool hasStateStackReplaceTop) noexcept
	{
		if (seqThis < 0x10000000u || !IsValidGuestSceneManagerVa(seqMgr) || !hasStateStackReplaceTop)
			return SssReturnToCssAction::None;
		const bool hasChildOnTop = (curScene >= 0x10000000u && curScene != seqThis);
		if (hasChildOnTop)
		{
			if (curIsExiting == 0u)
			{
				if (!hasPopScene)
					return SssReturnToCssAction::None;
				return (topSeqState == 2u)
					? SssReturnToCssAction::PopChildViaRetailBack
					: SssReturnToCssAction::PopChildAndReplaceState1;
			}
			return (topSeqState == 2u)
				? SssReturnToCssAction::SetResult1OnExitingChild
				: SssReturnToCssAction::RequestState1Direct;
		}
		if (curScene == seqThis)
			return SssReturnToCssAction::RequestState1Direct;
		return SssReturnToCssAction::None;
	}

	// Suppress vanilla StageSelectScene input/updates once a return-to-CSS transition is armed
	// (either pending MainLoopSeam pop or active retry tracker before v15_Finalize completes)
	// so a still-held A/B press on the deciding frame can never re-enter decideStage or onCancel.
	inline constexpr bool ShouldSuppressStageSelectInputWhileReturning(
		bool sssAbortReturnActive,
		bool pendingPopSssToCssForCharPick) noexcept
	{
		return sssAbortReturnActive || pendingPopSssToCssForCharPick;
	}

	// Guest state-machine quiescence gate for BaseSnapshot capture on CharacterSelectNormalScene.
	// Capturing BaseSnapshot while SceneManager is mid-transition or PortraitMgr (0x102F72CC) /
	// CssLayoutExit (0x102F704C) has an in-flight async load causes restored snapshots to hang
	// inside CharacterSelectBaseScene::isExitDone (0x020510F4) when popping CSS for LaunchMelee.
	inline constexpr uint64_t kBaseSnapshotMinCssWarmupFrames = 30u;

	struct BaseSnapshotCaptureQuiesceInput
	{
		uint64_t bootFrame = 0u;
		uint64_t cssEnteredBootFrame = 0u;
		bool onCssLive = false;
		uint32_t cssSceneThis = 0u;
		uint32_t cssUpdateFrame = 0u;
		uint32_t seqSceneThis = 0u;
		uint32_t sceneMgrThis = 0u;
		uint32_t curScene = 0u;
		uint8_t curIsExiting = 0u;
		uint32_t enterCountdown = 0u;
		uint32_t exitCountdown = 0u;
		uint32_t transitionMode = 0u;
		uint8_t replaceRequested = 0u;
		uint8_t popRequested = 0u;
		uint8_t replaceRootRequested = 0u;
		bool portraitMgrIdle = true;
		bool cssLayoutExitIdle = true;
	};

	inline constexpr bool IsBaseSnapshotCaptureGuestStateQuiesced(
		const BaseSnapshotCaptureQuiesceInput& in) noexcept
	{
		if (in.bootFrame < in.cssEnteredBootFrame + kBaseSnapshotMinCssWarmupFrames)
			return false;
		if (!in.onCssLive || in.cssSceneThis < 0x10000000u || in.cssUpdateFrame < 1u)
			return false;
		if (in.seqSceneThis < 0x10000000u || in.sceneMgrThis < 0x01000000u)
			return false;
		if (in.curScene != in.cssSceneThis || in.curIsExiting != 0u)
			return false;
		if (in.enterCountdown != 0u || in.exitCountdown != 0u || in.transitionMode != 0u)
			return false;
		if (in.replaceRequested != 0u || in.popRequested != 0u || in.replaceRootRequested != 0u)
			return false;
		if (!in.portraitMgrIdle || !in.cssLayoutExitIdle)
			return false;
		return true;
	}

	// Bounded retry/backoff state for BaseSnapshot capture failures (e.g. host low-RAM OOM),
	// preventing 60 Hz capture thrashing while allowing recovery if memory becomes available.
	constexpr uint32_t kBaseSnapshotMaxCaptureFailures = 3u;
	constexpr uint64_t kBaseSnapshotFailureRetryCooldownFrames = 300u;

	struct BaseSnapshotCaptureBackoff
	{
		uint32_t consecutiveFailures = 0u;
		uint64_t nextRetryBootFrame = 0u;
		bool exhausted = false;

		constexpr void Reset() noexcept
		{
			consecutiveFailures = 0u;
			nextRetryBootFrame = 0u;
			exhausted = false;
		}

		constexpr bool ShouldAttempt(uint64_t bootFrame) const noexcept
		{
			if (exhausted)
				return false;
			return bootFrame >= nextRetryBootFrame;
		}

		// Records a failed capture attempt; returns true once max retries are exhausted.
		constexpr bool RecordFailure(uint64_t bootFrame) noexcept
		{
			if (consecutiveFailures < kBaseSnapshotMaxCaptureFailures)
				++consecutiveFailures;
			if (consecutiveFailures >= kBaseSnapshotMaxCaptureFailures)
			{
				exhausted = true;
				nextRetryBootFrame = UINT64_MAX;
				return true;
			}
			nextRetryBootFrame = (bootFrame <= UINT64_MAX - kBaseSnapshotFailureRetryCooldownFrames)
				? (bootFrame + kBaseSnapshotFailureRetryCooldownFrames)
				: UINT64_MAX;
			return false;
		}
	};

	// Formal transition selector for MainLoopSeam launching MeleeScene after BaseSnapshot restore.
	enum class LaunchMeleeTransitionAction : uint8_t
	{
		None = 0,
		PopTopAndRequestState3, // Non-exiting child scene (CSS/SSS) on top -> PopScene + RequestState(3)
		RequestState3Direct,    // Top scene is already MeleeLocalSequenceScene or already exiting -> RequestState(3) only
		FallbackLaunchDirect,   // Missing seqMgr/hooks or null top scene -> ApplyPostBuildMatchSetup + LaunchMelee direct
	};

	inline constexpr LaunchMeleeTransitionAction ResolveLaunchMeleeTransitionAction(
		uint32_t seqThis,
		uint32_t seqMgr,
		uint32_t curScene,
		uint8_t curIsExiting,
		bool hasPopScene,
		bool hasStateStackReplaceTop) noexcept
	{
		if (seqThis < 0x10000000u)
			return LaunchMeleeTransitionAction::None;
		if (seqMgr >= 0x01000000u && hasPopScene && hasStateStackReplaceTop && curScene >= 0x10000000u)
		{
			if (curScene == seqThis || curIsExiting != 0u)
				return LaunchMeleeTransitionAction::RequestState3Direct;
			return LaunchMeleeTransitionAction::PopTopAndRequestState3;
		}
		return LaunchMeleeTransitionAction::FallbackLaunchDirect;
	}

	// ---- CSS transition portrait isolation & match-launch curtain policy ----
	// Bounded failsafe ceiling for the dark matte transition cover between
	// RestoreBaseSnapshot and BattleScene::OnSimStart so the curtain can never stick.
	inline constexpr uint64_t kMatchLaunchCurtainMaxHoldMs = 4000u;

	// When entering native StageSelectScene via TriggerNativeCssExit, live CSS remains
	// visible during the ~30-frame Ready-To-Fight exit animation. Defer InjectPreBuildMatchSetup
	// until MeleeLocalSequenceScene::EnterState(2) (after CSS finalizes) so match-slot writes
	// (especially Guest localSlot=1 receiving Host's fighter in slot 0, or Random resolution)
	// never flash a wrong character portrait on CSS before leaving.
	inline constexpr bool ShouldDeferPreBuildMatchSetupForSssTransition(SssTransitionAction action) noexcept
	{
		return action == SssTransitionAction::TriggerNativeCssExit;
	}

	// When popping restored BaseSnapshot CSS to enter MeleeLocalSequenceScene state 3,
	// defer SyncNativeRules + InjectPreBuildMatchSetup + BuildMatchFromCss into HookLaunchMelee
	// (after CharacterSelectNormalScene finalizes) so restored CSS never repaints mismatched portraits.
	inline constexpr bool ShouldDeferMatchPreBuildUntilLaunchMelee(LaunchMeleeTransitionAction action) noexcept
	{
		return action == LaunchMeleeTransitionAction::PopTopAndRequestState3 ||
		       action == LaunchMeleeTransitionAction::RequestState3Direct;
	}

	// Suppress CharaFace portrait updates and stale BaseSnapshot CSS widget refreshes while
	// leaving CSS for Match Launch, Waiting Room staging, or Stage Select exit.
	inline constexpr bool ShouldSuppressCssVisualRefreshDuringTransition(
		State curState,
		bool pendingForceLaunchGuest,
		bool awaitingEnterState3,
		bool awaitingPracticeLaunch,
		bool pendingSssPreBuildSetup) noexcept
	{
		return curState == State::LaunchingMatch ||
		       pendingForceLaunchGuest ||
		       awaitingEnterState3 ||
		       awaitingPracticeLaunch ||
		       pendingSssPreBuildSetup;
	}

	// Automatically disarm the match-launch transition curtain on every lifecycle phase
	// other than LaunchingMatch (covers launch complete, disconnect, LRAS, abort, cancel, shutdown).
	inline constexpr bool ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase nextPhase) noexcept
	{
		return nextPhase != MatchLifecyclePhase::LaunchingMatch;
	}

	// Also disarm the match-launch transition curtain if SceneManager transitions to any
	// scene outside the CSS -> MeleeScene launch path.
	inline constexpr bool ShouldDisarmMatchLaunchCurtainOnScene(std::string_view sceneName) noexcept
	{
		return sceneName != "MeleeScene" &&
		       sceneName != "CharacterSelectNormalScene" &&
		       sceneName != "MeleeLocalSequenceScene";
	}

	// ---- Free P1 CSS hand & locked-state input/action policy ----
	// Backing out from Online CSS (via Back arrow click or Hold-B) is permitted in all idle,
	// searching, paired-rematch, and Room states, and strictly blocked during Ranked Bo3
	// mid-set character pick or active match/stage transitions.
	inline constexpr bool CanBackOutFromOnlineCss(
		State curState,
		BrawlOnlineCore::SearchMode mode,
		bool inRoom,
		bool pairedRematchActive,
		bool charPickActive) noexcept
	{
		if (curState == State::LaunchingMatch || curState == State::StageStriking)
			return false;
		if (inRoom || pairedRematchActive)
			return true;
		if (curState == State::RankedCharPick ||
		    (charPickActive && mode == BrawlOnlineCore::SearchMode::Ranked))
			return false;
		return true;
	}

	// Prevent accidental fighter clicks/swaps while locked, searching, or transitioning off CSS.
	inline constexpr bool CanClickFighterOnOnlineCss(
		bool isOnlineCss,
		bool locked,
		State curState) noexcept
	{
		if (!isOnlineCss)
			return true;
		if (locked || curState == State::LaunchingMatch ||
		    curState == State::StageStriking || curState == State::Searching)
			return false;
		return true;
	}

	enum class CssUnselectFighterAction : uint8_t
	{
		RunOriginal = 0,
		UnreadyAndAllowUnselect,
		BlockWithError,
	};

	// When the player clicks their own placed coin with their free P1 hand while locked/ready,
	// Ranked Bo3 locked picks and active match transitions are blocked with error SFX, while
	// Unranked/Direct rematch, Room Ready, and Searching cleanly unready/cancel and pick up the coin.
	inline constexpr CssUnselectFighterAction ResolveCssUnselectFighterAction(
		bool isOnlineCss,
		bool locked,
		State curState,
		BrawlOnlineCore::SearchMode mode,
		bool inRoom,
		bool pairedRematchActive,
		bool charPickMyLocked,
		bool charPickAllPeersLocked = false) noexcept
	{
		if (!isOnlineCss)
			return CssUnselectFighterAction::RunOriginal;
		if (curState == State::LaunchingMatch || curState == State::StageStriking)
			return CssUnselectFighterAction::BlockWithError;
		if (charPickMyLocked && charPickAllPeersLocked &&
		    (pairedRematchActive || curState == State::RankedCharPick || inRoom))
			return CssUnselectFighterAction::BlockWithError;
		if (!inRoom && !pairedRematchActive && charPickMyLocked &&
		    (curState == State::RankedCharPick || mode == BrawlOnlineCore::SearchMode::Ranked))
			return CssUnselectFighterAction::BlockWithError;
		if (locked || curState == State::Searching)
			return CssUnselectFighterAction::UnreadyAndAllowUnselect;
		return CssUnselectFighterAction::RunOriginal;
	}

	struct LockedCssInputPolicyResult
	{
		bool passthroughSubWidget = false;
		bool preserveAnalogStick = false;
		bool allowButtonA = false;
		bool stripCostumeAndMenuButtons = false;
		bool allowHoldBBackOut = false;
		bool allowShortBUnready = false;
	};

	// Matches retail Smash 4 CSS hand freedom after picking/locking a fighter:
	// - During an active CSS exit/match transition (LaunchingMatch / StageStriking / pop),
	//   fail completely closed (no A clicks, no stick, no unready/back-out, no sub-widget).
	// - When a native CSS sub-widget (nametag dropdown / Name Entry / Mii picker) is open,
	//   pass all inputs through natively so stick/D-pad/A/B operate the dialog normally.
	// - Otherwise keep left analog stick (lx/ly) and A clicks live so P1 can move freely,
	//   open their nametag box, click the Back arrow, click Room controls, or pick up their coin,
	//   while stripping costume-cycling/start buttons (X/Y/L/R/ZL/ZR/Plus/Minus) until unreadied.
	inline constexpr LockedCssInputPolicyResult EvaluateLockedCssInputPolicy(
		bool subWidgetOpen,
		bool inActiveTransition,
		bool canBackOut,
		bool canUnready,
		bool bHeldLongEnough) noexcept
	{
		if (inActiveTransition)
			return { false, false, false, true, false, false };
		if (subWidgetOpen)
			return { true, true, true, false, false, false };
		return {
			false,
			true,
			true,
			true,
			canBackOut && bHeldLongEnough,
			canUnready
		};
	}

	// A readied Room Host clicking btn_03 (Rules) must automatically unready BEFORE entering
	// RuleSequenceScene so guests readying up cannot launch a match out from under native Rules.
	inline constexpr bool ShouldUnreadyHostBeforeEnteringNativeRules(
		bool inRoom,
		bool isHost,
		bool wasRoomReady) noexcept
	{
		return inRoom && isHost && wasRoomReady;
	}

	// Re-snapshot and transmit S4CP when the player edits their nametag/controls via their
	// free CSS hand after already locking in during Paired Rematch or Ranked Bo3 CharPick.
	inline constexpr bool ShouldResyncS4cpOnLockedNameTagChange(
		bool charPickActive,
		bool pairedRematchActive,
		bool charPickMyLocked,
		bool nameTagChanged) noexcept
	{
		return nameTagChanged && charPickMyLocked && (charPickActive || pairedRematchActive);
	}

	// PracticeScene waiting-room staging atomicity: once MainLoopSeam has popped CSS to stage
	// PracticeScene (awaitingPracticeLaunch) OR entered PracticeScene (inPracticeQueue), CSS is
	// no longer live and BaseSnapshot MUST be restored before entering StageSelect or Match.
	inline constexpr bool NeedsPracticeExitToCss(bool inPracticeQueue, bool awaitingPracticeLaunch) noexcept
	{
		return inPracticeQueue || awaitingPracticeLaunch;
	}

	// PracticeScene START/+ search-cancel detector:
	// Waits for initial START release from CSS, then requires a deliberate continuous Hold START
	// (>= 36 frames = 0.60s at 60fps) to leave the Online Training waiting room so accidental
	// brief START taps never cancel matchmaking.
	inline constexpr int kPracticeCancelHoldThresholdFrames = 36;
	inline constexpr int kPracticeCancelTapMinFrames = kPracticeCancelHoldThresholdFrames;

	// PracticeScene Hold-START rising click audio cadence:
	// Plays 5 crisp ascending native resident Smash 4 system clicks (snd_se_system_Counter = 0x25
	// from snd_se_joucyu.nus3bank, always loaded inside PracticeScene) at hold frames 1, 8, 15, 22, 29
	// pitched up +150 cents per step via native SoundHandle::SetPitch (0x033F0810), followed by
	// native snd_se_system_cancel (0x02) on completion at frame 36.
	inline constexpr uint32_t kPracticeCancelTickSeCode = 0x25u;
	inline constexpr int kPracticeCancelTickIntervalFrames = 7;
	inline constexpr int32_t kPracticeCancelTickPitchStepCents = 150;

	struct PracticeCancelHoldSfxCue
	{
		bool shouldPlay = false;
		uint32_t seCode = 0u;
		int32_t pitchCents = 0;
	};

	inline constexpr PracticeCancelHoldSfxCue EvaluatePracticeCancelHoldSfx(
		int prevHoldFrames,
		int newHoldFrames,
		bool cancelledNow) noexcept
	{
		if (cancelledNow)
			return PracticeCancelHoldSfxCue{ true, 0x02u, 0 };
		if (newHoldFrames <= prevHoldFrames || newHoldFrames <= 0 ||
		    newHoldFrames >= kPracticeCancelHoldThresholdFrames)
			return PracticeCancelHoldSfxCue{};
		const int idx = newHoldFrames - 1;
		if ((idx % kPracticeCancelTickIntervalFrames) != 0)
			return PracticeCancelHoldSfxCue{};
		const int step = idx / kPracticeCancelTickIntervalFrames;
		return PracticeCancelHoldSfxCue{
			true,
			kPracticeCancelTickSeCode,
			static_cast<int32_t>(step * kPracticeCancelTickPitchStepCents),
		};
	}

	inline constexpr uint64_t PackPracticeHoldSfx(uint32_t seCode, int32_t pitchCents) noexcept
	{
		return (1ULL << 63u) |
		       (static_cast<uint64_t>(seCode & 0x7FFFFFFFu) << 32u) |
		       static_cast<uint64_t>(static_cast<uint32_t>(pitchCents));
	}

	inline constexpr bool UnpackPracticeHoldSfx(uint64_t packed, uint32_t& outSeCode, int32_t& outPitchCents) noexcept
	{
		if ((packed & (1ULL << 63u)) == 0u)
			return false;
		outSeCode = static_cast<uint32_t>((packed >> 32u) & 0x7FFFFFFFu);
		outPitchCents = static_cast<int32_t>(static_cast<uint32_t>(packed & 0xFFFFFFFFu));
		return true;
	}

	// Waiting Room (PracticeScene on OnlineTraining_f) user configuration & lifecycle helpers.
	// Supports:
	//   - Mode: "solo" (default, v0.3.30 parity), "cpu1"/"cpu3"/"cpu5"/"cpu7"/"cpu9" (or "cpu"/"cpu:N"), "off".
	//   - Public Room Lobby solo-waiting: opt-in entry when alone (occupiedCount == 1) in a Public Room,
	//     exiting back to Room CSS immediately on peer join, room start/close, or Hold START (36f)
	//     without canceling matchmaking or closing peer transports (preserveTransport discipline).
	enum class WaitingRoomMode : uint8_t
	{
		Off = 0,
		Solo = 1,
		Cpu = 2,
	};

	struct WaitingRoomConfig
	{
		WaitingRoomMode mode = WaitingRoomMode::Solo;
		bool allowPublicLobby = true;
		uint8_t cpuLevel = 3u;

		constexpr bool IsEnabled() const noexcept { return mode != WaitingRoomMode::Off; }
		constexpr bool SpawnCpu() const noexcept { return mode == WaitingRoomMode::Cpu; }
	};

	inline constexpr uint8_t ClampWaitingRoomCpuLevel(int rawLevel) noexcept
	{
		if (rawLevel < 1)
			return 1u;
		if (rawLevel > 9)
			return 9u;
		return static_cast<uint8_t>(rawLevel);
	}

	inline WaitingRoomConfig ParseWaitingRoomConfigStrings(
		std::string_view rawMode,
		std::string_view rawPublicLobby) noexcept
	{
		WaitingRoomConfig cfg{};
		auto trimAscii = [](std::string_view s) noexcept -> std::string_view {
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
				s.remove_prefix(1u);
			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
				s.remove_suffix(1u);
			return s;
		};
		auto eqLower = [](std::string_view a, std::string_view b) noexcept -> bool {
			if (a.size() != b.size())
				return false;
			for (size_t i = 0; i < a.size(); ++i)
			{
				char c = a[i];
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
				if (c != b[i])
					return false;
			}
			return true;
		};
		auto startsWithLower = [](std::string_view s, std::string_view prefix) noexcept -> bool {
			if (s.size() < prefix.size())
				return false;
			for (size_t i = 0; i < prefix.size(); ++i)
			{
				char c = s[i];
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
				if (c != prefix[i])
					return false;
			}
			return true;
		};

		const std::string_view m = trimAscii(rawMode);
		if (!m.empty())
		{
			if (eqLower(m, "off") || eqLower(m, "0") || eqLower(m, "false") || eqLower(m, "none") || eqLower(m, "disabled"))
			{
				cfg.mode = WaitingRoomMode::Off;
			}
			else if (eqLower(m, "solo") || eqLower(m, "on") || eqLower(m, "1") || eqLower(m, "true") || eqLower(m, "enabled"))
			{
				cfg.mode = WaitingRoomMode::Solo;
			}
			else if (eqLower(m, "cpu"))
			{
				cfg.mode = WaitingRoomMode::Cpu;
				cfg.cpuLevel = 3u;
			}
			else if (startsWithLower(m, "cpu"))
			{
				std::string_view tail = m.substr(3u);
				if (!tail.empty() && (tail.front() == ':' || tail.front() == '_' || tail.front() == '-'))
					tail.remove_prefix(1u);
				if (tail.size() == 1u && tail[0] >= '1' && tail[0] <= '9')
				{
					cfg.mode = WaitingRoomMode::Cpu;
					cfg.cpuLevel = static_cast<uint8_t>(tail[0] - '0');
				}
			}
		}

		const std::string_view p = trimAscii(rawPublicLobby);
		if (!p.empty())
		{
			if (eqLower(p, "0") || eqLower(p, "false") || eqLower(p, "off") || eqLower(p, "no") || eqLower(p, "disabled"))
				cfg.allowPublicLobby = false;
			else if (eqLower(p, "1") || eqLower(p, "true") || eqLower(p, "on") || eqLower(p, "yes") || eqLower(p, "enabled"))
				cfg.allowPublicLobby = true;
		}

		return cfg;
	}

	inline WaitingRoomConfig GetLocalWaitingRoomConfigFromEnv() noexcept
	{
		const char* modeEnv = std::getenv("FORGLORY_WAITING_ROOM_MODE");
		const char* pubEnv = std::getenv("FORGLORY_WAITING_ROOM_PUBLIC_LOBBY");
		return ParseWaitingRoomConfigStrings(
			modeEnv ? std::string_view(modeEnv) : std::string_view{},
			pubEnv ? std::string_view(pubEnv) : std::string_view{});
	}

	// Picks the Waiting Room CPU opponent fighter/costume:
	// Mirrors standard fighters (matching Smash 4 Wii U For Glory Waiting Room) with a distinct
	// adjacent alt costume; for Mii Fighters (IDs 1..3) falls back cleanly to Mario (ID 4, alt 0)
	// so CPU spawn never collides with P1's custom Mii SaveData/GuestMiiManager slot bindings.
	inline constexpr void ResolveWaitingRoomCpuPick(
		uint8_t localFighterId,
		uint8_t localCostumeId,
		uint8_t localCostumeCount,
		uint8_t& outCpuFighterId,
		uint8_t& outCpuCostumeId) noexcept
	{
		const bool isMiiOrInvalid =
			(localFighterId == 0u) ||
			(localFighterId >= 1u && localFighterId <= 3u) ||
			(localFighterId == 200u) ||
			(localFighterId == 0xFFu);
		if (isMiiOrInvalid)
		{
			outCpuFighterId = 4u; // Mario
			outCpuCostumeId = 0u;
			return;
		}
		outCpuFighterId = localFighterId;
		const uint8_t count = (localCostumeCount >= 2u) ? localCostumeCount : 8u;
		outCpuCostumeId = static_cast<uint8_t>((static_cast<uint32_t>(localCostumeId) + 1u) % static_cast<uint32_t>(count));
	}

	inline constexpr bool EvaluateQueueWaitingRoomEligibility(
		const WaitingRoomConfig& cfg,
		bool deferred,
		bool allowPracticeQueue,
		bool inRoomNow,
		bool alreadyInPractice,
		BrawlOnlineCore::SearchMode mode,
		bool hasBaseSnapshot,
		bool hasAllCapabilities) noexcept
	{
		return cfg.IsEnabled() &&
		       !deferred &&
		       allowPracticeQueue &&
		       !inRoomNow &&
		       !alreadyInPractice &&
		       (mode == BrawlOnlineCore::SearchMode::Unranked || mode == BrawlOnlineCore::SearchMode::Ranked) &&
		       hasBaseSnapshot &&
		       hasAllCapabilities;
	}

	inline constexpr bool EvaluatePublicRoomWaitingRoomEligibility(
		const WaitingRoomConfig& cfg,
		bool inRoomSession,
		bool roomConfirmedInRoom,
		bool roomIsPublic,
		uint8_t roomStatus,
		uint8_t occupiedCount,
		bool localSittingOut,
		bool localWatching,
		State curState,
		bool charPickActive,
		bool inStageStrike,
		bool inNativeRules,
		bool pendingLaunch,
		bool hasHandover,
		bool hasBaseSnapshot,
		bool hasAllCapabilities,
		bool alreadyInOrStagingPractice) noexcept
	{
		return cfg.IsEnabled() &&
		       cfg.allowPublicLobby &&
		       inRoomSession &&
		       roomConfirmedInRoom &&
		       roomIsPublic &&
		       (roomStatus == 0u) &&
		       (occupiedCount == 1u) &&
		       !localSittingOut &&
		       !localWatching &&
		       (curState == State::LocalCssIdle) &&
		       !charPickActive &&
		       !inStageStrike &&
		       !inNativeRules &&
		       !pendingLaunch &&
		       !hasHandover &&
		       hasBaseSnapshot &&
		       hasAllCapabilities &&
		       !alreadyInOrStagingPractice;
	}

	inline constexpr bool ShouldExitPublicRoomWaitingRoom(
		bool inRoomWaiting,
		bool roomConfirmedInRoom,
		bool roomIsPublic,
		uint8_t roomStatus,
		uint8_t occupiedCount,
		bool hasHandover,
		bool pendingLaunch) noexcept
	{
		if (!inRoomWaiting)
			return false;
		return !roomConfirmedInRoom ||
		       !roomIsPublic ||
		       (roomStatus != 0u) ||
		       (occupiedCount >= 2u) ||
		       (occupiedCount == 0u) ||
		       hasHandover ||
		       pendingLaunch;
	}

	inline constexpr bool IsPracticeSceneAllowedForState(
		State curState,
		bool inRoomSessionMode,
		bool isRoomWaiting) noexcept
	{
		if (isRoomWaiting)
			return inRoomSessionMode && (curState == State::LocalCssIdle);
		return !inRoomSessionMode && (curState == State::Searching);
	}

	// #327 (dc-024) transport safety: never destroy a newly formed peer/pre-match relay or
	// active Room transport when leaving Waiting Room for a match, ping check, S4CP/S4SS,
	// peer join, or returning to Room CSS. Only tear down transport on unpaired queue cancel/abort.
	inline constexpr bool ShouldPreserveTransportOnPracticeExit(
		bool isRoomWaiting,
		bool isMatchFoundOrPreMatch,
		bool isMismatchOrAbort) noexcept
	{
		if (isMismatchOrAbort)
			return false;
		return isRoomWaiting || isMatchFoundOrPreMatch;
	}

	// When returning from PracticeScene via BaseSnapshot restore, verify that the restored
	// CSS matches the active session mode (Room 4-panel vs 1v1). If the user visited 1v1 CSS
	// before creating a Public Room, BaseSnapshot holds a 1v1 CSS and must be rebuilt as Room CSS.
	inline constexpr bool ShouldRebuildCssAfterPracticeBaseRestore(
		bool inRoomSessionMode,
		bool baseSnapshotCssBuiltForRoom) noexcept
	{
		return inRoomSessionMode != baseSnapshotCssBuiltForRoom;
	}

	// Resolve the authoritative local CSS slot (0..3, or -1 if awaiting/benched) when
	// restoring BaseSnapshot back to CSS after RoomWatch or Waiting Room exit.
	// - 1v1 modes always target Slot 0 (preserving RSO-INV-5).
	// - Room modes use the live RoomSnapshot localSlot (0..3) when inRoom, falling back
	//   to lastRoomLocalSlot (0..3) only when RoomSnapshot has not populated yet, or -1
	//   for benched slots (>= 4) / unassigned guests. Never hardcode Slot 0 in Rooms!
	inline constexpr int ResolveRoomWatchExitRestoreSlot(
		bool inRoomSessionMode,
		bool roomInRoom,
		int roomLocalSlot,
		int lastRoomLocalSlot) noexcept
	{
		if (!inRoomSessionMode)
			return 0;
		if (roomInRoom)
			return (roomLocalSlot >= 0 && roomLocalSlot < 4) ? roomLocalSlot : -1;
		return (lastRoomLocalSlot >= 0 && lastRoomLocalSlot < 4) ? lastRoomLocalSlot : -1;
	}

	struct RoomWatchExitPostRestorePlan
	{
		bool disengageRollbackAfterRestore = false;
		bool stopMatchDriveKeepAwake = false;
		bool needCssModeRebuild = false;
		bool onCssLiveAfterRestore = false;
		bool markCssEntryLive = false;
		bool restoreNameTagNow = false;
		bool armCssSceneReplace = false;
		bool resetRoomSlotTransitionOnRestore = false;
	};

	// Pure decision helper for RoomWatch -> Room CSS exit after the optional BaseSnapshot
	// restore step completes. Rollback::RestoreBaseSnapshot() unconditionally sets
	// g_active = true + SetSingleThreadSchedulerBypass, so gameplay rollback MUST be
	// disengaged AFTER RestoreBaseSnapshotPreservingSaveData() (and on any failed/skipped
	// restore path when leaving gameplay or when rollback is active) so menus never run
	// uncapped at 2-4x speed. Likewise, if BaseSnapshot was captured in a different CSS
	// mode (e.g. 2-panel Direct/Ranked 1v1 before joining a 3P-8P Room), arm a clean
	// Room 4-panel CSS rebuild instead of staying live on a stale 2-panel CSS. In Room
	// mode, BaseSnapshot restore rewinds guest padSlots/cursors/coins, so BOTH rebuild and
	// non-rebuild paths reset g_lastRoomLocalSlot = -1 to re-enter full Room slot binding.
	inline constexpr RoomWatchExitPostRestorePlan ResolveRoomWatchExitPostRestorePlan(
		bool hadLeftCss,
		bool restoreAttempted,
		bool restoreSucceeded,
		bool rollbackActiveNow,
		bool inRoomSessionMode,
		bool baseSnapshotCssBuiltForRoom) noexcept
	{
		RoomWatchExitPostRestorePlan plan{};
		plan.disengageRollbackAfterRestore =
			hadLeftCss || restoreAttempted || restoreSucceeded || rollbackActiveNow;
		plan.stopMatchDriveKeepAwake = hadLeftCss || rollbackActiveNow;
		if (restoreSucceeded)
		{
			plan.needCssModeRebuild = ShouldRebuildCssAfterPracticeBaseRestore(
				inRoomSessionMode, baseSnapshotCssBuiltForRoom);
			plan.onCssLiveAfterRestore = !plan.needCssModeRebuild;
			plan.markCssEntryLive = !plan.needCssModeRebuild;
			plan.restoreNameTagNow = !plan.needCssModeRebuild;
			plan.armCssSceneReplace = plan.needCssModeRebuild;
			plan.resetRoomSlotTransitionOnRestore = plan.needCssModeRebuild || inRoomSessionMode;
		}
		else if (hadLeftCss)
		{
			plan.armCssSceneReplace = true;
		}
		return plan;
	}

	// Determine whether RoomLeave() should arm an async BaseSnapshot restore back to CSS.
	// Only arm when the game has actually left CSS into PracticeScene (or popped CSS awaiting
	// PracticeScene launch), AND the caller is NOT already exiting to menus or synchronously
	// replacing scenes via Launcher IPC.
	inline constexpr bool ShouldRoomLeaveArmPracticeExitToCss(
		bool inPracticeQueue,
		bool awaitingPracticeLaunch,
		bool restoreCssIfInPractice) noexcept
	{
		return restoreCssIfInPractice && NeedsPracticeExitToCss(inPracticeQueue, awaitingPracticeLaunch);
	}

	struct WaitingRoomPillCopy
	{
		bool isRoomPill = false;
		std::string modeLabel;
		std::string statusLine;
		const char* cancelTail = " to cancel";
		bool hasRoomCodeSegment = false;
		bool isInviteOnly = false;
		bool roomCodeHidden = false;
		bool canCopyRoomCode = false;
		std::string roomCodeSegment; // e.g. "CODE KFQB7X", "CODE ******", or "INVITE ONLY"
		std::string sanitizedRoomCode;
	};

	inline WaitingRoomPillCopy ResolveWaitingRoomPillCopy(
		bool inRoomMode,
		std::string_view rawModeLabel,
		std::string_view rawStatusLine,
		std::string_view rawRoomCode = {},
		uint8_t roomVisibility = 0u,
		bool inviteOnly = false,
		bool hideRoomCode = false)
	{
		WaitingRoomPillCopy out{};
		if (inRoomMode)
		{
			out.isRoomPill = true;
			const auto visEnum = static_cast<RoomCodeVisibility>(
				(roomVisibility <= static_cast<uint8_t>(RoomCodeVisibility::Private)) ? roomVisibility : 0u);
			out.isInviteOnly = inviteOnly || (visEnum == RoomCodeVisibility::Invite);
			out.modeLabel = WaitingRoomModeLabelForVisibility(visEnum, out.isInviteOnly);
			out.statusLine = "Waiting for player";
			out.cancelTail = " for room";
			if (out.isInviteOnly)
			{
				out.hasRoomCodeSegment = true;
				out.roomCodeSegment = "INVITE ONLY";
				out.canCopyRoomCode = false;
				out.roomCodeHidden = false;
			}
			else if (!rawRoomCode.empty())
			{
				const std::string clean = SanitizeRoomCodeForCopy(rawRoomCode);
				if (!clean.empty())
				{
					out.hasRoomCodeSegment = true;
					out.canCopyRoomCode = true;
					out.roomCodeHidden = hideRoomCode;
					out.sanitizedRoomCode = clean;
					out.roomCodeSegment = std::string("CODE ") +
						(hideRoomCode ? std::string(clean.size(), '*') : clean);
				}
			}
			return out;
		}
		out.isRoomPill = false;
		out.modeLabel = rawModeLabel.empty() ? std::string("ONLINE") : std::string(rawModeLabel);
		out.statusLine = rawStatusLine.empty() ? std::string("Searching for opponent") : std::string(rawStatusLine);
		out.cancelTail = " to cancel";
		return out;
	}

	// Pure single-source-of-truth vertical band for the Waiting Room / Practice Queue top banner
	// (`RenderPracticeQueuePill`), matching ViewportCtx (`smallSz = clamp(gh * 0.0210, 12, 46)`,
	// `sz = smallSz * 0.90`, `bSz = sz * 0.94`, `badgeH = ceil(bSz * 1.32)`,
	// `pillH = round(badgeH + 22 * sc)`, `py0 = round(gy + 0.032 * gh)`).
	struct WaitingRoomBannerVerticalBand
	{
		bool active = false;
		float topY = 0.0f;
		float height = 0.0f;
		float bottomY = 0.0f;
	};

	inline WaitingRoomBannerVerticalBand ComputeWaitingRoomBannerVerticalBand(
		bool inPracticeQueue,
		float gy,
		float gh,
		float sc,
		float smallSz = 0.0f) noexcept
	{
		WaitingRoomBannerVerticalBand out{};
		if (!inPracticeQueue || gh <= 0.0f)
			return out;
		const float effSc = (sc > 0.0f) ? sc : std::clamp(gh / 720.0f, 0.55f, 3.0f);
		const float effSmallSz = (smallSz > 0.0f) ? smallSz : std::clamp(gh * 0.0210f, 12.0f, 46.0f);
		const float sz = effSmallSz * 0.90f;
		const float bSz = sz * 0.94f;
		const float badgeH = std::ceil(bSz * 1.32f);
		const float pillH = std::round(badgeH + 22.0f * effSc);
		const float py0 = std::round(gy + 0.032f * gh);
		out.active = true;
		out.topY = py0;
		out.height = pillH;
		out.bottomY = py0 + pillH;
		return out;
	}

	// Pure vertical placement and compact sizing for top-center / CSS transient toasts
	// (`RenderRoomRulesToast`). Whenever the Waiting Room / Practice Queue top banner is active,
	// stacks compactly (~0.85x tighter pill) strictly below the banner (`bannerBottom + 8 * sc`)
	// so no transient toast ever collides with or renders behind the top banner.
	struct TransientToastLayout
	{
		bool compactBelowWaitingBanner = false;
		float fontSize = 0.0f;
		float padX = 0.0f;
		float dotRadius = 0.0f;
		float topY = 0.0f;
		float height = 0.0f;
		float bottomY = 0.0f;
		float maxWidth = 0.0f;
		float bannerBottomY = 0.0f;
		float minBannerGap = 0.0f;
	};

	inline TransientToastLayout ComputeTransientToastLayout(
		bool onOnlineCss,
		bool inPracticeQueue,
		float gy,
		float gw,
		float gh,
		float sc,
		float smallSz = 0.0f) noexcept
	{
		TransientToastLayout out{};
		const float effSc = (sc > 0.0f) ? sc : std::clamp(gh / 720.0f, 0.55f, 3.0f);
		const float effSmallSz = (smallSz > 0.0f) ? smallSz : std::clamp(gh * 0.0210f, 12.0f, 46.0f);
		const float baseFontSz = effSmallSz * 0.92f;

		if (inPracticeQueue)
		{
			const auto banner = ComputeWaitingRoomBannerVerticalBand(true, gy, gh, effSc, effSmallSz);
			const float gap = std::round(8.0f * effSc);
			out.compactBelowWaitingBanner = true;
			out.fontSize = std::max(11.0f, baseFontSz * 0.85f);
			out.padX = std::round(13.0f * effSc);
			out.dotRadius = std::max(2.0f, 2.5f * effSc);
			out.height = std::round(out.fontSize + 10.0f * effSc);
			out.maxWidth = gw * 0.48f;
			out.bannerBottomY = banner.bottomY;
			out.minBannerGap = gap;
			out.topY = std::round(banner.bottomY + gap);
			out.bottomY = out.topY + out.height;
			return out;
		}

		out.compactBelowWaitingBanner = false;
		out.fontSize = baseFontSz;
		out.padX = 16.0f * effSc;
		out.dotRadius = 3.0f * effSc;
		out.height = std::round(out.fontSize + 14.0f * effSc);
		out.maxWidth = gw * 0.56f;
		out.topY = onOnlineCss ? std::round(gy + 0.805f * gh) : std::round(gy + 0.032f * gh);
		out.bottomY = out.topY + out.height;
		return out;
	}

	// Pure copy-feedback plan for Room Code copy triggers across Waiting Room, CSS, Room Rules,
	// and Ctrl+C. Suppresses the redundant transient toast whenever an inline green "[Copied!]"
	// button is already visible on screen.
	struct RoomCodeCopyFeedbackPlan
	{
		bool shouldCopyClipboard = false;
		bool activateInlineCopiedFlash = false;
		bool emitToast = false;
		std::string toastText;
	};

	inline constexpr bool IsInlineRoomCodeCopyButtonVisible(
		RoomCodeSurface surface,
		bool dispVisible,
		bool dispIsInviteOnly,
		bool dispCanCopy,
		bool modalOrChatOpen,
		bool quickChatOpen,
		CssChromePlacementMode cssChromeMode,
		bool hasCssHeaderLine1) noexcept
	{
		if (!dispVisible || dispIsInviteOnly || !dispCanCopy)
			return false;
		switch (surface)
		{
		case RoomCodeSurface::WaitingRoom:
			return true;
		case RoomCodeSurface::RoomRules:
			return !quickChatOpen;
		case RoomCodeSurface::CssHeader:
			if (cssChromeMode == CssChromePlacementMode::NativeBtn08)
				return !modalOrChatOpen;
			if (cssChromeMode == CssChromePlacementMode::TopRightSafeZone)
				return hasCssHeaderLine1;
			return true;
		default:
			return false;
		}
	}

	inline RoomCodeCopyFeedbackPlan ResolveRoomCodeCopyFeedback(
		const RoomCodeDisplayState& disp,
		bool inlineCopiedButtonVisible)
	{
		RoomCodeCopyFeedbackPlan out{};
		if (disp.isInviteOnly)
		{
			out.emitToast = !disp.copyToastText.empty();
			out.toastText = disp.copyToastText;
			return out;
		}
		if (!disp.canCopy || disp.sanitizedCode.empty())
		{
			return out;
		}
		out.shouldCopyClipboard = true;
		out.activateInlineCopiedFlash = true;
		if (!inlineCopiedButtonVisible && !disp.copyToastText.empty())
		{
			out.emitToast = true;
			out.toastText = disp.copyToastText;
		}
		return out;
	}

	// Computes the next g_inMeleeScene state across SceneManager::replaceScene,
	// replaceSceneIfNamed (0x033B9DD4), pushScene (0x033BA034), and resetAndReplaceScene (0x033BA394).
	// - Entering offline MeleeScene / TrainingScene / MeleeTrainingScene sets true immediately so
	//   Training gameplay (0x02C8FDD8 replaceIfNamed("MeleeScene") + 0x02C8FE14 pushScene("SystemIngameCallScene"))
	//   is never mistaken for an idle menu/CSS before BattleScene::OnSimStart (#346).
	// - Pushing SystemIngameCallScene preserves the current g_inMeleeScene flag.
	// - Online State::LaunchingMatch defers setting true until HookOnSimStart so launch curtains stay intact.
	inline constexpr bool ResolveInMeleeSceneOnSceneChange(
		std::string_view targetScene,
		bool currentInMeleeScene,
		State curState,
		bool inPracticeQueue) noexcept
	{
		if (inPracticeQueue)
			return false;
		if (targetScene == "SystemIngameCallScene")
			return currentInMeleeScene;
		if (targetScene == "MeleeScene" ||
		    targetScene == "TrainingScene" ||
		    targetScene == "MeleeTrainingScene")
		{
			if (curState == State::LaunchingMatch)
				return currentInMeleeScene;
			return true;
		}
		if (curState == State::InMatchRollback)
			return currentInMeleeScene;
		return false;
	}

	// Input router guard: block CSS/menu routing while returning from a match, pending match exit,
	// or inside a real MeleeScene outside active rollback - NEVER block PracticeScene waiting room!
	inline constexpr bool ShouldBlockCanonicalInputForMeleeScene(
		MatchLifecyclePhase phase,
		bool inMeleeScene,
		bool inPracticeQueue) noexcept
	{
		if (inPracticeQueue)
			return false;
		return phase == MatchLifecyclePhase::ReturningToCss ||
		       phase == MatchLifecyclePhase::MatchEndedPendingExit ||
		       (inMeleeScene && phase != MatchLifecyclePhase::InMatchActive);
	}

	// Launcher IPC CSS readiness guard: a finalized/exiting CSS (HookCssFinalize cleared g_onCssLive
	// or set g_cssExitingToMenu while g_currentScene still reads CharacterSelectNormalScene) MUST NOT
	// be treated as settled for an in-place (rebuild=0) launcher queue handoff.
	inline constexpr uint32_t kInPlaceLauncherHandoffGuardFrames = 180u;

	inline bool IsCssSettledForLauncherHandoff(
		std::string_view curScene,
		bool onCssLiveFlag,
		bool cssExitingToMenu,
		uint32_t liveCssFrames) noexcept
	{
		return curScene == "CharacterSelectNormalScene" &&
		       onCssLiveFlag &&
		       !cssExitingToMenu &&
		       liveCssFrames >= 25u;
	}

	// Pure readiness gate for consuming a launcher room/queue transition IPC (#346).
	enum class LauncherRoomIpcAction : uint8_t
	{
		None = 0,
		EnterRoomCss = 1,
		RejectAlreadyFailed = 2
	};

	// Never enter a ghost Room CSS for a deferred launcher create_room/join_room IPC whose
	// backend room request already failed with a terminal server error (e.g. room_not_found
	// while the player was in an offline match or transition) (#586).
	inline constexpr LauncherRoomIpcAction EvaluatePendingLauncherRoomIpc(
		bool hasPendingRoomIpc,
		bool mockRoomActive,
		bool roomError,
		bool roomInRoom,
		bool roomJoining) noexcept
	{
		if (!hasPendingRoomIpc)
			return LauncherRoomIpcAction::None;
		if (!mockRoomActive && roomError && !roomInRoom && !roomJoining)
			return LauncherRoomIpcAction::RejectAlreadyFailed;
		return LauncherRoomIpcAction::EnterRoomCss;
	}

	enum class GhostRoomRejectAction : uint8_t
	{
		ClearOnly = 0,
		CancelPendingCssEntry = 1,
		ExitToOnlineMenu = 2
	};

	// Route server room rejection cleanly based on where the scene transition actually is:
	// - Mid-load inside MeleeLocalSequenceScene -> arm MenuSequenceScene exit (which waits for
	//   MeleeLocalSequenceScene + SceneManager + BattleResourceManager quiescence before exit).
	// - Unconsumed pending MeleeLocalSequenceScene / MenuSequence -> CSS while NOT yet on CSS ->
	//   cancel the pending transition in place with zero scene swap.
	// - Live on CSS (including cold-boot State::Booting Online CSS) -> exit cleanly to Online Menu.
	// - Already on Online Menu / offline scene with no pending CSS entry -> clear room flags only.
	inline GhostRoomRejectAction ResolveGhostRoomRejectAction(
		std::string_view curScene,
		bool onCss,
		bool onlineCssSession,
		uint32_t pendingReplaceSceneNameVa,
		bool pendingMenuSeqToCss) noexcept
	{
		if (curScene == "MeleeLocalSequenceScene")
			return GhostRoomRejectAction::ExitToOnlineMenu;
		const bool onOnlineCss = onCss || (onlineCssSession && curScene == "CharacterSelectNormalScene");
		if (pendingReplaceSceneNameVa == kVaMeleeLocalSeqSceneNameConst || pendingMenuSeqToCss)
		{
			return onOnlineCss
				? GhostRoomRejectAction::ExitToOnlineMenu
				: GhostRoomRejectAction::CancelPendingCssEntry;
		}
		if (onOnlineCss)
			return GhostRoomRejectAction::ExitToOnlineMenu;
		return GhostRoomRejectAction::ClearOnly;
	}

	// Permits MenuButtonSequenceScene, settled Online CSS, and an explicit allowlist of
	// verified menu-heap-only offline CSS / Stage Select / Options / offline Rules scenes,
	// while strictly excluding boot/title scenes, in-flight sequence/controller transitions,
	// active gameplay, SystemIngameCallScene-backed Controls, 3D/StageMake/3DS/Wi-Fi CSS,
	// Online Stage Striking, and native Online Room Rules.
	inline bool IsSceneReadyForLauncherTransition(
		std::string_view curScene,
		bool hasSceneMgr,
		bool isForGloryMode,
		bool onlineCssSession,
		bool onCssLiveFlag,
		bool cssExitingToMenu,
		uint32_t liveCssFrames,
		bool cssSceneObjValid,
		bool cssEntryTransitionGuarded,
		bool pendingMenuSeqToCss,
		bool pendingMenuViewExit,
		bool inMeleeScene,
		bool inPracticeQueue,
		bool inOnlineStageStrike,
		bool inNativeRuleFlow,
		bool sssSceneLive = true) noexcept
	{
		if (!hasSceneMgr || cssEntryTransitionGuarded || inMeleeScene || inPracticeQueue || curScene.empty())
			return false;

		if (curScene == "MeleeScene" ||
		    curScene == "PracticeScene" ||
		    curScene == "TestPracticeScene" ||
		    curScene == "SystemIngameCallScene" ||
		    curScene == "TrainingScene" ||
		    curScene == "MeleeTrainingScene" ||
		    curScene == "SingleKumiteReplayScene" ||
		    curScene == "OptionViewButtonScene" ||
		    curScene == "OptionViewButtonTryScene" ||
		    curScene == "OptionViewWifiScene")
			return false;

		if (curScene == "MeleeLocalSequenceScene" ||
		    curScene == "MenuSequenceScene" ||
		    curScene == "SingleTrainingSeqCtrlScene" ||
		    curScene == "OptionSequenceScene" ||
		    curScene == "SystemBootSequenceScene" ||
		    curScene == "BootSequenceScene" ||
		    curScene == "TitleSequenceScene" ||
		    curScene.starts_with("Boot") ||
		    curScene.starts_with("Title") ||
		    curScene.ends_with("SeqCtrlScene"))
			return false;

		if (curScene == "MenuButtonSequenceScene")
			return !pendingMenuSeqToCss && !pendingMenuViewExit;

		if (curScene == "CharacterSelectNormalScene")
		{
			if (onlineCssSession)
				return IsCssSettledForLauncherHandoff(curScene, onCssLiveFlag, cssExitingToMenu, liveCssFrames);
			if (!isForGloryMode)
				return !cssExitingToMenu && liveCssFrames >= 25u;
			return !cssExitingToMenu && !inNativeRuleFlow && cssSceneObjValid;
		}

		// Explicit allowlist of verified menu-heap-only offline CharacterSelect scenes
		// (rejects StageMake, Customize, 3ds, Record, and all retail Wi-Fi CSS scenes).
		if (curScene == "CharacterSelectTrainingScene" ||
		    curScene == "CharacterSelectMelee8Scene" ||
		    curScene == "CharacterSelect8PlayerScene" ||
		    curScene == "CharacterSelectSpecialScene" ||
		    curScene == "CharacterSelectSimpleScene" ||
		    curScene == "CharacterSelectSimpleMultiScene" ||
		    curScene == "CharacterSelectAllstarScene" ||
		    curScene == "CharacterSelectAllstarMultiScene" ||
		    curScene == "CharacterSelectEventScene" ||
		    curScene == "CharacterSelectEventMultiScene" ||
		    curScene == "CharacterSelectBombScene" ||
		    curScene == "CharacterSelectBombMultiScene" ||
		    curScene == "CharacterSelectHomerunContestScene" ||
		    curScene == "CharacterSelectHomerunContestMultiCombiScene" ||
		    curScene == "CharacterSelectHomerunContestMultiVsScene" ||
		    curScene == "CharacterSelectKumiteScene" ||
		    curScene == "CharacterSelectKumiteMultiScene" ||
		    curScene == "CharacterSelectOrderMasterScene" ||
		    curScene == "CharacterSelectOrderCrazyScene" ||
		    curScene == "CharacterSelectFigureRushScene")
			return true;

		if (curScene == "StageSelectScene")
			return !inOnlineStageStrike && sssSceneLive;

		// Explicit allowlist of verified menu-heap-only Options scenes
		// (OptionViewButtonScene & OptionViewButtonTryScene run under SystemIngameCallScene 3D heap).
		if (curScene == "OptionViewNameScene" ||
		    curScene == "OptionViewProfileScene" ||
		    curScene == "OptionViewMyMusicScene" ||
		    curScene == "OptionSoundScene")
			return true;

		if (curScene == "RuleViewRuleScene" ||
		    curScene == "RuleViewRuleSpScene" ||
		    curScene == "RuleViewItemSwitchScene" ||
		    curScene == "RuleViewStageSwitchScene")
			return !inNativeRuleFlow;

		return false;
	}

	// If an in-place (rebuild=0) launcher queue handoff arrived during Go Back (Hold) exit animation
	// before HookCssFinalize fired, and CSS then exits to MenuButtonSequenceScene within the guard
	// window without a fresh user B-hold after the handoff, re-enter Online CSS cleanly instead of
	// dropping the launcher handoff.
	inline constexpr bool ShouldReenterCssAfterInPlaceLauncherHandoffExit(
		bool pendingInPlaceHandoff,
		uint64_t framesSinceHandoff,
		bool userHeldBackAfterHandoff) noexcept
	{
		return pendingInPlaceHandoff &&
		       !userHeldBackAfterHandoff &&
		       framesSinceHandoff <= kInPlaceLauncherHandoffGuardFrames;
	}

	struct InPlaceLauncherHandoffState
	{
		bool pending = false;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		std::string code;
		uint8_t maxPlayers = 2u;
		bool teams = false;
		uint8_t teamId = 0xFFu;
		uint64_t armedFrame = 0u;
		bool userHeldBack = false;
		uint32_t backHoldFrames = 0u;

		void Reset() noexcept
		{
			pending = false;
			userHeldBack = false;
			backHoldFrames = 0u;
		}

		void Arm(BrawlOnlineCore::SearchMode m, const std::string& c,
		         uint8_t maxP, bool tm, uint8_t tid, uint64_t frameNow)
		{
			pending = true;
			mode = m;
			code = c;
			maxPlayers = maxP;
			teams = tm;
			teamId = tid;
			armedFrame = frameNow;
			userHeldBack = false;
			backHoldFrames = 0u;
		}

		void TickCssInput(uint64_t frameNow, bool bHeld) noexcept
		{
			if (!pending)
				return;
			if (frameNow > armedFrame + kInPlaceLauncherHandoffGuardFrames)
			{
				Reset();
				return;
			}
			if (bHeld)
			{
				if (frameNow > armedFrame + 15u && ++backHoldFrames >= 18u)
					userHeldBack = true;
			}
			else
			{
				backHoldFrames = 0u;
			}
		}

		bool ConsumeReenterOnMenuReturn(uint64_t frameNow) noexcept
		{
			if (!pending)
				return false;
			const uint64_t elapsed = (frameNow >= armedFrame) ? (frameNow - armedFrame) : 0u;
			const bool reenter = ShouldReenterCssAfterInPlaceLauncherHandoffExit(pending, elapsed, userHeldBack);
			Reset();
			return reenter;
		}
	};

	// Monotonic Online CSS entry generation lifecycle guard:
	// Prevents a stale MenuButtonSequenceScene update or trailing Go Back (Hold) teardown
	// from firing RestoreOfflineRulesIfSaved() / clearing g_onlineCssSession ~330-393ms after
	// a newer Launcher queue handoff / MenuSequenceScene::executeTransition (mode=35) has
	// already armed or launched a fresh Online CSS entry!
	inline constexpr uint64_t kCssEntryTransitionGuardFrames = 180u;
	inline constexpr uint32_t kCssEntrySettleFrames = 15u;

	struct OnlineCssEntryLifecycle
	{
		uint64_t armedEntryGen = 0u;
		uint64_t liveCssGen = 0u;
		uint64_t finalizedCssGen = 0u;
		uint64_t armedBootFrame = 0u;
		bool menuSeqTransitionInFlight = false;

		void Reset() noexcept
		{
			armedEntryGen = 0u;
			liveCssGen = 0u;
			finalizedCssGen = 0u;
			armedBootFrame = 0u;
			menuSeqTransitionInFlight = false;
		}

		void ArmEntry(uint64_t bootFrameNow) noexcept
		{
			++armedEntryGen;
			armedBootFrame = bootFrameNow;
			menuSeqTransitionInFlight = true;
		}

		void OnMenuSeqExecuteTransitionMode35(uint64_t bootFrameNow) noexcept
		{
			if (armedEntryGen == 0u || liveCssGen >= armedEntryGen || finalizedCssGen >= armedEntryGen)
				++armedEntryGen;
			armedBootFrame = bootFrameNow;
			menuSeqTransitionInFlight = true;
		}

		void OnCssPush(uint64_t bootFrameNow) noexcept
		{
			if (armedEntryGen == 0u || finalizedCssGen >= armedEntryGen)
			{
				++armedEntryGen;
				armedBootFrame = bootFrameNow;
			}
		}

		void OnCssUpdateLive(uint32_t cssUpdateFrame) noexcept
		{
			if (armedEntryGen == 0u)
				armedEntryGen = 1u;
			liveCssGen = armedEntryGen;
			if (cssUpdateFrame >= kCssEntrySettleFrames)
				menuSeqTransitionInFlight = false;
		}

		void OnCssExitCommitted() noexcept
		{
			menuSeqTransitionInFlight = false;
		}

		void OnCssFinalize() noexcept
		{
			if (liveCssGen > finalizedCssGen)
				finalizedCssGen = liveCssGen;
			else if (armedEntryGen > finalizedCssGen && !menuSeqTransitionInFlight)
				finalizedCssGen = armedEntryGen;
		}

		void OnMenuExitCompleted() noexcept
		{
			menuSeqTransitionInFlight = false;
		}
	};

	inline constexpr bool IsOnlineCssEntryTransitionGuarded(
		const OnlineCssEntryLifecycle& lc,
		uint64_t bootFrameNow,
		bool hasPendingReplaceToCss,
		bool pendingMenuSeqToCss,
		bool pendingMenuViewExit) noexcept
	{
		if (hasPendingReplaceToCss || pendingMenuSeqToCss || pendingMenuViewExit)
			return true;
		if (lc.armedEntryGen == 0u)
			return false;
		const bool withinGuardWindow =
			(bootFrameNow >= lc.armedBootFrame) &&
			((bootFrameNow - lc.armedBootFrame) <= kCssEntryTransitionGuardFrames);
		if (!withinGuardWindow)
			return false;
		// Guard while the newest armed entry has not yet reached live HookCssUpdate,
		// OR while a mode=35 handoff is still settling on an unfinalized CSS.
		if (lc.liveCssGen < lc.armedEntryGen)
			return true;
		if (lc.menuSeqTransitionInFlight && lc.finalizedCssGen < lc.armedEntryGen)
			return true;
		return false;
	}

	// Guards MenuButtonSequenceScene::update (0x029AD320 -> 0x029AD5C0) against
	// re-entrantly restarting the native menu exit animation once an exit to CSS
	// is already in flight (g_pendingMenuSeqToCss || g_pendingMenuViewExit).
	inline constexpr bool ShouldStartMenuBtnSeqNativeExitToCss(
		bool pendingReplaceIsMeleeLocalSeq,
		bool hasMenuSeqTransition,
		bool pendingMenuSeqToCss,
		bool pendingMenuViewExit) noexcept
	{
		return pendingReplaceIsMeleeLocalSeq &&
		       hasMenuSeqTransition &&
		       !pendingMenuSeqToCss &&
		       !pendingMenuViewExit;
	}

	inline constexpr bool ShouldMenuBtnSeqMarkMenuScene(
		bool wasOnCss,
		bool onCssLive,
		bool hasCssBaseFinalizeHook,
		const OnlineCssEntryLifecycle& lc,
		uint64_t bootFrameNow,
		bool hasPendingReplace,
		bool pendingMenuSeqToCss,
		bool pendingMenuViewExit) noexcept
	{
		if (!wasOnCss)
			return false;
		if (IsOnlineCssEntryTransitionGuarded(
		        lc, bootFrameNow, hasPendingReplace, pendingMenuSeqToCss, pendingMenuViewExit))
		{
			return false;
		}
		// When HookCssFinalize is installed (USA v304), a live unfinalized CSS must never be
		// overwritten to MenuButtonSequenceScene by a trailing menu update tick.
		if (hasCssBaseFinalizeHook && onCssLive)
			return false;
		return true;
	}

	inline constexpr bool ShouldRunOnlineCssExitOnMenuReturn(
		bool wasOnCss,
		bool onMenuButtonScene,
		bool onCssLive,
		bool hasCssBaseFinalizeHook,
		const OnlineCssEntryLifecycle& lc,
		uint64_t bootFrameNow,
		bool hasPendingReplace,
		bool pendingMenuSeqToCss,
		bool pendingMenuViewExit) noexcept
	{
		if (!wasOnCss || !onMenuButtonScene)
			return false;
		if (hasPendingReplace || pendingMenuSeqToCss || pendingMenuViewExit)
			return false;
		if (IsOnlineCssEntryTransitionGuarded(lc, bootFrameNow, false, false, false))
			return false;
		if (hasCssBaseFinalizeHook && onCssLive &&
		    lc.armedEntryGen > 0u && lc.liveCssGen == lc.armedEntryGen &&
		    lc.finalizedCssGen < lc.armedEntryGen)
		{
			return false;
		}
		return true;
	}

	inline constexpr bool EvaluatePracticeCancelStart(
		bool plusHeld,
		bool& waitStartRelease,
		int& holdFrames) noexcept
	{
		if (waitStartRelease)
		{
			if (!plusHeld)
				waitStartRelease = false;
			holdFrames = 0;
			return false;
		}
		if (plusHeld)
		{
			if (++holdFrames >= kPracticeCancelHoldThresholdFrames)
			{
				holdFrames = 0;
				return true;
			}
			return false;
		}
		holdFrames = 0;
		return false;
	}

	inline constexpr float ComputePracticeCancelHoldProgress(int holdFrames) noexcept
	{
		if (holdFrames <= 0 || kPracticeCancelHoldThresholdFrames <= 0)
			return 0.0f;
		if (holdFrames >= kPracticeCancelHoldThresholdFrames)
			return 1.0f;
		return static_cast<float>(holdFrames) / static_cast<float>(kPracticeCancelHoldThresholdFrames);
	}

	// Allows active secondary KPAD/VPAD channels (e.g. XInput/Pro/SDL on Controller 2..7)
	// to drive Online CSS, Stage Strike, PracticeScene waiting room, and online modals.
	inline constexpr bool ShouldRouteSecondaryPadChannelToOnlineFilter(
		int channel,
		bool inPracticeQueue,
		CodePromptKind prompt) noexcept
	{
		if (channel == 0)
			return true;
		return inPracticeQueue || prompt != CodePromptKind::None;
	}

	enum class PadChannelOnlineRoute : uint8_t
	{
		PassThroughOffline = 0, // Offline local 2P-8P / normal menus: leave unblocked
		RouteToOnlineFilter = 1, // Active channel (or SSS/Practice/Modal arbitration): route into FilterCanonicalMenuInput
		NeutralizeSecondary = 2, // Inactive channel during online lock (CSS/SSS/Modal/Launching): zero inputs
	};

	// Pure routing decision for VPAD (0..1) and KPAD (0..6) channels across offline & online states.
	inline constexpr PadChannelOnlineRoute EvaluatePadChannelOnlineRoute(
		LocalPadSource callSrc,
		int channel,
		const LocalOnlinePadBinding& activeBinding,
		bool onlineCssSession,
		bool inStageStrike,
		bool inPracticeQueue,
		CodePromptKind prompt,
		bool isLaunchingMatch,
		bool hasActiveInputNow,
		bool canSwitchToThisChannel) noexcept
	{
		if (isLaunchingMatch || inStageStrike)
			return PadChannelOnlineRoute::RouteToOnlineFilter;

		const bool isActiveChannel =
			(activeBinding.source == callSrc) &&
			((callSrc == LocalPadSource::Kpad)
				? (channel >= 0 && static_cast<uint32_t>(channel) == activeBinding.kpadChannel)
				: (callSrc == LocalPadSource::Vpad && channel >= 0 && static_cast<uint32_t>(channel) == activeBinding.vpadChannel));

		if (inPracticeQueue || prompt != CodePromptKind::None)
		{
			if (isActiveChannel || (hasActiveInputNow && canSwitchToThisChannel))
				return PadChannelOnlineRoute::RouteToOnlineFilter;
			if (prompt != CodePromptKind::None)
				return PadChannelOnlineRoute::NeutralizeSecondary;
			return PadChannelOnlineRoute::NeutralizeSecondary;
		}

		if (onlineCssSession)
		{
			if (isActiveChannel || (hasActiveInputNow && canSwitchToThisChannel))
				return PadChannelOnlineRoute::RouteToOnlineFilter;
			return PadChannelOnlineRoute::NeutralizeSecondary;
		}

		// Offline menus / Local Smash / Training: route channel 0 or active channel or any active input
		// for non-blocking source tracking, while never neutralizing secondary local players!
		if (isActiveChannel || channel == 0 || hasActiveInputNow)
			return PadChannelOnlineRoute::RouteToOnlineFilter;
		return PadChannelOnlineRoute::PassThroughOffline;
	}

	// Returns true when FilterVpadInput / FilterKpadInput should invoke the isolated offline/Training
	// CSS Mii Specials picker controller router. Must run after FilterCanonicalMenuInput's non-blocking
	// source-tracking pass returns false (because EvaluatePadChannelOnlineRoute routes VPAD 0, KPAD 0,
	// and active KPAD 1..6 through RouteToOnlineFilter on offline scenes), while strictly failing closed
	// on online CSS, stage strike, waiting room practice, match launch, modals, or neutralized pads.
	inline constexpr bool ShouldRunOfflineCssMiiSpecialsInputFilter(
		PadChannelOnlineRoute route,
		bool alreadyHandledByOnlineFilter,
		bool onlineCssSession,
		CodePromptKind prompt,
		bool inStageStrike,
		bool inPractice,
		bool isLaunching,
		bool offlineCssMiiActive) noexcept
	{
		return !alreadyHandledByOnlineFilter &&
		       route != PadChannelOnlineRoute::NeutralizeSecondary &&
		       !onlineCssSession &&
		       prompt == CodePromptKind::None &&
		       !inStageStrike &&
		       !inPractice &&
		       !isLaunching &&
		       offlineCssMiiActive;
	}

	// Muted dark transition curtain opacity during launcher join-room.json CSS boot.
	// Holds opaque (1.0) while booting through rapid menu scenes until CSS settles,
	// then fades smoothly to 0.0 over kFadeMs, with a hard kMaxHoldMs fail-open timeout.
	inline constexpr uint64_t kBootJoinCurtainFadeMs = 220u;
	inline constexpr uint64_t kBootJoinCurtainMaxHoldMs = 12000u;

	inline float ComputeBootJoinCurtainAlpha(
		bool active,
		bool fadingOut,
		uint64_t elapsedArmedMs,
		uint64_t elapsedFadeMs) noexcept
	{
		if (!active)
			return 0.0f;
		if (elapsedArmedMs >= kBootJoinCurtainMaxHoldMs)
			return 0.0f;
		if (!fadingOut)
			return 1.0f;
		if (elapsedFadeMs >= kBootJoinCurtainFadeMs)
			return 0.0f;
		const float t = static_cast<float>(elapsedFadeMs) / static_cast<float>(kBootJoinCurtainFadeMs);
		return std::clamp(1.0f - t, 0.0f, 1.0f);
	}

	// True only during genuine cold-boot progression toward menus/CSS where rapid
	// boot/title/menu-zoom scenes should be masked by the launcher boot-join curtain (#346).
	inline bool IsGenuineBootProgressionSceneForCurtain(std::string_view curScene) noexcept
	{
		if (curScene.empty())
			return true;
		if (curScene == "TitleSequenceScene" ||
		    curScene == "MenuSequenceScene" ||
		    curScene == "MenuButtonSequenceScene" ||
		    curScene == "MeleeLocalSequenceScene" ||
		    curScene == "SystemBootSequenceScene" ||
		    curScene == "BootSequenceScene")
			return true;
		return curScene.starts_with("Boot") || curScene.starts_with("Title");
	}

	// Arms the dark BootJoinCurtain from a pending launcher IPC ONLY during genuine boot
	// progression OR when the current scene is actually ready to consume the IPC, and NEVER
	// re-arms for the same unconsumed IPC sequence after a 12s timeout/clear (#346).
	inline bool ShouldArmBootJoinCurtainForPendingIpc(
		bool isForGloryMode,
		bool pendingLauncherBootIpc,
		bool onOnlineCss,
		bool curtainAlreadyActive,
		bool inMeleeScene,
		bool inPracticeQueue,
		bool canAcceptLauncherIpc,
		bool readyForLauncherTransition,
		std::string_view curScene,
		bool alreadyArmedForThisIpcSeq) noexcept
	{
		if (!isForGloryMode || !pendingLauncherBootIpc || onOnlineCss || curtainAlreadyActive)
			return false;
		if (inMeleeScene || inPracticeQueue || !canAcceptLauncherIpc)
			return false;
		if (alreadyArmedForThisIpcSeq)
			return false;
		if (readyForLauncherTransition)
			return true;
		return IsGenuineBootProgressionSceneForCurtain(curScene);
	}

	inline constexpr bool ShouldClearBootJoinCurtainImmediately(
		bool inMeleeScene,
		bool inPracticeQueue,
		State curState) noexcept
	{
		return inMeleeScene || inPracticeQueue || curState == State::StageStriking;
	}

	// S4SS 64-byte StageStrikePacket::flags bit definitions (version 2 backward-compatible)
	inline constexpr uint8_t kS4ssFlagCursorValid  = 0x01u;
	inline constexpr uint8_t kS4ssFlagHasPick      = 0x02u;
	inline constexpr uint8_t kS4ssFlagDecided      = 0x04u;
	inline constexpr uint8_t kS4ssFlagDecidedAck   = 0x08u;
	inline constexpr uint8_t kS4ssFlagPickOmega    = 0x10u;
	inline constexpr uint8_t kS4ssFlagAnyonePicks  = 0x20u;
	inline constexpr uint8_t kS4ssFlagPageTurns    = 0x40u;
	inline constexpr uint8_t kS4ssFlagPeerLeave    = 0x80u;

	// Verified USA v304 StageSelectScene Lumen cursor bounds (0x03301E2C=1920, 0x03301E34=1080)
	inline constexpr float kSssLumenWidth = 1920.0f;
	inline constexpr float kSssLumenHeight = 1080.0f;
	inline constexpr float kSssCursorFixedScale = 10000.0f;
	inline constexpr uint64_t kSssRemoteCursorTimeoutMs = 1500u;
	inline constexpr float kSssRemoteCursorSnapDist = 0.15f;
	inline constexpr float kSssRemoteCursorLerpAlpha = 1.0f / 3.0f;

	inline int16_t EncodeSssCursorCoord(float px, float maxPx) noexcept
	{
		if (!std::isfinite(px) || !std::isfinite(maxPx) || maxPx <= 0.0f)
			return -1;
		if (px < -64.0f || px > maxPx + 64.0f)
			return -1;
		const float norm = std::clamp(px / maxPx, 0.0f, 1.0f);
		return static_cast<int16_t>(std::lround(norm * kSssCursorFixedScale));
	}

	inline bool DecodeSssCursorCoord(int16_t raw, float& outNorm) noexcept
	{
		if (raw < 0 || raw > static_cast<int16_t>(kSssCursorFixedScale))
			return false;
		outNorm = static_cast<float>(raw) / kSssCursorFixedScale;
		return std::isfinite(outNorm);
	}

	inline constexpr uint8_t PackS4ssCursorPad(
		uint8_t cursorPage, uint8_t pickedBySlot, bool hasCursorPage, uint8_t pageOwnerSlot = 0u) noexcept
	{
		const uint8_t pageBits = (hasCursorPage && cursorPage <= 2u) ? (cursorPage & 0x07u) : 0x07u;
		const uint8_t slotBits = static_cast<uint8_t>((pickedBySlot & 0x03u) << 3u);
		const uint8_t validBit = (hasCursorPage && cursorPage <= 2u) ? 0x20u : 0x00u;
		const uint8_t ownerBits = static_cast<uint8_t>((pageOwnerSlot & 0x03u) << 6u);
		return static_cast<uint8_t>(pageBits | slotBits | validBit | ownerBits);
	}

	inline constexpr void UnpackS4ssCursorPad(
		uint8_t pad, uint8_t& outPage, uint8_t& outPickedBySlot, bool& outHasPage) noexcept
	{
		const uint8_t rawPage = static_cast<uint8_t>(pad & 0x07u);
		outHasPage = ((pad & 0x20u) != 0u) && (rawPage <= 2u);
		outPage = outHasPage ? rawPage : 0xFFu;
		outPickedBySlot = static_cast<uint8_t>((pad >> 3u) & 0x03u);
	}

	inline constexpr uint8_t UnpackS4ssPageOwnerSlot(uint8_t pad) noexcept
	{
		return static_cast<uint8_t>((pad >> 6u) & 0x03u);
	}

	// Wire resilience for S4SS: if a Guest in anyonePicksMode on freePickAllStages receives
	// a Host (slot 0) non-anyonePicks packet carrying a committed turn-based stage pick,
	// adopt Host's decided stage cleanly instead of dropping the packet and hanging.
	inline constexpr bool TryAdoptHostTurnBasedPickInAnyonePicks(
		bool localAnyonePicksMode,
		bool localFreePickAllStages,
		uint8_t rxActorSlot,
		uint8_t rxFlags,
		uint8_t rxActionCount,
		uint8_t rxFirstStageId,
		uint8_t rxFirstActorSlot,
		uint8_t rxIsOmega,
		uint8_t& outStageId,
		uint8_t& outForm,
		uint8_t& outPickedBy) noexcept
	{
		if (!localAnyonePicksMode || !localFreePickAllStages)
			return false;
		if (rxActorSlot != 0u)
			return false;
		if ((rxFlags & kS4ssFlagAnyonePicks) != 0u || (rxFlags & kS4ssFlagDecided) != 0u)
			return false;
		if (rxActionCount < 1u || rxFirstStageId == 0u || rxFirstStageId == 0xFFu)
			return false;
		outStageId = rxFirstStageId;
		outForm = (rxIsOmega != 0u) ? 1u : 0u;
		outPickedBy = (rxFirstActorSlot < 4u) ? rxFirstActorSlot : 0u;
		return true;
	}

	// ---- Slippi Hold-Z on Online CSS (Unranked paired & Direct connected/latched ONLY; blocked in Ranked & Rooms) ----
	inline constexpr int kCssDisconnectHoldFrames = 48; // ~800ms at 60Hz (Slippi DISCONNECT_HOLD_DELAY = 0x30)

	inline constexpr bool CanHoldZDisconnectOnCss(
		bool onOnlineCss,
		bool inRoom,
		BrawlOnlineCore::SearchMode mode,
		CodePromptKind codePrompt,
		bool quickChatOpen,
		bool pairedPeerConnected,
		bool directCodeLatched,
		bool isSearchingUnpaired) noexcept
	{
		if (!onOnlineCss || inRoom)
			return false;
		if (codePrompt != CodePromptKind::None || quickChatOpen)
			return false;
		if (isSearchingUnpaired)
			return false;
		// Strictly disabled in Ranked (never allow a single-button hold to abandon a rated set)
		// and strictly disabled in Rooms / Teams / 2v2.
		if (mode == BrawlOnlineCore::SearchMode::Unranked)
			return pairedPeerConnected;
		if (mode == BrawlOnlineCore::SearchMode::Direct)
			return pairedPeerConnected || directCodeLatched;
		return false;
	}

	inline constexpr const char* CssHoldZButtonLabel(bool localPadIsGc) noexcept
	{
		return localPadIsGc ? "Z" : "ZR";
	}

	inline constexpr const char* CssHoldZHintText(bool localPadIsGc) noexcept
	{
		return localPadIsGc ? "Hold Z: Disconnect" : "Hold ZR: Disconnect";
	}

	inline constexpr const char* CssTapZColorHintText(bool localPadIsGc) noexcept
	{
		return localPadIsGc ? "Tap Z: Color" : "Tap ZR: Color";
	}

	inline constexpr const char* CssDirectZCombinedHintText(bool localPadIsGc) noexcept
	{
		return localPadIsGc
			? "Tap Z: Color  |  Hold Z: Disconnect"
			: "Tap ZR: Color  |  Hold ZR: Disconnect";
	}

	// Explicit Direct CSS top-right header line 2 ("vs <peer>") under "Code: <self>" so the
	// opponent code is immediately distinct from the local connect code.
	inline std::string FormatDirectCssHeaderLine2(bool directConnected,
	                                              std::string_view directOpponent,
	                                              std::string_view directCode)
	{
		const std::string_view target = directConnected
			? (!directOpponent.empty() ? directOpponent : directCode)
			: directCode;
		if (target.empty())
			return "Direct Ready";
		return "vs " + std::string(target);
	}

	// High-contrast Direct CSS empty-panel status pill ("DIRECT: <CODE> - START" or "PLAYING: <OPP> - START").
	inline std::string FormatDirectCssStatusPill(bool directConnected,
	                                             std::string_view directOpponent,
	                                             std::string_view directCode)
	{
		if (directConnected)
		{
			const std::string_view opp = !directOpponent.empty() ? directOpponent : directCode;
			return opp.empty() ? std::string{} : ("PLAYING: " + std::string(opp) + " - START");
		}
		if (!directCode.empty())
			return "DIRECT: " + std::string(directCode) + " - START";
		return {};
	}

	struct CssHoldZTracker
	{
		int holdFrames = 0;
		bool waitRelease = false;

		void Reset(bool keepWaitRelease = false) noexcept
		{
			holdFrames = 0;
			if (!keepWaitRelease)
				waitRelease = false;
		}

		float Progress() const noexcept
		{
			return std::clamp(
				static_cast<float>(holdFrames) / static_cast<float>(kCssDisconnectHoldFrames),
				0.0f, 1.0f);
		}

		// Steps one 60Hz CSS frame. Fires on the exact 48th clean held frame.
		// Combo-cancel guard: any other button pressed alongside Z/ZR resets holdFrames immediately.
		bool Step(bool eligible, bool zHeld, bool otherButtonsHeld) noexcept
		{
			if (!eligible)
			{
				if (!zHeld)
					waitRelease = false;
				holdFrames = 0;
				return false;
			}
			if (waitRelease)
			{
				if (!zHeld)
					waitRelease = false;
				holdFrames = 0;
				return false;
			}
			if (!zHeld || otherButtonsHeld)
			{
				holdFrames = 0;
				return false;
			}
			if (++holdFrames >= kCssDisconnectHoldFrames)
			{
				holdFrames = 0;
				waitRelease = true;
				return true;
			}
			return false;
		}
	};

	// Short Z/ZR tap pass-through threshold on unlocked Direct / paired Unranked CSS.
	// Taps released in < 12 frames emit a clean synthetic color-cycle tap into the guest
	// (ZR/Z on 4xM PortColors, or X on Vanilla where retail CssCursor::getCostumeChangeDirection
	// 0x0289E320 checks 0x2080 = R|X across VPAD/Pro/Classic/GC), while holds >= 12 frames
	// remain suppressed and holds >= 48 frames fire Hold-Z disconnect.
	inline constexpr int kCssShortZTapMaxFrames = 12;
	inline constexpr uint32_t kCssShortZCanonicalBtnZr = 0x0040u;
	inline constexpr uint32_t kCssShortZCanonicalBtnX  = 0x2000u;
	// Canonical digital button bits live in [0..15]; mask out VPAD stick-emulation high bits
	// (0x7F800000) so tilting the CSS cursor stick never falsely combo-cancels Z/ZR taps or holds.
	inline constexpr uint32_t kCssHoldZButtonMask = 0x0000FFFFu;
	// Nominal 60Hz tick period in microseconds (1,000,000 / 60 = 16,666 us) so Hold-Z / short-Z
	// timing stays identical (~200ms short-tap cap, ~800ms disconnect, ~33ms synthetic pulse)
	// even when VSync=0 runs menus unthrottled at 140-180+ FPS.
	inline constexpr int64_t kCssHoldZTickPeriodUs = 16666;
	// Minimum elapsed time after locking CSS into Searching before a START/+ rising edge on
	// locked CSS may cancel search (blocks cross-source duplicate/bounce self-cancels).
	inline constexpr int64_t kCssSearchingStartCancelDebounceMs = 200;

	// Port-color short-tap Z/ZR cycling is strictly gated to builds that provide the
	// LaunchMelee (0x02177310) PortColors patch (4xM Dev); Vanilla Smash 4 and 4xM 1.8.2
	// return 0u so Z/ZR never cycles costumes or port colors outside 4xM Dev.
	inline constexpr uint32_t ResolveUnlockedCssShortZInjectButton(bool hasPortColorPatch) noexcept
	{
		return hasPortColorPatch ? kCssShortZCanonicalBtnZr : 0u;
	}

	// Aggregate maximum Hold-Z frame progress across all 3 input sources (VPAD/KPAD/GC) so
	// idle sources never overwrite the active controller's Hold-Z progress with 0 (eliminates 60Hz bar flicker).
	inline int AggregateMaxHoldZFrames(const std::array<CssHoldZTracker, 3>& trackers) noexcept
	{
		int maxFrames = 0;
		for (const auto& t : trackers)
		{
			if (t.holdFrames > maxFrames)
				maxFrames = t.holdFrames;
		}
		return maxFrames;
	}

	// Returns true when unpaired 1v1 CSS must invoke CommitSlotEntry(1, Empty) to clear
	// any residual P2 opponent card (e.g. immediately after Hold-Z disconnect or post-match return).
	inline constexpr bool ShouldClear1v1P2PanelOnUnpairedCss(
		bool forceClear,
		uint8_t lastCommittedKind,
		uint8_t liveSb1Kind,
		uint8_t liveSb1Fid) noexcept
	{
		return forceClear || lastCommittedKind != 1u || liveSb1Kind != 1u || liveSb1Fid != 0xFFu;
	}

	// Deterministic OSTicksToCalendarTime override during match load & rollback:
	// strictly pins simSecs = 0 during State::LaunchingMatch so stale prior-match simFrame
	// never leaks into Village2/XVillage time-of-day or BattleInit Slot 1 PRNG seeding.
	inline constexpr bool ComputeDeterministicCalendarTicks(
		State st,
		uint64_t seed,
		uint64_t simFrame,
		uint64_t& ticksOut) noexcept
	{
		if (st != State::LaunchingMatch && st != State::InMatchRollback)
			return false;
		const uint64_t simSecs = (st == State::InMatchRollback) ? (simFrame / 60ULL) : 0ULL;
		ticksOut = (834840000ULL + (seed % 86400ULL) + simSecs) * 62156250ULL;
		return true;
	}

	// Bo3/Bo5 Game 2+ post-stage-pick character counterpick gate (Ranked 1v1 and 2P Bo3/Bo5 Rooms):
	// Game 1 picks characters before SSS; Game 2+ bans/picks stage first, then returns to CSS
	// so Winner locks character first -> Loser counterpicks character -> match launches (#321).
	// 3P/4P Rooms, non-Bo3 Free Play (game == 1), Unranked/Direct, and desync replays stay excluded.
	inline constexpr bool ShouldEnterPostStrikeBo3CharCounterpick(
		bool rankedMode,
		bool inRoom,
		uint32_t stageSetupGame,
		int prevWinnerSlot,
		bool isDesyncReplay,
		uint32_t activePlayerCount = 2u) noexcept
	{
		const bool eligibleMode =
			(rankedMode && !inRoom) ||
			(!rankedMode && inRoom && activePlayerCount == 2u);
		return eligibleMode && !isDesyncReplay &&
		       stageSetupGame >= 2u && prevWinnerSlot >= 0 && prevWinnerSlot < 2;
	}

	// BrawlOnline-aligned Ranked CharPick timers: 45s pick + 3s grace before auto-lock + 15s peer wait timeout.
	inline constexpr int kCharPickSeconds = 45;
	inline constexpr int kCharPickGraceSeconds = 3;
	inline constexpr int kCharPickWaitTimeoutSeconds = 15;

	// Direct / Unranked paired-CSS keepalive (1 Hz S4KA) & dead-peer liveness timeouts.
	inline constexpr uint64_t kPairedCssKeepaliveIntervalMs = 1000ull;
	inline constexpr uint64_t kPairedCssDeadPeerTimeoutMs = 6000ull;
	inline constexpr uint64_t kPairedCssInitialJoinTimeoutMs = 15000ull;
	inline constexpr uint64_t kS4ssDeadPeerTimeoutMs = 6000ull;
	inline constexpr uint64_t kS4ssInitialJoinTimeoutMs = 12000ull;
	inline constexpr int kShutdownDisconnectBurstCount = 3;
	inline constexpr int kShutdownDisconnectBurstSpacingMs = 5;

	struct alignas(4) PairedCssKeepalivePacket
	{
		char magic[4];        // "S4KA"
		uint8_t version;      // 1
		uint8_t slot;         // 0..7
		uint8_t flags;        // bit0=pairedRematch
		uint8_t reserved;     // 0
		uint32_t matchIdHash; // FNV-1a low 32 bits of matchId
		uint32_t seq;         // monotonic keepalive counter
	};
	static_assert(sizeof(PairedCssKeepalivePacket) == 16);

	inline constexpr uint8_t kS4dcReasonGracefulDisconnect = 1u;
	inline constexpr uint8_t kS4dcReasonAppShutdown = 2u;
	inline constexpr uint8_t kS4dcReasonPreMatchAbort = 3u;
	// Once a remote peer has begun transmitting S4MS/S4SK every 50ms, 3000ms of complete silence
	// (60 consecutive missed packets) means the peer aborted or disconnected (covers older clients
	// that do not emit S4DC on pre-match abort, while preserving full 12s cold-boot grace for peers
	// not yet heard).
	inline constexpr uint64_t kS4msHeardPeerSilenceTimeoutMs = 3000ull;

	struct alignas(4) PairedCssDisconnectPacket
	{
		char magic[4];        // "S4DC"
		uint8_t version;      // 1
		uint8_t slot;         // 0..7
		uint8_t reason;       // 1=graceful_disconnect, 2=app_shutdown, 3=prematch_abort
		uint8_t reserved;     // 0
		uint32_t matchIdHash; // FNV-1a low 32 bits of matchId (0 = wildcard)
		uint32_t seq;         // burst index 0..2
	};
	static_assert(sizeof(PairedCssDisconnectPacket) == 16);

	inline constexpr PairedCssKeepalivePacket MakePairedCssKeepalivePacket(
		uint8_t slot, uint32_t matchIdHash, uint32_t seq, bool isRematch = true) noexcept
	{
		PairedCssKeepalivePacket pkt{};
		pkt.magic[0] = 'S'; pkt.magic[1] = '4'; pkt.magic[2] = 'K'; pkt.magic[3] = 'A';
		pkt.version = 1u;
		pkt.slot = slot;
		pkt.flags = isRematch ? 1u : 0u;
		pkt.reserved = 0u;
		pkt.matchIdHash = matchIdHash;
		pkt.seq = seq;
		return pkt;
	}

	inline constexpr PairedCssDisconnectPacket MakePairedCssDisconnectPacket(
		uint8_t slot, uint32_t matchIdHash, uint8_t reason, uint32_t burstIdx) noexcept
	{
		PairedCssDisconnectPacket pkt{};
		pkt.magic[0] = 'S'; pkt.magic[1] = '4'; pkt.magic[2] = 'D'; pkt.magic[3] = 'C';
		pkt.version = 1u;
		pkt.slot = slot;
		pkt.reason = reason;
		pkt.reserved = 0u;
		pkt.matchIdHash = matchIdHash;
		pkt.seq = burstIdx;
		return pkt;
	}

	inline constexpr bool IsValidRemoteKeepalivePacket(
		const PairedCssKeepalivePacket& pkt, uint8_t localSlot, uint32_t expectedMatchHash) noexcept
	{
		if (pkt.magic[0] != 'S' || pkt.magic[1] != '4' || pkt.magic[2] != 'K' || pkt.magic[3] != 'A')
			return false;
		if (pkt.version != 1u || pkt.slot >= 8u || pkt.slot == localSlot)
			return false;
		return (expectedMatchHash == 0u || pkt.matchIdHash == 0u || pkt.matchIdHash == expectedMatchHash);
	}

	inline constexpr bool IsValidRemoteDisconnectPacket(
		const PairedCssDisconnectPacket& pkt, uint8_t localSlot, uint32_t expectedMatchHash) noexcept
	{
		if (pkt.magic[0] != 'S' || pkt.magic[1] != '4' || pkt.magic[2] != 'D' || pkt.magic[3] != 'C')
			return false;
		if (pkt.version != 1u || pkt.slot >= 8u || pkt.slot == localSlot)
			return false;
		return (expectedMatchHash == 0u || pkt.matchIdHash == 0u || pkt.matchIdHash == expectedMatchHash);
	}

	inline bool TryParseS4msAbortPacket(
		const uint8_t* raw,
		int len,
		uint8_t localSlot,
		uint32_t expectedMatchHash,
		uint8_t& outPeerSlot,
		uint8_t& outReason) noexcept
	{
		if (!raw || len != static_cast<int>(sizeof(PairedCssDisconnectPacket)))
			return false;
		if (std::memcmp(raw, "S4DC", 4) != 0)
			return false;
		PairedCssDisconnectPacket dc{};
		std::memcpy(&dc, raw, sizeof(dc));
		if (!IsValidRemoteDisconnectPacket(dc, localSlot, expectedMatchHash))
			return false;
		if (dc.reason < kS4dcReasonGracefulDisconnect || dc.reason > kS4dcReasonPreMatchAbort)
			return false;
		outPeerSlot = dc.slot;
		outReason = dc.reason;
		return true;
	}

	enum class S4msWaitExitReason : uint8_t
	{
		Continue = 0,
		Complete = 1,
		PeerAbortPacket = 2,
		LocalShutdown = 3,
		HeardPeerSilentTimeout = 4,
		DeadlineExpired = 5,
	};

	inline constexpr S4msWaitExitReason EvaluateS4msWaitLoopExit(
		bool localShutdown,
		bool peerAbortReceived,
		bool barrierComplete,
		bool anyHeardPeerSilent,
		uint64_t elapsedMs,
		uint64_t totalTimeoutMs) noexcept
	{
		if (localShutdown)
			return S4msWaitExitReason::LocalShutdown;
		if (peerAbortReceived)
			return S4msWaitExitReason::PeerAbortPacket;
		if (barrierComplete)
			return S4msWaitExitReason::Complete;
		if (anyHeardPeerSilent)
			return S4msWaitExitReason::HeardPeerSilentTimeout;
		if (elapsedMs >= totalTimeoutMs)
			return S4msWaitExitReason::DeadlineExpired;
		return S4msWaitExitReason::Continue;
	}

	// Dead-peer liveness on paired Unranked/Direct CSS:
	// Once peer has been heard on CSS, ~6s of silence disconnects cleanly (survives hard crash/Alt+F4 packet drop).
	// Before the first CSS packet arrives (peer may still be exiting Results), allow 15s initial join grace.
	inline constexpr bool EvaluatePairedCssPeerLiveness(
		bool pairedActive,
		bool peerEverHeard,
		uint64_t elapsedSinceLastRxMs) noexcept
	{
		if (!pairedActive)
			return false;
		const uint64_t limitMs = peerEverHeard ? kPairedCssDeadPeerTimeoutMs : kPairedCssInitialJoinTimeoutMs;
		return elapsedSinceLastRxMs >= limitMs;
	}

	// Dead-peer liveness on Direct Anyone-Picks Stage Select:
	// Once peer has sent any S4SS/S4KA packet, ~6s of silence triggers clean exit to unpaired CSS.
	inline constexpr bool EvaluateDirectSssPeerLiveness(
		bool anyonePicksActive,
		bool peerEverHeard,
		uint64_t elapsedSinceLastRxMs) noexcept
	{
		if (!anyonePicksActive)
			return false;
		const uint64_t limitMs = peerEverHeard ? kS4ssDeadPeerTimeoutMs : kS4ssInitialJoinTimeoutMs;
		return elapsedSinceLastRxMs >= limitMs;
	}

	struct S4ssPeerLivenessVerdict
	{
		bool timedOut = false;
		uint8_t deadPeerMask = 0u;
		uint8_t deadSlot = 0xFFu;
		uint8_t seenPeerMask = 0u;
		uint64_t worstSilentMs = 0ull;
	};

	// Per-slot S4SS liveness tracker across 2P-4P matches/rooms (#309):
	// Tracks each expected remote peer independently so a silent Host drop in a 3P/4P Room
	// cannot be masked by live Guest traffic (permanent deadlock) and a silent Guest drop
	// is detected cleanly before launching into a 30s BattleScene handshake hang.
	struct S4ssPeerLivenessTracker
	{
		uint8_t localSlot = 0u;
		uint8_t expectedPeerMask = 0u;
		uint8_t seenPeerMask = 0u;
		uint64_t openedAtMs = 0ull;
		std::array<uint64_t, 4> lastRxMs{};
		uint64_t lastTickMs = 0ull;

		void Reset(uint8_t localSlotIn, uint8_t expectedPeerMaskIn, uint64_t nowMs) noexcept
		{
			localSlot = static_cast<uint8_t>(std::min<uint8_t>(localSlotIn, 3u));
			expectedPeerMask = static_cast<uint8_t>((expectedPeerMaskIn & 0x0Fu) & ~(1u << localSlot));
			seenPeerMask = 0u;
			openedAtMs = nowMs;
			lastRxMs.fill(nowMs);
			lastTickMs = nowMs;
		}

		void Clear() noexcept
		{
			*this = S4ssPeerLivenessTracker{};
		}

		void OnPeerPacket(uint8_t peerSlot, uint64_t nowMs) noexcept
		{
			if (peerSlot >= 4u)
				return;
			const uint8_t bit = static_cast<uint8_t>(1u << peerSlot);
			if ((expectedPeerMask & bit) == 0u)
				return;
			seenPeerMask |= bit;
			if (nowMs >= lastRxMs[peerSlot])
				lastRxMs[peerSlot] = nowMs;
		}

		void ShiftDeadlinesForStall(uint64_t shiftMs) noexcept
		{
			if (shiftMs == 0ull)
				return;
			openedAtMs += shiftMs;
			for (uint64_t& ts : lastRxMs)
				ts += shiftMs;
		}

		S4ssPeerLivenessVerdict Evaluate(bool active,
		                                 uint64_t nowMs,
		                                 uint64_t initialJoinTimeoutMs = kS4ssInitialJoinTimeoutMs,
		                                 uint64_t deadPeerTimeoutMs = kS4ssDeadPeerTimeoutMs) const noexcept
		{
			S4ssPeerLivenessVerdict out{};
			out.seenPeerMask = seenPeerMask;
			if (!active || expectedPeerMask == 0u || openedAtMs == 0ull)
				return out;
			for (uint8_t s = 0u; s < 4u; ++s)
			{
				const uint8_t bit = static_cast<uint8_t>(1u << s);
				if ((expectedPeerMask & bit) == 0u)
					continue;
				const bool seen = (seenPeerMask & bit) != 0u;
				const uint64_t refMs = seen ? lastRxMs[s] : openedAtMs;
				const uint64_t silentMs = (nowMs >= refMs) ? (nowMs - refMs) : 0ull;
				const uint64_t limitMs = seen ? deadPeerTimeoutMs : initialJoinTimeoutMs;
				if (silentMs >= limitMs)
				{
					out.timedOut = true;
					out.deadPeerMask |= bit;
					if (out.deadSlot == 0xFFu || s == 0u)
						out.deadSlot = s;
					if (silentMs > out.worstSilentMs)
						out.worstSilentMs = silentMs;
				}
			}
			return out;
		}
	};

	// DisconnectPairedPeerStayOnCss early-returns for Room and Ranked modes; HandleSssPeerLeftToCss
	// MUST execute explicit Room/Ranked teardown whenever this returns true.
	inline constexpr bool ShouldRunRoomOrRankedSssLeaveCleanup(
		bool inRoomMode,
		BrawlOnlineCore::SearchMode mode) noexcept
	{
		return inRoomMode || mode == BrawlOnlineCore::SearchMode::Ranked;
	}

	// Maps BrawlOnlineCore StageSetupView::actorSlot to the authoritative 0/1 first-striker side
	// across both 1v1 (actorSlot 0..1) and 2v2 Teams (captain slot 0..3, e.g. {0,1} vs {2,3} where
	// Side 1 captain is slot 2).
	inline constexpr int ResolveRankedSssFirstStrikerSide(
		bool ssActive,
		int ssActorSlot,
		bool teamsPlanValid,
		int teamSideOfActorSlot) noexcept
	{
		if (!ssActive)
			return -1;
		if (teamsPlanValid)
			return (teamSideOfActorSlot == 0 || teamSideOfActorSlot == 1) ? teamSideOfActorSlot : -1;
		return (ssActorSlot >= 0 && ssActorSlot < 2) ? ssActorSlot : -1;
	}

	inline constexpr const char* FormatSssActorSlotLabel(int actorSlot) noexcept
	{
		switch (actorSlot)
		{
		case 0: return "P1";
		case 1: return "P2";
		case 2: return "P3";
		case 3: return "P4";
		default: return "P1";
		}
	}

	// Suppress outbound rollback kDisconnect bursts when disengaging cleanly after MatchResult
	// into a paired rematch (Unranked/Direct stayPaired), Bo3/Bo5/Bo7 next game (bo3Next), or
	// opt-in Room Results Screen (enterViewingResults). Emitting kDisconnect while a peer is
	// 5-15 frames behind finishing Slot 0x71 GAME!/TIME! falsely trips peerDisconnected=true
	// on the lagging peer and drops stayPaired (#495) or kicks the lagging peer out of Results.
	// Keep kDisconnect bursts active for genuine aborts, exits, cancels, and non-paired endings.
	inline constexpr bool ShouldSendDisconnectBurstOnRollbackDisengage(
		bool preserveTransport,
		bool cleanMatchResultDetach,
		bool bo3Next,
		bool stayPaired,
		bool enterViewingResults = false) noexcept
	{
		if (preserveTransport)
			return false;
		if (cleanMatchResultDetach && (bo3Next || stayPaired || enterViewingResults))
			return false;
		return true;
	}

	// Decide whether a clean MatchResult rollback detach enters native MeleeViewResultScene
	// (opt-in Room Show Results Screen). Mid-match peer disconnects (sticky for the full game
	// even if GAME!/TIME! latches during the 90f countdown), L+R+A+START / desync aborts,
	// latched in-game desyncs, Salty Runback, autoSkipResults, non-room modes, and No-Contest /
	// multi-winner outcomes always skip Results. A late post-GAME! transport kDisconnect from a
	// peer that detached milliseconds earlier must not kick a peer that reached clean MatchResult.
	inline constexpr bool ShouldEnterViewingResultsOnCleanDetach(
		bool inRoomSessionMode,
		bool autoSkipResults,
		bool midMatchPeerDisconnectedThisGame,
		bool abortingToCss,
		bool desyncDetectedInGame,
		bool saltyRunback,
		bool outcomeAllowsResults) noexcept
	{
		return inRoomSessionMode &&
		       !autoSkipResults &&
		       !midMatchPeerDisconnectedThisGame &&
		       !abortingToCss &&
		       !desyncDetectedInGame &&
		       !saltyRunback &&
		       outcomeAllowsResults;
	}

	// Distinguish a genuine opponent disconnect (mid-match latch or explicit post-MatchResult
	// peer kDisconnect) from a clean post-MatchResult rollback fast-detach timeout triggered
	// when the peer already finished Slot 0x71 and closed gameplay rollback silently (#495).
	inline constexpr bool ResolveResultsDetachPeerDisconnect(
		bool midMatchPeerDisconnectedLatched,
		bool transportPeerDisconnected,
		bool postMatchFastDetach) noexcept
	{
		if (midMatchPeerDisconnectedLatched)
			return true;
		return transportPeerDisconnected && !postMatchFastDetach;
	}

	// Never carry StayAfterGameEnd into paired CSS if the peer genuinely disconnected during
	// the match or Results (mid-match latch or explicit peer kDisconnect). A post-MatchResult
	// rollback fast-detach timeout without peer disconnect keeps stayPaired so both peers meet
	// on Paired CSS via S4CP (which still enforces liveness timeout if the peer vanished) (#495).
	inline constexpr bool ShouldStayPairedAfterResultsDetach(
		bool bo3Next,
		bool stayAfterGameEnd,
		bool peerDisconnected,
		bool postMatchFastDetachOnly = false) noexcept
	{
		if (bo3Next || !stayAfterGameEnd)
			return false;
		if (peerDisconnected && !postMatchFastDetachOnly)
			return false;
		return true;
	}

	inline constexpr bool IsRandomFighterUiOrInternalId(uint8_t fid) noexcept
	{
		return fid == 0u || fid == 200u;
	}

	// Live Ranked enables Game 1 Blind Pick on CSS before 1-2-1 Stage Strike; injected test handovers
	// respect their explicit injectedEnableCharPick toggle.
	inline constexpr bool ShouldEnableGame1CharPick(
		BrawlOnlineCore::SearchMode mode,
		bool wasInjectedTest,
		bool injectedEnableCharPick) noexcept
	{
		if (wasInjectedTest)
			return injectedEnableCharPick;
		return mode == BrawlOnlineCore::SearchMode::Ranked;
	}

	// Mask pre-search waiting-room fighter in S4MS when Game 1 Blind Pick is enabled so neither peer
	// leaks their search fighter prior to simultaneous blind lock-in.
	inline constexpr uint8_t MaskPreMatchFighterForBlindPick(
		bool enableCharPick,
		uint8_t rawFighterId) noexcept
	{
		return enableCharPick ? 0xFFu : rawFighterId;
	}

	// Canonicalize pre-pick active player fighter/costume/Mii fields symmetrically across peers when
	// Game 1 Blind Pick is enabled so S4SK setup-key verification matches 100% without leaking fighters.
	inline void CanonicalizeSetupForPreMatchBlindPick(MatchSetup& setup, bool enableCharPick) noexcept
	{
		if (!enableCharPick)
			return;
		for (auto& p : setup.players)
		{
			if (!p.active)
				continue;
			p.fighterId = 0xFFu;
			p.costumeId = 0u;
			p.isRandomPick = false;
			p.randomCostumePref = 0u;
			p.hasMii = false;
			p.miiClass = 0u;
			p.miiVoice = 0u;
			p.miiHatId = 0u;
			p.miiOutfitId = 0u;
			p.miiFavColor = 0u;
			p.miiCustomSize = false;
			p.miiStoreData.fill(0u);
			p.customSpecials.fill(0u);
		}
	}

	// Reads local player's 1-bit Random costume preference from FORGLORY_RANDOM_COSTUME_MODE
	// (0u = All Alts Equally / Uniform default, 1u = Retail 70% Default Skin).
	inline uint8_t GetLocalRandomCostumePrefByte() noexcept
	{
		return smash4_online::local_random_costume_pref_byte_from_env();
	}

	// Stamps the Random wire byte (bit 0 = 1-bit Random costume preference, bits 1..7 = 7-bit
	// missing DLC fighter mask for 52..58; full-DLC stays 0u/1u) onto wire costumeId whenever
	// fighterId is Random (0 or 200), leaving explicit fighter costume IDs untouched.
	inline uint8_t CanonicalizeLocalWireCostumeId(
		uint8_t fighterId,
		uint8_t rawCostumeId,
		uint8_t randomWireByte) noexcept
	{
		return IsRandomFighterUiOrInternalId(fighterId)
			? randomWireByte
			: rawCostumeId;
	}

	// Non-DLC / Partial-DLC pre-match capability flag on S4MS reserved[1] when !inRoomMode.
	// Strictly ignored by legacy 0.3.29 clients outside Room mode (0.3.29 checks `inRoomMode && (r1 & 0x20)`).
	inline constexpr uint8_t kS4msFlagExpectDlcCaps = 0x20u;
	inline constexpr uint8_t kDlcFighterIdFirst = 52u;
	inline constexpr uint8_t kDlcFighterIdLast = 58u;
	inline constexpr uint8_t kAllDlcFightersMissingMask = 0x7Fu;
	inline constexpr uint16_t kDlcStageIdFirst = 48u;
	inline constexpr uint16_t kDlcStageIdLast = 55u;
	inline constexpr uint8_t kAllDlcStagesOwnedMask = 0xFFu;
	inline constexpr uint8_t kAllDlcStagesUnownedMask = 0xFFu;

	inline constexpr bool IsDlcFighterId(uint8_t fighterId) noexcept
	{
		return fighterId >= kDlcFighterIdFirst && fighterId <= kDlcFighterIdLast;
	}

	inline constexpr bool IsFighterExcludedByMissingDlcMask(uint8_t fighterId, uint8_t missingMask) noexcept
	{
		return IsDlcFighterId(fighterId) &&
		       ((missingMask & static_cast<uint8_t>(1u << (fighterId - kDlcFighterIdFirst))) != 0u);
	}

	inline constexpr bool IsDlcUiStageId(uint16_t uiStageId) noexcept
	{
		return uiStageId >= kDlcStageIdFirst && uiStageId <= kDlcStageIdLast;
	}

	inline constexpr bool IsStageUnownedByDlcMask(uint16_t uiStageId, uint8_t unownedMask) noexcept
	{
		return IsDlcUiStageId(uiStageId) &&
		       ((unownedMask & static_cast<uint8_t>(1u << (uiStageId - kDlcStageIdFirst))) != 0u);
	}

	inline constexpr uint8_t EncodeRandomSlotWireByte(uint8_t costumePrefByte, uint8_t missingDlcFighterMask) noexcept
	{
		return static_cast<uint8_t>(
			((missingDlcFighterMask & kAllDlcFightersMissingMask) << 1u) |
			((costumePrefByte & 0x01u) ? 1u : 0u));
	}

	inline constexpr uint8_t DecodeRandomSlotMissingDlcMask(uint8_t wireByte) noexcept
	{
		return static_cast<uint8_t>((wireByte >> 1u) & kAllDlcFightersMissingMask);
	}

	// Parses FORGLORY_HAS_DLC ("0"/"false"/"no" -> false; unset/"1"/"true" -> true).
	// Used strictly as an early default before live guest Unlock::isFighterAvailable /
	// Unlock::isStageAvailable queries confirm actual AOC ownership from cross_f.rpx.
	inline bool ParseLocalHasDlcFromEnv(const char* rawVal) noexcept
	{
		if (!rawVal || !rawVal[0])
			return true;
		if (rawVal[0] == '0' && rawVal[1] == '\0')
			return false;
		if (rawVal[0] == 'f' || rawVal[0] == 'F' || rawVal[0] == 'n' || rawVal[0] == 'N')
			return false;
		return true;
	}

	// Ranked requires full Smash 4 USA DLC (0005000C-10144F00) so the tournament stagelist
	// stays 100% untouched across Ranked 1v1 and Ranked 2v2 (Vanilla, 4xM, and future mods).
	inline constexpr bool HasFullRankedDlcEntitlementFromState(
		bool envHasDlc,
		uint8_t localUnownedDlcStageMask) noexcept
	{
		return envHasDlc && (localUnownedDlcStageMask == 0u);
	}

	// Replays and Live Spectate allow base stages (even with DLC fighters!) without DLC,
	// and fail closed on unowned DLC stages (ui_stage_db 48..55).
	inline constexpr bool ShouldBlockPlaybackForUnownedDlcStage(
		uint16_t stageId,
		uint8_t localUnownedDlcStageMask) noexcept
	{
		return IsStageUnownedByDlcMask(stageId, localUnownedDlcStageMask);
	}

	struct FailedCliReplayLaunchAction
	{
		bool clearBootCurtain = true;
		bool resetReplayAudioMute = true;
		bool exitProcessWithFailure = false;
		bool requestCleanClose = false;
	};

	// Fail-closed CLI --replay failure policy: never leave the "Loading Replay..." boot
	// curtain stuck indefinitely on an interactive replay launch (e.g. blocked unowned DLC stage).
	inline constexpr FailedCliReplayLaunchAction DecideFailedCliReplayLaunchAction(
		bool replayExitOnEndEnabled) noexcept
	{
		FailedCliReplayLaunchAction action{};
		action.clearBootCurtain = true;
		action.resetReplayAudioMute = true;
		action.exitProcessWithFailure = replayExitOnEndEnabled;
		action.requestCleanClose = !replayExitOnEndEnabled;
		return action;
	}

	// Retail Wii U Smash 4 v1.1.7 online/replay BGM policy (0x0311BD44 -> SoundMgr+0x34C):
	// allow DLC stage BGM during online matches (including DLC stages picked by a DLC peer)
	// and during authorized replay/spectate playback ONLY when the stage is locally owned
	// (never enabling unowned DLC stage BGM on blocked spectate/replay stages); keep 0 during
	// offline local Smash and Waiting Room.
	inline constexpr bool ShouldEnableOnlineAllowDlcBgm(
		bool isOnlineNetMatch,
		bool isReplayPlayback,
		bool isSpectatePlayback,
		uint16_t stageId = 0u,
		uint8_t localUnownedDlcStageMask = 0u) noexcept
	{
		if (isOnlineNetMatch)
			return true;
		if (isReplayPlayback || isSpectatePlayback)
			return !IsStageUnownedByDlcMask(stageId, localUnownedDlcStageMask);
		return false;
	}

	// Companion DLC stage ownership capability packet ("S4DL" v1, 16B) sent alongside S4MS
	// outside Room mode ONLY by peers missing >= 1 DLC stage (localUnownedDlcStageMask != 0).
	// Legacy 0.3.29 Full-DLC peers ignore unknown magics and default to ownedDlcStageMask=0xFF.
	struct alignas(4) PreMatchDlcCapsPacket
	{
		char magic[4];                 // "S4DL"
		uint8_t version;               // 1
		uint8_t slot;                  // 0..7
		uint8_t ownedDlcStageMask;     // bit k (0..7) = owns DLC stage (48 + k)
		uint8_t missingDlcFighterMask; // bit k (0..6) = missing DLC fighter (52 + k)
		uint32_t matchIdHash;          // FNV-1a 32-bit of matchId (cross-match isolation)
		uint32_t crc32Be;              // big-endian IEEE CRC-32 over bytes [0..11]
	};
	static_assert(sizeof(PreMatchDlcCapsPacket) == 16);

	inline PreMatchDlcCapsPacket PackS4dlPacket(
		uint8_t slot,
		uint8_t ownedDlcStageMask,
		uint8_t missingDlcFighterMask,
		uint32_t matchIdHash) noexcept
	{
		PreMatchDlcCapsPacket pkt{};
		pkt.magic[0] = 'S';
		pkt.magic[1] = '4';
		pkt.magic[2] = 'D';
		pkt.magic[3] = 'L';
		pkt.version = 1u;
		pkt.slot = static_cast<uint8_t>(slot & 7u);
		pkt.ownedDlcStageMask = ownedDlcStageMask;
		pkt.missingDlcFighterMask = static_cast<uint8_t>(missingDlcFighterMask & kAllDlcFightersMissingMask);
		pkt.matchIdHash = matchIdHash;
		const uint32_t crc = ComputeCrc32Ieee(reinterpret_cast<const uint8_t*>(&pkt), 12u);
		auto* dst = reinterpret_cast<uint8_t*>(&pkt.crc32Be);
		dst[0] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
		dst[1] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
		dst[2] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
		dst[3] = static_cast<uint8_t>(crc & 0xFFu);
		return pkt;
	}

	inline bool UnpackS4dlPacket(
		const uint8_t* raw,
		size_t len,
		uint8_t localSlot,
		uint32_t expectedMatchIdHash,
		uint8_t& outSlot,
		uint8_t& outOwnedDlcStageMask,
		uint8_t& outMissingDlcFighterMask) noexcept
	{
		if (!raw || len != sizeof(PreMatchDlcCapsPacket))
			return false;
		if (raw[0] != 'S' || raw[1] != '4' || raw[2] != 'D' || raw[3] != 'L')
			return false;
		if (raw[4] != 1u || raw[5] >= 8u || raw[5] == localSlot)
			return false;
		const uint32_t gotCrc = (static_cast<uint32_t>(raw[12]) << 24u) |
		                        (static_cast<uint32_t>(raw[13]) << 16u) |
		                        (static_cast<uint32_t>(raw[14]) << 8u) |
		                        static_cast<uint32_t>(raw[15]);
		if (gotCrc != ComputeCrc32Ieee(raw, 12u))
			return false;
		PreMatchDlcCapsPacket pkt{};
		std::memcpy(&pkt, raw, sizeof(pkt));
		if (expectedMatchIdHash != 0u && pkt.matchIdHash != expectedMatchIdHash)
			return false;
		outSlot = pkt.slot;
		outOwnedDlcStageMask = pkt.ownedDlcStageMask;
		outMissingDlcFighterMask = static_cast<uint8_t>(pkt.missingDlcFighterMask & kAllDlcFightersMissingMask);
		return true;
	}

	// Computes the union of owned DLC stages across all active match slots.
	// A DLC stage is eligible for Unranked/Random rolling iff AT LEAST ONE active player owns it
	// (matching retail Nintendo Network: Full-DLC <-> Non-DLC => 0xFF; Non-DLC <-> Non-DLC => 0x00).
	inline constexpr uint8_t ComputeMatchUnionOwnedDlcStageMask(
		uint8_t activeSlotMask,
		const std::array<uint8_t, 8>& slotOwnedDlcStageMasks) noexcept
	{
		if (activeSlotMask == 0u)
			return kAllDlcStagesOwnedMask;
		uint8_t unionOwned = 0u;
		for (size_t s = 0u; s < 8u; ++s)
		{
			if ((activeSlotMask & static_cast<uint8_t>(1u << s)) != 0u)
				unionOwned |= slotOwnedDlcStageMasks[s];
		}
		return unionOwned;
	}

	inline std::vector<uint16_t> FilterStagePoolByUnownedDlcStages(
		const std::vector<uint16_t>& stages,
		uint8_t unownedDlcStageMask)
	{
		if (unownedDlcStageMask == 0u || stages.empty())
			return stages;
		std::vector<uint16_t> out;
		out.reserve(stages.size());
		for (uint16_t sid : stages)
		{
			if (!IsStageUnownedByDlcMask(sid, unownedDlcStageMask))
				out.push_back(sid);
		}
		return out.empty() ? stages : out;
	}

	// Prepares authoritative Host S4RM starter/counterpick lists for RandomLegal (stageChoice == 3)
	// rooms when the Host is missing >= 1 paid DLC stage so Host (BuildSetupFromHandover) and
	// Guests (S4RM decode -> BuildS4rmCappedRoomStagePool) compute the exact same room stage pool
	// and setup.stageId (zero S4SK mismatch):
	//   - Case A (empty ruleStarters & ruleCps): seeds from fallbackStages/fallbackStarters before
	//     filtering so Guests receive the filtered list over S4RM rather than falling back to
	//     unfiltered ho.stages.
	//   - Case B (filtering empties starters while counterpicks remain): promotes filtered
	//     counterpicks into outStarters so S4RM starterCount > 0 overwrites stale Guest starters.
	//   - Case C (overflow > kS4rmMaxStages from seeded fallback): spills [16..32) into outCps.
	//   - Case D (all configured stages are unowned DLC): preserves seeded unfiltered lists so
	//     Host and Guests still derive the exact same fallback pool.
	inline void PrepareHostS4rmStageListsForRandomLegal(
		uint8_t stageChoice,
		uint8_t localUnownedDlcStageMask,
		const std::vector<uint16_t>& ruleStarters,
		const std::vector<uint16_t>& ruleCps,
		const std::vector<uint16_t>& fallbackStages,
		const std::vector<uint16_t>& fallbackStarters,
		std::vector<uint16_t>& outStarters,
		std::vector<uint16_t>& outCps)
	{
		outStarters = ruleStarters;
		outCps = ruleCps;
		if (stageChoice != 3u || localUnownedDlcStageMask == 0u)
			return;

		constexpr size_t kMaxList = 16u; // matches kS4rmMaxStages
		const bool seededFromFallback = outStarters.empty() && outCps.empty();
		if (seededFromFallback)
			outStarters = !fallbackStages.empty() ? fallbackStages : fallbackStarters;

		std::vector<uint16_t> filteredStarters;
		filteredStarters.reserve(outStarters.size());
		for (uint16_t stId : outStarters)
		{
			if (!IsStageUnownedByDlcMask(stId, localUnownedDlcStageMask))
				filteredStarters.push_back(stId);
		}
		std::vector<uint16_t> filteredCps;
		filteredCps.reserve(outCps.size());
		for (uint16_t cpId : outCps)
		{
			if (!IsStageUnownedByDlcMask(cpId, localUnownedDlcStageMask))
				filteredCps.push_back(cpId);
		}

		if (filteredStarters.empty() && filteredCps.empty())
		{
			if (seededFromFallback && outStarters.size() > kMaxList)
			{
				const size_t spillEnd = std::min<size_t>(outStarters.size(), kMaxList * 2u);
				outCps.assign(outStarters.begin() + static_cast<std::ptrdiff_t>(kMaxList),
				              outStarters.begin() + static_cast<std::ptrdiff_t>(spillEnd));
				outStarters.resize(kMaxList);
			}
			return;
		}

		if (filteredStarters.empty() && !filteredCps.empty())
		{
			filteredStarters = std::move(filteredCps);
			filteredCps.clear();
		}

		if (filteredStarters.size() > kMaxList && filteredCps.empty())
		{
			const size_t spillEnd = std::min<size_t>(filteredStarters.size(), kMaxList * 2u);
			filteredCps.assign(filteredStarters.begin() + static_cast<std::ptrdiff_t>(kMaxList),
			                   filteredStarters.begin() + static_cast<std::ptrdiff_t>(spillEnd));
			filteredStarters.resize(kMaxList);
		}

		outStarters = std::move(filteredStarters);
		outCps = std::move(filteredCps);
	}

	// True pre-PracticeScene CSS fighter/costume stash.
	// When entering PracticeScene waiting room while searching (Unranked/Ranked/Direct),
	// MainLoopSeam rolls a concrete Practice-only fighter for Random (0/200) and
	// HookLaunchMelee -> InjectPreBuildMatchSetup overwrites guest kVaCssSelectionBlock[0]
	// with that Practice-only fighter. Stashing the true pre-Practice CSS pick here keeps
	// BuildSetupFromHandover / S4MS on the player's authentic CSS selection (including
	// Random 0/200 + 1-bit FORGLORY_RANDOM_COSTUME_MODE preference) when matching from
	// PracticeScene, and resets cleanly on Practice exit, cancel, match launch, or mode switch.
	struct PrePracticeCssPickState
	{
		bool active = false;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;

		constexpr void Capture(uint8_t fid, uint8_t cid) noexcept
		{
			if (fid == 0xFFu)
			{
				Reset();
				return;
			}
			active = true;
			fighterId = fid;
			costumeId = cid;
		}

		constexpr void Reset() noexcept
		{
			active = false;
			fighterId = 0xFFu;
			costumeId = 0u;
		}
	};

	struct ResolvedLocalHandoverPick
	{
		uint8_t fighterId = 4u;
		uint8_t costumeId = 0u;
	};

	// Guard for polling guest kVaCssSelectionBlock into g_rememberedFighterId/CostumeId:
	// NEVER poll guest CSS selection RAM while off live CSS or during any PracticeScene
	// staging/active/teardown window (where InjectPreBuildMatchSetup may have written a
	// Practice-only rolled fighter into kVaCssSelectionBlock[0]).
	inline constexpr bool CanPollLiveCssPickForRememberedState(
		bool onCssLive,
		State curState,
		bool inPracticeQueue,
		bool awaitingPracticeLaunch,
		bool pendingExitPracticeToCss) noexcept
	{
		return onCssLive &&
		       IsInteractiveCssNameTagState(curState) &&
		       !inPracticeQueue &&
		       !awaitingPracticeLaunch &&
		       !pendingExitPracticeToCss;
	}

	// Decision helper when exiting PracticeScene (Waiting Room) into a newly matched set:
	// if BaseSnapshot restore fails (e.g. OOM), NEVER advance into StartAfterPreMatch /
	// StartRankedCharPick (which would arm a rated match while stuck in PracticeScene).
	enum class PracticeExitPreMatchAction : uint8_t
	{
		StartAfterPreMatch = 0,
		ReenterStageSelectAfterCss = 1,
		AbortPreMatch = 2,
	};

	inline constexpr PracticeExitPreMatchAction ResolvePracticeExitToPreMatchAction(
		bool exitPracticeSucceeded,
		bool needsCharPick,
		bool needsStrike,
		bool canReenterStageSelect) noexcept
	{
		if (!exitPracticeSucceeded)
			return PracticeExitPreMatchAction::AbortPreMatch;
		if (needsCharPick)
			return PracticeExitPreMatchAction::StartAfterPreMatch;
		if (needsStrike && canReenterStageSelect)
			return PracticeExitPreMatchAction::ReenterStageSelectAfterCss;
		return PracticeExitPreMatchAction::StartAfterPreMatch;
	}

	// On PreMatchOutcome::Mismatch while PracticeScene (Waiting Room) is active or staged,
	// if exitPracticeToCss() fails (e.g. BaseSnapshot restore error), callers MUST still
	// disengage gameplay rollback before clearing handover state so rollback never stays
	// armed across subsequent CSS/Room transitions.
	inline constexpr bool ShouldDisengageRollbackOnPreMatchMismatch(
		bool practiceActiveOrStaged,
		bool exitPracticeSucceeded) noexcept
	{
		return practiceActiveOrStaged && !exitPracticeSucceeded;
	}

	// Decision helper for HookLaunchMelee during PracticeScene staging/cancel races:
	// when CSS was popped for PracticeScene and the launch is aborted (either because
	// launchAllowed flipped false or because request_exit_to_css cleared awaitingPracticeLaunch
	// and armed pendingExitPracticeToCss while CSS was popping), NEVER fall through to
	// RunOriginal LaunchMelee (which would launch vanilla Melee).
	enum class LaunchMeleePracticeAction : uint8_t
	{
		LaunchPractice = 0,
		AbortAndReturnToCss = 1,
		Passthrough = 2,
	};

	inline constexpr LaunchMeleePracticeAction ResolveLaunchMeleePracticeStagingAction(
		bool wasAwaitingPractice,
		bool pendingExitPractice,
		bool isLaunchingMatch,
		bool launchAllowed,
		bool canStageGuestScene) noexcept
	{
		if (wasAwaitingPractice)
		{
			if (launchAllowed && canStageGuestScene)
				return LaunchMeleePracticeAction::LaunchPractice;
			return LaunchMeleePracticeAction::AbortAndReturnToCss;
		}
		if (pendingExitPractice && !isLaunchingMatch)
			return LaunchMeleePracticeAction::AbortAndReturnToCss;
		return LaunchMeleePracticeAction::Passthrough;
	}

	// Resolves the authoritative local fighter & wire costume for BuildSetupFromHandover / S4MS:
	// 1. If a Practice waiting-room session is active or staged (or pre-Practice stash is armed
	//    while off live CSS), prefer the stashed true pre-Practice CSS pick - NEVER the
	//    Practice-only rolled fighter that HookLaunchMelee wrote into kVaCssSelectionBlock[0].
	// 2. Otherwise, if on live CSS with a valid live CSS pick, use that live CSS pick.
	// 3. Otherwise (off live CSS without an active Practice stash), use the remembered CSS pick
	//    (or Mario 4u if unset).
	// Always canonicalizes Random (0/200) wire costumeId to the 1-bit randomCostumePrefByte.
	inline ResolvedLocalHandoverPick ResolveLocalHandoverFighterPick(
		bool inPracticeQueue,
		bool awaitingPracticeLaunch,
		bool onCssLive,
		const PrePracticeCssPickState& prePracticePick,
		bool hasLiveCssPick,
		uint8_t liveCssFighterId,
		uint8_t liveCssCostumeId,
		uint8_t rememberedFighterId,
		uint8_t rememberedCostumeId,
		uint8_t randomCostumePrefByte) noexcept
	{
		const bool practiceActiveOrStaged = NeedsPracticeExitToCss(inPracticeQueue, awaitingPracticeLaunch);
		uint8_t fid = 0xFFu;
		uint8_t rawCid = 0u;
		if ((practiceActiveOrStaged || !onCssLive) &&
		    prePracticePick.active &&
		    prePracticePick.fighterId != 0xFFu)
		{
			fid = prePracticePick.fighterId;
			rawCid = prePracticePick.costumeId;
		}
		else if (practiceActiveOrStaged)
		{
			// Defensive fallback: even if prePracticePick was not captured, NEVER trust
			// Practice-clobbered kVaCssSelectionBlock[0]; use remembered CSS pick.
			fid = (rememberedFighterId != 0xFFu) ? rememberedFighterId : 4u;
			rawCid = rememberedCostumeId;
		}
		else if (hasLiveCssPick && liveCssFighterId != 0xFFu)
		{
			fid = liveCssFighterId;
			rawCid = liveCssCostumeId;
		}
		else
		{
			fid = (rememberedFighterId != 0xFFu) ? rememberedFighterId : 4u;
			rawCid = rememberedCostumeId;
		}
		ResolvedLocalHandoverPick out{};
		out.fighterId = fid;
		out.costumeId = CanonicalizeLocalWireCostumeId(fid, rawCid, randomCostumePrefByte);
		return out;
	}

	// Record whether each active slot selected Random (0u or 200u) AND capture each Random
	// slot's full wire byte (bit 0 = costume policy, bits 1..7 = missing DLC fighter mask)
	// BEFORE ResolveRandomFighters overwrites fighterId and costumeId so SSS Hero Preview
	// cards keep showing "? / Random" and Rematches preserve each player's exact preference
	// and DLC entitlement mask across all peers.
	inline void MarkRandomPicksBeforeResolve(
		MatchSetup& setup,
		uint8_t* outRandomPickMask = nullptr,
		uint8_t* outRandomCostumePrefMask = nullptr,
		std::array<uint8_t, 8>* outRandomSlotWireBytes = nullptr) noexcept
	{
		uint8_t pickMask = 0u;
		uint8_t prefMask = 0u;
		std::array<uint8_t, 8> wireBytes{};
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			auto& p = setup.players[s];
			const bool isRand = p.active && IsRandomFighterUiOrInternalId(p.fighterId);
			p.isRandomPick = isRand;
			p.randomCostumePref = isRand ? p.costumeId : 0u;
			wireBytes[s] = p.randomCostumePref;
			if (isRand)
			{
				const uint8_t bit = static_cast<uint8_t>(1u << s);
				pickMask |= bit;
				if ((p.costumeId & 0x01u) != 0u)
					prefMask |= bit;
			}
		}
		if (outRandomPickMask)
			*outRandomPickMask = pickMask;
		if (outRandomCostumePrefMask)
			*outRandomCostumePrefMask = prefMask;
		if (outRandomSlotWireBytes)
			*outRandomSlotWireBytes = wireBytes;
	}

	// Restores Random fighter ID (200u) and each Random slot's full wire byte (costume policy
	// + 7-bit missing DLC fighter mask) from the captured rematch state.
	inline void RestoreRandomPicksForRematch(
		MatchSetup& setup,
		uint8_t randomPickMask,
		uint8_t randomCostumePrefMask,
		const std::array<uint8_t, 8>* randomSlotWireBytes = nullptr) noexcept
	{
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			auto& p = setup.players[s];
			const uint8_t bit = static_cast<uint8_t>(1u << s);
			if (!p.active || (randomPickMask & bit) == 0u)
				continue;
			p.fighterId = 200u;
			p.costumeId = (randomSlotWireBytes != nullptr)
				? (*randomSlotWireBytes)[s]
				: (((randomCostumePrefMask & bit) != 0u) ? 1u : 0u);
			p.isRandomPick = true;
			p.randomCostumePref = p.costumeId;
		}
	}

	// S4MS pre-match Random resolution policy:
	// - CanonicalizeBlindPick: Ranked Game 1 Blind Pick masks all slots symmetrically.
	// - DeferRoomCharPick: 2P-4P Room S4CP negotiation keeps pre-locked Random fighterId (0/200)
	//   and 1-bit costume policy byte intact through S4SK so ALL slots resolve together once at
	//   S4CP finish (preserving anti-ditto and g_randomPickMask / g_randomCostumePrefMask).
	// - ResolveRandomNow: normal S4MS path resolves Random picks immediately before S4SK.
	enum class S4msPreMatchSetupAction : uint8_t
	{
		ResolveRandomNow = 0,
		CanonicalizeBlindPick = 1,
		DeferRoomCharPick = 2,
	};

	inline constexpr S4msPreMatchSetupAction DecideS4msPreMatchSetupAction(
		bool enableCharPick,
		bool needRoomCharPick) noexcept
	{
		if (enableCharPick)
			return S4msPreMatchSetupAction::CanonicalizeBlindPick;
		if (needRoomCharPick)
			return S4msPreMatchSetupAction::DeferRoomCharPick;
		return S4msPreMatchSetupAction::ResolveRandomNow;
	}

	// Captures or preserves per-slot Random pick & 1-bit costume preference masks for RequestMatchLaunch:
	// - When any active slot is unresolved Random (0/200), stamps isRandomPick/randomCostumePref via
	//   MarkRandomPicksBeforeResolve and returns true so caller runs ResolveRandomFighters.
	// - When all active slots are already concrete, preserves pre-marked isRandomPick/randomCostumePref
	//   carried from S4MS/S4CP/SSS into the output masks and clears stale masks to 0 for explicit setups.
	inline bool PrepareRequestMatchLaunchRandomState(
		MatchSetup& setup,
		uint8_t& outRandomPickMask,
		uint8_t& outRandomCostumePrefMask,
		std::array<uint8_t, 8>* outRandomSlotWireBytes = nullptr) noexcept
	{
		bool hasUnresolvedRandom = false;
		for (const auto& p : setup.players)
		{
			if (p.active && IsRandomFighterUiOrInternalId(p.fighterId))
			{
				hasUnresolvedRandom = true;
				break;
			}
		}
		if (hasUnresolvedRandom)
		{
			MarkRandomPicksBeforeResolve(setup, &outRandomPickMask, &outRandomCostumePrefMask, outRandomSlotWireBytes);
			return true;
		}
		uint8_t pickMask = 0u;
		uint8_t prefMask = 0u;
		std::array<uint8_t, 8> wireBytes{};
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			const auto& p = setup.players[s];
			if (!p.active || !p.isRandomPick)
				continue;
			const uint8_t bit = static_cast<uint8_t>(1u << s);
			pickMask |= bit;
			wireBytes[s] = p.randomCostumePref;
			if ((p.randomCostumePref & 0x01u) != 0u)
				prefMask |= bit;
		}
		outRandomPickMask = pickMask;
		outRandomCostumePrefMask = prefMask;
		if (outRandomSlotWireBytes)
			*outRandomSlotWireBytes = wireBytes;
		return false;
	}

	// Builds the monotonic (session_id, game_counter) resolve context for Salty Runback:
	// - Offline (startNetSession == false): keeps Game 1's original "launch-<seed>" session key
	//   and advances monotonically 1, 2, 3, ... via saltyRunbackCount.
	// - Online (startNetSession == true): routes through shared build_random_fighter_resolve_context
	//   with (inRoom, roomMatchSeq, roomBestOf) so Room sets never collide with earlier match indices.
	inline void BuildSaltyRunbackRandomResolveContext(
		bool startNetSession,
		std::string_view activeMatchId,
		std::string_view offlineLaunchSessionId,
		uint32_t activeGameNumber,
		uint32_t saltyRunbackCount,
		bool inRoom,
		uint16_t roomMatchSeq,
		uint8_t roomBestOf,
		std::string& outContext,
		uint32_t& outGameCounter)
	{
		if (!startNetSession)
		{
			if (!offlineLaunchSessionId.empty())
				outContext.assign(offlineLaunchSessionId.data(), offlineLaunchSessionId.size());
			else if (!activeMatchId.empty())
				outContext.assign(activeMatchId.data(), activeMatchId.size());
			else
				outContext = "smash4-match";
			outGameCounter = saltyRunbackCount;
			return;
		}
		const std::string_view matchId = !activeMatchId.empty()
			? activeMatchId
			: std::string_view("smash4-match");
		const uint32_t effActiveGameNum = std::max<uint32_t>(activeGameNumber, saltyRunbackCount);
		smash4_online::build_random_fighter_resolve_context(
			matchId,
			/*is_rematch=*/false,
			/*paired_rematch_count=*/0u,
			/*char_pick_winner_slot=*/0,
			effActiveGameNum,
			inRoom,
			roomMatchSeq,
			outContext,
			outGameCounter,
			roomBestOf);
	}

	// Pure, cross-peer deterministic retail-parity Random fighter & costume resolver backed by
	// shared smash4_online::resolve_random_fighters_for_match (Marsaglia Xorshift128 no-repeat
	// session deck + retail anti-ditto across all active slots + per-slot costume policy).
	inline void ResolveRandomFightersPure(
		MatchSetup& setup,
		std::string_view matchContext,
		uint32_t gameCounter,
		bool includeDlc,
		smash4_online::FighterCostumeCountFn costumeCountFn = nullptr,
		std::optional<smash4_online::RandomCostumePolicy> forcedCostumePolicy = std::nullopt) noexcept
	{
		const auto roster = smash4_online::eligible_random_fighter_roster(includeDlc);
		std::array<smash4_online::RandomFighterSlotState, 8> slots{};
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			slots[s].active = setup.players[s].active;
			slots[s].fighter_id = setup.players[s].fighterId;
			slots[s].costume_id = setup.players[s].costumeId;
		}
		(void)smash4_online::resolve_random_fighters_for_match(
			matchContext, gameCounter, slots, roster, costumeCountFn, forcedCostumePolicy);
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			if (!slots[s].was_resolved)
				continue;
			setup.players[s].fighterId = slots[s].fighter_id;
			setup.players[s].costumeId = slots[s].costume_id;
		}
	}

	inline constexpr bool ShouldShowSssCardAsRandom(const PlayerSetup& ps) noexcept
	{
		return ps.isRandomPick || IsRandomFighterUiOrInternalId(ps.fighterId) || ps.fighterId == 0xFFu;
	}

	struct CharPickTimeoutDecision
	{
		bool shouldAutoLockLocal = false;
		bool shouldTimeoutPeer = false;
	};

	// Authoritative Ranked CharPick timeout & auto-lock evaluator:
	// - Loser NEVER auto-locks while waiting on Winner in Game 2+; if Winner stalls past 45s+3s+15s,
	//   Loser triggers peerTimedOut directly.
	// - Active picker auto-locks at 45s + 3s grace; locked player times out stalled peer at 45s + 3s + 15s.
	inline constexpr CharPickTimeoutDecision EvaluateCharPickTimeout(
		bool isRematch,
		int winnerSlot,
		int localSlot,
		bool myLocked,
		bool peerLocked,
		int64_t elapsedPastDeadlineSec) noexcept
	{
		CharPickTimeoutDecision d{};
		if (isRematch || (myLocked && peerLocked))
			return d;
		const bool loserWaitingOnWinner = (winnerSlot >= 0 && localSlot != winnerSlot && !peerLocked);
		if (loserWaitingOnWinner)
		{
			if (elapsedPastDeadlineSec >= static_cast<int64_t>(kCharPickGraceSeconds + kCharPickWaitTimeoutSeconds))
				d.shouldTimeoutPeer = true;
			return d;
		}
		if (!myLocked && elapsedPastDeadlineSec >= static_cast<int64_t>(kCharPickGraceSeconds))
			d.shouldAutoLockLocal = true;
		if (myLocked && !peerLocked &&
		    elapsedPastDeadlineSec >= static_cast<int64_t>(kCharPickGraceSeconds + kCharPickWaitTimeoutSeconds))
			d.shouldTimeoutPeer = true;
		return d;
	}

	// Ranked CharPick peer stall/AFK timeout is ALWAYS a rated abandon (early=false), never a free early void.
	inline constexpr bool RankedCharPickPeerTimeoutEarlyFlag() noexcept
	{
		return false;
	}

	// Accurate CharPick turn telemetry: Game 1 returns localSlot; Game 2+ returns winnerSlot until
	// Winner locks, then cleanly flips to (1 - winnerSlot) for Loser's counterpick turn.
	inline constexpr int ComputeCharPickTurnSlot(
		bool active,
		int winnerSlot,
		int localSlot,
		bool myLocked,
		bool peerLocked) noexcept
	{
		if (!active)
			return -1;
		if (winnerSlot < 0)
			return localSlot;
		const bool winnerLocked = (localSlot == winnerSlot) ? myLocked : peerLocked;
		return winnerLocked ? (1 - winnerSlot) : winnerSlot;
	}

	// Minimum live CSS update frames (with at least one completed swap/frame boundary)
	// before Ranked Game 1 Blind Pick commits RankedOnStageSelect() (beforeStageSelect=false)
	// and reveals the opponent's name. Guarantees zero opponent-name dodge window prior to
	// the rated boundary while ensuring any pre-CSS-presentation freeze reports
	// beforeStageSelect=true (clean Elo-voided termination).
	inline constexpr uint32_t kRankedCharPickCommitMinCssFrames = 5u;

	inline constexpr bool ShouldCommitRankedCharPickRatedBoundary(
		bool charPickActive,
		bool isRankedMode,
		bool alreadyCommitted,
		bool onCssLive,
		uint32_t cssUpdateFrame,
		uint32_t armCssFrame,
		uint64_t bootSwapCount,
		uint64_t armBootSwap) noexcept
	{
		if (!charPickActive || !isRankedMode || alreadyCommitted || !onCssLive)
			return false;
		if (bootSwapCount <= armBootSwap)
			return false;
		if (cssUpdateFrame < kRankedCharPickCommitMinCssFrames)
			return false;
		const uint32_t cssDelta = (cssUpdateFrame >= armCssFrame)
			? (cssUpdateFrame - armCssFrame)
			: cssUpdateFrame;
		return cssDelta >= kRankedCharPickCommitMinCssFrames;
	}

	inline constexpr bool ShouldMaskRankedCharPickPeerName(
		bool charPickActive,
		bool isRankedMode,
		bool ratedBoundaryCommitted) noexcept
	{
		return charPickActive && isRankedMode && !ratedBoundaryCommitted;
	}

	inline std::string ResolveMaskedRankedPeerName(
		bool rankedMode,
		bool blindEnabled,
		std::string_view rawName,
		std::string_view fallback = "opponent")
	{
		if (rankedMode && blindEnabled)
			return "????";
		if (!rawName.empty())
			return std::string(rawName);
		return std::string(fallback);
	}

	inline int ComputeCharPickSecondsLeft(
		std::chrono::steady_clock::time_point now,
		std::chrono::steady_clock::time_point deadline) noexcept
	{
		if (deadline.time_since_epoch().count() <= 0)
			return 0;
		const auto rem = std::chrono::duration_cast<std::chrono::seconds>(deadline - now).count();
		return static_cast<int>(std::clamp<long long>(rem, 0, kCharPickSeconds));
	}

	inline constexpr bool ShouldRefreshCssCharPickMsbt(
		bool charPickActive,
		bool pairedRematchActive,
		bool transientErrActive,
		int currentSecondsLeft,
		int lastRenderedSecondsLeft) noexcept
	{
		if (!charPickActive || pairedRematchActive || transientErrActive)
			return false;
		return currentSecondsLeft != lastRenderedSecondsLeft;
	}

	inline constexpr int ResolveCanonicalCharPickDisplaySeconds(
		bool onOnlineCss,
		bool charPickActive,
		bool pairedRematchActive,
		int liveSecondsLeft,
		int lastCssRenderedSecondsLeft) noexcept
	{
		if (!charPickActive)
			return 0;
		const int liveClamped = std::clamp(liveSecondsLeft, 0, kCharPickSeconds);
		if (onOnlineCss && !pairedRematchActive && lastCssRenderedSecondsLeft >= 0)
		{
			const int renderedClamped = std::clamp(lastCssRenderedSecondsLeft, 0, kCharPickSeconds);
			const int diff = (renderedClamped >= liveClamped)
				? (renderedClamped - liveClamped)
				: (liveClamped - renderedClamped);
			if (diff <= 1)
				return renderedClamped;
		}
		return liveClamped;
	}

	// Plain-ASCII Smash 4 Wii U stage display names (matching USA v304 UI stage IDs)
	// for Game 2+ Ranked/Room CharPick status bar and top-right header pill.
	inline std::string Smash4StageDisplayName(uint8_t stageId, uint8_t stageForm = 0u)
	{
		const char* base = nullptr;
		switch (stageId)
		{
		case 1:  base = "Battlefield"; break;
		case 2:  base = "Final Destination"; break;
		case 3:  base = "Mario Galaxy"; break;
		case 4:  base = "Mushroom Kingdom U"; break;
		case 5:  base = "Mario Circuit"; break;
		case 6:  base = "Luigi's Mansion"; break;
		case 7:  base = "Delfino Plaza"; break;
		case 8:  base = "Mario Circuit (Brawl)"; break;
		case 9:  base = "Jungle Hijinxs"; break;
		case 10: base = "Kongo Jungle 64"; break;
		case 11: base = "Skyloft"; break;
		case 12: base = "Bridge of Eldin"; break;
		case 13: base = "Pyrosphere"; break;
		case 14: base = "Norfair"; break;
		case 15: base = "Woolly World"; break;
		case 16: base = "Yoshi's Island"; break;
		case 17: base = "Great Cave Offensive"; break;
		case 18: base = "Halberd"; break;
		case 19: base = "Orbital Gate Assault"; break;
		case 20: base = "Lylat Cruise"; break;
		case 21: base = "Kalos Pokemon League"; break;
		case 22: base = "Pokemon Stadium 2"; break;
		case 23: base = "Port Town Aero Dive"; break;
		case 24: base = "Garden of Hope"; break;
		case 25: base = "Coliseum"; break;
		case 26: base = "Castle Siege"; break;
		case 27: base = "Gamer"; break;
		case 28: base = "Onett"; break;
		case 29: base = "Town & City"; break;
		case 30: base = "Smashville"; break;
		case 31: base = "Palutena's Temple"; break;
		case 32: base = "Skyworld"; break;
		case 33: base = "Wuhu Island"; break;
		case 34: base = "Pilotwings"; break;
		case 35: base = "Wii Fit Studio"; break;
		case 36: base = "Boxing Ring"; break;
		case 37: base = "Gaur Plain"; break;
		case 38: base = "Temple"; break;
		case 39: base = "Duck Hunt"; break;
		case 40: base = "Wrecking Crew"; break;
		case 41: base = "75 m"; break;
		case 42: base = "Flat Zone X"; break;
		case 43: base = "Wily Castle"; break;
		case 44: base = "PAC-LAND"; break;
		case 45: base = "Windy Hill Zone"; break;
		case 46: base = "Miiverse"; break;
		case 47: base = "Big Battlefield"; break;
		case 48: base = "Dream Land 64"; break;
		case 49: base = "Suzaku Castle"; break;
		case 50: base = "Peach's Castle 64"; break;
		case 51: base = "Hyrule Castle 64"; break;
		case 52: base = "Super Mario Maker"; break;
		case 53: base = "Pirate Ship"; break;
		case 54: base = "Midgar"; break;
		case 55: base = "Umbra Clock Tower"; break;
		default: return {};
		}
		std::string out(base);
		if (stageForm != 0u && stageId != 2u)
			out += " [O]";
		return out;
	}

	// Compact plain-ASCII stage label sized to fit cleanly inside top-right btn_07 pill
	// alongside " (45)" without truncation.
	inline std::string Smash4StageHeaderName(uint8_t stageId, uint8_t stageForm = 0u)
	{
		const char* base = nullptr;
		switch (stageId)
		{
		case 1:  base = "Battlefield"; break;
		case 2:  base = "Final Dest."; break;
		case 3:  base = "Mario Galaxy"; break;
		case 7:  base = "Delfino Plaza"; break;
		case 10: base = "Kongo 64"; break;
		case 11: base = "Skyloft"; break;
		case 16: base = "Yoshi's Isl."; break;
		case 18: base = "Halberd"; break;
		case 20: base = "Lylat Cruise"; break;
		case 21: base = "Kalos"; break;
		case 22: base = "Stadium 2"; break;
		case 26: base = "Castle Siege"; break;
		case 29: base = "Town & City"; break;
		case 30: base = "Smashville"; break;
		case 31: base = "Palutena"; break;
		case 33: base = "Wuhu Island"; break;
		case 39: base = "Duck Hunt"; break;
		case 41: base = "75 m"; break;
		case 43: base = "Wily Castle"; break;
		case 46: base = "Miiverse"; break;
		case 48: base = "Dream Land"; break;
		case 49: base = "Suzaku"; break;
		case 54: base = "Midgar"; break;
		case 55: base = "Umbra Clock"; break;
		default:
		{
			std::string full = Smash4StageDisplayName(stageId, 0u);
			if (full.empty())
				return {};
			if (full.size() > 13u)
				full = full.substr(0u, 12u) + ".";
			if (stageForm != 0u && stageId != 2u)
				full += " [O]";
			return full;
		}
		}
		std::string out(base);
		if (stageForm != 0u && stageId != 2u)
			out += " [O]";
		return out;
	}

	inline std::string FormatCharPickHeaderLine2(
		bool myLocked,
		int winnerSlot,
		int localSlot,
		bool peerLocked,
		int secs,
		std::string_view decidedStageHeaderName = {})
	{
		const int clampedSecs = std::clamp(secs, 0, kCharPickSeconds);
		const std::string suffix = " (" + std::to_string(clampedSecs) + ")";
		if (winnerSlot < 0)
			return (myLocked ? "Waiting" : "Blind Pick") + suffix;
		if (!decidedStageHeaderName.empty())
			return std::string(decidedStageHeaderName) + suffix;
		if (myLocked)
			return "Waiting" + suffix;
		if (localSlot == winnerSlot)
			return "Pick Fighter" + suffix;
		if (!peerLocked)
			return "Waiting" + suffix;
		return "Counterpick" + suffix;
	}

	// BrawlOnline-exact (GameSetup.cpp:1308-1365) Ranked / Room CharPick status copy
	// adapted cleanly for Smash 4 stage-first (zero "You won" set-win confusion, plain ASCII).
	inline std::string FormatRankedCharPickStatusStrip(
		int winnerSlot,
		int localSlot,
		bool myLocked,
		bool peerLocked,
		uint8_t peerFighterId,
		std::string_view shownPeerName,
		int secs,
		std::string_view decidedStageName = {},
		bool isDoubles = false,
		uint8_t peerCostumeId = 0u)
	{
		const int clampedSecs = std::clamp(secs, 0, kCharPickSeconds);
		const std::string suffix = " (" + std::to_string(clampedSecs) + ")";
		const bool hasName = !shownPeerName.empty();
		const std::string opp(shownPeerName);
		const char* oppPrefix = isDoubles ? "Opponents" : "Opponent";

		// Game 1 Blind Pick
		if (winnerSlot < 0)
		{
			const char* action = myLocked ? "Waiting" : "Press START";
			if (hasName)
				return std::string(oppPrefix) + ": " + opp + " - " + action + suffix;
			return std::string(oppPrefix) + " found - " + action + suffix;
		}

		// Game 2+ Winner Pick (1st) and Loser Counterpick (2nd)
		if (localSlot == winnerSlot)
		{
			if (!myLocked)
			{
				if (!decidedStageName.empty())
					return std::string(decidedStageName) + " - Press START to lock in" + suffix;
				return std::string("Press START to lock in") + suffix;
			}
			const std::string who = hasName ? opp : std::string(oppPrefix);
			return who + (isDoubles ? " are picking" : " is picking") + suffix;
		}

		// Loser side
		if (!peerLocked)
		{
			const std::string who = hasName ? opp : std::string(oppPrefix);
			return who + (isDoubles ? " are picking, then you" : " is picking, then you") + suffix;
		}
		if (myLocked)
		{
			if (hasName)
				return std::string(oppPrefix) + ": " + opp + " - Waiting" + suffix;
			return std::string(oppPrefix) + " found - Waiting" + suffix;
		}
		if (isDoubles)
			return std::string("Your turn: they locked in") + suffix;
		const char* fighterLbl = IsRandomFighterUiOrInternalId(peerFighterId)
			? "Random"
			: CanonicalSmash4FighterNameWithCostume(peerFighterId, peerCostumeId);
		const std::string who = hasName ? opp : std::string("Opponent");
		return "Your turn: " + who + " picked " + std::string(fighterLbl) + suffix;
	}

	// Clearance below the native CSS top-left circular "B Go Back (Hold)" corner icon so
	// collapsed "> Chat (T)" (and expanded chat) sits cleanly in the upper-left corner with
	// zero icon overlap and never drops down to ~31% height over CSS rows 3-5 or the P1 card:
	// - Vanilla Smash 4 CSS: ~11.4% safeH (~123px at 1080p, clear breathing room below "(Hold)" at ~108px, left of Row 1).
	// - 4xM compact CSS: centered in the dark band strictly under the back arrow and above Row 1 (~9.0% safeH).
	inline float ComputeCssChatTopOffsetPx(float safeH, bool compact4xmCss = false) noexcept
	{
		if (!std::isfinite(safeH) || safeH <= 0.0f)
			return 0.0f;
		return std::round(safeH * (compact4xmCss ? 0.090f : 0.114f));
	}

	// Gate Stage Select cursor reticles cleanly:
	// 1. Whenever a Linked-Stage Fold-Out Drawer is open, hide ALL background SSS cursor tokens so
	//    neither P1 nor P2 bleeds on top of the drawer's variant cards.
	// 2. During turn-based Ranked SSS, hide idle non-turn cursors so a parked opponent reticle never
	//    obscures stage cards or mDSR/BANNED badges (matching native cursor visibility).
	inline constexpr bool ShouldRenderSssCursorReticle(
		bool drawerOpen,
		bool rankedModal,
		bool isLocal,
		bool isActiveTurn) noexcept
	{
		(void)isLocal;
		if (drawerOpen)
			return false;
		if (rankedModal && !isActiveTurn)
			return false;
		return true;
	}

	// Sync native READY TO FIGHT! banner visibility without 20-frame (~333ms) suppression lag:
	// hiding an unwanted banner executes immediately on Frame 1+, while showing a newly placed coin
	// waits for CSS intro settle (frame 20+) so intro animation never glitches.
	inline constexpr bool ShouldSyncCssReadyBannerNow(
		bool wantBanner,
		bool bannerShownNow,
		uint32_t cssFrame) noexcept
	{
		if (!wantBanner)
			return bannerShownNow || cssFrame == 1u;
		return (wantBanner != bannerShownNow) && cssFrame >= 20u;
	}

	// Cover brief automated CSS -> StageSelectScene pass-throughs (e.g. Bo3 Game 1 -> Game 2 Ban)
	// with a clean matte dark curtain across the entire transition (including after Smash4MatchHooks:385
	// exchanges g_pendingEnterStageSelect to false while g_inOnlineStageStrike is true and CSS is
	// still exiting!) until BOTH StageSelectScene has mounted AND CharacterSelectNormalScene has exited.
	inline constexpr bool ShouldShowBo3SssPassThroughCurtain(
		State st,
		bool pendingReenterSss,
		bool pendingEnterSss,
		bool inOnlineSss,
		bool sssSceneMounted,
		bool onCssLive,
		bool charPickActive,
		bool pairedRematchActive,
		bool enterTransitionTimedOut = false) noexcept
	{
		if (st == State::InMatchRollback || st == State::ViewingResults ||
		    charPickActive || pairedRematchActive || enterTransitionTimedOut)
			return false;
		if (pendingReenterSss)
			return true;
		if ((pendingEnterSss || inOnlineSss) && (!sssSceneMounted || onCssLive))
			return true;
		return false;
	}

	// Single source of truth for CSS Lumen intro re-sync checkpoints (initial frame + post-chara_base intro).
	inline constexpr bool IsCssIntroSettleCheckpoint(uint32_t cssFrame) noexcept
	{
		return cssFrame == 1u || cssFrame == 20u || cssFrame == 45u;
	}

	// Show native 1v1 P2 opponent fighter card on CSS when paired in Unranked/Direct rematch OR
	// during Ranked Bo3 Game 2+ CharPick once the winner has locked their fighter.
	inline constexpr bool ShouldShow1v1CssOpponentCard(
		bool pairedRematchActive,
		bool charPickActive,
		int charPickWinnerSlot,
		bool charPickPeerLocked,
		uint8_t charPickPeerFighter) noexcept
	{
		if (pairedRematchActive)
			return true;
		return charPickActive && charPickWinnerSlot >= 0 &&
		       charPickPeerLocked && charPickPeerFighter != 0xFFu;
	}

	// On Ranked CharPick timeout auto-lock, prefer live placed coin -> previous game fighter -> remembered -> Mario.
	inline constexpr uint8_t ResolveCharPickAutoLockFighter(
		bool coinPlaced,
		uint8_t liveFid,
		uint8_t prevMatchFid,
		uint8_t rememberedFid) noexcept
	{
		if (coinPlaced && liveFid != 0xFFu)
			return liveFid;
		if (prevMatchFid != 0xFFu)
			return prevMatchFid;
		if (rememberedFid != 0xFFu)
			return rememberedFid;
		return 4u;
	}

	// Derive a deterministic, peer-identical per-game seed for Ranked Bo3 Game 2+ so each game
	// gets its own fresh PRNG & Animal Crossing time-of-day without reusing Game 1's exact seed.
	inline constexpr uint64_t ComputeBo3NextGameMatchSeed(
		uint64_t baseSeed,
		uint32_t gameNum,
		uint8_t stageId,
		uint8_t stageForm) noexcept
	{
		uint64_t x = baseSeed ^ (static_cast<uint64_t>(gameNum) * 0x9E3779B97F4A7C15ULL) ^
		             (static_cast<uint64_t>(stageId) << 16u) ^ (static_cast<uint64_t>(stageForm) << 24u) ^
		             0x424F3347414D4532ULL;
		x ^= x >> 30u;
		x *= 0xBF58476D1CE4E5B9ULL;
		x ^= x >> 27u;
		x *= 0x94D049BB133111EBULL;
		x ^= x >> 31u;
		return (x != 0ull) ? x : 0x534D345355533330ULL;
	}

	// Defer PracticeScene waiting-room staging until SM4M QueueAck(status=ok, ticket>0) arrives
	// so immediate server rejections (cooldown/ban/auth/maintenance) keep the player on CSS with
	// their character placed and display the actual server rejection cleanly.
	inline constexpr bool ShouldStagePracticeWaitingRoom(
		bool awaitingPracticeQueueAck,
		BrawlOnlineCore::SearchState coreState,
		int ticketCount) noexcept
	{
		return awaitingPracticeQueueAck &&
		       coreState == BrawlOnlineCore::SearchState::Matchmaking &&
		       ticketCount > 0;
	}

	// Never let a generic "Select your character first" prompt overwrite an active server
	// rejection / cooldown notice still displayed on CSS.
	inline bool ShouldPreserveActiveRejectionOverSelectCharError(
		bool hasActiveTransientError,
		std::string_view activeError) noexcept
	{
		if (!hasActiveTransientError || activeError.empty())
			return false;
		return activeError != "Select your character first";
	}

	inline constexpr bool CanCancelSearchingOnCssStartPress(
		int64_t elapsedSinceSearchStartMs,
		bool startEdgePress) noexcept
	{
		return startEdgePress && (elapsedSinceSearchStartMs >= kCssSearchingStartCancelDebounceMs);
	}

	struct CanonicalSourceEdgeStep
	{
		uint32_t edgePress = 0u;
		uint32_t edgeRelease = 0u;
		uint32_t dirStep = 0u;
		bool consumedReset = false;
	};

	// Advances per-source button/direction edge state on a new frame.
	// When resetEdgesPending is true (e.g. modal opened or CSS locked into Searching),
	// latches prevHold=hold and prevDir=dirNow with ZERO edgePress/edgeRelease/dirStep
	// so neither held buttons (cross-source START) nor unheld buttons (fake B/ZR release)
	// can misfire on the state transition.
	inline CanonicalSourceEdgeStep StepCanonicalSourceInputEdges(
		uint32_t hold,
		uint32_t dirNow,
		bool resetEdgesPending,
		uint32_t& prevHold,
		uint32_t& prevDir,
		int& dirHoldFrames) noexcept
	{
		CanonicalSourceEdgeStep out{};
		if (resetEdgesPending)
		{
			prevHold = hold;
			prevDir = dirNow;
			dirHoldFrames = 0;
			out.consumedReset = true;
			return out;
		}
		out.edgePress = hold & ~prevHold;
		out.edgeRelease = ~hold & prevHold;
		prevHold = hold;

		if (dirNow == 0u)
		{
			prevDir = 0u;
			dirHoldFrames = 0;
		}
		else if (dirNow != prevDir)
		{
			out.dirStep = dirNow;
			prevDir = dirNow;
			dirHoldFrames = 0;
		}
		else
		{
			++dirHoldFrames;
			if (dirHoldFrames >= 18 && ((dirHoldFrames - 18) % 5 == 0))
				out.dirStep = dirNow;
		}
		return out;
	}

	// Nominal 60Hz modal directional auto-repeat pacing (300ms initial delay, 83.3ms repeat).
	// Keeps modal navigation (With Friends, Keypad, Room Rules, Room Bar) identical across
	// 60/120/144/180/240/360+ FPS menus so a normal 140ms stick tilt always steps exactly once.
	inline constexpr int64_t kModalDirRepeatTickPeriodUs = 16666;
	inline constexpr int kModalDirRepeatInitialTicks = 18;
	inline constexpr int kModalDirRepeatStepTicks = 5;

	inline CanonicalSourceEdgeStep StepCanonicalSourceInputEdgesTimed(
		uint32_t hold,
		uint32_t dirNow,
		bool resetEdgesPending,
		int64_t nowUs,
		uint32_t& prevHold,
		uint32_t& prevDir,
		int& dirHoldTicks,
		int64_t& dirLastTickUs) noexcept
	{
		CanonicalSourceEdgeStep out{};
		if (resetEdgesPending)
		{
			prevHold = hold;
			prevDir = dirNow;
			dirHoldTicks = 0;
			dirLastTickUs = -1;
			out.consumedReset = true;
			return out;
		}
		out.edgePress = hold & ~prevHold;
		out.edgeRelease = ~hold & prevHold;
		prevHold = hold;

		if (dirNow == 0u)
		{
			prevDir = 0u;
			dirHoldTicks = 0;
			dirLastTickUs = -1;
		}
		else if (dirNow != prevDir)
		{
			out.dirStep = dirNow;
			prevDir = dirNow;
			dirHoldTicks = 0;
			dirLastTickUs = nowUs;
		}
		else
		{
			if (dirLastTickUs < 0 || nowUs < dirLastTickUs)
			{
				dirLastTickUs = nowUs;
				return out;
			}
			const int64_t elapsedUs = nowUs - dirLastTickUs;
			if (elapsedUs >= kModalDirRepeatTickPeriodUs)
			{
				const int ticks = static_cast<int>(
					std::min<int64_t>(elapsedUs / kModalDirRepeatTickPeriodUs, 4));
				dirLastTickUs += static_cast<int64_t>(ticks) * kModalDirRepeatTickPeriodUs;
				if ((nowUs - dirLastTickUs) >= kModalDirRepeatTickPeriodUs)
					dirLastTickUs = nowUs;
				for (int t = 0; t < ticks; ++t)
				{
					++dirHoldTicks;
					if (dirHoldTicks >= kModalDirRepeatInitialTicks &&
					    ((dirHoldTicks - kModalDirRepeatInitialTicks) % kModalDirRepeatStepTicks == 0))
					{
						out.dirStep = dirNow;
					}
				}
			}
		}
		return out;
	}

	// Suppresses duplicate modal dirStep/edgePress events when Cemu's
	// GameCubeAdapterMapControllers=true mirrors one physical/virtual controller
	// onto both VPAD (srcIdx=0) and GameCube/HPAD (srcIdx=2) on the same frame
	// or across an adjacent swap boundary (< 25ms).
	inline constexpr int64_t kModalCrossSourceDedupUs = 25000;

	struct ModalInputCrossSourceDeduper
	{
		uint32_t lastDirBits = 0u;
		uint32_t lastDirSrcIdx = UINT32_MAX;
		uint64_t lastDirBootFrame = UINT64_MAX;
		int64_t lastDirNowUs = -1;

		uint32_t lastPressBits = 0u;
		uint32_t lastPressSrcIdx = UINT32_MAX;
		uint64_t lastPressBootFrame = UINT64_MAX;
		int64_t lastPressNowUs = -1;

		void Reset() noexcept
		{
			lastDirBits = 0u;
			lastDirSrcIdx = UINT32_MAX;
			lastDirBootFrame = UINT64_MAX;
			lastDirNowUs = -1;
			lastPressBits = 0u;
			lastPressSrcIdx = UINT32_MAX;
			lastPressBootFrame = UINT64_MAX;
			lastPressNowUs = -1;
		}

		void Filter(uint32_t srcIdx,
		            uint64_t bootFrame,
		            int64_t nowUs,
		            uint32_t& dirStep,
		            uint32_t& edgePress) noexcept
		{
			auto isCrossSourceWindow = [&](uint32_t prevSrc, uint64_t prevFrame, int64_t prevUs) noexcept -> bool {
				if (prevSrc == UINT32_MAX || prevSrc == srcIdx)
					return false;
				if (prevFrame == bootFrame)
					return true;
				if (prevUs >= 0 && nowUs >= prevUs && (nowUs - prevUs) < kModalCrossSourceDedupUs)
					return true;
				return false;
			};

			if (dirStep != 0u)
			{
				if (isCrossSourceWindow(lastDirSrcIdx, lastDirBootFrame, lastDirNowUs))
					dirStep &= ~lastDirBits;
				if (dirStep != 0u)
				{
					lastDirBits = dirStep;
					lastDirSrcIdx = srcIdx;
					lastDirBootFrame = bootFrame;
					lastDirNowUs = nowUs;
				}
			}

			if (edgePress != 0u)
			{
				if (isCrossSourceWindow(lastPressSrcIdx, lastPressBootFrame, lastPressNowUs))
					edgePress &= ~lastPressBits;
				if (edgePress != 0u)
				{
					lastPressBits = edgePress;
					lastPressSrcIdx = srcIdx;
					lastPressBootFrame = bootFrame;
					lastPressNowUs = nowUs;
				}
			}
		}
	};

	// Filters closed->open Mii Specials picker trigger bits (D-Pad shortcut and badge-hovered A)
	// through the shared cross-source deduper so mirrored controllers (e.g. VPAD + GC on the same
	// frame or within 25ms) cannot open on Source A and immediately close or cycle on Source B,
	// nor re-open on the exact frame Source A closed the picker. Non-trigger CSS buttons are never
	// recorded in the deduper so normal CSS clicks remain completely unaffected.
	inline uint32_t FilterCssMiiSpecialsClosedOpenTrigger(
		ModalInputCrossSourceDeduper& deduper,
		uint32_t srcIdx,
		uint64_t bootFrame,
		int64_t nowUs,
		bool cursorOverBadge,
		uint32_t edgePress,
		uint32_t dirStep,
		bool useAllFighterEditor = false) noexcept
	{
		const uint32_t openTriggerMask =
			ResolveCssLoadoutClosedOpenTriggerMask(useAllFighterEditor, cursorOverBadge);
		uint32_t filteredPress = edgePress & openTriggerMask;
		if (filteredPress == 0u)
			return 0u;
		uint32_t filteredDir = (!useAllFighterEditor && (filteredPress & kCssMiiPickerDpadMask) != 0u)
			? (dirStep & kCssMiiPickerDpadMask)
			: 0u;
		deduper.Filter(srcIdx, bootFrame, nowUs, filteredDir, filteredPress);
		return filteredPress;
	}

	struct CssHoldZClock
	{
		int64_t lastTickUs = -1;
		bool prevRawZHeld = false;

		void Reset() noexcept
		{
			lastTickUs = -1;
			prevRawZHeld = false;
		}

		// Paces Hold-Z / short-Z accumulation and synthetic pulse delivery to at most nominal
		// 60Hz (16.67ms/tick) with a phase accumulator (zero quantization drift at 120/144/180Hz)
		// while immediately stepping on Z press/release or combo-cancel when no pulse is in flight.
		bool ShouldStep(bool newBootFrame, bool rawZHeld, bool rawOtherHeld, bool pulseActive, int64_t nowUs) noexcept
		{
			if (!newBootFrame)
				return false;
			auto advanceAccum = [&]() noexcept -> bool {
				if (lastTickUs < 0 || nowUs < lastTickUs)
				{
					lastTickUs = nowUs;
					return true;
				}
				if ((nowUs - lastTickUs) >= kCssHoldZTickPeriodUs)
				{
					lastTickUs += kCssHoldZTickPeriodUs;
					if ((nowUs - lastTickUs) >= kCssHoldZTickPeriodUs)
						lastTickUs = nowUs;
					return true;
				}
				return false;
			};
			const bool edgeChanged = (rawZHeld != prevRawZHeld);
			prevRawZHeld = rawZHeld;
			if (pulseActive)
				return advanceAccum();
			if (edgeChanged || (rawZHeld && rawOtherHeld))
			{
				lastTickUs = nowUs;
				return true;
			}
			if (!rawZHeld)
			{
				lastTickUs = -1;
				return true;
			}
			return advanceAccum();
		}
	};

	// Maps raw Hold-Z progress (0..1 over 0..kCssDisconnectHoldFrames) onto the crimson hold-bar fill:
	// - When requireShortTapDeadzone is true (4xM Dev PortColors Tap-Z or locked CSS short-tap unready),
	//   stays 0.0 during the short-tap window < kCssShortZTapMaxFrames, then ramps smoothly 0.0..1.0.
	// - When requireShortTapDeadzone is false (unlocked Vanilla / 4xM 1.8.2 where ZR only disconnects),
	//   ramps smoothly 0.0..1.0 from frame 1 across the full hold with zero deadzone stall.
	inline constexpr float ComputeCssHoldZBarFill(float rawProgress, bool requireShortTapDeadzone = true) noexcept
	{
		if (!(rawProgress > 0.0f))
			return 0.0f;
		if (!requireShortTapDeadzone)
			return std::clamp(rawProgress, 0.0f, 1.0f);
		constexpr float kThreshold =
			static_cast<float>(kCssShortZTapMaxFrames) / static_cast<float>(kCssDisconnectHoldFrames);
		if (rawProgress < kThreshold)
			return 0.0f;
		const float frac = (rawProgress - kThreshold) / (1.0f - kThreshold);
		return std::clamp(frac, 0.0f, 1.0f);
	}

	struct CssUnlockedZFilterState
	{
		int shortTapPulseFrames = 0;
		bool releasePulsePending = false;
		bool pulseEdgeEmitted = false;

		void Reset() noexcept
		{
			shortTapPulseFrames = 0;
			releasePulsePending = false;
			pulseEdgeEmitted = false;
		}
	};

	struct CssUnlockedZStepResult
	{
		bool stripZr = false;
		bool injectPressZr = false;
		bool injectTrigZr = false;
		bool injectReleaseZr = false;
		bool fireDisconnect = false;
	};

	inline CssUnlockedZStepResult StepUnlockedCssHoldZ(
		CssHoldZTracker& holdZ,
		CssUnlockedZFilterState& zState,
		bool zEligible,
		bool newFrame,
		bool zHeld,
		bool otherButtonsHeld,
		bool zReleasedEdge,
		bool allowShortTapPulse = true) noexcept
	{
		CssUnlockedZStepResult res{};
		if (!zEligible)
		{
			holdZ.Reset(false);
			zState.Reset();
			return res;
		}

		// Deliver any in-flight short-tap pulse cleanly before processing new holds.
		if (zState.shortTapPulseFrames > 0)
		{
			if (newFrame)
			{
				--zState.shortTapPulseFrames;
				if (zState.shortTapPulseFrames == 0)
				{
					zState.releasePulsePending = true;
					zState.pulseEdgeEmitted = false;
					res.injectReleaseZr = true;
					return res;
				}
			}
			res.injectPressZr = true;
			if (!zState.pulseEdgeEmitted)
			{
				zState.pulseEdgeEmitted = true;
				res.injectTrigZr = true;
			}
			return res;
		}
		if (zState.releasePulsePending)
		{
			if (!newFrame)
			{
				res.injectReleaseZr = true;
				return res;
			}
			zState.releasePulsePending = false;
		}

		if (newFrame)
		{
			const int prevFrames = holdZ.holdFrames;
			const bool prevWaitRelease = holdZ.waitRelease;
			const bool fired = holdZ.Step(true, zHeld, otherButtonsHeld);
			if (fired)
			{
				zState.Reset();
				res.stripZr = true;
				res.fireDisconnect = true;
				return res;
			}
			if (allowShortTapPulse && !zHeld && !otherButtonsHeld && !prevWaitRelease &&
			    (zReleasedEdge || prevFrames > 0) &&
			    prevFrames > 0 && prevFrames < kCssShortZTapMaxFrames)
			{
				zState.shortTapPulseFrames = 2;
				zState.releasePulsePending = false;
				zState.pulseEdgeEmitted = true;
				res.injectPressZr = true;
				res.injectTrigZr = true;
				return res;
			}
		}

		if (zHeld || zReleasedEdge)
			res.stripZr = true;
		return res;
	}

	// ---- Brawl Online CRDT Unified SSS Page Sync ("One page for everyone" in Anyone-Picks) ----
	// Join-semilattice ordered by (turns [modular uint8_t], -ownerSlot): higher turns wins;
	// on equal turns, lower ownerSlot wins. Converges identically across 2P Direct and 4P Rooms.
	struct SssPageSyncCrdt
	{
		bool active = false;
		uint8_t localSlot = 0u;
		uint8_t page = 0xFFu;
		uint8_t turns = 0u;
		uint8_t ownerSlot = 0u;
		uint8_t lastObservedGuestPage = 0xFFu;
		bool hasPendingSync = false;
		uint8_t pendingSyncPage = 0xFFu;
		uint8_t lastConsumedSyncTurns = 0u;
		uint8_t lastConsumedSyncOwner = 0xFFu;
		uint8_t lastConsumedSyncPage = 0xFFu;

		void Reset(uint8_t localSlotIn) noexcept
		{
			*this = {};
			active = true;
			localSlot = static_cast<uint8_t>(std::min<uint8_t>(localSlotIn, 3u));
			ownerSlot = localSlot;
		}

		void Clear() noexcept { *this = {}; }

		static constexpr bool IsRemoteNewer(uint8_t remoteTurns, uint8_t remoteOwner,
		                                    uint8_t localTurns, uint8_t localOwner) noexcept
		{
			const int8_t diff = static_cast<int8_t>(remoteTurns - localTurns);
			if (diff > 0)
				return true;
			if (diff < 0)
				return false;
			return remoteOwner < localOwner;
		}

		// Observes guest *(sssThis + 0x18C). Returns true if a local user-initiated page turn occurred.
		bool ObserveLocalPage(uint8_t guestPage) noexcept
		{
			if (!active || guestPage > 2u)
				return false;
			if (lastObservedGuestPage > 2u)
			{
				lastObservedGuestPage = guestPage;
				if (page > 2u)
				{
					page = guestPage;
					ownerSlot = localSlot;
				}
				return false;
			}
			if (guestPage == lastObservedGuestPage)
				return false;
			lastObservedGuestPage = guestPage;
			page = guestPage;
			turns = static_cast<uint8_t>(turns + 1u);
			ownerSlot = localSlot;
			hasPendingSync = false;
			pendingSyncPage = 0xFFu;
			return true;
		}

		// Merges a peer's (page, turns, ownerSlot). Returns true if the CRDT state adopted the peer's page.
		bool ApplyRemotePage(uint8_t remoteSlot, uint8_t remotePage, uint8_t remoteTurns, uint8_t remoteOwnerSlot) noexcept
		{
			if (!active || remoteSlot >= 4u || remoteSlot == localSlot || remotePage > 2u)
				return false;
			const uint8_t effOwner = (remoteOwnerSlot < 4u) ? remoteOwnerSlot : remoteSlot;
			if (page > 2u)
			{
				if (remoteTurns == 0u)
					return false;
				page = remotePage;
				turns = remoteTurns;
				ownerSlot = effOwner;
				if (lastObservedGuestPage != remotePage)
				{
					hasPendingSync = true;
					pendingSyncPage = remotePage;
				}
				return true;
			}
			if (!IsRemoteNewer(remoteTurns, effOwner, turns, ownerSlot))
				return false;
			const bool pageChanged = (remotePage != page) || (lastObservedGuestPage <= 2u && lastObservedGuestPage != remotePage);
			page = remotePage;
			turns = remoteTurns;
			ownerSlot = effOwner;
			if (pageChanged)
			{
				hasPendingSync = true;
				pendingSyncPage = remotePage;
			}
			return true;
		}

		// Consumes a pending remote-driven page sync once per unique (turns, ownerSlot, targetPage)
		// so a console missing a page (e.g. Custom stages disabled) never retries in an infinite loop.
		bool ConsumePendingSync(uint8_t& outTargetPage) noexcept
		{
			if (!active || !hasPendingSync || pendingSyncPage > 2u)
				return false;
			hasPendingSync = false;
			if (lastConsumedSyncTurns == turns &&
			    lastConsumedSyncOwner == ownerSlot &&
			    lastConsumedSyncPage == pendingSyncPage)
			{
				return false;
			}
			lastConsumedSyncTurns = turns;
			lastConsumedSyncOwner = ownerSlot;
			lastConsumedSyncPage = pendingSyncPage;
			outTargetPage = pendingSyncPage;
			return true;
		}

		// Records the guest page after calling native StageSelectScene::changePage without bumping local turns.
		void OnNativeSyncApplied(uint8_t resultingGuestPage) noexcept
		{
			if (resultingGuestPage <= 2u)
				lastObservedGuestPage = resultingGuestPage;
		}
	};

	struct SssRemoteCursorDisplayState
	{
		bool initialized = false;
		bool visible = false;
		float curX = -1.0f;
		float curY = -1.0f;

		void Reset() noexcept
		{
			initialized = false;
			visible = false;
			curX = -1.0f;
			curY = -1.0f;
		}
	};

	inline bool StepRemoteSssCursor(
		SssRemoteCursorDisplayState& state,
		bool targetValid,
		float targetNormX,
		float targetNormY,
		uint8_t remotePage,
		uint8_t localPage,
		uint64_t lastSeenMs,
		uint64_t nowMs) noexcept
	{
		const bool validPos = targetValid &&
			std::isfinite(targetNormX) && std::isfinite(targetNormY) &&
			targetNormX >= 0.0f && targetNormX <= 1.0f &&
			targetNormY >= 0.0f && targetNormY <= 1.0f &&
			!(targetNormX == 0.0f && targetNormY == 0.0f);
		if (!validPos)
		{
			state.Reset();
			return false;
		}
		if (nowMs < lastSeenMs || (nowMs - lastSeenMs) > kSssRemoteCursorTimeoutMs)
		{
			state.Reset();
			return false;
		}
		if (localPage <= 2u && remotePage <= 2u && remotePage != localPage)
		{
			state.Reset();
			return false;
		}
		const float dx = targetNormX - state.curX;
		const float dy = targetNormY - state.curY;
		const float dist = std::hypot(dx, dy);
		if (!state.initialized || dist > kSssRemoteCursorSnapDist)
		{
			state.curX = targetNormX;
			state.curY = targetNormY;
			state.initialized = true;
		}
		else
		{
			state.curX += dx * kSssRemoteCursorLerpAlpha;
			state.curY += dy * kSssRemoteCursorLerpAlpha;
		}
		state.visible = true;
		return true;
	}

	// Deterministic two-level linkedStages family-weighted shuffle-bag random stage pool
	// (Direct 1v1 START / ? Random tile / Room SSS Random), delegating to shared
	// smash4_online::WeightedRandomStagePool.
	struct SeededRandomStagePool
	{
		uint64_t seed = 0u;
		std::vector<uint8_t> basePool;
		uint8_t lastDrawn = 0xFFu;
		smash4_online::WeightedRandomStagePool pool_{};

		static uint64_t NextSplitMix64(uint64_t& x) noexcept
		{
			return smash4_online::splitmix64_next(x);
		}

		void Init(uint64_t seedIn,
		          const std::vector<uint16_t>& activeStages,
		          bool is4xm,
		          const std::vector<std::vector<uint8_t>>& linkedStages = {})
		{
			basePool.clear();
			for (uint16_t sid : activeStages)
			{
				if (sid == 0u || sid >= 0xFFu)
					continue;
				const uint8_t b = static_cast<uint8_t>(sid);
				if (std::find(basePool.begin(), basePool.end(), b) == basePool.end())
					basePool.push_back(b);
			}
			std::vector<std::vector<uint8_t>> effectiveLinked = linkedStages;
			if (basePool.empty())
			{
				if (is4xm)
				{
					basePool = { 1u, 19u, 22u, 30u, 29u, 3u, 41u, 10u, 21u, 54u };
				}
				else
				{
					basePool = { 1u, 2u, 20u, 29u, 30u, 48u };
					if (effectiveLinked.empty())
						effectiveLinked = { { 1u, 48u }, { 2u, 43u, 31u, 49u } };
				}
			}
			seed = (seedIn != 0u) ? seedIn : smash4_online::kDefaultWeightedStageSeed;
			lastDrawn = 0xFFu;
			pool_.init(seed, basePool, effectiveLinked);
		}

		bool IsInitialized() const noexcept { return pool_.is_initialized(); }
		size_t BucketCount() const noexcept { return pool_.bucket_count(); }
		const std::vector<smash4_online::StageFamilyBucket>& Buckets() const noexcept { return pool_.buckets(); }
		size_t LastFamilyIndex() const noexcept { return pool_.last_family_index(); }

		uint8_t DrawNext()
		{
			if (!pool_.is_initialized())
				Init(seed, {}, false);
			lastDrawn = pool_.draw_next();
			return lastDrawn;
		}
	};

	// Host-authoritative first-pick-wins coordinator for Direct 1v1 and Room Anyone-Picks.
	struct AnyonePicksCoordinator
	{
		static constexpr uint32_t kHostAckTimeoutFrames = 24u;   // legacy frame-step unit tests
		static constexpr uint64_t kHostAckTimeoutMs = 2400ull;   // wall-clock 2.4s ACK wait for 2P-4P WAN / slow SSS load (#309)

		struct PickProposal
		{
			bool valid = false;
			uint8_t stageId = 0xFFu;
			uint8_t stageForm = 0u;
		};

		bool active = false;
		uint8_t localSlot = 0u;
		uint8_t remoteSlotMask = 0u;
		bool isHost = true;

		bool localProposed = false;
		uint8_t localProposedStage = 0xFFu;
		uint8_t localProposedForm = 0u;

		bool decided = false;
		uint8_t decidedStage = 0xFFu;
		uint8_t decidedForm = 0u;
		uint8_t pickedBySlot = 0xFFu;

		uint8_t ackedRemoteMask = 0u;
		uint32_t framesSinceDecided = 0u;
		uint64_t decidedAtMs = 0ull;
		bool readyToFinish = false;

		void Reset(uint8_t localSlotIn, uint8_t remoteSlotMaskIn) noexcept
		{
			*this = {};
			active = true;
			localSlot = static_cast<uint8_t>(std::min<uint8_t>(localSlotIn, 3u));
			remoteSlotMask = static_cast<uint8_t>(remoteSlotMaskIn & static_cast<uint8_t>(~(1u << localSlot)));
			isHost = (localSlot == 0u);
		}

		void Clear() noexcept { *this = {}; }

		bool SubmitLocalPick(uint8_t stageId, uint8_t stageForm) noexcept
		{
			if (!active || decided || stageId == 0u || stageId == 0xFFu)
				return false;
			const uint8_t form = (stageForm != 0u) ? 1u : 0u;
			if (isHost)
			{
				decided = true;
				decidedStage = stageId;
				decidedForm = form;
				pickedBySlot = localSlot;
				localProposed = true;
				localProposedStage = stageId;
				localProposedForm = form;
				framesSinceDecided = 0u;
				if (remoteSlotMask == 0u)
					readyToFinish = true;
				return true;
			}
			if (!localProposed)
			{
				localProposed = true;
				localProposedStage = stageId;
				localProposedForm = form;
				return true;
			}
			return false;
		}

		bool ApplyRemoteProposal(uint8_t remoteSlot, uint8_t stageId, uint8_t stageForm) noexcept
		{
			if (!active || !isHost || decided || remoteSlot >= 4u || remoteSlot == localSlot)
				return false;
			if (stageId == 0u || stageId == 0xFFu)
				return false;
			decided = true;
			decidedStage = stageId;
			decidedForm = (stageForm != 0u) ? 1u : 0u;
			pickedBySlot = remoteSlot;
			framesSinceDecided = 0u;
			if (remoteSlotMask == 0u)
				readyToFinish = true;
			return true;
		}

		// Deterministic lowest-slot tie-break across same-tick proposals (slots 0..3).
		bool ApplySimultaneousProposals(const std::array<PickProposal, 4>& proposals) noexcept
		{
			if (!active || !isHost || decided)
				return false;
			for (uint8_t slot = 0u; slot < 4u; ++slot)
			{
				const auto& p = proposals[slot];
				if (!p.valid || p.stageId == 0u || p.stageId == 0xFFu)
					continue;
				if (slot == localSlot)
					return SubmitLocalPick(p.stageId, p.stageForm);
				return ApplyRemoteProposal(slot, p.stageId, p.stageForm);
			}
			return false;
		}

		bool ApplyRemoteAck(uint8_t remoteSlot) noexcept
		{
			if (!active || !isHost || !decided || remoteSlot >= 4u)
				return false;
			if ((remoteSlotMask & static_cast<uint8_t>(1u << remoteSlot)) == 0u)
				return false;
			ackedRemoteMask |= static_cast<uint8_t>(1u << remoteSlot);
			if ((ackedRemoteMask & remoteSlotMask) == remoteSlotMask)
				readyToFinish = true;
			return true;
		}

		bool ApplyHostDecision(uint8_t hostSlot, uint8_t stageId, uint8_t stageForm, uint8_t pickedBy) noexcept
		{
			if (!active || isHost || decided || hostSlot != 0u)
				return false;
			if (stageId == 0u || stageId == 0xFFu)
				return false;
			decided = true;
			decidedStage = stageId;
			decidedForm = (stageForm != 0u) ? 1u : 0u;
			pickedBySlot = (pickedBy < 4u) ? pickedBy : 0u;
			readyToFinish = true;
			return true;
		}

		bool TickHostAckWait() noexcept
		{
			if (!active || !isHost || !decided)
				return false;
			if (readyToFinish)
				return true;
			if ((ackedRemoteMask & remoteSlotMask) == remoteSlotMask)
			{
				readyToFinish = true;
				return true;
			}
			if (++framesSinceDecided >= kHostAckTimeoutFrames)
			{
				readyToFinish = true;
				return true;
			}
			return false;
		}

		bool TickHostAckWaitMs(uint64_t nowMs) noexcept
		{
			if (!active || !isHost || !decided)
				return false;
			if (readyToFinish)
				return true;
			if ((ackedRemoteMask & remoteSlotMask) == remoteSlotMask)
			{
				readyToFinish = true;
				return true;
			}
			if (decidedAtMs == 0ull)
			{
				decidedAtMs = nowMs;
				return false;
			}
			if (nowMs >= decidedAtMs && (nowMs - decidedAtMs) >= kHostAckTimeoutMs)
			{
				readyToFinish = true;
				return true;
			}
			return false;
		}
	};

	// S4RM base wire packet carries at most 16 starters and 16 counterpicks per list.
	inline constexpr size_t kS4rmMaxStages = 16u;

	// Build deduplicated union (starters U counterpicks) for Random stage selection.
	inline std::vector<uint16_t> BuildStageRandomPoolUnion(
		const std::vector<uint16_t>& starters,
		const std::vector<uint16_t>& counterpicks)
	{
		std::vector<uint16_t> out;
		out.reserve(starters.size() + counterpicks.size());
		auto appendUnique = [&](const std::vector<uint16_t>& src) {
			for (uint16_t sid : src)
			{
				if (sid == 0u || sid >= 0xFFu)
					continue;
				if (std::find(out.begin(), out.end(), sid) == out.end())
					out.push_back(sid);
			}
		};
		appendUnique(starters);
		appendUnique(counterpicks);
		return out;
	}

	// Builds the deduplicated room random stage pool capped to the exact S4RM wire limit
	// (kS4rmMaxStages = 16 per list) so Host and Guest always build identical stage bags even
	// when a custom room ruleset lists >16 starters or >16 counterpicks.
	inline std::vector<uint16_t> BuildS4rmCappedRoomStagePool(
		const std::vector<uint16_t>& starters,
		const std::vector<uint16_t>& counterpicks)
	{
		const size_t sc = std::min<size_t>(starters.size(), kS4rmMaxStages);
		const size_t cc = std::min<size_t>(counterpicks.size(), kS4rmMaxStages);
		std::vector<uint16_t> cappedStarters(starters.begin(), starters.begin() + static_cast<std::ptrdiff_t>(sc));
		std::vector<uint16_t> cappedCps(counterpicks.begin(), counterpicks.begin() + static_cast<std::ptrdiff_t>(cc));
		return BuildStageRandomPoolUnion(cappedStarters, cappedCps);
	}

	inline constexpr uint32_t kSssInteractiveReadyFrames = 25u;

	inline constexpr bool IsSssInteractiveReady(
		bool lifecycleLive,
		uint32_t iconGridPtr,
		uint32_t updateFrames) noexcept
	{
		return lifecycleLive && iconGridPtr != 0u && updateFrames >= kSssInteractiveReadyFrames;
	}

	// Bounded retry tracker for StageSelectScene abort/timeout return to CSS so a
	// missed pop/state-request can never strand players on SSS for 60+ seconds.
	// Once Begin() is armed, IsSuppressingStageSelect() stays true until Reset()
	// (StageSelectScene::v15_Finalize / CSS entry) even after bounded retries stop,
	// preventing any timed-out SSS from ever leaking into vanilla decideStage / LaunchMelee.
	struct SssAbortReturnTracker
	{
		static constexpr uint32_t kRetryIntervalFrames = 30u;
		static constexpr uint32_t kMaxRetries = 6u;

		bool active = false;
		bool exhausted = false;
		uint32_t framesSinceAttempt = 0u;
		uint32_t retryCount = 0u;

		void Begin() noexcept
		{
			active = true;
			exhausted = false;
			framesSinceAttempt = 0u;
			retryCount = 0u;
		}

		void Reset() noexcept
		{
			active = false;
			exhausted = false;
			framesSinceAttempt = 0u;
			retryCount = 0u;
		}

		bool IsSuppressingStageSelect() const noexcept
		{
			return active || exhausted;
		}

		bool TickAndShouldRetry() noexcept
		{
			if (!active)
				return false;
			if (retryCount >= kMaxRetries)
			{
				active = false;
				exhausted = true;
				return false;
			}
			++framesSinceAttempt;
			if (framesSinceAttempt >= kRetryIntervalFrames)
			{
				framesSinceAttempt = 0u;
				++retryCount;
				return true;
			}
			return false;
		}
	};

	inline constexpr bool ShouldCallRankedPeerGoneOnSssTimeout(bool rankedMode, bool inRoom) noexcept
	{
		return rankedMode && !inRoom;
	}

	// Preserve a custom Room's configured starters/counterpicks over any fallback handover
	// stage list so custom Room stage striking (e.g. 4xM / custom stagelists) is never
	// shadowed by default official mode rulesets.
	inline void ResolveEffectiveRoomStagelist(
		bool inRoom,
		const std::vector<uint16_t>& roomStarters,
		const std::vector<uint16_t>& roomCounterpicks,
		const std::vector<uint16_t>& handoverStarters,
		const std::vector<uint16_t>& handoverCounterpicks,
		std::vector<uint16_t>& outStarters,
		std::vector<uint16_t>& outCounterpicks)
	{
		if (inRoom && (!roomStarters.empty() || !roomCounterpicks.empty()))
		{
			outStarters = roomStarters;
			outCounterpicks = roomCounterpicks;
			return;
		}
		outStarters = handoverStarters;
		outCounterpicks = handoverCounterpicks;
	}

	struct RoomSetPostGameDecision
	{
		bool shouldReport = false;
		uint8_t effectiveBestOf = 1u;
		uint32_t reportGameNum = 1u;
	};

	// Determine whether a finished Room game belongs to an active Bo3/Bo5/Bo7 set
	// (including Game 1 before g_room.set.active has been lazily initialized by RoomReportSetGame).
	inline constexpr RoomSetPostGameDecision EvaluateRoomSetReportBeforeGame(
		bool inRoomMode,
		bool validWinner,
		bool roomSetActive,
		bool roomSetFinished,
		uint8_t roomSetBestOf,
		uint8_t roomRulesetBestOf,
		uint8_t localRoomRulesBestOf,
		uint32_t roomSetGame,
		uint32_t activeGameNum) noexcept
	{
		RoomSetPostGameDecision d{};
		if (!inRoomMode || !validWinner || roomSetFinished)
			return d;
		d.effectiveBestOf = (roomSetBestOf >= 3u)
			? roomSetBestOf
			: ((roomRulesetBestOf >= 3u) ? roomRulesetBestOf : localRoomRulesBestOf);
		d.shouldReport = roomSetActive || (d.effectiveBestOf >= 3u);
		d.reportGameNum = (roomSetActive && roomSetGame > 0u)
			? roomSetGame
			: ((activeGameNum > 0u) ? activeGameNum : 1u);
		return d;
	}

	inline constexpr uint8_t ResolveRoomMatchResultWinSide(
		bool teamBattle,
		uint8_t winnerSlot,
		uint8_t winnerTeamId,
		uint8_t side0TeamId,
		bool roomSetActive,
		uint8_t side1Slot) noexcept
	{
		if (teamBattle)
			return (winnerTeamId != side0TeamId) ? 1u : 0u;
		const uint8_t effSide1Slot = roomSetActive ? side1Slot : 1u;
		return (winnerSlot == effSide1Slot) ? 1u : 0u;
	}

	inline constexpr bool ShouldContinueRoomSetToNextGame(
		bool roomSetFinishedAfter,
		bool stageSetupActiveAfter,
		bool stageSetupSetDoneAfter,
		uint8_t effectiveBestOf) noexcept
	{
		return effectiveBestOf >= 3u &&
		       !roomSetFinishedAfter &&
		       stageSetupActiveAfter &&
		       !stageSetupSetDoneAfter;
	}

	inline constexpr bool ShouldDeferRoomLobbyRejoinMidSet(
		bool roomSetActive,
		bool roomSetFinished,
		bool stageSetupActive,
		bool stageSetupSetDone) noexcept
	{
		return roomSetActive && !roomSetFinished && stageSetupActive && !stageSetupSetDone;
	}

	struct StageSelectInputFilterResult
	{
		bool blockAll = false;
		bool stripB = false;
		bool stripPlus = false;
		bool stripY = false;
		bool stripLR = false;
		bool triggerRandom = false;
	};

	// Strict single-local-cursor input isolation across ALL modes (Direct 1v1, Rooms, Ranked SSS).
	// Explicitly suppresses Y (My Music) on online SSS unless allowYOmegaToggle is active
	// (Rooms with "Allow Omega variants on FD" ON during Pick phase).
	// Gates START = Random on sssInteractiveReady so CSS->SSS transition START presses/bounces
	// never auto-skip StageSelectScene before the scene is visibly settled.
	inline StageSelectInputFilterResult EvaluateStageSelectControllerFilter(
		LocalPadSource src,
		int channelOrGcPort,
		LocalPadSource lockedSource,
		uint32_t lockedGcPort,
		bool anyonePicks,
		bool plusHeldNow,
		bool& startNeedReleaseInOut,
		bool& prevPlusHeldInOut,
		bool allowYOmegaToggle = false,
		bool sssInteractiveReady = true,
		bool allowBCloseDrawer = false,
		bool stripPageTurnLR = false,
		uint32_t lockedKpadChannel = 0u,
		uint32_t lockedVpadChannel = 0u) noexcept
	{
		StageSelectInputFilterResult res{};
		if (src != lockedSource)
		{
			res.blockAll = true;
			return res;
		}
		if (src == LocalPadSource::GameCube)
		{
			if (channelOrGcPort < 0 || static_cast<uint32_t>(channelOrGcPort) != (lockedGcPort & 7u))
			{
				res.blockAll = true;
				return res;
			}
		}
		else if (src == LocalPadSource::Kpad)
		{
			const uint32_t clampedLockedKp = (lockedKpadChannel <= 6u) ? lockedKpadChannel : 6u;
			if (channelOrGcPort < 0 || static_cast<uint32_t>(channelOrGcPort) != clampedLockedKp)
			{
				res.blockAll = true;
				return res;
			}
		}
		else
		{
			if (channelOrGcPort < 0 || static_cast<uint32_t>(channelOrGcPort) != (lockedVpadChannel & 1u))
			{
				res.blockAll = true;
				return res;
			}
		}
		res.stripB = !(allowBCloseDrawer && sssInteractiveReady);
		res.stripY = !allowYOmegaToggle;
		res.stripLR = stripPageTurnLR;
		if (!sssInteractiveReady)
		{
			startNeedReleaseInOut = true;
			prevPlusHeldInOut = true;
			res.triggerRandom = false;
			res.stripPlus = anyonePicks;
			return res;
		}
		if (anyonePicks)
		{
			res.stripPlus = true;
			if (startNeedReleaseInOut)
			{
				if (!plusHeldNow)
					startNeedReleaseInOut = false;
				prevPlusHeldInOut = plusHeldNow;
			}
			else
			{
				if (plusHeldNow && !prevPlusHeldInOut)
					res.triggerRandom = true;
				prevPlusHeldInOut = plusHeldNow;
			}
		}
		else
		{
			prevPlusHeldInOut = plusHeldNow;
		}
		return res;
	}

	// ---- Pre-build / Post-build MatchSetup Canonicalization (Host-vs-Guest BaseSnapshot Symmetry) ----
	inline constexpr bool ShouldSkipCssUpdateDuringLaunch(
		State curState,
		bool pendingForceLaunchGuest,
		bool awaitingEnterState3) noexcept
	{
		return !CanRunLiveOnlineCssUpdate(
			curState,
			pendingForceLaunchGuest,
			awaitingEnterState3,
			/*awaitingPracticeLaunch=*/false,
			/*inPracticeQueue=*/false,
			/*inOnlineStageStrike=*/false,
			/*pendingReplaceScene=*/false);
	}

	// Canonicalizes all residual bytes inside one 0x80-byte LocalCssBlock player slot
	// (0x1048BDCC + slot * 0x80) that kVaBuildMatchFromCss (sub_0301491c + sub_03012d34)
	// copies verbatim from BaseSnapshot (which differs between Host type_1 4-panel Room CSS
	// with kVaCommitSlotEntry vs Guest type_3 2-panel CSS).
	inline void CanonicalizePreBuildCssSlotResidualBytes(uint8_t* slotBuf128) noexcept
	{
		if (!slotBuf128)
			return;
		// +0x00..+0x17: 24-byte slot display/profile name copied into MatchPlayerSetup + 0x10.
		std::memset(slotBuf128, 0, 0x18u);
		uint8_t* sel = slotBuf128 + 0x18u;
		// +0x18+0x0A..+0x0B: unused/alignment bytes inside the 92-byte selection record.
		sel[0x0Au] = 0u;
		sel[0x0Bu] = 0u;
		// +0x18+0x16..+0x18: equipment bonus effect IDs (0xFF = none), +0x19 padding.
		sel[0x16u] = 0xFFu;
		sel[0x17u] = 0xFFu;
		sel[0x18u] = 0xFFu;
		sel[0x19u] = 0u;
		// +0x18+0x20..+0x3F: Mii / custom fighter display name & scratch bytes.
		std::memset(sel + 0x20u, 0, 0x20u);
		// +0x18+0x44..+0x5B (slot +0x5C..+0x73): UTF-16 nametag checked at 0x03013164.
		std::memset(sel + 0x44u, 0, 0x18u);
	}

	// Canonicalizes LocalCssBlock residual regions outside the 8 slots and rule fields:
	// - +0x400..+0x447: CSS auxiliary table (+0x404 read by sub_0301491c, copied by kVaSetTeamRules).
	// - +0x45D..+0x45F, +0x464..+0x466, +0x46D..+0x46F: 24-byte rule-block padding bytes.
	// - +0x490..+0x497: portIndex identity map {0..7} read by sub_02909bb4 -> MatchPlayerSetup +0x03.
	// - +0x4AC..+0x4B3: GameState + 0x4AC session pad ID table.
	inline void CanonicalizePreBuildCssRulePaddingAndPadTable(
		uint8_t* cssBlock,
		size_t blockSize,
		const MatchSetup& setup) noexcept
	{
		if (!cssBlock || blockSize < 0x4B4u)
			return;
		std::memset(cssBlock + 0x400u, 0, 0x48u);
		cssBlock[0x45Du] = 0u;
		cssBlock[0x45Eu] = 0u;
		cssBlock[0x45Fu] = 0u;
		cssBlock[0x464u] = 0u;
		cssBlock[0x465u] = 0u;
		cssBlock[0x466u] = 0u;
		cssBlock[0x46Du] = 0u;
		cssBlock[0x46Eu] = 0u;
		cssBlock[0x46Fu] = 0u;
		for (uint32_t slot = 0u; slot < 8u; ++slot)
		{
			cssBlock[0x490u + slot] = static_cast<uint8_t>(slot);
			const auto& p = setup.players[slot];
			if (p.active && p.fighterId != 0xFFu && !p.isCpu && p.padSlot >= 0)
				cssBlock[0x4ACu + slot] = static_cast<uint8_t>(p.padSlot);
			else
				cssBlock[0x4ACu + slot] = 0xFFu;
		}
	}

	// Canonicalizes appState rule-slice padding & Special Smash tail bytes (+0x07..+0x08, +0x0E,
	// +0x11..+0x1A) copied by sub_0301347c and sub_0301491c (into slot +0x8E -> sub_02ffab88/sub_02ffdac8).
	inline void CanonicalizePreBuildAppStateTailBytes(uint8_t* appRuleBuf, size_t len) noexcept
	{
		if (!appRuleBuf)
			return;
		if (len > 0x07u) appRuleBuf[0x07u] = 0u;
		if (len > 0x08u) appRuleBuf[0x08u] = 0u;
		if (len > 0x0Eu) appRuleBuf[0x0Eu] = 0u;
		for (size_t i = 0x11u; i < len && i < 0x1Bu; ++i)
			appRuleBuf[i] = 0u;
	}

	// Canonicalizes MatchPlayerSetup[slot] (0x10472888 + slot * 0x3A0) port/slot identity,
	// BE32 teamId (+0x0C..+0x0F, verified in USA v304 sub_03012d34 @ 0x03012ea0), and inactive slots
	// without touching active slots' stockCount byte (+0x05, verified @ 0x03012e3c).
	inline void CanonicalizePostBuildMatchPlayerSlotTeamAndInactive(
		uint8_t* mpSlot,
		size_t stride,
		uint8_t slotIndex,
		bool active,
		bool isCpu,
		bool teamBattle,
		uint8_t teamId) noexcept
	{
		if (!mpSlot || stride < 0xE8u)
			return;
		mpSlot[0x03u] = slotIndex;
		mpSlot[0x04u] = slotIndex;
		mpSlot[0x0Au] = slotIndex;
		const uint32_t effTeam = (active && teamBattle) ? static_cast<uint32_t>(teamId) : static_cast<uint32_t>(slotIndex);
		mpSlot[0x0Cu] = static_cast<uint8_t>((effTeam >> 24u) & 0xFFu);
		mpSlot[0x0Du] = static_cast<uint8_t>((effTeam >> 16u) & 0xFFu);
		mpSlot[0x0Eu] = static_cast<uint8_t>((effTeam >> 8u) & 0xFFu);
		mpSlot[0x0Fu] = static_cast<uint8_t>(effTeam & 0xFFu);
		if (!active)
		{
			mpSlot[0x00u] = 0xFFu;
			mpSlot[0x01u] = 0xFFu;
			mpSlot[0x02u] = 2u; // Empty/Absent
			mpSlot[0x05u] = 0u;
			mpSlot[0x07u] = 0u; // Clear sub_color on inactive slots
			mpSlot[0x09u] = 0xFFu;
			mpSlot[0x26u] = 120u; // Default KeyConfig
			mpSlot[0x32u] = 0u;
			mpSlot[0x33u] = 0u;
			mpSlot[0x36u] = 0u;
			mpSlot[0x37u] = 0u;
			mpSlot[0xE6u] = 0u;
			return;
		}
		mpSlot[0x02u] = isCpu ? 1u : 0u;
	}

	// Zeroes MatchPlayerSetup[slot] signed-16-bit equipment stat totals (+0x2C6 Attack,
	// +0x2C8 Defense, +0x2CA Speed; written by USA v304 0x03012270 @ 0x03012B54/5C/68 and
	// read in-match by 0x028556B8 -> 0x0287D394 @ 0x0287D444/48) so local SaveData custom
	// equipment stats can never leak into online physics when Custom Fighters is ON.
	inline void CanonicalizePostBuildMatchPlayerEquipmentStats(uint8_t* mpSlot, size_t stride) noexcept
	{
		if (!mpSlot || stride < 0x2CCu)
			return;
		std::memset(mpSlot + 0x2C6u, 0, 6u);
	}

	// Clamps and synchronizes MatchPlayerSetup[slot] handicap damage halfwords (+0x32 primary
	// and +0x36 secondary, both written by USA v304 BuildMatchFromCSS 0x03012D34 @ 0x03012EE0/F24
	// and copied from +0x36 -> +0x32 by 0x0300F288 @ 0x0300F2E8..0x0300F304).
	// Unconditionally zeroes both when handicapMode != 2 or maxHandicapPct == 0 (Vanilla,
	// 4xM Ranked/Unranked) while preserving intentional Direct/Room custom handicaps (incl.
	// 4xM >= 40% Turbo) up to maxHandicapPct.
	inline uint16_t CanonicalizePostBuildMatchPlayerHandicapDamage(
		uint8_t* mpSlot,
		size_t stride,
		uint8_t handicapMode,
		uint16_t maxHandicapPct) noexcept
	{
		if (!mpSlot || stride < 0x38u)
			return 0u;
		const uint16_t curDmg = static_cast<uint16_t>(
			(static_cast<uint16_t>(mpSlot[0x32u]) << 8u) | static_cast<uint16_t>(mpSlot[0x33u]));
		uint16_t safeDmg = 0u;
		if (handicapMode == 2u && maxHandicapPct > 0u)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			safeDmg = smash4_online::guest_layout::clamp_handicap_damage(curDmg, maxHandicapPct);
#else
			safeDmg = (curDmg > maxHandicapPct) ? maxHandicapPct : curDmg;
#endif
		}
		mpSlot[0x32u] = static_cast<uint8_t>((safeDmg >> 8u) & 0xFFu);
		mpSlot[0x33u] = static_cast<uint8_t>(safeDmg & 0xFFu);
		mpSlot[0x36u] = static_cast<uint8_t>((safeDmg >> 8u) & 0xFFu);
		mpSlot[0x37u] = static_cast<uint8_t>(safeDmg & 0xFFu);
		return safeDmg;
	}

	// ---- Post-Desync Session Teardown & Active Search Health Guard ----
	struct PostDesyncSessionFlags
	{
		bool pairedCssPeerActive = false;
		bool pairedCssLocalReady = false;
		bool pairedCssRemoteReady = false;
		bool directPeerConnected = false;
		std::string directOpponentName;
		std::string rankedOpponentName;
		std::string pairedOpponentName;
		bool hasActiveHandover = false;
		bool hasPendingNetHandover = false;
		bool pendingReenterStageSelectAfterCss = false;
		bool pendingBo3NextGame = false;
		bool pendingClearHandoverOnReturn = false;
		bool roomLocalReady = false;
		bool onlineCssLock = false;
		bool desyncDetectedInGame = false;
		int desyncCountdownFrames = 0;
		uint32_t desyncRecoveryCount = 0u;
		uint32_t pairedRematchCount = 0u;
		uint8_t pairedLastStageId = 0xFFu;
		bool charPickActive = false;
		bool charPickMyLocked = false;
		bool charPickPeerLocked = false;
		bool inOnlineStageStrike = false;
		bool pendingEnterStageSelect = false;
		bool sssAnyonePicksActive = false;
	};

	inline void ResetPostDesyncSessionFlags(PostDesyncSessionFlags& s, bool clearHandover) noexcept
	{
		s.roomLocalReady = false;
		s.desyncDetectedInGame = false;
		s.desyncCountdownFrames = 0;
		if (!clearHandover)
			return;
		s.pairedCssPeerActive = false;
		s.pairedCssLocalReady = false;
		s.pairedCssRemoteReady = false;
		s.directPeerConnected = false;
		s.directOpponentName.clear();
		s.rankedOpponentName.clear();
		s.pairedOpponentName.clear();
		s.hasActiveHandover = false;
		s.hasPendingNetHandover = false;
		s.pendingReenterStageSelectAfterCss = false;
		s.pendingBo3NextGame = false;
		s.pendingClearHandoverOnReturn = false;
		s.onlineCssLock = false;
		s.desyncRecoveryCount = 0u;
		s.pairedRematchCount = 0u;
		s.pairedLastStageId = 0xFFu;
		s.charPickActive = false;
		s.charPickMyLocked = false;
		s.charPickPeerLocked = false;
		s.inOnlineStageStrike = false;
		s.pendingEnterStageSelect = false;
		s.sssAnyonePicksActive = false;
	}

	enum class ActiveSearchHealthAction : uint8_t
	{
		KeepSearching = 0,
		AbortError = 1,
		AbortUnexpectedIdle = 2,
	};

	inline constexpr uint64_t kUnexpectedIdleSearchGraceMs = 1500ull;

	inline constexpr bool IsMatchmakingSearchMode(BrawlOnlineCore::SearchMode mode) noexcept
	{
		return mode == BrawlOnlineCore::SearchMode::Ranked ||
		       mode == BrawlOnlineCore::SearchMode::Unranked ||
		       mode == BrawlOnlineCore::SearchMode::Direct ||
		       mode == BrawlOnlineCore::SearchMode::Twos;
	}

	struct SearchModeTransitionState
	{
		MatchLifecyclePhase lifecyclePhase = MatchLifecyclePhase::Booting;
		bool inRoomSessionMode = false;
		BrawlOnlineCore::SearchMode activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool deferredQueuePending = false;
		bool awaitingPracticeQueueAck = false;
		bool pendingEnterPractice = false;
		bool awaitingPracticeLaunch = false;
		bool onlineCssLock = false;
		bool hasSearchStartedAt = false;
	};

	// Structurally clears active/deferred matchmaking search state whenever switching into a
	// Room session (create_room / join_room) or an idle Direct / Queue CSS handoff so stale
	// State::Searching / g_searchStartedAt / deferred queue flags never survive across mode
	// transitions and abort a live Room via EvaluateActiveSearchHealth.
	inline constexpr void ClearSearchStateForModeSwitch(
		SearchModeTransitionState& st,
		bool targetInRoomMode,
		BrawlOnlineCore::SearchMode targetSearchMode,
		bool hasBaseSnapshot) noexcept
	{
		st.deferredQueuePending = false;
		st.awaitingPracticeQueueAck = false;
		st.pendingEnterPractice = false;
		st.awaitingPracticeLaunch = false;
		st.onlineCssLock = false;
		st.hasSearchStartedAt = false;
		st.inRoomSessionMode = targetInRoomMode;
		st.activeSearchMode = targetInRoomMode
			? BrawlOnlineCore::SearchMode::Teams
			: targetSearchMode;
		if (st.lifecyclePhase == MatchLifecyclePhase::Searching)
		{
			st.lifecyclePhase = hasBaseSnapshot
				? MatchLifecyclePhase::CssInteractive
				: MatchLifecyclePhase::Booting;
		}
	}

	inline constexpr ActiveSearchHealthAction EvaluateActiveSearchHealth(
		State curState,
		bool deferredQueuePending,
		BrawlOnlineCore::SearchState coreState,
		uint64_t elapsedMs,
		bool inRoomSessionMode = false,
		BrawlOnlineCore::SearchMode activeSearchMode = BrawlOnlineCore::SearchMode::Unranked,
		bool roomActiveOrPending = false) noexcept
	{
		if (curState != State::Searching || deferredQueuePending)
			return ActiveSearchHealthAction::KeepSearching;
		if (inRoomSessionMode || roomActiveOrPending || !IsMatchmakingSearchMode(activeSearchMode))
			return ActiveSearchHealthAction::KeepSearching;
		if (coreState == BrawlOnlineCore::SearchState::ErrorEncountered)
			return ActiveSearchHealthAction::AbortError;
		if (coreState == BrawlOnlineCore::SearchState::Idle && elapsedMs >= kUnexpectedIdleSearchGraceMs)
			return ActiveSearchHealthAction::AbortUnexpectedIdle;
		return ActiveSearchHealthAction::KeepSearching;
	}

	// Resolves whether Omega form is allowed for a given stage:
	// - Free-pick (Direct 1v1) and dynamic alternateStages (Room Y-toggle) allow Omega on any stage.
	// - Explicit omegaStages (e.g. Vanilla {43,31,49}, 4xM {3,41,10}) are ALWAYS Omega-allowed
	//   without requiring alternateStages (so Ranked / Doubles never enable Y-toggle on normal stages).
	inline bool IsStageOmegaAllowed(
		bool freePickAllStages,
		bool alternateStages,
		const std::vector<uint8_t>& explicitOmegaStages,
		uint8_t stageId) noexcept
	{
		if (freePickAllStages || alternateStages)
			return true;
		return std::find(explicitOmegaStages.begin(), explicitOmegaStages.end(), stageId) != explicitOmegaStages.end();
	}

	// Resolves the final launched stageForm (0=Normal, 1=Omega) for a decided stage:
	// - Non-free-pick explicit Omega counterpicks (in omegaStages) ALWAYS launch in Omega form (1u).
	// - Stages where Omega is disallowed ALWAYS launch in Normal form (0u).
	// - Otherwise preserves the chosen stage form (decidedStageForm if >= 0, else currentForm).
	inline uint8_t ResolveDecidedStageForm(
		bool freePickAllStages,
		bool alternateStages,
		const std::vector<uint8_t>& explicitOmegaStages,
		uint8_t stageId,
		uint8_t currentForm,
		int8_t decidedStageForm = -1) noexcept
	{
		const uint8_t form = (decidedStageForm >= 0)
			? ((decidedStageForm != 0) ? 1u : 0u)
			: ((currentForm != 0u) ? 1u : 0u);
		if (!freePickAllStages &&
		    std::find(explicitOmegaStages.begin(), explicitOmegaStages.end(), stageId) != explicitOmegaStages.end())
		{
			return 1u;
		}
		if (!IsStageOmegaAllowed(freePickAllStages, alternateStages, explicitOmegaStages, stageId))
			return 0u;
		return form;
	}

	// Resolves stageForm for deterministic/random Unranked stage rolls (including rematches):
	// explicit Omega-only stages launch as Omega (1u), all other stages launch as Normal (0u).
	inline uint8_t ResolveRematchStageForm(
		uint8_t stageId,
		const std::vector<uint8_t>& explicitOmegaStages) noexcept
	{
		return (std::find(explicitOmegaStages.begin(), explicitOmegaStages.end(), stageId) != explicitOmegaStages.end())
			? 1u
			: 0u;
	}

	// Resolves initial MatchSetup::stageForm across both Rooms (explicit omegaStages synced via S4RM)
	// and non-Room official modes (Unranked/Ranked/Direct/Doubles). For Rooms without explicit
	// stage extras (legacy 64B S4RM Host), preserves 0u to keep S4SK bit-identical with older peers.
	inline uint8_t ResolveInitialMatchStageForm(
		bool inRoom,
		uint8_t stageId,
		bool hasRoomExplicitStageExtras,
		const std::vector<uint16_t>& roomOmegaStages,
		bool hasHandoverOmegaStages,
		const std::vector<uint8_t>& handoverOmegaStages) noexcept
	{
		if (inRoom)
		{
			if (hasRoomExplicitStageExtras || !roomOmegaStages.empty())
			{
				return (std::find(roomOmegaStages.begin(), roomOmegaStages.end(),
				                  static_cast<uint16_t>(stageId)) != roomOmegaStages.end())
					? 1u
					: 0u;
			}
			return 0u;
		}
		return hasHandoverOmegaStages ? ResolveRematchStageForm(stageId, handoverOmegaStages) : 0u;
	}

	// Resolves the authoritative Room linkedStages list for weighted random stage selection:
	// explicit stage extras (including explicit empty []) ALWAYS win so stale Vanilla defaults
	// never leak across custom ruleset switches or S4RM+S4RE sync.
	inline const std::vector<std::vector<uint8_t>>& ResolveRoomEffectiveLinkedStages(
		bool rulesHasExplicitExtras,
		const std::vector<std::vector<uint8_t>>& rulesLinkedStages,
		bool snapHasExplicitExtras,
		const std::vector<std::vector<uint8_t>>& snapLinkedStages,
		const std::vector<std::vector<uint8_t>>& handoverLinkedStages) noexcept
	{
		if (rulesHasExplicitExtras)
			return rulesLinkedStages;
		if (snapHasExplicitExtras)
			return snapLinkedStages;
		if (!rulesLinkedStages.empty())
			return rulesLinkedStages;
		if (!snapLinkedStages.empty())
			return snapLinkedStages;
		return handoverLinkedStages;
	}

	// Offline Local Random Stage Switch hook (USA v304 0x030197FC) MUST remain 100% bypassed
	// during all online sessions, rooms, --replay / in-client replay playback, --spectate,
	// Training Mode (globalMode == 11u / SingleTrainingSeqCtrlScene -> StageSelectScene),
	// and any non-Local-VS global mode so retail stage selection stays untouched.
	inline constexpr bool ShouldBypassOfflineRandomStageHook(
		bool inOnlineStageStrike,
		bool isOnlineMode,
		bool isCliReplay,
		bool isReplayPlaybackActive,
		bool isSpectateEnabled,
		bool isSpectatePlaybackActive,
		bool onlineCssSession,
		bool inRoomSessionMode,
		bool hasActiveHandover,
		bool isTrainingModeScene = false,
		uint32_t globalMode = ForGloryOnline::Hygiene::kGlobalModeLocal4pSmash) noexcept
	{
		return inOnlineStageStrike || isOnlineMode ||
		       isCliReplay || isReplayPlaybackActive ||
		       isSpectateEnabled || isSpectatePlaybackActive ||
		       onlineCssSession || inRoomSessionMode || hasActiveHandover ||
		       isTrainingModeScene ||
		       !ForGloryOnline::Hygiene::IsOfflineLocalVsGlobalMode(globalMode);
	}

	// Scopes linked-stage families for offline Random Stage Switch (0x030197FC):
	// When Normal mode (Mask A, Omega off) is active, strips Omega-only variant stage IDs
	// (e.g. Vanilla 43/31/49 Wily/Palutena/Suzaku) from linked groups and drops any group
	// with fewer than 2 remaining stages so Normal Wily/Palutena/Suzaku are never conflated
	// with Normal Final Destination while Normal Battlefield/Dream Land 64 stay linked.
	// When Omega mode (Mask B, isNormal == false) is active, preserves full linked groups.
	inline std::vector<std::vector<uint8_t>> ScopeOfflineRandomLinkedStages(
		bool isNormal,
		const std::vector<std::vector<uint8_t>>& linkedStages,
		const std::vector<uint8_t>& explicitOmegaStages)
	{
		if (!isNormal || explicitOmegaStages.empty())
			return linkedStages;
		std::vector<std::vector<uint8_t>> scoped;
		scoped.reserve(linkedStages.size());
		for (const auto& grp : linkedStages)
		{
			std::vector<uint8_t> kept;
			kept.reserve(grp.size());
			for (uint8_t sid : grp)
			{
				if (std::find(explicitOmegaStages.begin(), explicitOmegaStages.end(), sid) == explicitOmegaStages.end())
					kept.push_back(sid);
			}
			if (kept.size() >= 2u)
				scoped.push_back(std::move(kept));
		}
		return scoped;
	}

	// Resolves stageForm for Anyone-Picks / Random tile picks:
	// when Random draws an explicit Omega-only stage (e.g. Vanilla 43/31/49 or 4xM 3/41/10),
	// ALWAYS launch Omega (1u) even under freePickAllStages with requestedForm=0.
	inline uint8_t ResolveAnyonePicksStageForm(
		bool wasRandom,
		bool freePickAllStages,
		bool alternateStages,
		const std::vector<uint8_t>& explicitOmegaStages,
		uint8_t concreteStageId,
		uint8_t requestedForm) noexcept
	{
		if (wasRandom && ResolveRematchStageForm(concreteStageId, explicitOmegaStages) == 1u)
			return 1u;
		return ResolveDecidedStageForm(
			freePickAllStages, alternateStages, explicitOmegaStages, concreteStageId, requestedForm);
	}

	// START shortcut on StageSelectScene always triggers a legal random pick (requestedForm = 0u):
	// prevents an earlier [X] Omega toggle from leaking Omega onto Normal legal stages while
	// ResolveAnyonePicksStageForm still forces Omega (1u) for explicit Omega stages.
	inline constexpr uint8_t ResolveStartRandomTriggerRequestedForm() noexcept
	{
		return 0u;
	}

	inline uint8_t ResolveOnlineRandomPickStageForm(
		bool isStartShortcut,
		bool freePickAllStages,
		bool alternateStages,
		const std::vector<uint8_t>& explicitOmegaStages,
		uint8_t concreteStageId,
		uint8_t liveOmegaToggle) noexcept
	{
		const uint8_t reqForm = isStartShortcut
			? ResolveStartRandomTriggerRequestedForm()
			: ((liveOmegaToggle != 0u) ? 1u : 0u);
		return ResolveAnyonePicksStageForm(
			/*wasRandom=*/true, freePickAllStages, alternateStages, explicitOmegaStages, concreteStageId, reqForm);
	}

	// Resolves whether an S4SS stage action targets an Omega stage form without letting
	// the sender's live cursor hover omega flag corrupt earlier bans/strikes/picks (#170).
	inline bool ResolveRemoteS4ssActionIsOmega(
		uint8_t stageId,
		const std::vector<uint8_t>& explicitOmegaStages,
		bool allowDynamicOmegaToggle,
		bool packetHoverIsOmega) noexcept
	{
		if (std::find(explicitOmegaStages.begin(), explicitOmegaStages.end(), stageId) != explicitOmegaStages.end())
			return true;
		return allowDynamicOmegaToggle && packetHoverIsOmega;
	}

	// Non-Room online queues (Unranked 1v1, Ranked 1v1, Direct 1v1, Doubles 2v2) all share
	// the exact same native type_3 2-panel CSS layout (!inRoom && !cssBuiltForRoom) and
	// live-sync Teams/FFA rules inside HookCssUpdate without rebuilding MeleeLocalSequenceScene.
	// Rebuild CSS when not yet on Online CSS (including offline Local Smash CSS where
	// onlineCssSession == false) or when leaving a 4-panel Room CSS layout (#169, #346).
	inline constexpr bool ShouldRebuildCssForLauncherQueueHandoff(
		bool onCss,
		bool inRoomSession,
		bool cssBuiltForRoom,
		bool onlineCssSession = true) noexcept
	{
		return !onCss || !onlineCssSession || inRoomSession || cssBuiltForRoom;
	}

	// When a launcher queue switch stays in-place on the existing 2-panel Online CSS
	// (needCssRebuild == false, e.g. Direct 1v1 -> Doubles 2v2), guest AppState rules
	// (app_rule_stocks / app_rule_minutes) and the live CSS rule block MUST refresh
	// immediately without waiting for a full MeleeLocalSequenceScene rebuild.
	inline constexpr bool ShouldApplyCssRulesImmediatelyOnInPlaceSwitch(bool needCssRebuild) noexcept
	{
		return !needCssRebuild;
	}

	inline constexpr uint64_t ComputeNonRoomCssRulesSyncSig(
		bool isTwos,
		uint8_t style,
		uint8_t stocks,
		uint8_t timeMinutes,
		uint8_t damageRatio,
		bool teamAttack,
		bool pauseNormal,
		uint8_t handicapMode) noexcept
	{
		return (static_cast<uint64_t>(isTwos ? 1u : 0u) << 48u) ^
		       (static_cast<uint64_t>(style) << 40u) ^
		       (static_cast<uint64_t>(stocks) << 32u) ^
		       (static_cast<uint64_t>(timeMinutes) << 24u) ^
		       (static_cast<uint64_t>(damageRatio) << 16u) ^
		       (static_cast<uint64_t>(teamAttack ? 1u : 0u) << 9u) ^
		       (static_cast<uint64_t>(pauseNormal ? 1u : 0u) << 8u) ^
		       static_cast<uint64_t>(handicapMode);
	}

	inline constexpr bool ShouldRefreshNonRoomCssRules(
		uint32_t cssFrame,
		bool isTwos,
		int lastTeamApplied,
		uint64_t curRulesSig,
		uint64_t lastRulesSig,
		bool rulesDirty) noexcept
	{
		if (cssFrame == 0u)
			return false;
		return cssFrame == 1u || cssFrame == 20u || rulesDirty ||
		       (isTwos ? 1 : 0) != lastTeamApplied || curRulesSig != lastRulesSig;
	}

	// Auto-dismisses WithFriendsMenu whenever the game has left MenuButtonSequenceScene /
	// MenuViewWifiScene (vtbl=0x1010F20C, viewId=2) or entered an active online session state,
	// preventing the With Friends modal from ever staying drawn over other menus or gameplay.
	// Note: Before BaseSnapshot is captured (e.g. fresh Boot-to-Online on MenuViewWifiScene),
	// curState is State::Booting; BOTH State::Booting and State::LocalCssIdle are valid idle
	// menu states where the With Friends modal MUST stay open.
	inline constexpr bool ShouldAutoDismissWithFriendsModal(
		CodePromptKind prompt,
		std::string_view curScene,
		uint32_t activeMenuViewVtbl,
		int32_t activeMenuViewId,
		State curState) noexcept
	{
		if (prompt != CodePromptKind::WithFriendsMenu)
			return false;
		if (curState != State::Booting && curState != State::LocalCssIdle)
			return true;
		if (!curScene.empty() && curScene != "MenuButtonSequenceScene")
			return true;
		if (activeMenuViewVtbl != 0u && activeMenuViewVtbl != 0x1010F20Cu)
			return true;
		if (activeMenuViewId >= 0 && activeMenuViewId != 2)
			return true;
		return false;
	}

	// Pure SSOT local CSS slot resolver for Bo3 / StageSetup re-entry:
	// 1v1 Ranked/Unranked/Direct CSS ALWAYS uses slot 0 (even when online match localSlot == 1
	// for P2!). Passing match slot 1 into appState+0xB58 reads empty slot 1 (120="No Name") and
	// wipes the P2 player's custom controls between Game 1 and Game 2.
	inline constexpr int ResolveReenterStrikeLocalCssSlot(bool inRoom, int roomLocalSlot) noexcept
	{
		if (!inRoom)
			return 0;
		const int slot = ResolveLocalCssCursorIdx(true, roomLocalSlot);
		return (slot >= 0) ? slot : 0;
	}

	// Pure, idempotent match-launch shoulder routing resolver for Game 1, Ranked Bo3 Game 2/3,
	// Direct/Room Rematch, and Salty Runback. Because ReturningToCss resets active shoulder routing
	// to factory defaults, every match launch must re-arm Rollback::SetActiveMappedShoulderRouting
	// directly from setup.players[localMatchSlot].keyConfig (whose raw Pro [0x21..0x2D] and Classic
	// [0x2E..0x3A] slices stay intact even after Game 1 projection).
	inline Rollback::MappedShoulderRouting ResolveMatchLaunchMappedShoulderRouting(
		const MatchSetup& setup,
		int localMatchSlot,
		bool isForGloryMode,
		LocalPadSource activeSrc) noexcept
	{
		if (!isForGloryMode || activeSrc == LocalPadSource::GameCube ||
		    localMatchSlot < 0 || localMatchSlot >= 8)
		{
			return Rollback::MappedShoulderRouting{};
		}
		const auto& lp = setup.players[static_cast<size_t>(localMatchSlot)];
		if (IsNativeKpadPadTypeU8(lp.padType))
			return Rollback::MappedShoulderRouting{};
		if (!lp.hasKeyConfig)
			return Rollback::MappedShoulderRouting{};
		std::array<uint8_t, 60> kcCopy = lp.keyConfig;
		const bool useClassic = (activeSrc == LocalPadSource::Kpad) &&
		                        !IsProKeyConfigSliceEdited(kcCopy) &&
		                        IsClassicKeyConfigSliceEdited(kcCopy);
		if (!ProjectActiveControllerKeyConfigToGc(kcCopy, activeSrc))
			return Rollback::MappedShoulderRouting{};
		return ComputeMappedShoulderRouting(kcCopy, useClassic);
	}

	// Skip retail MeleeScene::onEnterResult (0x02FBC450) on LRAS/disconnect aborts and Salty Runback
	// where HookUpdateResult immediately skips xscene_result. Running retail onEnterResult without
	// updateResult arms BattleUiManager result overlays, leaks HomeButton lock bit 0x12 ([0x102F706C]),
	// and registers a meleeScene+0x3C4 callback in [0x102F711C] that onExitResult skips unregistering
	// when meleeScene+0x3C8 is NULL.
	inline constexpr bool ShouldSkipRetailOnEnterResult(bool abortingToCss, bool saltyRunback) noexcept
	{
		return abortingToCss || saltyRunback;
	}

	// Detects ANY stuck FadeManager fade-out OR captured-framebuffer overlay texture
	// (+0x2C capFade, +0x2D/+0x2E captureTexActive, +0x2F/+0x30 captureTexPending) so
	// returning to CSS after an early disconnect / LRAS abort can never leave a frozen
	// end-match frame or white curtain overlaid on top of CSS.
	// Note: USA v304 FadeManager+0x00 is `isFinished` (1 = finished/idle, 0 = in-progress,
	// verified at 0x03023940 / 0x03023BD4 / 0x03023D20). The normal resting transparent state
	// is (isFinished=1, state=0, alpha=0.0f, caps=0) and MUST NOT be treated as stuck!
	inline bool ShouldClearStuckFadeManager(uint8_t isFinished,
	                                        uint32_t state,
	                                        float alpha,
	                                        uint8_t capFade,
	                                        uint8_t capTex0,
	                                        uint8_t capTex1,
	                                        uint8_t capFlag0,
	                                        uint8_t capFlag1) noexcept
	{
		(void)isFinished;
		return state != 0u || !std::isfinite(alpha) || alpha > 0.0f ||
		       capFade != 0u || capTex0 != 0u || capTex1 != 0u || capFlag0 != 0u || capFlag1 != 0u;
	}

	// Retail backdrop policy for in-place menu dialogs intercepted before scene transition:
	// - HoldDarkBackdrop: matches retail WifiViewTopScene ("Connect to Nintendo Network?",
	//   0x022BD294), holding FadeManager solid black (state=1, alpha=1.0 via FadeOutFast
	//   0x03023B18) steadily behind the PopupManager card until dismissed.
	// - ClearImmediate: cancels MenuViewBase::update's unintended FadeOutFast immediately
	//   via retail FadeImmediate(mgr, 0) (0x03023C08) so PopupManager's 0.8f dim / modal
	//   backdrop holds steady with zero black flash or 1.0s FadeInSlow (0x03023AE8) drift.
	enum class MenuPopupFadePolicy : uint8_t
	{
		ClearImmediate = 0,
		HoldDarkBackdrop = 1,
	};

	inline constexpr MenuPopupFadePolicy ResolveMenuPopupFadePolicy(bool isConnectOnlineConfirm) noexcept
	{
		return isConnectOnlineConfirm
			? MenuPopupFadePolicy::HoldDarkBackdrop
			: MenuPopupFadePolicy::ClearImmediate;
	}

	// Retail FadeManager transition when dismissing "Connect to 4Glory?" (HoldDarkBackdrop):
	// - FadeInFastToMainMenu: player declined (No/B) OR confirmed into a follow-up blocking
	//   notice on Main Menu -> smoothly reveal Main Menu via retail FadeInFast (0x03023ACC).
	// - HoldBlackForWifiViewOpen: player confirmed and is switching to MenuViewWifiScene ->
	//   keep solid black until MenuViewWifiScene finishes loading (either openView 0x029ACE38
	//   or switchView -> 0x029AD050 completion -> StartRetailFadeInFastIfDark).
	enum class ConnectOnlineDismissFadeAction : uint8_t
	{
		FadeInFastToMainMenu = 0,
		HoldBlackForWifiViewOpen = 1,
	};

	inline constexpr ConnectOnlineDismissFadeAction ResolveConnectOnlineDismissFadeAction(
		bool openOnlineMenu,
		bool blockedByFollowupPopup) noexcept
	{
		if (openOnlineMenu && !blockedByFollowupPopup)
			return ConnectOnlineDismissFadeAction::HoldBlackForWifiViewOpen;
		return ConnectOnlineDismissFadeAction::FadeInFastToMainMenu;
	}

	// MenuButtonSequenceScene::switchView (0x029ACEA4) transitions asynchronously via state
	// 0x029AD518 -> 0x029AD050 without calling FadeInFast (unlike openView at 0x029ACE38).
	// On the exact first MenuButtonSequenceScene::update (0x029AD320) tick after 0x029AD050
	// commits *(this+0x90)=kMenuViewIdOnlineWifi and *(this+0x94)=0xFFFFFFFF, trigger retail
	// FadeInFast (0x03023ACC) so MenuViewWifiScene fades in cleanly and accepts button input.
	inline constexpr bool ShouldRunWifiViewSwitchFadeIn(
		bool fadeInPending,
		uint32_t currentViewId,
		uint32_t pendingViewId,
		uint32_t expectedWifiViewId) noexcept
	{
		return fadeInPending &&
		       currentViewId == expectedWifiViewId &&
		       pendingViewId == 0xFFFFFFFFu;
	}

	// Determines whether "> Chat (T)" should dock to the top-right Stage Select corner.
	// Stays pinned top-left while live CSS is still visible/fading out (never overlapping
	// "ELO ????"), then docks cleanly to top-right on the pure-black CSS -> SSS transition
	// BEFORE the native Stage Select top-left ribbon fades in (zero ribbon collision).
	inline constexpr bool ResolveChatAnchorOnStageSelect(
		bool rankedSssActive,
		bool rankedSssSceneReady,
		bool sssSceneLive,
		bool cssSceneVisible,
		State state) noexcept
	{
		if (cssSceneVisible)
			return false;
		if (state == State::InMatchRollback || state == State::LaunchingMatch)
			return false;
		if (rankedSssActive)
			return rankedSssSceneReady || sssSceneLive;
		return sssSceneLive && (state == State::StageStriking);
	}

	// Suppresses sampling/broadcasting raw unsnapped vanilla StageCursor coordinates
	// (e.g. default (69%, 31%)) over S4SS before RankedSssPlugin has repositioned tiles
	// and snapped the cursor to the first legal stage.
	inline constexpr bool ShouldSampleLocalSssCursorForBroadcast(
		bool rankedSssActive,
		bool rankedSssSceneReady) noexcept
	{
		return !rankedSssActive || rankedSssSceneReady;
	}

	// Post-match CSS return coin holder slot: when resetFid == 0xFF (abort / cleared fighter),
	// return the coin to cursors[retSlot]'s hand instead of leaving holderSlot=0xFF (placed with fid=0xFF).
	inline constexpr uint8_t ResolvePostMatchCssHolderSlot(int retSlot, uint8_t resetFid) noexcept
	{
		if (resetFid == 0xFFu && retSlot >= 0 && retSlot < 8)
			return static_cast<uint8_t>(retSlot);
		return 0xFFu;
	}

	struct RoomCssHandicapStepResult
	{
		uint8_t effectiveIdx = 0u;
		uint8_t nextRememberedIdx = 0u;
		bool writeToGuestSlot = false;
		bool writeGlobalCache = false;
	};

	// Preserves a player's chosen Room/Direct CSS handicap across fighter swaps (coin pickup/drop)
	// while still honoring intentional dial edits back to 0% on the same fighter and strictly
	// enforcing 0% outside handicap-enabled modes (Vanilla, Ranked/Unranked/Twos Queues, disabled Rooms).
	inline constexpr RoomCssHandicapStepResult ResolveRoomCssHandicapStep(
		bool /*inRoom*/,
		EffectiveHandicapPolicy hcPol,
		uint8_t liveSlotHcIdx,
		uint8_t rememberedHcIdx,
		uint8_t liveFid,
		uint8_t prevFid,
		bool coinHeld,
		bool prevCoinHeld) noexcept
	{
		RoomCssHandicapStepResult res{};
		const bool modHcActive = (hcPol.handicapMode == 2u && hcPol.maxHandicapPct > 0u);
		if (!modHcActive)
		{
			res.effectiveIdx = 0u;
			res.nextRememberedIdx = 0u;
			res.writeToGuestSlot = (liveSlotHcIdx != 0u);
			res.writeGlobalCache = true;
			return res;
		}
		const uint8_t clampedLive = ClampHandicapIdxForPolicy(liveSlotHcIdx, hcPol);
		const uint8_t clampedRem = ClampHandicapIdxForPolicy(rememberedHcIdx, hcPol);
		const bool fighterOrCoinTransition = (liveFid != prevFid) || (coinHeld != prevCoinHeld);
		if (clampedLive == 0u && clampedRem > 0u && fighterOrCoinTransition)
		{
			// Retail CSS coin pickup/drop or fighter swap zeroed entry92[0]; preserve the player's
			// remembered handicap seamlessly while allowing intentional dial edits to 0% on any
			// steady frame (whether the coin is placed on a fighter or held in hand, #199).
			res.effectiveIdx = clampedRem;
			res.nextRememberedIdx = clampedRem;
			res.writeToGuestSlot = true;
			res.writeGlobalCache = true;
			return res;
		}
		res.effectiveIdx = clampedLive;
		res.nextRememberedIdx = clampedLive;
		res.writeToGuestSlot = (clampedLive != liveSlotHcIdx);
		res.writeGlobalCache = true;
		return res;
	}

	// Returns true when a 4-slot Room CSS Lumen bitmask cache requires pushing an update for
	// `slotIdx`. A sentinel prevMask of 0xFFu ALWAYS forces every slot to refresh (both 0->1 and
	// 1->0 transitions; testing `(cur ^ prev) & bit` alone silently skipped bits whose new value
	// was 1, leaving stale "PRESS START TO READY" prompts on newly CLOSED slots).
	inline constexpr bool ShouldRefreshRoomPanelSlot(
		bool settlePass,
		uint8_t prevMask,
		uint8_t curMask,
		int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 4)
			return false;
		if (settlePass || prevMask == 0xFFu)
			return true;
		const uint8_t bit = static_cast<uint8_t>(1u << slotIdx);
		return ((curMask ^ prevMask) & bit) != 0u;
	}

	// Verified USA v304 MenuSequenceScene::executeTransition (0x02C881D4) mode IDs &
	// MenuButtonSequenceScene::openView (0x029ACE04) / switchView (0x029ACEA4) view IDs:
	//   MenuSequenceScene mode 2  -> Main Menu (viewId=0, MenuViewMainScene 0x1010E208)
	//   MenuSequenceScene mode 3  -> Local Smash (viewId=1, MenuViewSmashScene; retail return for MeleeLocalSequenceScene)
	//   MenuSequenceScene mode 4  -> Online Menu (viewId=2, MenuViewWifiScene 0x1010F20C)
	//   MenuSequenceScene mode 35 -> MeleeLocalSequenceScene (repurposed for Online CSS)
	inline constexpr uint32_t kMenuSeqModeMain = 2u;
	inline constexpr uint32_t kMenuSeqModeLocalSmash = 3u;
	inline constexpr uint32_t kMenuSeqModeOnlineWifi = 4u;
	inline constexpr uint32_t kMenuSeqModeMeleeLocalCss = 35u;
	inline constexpr uint32_t kMenuViewIdMain = 0u;
	inline constexpr uint32_t kMenuViewIdLocalSmash = 1u;
	inline constexpr uint32_t kMenuViewIdOnlineWifi = 2u;
	inline constexpr uint32_t kMenuViewIdWifiFriends = 3u;
	inline constexpr uint32_t kMenuViewIdWifiAnyone = 4u;
	inline constexpr uint32_t kVtblMenuViewMain = 0x1010E208u;
	inline constexpr uint32_t kVtblMenuViewWifi = 0x1010F20Cu;
	inline constexpr uint32_t kVtblMenuViewWifiFriends = 0x1010EFE0u;
	inline constexpr uint32_t kVtblMenuViewWifiAnyone = 0x1010F05Cu;

	// When exiting Online CSS (0x020523B8 Hold-B / Back arrow or room-reject), retail Smash 4
	// MenuSequenceScene::onEnter (0x02C84234) maps prevScene == "MeleeLocalSequenceScene" ->
	// mode=3 (Local Smash). Redirect strictly to mode=4 (MenuViewWifiScene) while leaving
	// genuine offline Smash returns (returnToOnlineMenu == false) untouched.
	inline constexpr uint32_t ResolveMenuSeqReturnMode(
		uint32_t currentMenuSeqMode,
		bool returnToOnlineMenu) noexcept
	{
		if (returnToOnlineMenu &&
		    (currentMenuSeqMode == kMenuSeqModeLocalSmash || currentMenuSeqMode == kMenuSeqModeMain))
		{
			return kMenuSeqModeOnlineWifi;
		}
		return currentMenuSeqMode;
	}

	struct MenuButtonOpenViewDecision
	{
		uint32_t targetViewId = 0u;
		bool clearBootToOnlineWantWifiView = false;
		bool clearReturnToOnlineMenuOnExit = false;
		bool redirectedFromBoot = false;
		bool redirectedFromOnlineCssExit = false;
	};

	// Resolves target viewId in MenuButtonSequenceScene::openView (0x029ACE04):
	//   - Boot-to-Online rewrites cold-boot Main Menu (viewId=0) -> Online Menu (viewId=2).
	//   - Online CSS exit return rewrites Local Smash (viewId=1) or Main Menu (viewId=0) ->
	//     Online Menu (viewId=2), and consumes the one-shot flag once viewId=2 opens.
	//   - Genuine offline Smash returns (returnToOnlineMenuOnExit == false) pass through untouched.
	inline constexpr MenuButtonOpenViewDecision ResolveMenuButtonOpenViewDecision(
		uint32_t requestedViewId,
		bool bootToOnlineWantWifiView,
		bool returnToOnlineMenuOnExit) noexcept
	{
		MenuButtonOpenViewDecision out{};
		out.targetViewId = requestedViewId;
		if (bootToOnlineWantWifiView && requestedViewId == kMenuViewIdMain)
		{
			out.targetViewId = kMenuViewIdOnlineWifi;
			out.clearBootToOnlineWantWifiView = true;
			out.redirectedFromBoot = true;
			return out;
		}
		if (returnToOnlineMenuOnExit &&
		    (requestedViewId == kMenuViewIdLocalSmash ||
		     requestedViewId == kMenuViewIdMain ||
		     requestedViewId == kMenuViewIdOnlineWifi))
		{
			out.targetViewId = kMenuViewIdOnlineWifi;
			out.clearReturnToOnlineMenuOnExit = true;
			out.redirectedFromOnlineCssExit = (requestedViewId != kMenuViewIdOnlineWifi);
			return out;
		}
		return out;
	}

	// Keeps g_activeMenuViewId synchronized with live view vtables across in-place
	// MenuButtonSequenceScene::switchView (0x029ACEA4) calls, which never invoke openView
	// (0x029ACE04), so backing out from MenuViewWifiScene to Main Menu / Local Smash never
	// leaks a stale viewId=2 into OnlineSessionBoundary.
	inline constexpr int32_t SyncActiveMenuViewIdFromLiveVtbl(
		uint32_t liveViewVtbl,
		int32_t prevViewId) noexcept
	{
		if (liveViewVtbl == kVtblMenuViewMain)
			return static_cast<int32_t>(kMenuViewIdMain);
		if (liveViewVtbl == kVtblMenuViewWifi)
			return static_cast<int32_t>(kMenuViewIdOnlineWifi);
		if (liveViewVtbl == kVtblMenuViewWifiFriends)
			return static_cast<int32_t>(kMenuViewIdWifiFriends);
		if (liveViewVtbl == kVtblMenuViewWifiAnyone)
			return static_cast<int32_t>(kMenuViewIdWifiAnyone);
		if (liveViewVtbl != 0u &&
		    (prevViewId == static_cast<int32_t>(kMenuViewIdOnlineWifi) ||
		     prevViewId == static_cast<int32_t>(kMenuViewIdWifiFriends) ||
		     prevViewId == static_cast<int32_t>(kMenuViewIdWifiAnyone)))
		{
			return -1;
		}
		return prevViewId;
	}

	// Retail MenuSequenceScene::onEnter (0x02C860C0 -> 0x02C840CC(0)) clears kVaGlobalModeId
	// to 0 on menu return. Never restore a polluted 0x01 (Regular 4P Smash) onto menus.
	inline constexpr uint32_t ResolveRestoredGlobalModeOnMenuExit(
		std::string_view curScene,
		uint32_t savedGlobalMode) noexcept
	{
		if (curScene == "MenuSequenceScene" || curScene == "MenuButtonSequenceScene")
			return 0u;
		return savedGlobalMode;
	}

	enum class MainMenuOnlineClickGate : uint8_t
	{
		AllowNormalFlow = 0,
		BlockOfflineOnly = 1,
		BlockTrainingModpack = 2,
	};

	inline constexpr MainMenuOnlineClickGate ResolveMainMenuOnlineClickGate(
		uint32_t viewVtbl,
		uint32_t globalButtonId,
		bool offlineOnlyLaunch,
		bool trainingModpackLaunch) noexcept
	{
		if (viewVtbl != kVtblMenuViewMain || globalButtonId != 1u)
			return MainMenuOnlineClickGate::AllowNormalFlow;
		if (trainingModpackLaunch)
			return MainMenuOnlineClickGate::BlockTrainingModpack;
		if (offlineOnlyLaunch)
			return MainMenuOnlineClickGate::BlockOfflineOnly;
		return MainMenuOnlineClickGate::AllowNormalFlow;
	}

	// Defense-in-depth fail-closed guard for Online submenu views (MenuViewWifiScene 0x1010F20C
	// and MenuViewWifiAnyoneScene 0x1010F05C) if ever reached during Training Modpack or explicit
	// Offline Mode launches.
	inline constexpr MainMenuOnlineClickGate ResolveOnlineSubmenuClickGate(
		uint32_t viewVtbl,
		bool offlineOnlyLaunch,
		bool trainingModpackLaunch) noexcept
	{
		if (viewVtbl != 0x1010F20Cu && viewVtbl != 0x1010F05Cu)
			return MainMenuOnlineClickGate::AllowNormalFlow;
		if (trainingModpackLaunch)
			return MainMenuOnlineClickGate::BlockTrainingModpack;
		if (offlineOnlyLaunch)
			return MainMenuOnlineClickGate::BlockOfflineOnly;
		return MainMenuOnlineClickGate::AllowNormalFlow;
	}

	inline constexpr const char* ResolveOfflineMainMenuOnlineNoticeText(
		bool trainingModpackLaunch) noexcept
	{
		return trainingModpackLaunch
			? "Training Mode (Offline Only)\nSm4sh Training Modpack is offline-only and cannot connect online. Launch 4Glory normally to play online."
			: "Launched in Offline Mode.\nStart online from the 4Glory Launcher to play online.";
	}

	// Native Main Menu -> Online ("Connect to 4Glory?" / "Connect to BrawlOnline?") Yes/No gate.
	// Clicking Online (btnId=1) on MenuViewMainScene (vtbl=0x1010E208) presents the native
	// PopupManager Yes/No dialog when not blocked by service maintenance.
	inline constexpr bool ShouldPromptConnectToOnlineOnMainMenuClick(
		uint32_t viewVtbl,
		uint32_t globalButtonId,
		bool hasNativePopup,
		bool maintenanceActive) noexcept
	{
		return hasNativePopup &&
		       !maintenanceActive &&
		       viewVtbl == kVtblMenuViewMain &&
		       globalButtonId == 1u;
	}

	enum class ConnectOnlinePopupOutcome : uint8_t
	{
		StayOnMainMenu = 0,
		OpenOnlineMenu = 1,
	};

	inline constexpr ConnectOnlinePopupOutcome ResolveConnectOnlinePopupOutcome(uint32_t popupResult) noexcept
	{
		return (popupResult == 0u)
			? ConnectOnlinePopupOutcome::OpenOnlineMenu
			: ConnectOnlinePopupOutcome::StayOnMainMenu;
	}

	// Default Smash 4 stage catalog for Room rulesets (Duck Hunt 39 is toggleable only, not a default counterpick).
	inline const std::vector<StageCatalogEntry>& DefaultStageCatalog()
	{
		static const std::vector<StageCatalogEntry> kCatalog = {
			// Default Starters (5)
			{ 1,  "BF",       "Battlefield",          true,  false },
			{ 2,  "FD",       "Final Destination",    true,  false },
			{ 20, "Lylat",    "Lylat Cruise",         true,  false },
			{ 29, "T&C",      "Town and City",        true,  false },
			{ 30, "SV",       "Smashville",           true,  false },
			// Default Counterpicks (1)
			{ 48, "DL64",     "Dream Land 64",        false, true  },
			// Additional toggleable (15)
			{ 39, "DuckHunt", "Duck Hunt",            false, false },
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

	// -------------------------------------------------------------------------
	// 0.3.21 Native Local Smash CSS Parity, Room Rules Sync, Win Stars,
	// Retail Announcer SE Resolver, and Virtual HPAD Self-Test Policies
	// -------------------------------------------------------------------------

	// Native Local Smash CSS parity: returning from ANY match/SSS/Rules within an active
	// online CSS session preserves the player's fighter, costume, Mii, and tag (coin placed
	// on tile via 0x0204F5A8, hand spawned at bottom panel via 0x0204F80C). Cold entry from
	// MenuSequenceScene starts coin-in-hand (kAutoRestoreRememberedCssPick == false).
	inline constexpr bool ShouldPreserveNativeLocalCssPickOnMatchReturn(
		bool isOnlineCss,
		uint8_t rememberedFid) noexcept
	{
		return isOnlineCss && rememberedFid != 0xFFu;
	}

	// On post-match Room CSS re-entry, when native 0x0204F5A8 + 0x0204F80C already seeded
	// localSlot with the remembered placed fighter and active cursor, skip the redundant
	// deactivate/reactivate/CommitSlotEntry cycle at cssF==22 that would otherwise displace
	// the coin or arm g_cssCoinEntrySnapPending.
	inline constexpr bool ShouldSkipRedundantRoomLocalSlotTransition(
		int oldLocalSlot,
		int newSlot,
		bool localSlotAlreadyHuman,
		uint8_t liveFid,
		uint8_t holderSlot,
		bool cursorActive) noexcept
	{
		return oldLocalSlot < 0 &&
		       newSlot >= 0 &&
		       localSlotAlreadyHuman &&
		       liveFid != 0xFFu &&
		       holderSlot == 0xFFu &&
		       cursorActive;
	}

	// Retail two-branch B-deselect on locked Online CSS: when canUnready is true (Room Ready,
	// Searching, or Paired Rematch Ready - NEVER Ranked Bo3 locked or active transition) and
	// the coin is placed on a fighter, pressing B immediately unreadies on edge-press AND passes
	// B through to Smash 4's native 0x02052700 -> 0x0204CD6C -> 0x0289D93C hitTest so pressing
	// B outside face_group/collide_mc leaves the puck on the fighter and flies the hand to grab it.
	inline constexpr bool ShouldPassLockedCssBPressToNativeUnselect(
		bool inActiveTransition,
		bool canUnready,
		bool coinPlaced,
		bool edgePressB) noexcept
	{
		return !inActiveTransition && canUnready && coinPlaced && edgePressB;
	}

	enum class CssBo3TransitionDisplay : uint8_t
	{
		None = 0,
		EnteringStageSelect = 1,
		EnteringCharPick = 2,
		EnteringPairedRematch = 3,
	};

	// True during any between-game, post-match, or pre-SSS CSS pass-through window
	// (such as the ~10-frame settle window after Game 1 Results before Game 2 Stage Select,
	// post-strike SSS -> CSS before StartRankedCharPick starts, or stay-paired rematch CSS entry).
	// Note: postStrikeCharPickActive (g_postStrikeCharPick.active) is true ONLY during the
	// SSS -> CSS pass-through before StartRankedCharPick runs; during live Game 2+ counterpick
	// CSS (g_charPickActive == true), postStrikeCharPickActive is false.
	inline constexpr bool IsPendingBetweenGameCssTransition(
		bool pendingEnterSss,
		bool pendingReenterSss,
		bool pendingBo3Next,
		bool postStrikeCharPickActive,
		bool pairedPendingEntry) noexcept
	{
		return pendingEnterSss ||
		       pendingReenterSss ||
		       pendingBo3Next ||
		       postStrikeCharPickActive ||
		       pairedPendingEntry;
	}

	enum class OnlineCssStartGateResult : uint8_t
	{
		Allow = 0,
		BlockSilent = 1,
		BlockWaitForWinnerToast = 2,
	};

	// Gate for TriggerOnlineCssStart: NEVER allow START to fall through to StartMatchmaking
	// when locked, during any pending between-game CSS transition, or whenever !mayLockNow
	// (preserving the "Wait for winner to pick" toast when waiting on the Game 2+ winner).
	inline constexpr OnlineCssStartGateResult EvaluateOnlineCssStartGate(
		bool locked,
		bool postStrikePending,
		bool pendingBetweenGameTransition,
		bool charPick,
		bool mayLockNow,
		int cpWinSlot,
		int cpMySlot) noexcept
	{
		if (locked || postStrikePending || pendingBetweenGameTransition)
			return OnlineCssStartGateResult::BlockSilent;
		if (!mayLockNow)
		{
			if (charPick && cpWinSlot >= 0 && cpWinSlot != cpMySlot)
				return OnlineCssStartGateResult::BlockWaitForWinnerToast;
			return OnlineCssStartGateResult::BlockSilent;
		}
		return OnlineCssStartGateResult::Allow;
	}

	// Input-router CSS lock predicate: treat any pending between-game pass-through window
	// as locked so Priority 4 hermetically seals START/B/A/Hold-Z before Priority 5 runs.
	inline constexpr bool ShouldLockOnlineCssMenuInput(
		bool onlineCssLock,
		bool isSearching,
		bool roomLocalReady,
		bool pairedCssLocalReady,
		bool charPickMyLocked,
		bool pendingBetweenGameTransition) noexcept
	{
		return onlineCssLock ||
		       isSearching ||
		       roomLocalReady ||
		       pairedCssLocalReady ||
		       charPickMyLocked ||
		       pendingBetweenGameTransition;
	}

	// Priority 4 transition seal: fail closed (zeroAll) while launching, stage striking,
	// refreshing transitions, or passing through CSS between Bo3 / paired games.
	inline constexpr bool ShouldSealLockedOnlineCssInput(
		bool visualRefreshSuppressed,
		bool pendingBetweenGameTransition,
		State curState) noexcept
	{
		return visualRefreshSuppressed ||
		       pendingBetweenGameTransition ||
		       curState == State::LaunchingMatch ||
		       curState == State::StageStriking;
	}

	// Suppresses transient idle "PRESS START TO SEARCH" / "Press START" / "1v1 Opponent" flashes
	// during the 10-frame CSS settle window across Ranked Bo3 (G1 -> G2 SSS -> G2 CSS) and
	// stay-paired Unranked/Direct rematch transitions.
	inline constexpr CssBo3TransitionDisplay ResolveCssPendingTransitionDisplay(
		bool pendingReenterStageSelect,
		bool pendingBo3NextGame,
		bool postStrikeCharPickActive,
		bool pendingPairedRematchEntry) noexcept
	{
		if (postStrikeCharPickActive)
			return CssBo3TransitionDisplay::EnteringCharPick;
		if (pendingReenterStageSelect || pendingBo3NextGame)
			return CssBo3TransitionDisplay::EnteringStageSelect;
		if (pendingPairedRematchEntry)
			return CssBo3TransitionDisplay::EnteringPairedRematch;
		return CssBo3TransitionDisplay::None;
	}

	// Guest "Host changed the rules" toast gate: fires ONLY when a Guest is live on Room CSS
	// (after onSetupLayout baseline sync, cssUpdateFrame >= 2) and receives a genuine live edit
	// differing from the last synced rules signature.
	inline constexpr bool ShouldFireGuestRulesChangedToast(
		bool isHost,
		bool onCssLive,
		uint32_t cssUpdateFrame,
		bool rulesSigInitialized,
		bool allowToast,
		std::string_view prevSig,
		std::string_view nextSig) noexcept
	{
		return !isHost &&
		       onCssLive &&
		       cssUpdateFrame >= 2u &&
		       rulesSigInitialized &&
		       allowToast &&
		       prevSig != nextSig;
	}

	// Suppresses a false "Host changed the rules" toast on the initial authoritative SM4M RoomRules (0x28)
	// snapshot arriving right after a Guest joins a 6-code room, while still firing on genuine live Host edits.
	inline constexpr bool ShouldFireGuestRulesChangedToastForServerSync(
		bool isHost,
		bool onCssLive,
		uint32_t cssUpdateFrame,
		bool rulesSigInitialized,
		bool allowToast,
		bool prevReceivedServerRules,
		uint32_t roomRulesServerSeq,
		std::string_view prevSig,
		std::string_view nextSig) noexcept
	{
		if (!isHost && !prevReceivedServerRules && roomRulesServerSeq > 0u)
			return false;
		return ShouldFireGuestRulesChangedToast(
			isHost, onCssLive, cssUpdateFrame, rulesSigInitialized, allowToast, prevSig, nextSig);
	}

	// Authoritative Guest/Host handicap sync from RoomSnapshot:
	// - Host always takes snapshot rules without sticky override.
	// - Guest with explicit Host handicap policy (S4RL / S4RM) applies BOTH ON and OFF cleanly.
	// - Guest with legacy non-explicit snapshot preserves prior override unless snapshot turns handicap ON.
	inline constexpr void ResolveGuestRoomHandicapSync(
		bool isHost,
		bool hasExplicitHandicap,
		bool snapHandicap,
		uint16_t snapMaxPct,
		bool& ioHasOverride,
		bool& ioHandicap,
		uint16_t& ioMaxPct) noexcept
	{
		if (isHost)
		{
			ioHasOverride = false;
			ioHandicap = snapHandicap;
			ioMaxPct = snapMaxPct;
		}
		else if (hasExplicitHandicap)
		{
			ioHasOverride = true;
			ioHandicap = snapHandicap;
			ioMaxPct = snapHandicap ? snapMaxPct : 0u;
		}
		else if (!ioHasOverride || snapHandicap)
		{
			ioHandicap = snapHandicap;
			ioMaxPct = snapMaxPct;
		}
	}

	// Full live CSS native-rule repaint signature covering every CSS-visible rule field
	// (including Custom Fighters, Handicap mode/cap, Items, Score Display, and Damage Gauge).
	inline constexpr uint64_t ComputeCssNativeRulesSyncSig(
		bool wantTeams,
		uint8_t style,
		uint8_t stocks,
		uint8_t timeMinutes,
		uint8_t damageRatio,
		bool customFighters,
		bool teamAttack,
		bool pauseNormal,
		bool scoreDisplay,
		bool damageGauge,
		uint8_t itemFrequency,
		uint8_t handicapMode,
		uint16_t handicapMaxPct,
		uint32_t mockVer) noexcept
	{
		uint64_t h = 14695981039346656037ull;
		auto mix = [&](uint64_t v) noexcept {
			h ^= v;
			h *= 1099511628211ull;
		};
		mix(wantTeams ? 1ull : 0ull);
		mix(style);
		mix(stocks);
		mix(timeMinutes);
		mix(damageRatio);
		mix(customFighters ? 1ull : 0ull);
		mix(teamAttack ? 1ull : 0ull);
		mix(pauseNormal ? 1ull : 0ull);
		mix(scoreDisplay ? 1ull : 0ull);
		mix(damageGauge ? 1ull : 0ull);
		mix(itemFrequency);
		mix(handicapMode);
		mix(handicapMaxPct);
		mix(mockVer);
		return (h == 0ull) ? 1ull : h;
	}

	// Retail Smash 4 item frequency scale (RuleViewItemSwitchScene::change_freq 0x021F2878:
	// cmplwi r30, 4 -> strictly 0=Off, 1=Low, 2=Medium, 3=High).
	inline constexpr uint8_t kRetailMaxItemFrequency = 3u;
	inline constexpr uint8_t kRetailDefaultEnabledItemFrequency = 2u; // Medium

	inline constexpr uint8_t ClampRetailItemFrequency(uint8_t freq) noexcept
	{
		return (freq <= kRetailMaxItemFrequency) ? freq : kRetailMaxItemFrequency;
	}

	// Preserve exact retail itemFrequency (1..3: Low..High) across legacy S4RR syncs when
	// items_enabled already matches the live enabled/disabled state, avoiding S4SK/appState drift.
	inline constexpr uint8_t NormalizeRoomS4rrItemFrequency(
		uint8_t currentItemFrequency,
		bool wireItemsEnabled) noexcept
	{
		if (!wireItemsEnabled)
			return 0u;
		return (currentItemFrequency >= 1u && currentItemFrequency <= kRetailMaxItemFrequency)
			? currentItemFrequency
			: kRetailDefaultEnabledItemFrequency;
	}

	// Normalize S4RR wire bestOf (1 -> 0 for Free Play, 3/5/7 preserved) to match RoomSetBestOf.
	inline constexpr uint8_t NormalizeRoomS4rrBestOf(uint8_t wireBestOf) noexcept
	{
		return (wireBestOf == 3u || wireBestOf == 5u || wireBestOf == 7u) ? wireBestOf : 0u;
	}

	// Bug #251 fix: never hijack bare L (Visibility) or R (Teams) shortcuts on Room CSS when
	// locked, when non-Host (Guests must never be buzzed while cycling costumes), or when the
	// local player has a coin placed on or hovering a fighter (native L/R costume cycling).
	inline constexpr bool ShouldAllowRoomShoulderShortcuts(
		bool inRoom,
		bool isHost,
		bool roomLobbyIdle,
		bool locked,
		bool localCoinPlaced,
		uint8_t localLiveFid) noexcept
	{
		if (!inRoom || !isHost || !roomLobbyIdle || locked)
			return false;
		if (localCoinPlaced || localLiveFid != 0xFFu)
			return false;
		return true;
	}

	// Native Smash 4 chara_base.lm win_mc (charId=376) exposes "off" (0) and "win_1".."win_1000",
	// and retail USA v304 cross_f.rpx (0x03017ce8..0x03017d64) caps the counter at 999.
	inline constexpr uint32_t kCssWinStarMax = 999u;

	inline constexpr uint32_t ClampCssWinStarCount(uint16_t wins) noexcept
	{
		return (wins == 0u) ? 0u : ((wins > kCssWinStarMax) ? kCssWinStarMax : static_cast<uint32_t>(wins));
	}

	// Maps 1v1 match-slot win counts (g_setWins[0..1]) onto visual CSS panels (Panel 0 = Local,
	// Panel 1 = Opponent), resetting cleanly to 0 whenever unpaired / idle.
	inline constexpr void Compute1v1CssWinStars(
		bool pairedOrActiveSet,
		int localMatchSlot,
		uint16_t setWinsSlot0,
		uint16_t setWinsSlot1,
		uint16_t& outPanel0Wins,
		uint16_t& outPanel1Wins) noexcept
	{
		if (!pairedOrActiveSet)
		{
			outPanel0Wins = 0u;
			outPanel1Wins = 0u;
			return;
		}
		const bool localIsSlot1 = (localMatchSlot == 1);
		outPanel0Wins = localIsSlot1 ? setWinsSlot1 : setWinsSlot0;
		outPanel1Wins = localIsSlot1 ? setWinsSlot0 : setWinsSlot1;
	}

	// Exact retail snd_se_narration_menu.nus3bank announcer SE resolver for Online CSS entry
	// (+0x3C4 -> CharacterSelectSceneBase::onEnter 0x02049C2C). Never emits 0x00370017 ("Special Smash!").
	inline constexpr uint32_t ResolveOnlineCssAnnouncerSeId(
		bool inRoom,
		BrawlOnlineCore::SearchMode searchMode,
		bool isTeamBattle,
		uint8_t /*ruleStyle*/) noexcept
	{
		if (isTeamBattle ||
		    searchMode == BrawlOnlineCore::SearchMode::Twos ||
		    searchMode == BrawlOnlineCore::SearchMode::Teams)
		{
			return 0x00370021u; // "Team Battle!"
		}
		if (inRoom)
			return 0x0037002Fu; // "Choose your character!"
		if (searchMode == BrawlOnlineCore::SearchMode::Ranked)
			return 0x0037004Bu; // "For Glory!"
		if (searchMode == BrawlOnlineCore::SearchMode::Unranked)
			return 0x0037004Cu; // "For Fun!"
		if (searchMode == BrawlOnlineCore::SearchMode::Direct)
			return 0x0037003Fu; // "1-on-1!"
		return 0x0037002Fu; // "Choose your character!"
	}

	// Decides whether CharacterSelectNormalScene::onSetupLayout (0x020469A0) should arm the
	// mode entry announcer SE at cssThis + 0x3C4 (played by 0x02049C18 via 0x0204FBE0).
	// Only fresh Online Menu -> CSS entries play the mode callout; returning from a match
	// (retail arg==3 or DirectSceneReplaceToCss), returning from Stage Select (arg==4),
	// Bo3 Game 2+ transient pass-through CSS, and CLI Replay / Live Spectate pass-through
	// CSS write 0 so the async snd_se_narration_menu load vs FadeManager->isFinished race
	// cannot leak a mode announcer voiceline on return to CSS.
	inline constexpr bool ShouldPlayOnlineCssEntryAnnouncer(
		bool retailIsFirstEntry,
		bool returningFromMatchOrSceneReplace,
		bool pendingReenterStageSelectAfterCss,
		bool pendingBo3NextGame,
		bool replayPlaybackActive,
		bool spectateActive) noexcept
	{
		if (!retailIsFirstEntry)
			return false;
		if (returningFromMatchOrSceneReplace)
			return false;
		if (pendingReenterStageSelectAfterCss || pendingBo3NextGame)
			return false;
		if (replayPlaybackActive || spectateActive)
			return false;
		return true;
	}

	inline constexpr uint32_t ResolveOnlineCssEntryAnnouncerSeIdForVisit(
		bool inRoom,
		BrawlOnlineCore::SearchMode searchMode,
		bool isTeamBattle,
		uint8_t ruleStyle,
		bool retailIsFirstEntry,
		bool returningFromMatchOrSceneReplace,
		bool pendingReenterStageSelectAfterCss,
		bool pendingBo3NextGame,
		bool replayPlaybackActive,
		bool spectateActive) noexcept
	{
		if (!ShouldPlayOnlineCssEntryAnnouncer(
		        retailIsFirstEntry,
		        returningFromMatchOrSceneReplace,
		        pendingReenterStageSelectAfterCss,
		        pendingBo3NextGame,
		        replayPlaybackActive,
		        spectateActive))
		{
			return 0u;
		}
		return ResolveOnlineCssAnnouncerSeId(inRoom, searchMode, isTeamBattle, ruleStyle);
	}

	// Opt-in Virtual GameCube HPAD E2E self-test mode (FORGLORY_SELFTEST_PAD).
	// Strictly inert (SelfTestPadMode::Off) unless explicitly set in the process environment.
	enum class SelfTestPadMode : uint8_t
	{
		Off = 0,
		GcPort = 1,
		MappedKpad = 2,
	};

	struct SelfTestPadConfig
	{
		SelfTestPadMode mode = SelfTestPadMode::Off;
		uint32_t gcPort = 0u; // 0..7 (gc_port1 = 0, gc_port3 = 2, ..., gc_port8 = 7)
	};

	inline SelfTestPadConfig ParseSelfTestPadEnv(const char* envVal) noexcept
	{
		SelfTestPadConfig cfg{};
		if (!envVal || !envVal[0])
			return cfg;
		auto toLowerAscii = [](char c) noexcept -> char {
			return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
		};
		std::string s;
		for (const char* p = envVal; *p; ++p)
		{
			if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
				s.push_back(toLowerAscii(*p));
		}
		if (s == "mapped_kpad" || s == "kpad")
		{
			cfg.mode = SelfTestPadMode::MappedKpad;
			return cfg;
		}
		if (s.size() == 8u && s.compare(0u, 7u, "gc_port") == 0 && s[7] >= '1' && s[7] <= '8')
		{
			cfg.mode = SelfTestPadMode::GcPort;
			cfg.gcPort = static_cast<uint32_t>(s[7] - '1');
			return cfg;
		}
		return cfg;
	}

	inline SelfTestPadConfig GetCachedSelfTestPadConfig() noexcept
	{
		static const SelfTestPadConfig kCfg = []() noexcept -> SelfTestPadConfig {
#if defined(_WIN32)
			char* buf = nullptr;
			size_t len = 0u;
			SelfTestPadConfig cfg{};
			if (_dupenv_s(&buf, &len, "FORGLORY_SELFTEST_PAD") == 0 && buf)
			{
				cfg = ParseSelfTestPadEnv(buf);
				std::free(buf);
			}
			return cfg;
#else
			return ParseSelfTestPadEnv(std::getenv("FORGLORY_SELFTEST_PAD"));
#endif
		}();
		return kCfg;
	}

	inline constexpr bool ShouldSuppressVpadKpadForVirtualGcSelfTest(const SelfTestPadConfig& cfg) noexcept
	{
		return cfg.mode == SelfTestPadMode::GcPort;
	}

	// ---- 0.3.22 Structural Invariant Helpers ----

	// Canonical pre-Frame-0 StageManager::updateMainStage tick count during LaunchingMatch
	// (locks Village2/XVillage timers and moving-stage geometry phase across load speeds).
	inline constexpr uint32_t kCanonicalPreFrame0StageUpdateTicks = 12u;
	// Retail 0-Mii BattleScene executes exactly 2 StageManager::updateMainStage ticks before
	// BattleScene::state 0x6A (0x02FF27A4: state 0x68 + state 0x69), then 10 ticks across
	// states 0x6A..0x72 before MeleePause::State_Unpaused tick 12 arms Frame-0 Rollback.
	// Capping pre-state-0x6A stage ticks at 2 and counting 10 post-state-0x6A unpaused ticks
	// keeps 0-Mii matches bit-exact with 4glory-jit while eliminating Core-1 async variance
	// in state 0x69 (MiiHudBust 0x029C758C -> RenderManager::isCaptureDone 0x03301E1C).
	inline constexpr uint32_t kCanonicalPreState6AStageUpdateTicks = 2u;
	inline constexpr uint32_t kCanonicalPostMiiHudBustUnpausedTicks = 10u;
	inline constexpr uint32_t kLegacyUnpausedArmTargetTicks = 12u;
	inline constexpr uint32_t kCanonicalBattleAppFrameAtState6A = 2u;
	inline constexpr uint64_t kDefaultMatchPrngSeed = 0x534D345355533330ULL;
	inline constexpr uint64_t kSaltAcLoadComplete = 0x41434C4F41443031ULL;
	inline constexpr uint64_t kSaltAcTick1 = 0x41435449434B3031ULL;
	inline constexpr uint64_t kSaltAcTick3 = 0x41435449434B3033ULL;
	inline constexpr uint64_t kSaltBattleLoaderState5 = 0x424C535430303035ULL;
	inline constexpr uint64_t kSaltBattleLoaderState7 = 0x424C535430303037ULL;
	inline constexpr uint64_t kSaltStageInitVt74 = 0x535447494E493734ULL;
	inline constexpr uint64_t kSaltMarioMakerStageSetup = 0x4D4D4B5253544731ULL;
	inline constexpr uint32_t kMinReplaySimVersionForV0326PreFrame0Prng = 3u;
	inline constexpr uint32_t kMinReplaySimVersionForV0330PreFrame0Prng = 4u;
	inline constexpr uint32_t kMinReplayFormatVersionForV0322PreFrame0Pins = 3u;

	// Online and live spectate unconditionally apply 0.3.26 pre-Frame-0 PRNG hardening
	// (BattleInfo+0x18DC zeroing + kSaltAcLoadComplete/kSaltAcTick1/kSaltAcTick3).
	// Replay playback gates on sim_version >= 3 so older 0.3.25 sim_version==2 .sm4rep
	// files continue playing back with 0 S4SD sync digest drift.
	inline constexpr bool ShouldApplyV0326PreFrame0PrngHardening(
		bool isOnlineOrSpectate,
		bool isReplayPlayback,
		uint32_t replaySimVersion) noexcept
	{
		if (isReplayPlayback)
			return replaySimVersion >= kMinReplaySimVersionForV0326PreFrame0Prng;
		return isOnlineOrSpectate;
	}

	// Online and live spectate unconditionally apply 0.3.30 BattleLoader pre-Frame-0 PRNG
	// sealing (State5 0x02863804, State7 0x02863834 ItemManager::init, and mid-State7
	// Stage::vt+0x74 0x028648D8 sealing Pupupuland64 Normal/Omega BG flyer timers and all
	// other vt+0x74 stages). Replay playback gates on sim_version >= 4 so 0.3.25 (v2) and
	// 0.3.26..0.3.29 (v3) .sm4rep files continue playing back with 0 S4SD sync digest drift.
	inline constexpr bool ShouldApplyV0330PreFrame0PrngHardening(
		bool isOnlineOrSpectate,
		bool isReplayPlayback,
		uint32_t replaySimVersion) noexcept
	{
		if (isReplayPlayback)
			return replaySimVersion >= kMinReplaySimVersionForV0330PreFrame0Prng;
		return isOnlineOrSpectate;
	}

	// Competitive Stock-mode TIME! tiebreak policy (0.3.30):
	// Enabled across ALL modes (Ranked, Unranked, Direct, ALL Friend Rooms including Bo1/Free-Play
	// and FFA, and Offline Local Smash) so tied-stock TIME! matches award the win to the lower
	// displayed integer percent instead of entering retail Sudden Death. Exact same-stock +
	// exact same-integer-percent ties and 0-stock double KOs still fall through cleanly to
	// Sudden Death.
	inline constexpr bool ShouldUseCompetitiveTimeoutTiebreak(
		bool /*isOnlineMatch*/,
		bool /*isRanked*/,
		bool inRoom,
		bool /*isCompetitiveQueueOrDirect*/,
		uint8_t /*roomBestOf*/,
		bool /*teamBattle*/,
		uint8_t /*activePlayerCount*/,
		uint8_t suddenDeathMode = 0u) noexcept
	{
		if (inRoom && suddenDeathMode != 0u)
			return false;
		return true;
	}

	// Replay playback gates Stock TIME! tiebreak ONLY on legacy sim_version < 4 so saved
	// 0.3.25..0.3.29 replays stay bit-exact; all live matches (online & offline local Smash)
	// and sim_version >= 4 replays apply the tiebreak unless casual Room Sudden Death overrides it.
	inline constexpr bool ShouldApplyCompetitiveTimeoutTiebreakNow(
		bool /*setupCompetitiveTimeout*/,
		bool isReplayPlayback,
		uint32_t replaySimVersion,
		uint8_t suddenDeathMode = 0u) noexcept
	{
		if (suddenDeathMode != 0u)
			return false;
		if (isReplayPlayback)
			return replaySimVersion >= kMinReplaySimVersionForV0330PreFrame0Prng;
		return true;
	}

	// Returns true when an official game slug / mod name represents unmodified Vanilla Smash 4.
	// ResolveActiveOfficialGameSlug() returns "vanilla" when no mod overlay is active, whereas
	// normalized official rulesets use "smash4". Accepting all canonical vanilla spellings keeps
	// Vanilla-only rules (e.g. Supernova Bayonetta Stage Clause) active while excluding 4xM & mods.
	inline bool IsVanillaOfficialGameSlug(std::string_view slug) noexcept
	{
		return slug.empty() || slug == "vanilla" || slug == "smash4" || slug == "default";
	}

	inline bool IsModdedSmash4Game(std::string_view activeGameSlug,
	                               std::string_view activeModName) noexcept
	{
		return !IsVanillaOfficialGameSlug(activeGameSlug) ||
		       !IsVanillaOfficialGameSlug(activeModName);
	}

	inline bool IsVanillaRanked1v1BayoClauseEligible(
		bool rankedMode,
		bool teamBattle,
		bool inRoom,
		bool compact4xmHeader,
		std::string_view activeGameSlug,
		std::string_view activeModName) noexcept
	{
		return rankedMode && !teamBattle && !inRoom && !compact4xmHeader &&
		       IsVanillaOfficialGameSlug(activeGameSlug) &&
		       IsVanillaOfficialGameSlug(activeModName);
	}

	// Supernova Bayonetta Stage Clause (Vanilla Ranked 1v1):
	// If exactly one player picked Bayonetta (USA v304 ID 57), returns the non-Bayo side (0 or 1)
	// who gets immediate free pick of any legal Ranked stage (ignoring strikes, bans, linked bans,
	// and mDSR). Returns -1 if disabled, neither picked Bayo, or both picked Bayo (Bayo ditto).
	inline constexpr int ResolveVanillaRankedBayoClausePickerSide(
		bool enabled,
		uint8_t p1FighterId,
		uint8_t p2FighterId) noexcept
	{
		if (!enabled)
			return -1;
		const bool p1Bayo = (p1FighterId == 57u);
		const bool p2Bayo = (p2FighterId == 57u);
		if (p1Bayo == p2Bayo)
			return -1;
		return p1Bayo ? 1 : 0;
	}

	// Online, live spectate, and format_version >= 3 (.sm4rep v3, 0.3.25+) replays
	// unconditionally apply the 0.3.22..0.3.24 pre-Frame-0 determinism pins
	// (BattleScene+0x1E4 battleInitSeed, StageManager::updateMainStage 2+10 cap,
	// State 0x6A sync, and MainLoopSeam step pin).
	// Legacy format_version <= 2 (.sm4rep v1/v2, pre-0.3.25 such as 0.3.21) replays
	// bypass those pins during playback without ever affecting live netplay or v3+ replays.
	inline constexpr bool ShouldApplyV0322PreFrame0DeterminismPins(
		bool isOnlineOrSpectate,
		bool isReplayPlayback,
		uint32_t replayFormatVersion) noexcept
	{
		if (isReplayPlayback)
			return replayFormatVersion == 0u || replayFormatVersion >= kMinReplayFormatVersionForV0322PreFrame0Pins;
		return isOnlineOrSpectate;
	}

	// Clears active replay sim/format version & rule overrides inside OnRollbackMatchEnd()
	// once replay and spectate playback are actually disarmed (e.g. DisengageGameplayMatchRollback),
	// while preserving newly armed replay/spectate metadata across pre-launch RestoreBaseSnapshot().
	inline constexpr bool ShouldResetReplayMetadataOnRollbackMatchEnd(
		bool replayPlaybackStillArmed,
		bool spectatePlaybackStillArmed = false) noexcept
	{
		return !replayPlaybackStillArmed && !spectatePlaybackStillArmed;
	}

	// Recorded room-level rules & handicap policy restored during deterministic replay playback.
	struct ReplayRuleOverrides
	{
		bool active = false;
		uint8_t style = 1u;             // 0=Time, 1=Stock, 2=Coin
		uint8_t damageRatio = 10u;      // 5..20 (10 = 1.0x)
		uint8_t itemFrequency = 0u;     // 0=Off, 1=Low, 2=Medium, 3=High
		bool scoreDisplay = false;
		bool damageGauge = true;
		uint16_t handicapPct = 0u;      // 0..300
		std::array<uint32_t, 3> itemSwitchMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	};

	// Resolves authoritative replay playback rule overrides from parsed .sm4rep metadata
	// while staying 100% backward compatible with sim_version=2 and sim_version=3 files.
	inline constexpr ReplayRuleOverrides ResolveReplayRuleOverridesFromMeta(
		bool hasMatchSetup,
		uint8_t s4msStockCount,
		uint8_t s4msLaunchRateX10,
		uint32_t s4msRulesetBits,
		uint32_t replayFlags,
		uint16_t replayHandicapPct) noexcept
	{
		ReplayRuleOverrides out{};
		out.active = true;
		out.style = (hasMatchSetup && s4msStockCount == 0u) ? 0u : 1u;
		out.damageRatio = (hasMatchSetup && s4msLaunchRateX10 >= 5u && s4msLaunchRateX10 <= 20u)
			? s4msLaunchRateX10
			: 10u;
		const bool itemsOn =
			(hasMatchSetup && ((s4msRulesetBits & 0x01u) != 0u)) || // kRuleItemsOn
			((replayFlags & (1u << 3)) != 0u);                      // kReplayFlagItemsOn
		out.itemFrequency = itemsOn ? 2u : 0u;
		out.scoreDisplay = (out.style == 0u);
		out.damageGauge = true;
		out.handicapPct = (replayHandicapPct <= 300u) ? replayHandicapPct : 300u;
		return out;
	}

	// Resolves effective handicap policy for replay playback: arms Handicap On/Custom (mode=2)
	// capped to recorded handicapPct (<= 300%) when handicapPct > 0, and keeps Handicap Off
	// when handicapPct == 0 so standard 0%-handicap replays never inherit viewer/mod defaults.
	inline constexpr EffectiveHandicapPolicy ResolveReplayHandicapPolicy(
		const ReplayRuleOverrides& ov) noexcept
	{
		if (!ov.active || ov.handicapPct == 0u)
			return { 0u, 0u };
		const uint16_t clamped = (ov.handicapPct <= 300u) ? ov.handicapPct : 300u;
		return { 2u, clamped };
	}

	inline constexpr uint64_t ComputeSaltedPreFrame0PrngSeed(uint64_t matchSeed, uint64_t salt) noexcept
	{
		const uint64_t baseSeed = (matchSeed != 0ull) ? matchSeed : kDefaultMatchPrngSeed;
		const uint64_t mixed = baseSeed ^ salt;
		return (mixed != 0ull) ? mixed : (salt ^ kDefaultMatchPrngSeed);
	}

	inline constexpr bool ShouldCanonicalizeBattleInfoToDOnStageLoad(
		State state, bool isOnlineOrPlaybackMatch, bool isResimulating) noexcept
	{
		return state == State::LaunchingMatch && isOnlineOrPlaybackMatch && !isResimulating;
	}

	inline bool CanonicalizeBattleInfoToDBuffer(uint8_t* dst8Bytes) noexcept
	{
		if (!dst8Bytes)
			return false;
		std::memset(dst8Bytes, 0, 8u);
		return true;
	}

	// Retail BattleInfo + 0x18D8..0x18DA (0x02FFDF58): XStadium leader sentinel {0xFF, 0xFF, 0xFF}.
	inline bool CanonicalizeBattleInfoXStadiumLeaderBuffer(uint8_t* dst3Bytes) noexcept
	{
		if (!dst3Bytes)
			return false;
		dst3Bytes[0] = 0xFFu;
		dst3Bytes[1] = 0xFFu;
		dst3Bytes[2] = 0xFFu;
		return true;
	}

	// Retail BattleInfo + 0x18E4..0x1903 (0x02FFDF98..0x02FFDFD4):
	//   +0x00..+0x07: Wii Fit Studio 7-activity shuffle bag {0xFF, 0, 1, 2, 3, 4, 5, 6}
	//                 (prevents 0 vs 200 MasterPrng::Slot0 draw skew in 0x02CDE260 across peers)
	//   +0x08..+0x1F: StageEdit (2B) + reserved padding (22B) zeroed.
	inline bool CanonicalizeBattleInfoStageSyncMidBuffer(uint8_t* dst32Bytes) noexcept
	{
		if (!dst32Bytes)
			return false;
		std::memset(dst32Bytes, 0, 32u);
		dst32Bytes[0] = 0xFFu;
		for (uint8_t i = 0u; i < 7u; ++i)
			dst32Bytes[1u + i] = i;
		return true;
	}

	// Retail BattleInfo + 0x1904..0x190F (0x02FFDFD8..0x02FFDFF8):
	//   12 bytes of StgMarioMaker theme group, prior-match theme history, and 32-bit terrain seed.
	//   Cleared right before 0x03010DC4 (MarioMaker::RollThemeAndSeed) + salted MasterPrng reseed
	//   so all peers and replays roll identical themes and procedural layouts before StageLoader.
	inline bool CanonicalizeBattleInfoMarioMakerBuffer(uint8_t* dst12Bytes) noexcept
	{
		if (!dst12Bytes)
			return false;
		std::memset(dst12Bytes, 0, 12u);
		return true;
	}

	// Online SaveData firewall for ItemManager::CanDropReward (0x03055D10):
	// Suppresses CD / Custom Bag / Trophy reward drops (which query local SaveData [0x102FDCFC])
	// across both live simulation and rollback resimulation frames during online, live spectate,
	// and sim_version >= 4 replay matches, leaving offline matches and v2/v3 replays untouched.
	inline constexpr bool ShouldSuppressRewardItemDropsInMatch(
		State state,
		bool applyV0330) noexcept
	{
		return applyV0330 &&
		       (state == State::LaunchingMatch || state == State::InMatchRollback);
	}

	// Online Miiverse nn_olv2 firewall for OlvMgr::StartDownloadMiiverseStagePosts (0x02A107D0):
	// Suppresses asynchronous Miiverse stage-post downloads (sole caller 0x026501A8 in
	// MiiversePostMgr::startLoad) during online, live spectate, and replay matches so peers
	// with Pretendo/NNID console credentials stay bit-identical with standard BYOF peers
	// (where olvMgr+0x67 == 0 already causes 0x02A107D0 to return 0 immediately).
	inline constexpr bool ShouldSuppressMiiverseStagePostDownload(
		State state,
		bool isOnlineOrPlayback) noexcept
	{
		return isOnlineOrPlayback &&
		       (state == State::LaunchingMatch || state == State::InMatchRollback);
	}

	inline constexpr uint64_t SelectPreFrame0StageTickReseedSalt(
		bool allowTick,
		bool stagePaused,
		bool isNetOrReplay,
		bool isResimulating,
		uint32_t prevTicks,
		uint32_t nextTicks) noexcept
	{
		if (!allowTick || stagePaused || !isNetOrReplay || isResimulating)
			return 0ull;
		if (prevTicks == 0u && nextTicks == 1u)
			return kSaltAcTick1;
		if (prevTicks == kCanonicalPreState6AStageUpdateTicks &&
		    nextTicks == kCanonicalPreState6AStageUpdateTicks + 1u)
			return kSaltAcTick3;
		return 0ull;
	}

	uint32_t ComputeCanonicalBattleInitSeed(uint64_t matchSeed) noexcept;

	struct PreFrame0LaunchSyncState
	{
		std::atomic<bool> hasPostMiiHudBustHook{ false };
		std::atomic<bool> postMiiHudBustReached{ false };
		std::atomic<uint32_t> postMiiHudBustUnpausedTicks{ 0u };
		std::atomic<uint32_t> canonicalizedMiiMotionCount{ 0u };

		void ResetForLaunch() noexcept
		{
			postMiiHudBustReached.store(false, std::memory_order_release);
			postMiiHudBustUnpausedTicks.store(0u, std::memory_order_release);
			canonicalizedMiiMotionCount.store(0u, std::memory_order_release);
		}

		bool TryMarkPostMiiHudBustReached() noexcept
		{
			return !postMiiHudBustReached.exchange(true, std::memory_order_acq_rel);
		}
	};

	struct PreFrame0UnpausedArmDecision
	{
		bool shouldArm = false;
		bool waitedForPostMiiHudBust = false;
		uint32_t rawUnpausedTicks = 0u;
		uint32_t postMiiHudBustTicks = 0u;
	};

	// Gates StageManager::updateMainStage (0x03164B80) called from BattleApp::update (0x02FF4EDC)
	// during LaunchingMatch (net/replay):
	// - Never charges paused no-op calls (StageManager+0xD0 != 0, set by MiiHudBust 0x0316505C
	//   during state 0x69) against the canonical tick budget because retail 0x03164BD0 early-returns.
	// - Caps active pre-state-0x6A stage ticks at preState6ACap (2) while state 0x69 polls Core 1.
	// - Executes exactly targetTicks (12) real ticks total before Frame-0 engage so moving stages
	//   and Animal Crossing timers stay in exact phase across Mii and non-Mii matches.
	inline constexpr bool EvaluatePreFrame0StageTickGate(
		bool isLaunchingMatch,
		bool isNetOrReplay,
		bool fromBattleAppUpdate,
		uint32_t& tickCountInOut,
		uint32_t targetTicks = kCanonicalPreFrame0StageUpdateTicks,
		bool stagePaused = false,
		bool gateOnPostMiiHudBust = false,
		bool postMiiHudBustReached = true,
		uint32_t preState6ACap = kCanonicalPreState6AStageUpdateTicks) noexcept
	{
		if (!isLaunchingMatch || !isNetOrReplay || !fromBattleAppUpdate)
			return true;
		if (stagePaused)
			return true;
		const uint32_t activeCap = (gateOnPostMiiHudBust && !postMiiHudBustReached)
			? std::min(preState6ACap, targetTicks)
			: targetTicks;
		if (tickCountInOut >= activeCap)
			return false;
		++tickCountInOut;
		return true;
	}

	// Authoritative Frame-0 Rollback arm gate in MeleePause::State_Unpaused (0x02FC5D54):
	// - Waits until BattleScene::state 0x6A (0x02FF27A4, post-MiiHudBust) has been reached so
	//   variable Core-1 Mii offscreen bust capture duration (state 0x69) can never shift
	//   BattleScene state phase at simFrame=0 or arm Rollback mid-MiiHudBust in multi-Mii matches.
	// - Counts kCanonicalPostMiiHudBustUnpausedTicks (10) post-state-0x6A ticks (= raw tick 12
	//   on 0-Mii matches, preserving bit-exact 4glory-jit crossplay parity).
	inline constexpr PreFrame0UnpausedArmDecision EvaluatePreFrame0UnpausedArmGate(
		bool isNetOrReplay,
		bool isTestWarmup,
		bool alreadyPendingEngage,
		bool hasPostMiiHudBustHook,
		bool postMiiHudBustReached,
		bool hasStageUpdateMainHook,
		uint32_t stageUpdateTicks,
		uint32_t testWarmupTargetTicks,
		uint32_t& rawUnpausedTicksInOut,
		uint32_t& postMiiHudBustTicksInOut,
		uint32_t postMiiHudBustTargetTicks = kCanonicalPostMiiHudBustUnpausedTicks,
		uint32_t legacyTargetTicks = kLegacyUnpausedArmTargetTicks,
		uint32_t stageTicksTarget = kCanonicalPreFrame0StageUpdateTicks) noexcept
	{
		PreFrame0UnpausedArmDecision out{};
		out.rawUnpausedTicks = rawUnpausedTicksInOut;
		out.postMiiHudBustTicks = postMiiHudBustTicksInOut;
		if ((!isNetOrReplay && !isTestWarmup) || alreadyPendingEngage)
			return out;

		++rawUnpausedTicksInOut;
		out.rawUnpausedTicks = rawUnpausedTicksInOut;
		if (isTestWarmup)
		{
			out.shouldArm = (rawUnpausedTicksInOut >= testWarmupTargetTicks);
			return out;
		}

		const bool stageTicksReady = !hasStageUpdateMainHook || (stageUpdateTicks >= stageTicksTarget);
		if (hasPostMiiHudBustHook)
		{
			if (!postMiiHudBustReached)
			{
				out.waitedForPostMiiHudBust = true;
				return out;
			}
			++postMiiHudBustTicksInOut;
			out.postMiiHudBustTicks = postMiiHudBustTicksInOut;
			out.shouldArm = (postMiiHudBustTicksInOut >= postMiiHudBustTargetTicks && stageTicksReady);
			return out;
		}

		out.shouldArm = (rawUnpausedTicksInOut >= legacyTargetTicks && stageTicksReady);
		return out;
	}

	inline constexpr bool IsMiiHudBustPoseMotionKind(uint32_t motionKind) noexcept
	{
		return motionKind == 0x25Au || motionKind == 0x256u || motionKind == 0x260u;
	}

	// Canonicalizes residual MiiHudBust (0x029C6C9C -> 0x02BF032C) MotionModuleImpl frame
	// cursors (+0x3C frame, +0x40 prev_frame, +0x44 saved_frame, +0x4C sub_frame,
	// +0x50 prev_sub_frame) to IEEE-754 +0.0f when a fighter enters BattleScene::state 0x6A
	// still holding a MiiHudBust pose (0x25A Brawler / 0x256 Swordfighter / 0x260 Gunner).
	// Leaves all non-Mii and non-bust-pose MotionModule buffers completely untouched.
	inline bool CanonicalizeMiiHudBustResidualMotionBuffer(uint8_t* motionBase96Bytes) noexcept
	{
		if (!motionBase96Bytes)
			return false;
		const uint32_t motionKind =
			(static_cast<uint32_t>(motionBase96Bytes[0x38u]) << 24) |
			(static_cast<uint32_t>(motionBase96Bytes[0x39u]) << 16) |
			(static_cast<uint32_t>(motionBase96Bytes[0x3Au]) << 8) |
			static_cast<uint32_t>(motionBase96Bytes[0x3Bu]);
		if (!IsMiiHudBustPoseMotionKind(motionKind))
			return false;
		auto writeZeroBe32 = [&](size_t off) noexcept {
			motionBase96Bytes[off + 0u] = 0u;
			motionBase96Bytes[off + 1u] = 0u;
			motionBase96Bytes[off + 2u] = 0u;
			motionBase96Bytes[off + 3u] = 0u;
		};
		writeZeroBe32(0x3Cu); // frame = 0.0f
		writeZeroBe32(0x40u); // prev_frame = 0.0f
		writeZeroBe32(0x44u); // saved_frame = 0.0f
		writeZeroBe32(0x4Cu); // sub_frame = 0.0f
		writeZeroBe32(0x50u); // prev_sub_frame = 0.0f
		return true;
	}

	// Pins Smash 4 MainLoop stepCount (*(0x1042B9A4)) to 1 during active gameplay rollback and
	// post-OnSimStart net/replay launch so Mii offscreen FFL bake / sync Vulkan compile stalls
	// (>5 VSyncs clamped to 0 at 0x033F38A4) can never advance g_simFrame without Scene::Update.
	inline constexpr bool ShouldPinMainLoopUpdateStepsToOne(
		State curState, bool onSimStartReached, bool isNetOrReplay) noexcept
	{
		return curState == State::InMatchRollback ||
		       (curState == State::LaunchingMatch && onSimStartReached && isNetOrReplay);
	}

	// Hard-suppresses Smash 4's mid-frame catch-up Scene::Update predicate (0x033F3AA8)
	// whenever MainLoop step pinning is active so leftover g_vsyncCount >= 1 can never
	// execute a second Scene::Update inside a single GX2SwapScanBuffers rollback frame.
	inline constexpr bool ShouldSuppressMidFrameCatchupUpdate(
		State curState, bool onSimStartReached, bool isNetOrReplay) noexcept
	{
		return ShouldPinMainLoopUpdateStepsToOne(curState, onSimStartReached, isNetOrReplay);
	}

	// Symmetric pre-BuildMatchFromCSS LocalCssBlock[slot]+0x40 Mii SaveData slot selector:
	// - Online netplay matches MUST inject identical canonical class default slot (0/1/2) on ALL
	//   peers before BuildMatchFromCSS (0x03013228); actual synchronized Mii FFL/outfit/hat/specials
	//   are injected symmetrically via InjectGuestMiiManagerSlots + ApplyPostBuildMatchSetup.
	// - Local offline / Waiting Room preserves the user's SaveData Mii slot.
	template <typename LocalSlotResolverFn, typename RemoteSlotResolverFn>
	inline uint32_t ResolvePreBuildCssMiiSaveSlot(
		uint8_t fighterId,
		bool isNetSession,
		bool isLocalSlot,
		LocalSlotResolverFn&& resolveLocalSlot,
		RemoteSlotResolverFn&& resolveRemoteSlot) noexcept
	{
		if (fighterId < 1u || fighterId > 3u)
			return 0xFFFFFFFFu;
		if (isNetSession)
			return static_cast<uint32_t>(fighterId - 1u);
		return isLocalSlot ? resolveLocalSlot() : resolveRemoteSlot();
	}

	// Resolves which opponent's live S4SS hovered stage should drive the Ranked SSS Hero Preview
	// and BLASTZONES card while waiting on the opponent's turn (1v1 and 2v2 Teams).
	struct RemoteSssHoverTarget
	{
		bool valid = false;
		uint8_t stageId = 0xFFu;
		bool isOmega = false;
		int sourceSlot = -1;
	};

	inline RemoteSssHoverTarget ResolveActiveRemoteSssHoverTarget(
		bool rankedSssActive,
		bool stageLocked,
		bool localCanAct,
		int activeTurnSlot,
		int localSlot,
		const std::array<bool, 4>& slotValid,
		const std::array<uint8_t, 4>& slotStageId,
		const std::array<uint8_t, 4>& slotIsOmega,
		const std::array<uint64_t, 4>& slotLastSeenMs,
		uint64_t nowMs) noexcept
	{
		RemoteSssHoverTarget out{};
		if (!rankedSssActive || stageLocked || localCanAct)
			return out;
		auto trySlot = [&](int s) noexcept -> bool {
			if (s < 0 || s >= 4 || s == localSlot)
				return false;
			if (!slotValid[s])
				return false;
			const uint8_t sid = slotStageId[s];
			if (sid == 0u || sid == 0xFFu)
				return false;
			const uint64_t seen = slotLastSeenMs[s];
			if (seen != 0ull && (nowMs < seen || (nowMs - seen) > kSssRemoteCursorTimeoutMs))
				return false;
			out.valid = true;
			out.stageId = sid;
			out.isOmega = (slotIsOmega[s] != 0u);
			out.sourceSlot = s;
			return true;
		};
		if (activeTurnSlot >= 0 && activeTurnSlot < 4)
		{
			if (trySlot(activeTurnSlot))
				return out;
		}
		uint64_t bestSeen = 0ull;
		for (int s = 0; s < 4; ++s)
		{
			if (s == localSlot || !slotValid[s])
				continue;
			const uint8_t sid = slotStageId[s];
			if (sid == 0u || sid == 0xFFu)
				continue;
			const uint64_t seen = slotLastSeenMs[s];
			if (seen != 0ull && (nowMs < seen || (nowMs - seen) > kSssRemoteCursorTimeoutMs))
				continue;
			if (!out.valid || seen >= bestSeen)
			{
				bestSeen = seen;
				out.valid = true;
				out.stageId = sid;
				out.isOmega = (slotIsOmega[s] != 0u);
				out.sourceSlot = s;
			}
		}
		return out;
	}

	inline constexpr uint64_t kRankedSssSelectedStageHighlightBeatMs = 500ull;

	// Non-blocking bounded decided-stage ACK coordinator for turn-based Ranked / Room SSS (#300/#275).
	// Replaces the instant <0.1ms un-ACKed 3-packet burst + immediate CloseS4ssSocket() with spaced
	// 50ms S4SS retransmits until all peers return kS4ssFlagDecidedAck or maxWaitMs (600ms) elapses,
	// optionally holding a brief (~500ms) selected-stage highlight beat before transitioning.
	struct TurnBasedSssDecidedAckState
	{
		static constexpr uint64_t kDefaultMaxWaitMs = 600ull;
		static constexpr uint64_t kDefaultResendIntervalMs = 50ull;

		bool active = false;
		bool localDecided = false;
		uint16_t decidedStage = 0xFFFFu;
		uint8_t decidedForm = 0u;
		uint8_t actorSlot = 0u;
		uint8_t expectedPeerMask = 0u;
		uint8_t ackedPeerMask = 0u;
		uint64_t startMs = 0ull;
		uint64_t nextSendMs = 0ull;
		uint64_t minDisplayMs = 0ull;
		uint64_t maxWaitMs = kDefaultMaxWaitMs;
		uint64_t resendIntervalMs = kDefaultResendIntervalMs;

		void Reset() noexcept
		{
			*this = TurnBasedSssDecidedAckState{};
		}

		void Arm(uint8_t localSlot,
		         uint8_t peerMask,
		         uint16_t stageId,
		         uint8_t stageForm,
		         uint64_t nowMs,
		         bool decidedLocally = true,
		         uint64_t waitMs = kDefaultMaxWaitMs,
		         uint64_t resendMs = kDefaultResendIntervalMs,
		         uint64_t minBeatMs = 0ull) noexcept
		{
			active = true;
			localDecided = decidedLocally;
			decidedStage = stageId;
			decidedForm = (stageForm != 0u) ? 1u : 0u;
			actorSlot = localSlot;
			expectedPeerMask = decidedLocally
				? static_cast<uint8_t>(peerMask & ~(1u << std::min<uint8_t>(localSlot, 7u)))
				: 0u;
			ackedPeerMask = 0u;
			startMs = nowMs;
			nextSendMs = nowMs;
			const uint64_t effWait = (waitMs > 0ull) ? waitMs : kDefaultMaxWaitMs;
			minDisplayMs = std::min(minBeatMs, effWait);
			maxWaitMs = effWait;
			resendIntervalMs = (resendMs > 0ull) ? resendMs : kDefaultResendIntervalMs;
		}

		bool OnPeerAck(uint8_t peerSlot) noexcept
		{
			if (!active || peerSlot >= 8u)
				return false;
			const uint8_t bit = static_cast<uint8_t>(1u << peerSlot);
			if ((expectedPeerMask & bit) == 0u || (ackedPeerMask & bit) != 0u)
				return false;
			ackedPeerMask |= bit;
			return true;
		}

		bool AllPeersAcked() const noexcept
		{
			return (expectedPeerMask == 0u) || ((ackedPeerMask & expectedPeerMask) == expectedPeerMask);
		}

		bool HasMinDisplayElapsed(uint64_t nowMs) const noexcept
		{
			if (minDisplayMs == 0ull)
				return true;
			return (nowMs >= startMs) && ((nowMs - startMs) >= minDisplayMs);
		}

		bool ShouldSendNow(uint64_t nowMs) noexcept
		{
			if (!active)
				return false;
			if (nowMs >= nextSendMs)
			{
				nextSendMs = nowMs + resendIntervalMs;
				return true;
			}
			return false;
		}

		bool ShouldFinishNow(uint64_t nowMs) const noexcept
		{
			if (!active)
				return false;
			if ((nowMs >= startMs) && ((nowMs - startMs) >= maxWaitMs))
				return true;
			return AllPeersAcked() && HasMinDisplayElapsed(nowMs);
		}
	};

	// #303: Mutual in-game desync propagation & abort classification helpers.
	inline constexpr int kDesyncAbortBroadcastStride = 15;

	inline constexpr bool ShouldBroadcastDesyncAbortAtCountdown(bool latchedNow, int remainingTicks) noexcept
	{
		if (latchedNow)
			return true;
		return remainingTicks > 0 && (remainingTicks % kDesyncAbortBroadcastStride) == 0;
	}

	struct AbortClassificationResult
	{
		bool isDesyncAbort = false;
		bool isPeerDiscAbort = false;
		bool isLocalLrasAbort = false;
	};

	// Preserve the already-opened pre-match relay socket (g_persistentPreMatchRelay) when exiting
	// Practice-while-queuing after ExchangePreMatchPicks succeeded (including PendingPingCheck,
	// S4CP, S4SS, or direct launch); only tear it down on Mismatch or manual Practice cancellation.
	inline constexpr bool ShouldPreservePreMatchTransportOnPracticeExit(
		bool matchPreMatchSucceeded,
		bool manualPracticeCancel) noexcept
	{
		return matchPreMatchSucceeded && !manualPracticeCancel;
	}

	// Returns true ONLY when an incoming remote kSetupActionLrasAbort is permitted to trigger
	// an immediate clean LRAS exit (strictly blocked in Ranked and after desync latch).
	inline constexpr bool ShouldAcceptRemoteLrasAbortForMatch(
		bool rankedMode,
		bool desyncDetectedInGame) noexcept
	{
		return IsManualLrasAllowedForMatch(rankedMode) && !desyncDetectedInGame;
	}

	struct RemoteLrasPollDecision
	{
		bool fireRemoteLras = false;
		bool clearPeerDisconnectedLatch = false;
		bool allowDisconnectWatchdog = true;
	};

	// Post-desync-latch arbitration between remote kSetupActionLrasAbort and peer disconnect:
	// MUST run AFTER same-tick local/remote desync detection has latched desyncDetectedInGame,
	// so active or same-tick desync always completes its 90f banner & CrossplayDigestV2 exchange,
	// while in non-Ranked non-desync matches remote LRAS overrides race-arriving peer disconnects.
	inline constexpr RemoteLrasPollDecision ResolveRemoteLrasPollDecision(
		bool rankedMode,
		bool desyncDetectedInGame,
		bool hasRemoteLrasAbort,
		bool peerDisconnectedLatched) noexcept
	{
		RemoteLrasPollDecision out{};
		if (hasRemoteLrasAbort && ShouldAcceptRemoteLrasAbortForMatch(rankedMode, desyncDetectedInGame))
		{
			out.fireRemoteLras = true;
			out.clearPeerDisconnectedLatch = peerDisconnectedLatched;
			out.allowDisconnectWatchdog = false;
			return out;
		}
		out.allowDisconnectWatchdog = !desyncDetectedInGame;
		return out;
	}

	// Once in-game desync is latched (locally or via remote kSetupActionDesyncAbort),
	// mutual desync ALWAYS takes priority over peer disconnect so Peer B posts kind="desync"
	// instead of opponent_left when Peer A disconnects first (#303).
	inline constexpr AbortClassificationResult ResolveAbortClassification(
		bool isDesyncAbort,
		bool desyncDetectedInGame,
		bool isPeerDiscAbort,
		bool peerDisconnectedLatched,
		bool isLocalLrasAbort) noexcept
	{
		AbortClassificationResult out{};
		if (isDesyncAbort || desyncDetectedInGame)
		{
			out.isDesyncAbort = true;
			return out;
		}
		if (isPeerDiscAbort || peerDisconnectedLatched)
		{
			out.isPeerDiscAbort = true;
			return out;
		}
		out.isLocalLrasAbort = isLocalLrasAbort;
		return out;
	}

	// #278: Map a compacted match handover player (ho.players[i]) back to its authoritative Room / CSS
	// slot (0..3) when a lower-indexed room member is sitting out or watching (e.g. P1+P3 while P2 sits out).
	inline int ResolveMatchPlayerRoomSlot(
		const BrawlOnlineCore::RoomSnapshot& rm,
		const BrawlOnlineCore::MatchedPlayer& hoPlayer) noexcept
	{
		const int nSlots = static_cast<int>(rm.slots.size());
		if (nSlots <= 0)
			return (hoPlayer.slot >= 0 && hoPlayer.slot < 8) ? hoPlayer.slot : -1;

		if (hoPlayer.isLocal && rm.localSlot >= 0 && rm.localSlot < nSlots)
			return rm.localSlot;

		if (!hoPlayer.connectCode.empty())
		{
			int fallbackOcc = -1;
			for (int s = 0; s < nSlots; ++s)
			{
				const auto& rsl = rm.slots[static_cast<size_t>(s)];
				if (!rsl.occupied || rsl.code != hoPlayer.connectCode)
					continue;
				if (!rsl.sittingOut && !rsl.watching)
					return s;
				if (fallbackOcc < 0)
					fallbackOcc = s;
			}
			if (fallbackOcc >= 0)
				return fallbackOcc;
		}

		if (!hoPlayer.displayName.empty())
		{
			int fallbackOcc = -1;
			for (int s = 0; s < nSlots; ++s)
			{
				const auto& rsl = rm.slots[static_cast<size_t>(s)];
				if (!rsl.occupied || rsl.name != hoPlayer.displayName)
					continue;
				if (!rsl.sittingOut && !rsl.watching)
					return s;
				if (fallbackOcc < 0)
					fallbackOcc = s;
			}
			if (fallbackOcc >= 0)
				return fallbackOcc;
		}

		// Fallback: compact match slot index -> N-th occupied playing (non-sitting-out, non-watching) room slot.
		if (hoPlayer.slot >= 0)
		{
			int activeOrdinal = 0;
			for (int s = 0; s < nSlots; ++s)
			{
				const auto& rsl = rm.slots[static_cast<size_t>(s)];
				if (rsl.occupied && !rsl.sittingOut && !rsl.watching)
				{
					if (activeOrdinal == hoPlayer.slot)
						return s;
					++activeOrdinal;
				}
			}
		}

		return (hoPlayer.slot >= 0 && hoPlayer.slot < nSlots) ? hoPlayer.slot : -1;
	}

	inline int ResolveLocalRoomCssSlot(
		bool inRoom,
		const BrawlOnlineCore::RoomSnapshot& rm,
		int fallbackMatchSlot) noexcept
	{
		if (!inRoom)
			return 0;
		if (rm.inRoom && rm.localSlot >= 0 && rm.localSlot < 8)
			return rm.localSlot;
		if (fallbackMatchSlot >= 0 && fallbackMatchSlot < 8)
			return fallbackMatchSlot;
		return 0;
	}

	// Online-only CSS duplicate-costume selection gate (zero offline/local impact).
	inline constexpr bool ShouldAllowDuplicateCssCostume(bool isOnlineCss) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		return smash4_online::guest_layout::should_allow_duplicate_css_costume(isOnlineCss);
#else
		return isOnlineCss;
#endif
	}

	// Online same-skin costume preservation (1v1, 2v2 Teams, FFA, 3P-8P):
	// Preserves exact duplicate (fighterId, costumeId) picks across all active online slots so
	// players can use the same skin while the native Smash 4 Team-Ditto brightened overlay
	// (MatchPlayerSetup+0x07 sub_color) handles visual clarity. Sanitizes only sentinel 0xFF -> 0,
	// preserving all Vanilla (0..15) and mod-expanded (0..254) costumes and Random preference bytes.
	template <typename CostumeCountFn>
	inline void ResolveMatchSetupColorClashes(MatchSetup& setup, CostumeCountFn&& resolveCostumeCount) noexcept
	{
		(void)resolveCostumeCount;
		for (size_t i = 0; i < setup.players.size(); ++i)
		{
			auto& p = setup.players[i];
			if (!p.active || p.fighterId == 0xFFu || IsRandomFighterUiOrInternalId(p.fighterId))
				continue;
#if defined(ENABLE_4GLORY_PLUGIN)
			p.costumeId = smash4_online::guest_layout::sanitize_online_same_skin_costume_id(p.costumeId);
#else
			if (p.costumeId >= 0xFFu)
				p.costumeId = 0u;
#endif
		}
	}

	struct SameSkinSlotInput
	{
		bool active = false;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;
		bool isMii = false;
	};

	// Pure SSOT native sub_color tier computation mirroring retail 0x02FF5F80 for ALL online
	// matches (1v1, 2v2 Teams, FFA, 3P-8P) while clamping to live fighter_param_etc table bounds.
	inline std::array<uint8_t, 8> ComputeSameSkinSubColors(
		const std::array<SameSkinSlotInput, 8>& slots,
		uint32_t tableEntryCount,
		bool onlineMatchEnabled) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::array<smash4_online::guest_layout::SameSkinSlotInput, 8> glSlots{};
		for (size_t i = 0u; i < 8u; ++i)
		{
			glSlots[i].active = slots[i].active;
			glSlots[i].fighter_id = slots[i].fighterId;
			glSlots[i].costume_id = slots[i].costumeId;
			glSlots[i].is_mii = slots[i].isMii;
		}
		return smash4_online::guest_layout::compute_same_skin_sub_colors(
			glSlots, tableEntryCount, onlineMatchEnabled);
#else
		std::array<uint8_t, 8> out{};
		if (!onlineMatchEnabled || tableEntryCount <= 1u)
			return out;
		const uint8_t maxTier = static_cast<uint8_t>(std::min<uint32_t>(tableEntryCount - 1u, 7u));
		for (size_t i = 0u; i < 8u; ++i)
		{
			const auto& cur = slots[i];
			if (!cur.active || cur.fighterId == 0xFFu || cur.isMii)
				continue;
			uint8_t dupCount = 0u;
			for (size_t j = 0u; j < i; ++j)
			{
				const auto& prev = slots[j];
				if (!prev.active || prev.fighterId == 0xFFu || prev.isMii)
					continue;
				if (prev.fighterId == cur.fighterId && prev.costumeId == cur.costumeId)
					++dupCount;
			}
			out[i] = std::min<uint8_t>(dupCount, maxTier);
		}
		return out;
#endif
	}

	inline std::array<uint8_t, 8> ResolveMatchSetupSameSkinSubColors(
		const MatchSetup& setup,
		uint32_t tableEntryCount,
		bool onlineMatchEnabled) noexcept
	{
		std::array<SameSkinSlotInput, 8> inputs{};
		for (size_t i = 0u; i < 8u; ++i)
		{
			const auto& p = setup.players[i];
			const bool isRandom = IsRandomFighterUiOrInternalId(p.fighterId);
			inputs[i].active = p.active && p.fighterId != 0xFFu && !isRandom;
			inputs[i].fighterId = p.fighterId;
			inputs[i].costumeId = (p.costumeId < 0xFFu) ? p.costumeId : 0u;
			inputs[i].isMii = (p.fighterId >= 1u && p.fighterId <= 3u);
		}
		return ComputeSameSkinSubColors(inputs, tableEntryCount, onlineMatchEnabled);
	}

	// #300: Only Game 2+ post-strike character counterpick (skipStageStrike && winnerSlot >= 0)
	// may pack a decided stage into S4CP; Game 1 blind char pick MUST NEVER leak default stageId=1.
	inline constexpr bool ShouldPackS4cpDecidedStage(
		bool isRematch,
		bool skipStageStrike,
		int winnerSlot,
		uint8_t decidedStageId) noexcept
	{
		return !isRematch && skipStageStrike && winnerSlot >= 0 &&
		       decidedStageId != 0u && decidedStageId != 0xFFu;
	}

	// #300: Waiting peer on Game 2+ turn-based SSS may adopt a decided stage from an incoming S4CP
	// recovery packet ONLY on game > 1, !myTurn, and for a legal non-struck non-DSR-locked stage.
	inline bool CanAdoptS4cpDecidedStageOnSss(
		bool anyonePicksMode,
		uint32_t gameNum,
		bool myTurn,
		bool freePickAllStages,
		uint8_t stageId,
		const std::vector<uint8_t>& page,
		const std::vector<uint8_t>& omegaStages,
		const std::vector<uint8_t>& struck,
		const std::vector<uint8_t>& dsrLocked) noexcept
	{
		if (anyonePicksMode || gameNum <= 1u || myTurn)
			return false;
		if (stageId == 0u || stageId == 0xFFu)
			return false;
		if (freePickAllStages)
			return true;
		const bool inPool =
			(std::find(page.begin(), page.end(), stageId) != page.end()) ||
			(std::find(omegaStages.begin(), omegaStages.end(), stageId) != omegaStages.end());
		if (!inPool)
			return false;
		if (std::find(struck.begin(), struck.end(), stageId) != struck.end())
			return false;
		if (std::find(dsrLocked.begin(), dsrLocked.end(), stageId) != dsrLocked.end())
			return false;
		return true;
	}

	// #174: Gate S4MS room-rules completion on S4IM receipt whenever Host enabled items (itemFrequency > 0)
	// so Guests never silently fall back to all-items-ON and desync on dropped S4IM packets.
	inline constexpr bool EvaluateS4msItemMaskBarrier(
		bool isHostSlot0,
		bool expectRoomRules,
		bool receivedRoomRules,
		uint8_t syncedItemFrequency,
		bool receivedItemMask) noexcept
	{
		if (isHostSlot0 || !expectRoomRules)
			return true;
		if (!receivedRoomRules)
			return false;
		if (syncedItemFrequency > 0u && !receivedItemMask)
			return false;
		return true;
	}

	struct S4msPreMatchBarrierDecision
	{
		bool shouldComplete = false;
		bool applyItemMaskFallback = false;
	};

	// Independently tracks Mii companion grace vs S4RM room-rules receipt vs S4IM item-mask grace:
	// - When Host advertised S4RM (expectRoomRules), Guest MUST NEVER bypass receivedRoomRules on
	//   450ms miiGraceExpired and compute S4SK against stale default/previous-match rules (#309).
	// - When a peer explicitly advertised S4MP (advertisedMiiMissing), do NOT prematurely drop their
	//   Mii on 450ms miiGraceExpired (which forces hasMii=0 vs 1 S4SK mismatch); keep 450ms grace
	//   strictly for legacy Mii peers that did not advertise S4MP.
	// - An expired Mii grace never short-circuits an active S4IM wait or skips the fail-closed
	//   items-OFF fallback (#174).
	inline constexpr S4msPreMatchBarrierDecision EvaluateS4msPreMatchBarrierDecision(
		bool isHostSlot0,
		bool allGotBase,
		bool allGotMii,
		bool miiGraceExpired,
		bool expectRoomRules,
		bool receivedRoomRules,
		uint8_t syncedItemFrequency,
		bool receivedItemMask,
		bool itemMaskGraceExpired,
		bool advertisedMiiMissing = false,
		bool expectCustomSpecials = false,
		bool allGotCustomSpecials = true,
		bool customSpecialsGraceExpired = false,
		bool expectDlcCaps = false,
		bool allGotDlcCaps = true,
		bool dlcCapsGraceExpired = false) noexcept
	{
		S4msPreMatchBarrierDecision out{};
		if (!allGotBase)
			return out;
		const bool miiSatisfied = allGotMii || (!advertisedMiiMissing && miiGraceExpired);
		const bool customSpecSatisfied = !expectCustomSpecials || allGotCustomSpecials || customSpecialsGraceExpired;
		const bool dlcCapsSatisfied = !expectDlcCaps || allGotDlcCaps || dlcCapsGraceExpired;
		const bool needItemMask =
			!isHostSlot0 && expectRoomRules && receivedRoomRules &&
			syncedItemFrequency > 0u && !receivedItemMask;
		const bool itemMaskSatisfied = !needItemMask || itemMaskGraceExpired;
		const bool roomRulesSatisfied =
			(isHostSlot0 || !expectRoomRules || receivedRoomRules) &&
			itemMaskSatisfied &&
			customSpecSatisfied;
		if (miiSatisfied && roomRulesSatisfied && dlcCapsSatisfied)
		{
			out.shouldComplete = true;
			out.applyItemMaskFallback = needItemMask && itemMaskGraceExpired;
		}
		return out;
	}

	// Fail-closed S4IM timeout fallback: never silently fabricate all-items-ON (0xFFFFFFFF)
	// when Host's 96-bit item switch mask fails to arrive within 2500ms; force items OFF
	// (competitive default) so mismatched item states cannot slip into gameplay silently.
	inline constexpr void ResolveS4imTimeoutFallback(
		bool /*inRoomMode*/,
		uint8_t& ioItemFrequency,
		std::array<uint32_t, 3>& outItemSwitchMask) noexcept
	{
		ioItemFrequency = 0u;
		outItemSwitchMask = { 0u, 0u, 0u };
	}

	// Exact replay BGM resolution (backward-compatible: 0xFF means stage default / legacy replay).
	inline constexpr uint8_t ResolveReplayBgmId(
		uint8_t setupBgmId,
		uint8_t observedBgmId = 0xFFu) noexcept
	{
		if (setupBgmId != 0xFFu)
			return setupBgmId;
		return (observedBgmId != 0xFFu) ? observedBgmId : 0xFFu;
	}

	inline uint8_t NormalizeReplayBgmIdFromJson(double raw, bool present) noexcept
	{
		if (!present || !std::isfinite(raw) || raw < 0.0 || raw > 255.0)
			return 0xFFu;
		return static_cast<uint8_t>(raw);
	}

	using ForGloryOnline::Hygiene::TryParseGameCubeControllerUuid;
	using ForGloryOnline::Hygiene::DualBoundGcPadDecision;
	using ForGloryOnline::Hygiene::EvaluateDualBoundGameCubeEmulatedPadPolicy;
	using ForGloryOnline::Hygiene::WriteUtf16BeNameTagToEntry92;
	using ForGloryOnline::Hygiene::ClearNonLocalCssSlotNameTag22;
	using ForGloryOnline::Hygiene::IsExplicitUserCssNameTagCall;
	using ForGloryOnline::Hygiene::ShouldPreserveExistingSlotKeyConfigOnLockIn;

	// Cold-boot scene policy for standalone --replay / --spectate launches vs normal Online boot.
	struct PlaybackColdBootPolicy
	{
		bool isPlaybackBoot = false;
		bool bypassBootSpotPass = false;
		bool rewriteTitleToMenuSeq = false;
		bool wantWifiViewOnMenuBoot = false;
		bool treatCssAsOnline = false;
		bool keepBootCurtainOnCss = false;
	};

	inline PlaybackColdBootPolicy EvaluatePlaybackColdBootPolicy(
		bool cliReplayEnabled,
		bool spectateEnabled,
		bool bootToOnlinePending,
		bool suppressBootDialogs = false) noexcept
	{
		PlaybackColdBootPolicy p{};
		p.isPlaybackBoot = cliReplayEnabled || spectateEnabled;
		p.bypassBootSpotPass = bootToOnlinePending || p.isPlaybackBoot || suppressBootDialogs;
		p.rewriteTitleToMenuSeq = bootToOnlinePending || p.isPlaybackBoot;
		p.wantWifiViewOnMenuBoot = bootToOnlinePending && !p.isPlaybackBoot;
		p.treatCssAsOnline = p.isPlaybackBoot;
		p.keepBootCurtainOnCss = p.isPlaybackBoot;
		return p;
	}

	// Resolves authoritative remaining stocks at MatchResult latch (USA v304):
	// MatchResult[s] + 0x10 (s8, mirrored from FighterEntry + 0xC4), with live FighterEntry + 0xC4 fallback.
	inline uint16_t ResolveLatchedMatchResultStocks(
		uint32_t elimFrame,
		int8_t matchResultStocksAt0x10,
		uint32_t fighterEntryStocksAt0xC4,
		bool hasFighterEntryStocks) noexcept
	{
		if (elimFrame != 0u)
			return 0u;
		if (matchResultStocksAt0x10 > 0 && matchResultStocksAt0x10 <= 99)
			return static_cast<uint16_t>(matchResultStocksAt0x10);
		if (hasFighterEntryStocks && fighterEntryStocksAt0xC4 > 0u && fighterEntryStocksAt0xC4 <= 99u)
			return static_cast<uint16_t>(fighterEntryStocksAt0xC4);
		return 0u;
	}

	// Maps match completion outcome to ReplayEndMethod (1=Game, 2=Time, 3=NoContest, 4=Disconnect, 5=Desync, 6=Draw).
	// Distinguishes GAME! vs TIME! by counting distinct surviving sides (players in FFA, teams in 2v2 Doubles).
	inline int ClassifyReplayEndMethod(
		bool desynced,
		bool peerDisconnected,
		bool aborted,
		bool hasValidResult,
		uint8_t endReason,
		int winnerSlot,
		bool isTeamBattle,
		const std::array<bool, 8>& activeSlots,
		const std::array<uint8_t, 8>& teamIds,
		const std::array<uint16_t, 8>& stocksRemaining) noexcept
	{
		if (desynced)
			return 5;
		if (peerDisconnected && !hasValidResult)
			return 4;
		if (aborted || (hasValidResult && endReason == 9u))
			return 3;
		if (!hasValidResult)
			return 0;
		if (endReason == 7u || winnerSlot < 0)
			return 6;
		if (isTeamBattle)
		{
			uint32_t survivingTeamMask = 0u;
			int survivingTeams = 0;
			for (size_t s = 0u; s < 8u; ++s)
			{
				if (!activeSlots[s] || stocksRemaining[s] == 0u)
					continue;
				const uint8_t tid = (teamIds[s] < 8u) ? teamIds[s] : static_cast<uint8_t>(s);
				const uint32_t bit = 1u << tid;
				if ((survivingTeamMask & bit) == 0u)
				{
					survivingTeamMask |= bit;
					++survivingTeams;
				}
			}
			return (survivingTeams >= 2) ? 2 : 1;
		}
		int survivingPlayers = 0;
		for (size_t s = 0u; s < 8u; ++s)
		{
			if (activeSlots[s] && stocksRemaining[s] > 0u)
				++survivingPlayers;
		}
		return (survivingPlayers >= 2) ? 2 : 1;
	}

	// Suppress top-left "> Chat (T)" during offline --replay playback while preserving live --spectate chat.
	inline constexpr bool ShouldSuppressChatOverlayForReplay(
		bool replayPlaybackActive,
		bool cliReplayMode,
		bool spectateEnabled) noexcept
	{
		return !spectateEnabled && (replayPlaybackActive || cliReplayMode);
	}

	// Pure stage-aware output-shader context flags (bit 0 = live battle, bit 1 = Final Destination End_f,
	// bit 2 = context valid). Returns live FD ONLY during an active match on internal stage 0x01 (End_f);
	// strictly 0 on Online Waiting Room (0x62), menus, CSS, SSS, Results, and all other stages.
	inline constexpr bool IsResultSceneForOutputShader(std::string_view sceneName) noexcept
	{
		return sceneName == "ResultScene" ||
		       sceneName == "MeleeViewResultScene" ||
		       sceneName == "MeleeViewClearGetterScene";
	}

	inline constexpr uint32_t ComputeOutputShaderStageFlags(
		bool inMeleeScene,
		bool inPracticeQueue,
		bool stageMgrLive,
		bool inResultScene,
		uint32_t internalStageId) noexcept
	{
		constexpr uint32_t kFlagLiveBattle = 1u << 0;
		constexpr uint32_t kFlagFinalDestination = 1u << 1;
		constexpr uint32_t kFlagContextValid = 1u << 2;
		const bool inLiveBattle = inMeleeScene && !inPracticeQueue && stageMgrLive && !inResultScene;
		const bool isFinalDestination = inLiveBattle && (internalStageId == 0x01u);
		return kFlagContextValid |
		       (inLiveBattle ? kFlagLiveBattle : 0u) |
		       (isFinalDestination ? kFlagFinalDestination : 0u);
	}

	// Pure guard for offline --training-modpack deferred-model GC un-starvation (#500/#502).
	// Retail Smash 4 skips ModelDeferredDestroyQueue::Update (0x03306830) whenever a 3D model
	// was created on the same frame (*(uint8_t*)0x10573F28 != 0), starving the 2.0 MiB ExpHeap
	// (0x10575A3C) under continuous training-modpack 3D effect spawns. Strictly gated to
	// --training-modpack launches so online/rollback/Vanilla/4xM/replays are completely untouched.
	inline constexpr uint32_t kTrainingModelGcUnstarveThreshold = 32u;

	inline constexpr bool ShouldUnstarveTrainingModelGc(
		bool trainingModpackLaunch,
		uint32_t pendingDestroyCount) noexcept
	{
		return trainingModpackLaunch && pendingDestroyCount > kTrainingModelGcUnstarveThreshold;
	}

	// Lock-free GPU render-thread read of current stage flags (zero mutexes, zero guest RAM reads).
	uint32_t GetOutputShaderStageFlags() noexcept;

	// Shutdown / reset state on emulator exit.
	void PrepareShutdownBeforeTitleStop();
	void Shutdown();

	// Generic OnlinePlugin::IPlugin singleton registered into OnlinePlugin.
	OnlinePlugin::IPlugin* GetPlugin();
} // namespace Smash4Online
