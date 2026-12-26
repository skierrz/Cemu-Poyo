#pragma once

// Layer A (Gameplay-Only Rollback) & Layer C (Native Online UI) controller for
// Super Smash Bros. for Wii U (USA Update v304 / cross_f.rpx hash 0xc80dd694).
//
// All guest hooks are gated by exact 4-instruction big-endian opcode signatures (sig4)
// and fail closed to whole-machine rollback if any signature mismatches (4xM / Project 4 safety).

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/Smash4/Smash4CssChromePlan.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "input/api/GameCube/GCPadStatus.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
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
		uint8_t costumeId = 0;     // 0..7 (0..15 for Little Mac)
		uint8_t teamId = 0;        // 0..3
		uint8_t handicapIdx = 0;   // 0..30 (synced via S4MS for handicap-enabled mods like 4xM)
		uint8_t portColor = 0xFF;  // 0xFF=default, 0..64=opt-in mod CSS port color (synced via S4MS/S4CP)
		uint8_t cpuLevel = 0;
		int8_t padSlot = -1;       // 0..7 for human pads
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
		std::array<uint8_t, 4> customSpecials{ 0, 0, 0, 0 };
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
		bool startNetSession = false;
		bool allowCustomMiiSize = false;
		bool customSpecialsEnabled = false;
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
		ReturningToCss,      // Disengaging rollback -> back to zero-rollback CSS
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
		ReturningToCss,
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
		case MatchLifecyclePhase::ReturningToCss:        return State::ReturningToCss;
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
		case MatchLifecyclePhase::ReturningToCss:        return "returning_to_css";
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

	inline bool CanStartMatchmaking(MatchLifecyclePhase phase, bool inMeleeScene) noexcept
	{
		return !inMeleeScene &&
		       (phase == MatchLifecyclePhase::Booting ||
		        phase == MatchLifecyclePhase::CssInteractive);
	}

	inline bool CanTriggerOnlineCssStart(MatchLifecyclePhase phase, bool inMeleeScene) noexcept
	{
		return !inMeleeScene &&
		       (phase == MatchLifecyclePhase::CssInteractive ||
		        phase == MatchLifecyclePhase::CharPick);
	}

	inline bool CanAcceptLauncherIpc(MatchLifecyclePhase phase, bool inMeleeScene) noexcept
	{
		return !inMeleeScene &&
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

	// Unconditional START/B cancel predicate while State::Searching (works even with 0 QueueAcks).
	inline constexpr bool CanCancelSearchingByButton(MatchLifecyclePhase phase,
	                                                 bool inRoom,
	                                                 bool pairedRematchLocked,
	                                                 bool startEdgePress,
	                                                 bool bShortRelease,
	                                                 bool hasQueueAck) noexcept
	{
		(void)hasQueueAck;
		if (inRoom || pairedRematchLocked || phase != MatchLifecyclePhase::Searching)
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
	inline constexpr uint64_t kMatchEndHostStallDetachMs = 1000u;
	inline constexpr uint64_t kMatchEndHostResultEnteredFallbackMs = 1500u;
	inline constexpr uint64_t kMatchEndHostWallClockFallbackMs = 4000u;
	inline constexpr uint32_t kMatchEndTailFlushFrames = 8u;

	inline constexpr bool ShouldDeferMatchResultLatch(uint8_t endReason,
	                                                  uint8_t numWinners,
	                                                  bool isTeamBattle,
	                                                  bool inMeleeScene,
	                                                  bool resultEntered,
	                                                  bool isExactTie = false) noexcept
	{
		if (resultEntered || isExactTie || endReason == kEndReasonNoContest)
			return false;
		if (endReason == kEndReasonSuddenDeathEvent)
			return true;
		if (numWinners != 1u && !isTeamBattle && inMeleeScene)
			return true;
		return false;
	}

	inline constexpr bool ShouldTreatMatchWinnerValid(uint8_t endReason,
	                                                  uint8_t numWinners,
	                                                  bool isTeamBattle,
	                                                  uint8_t winnerSlot,
	                                                  bool isExactTie = false) noexcept
	{
		if (isExactTie || endReason == kEndReasonNoContest || winnerSlot >= 8u)
			return false;
		return isTeamBattle ? (numWinners >= 1u) : (numWinners == 1u);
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
		bool result_entered = false;
		int32_t result_entered_sim_frame = -1;
		bool detach_requested = false;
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
			result_entered = false;
			result_entered_sim_frame = -1;
			detach_requested = false;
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

		// Cancel unconfirmed speculative match-end / result-entry state if rollback rewound earlier.
		constexpr void on_sim_frame_observed(int32_t current_sim_frame) noexcept
		{
			if (match_end_candidate_seen && !match_result_committed &&
			    current_sim_frame >= 0 && current_sim_frame < match_end_candidate_sim_frame)
			{
				match_end_candidate_seen = false;
				match_end_candidate_sim_frame = -1;
			}
			if (result_entered && !detach_requested &&
			    current_sim_frame >= 0 && current_sim_frame < result_entered_sim_frame)
			{
				result_entered = false;
				result_entered_sim_frame = -1;
				pre_detach_wait_ticks = 0u;
			}
		}

		constexpr void on_finalize_winner(int32_t current_sim_frame, bool is_resimulating) noexcept
		{
			if (match_result_committed)
				return;
			if (!is_resimulating)
			{
				match_end_candidate_seen = true;
				match_end_candidate_sim_frame = current_sim_frame;
			}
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
			if (auto_skip_results || peer_disconnected || peer_disconnected_during_result || host_detach_triggered)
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
		                                              bool peer_disconnected = false) noexcept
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
				const int32_t anchor = result_entered ? result_entered_sim_frame : current_sim_frame;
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
		                                                       bool peer_disconnected = false) const noexcept
		{
			if (aborting_to_css || salty_runback)
				return IsResultFinishedAction::kReturnTrue;
			if (rollback_active && start_net_session)
				return IsResultFinishedAction::kReturnFalse;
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

	inline void ComputeRematchStageAndSeed(uint64_t baseSeed,
	                                       uint32_t rematchIndex,
	                                       const std::vector<uint16_t>& stages,
	                                       uint8_t prevStageId,
	                                       uint8_t& outStageId,
	                                       uint64_t& outSeed) noexcept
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
				if (st > 0u && st <= 255u)
					pool.push_back(static_cast<uint8_t>(st));
			}
		}
		if (pool.empty())
			pool.assign(std::begin(kDefaultStages), std::end(kDefaultStages));

		std::vector<uint8_t> nonRepeat;
		nonRepeat.reserve(pool.size());
		for (uint8_t st : pool)
		{
			if (st != prevStageId)
				nonRepeat.push_back(st);
		}
		const auto& pickFrom = nonRepeat.empty() ? pool : nonRepeat;
		outStageId = pickFrom[static_cast<size_t>(outSeed % pickFrom.size())];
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
	inline constexpr uint32_t kCanonicalMatchFrameAtUnpaused12 = 17u;
	void CanonicalizePreFrame0MatchTimers() noexcept;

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
		uint8_t itemFrequency = 0; // 0=Off, 1=VeryLow, 2=Low, 3=Medium, 4=High, 5=VeryHigh
		bool hazards = false;
		bool stockControl = false;
		bool handicap = false;
		uint16_t handicapMaxPercent = 0u;
		bool hasHandicapPolicyOverride = false;
		bool customMiiSize = false;
		bool hasCustomMiiSizeOverride = false;
		uint8_t bestOf = 1;        // 1=FreePlay, 3=Bo3, 5=Bo5, 7=Bo7
		uint8_t stageChoice = 0;   // 0=LoserPicks, 1=LoserPicksList, 2=StageStrike, 3=RandomLegal, 4=AnyonePicks
		uint8_t bans = 1;          // 0..3
		bool dsr = false;
		bool alternateStages = false;
		std::vector<uint8_t> strikes{ 1, 2, 1 };
		std::vector<uint16_t> starters{ 1, 2, 20, 29, 30 };
		std::vector<uint16_t> counterpicks{ 39, 48 };
		std::string rulesetCode;
		std::string rulesetName;
		bool rulesetCustom = false;
	};

	struct OverlayHudState
	{
		bool active = false;
		State state = State::Disabled;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool onlineCssSession = false; // True when entered CSS via Online menus (For Fun / For Glory / Direct / Room)
		bool onOnlineCss = false;      // True when live on CharacterSelectBaseScene inside an Online session
		bool inRoomMode = false;       // True for 4-panel Room CSS
		bool inPracticeQueue = false;  // True while practicing in Online Training (PracticeScene) during queue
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
		bool roomLocalReady = false;
		bool roomBarFocused = false;
		int roomBarFocusIdx = 0;     // 0=Rules, 1=Teams, 2=Vis, 3=SitOut, 4..7=Slots P1..P4
		float roomKickHoldProgress = 0.0f; // 0..1 while holding A on an occupied slot (48f kick)

		std::string stageStrikeLine; // e.g. "Strike 1 starter (28s): BF, FD, SV, T&C, Lylat"
		std::string spectateLine;    // e.g. "Live spectate stream active"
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
		bool chatIsRoom = false;
		bool chatIsSpectate = false;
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
		bool charPickMyLocked = false;
		bool charPickPeerLocked = false;
		int charPickSeconds = 0;
		std::string charPickWinnerFighter;
		bool desyncDetectedInGame = false;
		uint32_t desyncRecoveryCount = 0;
		int desyncCountdownFrames = 0;
		int pauseQuitHintFrames = 0;
		bool localPadIsGc = false;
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
			bool isLocalTurn = true;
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
	};
	OverlayHudState GetOverlayHudState();

	// Controller input hooks called from VPADRead, _KPADRead, and GameCubeAdapter::SampleEffectivePorts
	// so Online CSS, With Friends, Keypad, Room Bar, Room Rules, Ping Check, Stage Striking, and QuickChat
	// are 100% controller-operable across GamePad, Pro Controller, and GameCube Adapter.
	enum class LocalPadSource : uint8_t
	{
		Vpad = 0,
		Kpad = 1,
		GameCube = 2,
	};

	// In 4Glory crossplay mode (Smash4CrossplayHpad), every human slot uses canonical
	// HPAD GC mode (padSlot = 9 + slot, gcSlotMask bit set) regardless of whether the
	// local host uses a GameCube adapter, GamePad (VPAD), Pro Controller, or keyboard
	// (SampleLocalHostPad maps VPAD/Pro/KB inputs cleanly to GameCube::PadStatus).
	inline constexpr bool ResolveLocalIsGcForNetplay(bool isForGloryMode, LocalPadSource activeSource) noexcept
	{
		return isForGloryMode || (activeSource == LocalPadSource::GameCube);
	}

	struct InitialLocalPadSelection
	{
		LocalPadSource source = LocalPadSource::Vpad;
		uint32_t gcPort = 0u;
	};

	// Resolves the initial local pad source before any explicit human button/stick input
	// (e.g. cold-boot launcher join-room.json handoff directly to Online CSS or Practice):
	// - Preserves explicit human choice when already made.
	// - Prefers a connected physical WUP-028 GameCube port over GamePad fallback.
	// - Uses KPAD0 (Pro/Wiimote) when no VPAD0 is configured and KPAD0 is configured.
	// - Defaults to VPAD0 otherwise (including headless CI where CEMU_GC_ADAPTER=0).
	inline constexpr InitialLocalPadSelection ResolveInitialLocalPadSource(
		bool hasExplicitHumanInput,
		LocalPadSource currentSource,
		uint32_t currentGcPort,
		bool hasPhysicalGc,
		uint32_t firstPhysicalGcPort,
		bool hasConfiguredVpad0,
		bool hasConfiguredKpad0) noexcept
	{
		if (hasExplicitHumanInput)
			return { currentSource, currentGcPort & 3u };
		if (hasPhysicalGc)
			return { LocalPadSource::GameCube, firstPhysicalGcPort & 3u };
		if (!hasConfiguredVpad0 && hasConfiguredKpad0)
			return { LocalPadSource::Kpad, 0u };
		return { LocalPadSource::Vpad, 0u };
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
		bool hasConfiguredKpad0) noexcept
	{
		return ResolveInitialLocalPadSource(
			hasExplicitHumanInput, currentSource, currentGcPort,
			hasPhysicalGc, firstPhysicalGcPort, hasConfiguredVpad0, hasConfiguredKpad0);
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

	inline constexpr bool ShouldInjectCssAutoJoinA(LocalPadSource callSrc,
	                                               uint32_t callGcPort,
	                                               LocalPadSource primarySrc,
	                                               uint32_t primaryGcPort,
	                                               bool inAutoJoinWindow,
	                                               bool slotAlreadyJoined,
	                                               uint32_t hold) noexcept
	{
		const bool isPrimary = (primarySrc == callSrc) &&
		                       (callSrc != LocalPadSource::GameCube || (callGcPort & 3u) == (primaryGcPort & 3u));
		return isPrimary && inAutoJoinWindow && !slotAlreadyJoined && hold == 0u;
	}

	// Canonicalize active non-CPU human pad slots and gcSlotMask before computing S4SK:
	// - In 4Glory mode, every active human slot sets its gcSlotMask bit and binds to HPAD GCC (9 + s).
	// - Otherwise, GC slots bind to 9 + s and non-GC slots bind to VPAD0 (0) / KPAD (s + 1).
	inline void CanonicalizeHumanPadSlotsForMatch(MatchSetup& setup, bool isForGloryMode, uint8_t& gcSlotMaskInOut) noexcept
	{
		for (int s = 0; s < 8; ++s)
		{
			auto& p = setup.players[s];
			if (!p.active || p.isCpu)
				continue;
			if (isForGloryMode)
				gcSlotMaskInOut |= static_cast<uint8_t>(1u << s);
			if ((gcSlotMaskInOut & (1u << s)) != 0u)
				p.padSlot = static_cast<int8_t>(9 + s);
			else
				p.padSlot = (s == 0) ? 0 : static_cast<int8_t>(s + 1);
		}
	}

	// Canonical retail Smash 4 USA v304 (0x1014F2C0) default 60-byte KeyConfig slices:
	//   GC      [0x00..0x0B]: L, R, Z, DUp, DSide, DDown, A, B, CStick, Y, X, TapJump (ABSmash = kc[0x3B] bit 6)
	//   Pro     [0x21..0x2D]: L, R, ZL, ZR, DUp, DSide, DDown, A, B, RStick, X, Y, TapJump (ABSmash = kc[0x3B] bit 4)
	//   Classic [0x2E..0x3A]: ZL, L, R, ZR, DUp, DSide, DDown, A, B, RStick, X, Y, TapJump
	// Verified directly against USA v304 cross_f.rpx 0x1014F2C0, PadGc::update (0x03458730),
	// BattleMapper::GC (0x030B76E8), VPAD decode (0x03370AA0), and BattleMapper::VPAD/Pro (0x030B7330).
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
			if (act == outGcL || act == outGcR || act == outGcZ)
				continue;
			if (outGcZ == outGcR || outGcZ == outGcL)
				outGcZ = act;
			else if (outGcR == outGcL)
				outGcR = act;
		}
		(void)defL;
		(void)defR;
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
		auto pickSlot = [&](uint8_t wantAct, uint16_t pref, uint16_t alt1, uint16_t alt2) noexcept -> uint16_t {
			if (actionForBit(pref) == wantAct) return pref;
			if (actionForBit(alt1) == wantAct) return alt1;
			if (actionForBit(alt2) == wantAct) return alt2;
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
			if ((kc[0x3Bu] & 0x20u) != 0u)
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
		if ((kc[0x3Bu] & 0x10u) != 0u)
			kc[0x3Bu] |= 0x40u;
		else
			kc[0x3Bu] &= static_cast<uint8_t>(~0x40u);
		return true;
	}

	inline bool ResolveLocalKeyConfigForNetplay(std::array<uint8_t, 60>& kcInOut,
	                                            bool isForGloryMode,
	                                            LocalPadSource activeSrc) noexcept
	{
		if (!isForGloryMode)
		{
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
		case 36: return "Jigglypuff";
		case 37: return "Dr. Mario";
		case 38: return "Lucina";
		case 39: return "Dark Pit";
		case 40: return "Rosalina & Luma";
		case 41: return "Wii Fit Trainer";
		case 42: return "Little Mac";
		case 43: return "Villager";
		case 44: return "Palutena";
		case 45: return "Robin";
		case 46: return "Duck Hunt";
		case 47: return "Bowser Jr.";
		case 48: return "Shulk";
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
		default: return "Fighter";
		}
	}
	LocalPadSource GetActiveLocalPadSource();
	uint32_t GetActiveLocalGcPort();
	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);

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
	bool InjectPeerChatMessage(const std::string& sender, const std::string& code, const std::string& text, int color);
	bool ReportChatUser(const std::string& uid, const std::string& reason = {});
	void SetChatUserHidden(const std::string& uid, bool hidden);
	bool IsChatUserHidden(const std::string& uid);
	void SetChatForceOpen(bool open);
	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[4], const GameCube::PadStatus gcInputs[4],
	                            uint32_t checksum);
	bool StartReplayPlayback(const std::string& path, std::string& errOut);
	void SetRoomBarFocus(bool focused, int idx = 0);
	void TriggerRoomBarButton(int idx); // 0=Rules, 1=Teams, 2=Vis, 3=SitOut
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
	bool RoomSetSitOut(int slot0to3, bool sitOut);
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

	// Chat (T) is active ONLY in multi-peer contexts (Rooms, active match/stage-strike handover,
	// or live online matches), never solo on Unranked/Ranked/2v2 CSS.
	inline constexpr bool ResolveOnlineChatActive(
		bool inRoom, bool hasActiveHandover, bool inMatchNet, bool inMatchWithPlayers) noexcept
	{
		return inRoom || hasActiveHandover || inMatchNet || inMatchWithPlayers;
	}

	// Free-Play Rooms (bestOf == 0, no active StageSetup) return cleanly to Room CSS on desync
	// instead of entering an unsynced Game-2 StageSelectScene; Ranked and Bo3/Bo5 sets replay stage.
	inline constexpr bool ShouldReplayStageOnDesync(
		bool isDesyncAbort, bool rankedNow, bool inRoomNow,
		uint8_t roomBestOf, bool stageSetupActive, uint32_t desyncRecoveryCount) noexcept
	{
		return isDesyncAbort &&
		       (rankedNow || (inRoomNow && (roomBestOf >= 3u || stageSetupActive))) &&
		       (desyncRecoveryCount < 3u);
	}

	// 1v1 Room S4MS negotiation: if a Room Guest was launched before picking a fighter and all
	// peers advertise S4CP capability, route both peers cleanly into character pick instead of Mario.
	inline constexpr bool ResolveRoomCharPickNegotiation(
		bool inRoom, size_t playerCount,
		bool localNeedsPick, bool anyPeerNeedsPick, bool allPeersCapable) noexcept
	{
		return inRoom && playerCount == 2u && allPeersCapable && (localNeedsPick || anyPeerNeedsPick);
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
	//   2..8   = KPAD 0..6 (Pro Controller / Wii Remote)
	//   9..16  = HPAD 0..7 (GameCube Adapter Ports 1..8)
	inline constexpr int8_t ResolveLocalPracticePadSlot(LocalPadSource src, uint32_t gcPort) noexcept
	{
		switch (src)
		{
		case LocalPadSource::GameCube:
			return static_cast<int8_t>(9u + (gcPort & 3u));
		case LocalPadSource::Kpad:
			return 2;
		case LocalPadSource::Vpad:
		default:
			return 0;
		}
	}

	// Build the 8-slot appState + 0xB58 + s*12 + 0 pad-slot table when returning to CSS
	// from a netplay match: bind retSlot to the local player's real physical padSlot and
	// clear all non-local slots to 0xFF so CharacterSelectNormalScene activates cursors[retSlot] cleanly.
	inline constexpr std::array<uint8_t, 8> BuildPostMatchCssPadSlots(
		int retSlot, LocalPadSource activeSrc, uint32_t activeGcPort) noexcept
	{
		std::array<uint8_t, 8> slots{ 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		const int clampedSlot = (retSlot >= 0 && retSlot < 8) ? retSlot : 0;
		slots[static_cast<size_t>(clampedSlot)] =
			static_cast<uint8_t>(ResolveLocalPracticePadSlot(activeSrc, activeGcPort));
		return slots;
	}

	// Build the 8-slot pad-slot table for Room CSS: when localSlot is 0..3, bind ONLY
	// localSlot to the active physical padSlot and clear every other slot to 0xFF;
	// when localSlot < 0 (Guest awaiting RoomReply), leave all slots 0xFF so
	// CursorManager::Init never binds cursor 0 onto Host's Slot 0 prematurely.
	inline constexpr std::array<uint8_t, 8> BuildRoomCssPadSlots(
		int localSlot, LocalPadSource activeSrc, uint32_t activeGcPort) noexcept
	{
		if (localSlot < 0 || localSlot >= 8)
			return { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		return BuildPostMatchCssPadSlots(localSlot, activeSrc, activeGcPort);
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
		uint32_t activeGcPort) noexcept
	{
		if (localSlot < 0 || localSlot >= 8 || !slotAlreadyHuman)
			return { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		return BuildPostMatchCssPadSlots(localSlot, activeSrc, activeGcPort);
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

	// Resolve entry92[3] (holderSlot) for PrepareSlotEntry92 / CSS::commitSlotEntry:
	// when a local slot holds its own empty coin, holderSlot MUST equal slotIdx (0..3)
	// so CursorManager::syncCoins places coin[slotIdx] into cursors[slotIdx] (P1..P4).
	inline constexpr uint8_t ResolveSlotEntryHolderSlot(int slotIdx, bool isLocalHeldEmpty) noexcept
	{
		return (isLocalHeldEmpty && slotIdx >= 0 && slotIdx < 8)
			? static_cast<uint8_t>(slotIdx)
			: 0xFFu;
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

	// Gate native READY TO FIGHT! banner so Guests awaiting RoomReply or sitting out never
	// see a false banner, and active players see it only when their own slot's coin is placed.
	inline constexpr bool ShouldShowOnlineCssReadyBanner(
		bool inRoom,
		int roomLocalSlot,
		bool localSittingOut,
		bool coinPlaced,
		bool onlineLocked,
		bool roomLocalReady) noexcept
	{
		if (!coinPlaced || onlineLocked || roomLocalReady)
			return false;
		if (inRoom && (roomLocalSlot < 0 || roomLocalSlot >= 4 || localSittingOut))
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
	// re-bind coin into cursor0's hand when an active Human slot has cursor0 inactive (state==0)
	// or coin unheld while no fighter is selected.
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
		return (liveFid == 0xFFu && !coinHeld) || (cursor0State == 0u);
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
	// determine whether HookCssUpdate must immediately call CommitSlotEntry(kind=2, isLocalHeldEmpty=true, fid=0xFF)
	// to restore the Human slot and place the coin back into cursor0's hand (e.g. sitOut 1 -> 0).
	inline constexpr bool ShouldRebindLocalRoomSlotAfterSitOut(
		uint32_t cssF,
		bool mockActive,
		bool localSittingOutOrWatching,
		bool coinPlaced,
		uint8_t kind0,
		uint8_t liveFid,
		bool coinHeld,
		uint8_t lastCommittedKind) noexcept
	{
		if (cssF < kRoomCssCursorReadyFrame || mockActive || localSittingOutOrWatching || coinPlaced)
			return false;
		if (kind0 != 2u)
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
		bool preMatchTimedOut) noexcept
	{
		if (preMatchTimedOut)
			return "timeout";
		if (desyncDetected)
			return "desync";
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
		uint16_t maxHandicapPct = 0u; // Discrete 0..80
	};

	inline constexpr std::array<uint16_t, 8> kFourXmHandicapOptions = { 0u, 10u, 20u, 30u, 40u, 50u, 60u, 80u };
	inline constexpr uint16_t kMaxQueueHandicapPct = 0u;
	inline constexpr uint16_t kMaxDirectHandicapPct = 30u;
	inline constexpr uint16_t kMaxRoomCustomHandicapPct = 80u;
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
	//   bits 4..7 (0xF0): handicapMaxPct / 10 (0=Off, 1..8=10%..80% snapped to kFourXmHandicapOptions)
	inline constexpr uint8_t kS4rmBansMask = 0x07u;
	inline constexpr uint8_t kS4rmBansFlagHasHandicapPolicy = 0x08u;
	inline constexpr uint8_t kS4rmBansHandicapShift = 4u;

	inline constexpr EffectiveHandicapPolicy ResolveEffectiveRoomHandicapPolicy(
		bool hasHandicapOverride,
		bool roomHandicap,
		uint16_t roomMaxPct,
		bool hasRulesetCode,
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
		if (!hasRulesetCode && modAllows)
		{
			const uint16_t req = (modMaxPct > 0u) ? modMaxPct : kMaxDirectHandicapPct;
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
		const uint8_t pctDiv10 = (pol.handicapMode == 2u && pol.maxHandicapPct > 0u)
			? static_cast<uint8_t>(std::min<uint16_t>(pol.maxHandicapPct / 10u, 8u))
			: 0u;
		wire |= static_cast<uint8_t>((pctDiv10 & 0x0Fu) << kS4rmBansHandicapShift);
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
		const uint8_t rawDiv10 = static_cast<uint8_t>((wireByte >> kS4rmBansHandicapShift) & 0x0Fu);
		if (rawDiv10 == 0u)
		{
			outHandicapEnabled = false;
			outMaxHandicapPct = 0u;
			return;
		}
		const uint16_t reqPct = static_cast<uint16_t>(std::min<uint8_t>(rawDiv10, 8u)) * 10u;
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
		uint8_t maxIdx = 0u;
		for (size_t i = 0u; i < kFourXmHandicapOptions.size(); ++i)
		{
			if (kFourXmHandicapOptions[i] <= hcPol.maxHandicapPct)
				maxIdx = static_cast<uint8_t>(i);
			else
				break;
		}
		return (rawIdx > maxIdx) ? maxIdx : rawIdx;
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
		EffectiveHandicapPolicy hcPol) noexcept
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
			mixU8(p.teamId);
			mixU8((handicapMode == 2u && maxHandicapPct > 0u) ? p.handicapIdx : 0u);
			mixU8(p.isCpu ? 1u : 0u);
			mixU8(static_cast<uint8_t>(p.padSlot));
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
		}
		return h;
	}

	// 4xM match-wide Input Buffer warning: handicap 10%/20%/30% (idx 1..3) sets match-wide
	// Input Buffer (1f/2f/3f) for all players, whereas Turbo (80%) & Auto L-Cancel are per-player.
	inline std::string FormatFourXmInputBufferWarning(bool modHandicapActive, uint8_t handicapIdx)
	{
		if (!modHandicapActive || handicapIdx < 1u || handicapIdx > 3u)
			return {};
		const unsigned pct = static_cast<unsigned>(handicapIdx) * 10u;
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

	// PracticeScene waiting-room staging atomicity: once MainLoopSeam has popped CSS to stage
	// PracticeScene (awaitingPracticeLaunch) OR entered PracticeScene (inPracticeQueue), CSS is
	// no longer live and BaseSnapshot MUST be restored before entering StageSelect or Match.
	inline constexpr bool NeedsPracticeExitToCss(bool inPracticeQueue, bool awaitingPracticeLaunch) noexcept
	{
		return inPracticeQueue || awaitingPracticeLaunch;
	}

	// PracticeScene START/+ search-cancel detector:
	// Waits for initial START release from CSS, then cancels cleanly on either a short hold
	// (>= 12 frames ~200ms) OR a deliberate press-and-release (>= 2 frames), preventing
	// accidental 1-frame noise while ensuring both taps and holds cancel reliably.
	inline constexpr int kPracticeCancelHoldThresholdFrames = 12;
	inline constexpr int kPracticeCancelTapMinFrames = 2;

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
		const bool tapped = (holdFrames >= kPracticeCancelTapMinFrames);
		holdFrames = 0;
		return tapped;
	}

	// Allows active secondary KPAD/VPAD channels (e.g. XInput configured on Controller 2+)
	// to cancel PracticeScene waiting room search and navigate/dismiss online modals instead
	// of being silenced and softlocking the player.
	inline constexpr bool ShouldRouteSecondaryPadChannelToOnlineFilter(
		int channel,
		bool inPracticeQueue,
		CodePromptKind prompt) noexcept
	{
		if (channel == 0)
			return true;
		return inPracticeQueue || prompt != CodePromptKind::None;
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

	inline constexpr uint32_t ResolveUnlockedCssShortZInjectButton(bool hasPortColorPatch) noexcept
	{
		return hasPortColorPatch ? kCssShortZCanonicalBtnZr : kCssShortZCanonicalBtnX;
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

	// Maps raw Hold-Z progress (0..1 over 0..kCssDisconnectHoldFrames) onto Mockup 03's
	// Option A hold-bar fill (0.0 during the short-tap window < kCssShortZTapMaxFrames,
	// then smoothly 0.0..1.0 across kCssShortZTapMaxFrames..kCssDisconnectHoldFrames).
	inline constexpr float ComputeCssHoldZBarFill(float rawProgress) noexcept
	{
		if (!(rawProgress > 0.0f))
			return 0.0f;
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
		bool zReleasedEdge) noexcept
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
			if (!zHeld && !otherButtonsHeld && !prevWaitRelease &&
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

	// Deterministic non-repeating shuffle-bag random stage pool (Direct 1v1 START / Random tile).
	struct SeededRandomStagePool
	{
		uint64_t seed = 0u;
		uint32_t generation = 0u;
		std::vector<uint8_t> basePool;
		std::vector<uint8_t> bag;
		size_t cursor = 0u;
		uint8_t lastDrawn = 0xFFu;

		static uint64_t NextSplitMix64(uint64_t& x) noexcept
		{
			uint64_t z = (x += 0x9E3779B97F4A7C15ULL);
			z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
			z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
			return z ^ (z >> 31u);
		}

		void Init(uint64_t seedIn, const std::vector<uint16_t>& activeStages, bool is4xm)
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
			if (basePool.empty())
			{
				if (is4xm)
					basePool = { 1u, 19u, 22u, 30u, 29u, 3u, 41u, 10u, 21u, 54u };
				else
					basePool = { 1u, 2u, 20u, 29u, 30u, 39u, 48u };
			}
			seed = (seedIn != 0u) ? seedIn : 0x534D345355533330ULL;
			generation = 0u;
			cursor = 0u;
			lastDrawn = 0xFFu;
			bag.clear();
			RefillBag();
		}

		bool IsInitialized() const noexcept { return !basePool.empty(); }

		void RefillBag()
		{
			bag = basePool;
			uint64_t st = seed ^ (static_cast<uint64_t>(generation) * 0x9E3779B97F4A7C15ULL);
			if (bag.size() > 1u)
			{
				for (size_t i = bag.size() - 1u; i > 0u; --i)
				{
					const size_t j = static_cast<size_t>(NextSplitMix64(st) % static_cast<uint64_t>(i + 1u));
					std::swap(bag[i], bag[j]);
				}
				if (lastDrawn != 0xFFu && bag[0] == lastDrawn)
					std::swap(bag[0], bag[1]);
			}
			++generation;
			cursor = 0u;
		}

		uint8_t DrawNext()
		{
			if (basePool.empty())
				Init(seed, {}, false);
			if (bag.empty() || cursor >= bag.size())
				RefillBag();
			const uint8_t picked = bag[cursor++];
			lastDrawn = picked;
			return picked;
		}
	};

	// Host-authoritative first-pick-wins coordinator for Direct 1v1 and Room Anyone-Picks.
	struct AnyonePicksCoordinator
	{
		static constexpr uint32_t kHostAckTimeoutFrames = 24u; // ~400ms at 60Hz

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
	};

	struct StageSelectInputFilterResult
	{
		bool blockAll = false;
		bool stripB = false;
		bool stripPlus = false;
		bool stripY = false;
		bool triggerRandom = false;
	};

	// Strict single-local-cursor input isolation across ALL modes (Direct 1v1, Rooms, Ranked SSS).
	// Explicitly suppresses Y (My Music) on online SSS unless allowYOmegaToggle is active
	// (Rooms with "Allow Omega variants on FD" ON during Pick phase).
	inline StageSelectInputFilterResult EvaluateStageSelectControllerFilter(
		LocalPadSource src,
		int channelOrGcPort,
		LocalPadSource lockedSource,
		uint32_t lockedGcPort,
		bool anyonePicks,
		bool plusHeldNow,
		bool& startNeedReleaseInOut,
		bool& prevPlusHeldInOut,
		bool allowYOmegaToggle = false) noexcept
	{
		StageSelectInputFilterResult res{};
		if (src != lockedSource)
		{
			res.blockAll = true;
			return res;
		}
		if (src == LocalPadSource::GameCube)
		{
			if (channelOrGcPort < 0 || static_cast<uint32_t>(channelOrGcPort) != lockedGcPort)
			{
				res.blockAll = true;
				return res;
			}
		}
		else
		{
			if (channelOrGcPort != 0)
			{
				res.blockAll = true;
				return res;
			}
		}
		res.stripB = true;
		res.stripY = !allowYOmegaToggle;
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
			mpSlot[0x09u] = 0xFFu;
			mpSlot[0x26u] = 120u; // Default KeyConfig
			mpSlot[0x32u] = 0u;
			mpSlot[0x33u] = 0u;
			mpSlot[0xE6u] = 0u;
			return;
		}
		mpSlot[0x02u] = isCpu ? 1u : 0u;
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

	inline constexpr ActiveSearchHealthAction EvaluateActiveSearchHealth(
		State curState,
		bool deferredQueuePending,
		BrawlOnlineCore::SearchState coreState,
		uint64_t elapsedMs) noexcept
	{
		if (curState != State::Searching || deferredQueuePending)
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
	// Only rebuild CSS when not yet on CSS or when leaving a 4-panel Room CSS layout (#169).
	inline constexpr bool ShouldRebuildCssForLauncherQueueHandoff(
		bool onCss,
		bool inRoomSession,
		bool cssBuiltForRoom) noexcept
	{
		return !onCss || inRoomSession || cssBuiltForRoom;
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

	// Shutdown / reset state on emulator exit.
	void PrepareShutdownBeforeTitleStop();
	void Shutdown();

	// Generic OnlinePlugin::IPlugin singleton registered into OnlinePlugin.
	OnlinePlugin::IPlugin* GetPlugin();
} // namespace Smash4Online
