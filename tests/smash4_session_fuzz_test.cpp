// Compiled deterministic property fuzzer (A9) + O2/O3 overflow regression suite
// exercising real Cemu-Poyo Smash 4 online state machines, zero-bleed boundary,
// rules/stage-select/Direct-Z invariants, MatchEndResultGateState (#128),
// 8-port VirtualControllerHub + input normalization with hostileFloat(), and ddmin shrinking.

#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "wiiunet/smash4/hpad_policy.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	// -------------------------------------------------------------------------
	// 1. Deterministic PRNG (SplitMix64) & hostileFloat() generator
	// -------------------------------------------------------------------------
	struct SplitMix64
	{
		uint64_t state;
		explicit constexpr SplitMix64(uint64_t seed) noexcept : state(seed) {}

		uint64_t NextU64() noexcept
		{
			uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
			z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
			z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
			return z ^ (z >> 31);
		}

		uint32_t NextU32() noexcept { return static_cast<uint32_t>(NextU64()); }
		uint32_t Range(uint32_t bound) noexcept { return bound ? (NextU32() % bound) : 0u; }
		bool Bool() noexcept { return (NextU64() & 1ULL) != 0ULL; }
	};

	float HostileFloat(SplitMix64& rng) noexcept
	{
		const uint32_t bucket = rng.Range(24u);
		switch (bucket)
		{
			case 0:  return 0.0f;
			case 1:  return -0.0f;
			case 2:  return std::numeric_limits<float>::quiet_NaN();
			case 3:  return -std::numeric_limits<float>::quiet_NaN();
			case 4:  return std::numeric_limits<float>::signaling_NaN();
			case 5:  return std::numeric_limits<float>::infinity();
			case 6:  return -std::numeric_limits<float>::infinity();
			case 7:  return std::numeric_limits<float>::min();
			case 8:  return -std::numeric_limits<float>::min();
			case 9:  return std::numeric_limits<float>::denorm_min();
			case 10: return -std::numeric_limits<float>::denorm_min();
			case 11: return std::numeric_limits<float>::max();
			case 12: return -std::numeric_limits<float>::max();
			case 13: return 1.0f;
			case 14: return -1.0f;
			case 15: return 1.000001f;
			case 16: return -1.000001f;
			case 17: return 0.999999f;
			case 18: return -0.999999f;
			case 19: return 256.0f;
			case 20: return -256.0f;
			case 21: return 65536.0f;
			case 22: return -65536.0f;
			default:
			{
				const float u = static_cast<float>(rng.NextU32() & 0xFFFFFFu) / static_cast<float>(0x1000000u);
				return (u * 4.0f) - 2.0f;
			}
		}
	}

	// -------------------------------------------------------------------------
	// 2. REACHED() Deep-Path Reachability Registry (0 unreached paths allowed!)
	// -------------------------------------------------------------------------
	enum class ReachId : size_t
	{
		// Infrastructure
		DdminShrinkVerified = 0,
		HostileFloatNaN,
		HostileFloatInf,
		HostileFloatNegZero,
		HostileFloatSubnormal,
		HostileFloatExtreme,

		// Domain A: OnlineSessionBoundary & MatchLifecycleModel
		BoundaryEnteredOnlineOnly,
		BoundaryClearedByOfflineScene,
		BoundaryRuleSceneAllowedInRoom,
		BoundaryRuleSceneClearedOffline,
		BoundaryMenuSeqHeldWhileBootPending,
		BoundaryResetBumpsSnapshotEpoch,
		BoundaryMsbtPopupBlockedOffline,
		LifecycleSuddenDeathDeferred,
		LifecyclePostResultDisconnectSuppressed,
		LifecycleReturningToCssBlocksIpcAndStart,

		// Domain B: Rules / StageSelect / Direct Z / Handicap / Color-Port
		DirectZShortTapInjected,
		DirectZMediumHoldSuppressed,
		DirectZFullHoldFiredDisconnect,
		DirectZChordResetsHold,
		HandicapQueueHardZero,
		HandicapDirectCapped30,
		HandicapRoomCapped80,
		HandicapBufferWarningFormatted,
		SssCrdtMultiPeerConverged,
		SssFilterIsolatedNonLockedPort,
		SssFilterOmegaYAllowedAndBlocked,
		SssFilterAnyonePicksRandomEdge,
		SssCursorHostileFloatRejected,
		ColorPortTable4bcParity,

		// Domain C: MatchEndResultGateState (#128 / O3)
		ResultGatePeerAckedDetach,
		ResultGateStalledSimTickCeilingDetach,
		ResultGatePeerDisconnectedImmediateDetach,
		ResultGateNoContestImmediateDetach,
		ResultGateRewindCancelledSpeculative,
		ResultGateNumWinners2P2NoDeadlock,
		ResultGateNormalAutoSkipFalseRunsOriginal,
		ResultGateTeamBattle2WinnersValid,
		ResultGateLatchDeferredPreResultSd,
		ResultGateLatchAllowedPostEnterResult,
		ResultGate173HostDetachOnStalledBoundaryZeroUpdateTicks,
		ResultGate173MultiPeer3p4pFfaAnd2v2TeamsDetach,
		ResultGate173PostMatchDisconnectReportsComplete,
		NativeGameEndBit16ArmedAndZeroPreGameStall,
		NativeGameEndSuddenDeathGuardNoBit16,
		NativeGameEnd110fFloorAndFadeExit,
		NativeGameEndSpeculativeRewindAndResim,
		NativeGameEndSameFrame1fRollbackCancel,
		NativeGameEndAutoSkipFalseSlot71Hold,
		NativeGameEndPostKoDesyncFence,
		NativeGameEndDisplaySwapClearAndOfflineZeroBleed,
		NativeGameEndMidGamePeerQuitHostDetach,

		// Domain D: VirtualControllerHub 8-Port & Input Normalization
		VctrlPort0To7AllSampled,
		VctrlVpadAndKpadAllTypesSampled,
		VctrlBootZeroInvalidHandled,
		VctrlResetInertZeroBleed,
		InputPreFrameZeroGcNeutralized,
		InputShoulderRoutingAndSpringlessClick,
		HpadWireRoundTripAndCircleClamp,

		// Domain E: O2/O3 Overflow Regressions (#128 mid-Results DC, 2d0e0fe, fb7f893)
		Overflow128MidResultsPeerDisconnectExits,
		Overflow2d0e0feMiiBakeWindowAndTarget,
		Overflow2d0e0feS4cpMiiAll3Classes,
		OverflowFb7f893CustomMiiSizeAndS4rmFlags,
		S4rmHandicapBansRoundTripAll256,
		S4rmStageExtrasRoundTripAndHostileReject,
		DirectShortZVanillaVs4xmButtonTarget,
		Bo3Game2StackAllocatedSeqMgrPopToCss,
		Bo3Game2SceneStackNeverPopsMeleeLocalSeq,

		// Domain F: Direct Alt+F4 Liveness & Ranked Blind Pick / Counterpick
		DirectPairedCssDeadPeerTimeout,
		DirectSssDeadPeerTimeout,
		RankedBlindPickS4skSymmetry,
		RankedCharPickLoserNeverPrematureAutoLocks,
		RankedCharPickTurnFlipAfterWinnerLocks,
		RankedRandomSssConcealmentBoth0And200,

		Count
	};

	const char* ReachName(ReachId id) noexcept
	{
		switch (id)
		{
			case ReachId::DdminShrinkVerified: return "DdminShrinkVerified";
			case ReachId::HostileFloatNaN: return "HostileFloatNaN";
			case ReachId::HostileFloatInf: return "HostileFloatInf";
			case ReachId::HostileFloatNegZero: return "HostileFloatNegZero";
			case ReachId::HostileFloatSubnormal: return "HostileFloatSubnormal";
			case ReachId::HostileFloatExtreme: return "HostileFloatExtreme";
			case ReachId::BoundaryEnteredOnlineOnly: return "BoundaryEnteredOnlineOnly";
			case ReachId::BoundaryClearedByOfflineScene: return "BoundaryClearedByOfflineScene";
			case ReachId::BoundaryRuleSceneAllowedInRoom: return "BoundaryRuleSceneAllowedInRoom";
			case ReachId::BoundaryRuleSceneClearedOffline: return "BoundaryRuleSceneClearedOffline";
			case ReachId::BoundaryMenuSeqHeldWhileBootPending: return "BoundaryMenuSeqHeldWhileBootPending";
			case ReachId::BoundaryResetBumpsSnapshotEpoch: return "BoundaryResetBumpsSnapshotEpoch";
			case ReachId::BoundaryMsbtPopupBlockedOffline: return "BoundaryMsbtPopupBlockedOffline";
			case ReachId::LifecycleSuddenDeathDeferred: return "LifecycleSuddenDeathDeferred";
			case ReachId::LifecyclePostResultDisconnectSuppressed: return "LifecyclePostResultDisconnectSuppressed";
			case ReachId::LifecycleReturningToCssBlocksIpcAndStart: return "LifecycleReturningToCssBlocksIpcAndStart";
			case ReachId::DirectZShortTapInjected: return "DirectZShortTapInjected";
			case ReachId::DirectZMediumHoldSuppressed: return "DirectZMediumHoldSuppressed";
			case ReachId::DirectZFullHoldFiredDisconnect: return "DirectZFullHoldFiredDisconnect";
			case ReachId::DirectZChordResetsHold: return "DirectZChordResetsHold";
			case ReachId::HandicapQueueHardZero: return "HandicapQueueHardZero";
			case ReachId::HandicapDirectCapped30: return "HandicapDirectCapped30";
			case ReachId::HandicapRoomCapped80: return "HandicapRoomCapped80";
			case ReachId::HandicapBufferWarningFormatted: return "HandicapBufferWarningFormatted";
			case ReachId::SssCrdtMultiPeerConverged: return "SssCrdtMultiPeerConverged";
			case ReachId::SssFilterIsolatedNonLockedPort: return "SssFilterIsolatedNonLockedPort";
			case ReachId::SssFilterOmegaYAllowedAndBlocked: return "SssFilterOmegaYAllowedAndBlocked";
			case ReachId::SssFilterAnyonePicksRandomEdge: return "SssFilterAnyonePicksRandomEdge";
			case ReachId::SssCursorHostileFloatRejected: return "SssCursorHostileFloatRejected";
			case ReachId::ColorPortTable4bcParity: return "ColorPortTable4bcParity";
			case ReachId::ResultGatePeerAckedDetach: return "ResultGatePeerAckedDetach";
			case ReachId::ResultGateStalledSimTickCeilingDetach: return "ResultGateStalledSimTickCeilingDetach";
			case ReachId::ResultGatePeerDisconnectedImmediateDetach: return "ResultGatePeerDisconnectedImmediateDetach";
			case ReachId::ResultGateNoContestImmediateDetach: return "ResultGateNoContestImmediateDetach";
			case ReachId::ResultGateRewindCancelledSpeculative: return "ResultGateRewindCancelledSpeculative";
			case ReachId::ResultGateNumWinners2P2NoDeadlock: return "ResultGateNumWinners2P2NoDeadlock";
			case ReachId::ResultGateNormalAutoSkipFalseRunsOriginal: return "ResultGateNormalAutoSkipFalseRunsOriginal";
			case ReachId::ResultGateTeamBattle2WinnersValid: return "ResultGateTeamBattle2WinnersValid";
			case ReachId::ResultGateLatchDeferredPreResultSd: return "ResultGateLatchDeferredPreResultSd";
			case ReachId::ResultGateLatchAllowedPostEnterResult: return "ResultGateLatchAllowedPostEnterResult";
			case ReachId::ResultGate173HostDetachOnStalledBoundaryZeroUpdateTicks: return "ResultGate173HostDetachOnStalledBoundaryZeroUpdateTicks";
			case ReachId::ResultGate173MultiPeer3p4pFfaAnd2v2TeamsDetach: return "ResultGate173MultiPeer3p4pFfaAnd2v2TeamsDetach";
			case ReachId::ResultGate173PostMatchDisconnectReportsComplete: return "ResultGate173PostMatchDisconnectReportsComplete";
			case ReachId::NativeGameEndBit16ArmedAndZeroPreGameStall: return "NativeGameEndBit16ArmedAndZeroPreGameStall";
			case ReachId::NativeGameEndSuddenDeathGuardNoBit16: return "NativeGameEndSuddenDeathGuardNoBit16";
			case ReachId::NativeGameEnd110fFloorAndFadeExit: return "NativeGameEnd110fFloorAndFadeExit";
			case ReachId::NativeGameEndSpeculativeRewindAndResim: return "NativeGameEndSpeculativeRewindAndResim";
			case ReachId::NativeGameEndSameFrame1fRollbackCancel: return "NativeGameEndSameFrame1fRollbackCancel";
			case ReachId::NativeGameEndAutoSkipFalseSlot71Hold: return "NativeGameEndAutoSkipFalseSlot71Hold";
			case ReachId::NativeGameEndPostKoDesyncFence: return "NativeGameEndPostKoDesyncFence";
			case ReachId::NativeGameEndDisplaySwapClearAndOfflineZeroBleed: return "NativeGameEndDisplaySwapClearAndOfflineZeroBleed";
			case ReachId::NativeGameEndMidGamePeerQuitHostDetach: return "NativeGameEndMidGamePeerQuitHostDetach";
			case ReachId::VctrlPort0To7AllSampled: return "VctrlPort0To7AllSampled";
			case ReachId::VctrlVpadAndKpadAllTypesSampled: return "VctrlVpadAndKpadAllTypesSampled";
			case ReachId::VctrlBootZeroInvalidHandled: return "VctrlBootZeroInvalidHandled";
			case ReachId::VctrlResetInertZeroBleed: return "VctrlResetInertZeroBleed";
			case ReachId::InputPreFrameZeroGcNeutralized: return "InputPreFrameZeroGcNeutralized";
			case ReachId::InputShoulderRoutingAndSpringlessClick: return "InputShoulderRoutingAndSpringlessClick";
			case ReachId::HpadWireRoundTripAndCircleClamp: return "HpadWireRoundTripAndCircleClamp";
			case ReachId::Overflow128MidResultsPeerDisconnectExits: return "Overflow128MidResultsPeerDisconnectExits";
			case ReachId::Overflow2d0e0feMiiBakeWindowAndTarget: return "Overflow2d0e0feMiiBakeWindowAndTarget";
			case ReachId::Overflow2d0e0feS4cpMiiAll3Classes: return "Overflow2d0e0feS4cpMiiAll3Classes";
			case ReachId::OverflowFb7f893CustomMiiSizeAndS4rmFlags: return "OverflowFb7f893CustomMiiSizeAndS4rmFlags";
			case ReachId::S4rmHandicapBansRoundTripAll256: return "S4rmHandicapBansRoundTripAll256";
			case ReachId::S4rmStageExtrasRoundTripAndHostileReject: return "S4rmStageExtrasRoundTripAndHostileReject";
			case ReachId::DirectShortZVanillaVs4xmButtonTarget: return "DirectShortZVanillaVs4xmButtonTarget";
			case ReachId::Bo3Game2StackAllocatedSeqMgrPopToCss: return "Bo3Game2StackAllocatedSeqMgrPopToCss";
			case ReachId::Bo3Game2SceneStackNeverPopsMeleeLocalSeq: return "Bo3Game2SceneStackNeverPopsMeleeLocalSeq";
			case ReachId::DirectPairedCssDeadPeerTimeout: return "DirectPairedCssDeadPeerTimeout";
			case ReachId::DirectSssDeadPeerTimeout: return "DirectSssDeadPeerTimeout";
			case ReachId::RankedBlindPickS4skSymmetry: return "RankedBlindPickS4skSymmetry";
			case ReachId::RankedCharPickLoserNeverPrematureAutoLocks: return "RankedCharPickLoserNeverPrematureAutoLocks";
			case ReachId::RankedCharPickTurnFlipAfterWinnerLocks: return "RankedCharPickTurnFlipAfterWinnerLocks";
			case ReachId::RankedRandomSssConcealmentBoth0And200: return "RankedRandomSssConcealmentBoth0And200";
			case ReachId::Count: break;
		}
		return "Unknown";
	}

	std::array<uint64_t, static_cast<size_t>(ReachId::Count)> g_reachCounts{};

#define REACHED(id) (++g_reachCounts[static_cast<size_t>(ReachId::id)])

	[[noreturn]] void FailHard(const char* domain, const std::string& msg)
	{
		std::fprintf(stderr, "FUZZ FAILURE [%s]: %s\n", domain, msg.c_str());
		std::fflush(stderr);
		std::exit(1);
	}

#define FUZZ_CHECK(domain, cond, msg)                                  \
	do                                                                 \
	{                                                                  \
		if (!(cond))                                                   \
			FailHard((domain), std::string(msg) + " (" #cond ")");     \
	} while (false)

	// -------------------------------------------------------------------------
	// 3. Zeller ddmin Failure Shrinker
	// -------------------------------------------------------------------------
	template <typename Op, typename FailsPred>
	std::vector<Op> DdminShrink(std::vector<Op> input, FailsPred&& fails)
	{
		if (input.size() <= 1u || !fails(input))
			return input;
		size_t n = 2u;
		while (input.size() >= 2u)
		{
			const size_t chunkLen = (input.size() + n - 1u) / n;
			bool reduced = false;

			// Try single subsets first.
			for (size_t i = 0u; i < n; ++i)
			{
				const size_t start = i * chunkLen;
				if (start >= input.size())
					break;
				const size_t end = std::min(start + chunkLen, input.size());
				std::vector<Op> sub(input.begin() + static_cast<ptrdiff_t>(start),
				                    input.begin() + static_cast<ptrdiff_t>(end));
				if (!sub.empty() && sub.size() < input.size() && fails(sub))
				{
					input = std::move(sub);
					n = 2u;
					reduced = true;
					break;
				}
			}
			if (reduced)
				continue;

			// Try complements.
			for (size_t i = 0u; i < n; ++i)
			{
				const size_t start = i * chunkLen;
				if (start >= input.size())
					break;
				const size_t end = std::min(start + chunkLen, input.size());
				std::vector<Op> comp;
				comp.reserve(input.size() - (end - start));
				comp.insert(comp.end(), input.begin(), input.begin() + static_cast<ptrdiff_t>(start));
				comp.insert(comp.end(), input.begin() + static_cast<ptrdiff_t>(end), input.end());
				if (!comp.empty() && comp.size() < input.size() && fails(comp))
				{
					input = std::move(comp);
					n = std::max<size_t>(n - 1u, 2u);
					reduced = true;
					break;
				}
			}
			if (reduced)
				continue;

			if (n >= input.size())
				break;
			n = std::min(input.size(), n * 2u);
		}
		return input;
	}

	void VerifyDdminShrinkerSelfTest()
	{
		std::vector<int> trace(64u, 0);
		for (size_t i = 0u; i < trace.size(); ++i)
			trace[i] = static_cast<int>(i + 1u);
		auto fails = [](const std::vector<int>& seq) {
			bool saw17 = false;
			for (int v : seq)
			{
				if (v == 17)
					saw17 = true;
				else if (v == 53 && saw17)
					return true;
			}
			return false;
		};
		const auto shrunk = DdminShrink(trace, fails);
		FUZZ_CHECK("ddmin", shrunk.size() == 2u && shrunk[0] == 17 && shrunk[1] == 53,
			"ddmin must minimize 64-op failing sequence to [17, 53]");
		REACHED(DdminShrinkVerified);
	}

	// -------------------------------------------------------------------------
	// 4. Domain A: OnlineSessionBoundary Zero-Bleed & MatchLifecycleModel Fuzzer
	// -------------------------------------------------------------------------
	struct BoundaryOp
	{
		uint8_t kind = 0u; // 0=scene, 1=setOnline, 2=reset, 3=bootSd, 4=msbtCheck
		uint8_t sceneIdx = 0u;
		bool inRoom = false;
		bool onlineCss = false;
		bool onlineMenu = false;
		bool bootPending = false;
		bool menuToCss = false;
		bool flag = false;
	};

	constexpr std::array<std::string_view, 22> kAllSmash4Scenes = {
		"TitleSequenceScene",
		"TitleViewTitleScene",
		"ModeMenuScene",
		"MenuSequenceScene",
		"CharacterSelectMeleeScene",
		"CharacterSelectTrainingScene",
		"CharacterSelect8PlayerScene",
		"CharacterSelectSpecialScene",
		"RuleSequenceScene",
		"RuleViewRuleScene",
		"RuleViewStageSwitchScene",
		"RuleViewItemSwitchScene",
		"OnlineSequenceScene",
		"OnlineMeleeSequenceScene",
		"WifiViewTopScene",
		"MenuViewWifiScene",
		"MenuViewWifiOtherScene",
		"WifiViewFriendListScene",
		"MeleeViewAnyoneMatchingScene",
		"MenuButtonSequenceScene",
		"MeleeLocalSequenceScene",
		"MeleeScene",
	};

	uint64_t g_boundaryCbInvocations = 0u;
	bool g_boundaryCbLastActive = false;
	void OnBoundaryModeChanged(bool active) noexcept
	{
		++g_boundaryCbInvocations;
		g_boundaryCbLastActive = active;
	}

	bool CheckBoundaryTrace(const std::vector<BoundaryOp>& ops, bool recordReach)
	{
		using namespace ForGloryOnline::Hygiene;
		OnlineSessionBoundary b;
		g_boundaryCbInvocations = 0u;
		g_boundaryCbLastActive = false;
		b.SetModeChangeCallback(&OnBoundaryModeChanged);

		for (const auto& op : ops)
		{
			const bool beforeOnline = b.IsOnlineMode();
			const uint64_t beforeEpoch = b.GetOnlineModeEpoch();
			const uint64_t beforeCb = g_boundaryCbInvocations;

			if (op.kind == 0u)
			{
				const std::string_view sc = kAllSmash4Scenes[op.sceneIdx % kAllSmash4Scenes.size()];
				const bool cleared = b.OnSceneEntered(
					sc, op.inRoom, op.onlineCss, op.onlineMenu, op.bootPending, op.menuToCss);
				const bool afterOnline = b.IsOnlineMode();

				if (IsOnlineOnlyScene(sc))
				{
					if (cleared || !afterOnline)
						return false;
					if (recordReach)
						REACHED(BoundaryEnteredOnlineOnly);
				}
				else if (sc == "MenuSequenceScene")
				{
					if (!op.bootPending && !op.menuToCss && !op.onlineCss)
					{
						if (!cleared || afterOnline)
							return false;
					}
					else
					{
						if (cleared || afterOnline != beforeOnline)
							return false;
						if (recordReach && op.bootPending)
							REACHED(BoundaryMenuSeqHeldWhileBootPending);
					}
				}
				else if (sc == "RuleSequenceScene" || sc == "RuleViewRuleScene" ||
				         sc == "RuleViewStageSwitchScene" || sc == "RuleViewItemSwitchScene")
				{
					if (!op.inRoom)
					{
						if (!cleared || afterOnline)
							return false;
						if (recordReach)
							REACHED(BoundaryRuleSceneClearedOffline);
					}
					else
					{
						if (cleared || afterOnline != beforeOnline)
							return false;
						if (recordReach)
							REACHED(BoundaryRuleSceneAllowedInRoom);
					}
				}
				else if (IsOfflineBoundaryScene(sc, op.inRoom))
				{
					// Offline zero-bleed hyperproperty: offline boundary ALWAYS forces online mode OFF.
					if (!cleared || afterOnline)
						return false;
					if (recordReach)
						REACHED(BoundaryClearedByOfflineScene);
				}
				else if (sc == "MeleeLocalSequenceScene" && !op.onlineCss && !op.menuToCss)
				{
					if (!cleared || afterOnline)
						return false;
				}
			}
			else if (op.kind == 1u)
			{
				b.SetOnlineMode(op.flag);
				if (b.IsOnlineMode() != op.flag)
					return false;
			}
			else if (op.kind == 2u)
			{
				const uint64_t snapBefore = b.GetSnapshotRestoreEpoch();
				b.Reset();
				if (b.IsOnlineMode() || b.ShouldSuppressEmptySdDuringBoot())
					return false;
				if (b.GetSnapshotRestoreEpoch() != snapBefore + 1u)
					return false;
				if (recordReach)
					REACHED(BoundaryResetBumpsSnapshotEpoch);
			}
			else if (op.kind == 3u)
			{
				b.SetBootSdSuppressActive(op.flag);
				if (b.ShouldSuppressEmptySdDuringBoot() != op.flag)
					return false;
			}
			else
			{
				const bool onlineNow = b.IsOnlineMode();
				const bool allowBtn1 = ShouldApplyMsbtOverrideInContext(
					onlineNow, op.flag, op.onlineMenu, op.inRoom, "MmenPopup_button_1");
				if (!onlineNow && allowBtn1)
					return false;
				if (!onlineNow && !allowBtn1 && recordReach)
					REACHED(BoundaryMsbtPopupBlockedOffline);
			}

			// Epoch and callback MUST advance iff IsOnlineMode() actually changed.
			const bool changed = (b.IsOnlineMode() != beforeOnline);
			const uint64_t expectedDelta = changed ? 1u : 0u;
			if (b.GetOnlineModeEpoch() != beforeEpoch + expectedDelta)
				return false;
			if (g_boundaryCbInvocations != beforeCb + expectedDelta)
				return false;
			if (changed && g_boundaryCbLastActive != b.IsOnlineMode())
				return false;
		}
		return true;
	}

	void FuzzDomainA_BoundaryAndLifecycle(SplitMix64& rng, uint32_t iterations)
	{
		for (uint32_t it = 0u; it < iterations; ++it)
		{
			const size_t len = 12u + rng.Range(24u);
			std::vector<BoundaryOp> ops;
			ops.reserve(len);
			for (size_t k = 0u; k < len; ++k)
			{
				BoundaryOp op{};
				op.kind = static_cast<uint8_t>(rng.Range(5u));
				op.sceneIdx = static_cast<uint8_t>(rng.Range(static_cast<uint32_t>(kAllSmash4Scenes.size())));
				op.inRoom = rng.Bool();
				op.onlineCss = rng.Bool();
				op.onlineMenu = rng.Bool();
				op.bootPending = rng.Bool();
				op.menuToCss = rng.Bool();
				op.flag = rng.Bool();
				ops.push_back(op);
			}
			if (!CheckBoundaryTrace(ops, /*recordReach=*/true))
			{
				const auto shrunk = DdminShrink(ops, [](const std::vector<BoundaryOp>& s) {
					return !CheckBoundaryTrace(s, false);
				});
				FailHard("DomainA-Boundary",
					"Offline zero-bleed hyperproperty violated (iter=" + std::to_string(it) +
					", shrunk_ops=" + std::to_string(shrunk.size()) + ")");
			}

			// Fuzz MatchLifecycleModel invariants on every iteration.
			Smash4Online::MatchLifecycleModel m;
			m.Transition(Smash4Online::MatchLifecyclePhase::CssInteractive);
			FUZZ_CHECK("DomainA-Lifecycle", m.TryStartMatchmaking(), "CssInteractive must allow matchmaking");
			m.Transition(Smash4Online::MatchLifecyclePhase::LaunchingMatch);
			m.inMeleeScene = true;
			m.hasActiveHandover = true;
			m.Transition(Smash4Online::MatchLifecyclePhase::InMatchActive);
			m.activeGameNumber = 1u + rng.Range(5u);

			// Sudden Death tie (endReason == 7) MUST NOT prematurely decide result.
			const bool sdAccepted = m.OnMatchResultDecided(m.activeGameNumber, rng.Bool(), false, 7u);
			FUZZ_CHECK("DomainA-Lifecycle", !sdAccepted && m.recordedResultForGame == 0u,
				"Sudden Death endReason=7 must defer latch");
			REACHED(LifecycleSuddenDeathDeferred);

			const bool bo3Next = rng.Bool();
			const bool normalDecided = m.OnMatchResultDecided(m.activeGameNumber, bo3Next, false, 8u);
			FUZZ_CHECK("DomainA-Lifecycle", normalDecided && m.phase == Smash4Online::MatchLifecyclePhase::MatchEndedPendingExit,
				"Normal endReason=8 must enter MatchEndedPendingExit");

			// Post-result disconnect MUST be suppressed and NEVER show disconnect UI.
			const bool discAccepted = m.OnPeerDisconnectObserved();
			FUZZ_CHECK("DomainA-Lifecycle", !discAccepted && !m.OverlayShowsPeerDisconnected(true),
				"Post-result disconnect must be suppressed");
			REACHED(LifecyclePostResultDisconnectSuppressed);

			m.ExecuteReturnToCss(rng.Bool());
			FUZZ_CHECK("DomainA-Lifecycle",
				m.phase == Smash4Online::MatchLifecyclePhase::ReturningToCss &&
				!m.TryStartMatchmaking() && !m.TryTriggerOnlineCssStart() && !m.TryAcceptLauncherIpc() &&
				!m.quitBannerShown,
				"ReturningToCss must block matchmaking/start/IPC and suppress post-result quit banner");
			REACHED(LifecycleReturningToCssBlocksIpcAndStart);
		}
	}

	// -------------------------------------------------------------------------
	// 5. Domain B: Rules / StageSelect / Direct Z / Handicap / Color-Port Fuzzer
	// -------------------------------------------------------------------------
	void FuzzDomainB_RulesSssDirectZ(SplitMix64& rng, uint32_t iterations)
	{
		using namespace Smash4Online;

		for (uint32_t it = 0u; it < iterations; ++it)
		{
			// B1: Direct Z short-tap (<12f) vs medium hold (12..47f) vs Hold-Z (>=48f) vs chord reset.
			{
				CssHoldZTracker holdZ;
				CssUnlockedZFilterState zState;
				const uint32_t scenario = it % 4u;
				if (scenario == 0u)
				{
					// Short tap: 1..11 frames held, then released -> MUST emit synthetic ZR tap & never disconnect.
					const int holdLen = 1 + static_cast<int>(rng.Range(kCssShortZTapMaxFrames - 1));
					for (int f = 0; f < holdLen; ++f)
					{
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
						FUZZ_CHECK("DomainB-DirectZ", r.stripZr && !r.fireDisconnect && !r.injectPressZr,
							"Short-tap hold frames must strip ZR and not disconnect");
					}
					const auto rel = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, true);
					FUZZ_CHECK("DomainB-DirectZ", rel.injectPressZr && rel.injectTrigZr && !rel.fireDisconnect,
						"Short-tap release must inject synthetic ZR press+trig");
					// Drain remaining pulse frames -> release pulse emitted cleanly.
					bool sawRelease = false;
					for (int f = 0; f < 4; ++f)
					{
						const auto p = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, false);
						if (p.injectReleaseZr)
							sawRelease = true;
						FUZZ_CHECK("DomainB-DirectZ", !p.fireDisconnect, "Short-tap drain must never disconnect");
					}
					FUZZ_CHECK("DomainB-DirectZ", sawRelease, "Short-tap pulse must terminate with release edge");
					REACHED(DirectZShortTapInjected);
				}
				else if (scenario == 1u)
				{
					// Medium hold: 12..47 frames -> suppressed, NO synthetic tap, NO disconnect.
					const int holdLen = kCssShortZTapMaxFrames +
						static_cast<int>(rng.Range(kCssDisconnectHoldFrames - kCssShortZTapMaxFrames));
					for (int f = 0; f < holdLen; ++f)
					{
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
						FUZZ_CHECK("DomainB-DirectZ", r.stripZr && !r.fireDisconnect,
							"Medium hold must strip ZR and not disconnect");
					}
					const auto rel = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, true);
					FUZZ_CHECK("DomainB-DirectZ", !rel.injectPressZr && !rel.fireDisconnect,
						"Medium hold release must NOT inject short-tap ZR");
					REACHED(DirectZMediumHoldSuppressed);
				}
				else if (scenario == 2u)
				{
					// Full Hold-Z (48 frames) -> MUST fire disconnect on frame 48 and strip ZR.
					bool fired = false;
					for (int f = 0; f < kCssDisconnectHoldFrames; ++f)
					{
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
						FUZZ_CHECK("DomainB-DirectZ", r.stripZr, "Hold-Z frames must strip ZR");
						if (f < kCssDisconnectHoldFrames - 1)
							FUZZ_CHECK("DomainB-DirectZ", !r.fireDisconnect, "Hold-Z must not fire early");
						else
							fired = r.fireDisconnect;
					}
					FUZZ_CHECK("DomainB-DirectZ", fired, "Hold-Z must fire disconnect on frame 48");
					REACHED(DirectZFullHoldFiredDisconnect);
				}
				else
				{
					// Multi-button chord resets hold counter so accidental chords never disconnect.
					for (int f = 0; f < 20; ++f)
						(void)StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
					const auto chord = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, true, false);
					FUZZ_CHECK("DomainB-DirectZ", !chord.fireDisconnect && holdZ.holdFrames == 0,
						"Chord with other button must reset Hold-Z counter");
					REACHED(DirectZChordResetsHold);
				}
			}

			// B2: Handicap / 4xM Input Buffer Policy invariants across all modes.
			{
				static constexpr std::array<BrawlOnlineCore::SearchMode, 4> kModes = {
					BrawlOnlineCore::SearchMode::Unranked,
					BrawlOnlineCore::SearchMode::Ranked,
					BrawlOnlineCore::SearchMode::Direct,
					BrawlOnlineCore::SearchMode::Teams,
				};
				const auto mode = kModes[rng.Range(static_cast<uint32_t>(kModes.size()))];
				const bool inRoom = rng.Bool();
				const bool modEnabled = rng.Bool();
				const uint16_t reqPct = static_cast<uint16_t>(rng.Range(200u));
				const auto pol = ResolveEffectiveHandicapPolicy(mode, inRoom, modEnabled, reqPct);

				const bool inOptTable = std::find(
					kFourXmHandicapOptions.begin(), kFourXmHandicapOptions.end(), pol.maxHandicapPct) !=
					kFourXmHandicapOptions.end();
				FUZZ_CHECK("DomainB-Handicap", inOptTable, "Handicap max must be discrete 4xM option");

				if (!inRoom && mode != BrawlOnlineCore::SearchMode::Direct)
				{
					FUZZ_CHECK("DomainB-Handicap", pol.handicapMode == 0u && pol.maxHandicapPct == 0u,
						"Ranked/Unranked/Twos queues MUST hard-enforce 0% handicap");
					REACHED(HandicapQueueHardZero);
				}
				else if (!inRoom && mode == BrawlOnlineCore::SearchMode::Direct)
				{
					FUZZ_CHECK("DomainB-Handicap", pol.maxHandicapPct <= kMaxDirectHandicapPct,
						"Direct handicap MUST cap <= 30%");
					if (modEnabled && reqPct >= 10u)
						REACHED(HandicapDirectCapped30);
				}
				else
				{
					FUZZ_CHECK("DomainB-Handicap", pol.maxHandicapPct <= kMaxRoomCustomHandicapPct,
						"Room handicap MUST cap <= 80%");
					if (modEnabled && reqPct >= 40u)
						REACHED(HandicapRoomCapped80);
				}

				const uint8_t hIdx = static_cast<uint8_t>(rng.Range(16u));
				const std::string warn = FormatFourXmInputBufferWarning(modEnabled, hIdx);
				if (modEnabled && IsFourXmMatchWideBufferHandicapIdx(hIdx))
				{
					FUZZ_CHECK("DomainB-Handicap", !warn.empty(), "Match-wide 3f-buffer 4xM handicap must emit warning");
					REACHED(HandicapBufferWarningFormatted);
				}
				else
				{
					FUZZ_CHECK("DomainB-Handicap", warn.empty(), "Non-buffer handicap must not emit buffer warning");
				}
			}

			// B3: SssPageSyncCrdt multi-peer (2..4P) commutativity & convergence.
			{
				const uint8_t numPeers = static_cast<uint8_t>(2u + rng.Range(3u)); // 2..4
				std::array<SssPageSyncCrdt, 4> peers{};
				for (uint8_t p = 0u; p < numPeers; ++p)
				{
					peers[p].Reset(p);
					peers[p].ObserveLocalPage(0u);
				}
				struct Msg { uint8_t from; uint8_t page; uint8_t turns; uint8_t owner; };
				std::vector<Msg> wire;
				const uint32_t flips = 2u + rng.Range(6u);
				for (uint32_t f = 0u; f < flips; ++f)
				{
					const uint8_t actor = static_cast<uint8_t>(rng.Range(numPeers));
					const uint8_t nextPage = static_cast<uint8_t>((peers[actor].page + 1u + rng.Range(2u)) % 3u);
					peers[actor].ObserveLocalPage(nextPage);
					wire.push_back({ actor, peers[actor].page, peers[actor].turns, peers[actor].ownerSlot });
				}
				// Deliver in shuffled + duplicated order to all peers -> MUST converge identically!
				for (uint8_t dst = 0u; dst < numPeers; ++dst)
				{
					std::vector<size_t> order(wire.size());
					for (size_t i = 0u; i < order.size(); ++i)
						order[i] = i;
					for (size_t i = order.size(); i > 1u; --i)
						std::swap(order[i - 1u], order[rng.Range(static_cast<uint32_t>(i))]);
					for (size_t idx : order)
					{
						const auto& m = wire[idx];
						peers[dst].ApplyRemotePage(m.from, m.page, m.turns, m.owner);
						// Duplicate delivery must be idempotent.
						peers[dst].ApplyRemotePage(m.from, m.page, m.turns, m.owner);
						uint8_t target = 0xFFu;
						if (peers[dst].ConsumePendingSync(target))
							peers[dst].OnNativeSyncApplied(target);
					}
				}
				for (uint8_t p = 1u; p < numPeers; ++p)
				{
					FUZZ_CHECK("DomainB-SssCrdt",
						peers[p].page == peers[0].page &&
						peers[p].turns == peers[0].turns &&
						peers[p].ownerSlot == peers[0].ownerSlot,
						"All SSS CRDT peers must converge to identical (page, turns, owner)");
				}
				REACHED(SssCrdtMultiPeerConverged);
			}

			// B4: StageSelectControllerFilter isolation + Y Omega + AnyonePicks + hostileFloat cursor.
			{
				const auto lockedSrc = static_cast<LocalPadSource>(rng.Range(3u));
				const uint32_t lockedGcPort = rng.Range(8u);
				const auto probeSrc = static_cast<LocalPadSource>(rng.Range(3u));
				const int probeCh = static_cast<int>(rng.Range(8u));
				const bool anyonePicks = rng.Bool();
				const bool allowOmegaY = rng.Bool();
				bool startNeedRel = false;
				bool prevPlus = false;
				const auto f1 = EvaluateStageSelectControllerFilter(
					probeSrc, probeCh, lockedSrc, lockedGcPort, anyonePicks, true, startNeedRel, prevPlus, allowOmegaY);
				const bool isOwner = (probeSrc == lockedSrc) &&
					((probeSrc == LocalPadSource::GameCube) ? (static_cast<uint32_t>(probeCh) == lockedGcPort) : (probeCh == 0));
				if (!isOwner)
				{
					FUZZ_CHECK("DomainB-SssFilter", f1.blockAll && !f1.triggerRandom,
						"Non-locked controller must be completely blocked on SSS");
					REACHED(SssFilterIsolatedNonLockedPort);
				}
				else
				{
					FUZZ_CHECK("DomainB-SssFilter", !f1.blockAll && f1.stripB && (f1.stripY == !allowOmegaY),
						"Locked controller must strip B and honor allowYOmegaToggle");
					REACHED(SssFilterOmegaYAllowedAndBlocked);
					if (anyonePicks)
					{
						FUZZ_CHECK("DomainB-SssFilter", f1.stripPlus && f1.triggerRandom,
							"AnyonePicks + rising edge must trigger seeded random");
						// Held + on next frame must NOT re-trigger.
						const auto f2 = EvaluateStageSelectControllerFilter(
							probeSrc, probeCh, lockedSrc, lockedGcPort, true, true, startNeedRel, prevPlus, allowOmegaY);
						FUZZ_CHECK("DomainB-SssFilter", !f2.triggerRandom,
							"AnyonePicks held + must not re-trigger");
						REACHED(SssFilterAnyonePicksRandomEdge);
					}
				}

				const float hPx = HostileFloat(rng);
				const float hMax = rng.Bool() ? kSssLumenWidth : HostileFloat(rng);
				const int16_t enc = EncodeSssCursorCoord(hPx, hMax);
				if (!std::isfinite(hPx) || !std::isfinite(hMax) || hMax <= 0.0f)
				{
					FUZZ_CHECK("DomainB-SssCursor", enc == -1, "Hostile cursor float must encode to -1");
					REACHED(SssCursorHostileFloatRejected);
				}
				else if (enc >= 0)
				{
					float norm = -1.0f;
					FUZZ_CHECK("DomainB-SssCursor",
						DecodeSssCursorCoord(enc, norm) && std::isfinite(norm) && norm >= 0.0f && norm <= 1.0f,
						"Valid encoded cursor must decode into [0, 1]");
				}
			}

			// B5: Color-Port +0x4BC table parity across all 8 slots.
			{
				constexpr uint32_t kAppBase = 0x10480000u;
				constexpr uint32_t kCssBase = 0x1048BDCCu;
				constexpr uint32_t kCssPadOff = 0x4ACu;
				std::array<uint8_t, 8> padSlots{};
				for (uint32_t s = 0u; s < 8u; ++s)
					padSlots[s] = static_cast<uint8_t>(rng.Range(17u));
				std::array<uint8_t, 8> appTbl{};
				std::array<uint8_t, 8> css4ac{};
				std::array<uint8_t, 8> css4bc{};
				uint32_t writes = 0u;
				ForGloryOnline::Hygiene::WriteAllCssPadSlotTables(
					kAppBase, kCssBase, kCssPadOff, padSlots,
					[&](uint32_t va, uint8_t val) noexcept {
						++writes;
						if (va >= kAppBase + 0xB58u && va < kAppBase + 0xB58u + 8u * 12u &&
						    ((va - (kAppBase + 0xB58u)) % 12u) == 0u)
							appTbl[(va - (kAppBase + 0xB58u)) / 12u] = val;
						else if (va >= kCssBase + kCssPadOff && va < kCssBase + kCssPadOff + 8u)
							css4ac[va - (kCssBase + kCssPadOff)] = val;
						else if (va >= kCssBase + ForGloryOnline::Hygiene::kCssColorPortPadSlotsOff &&
						         va < kCssBase + ForGloryOnline::Hygiene::kCssColorPortPadSlotsOff + 8u)
							css4bc[va - (kCssBase + ForGloryOnline::Hygiene::kCssColorPortPadSlotsOff)] = val;
					});
				FUZZ_CHECK("DomainB-ColorPort",
					writes == 24u && appTbl == padSlots && css4ac == padSlots && css4bc == padSlots,
					"All 3 pad-slot tables (AppState+0xB58, CSS+0x4AC, PortColors+0x4BC) must stay identical");
				REACHED(ColorPortTable4bcParity);
			}
		}
	}

	// -------------------------------------------------------------------------
	// 6. Domain C: MatchEndResultGateState (#128 / O3) Explicit + 10k Fuzz
	// -------------------------------------------------------------------------
	void VerifyMatchEndResultGate128Regressions()
	{
		using namespace Smash4Online;

		// Regression 1 (#128): P1 quits/disconnects at match end with sim_frame frozen at
		// anchor + 7 (< kMaxResultDetachWaitFrames = 30) and autoSkipResults == false.
		// P2 MUST detach cleanly AND exit Results cleanly (ZERO deadlock!).
		{
			MatchEndResultGateState gate{};
			gate.on_enter_result(1000, false);
			gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, 1u, false);

			// First test without peer_disconnected signal: sim_frame frozen at 1007 (rollback_window = 7).
			bool detached = false;
			for (int tick = 0; tick < kMaxResultDetachWaitFrames + 5; ++tick)
			{
				const auto act = gate.on_update_result(
					/*rollback_active=*/true, /*is_resimulating=*/false, /*start_net_session=*/true,
					/*aborting_to_css=*/false, /*salty_runback=*/false,
					/*current_sim_frame=*/1007, /*confirmed_sim_frame=*/1000,
					/*auto_skip_results=*/false, /*wipe_still_pending=*/true,
					/*wipe_started_flag=*/false, /*script_loaded=*/false,
					/*peer_disconnected=*/false);
				if (act == UpdateResultAction::kTriggerDetachAndHold)
				{
					detached = true;
					break;
				}
			}
			FUZZ_CHECK("DomainC-128", detached,
				"Stalled sim_frame at anchor+7 MUST detach within kMaxResultDetachWaitFrames ticks");
			REACHED(ResultGateStalledSimTickCeilingDetach);
		}

		// Regression 2 (#128): Peer disconnects during Results while autoSkipResults == false.
		// MUST detach immediately AND finish Results cleanly after banner wipe (no waiting for dead P1!).
		{
			MatchEndResultGateState gate{};
			gate.on_enter_result(500, false);
			gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, 1u, false);
			const auto preAct = gate.on_update_result(
				true, false, true, false, false, 502, 500, false, true, false, false, /*peer_disconnected=*/true);
			FUZZ_CHECK("DomainC-128", preAct == UpdateResultAction::kTriggerDetachAndHold,
				"Peer disconnect during Results must trigger immediate rollback detach");
			REACHED(ResultGatePeerDisconnectedImmediateDetach);

			// Post-detach: rollback_active becomes false; even with autoSkipResults == false,
			// P2 MUST finish Results once banner completes!
			bool finished = false;
			for (uint32_t t = 0u; t < kMaxPostDetachAutoSkipTicks + 5u; ++t)
			{
				(void)gate.on_update_result(
					false, false, true, false, false, 502, 500, /*auto_skip=*/false,
					/*wipe_pending=*/(t < 12u), /*wipe_started=*/(t >= 12u), /*script_loaded=*/true,
					/*peer_disconnected=*/false); // latched from earlier disconnect!
				if (gate.on_is_result_finished(
				        false, true, false, false, false, (t < 12u), (t >= 12u), true, false) ==
				    IsResultFinishedAction::kReturnTrue)
				{
					finished = true;
					break;
				}
			}
			FUZZ_CHECK("DomainC-128", finished,
				"P2 must never deadlock on native Results after P1 disconnects");
		}

		// Regression 3 (#128): numWinners == 2 non-team tie / P1 quit-out (No Contest endReason == 9).
		// Latch MUST NOT defer once onEnterResult ran (or on endReason == 9); validWinner MUST be false;
		// and P2 MUST exit Results cleanly even with autoSkipResults == false!
		{
			// Pre-result Sudden Death tie (endReason == 7, resultEntered == false) still defers cleanly.
			FUZZ_CHECK("DomainC-128",
				ShouldDeferMatchResultLatch(kEndReasonSuddenDeathEvent, 2u, false, true, false),
				"Pre-result Sudden Death tie (endReason=7) must defer latch");
			FUZZ_CHECK("DomainC-128",
				ShouldDeferMatchResultLatch(kEndReasonNormalOrSdFinal, 2u, false, true, false),
				"Pre-result non-unique numWinners=2 while MeleeScene active must defer latch");
			REACHED(ResultGateLatchDeferredPreResultSd);

			// Post-onEnterResult OR endReason == 9 (No Contest) MUST NOT defer!
			FUZZ_CHECK("DomainC-128",
				!ShouldDeferMatchResultLatch(kEndReasonNormalOrSdFinal, 2u, false, true, /*resultEntered=*/true),
				"Post-onEnterResult numWinners=2 must NOT defer latch");
			FUZZ_CHECK("DomainC-128",
				!ShouldDeferMatchResultLatch(kEndReasonNoContest, 2u, false, true, false),
				"No Contest endReason=9 must NOT defer latch");
			REACHED(ResultGateLatchAllowedPostEnterResult);

			// Non-team numWinners=2 or No Contest must NOT award a bogus Elo winner;
			// Team Battle with numWinners=2 IS a valid team win.
			FUZZ_CHECK("DomainC-128",
				!ShouldTreatMatchWinnerValid(kEndReasonNormalOrSdFinal, 2u, false, 0u) &&
				!ShouldTreatMatchWinnerValid(kEndReasonNoContest, 1u, false, 0u),
				"Non-team numWinners=2 and No Contest must not mark valid winner");
			FUZZ_CHECK("DomainC-128",
				ShouldTreatMatchWinnerValid(kEndReasonNormalOrSdFinal, 2u, true, 0u),
				"Team Battle with 2 winners must remain valid");
			REACHED(ResultGateTeamBattle2WinnersValid);

			// Verify P2 exits Results on numWinners=2 non-team with autoSkipResults == false.
			MatchEndResultGateState gate{};
			gate.on_enter_result(800, false);
			gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, 2u, false);
			bool finished = false;
			for (uint32_t t = 0u; t < kMaxPostDetachAutoSkipTicks + 5u; ++t)
			{
				(void)gate.on_update_result(
					false, false, true, false, false, 808, 808, /*auto_skip=*/false,
					true, false, false, false);
				if (gate.on_is_result_finished(false, true, false, false, false, true, false, false, false) ==
				    IsResultFinishedAction::kReturnTrue)
				{
					finished = true;
					break;
				}
			}
			FUZZ_CHECK("DomainC-128", finished,
				"Non-team numWinners=2 on Results must exit cleanly via anti-softlock ceiling even without autoSkip");
			REACHED(ResultGateNumWinners2P2NoDeadlock);

			// No Contest (endReason == 9) detaches immediately.
			MatchEndResultGateState ncGate{};
			ncGate.on_enter_result(900, false);
			ncGate.on_result_outcome_observed(kEndReasonNoContest, 0u, false);
			const auto ncAct = ncGate.on_update_result(
				true, false, true, false, false, 900, 900, false, true, false, false, false);
			FUZZ_CHECK("DomainC-128", ncAct == UpdateResultAction::kTriggerDetachAndHold,
				"No Contest endReason=9 must trigger immediate rollback detach");
			REACHED(ResultGateNoContestImmediateDetach);
		}

		// Regression 4: Normal connected 1-winner finish with autoSkipResults == false preserves native Results!
		{
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(200, false);
			gate.on_enter_result(200, false);
			gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, 1u, false);
			// Speculative rewind before detach cancels result_entered!
			gate.on_sim_frame_observed(198);
			FUZZ_CHECK("DomainC-128", !gate.result_entered && !gate.match_end_candidate_seen,
				"Rollback rewind before confirmation must cancel speculative result state");
			REACHED(ResultGateRewindCancelledSpeculative);

			// Re-enter cleanly and advance confirmed_sim_frame by 8 frames -> symmetric peer-acked detach.
			gate.on_enter_result(210, false);
			gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, 1u, false);
			const auto holdAct = gate.on_update_result(
				true, false, true, false, false, 214, 214, false, true, false, false, false);
			FUZZ_CHECK("DomainC-128", holdAct == UpdateResultAction::kHoldForRollbackDetach,
				"Before anchor+8 confirmed, must hold symmetrically");
			const auto detAct = gate.on_update_result(
				true, false, true, false, false, 218, 218, false, true, false, false, false);
			FUZZ_CHECK("DomainC-128", detAct == UpdateResultAction::kTriggerDetachAndHold,
				"At confirmed >= anchor+8, must trigger symmetric detach");
			REACHED(ResultGatePeerAckedDetach);

			// Post-detach with autoSkipResults == false and connected 1-winner -> kRunOriginal!
			const auto postAct = gate.on_update_result(
				false, false, true, false, false, 218, 218, false, false, true, true, false);
			const auto finAct = gate.on_is_result_finished(
				false, true, false, false, false, false, true, true, false);
			FUZZ_CHECK("DomainC-128",
				postAct == UpdateResultAction::kRunRetailResult &&
				finAct == IsResultFinishedAction::kRunOriginal,
				"Normal connected finish with autoSkip=false must preserve native Results screen");
			REACHED(ResultGateNormalAutoSkipFalseRunsOriginal);
		}

		// Regression 5 (#173): Rollback::HandleBoundary() stalls permanently after MatchResult
		// with ZERO further PPC guest HookUpdateResult() ticks (e.g. opponent exited / mixed 0.3.10
		// peer / VSync=0 / packet loss). Host-side should_host_force_detach MUST still detach
		// rollback cleanly within bounded time and Results MUST exit cleanly without hanging!
		{
			// 5a. Stall >= kMatchEndHostStallDetachMs with 0 HookUpdateResult calls:
			MatchEndResultGateState stalledGate{};
			stalledGate.on_finalize_winner(5000, false);
			stalledGate.mark_match_result_committed();
			FUZZ_CHECK("DomainC-173",
				!stalledGate.should_host_force_detach(true, true, false, false, true, false, 500u, 500u),
				"Must not force host detach early while peer is healthy and within budget");
			FUZZ_CHECK("DomainC-173",
				stalledGate.should_host_force_detach(true, true, false, false, true, false, kMatchEndHostStallDetachMs, 1000u),
				"Host MUST force detach at stall >= kMatchEndHostStallDetachMs even with 0 HookUpdateResult ticks");
			// After rollback disengages (rollback_active=false), Results exits cleanly even with autoSkip=false!
			bool exitedAfterHostDetach = false;
			for (uint32_t t = 0u; t < kMaxPostDetachAutoSkipTicks + 5u; ++t)
			{
				(void)stalledGate.on_update_result(
					false, false, true, false, false, 5000, 5000, false, (t < 12u), (t >= 12u), true, false);
				if (stalledGate.on_is_result_finished(
				        false, true, false, false, false, (t < 12u), (t >= 12u), true, false) ==
				    IsResultFinishedAction::kReturnTrue)
				{
					exitedAfterHostDetach = true;
					break;
				}
			}
			FUZZ_CHECK("DomainC-173", exitedAfterHostDetach,
				"Results must finish cleanly after host-side non-stalling detach");

			// 5b. Wall-clock fallback with 0 HookUpdateResult ticks and 0 stall signal:
			MatchEndResultGateState wallGate{};
			wallGate.on_finalize_winner(6000, false);
			wallGate.mark_match_result_committed();
			FUZZ_CHECK("DomainC-173",
				!wallGate.should_host_force_detach(true, true, false, false, true, false, 0u, kMatchEndHostWallClockFallbackMs - 1u),
				"Must not trip wall-clock fallback prematurely");
			FUZZ_CHECK("DomainC-173",
				wallGate.should_host_force_detach(true, true, false, false, true, false, 0u, kMatchEndHostWallClockFallbackMs),
				"Host wall-clock fallback must bound post-MatchResult rollback even with 0 HookUpdateResult ticks");
			REACHED(ResultGate173HostDetachOnStalledBoundaryZeroUpdateTicks);
		}

		// Regression 6 (#173): Multi-peer natural stock-0 KO GAME! endings across
		// 2P Direct/Room, 3P FFA (winnerSlot=2), 4P FFA (winnerSlot=3), and 4P Teams (2v2:
		// teams=1, numWinners=2) when any subset of peers detaches early or disconnects.
		{
			struct MultiPeerCase
			{
				const char* label;
				bool isTeamBattle;
				uint8_t numWinners;
				uint8_t winnerSlot;
				bool autoSkip;
				bool peerDropped;
			};
			const MultiPeerCase cases[] = {
				{ "2P-Room", false, 1u, 1u, true, true },
				{ "2P-Direct", false, 1u, 0u, false, true },
				{ "3P-FFA", false, 1u, 2u, true, true },
				{ "4P-FFA", false, 1u, 3u, false, true },
				{ "4P-2v2-Teams-Skip", true, 2u, 2u, true, true },
				{ "4P-2v2-Teams-NoSkip", true, 2u, 1u, false, true },
				{ "4P-2v2-Teams-Connected", true, 2u, 0u, true, false },
			};
			for (const auto& mc : cases)
			{
				FUZZ_CHECK("DomainC-173",
					!ShouldDeferMatchResultLatch(kEndReasonNormalOrSdFinal, mc.numWinners, mc.isTeamBattle, true, false),
					mc.label);
				FUZZ_CHECK("DomainC-173",
					ShouldTreatMatchWinnerValid(kEndReasonNormalOrSdFinal, mc.numWinners, mc.isTeamBattle, mc.winnerSlot),
					mc.label);
				MatchEndResultGateState gate{};
				gate.on_finalize_winner(2400, false);
				gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, mc.numWinners, mc.isTeamBattle);
				gate.mark_match_result_committed();
				if (mc.peerDropped)
				{
					// Peer disconnected before HookOnEnterResult even ran -> immediate host detach!
					FUZZ_CHECK("DomainC-173",
						gate.should_host_force_detach(true, true, false, false, true, true, 0u, 50u),
						mc.label);
				}
				else
				{
					gate.on_enter_result(2400, false);
					FUZZ_CHECK("DomainC-173",
						gate.on_update_result(true, false, true, false, false, 2408, 2408, mc.autoSkip, true, false, false, false) ==
						UpdateResultAction::kTriggerDetachAndHold,
						mc.label);
				}
				bool finished = false;
				for (uint32_t t = 0u; t < kMaxPostDetachAutoSkipTicks + 5u; ++t)
				{
					(void)gate.on_update_result(
						false, false, true, false, false, 2408, 2408, mc.autoSkip, (t < 10u), (t >= 10u), true, false);
					if (gate.on_is_result_finished(
					        false, true, false, false, mc.autoSkip, (t < 10u), (t >= 10u), true, false) ==
					    IsResultFinishedAction::kReturnTrue)
					{
						finished = true;
						break;
					}
				}
				FUZZ_CHECK("DomainC-173", finished, mc.label);
			}
			REACHED(ResultGate173MultiPeer3p4pFfaAnd2v2TeamsDetach);

			// Telemetry end_reason MUST remain "complete" when peer disconnects AFTER MatchResult latches.
			FUZZ_CHECK("DomainC-173",
				std::string_view(ResolveMatchTelemetryEndReason(false, true, false, true, false)) == "complete" &&
				std::string_view(ResolveMatchTelemetryEndReason(false, true, false, false, false)) == "disconnect",
				"Post-MatchResult peer disconnect must classify telemetry end_reason as complete");
			REACHED(ResultGate173PostMatchDisconnectReportsComplete);
		}

		// Regression 7 (v0.3.19 Native Vanilla Smash 4 GAME!/TIME!):
		//   Proves 0ms pre-GAME! stall, 110f slow(4) floor, Sudden Death non-double-trigger,
		//   0ms post-GAME! detach, native FadeManager exit + ceiling, speculative KO rewind + resim,
		//   autoSkipResults=false Slot 0x71 hold, asymmetric post-KO desync fence, Bug #5 display-swap
		//   clear, mid-GAME! peer quit host detach, and Offline/Training zero-bleed.
		{
			// 7a. Retail BattleController::NeedsSuddenDeath (0x02FD1934) & bit 16 arming:
			FUZZ_CHECK("DomainC-NativeGameEnd",
				IsRetailNeedsSuddenDeath(0u, 0u, 0u, false, 2u, 0u) &&
				!IsRetailNeedsSuddenDeath(0u, 0u, 0u, false, 1u, 0u) &&
				IsRetailNeedsSuddenDeath(0u, 0u, 0u, true, 4u, 2u) &&
				!IsRetailNeedsSuddenDeath(0u, 0u, 0u, true, 2u, 1u) &&
				!IsRetailNeedsSuddenDeath(0u, 0u, 1u, false, 2u, 0u) &&
				!IsRetailNeedsSuddenDeath(0x00100000u, 0u, 0u, false, 2u, 0u) &&
				!IsRetailNeedsSuddenDeath(0x00200020u, 0u, 0u, false, 2u, 0u) &&
				!IsRetailNeedsSuddenDeath(0u, 0x00000010u, 0u, false, 2u, 0u),
				"IsRetailNeedsSuddenDeath must mirror retail 0x02FD1934 bit-for-bit");
			FUZZ_CHECK("DomainC-NativeGameEnd",
				ShouldArmNativeNoResultGameEnd(true, true, false, false, false) &&
				!ShouldArmNativeNoResultGameEnd(true, true, false, false, true),
				"Sudden Death ties MUST NOT arm MatchRuleSetup+0x18 bit 16");
			REACHED(NativeGameEndSuddenDeathGuardNoBit16);

			// 7b. Offline/Training zero-bleed & Bug #5 display-swap clear:
			FUZZ_CHECK("DomainC-NativeGameEnd",
				!ShouldArmNativeNoResultGameEnd(false, true, false, false, false) &&
				!ShouldArmNativeNoResultGameEnd(true, false, false, false, false) &&
				!ShouldArmNativeNoResultGameEnd(true, true, true, false, false) &&
				!ShouldArmNativeNoResultGameEnd(true, true, false, true, false) &&
				!ShouldClearDisplayBufferSwapDisable(0u) &&
				ShouldClearDisplayBufferSwapDisable(1u),
				"Offline/abort/runback must never arm bit 16, and non-zero display-swap flag must clear");
			REACHED(NativeGameEndDisplaySwapClearAndOfflineZeroBleed);

			// 7c. Native Slot 0x71 GAME! lifecycle: 0ms pre-GAME! stall + 110f floor + 0ms post-GAME! detach + FadeManager exit:
			FUZZ_CHECK("DomainC-NativeGameEnd",
				kVanillaGameEndSlowMoFrames == 110u &&
				ShouldHoldNativeNoResultWait(true, false, false, 0u) &&
				ShouldHoldNativeNoResultWait(true, false, false, 109u) &&
				!ShouldHoldNativeNoResultWait(true, false, false, 110u) &&
				!ShouldHoldNativeNoResultWait(false, false, false, 10u),
				"Native Slot 0x71 must hold slow(4) for >=110f matching retail xscene_result.xtal");
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(1000, false);
			gate.on_native_no_result_armed(1000, false);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				gate.on_match_end_banner_state(true, false, true, false, false, false, 1001, 998, false) ==
				UpdateResultAction::kRunRetailResult,
				"Native bit 16 GAME! must fire 0x02FD29C0 on Frame 1 with 0ms pre-GAME! stall");
			REACHED(NativeGameEndBit16ArmedAndZeroPreGameStall);

			gate.mark_match_result_committed();
			gate.on_enter_result(1111, false);
			gate.mark_native_fade_started();
			FUZZ_CHECK("DomainC-NativeGameEnd",
				gate.on_update_result(true, false, true, false, false, 1111, 1105, true, false, false, false, false, false) ==
				UpdateResultAction::kTriggerDetachAndHold,
				"Post-GAME! detach must complete on tick 1 (0ms) because confirmed >= KO + 8");
			(void)gate.on_update_result(false, false, true, false, false, 1111, 1105, true, false, false, false, false, false);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				gate.on_is_result_finished(false, true, false, false, true, false, false, false, false, false) ==
				IsResultFinishedAction::kReturnFalse,
				"Must hold Result scene open while native FadeManager fades to black");
			(void)gate.on_update_result(false, false, true, false, false, 1111, 1105, true, false, false, false, false, true);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				gate.on_is_result_finished(false, true, false, false, true, false, false, false, false, true) ==
				IsResultFinishedAction::kReturnTrue,
				"Must exit Result scene immediately once native FadeManager fade finishes");

			// Fade ceiling fallback when fade flag never flips:
			MatchEndResultGateState ceilGate{};
			ceilGate.on_finalize_winner(2000, false);
			ceilGate.on_native_no_result_armed(2000, false);
			ceilGate.on_enter_result(2110, false);
			ceilGate.mark_native_fade_started();
			bool ceilExited = false;
			for (uint32_t t = 0u; t < kNativeNoResultFadeMaxTicks + 2u; ++t)
			{
				(void)ceilGate.on_update_result(false, false, true, false, false, 2110, 2108, true, false, false, false, false, false);
				if (ceilGate.on_is_result_finished(false, true, false, false, true, false, false, false, false, false) ==
				    IsResultFinishedAction::kReturnTrue)
				{
					ceilExited = true;
					break;
				}
			}
			FUZZ_CHECK("DomainC-NativeGameEnd", ceilExited, "Native fadeout wait must remain bounded by kNativeNoResultFadeMaxTicks");
			REACHED(NativeGameEnd110fFloorAndFadeExit);

			// 7d. Speculative KO rewind clears native_no_result_armed; resim re-arms cleanly:
			MatchEndResultGateState rewGate{};
			rewGate.on_finalize_winner(500, false);
			rewGate.on_native_no_result_armed(500, false);
			rewGate.on_sim_frame_observed(498);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				!rewGate.native_no_result_armed && !rewGate.match_end_candidate_seen,
				"Speculative KO rewind must clear native_no_result_armed and match_end_candidate_seen");
			rewGate.on_native_no_result_armed(500, true);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				rewGate.native_no_result_armed && rewGate.match_end_candidate_seen &&
				!rewGate.should_commit_match_result(500, true, true, false, false) &&
				rewGate.should_commit_match_result(500, false, true, false, false),
				"Resim re-arm must restore candidate and commit once live + confirmed");
			REACHED(NativeGameEndSpeculativeRewindAndResim);

			// 7d-bis. Exact 1-frame rollback restore (targetSimFrame == K) MUST cancel speculative
			//         KO candidate, native_no_result_armed, result_entered, and native_fade_started
			//         because CoW snapshot K is captured BEFORE frame K executes (<=, not <)!
			//         Meanwhile, in-frame on_sim_frame_observed(K) must NOT cancel frame K's own candidate.
			MatchEndResultGateState oneFrameGate{};
			oneFrameGate.on_finalize_winner(600, false);
			oneFrameGate.on_native_no_result_armed(600, false);
			oneFrameGate.on_enter_result(600, false);
			oneFrameGate.mark_native_fade_started();
			// In-frame hook on frame 600 keeps its own candidate intact:
			oneFrameGate.on_sim_frame_observed(600);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				oneFrameGate.match_end_candidate_seen && oneFrameGate.native_no_result_armed &&
				oneFrameGate.result_entered && oneFrameGate.native_fade_started,
				"In-frame on_sim_frame_observed(K) must not cancel frame K's own candidate");
			// 1-frame rollback restoring snapshot 600 (pre-frame-600 state) cancels EVERYTHING:
			oneFrameGate.on_rollback_restore(600);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				!oneFrameGate.match_end_candidate_seen &&
				oneFrameGate.match_end_candidate_sim_frame == -1 &&
				!oneFrameGate.native_no_result_armed &&
				!oneFrameGate.result_entered &&
				oneFrameGate.result_entered_sim_frame == -1 &&
				!oneFrameGate.native_fade_started &&
				!oneFrameGate.should_commit_match_result(600, false, true, false, false),
				"1-frame rollback restore (target == K) must cancel speculative KO and result entry");
			// After commit, rollback restore must NOT undo a committed result:
			oneFrameGate.on_finalize_winner(700, false);
			oneFrameGate.mark_match_result_committed();
			oneFrameGate.on_rollback_restore(700);
			FUZZ_CHECK("DomainC-NativeGameEnd", oneFrameGate.match_result_committed,
				"Committed MatchResult must stay committed across any restore call");
			REACHED(NativeGameEndSameFrame1fRollbackCancel);

			// 7e. autoSkipResults=false Victory Screen path holds Slot 0x71 (slow(4)) until detach:
			MatchEndResultGateState vsGate{};
			vsGate.on_finalize_winner(800, false);
			FUZZ_CHECK("DomainC-NativeGameEnd",
				vsGate.on_match_end_banner_state(true, false, true, false, false, false, 804, 804, false) ==
				UpdateResultAction::kHoldForRollbackDetach &&
				vsGate.on_match_end_banner_state(true, false, true, false, false, false, 808, 808, false) ==
				UpdateResultAction::kTriggerDetachAndHold &&
				vsGate.on_match_end_banner_state(false, false, true, false, false, false, 808, 808, false) ==
				UpdateResultAction::kRunRetailResult,
				"autoSkipResults=false must hold Slot 0x71 in slow(4) until rollback detaches");
			REACHED(NativeGameEndAutoSkipFalseSlot71Hold);

			// 7f. Asymmetric skip_results=1 vs 0 post-KO desync fence:
			FUZZ_CHECK("DomainC-NativeGameEnd",
				!ShouldSuppressPostMatchDesync(false, 295, 300) &&
				!ShouldSuppressPostMatchDesync(true, 295, 0) &&
				!ShouldSuppressPostMatchDesync(true, 295, 295) &&
				ShouldSuppressPostMatchDesync(true, 295, 296) &&
				ShouldSuppressPostMatchDesync(true, 295, 300),
				"Post-KO desync fence must preserve 0..K gameplay desyncs and suppress only confirmed F > K");
			REACHED(NativeGameEndPostKoDesyncFence);

			// 7g. Mid-GAME! peer disconnect during Slot 0x71:
			MatchEndResultGateState dcGate{};
			dcGate.on_finalize_winner(3000, false);
			dcGate.on_native_no_result_armed(3000, false);
			dcGate.mark_match_result_committed();
			FUZZ_CHECK("DomainC-NativeGameEnd",
				!dcGate.should_host_force_detach(true, true, false, false, true, false, 0u, 2500u) &&
				dcGate.should_host_force_detach(true, true, false, false, true, true, 0u, 200u),
				"Connected native GAME! must not premature-detach, while mid-GAME! peer drop detaches immediately");
			REACHED(NativeGameEndMidGamePeerQuitHostDetach);
		}
	}

	struct ResultFuzzCase
	{
		int32_t anchorFrame = 100;
		bool isTeamBattle = false;
		uint8_t numWinners = 1u;
		uint8_t endReason = 8u;
		bool autoSkip = false;
		bool peerDisconnects = false;
		uint8_t peerDisconnectTick = 0u;
		bool simStalls = false;
		uint8_t stallOffset = 7u;
		bool abortMidway = false;
		bool rewindBeforeDetach = false;
		bool wipeEverAsserts = true;
	};

	bool CheckResultGateFuzzCase(const ResultFuzzCase& c) noexcept
	{
		using namespace Smash4Online;
		MatchEndResultGateState gate{};
		gate.on_finalize_winner(c.anchorFrame, false);
		gate.on_enter_result(c.anchorFrame, false);
		gate.on_result_outcome_observed(c.endReason, c.numWinners, c.isTeamBattle);

		if (c.rewindBeforeDetach && c.anchorFrame > 2)
		{
			gate.on_sim_frame_observed(c.anchorFrame - 2);
			if (gate.result_entered || gate.match_end_candidate_seen || gate.pre_detach_wait_ticks != 0u)
				return false;
			gate.on_enter_result(c.anchorFrame + 1, false);
			gate.on_result_outcome_observed(c.endReason, c.numWinners, c.isTeamBattle);
		}

		bool rollbackActive = true;
		int32_t curSim = gate.result_entered_sim_frame;
		int32_t confSim = curSim;
		bool detached = false;
		bool finished = false;
		const bool mustAutoTerminate = c.abortMidway || c.autoSkip || c.peerDisconnects ||
			(c.endReason == kEndReasonNoContest) || (!c.isTeamBattle && c.numWinners != 1u);

		// Phase 1: pre-detach MUST terminate in <= kMaxResultDetachWaitFrames + 2 ticks under ALL conditions!
		for (int t = 0; t < kMaxResultDetachWaitFrames + 2; ++t)
		{
			const bool peerDiscNow = c.peerDisconnects && (t >= static_cast<int>(c.peerDisconnectTick));
			const bool abortNow = c.abortMidway && (t == 3);
			if (!c.simStalls)
			{
				++curSim;
				if (!peerDiscNow)
					++confSim;
			}
			else if (curSim < gate.result_entered_sim_frame + static_cast<int32_t>(c.stallOffset))
			{
				++curSim;
			}
			const auto act = gate.on_update_result(
				rollbackActive, false, true, abortNow, false,
				curSim, confSim, c.autoSkip, true, false, false, peerDiscNow);
			if (act == UpdateResultAction::kSkipImmediate)
			{
				rollbackActive = false;
				detached = true;
				finished = true;
				break;
			}
			if (act == UpdateResultAction::kTriggerDetachAndHold)
			{
				// While rollbackActive is still true, isResultFinished MUST hold false.
				if (gate.on_is_result_finished(true, true, false, false, c.autoSkip, true, false, false, peerDiscNow) !=
				    IsResultFinishedAction::kReturnFalse)
					return false;
				rollbackActive = false;
				detached = true;
				break;
			}
		}
		if (!detached)
			return false;

		if (finished)
			return true;

		// Phase 2: post-detach liveness check!
		for (uint32_t t = 0u; t <= kMaxPostDetachAutoSkipTicks + 2u; ++t)
		{
			const bool peerDiscNow = c.peerDisconnects && (t >= c.peerDisconnectTick);
			const bool wipeDone = c.wipeEverAsserts && (t >= 15u);
			const auto uAct = gate.on_update_result(
				false, false, true, c.abortMidway, false,
				curSim, confSim, c.autoSkip, !wipeDone, wipeDone, true, peerDiscNow);
			if (!c.abortMidway && uAct != UpdateResultAction::kRunRetailResult)
				return false;
			const auto fAct = gate.on_is_result_finished(
				false, true, c.abortMidway, false, c.autoSkip, !wipeDone, wipeDone, true, peerDiscNow);
			const bool forceActiveNow = c.abortMidway || c.autoSkip || peerDiscNow ||
				gate.peer_disconnected_during_result ||
				(c.endReason == kEndReasonNoContest) || (!c.isTeamBattle && c.numWinners != 1u);
			if (forceActiveNow)
			{
				if (fAct == IsResultFinishedAction::kReturnTrue)
				{
					finished = true;
					break;
				}
				if (fAct == IsResultFinishedAction::kRunOriginal)
					return false;
			}
			else
			{
				if (fAct != IsResultFinishedAction::kRunOriginal)
					return false;
				if (!mustAutoTerminate)
				{
					finished = true;
					break;
				}
			}
		}
		return finished;
	}

	void FuzzDomainC_MatchEndResultGate(SplitMix64& rng, uint32_t iterations)
	{
		VerifyMatchEndResultGate128Regressions();
		static constexpr std::array<uint8_t, 5> kEndReasons = { 1u, 2u, 7u, 8u, 9u };
		for (uint32_t it = 0u; it < iterations; ++it)
		{
			ResultFuzzCase c{};
			c.anchorFrame = 10 + static_cast<int32_t>(rng.Range(5000u));
			c.isTeamBattle = rng.Bool();
			c.numWinners = static_cast<uint8_t>(rng.Range(5u)); // 0..4
			c.endReason = kEndReasons[rng.Range(static_cast<uint32_t>(kEndReasons.size()))];
			c.autoSkip = rng.Bool();
			c.peerDisconnects = rng.Bool();
			c.peerDisconnectTick = static_cast<uint8_t>(rng.Range(12u));
			c.simStalls = rng.Bool();
			c.stallOffset = static_cast<uint8_t>(rng.Range(11u)); // 0..10 (real rollback_window 7..10!)
			c.abortMidway = (rng.Range(8u) == 0u);
			c.rewindBeforeDetach = rng.Bool();
			c.wipeEverAsserts = rng.Bool();

			if (!CheckResultGateFuzzCase(c))
			{
				FailHard("DomainC-ResultGateFuzz",
					"Deadlock or invariant violation at iter=" + std::to_string(it) +
					" team=" + std::to_string(c.isTeamBattle ? 1 : 0) +
					" numW=" + std::to_string(c.numWinners) +
					" endReason=" + std::to_string(c.endReason) +
					" autoSkip=" + std::to_string(c.autoSkip ? 1 : 0) +
					" peerDisc=" + std::to_string(c.peerDisconnects ? 1 : 0) +
					" simStalls=" + std::to_string(c.simStalls ? 1 : 0));
			}
		}
	}

	// -------------------------------------------------------------------------
	// 7. Domain D: 8-Port VirtualControllerHub & Input Normalization (hostileFloat)
	// -------------------------------------------------------------------------
	void ClassifyHostileFloatReach(float v) noexcept
	{
		if (std::isnan(v))
			REACHED(HostileFloatNaN);
		else if (std::isinf(v))
			REACHED(HostileFloatInf);
		else if (v == 0.0f && std::signbit(v))
			REACHED(HostileFloatNegZero);
		else if (std::fpclassify(v) == FP_SUBNORMAL)
			REACHED(HostileFloatSubnormal);
		else if (std::fabs(v) > 100.0f)
			REACHED(HostileFloatExtreme);
	}

	void FuzzDomainD_ControllersAndVirtualHub(SplitMix64& rng, uint32_t iterations)
	{
		using namespace RollbackHarness;
		VirtualControllerHub hub;
		std::array<bool, kMaxVirtualPorts> sampledPorts{};
		bool sawVpad = false;
		bool sawKpad = false;

		static constexpr std::array<VirtualDeviceKind, 10> kDevKinds = {
			VirtualDeviceKind::HpadDirect,
			VirtualDeviceKind::Wup028Raw,
			VirtualDeviceKind::VpadDirect,
			VirtualDeviceKind::KpadDirect,
			VirtualDeviceKind::MappedVpad,
			VirtualDeviceKind::MappedPro,
			VirtualDeviceKind::MappedClassic,
			VirtualDeviceKind::MappedWiimote,
			VirtualDeviceKind::MappedNunchuk,
			VirtualDeviceKind::MappedKeyboard,
		};
		static constexpr std::array<uint8_t, 4> kWpadTypes = {
			kVctrlWpadUrcc,
			kVctrlWpadClassic,
			kVctrlWpadCore,
			kVctrlWpadFreestyle,
		};

		for (uint32_t it = 0u; it < iterations; ++it)
		{
			const int port = static_cast<int>(it % static_cast<uint32_t>(kMaxVirtualPorts));
			const auto kind = kDevKinds[rng.Range(static_cast<uint32_t>(kDevKinds.size()))];
			const uint8_t wpadType = kWpadTypes[rng.Range(static_cast<uint32_t>(kWpadTypes.size()))];

			VirtualPadSpec spec{};
			spec.gcMode = IsVirtualGcDeviceKind(kind);
			spec.connected = (rng.Range(10u) != 0u);
			spec.bootZeroInvalid = (rng.Range(20u) == 0u);
			spec.buttons = rng.NextU32();
			spec.stickX = HostileFloat(rng);
			spec.stickY = HostileFloat(rng);
			spec.cStickX = HostileFloat(rng);
			spec.cStickY = HostileFloat(rng);
			spec.triggerL = HostileFloat(rng);
			spec.triggerR = HostileFloat(rng);
			ClassifyHostileFloatReach(spec.stickX);
			ClassifyHostileFloatReach(spec.stickY);
			ClassifyHostileFloatReach(spec.triggerL);

			// Direct BuildPadFromSpec check: ZERO NaN/Inf/-0.0f leaks!
			Rollback::PadInput builtPad{};
			GameCube::PadStatus builtGc{};
			BuildPadFromSpec(spec, builtPad, builtGc);

			const auto checkAxis = [](float v) noexcept {
				return std::isfinite(v) && v >= -1.0f && v <= 1.0f && !(v == 0.0f && std::signbit(v));
			};
			const auto checkTrig = [](float v) noexcept {
				return std::isfinite(v) && v >= 0.0f && v <= 1.0f && !(v == 0.0f && std::signbit(v));
			};
			FUZZ_CHECK("DomainD-HostileFloat",
				checkAxis(builtPad.lx) && checkAxis(builtPad.ly) &&
				checkAxis(builtPad.rx) && checkAxis(builtPad.ry) &&
				checkTrig(builtPad.triggerL) && checkTrig(builtPad.triggerR),
				"BuildPadFromSpec must sanitize NaN/Inf/-0.0f/extreme floats into canonical ranges");

			// Configure and sample 8-port VirtualControllerHub.
			const uint8_t bootZero = (rng.Range(16u) == 0u) ? 2u : 0u;
			const int8_t kpadCh = IsVirtualKpadDeviceKind(kind) ? static_cast<int8_t>(port % kMaxVirtualKpadChannels) : -1;
			const int8_t vpadCh = IsVirtualVpadDeviceKind(kind) ? static_cast<int8_t>(port % kMaxVirtualVpadChannels) : -1;
			hub.ConfigureSlot(port, kind, spec.connected, wpadType, bootZero, nullptr, kpadCh, vpadCh, static_cast<int8_t>(port));

			if (bootZero > 0u && spec.connected && (IsVirtualGcDeviceKind(kind) || IsVirtualMappedDeviceKind(kind)))
			{
				VirtualDeviceKind outK{};
				bool outConn = false;
				Rollback::PadInput outP{};
				GameCube::PadStatus outG{}, outOrig{};
				FUZZ_CHECK("DomainD-Vctrl",
					hub.TrySampleVirtualGcPort(port, it, it, false, outK, outConn, outP, outG, outOrig) &&
					outG.bootZeroInvalid,
					"Boot-zero virtual GC port must emit bootZeroInvalid before settling");
				REACHED(VctrlBootZeroInvalidHandled);
			}

			hub.SetPad(port, spec, kind, wpadType);

			if (IsVirtualGcDeviceKind(kind) || IsVirtualMappedDeviceKind(kind))
			{
				VirtualDeviceKind outK{};
				bool outConn = false;
				Rollback::PadInput outP{};
				GameCube::PadStatus outG{}, outOrig{};
				FUZZ_CHECK("DomainD-Vctrl",
					hub.TrySampleVirtualGcPort(port, it, it, false, outK, outConn, outP, outG, outOrig),
					"Active GC/Mapped virtual port must sample cleanly");
				FUZZ_CHECK("DomainD-Vctrl",
					checkAxis(outP.lx) && checkAxis(outP.ly) && checkTrig(outP.triggerL) && checkTrig(outP.triggerR),
					"Sampled GC/Mapped pad floats must stay finite and bounded");
				sampledPorts[static_cast<size_t>(port)] = true;
			}
			else if (IsVirtualVpadDeviceKind(kind))
			{
				Rollback::PadInput outP{};
				bool outConn = false;
				if (hub.TrySampleVirtualVpad(vpadCh, it, it, false, outP, outConn))
				{
					FUZZ_CHECK("DomainD-Vctrl",
						checkAxis(outP.lx) && checkAxis(outP.ly) && checkAxis(outP.rx) && checkAxis(outP.ry),
						"Sampled VPAD floats must stay finite and bounded");
					sampledPorts[static_cast<size_t>(port)] = true;
					sawVpad = true;
				}
			}
			else if (IsVirtualKpadDeviceKind(kind))
			{
				uint8_t outDev = 0u;
				Rollback::PadInput outP{};
				bool outConn = false;
				if (hub.TrySampleVirtualKpad(kpadCh, it, it, false, outDev, outP, outConn))
				{
					FUZZ_CHECK("DomainD-Vctrl",
						checkAxis(outP.lx) && checkAxis(outP.ly) && checkAxis(outP.rx) && checkAxis(outP.ry),
						"Sampled KPAD floats must stay finite and bounded");
					sampledPorts[static_cast<size_t>(port)] = true;
					sawKpad = true;
				}
			}

			// Fuzz RollbackInputPolicy helpers: pre-Frame-0 GC neutralization, shoulder routing, springless click.
			{
				std::array<GameCube::PadStatus, GameCube::kNumPorts> gcPorts{};
				for (auto& g : gcPorts)
					g = builtGc;
				const bool filled = Rollback::FillPreFrameZeroRollbackGcPorts(
					/*isSessionRunning=*/false, /*isNetConnected=*/true,
					/*isGameplayRollbackEligible=*/true, /*netActiveSlotMask=*/0x0Fu,
					/*gcModeSlotMask=*/0x0Fu, gcPorts);
				FUZZ_CHECK("DomainD-InputPolicy", filled, "Pre-Frame-0 rollback GC fill must activate");
				for (const auto& g : gcPorts)
				{
					FUZZ_CHECK("DomainD-InputPolicy",
						g.buttons == 0u && g.stickX == 128u && g.stickY == 128u &&
						g.triggerL == 0u && g.triggerR == 0u,
						"Pre-Frame-0 GC ports must neutralize to clean neutral state");
				}
				REACHED(InputPreFrameZeroGcNeutralized);

				Rollback::MappedShoulderRouting sr{};
				sr.gcBitForL = Rollback::DecodeMappedShoulderCode(static_cast<uint16_t>(rng.Range(4u)));
				sr.gcBitForR = Rollback::DecodeMappedShoulderCode(static_cast<uint16_t>(rng.Range(4u)));
				sr.gcBitForZL = Rollback::DecodeMappedShoulderCode(static_cast<uint16_t>(rng.Range(4u)));
				sr.gcBitForZR = Rollback::DecodeMappedShoulderCode(static_cast<uint16_t>(rng.Range(4u)));
				const uint16_t packed = Rollback::PackMappedShoulderRouting(sr);
				const auto unpacked = Rollback::UnpackMappedShoulderRouting(packed);
				FUZZ_CHECK("DomainD-InputPolicy", unpacked == sr, "MappedShoulderRouting pack/unpack must round-trip");

				GameCube::PadStatus sp = GameCube::PadStatus::Neutral();
				sp.buttons = static_cast<uint16_t>(GameCube::BTN_L | GameCube::BTN_R);
				sp.triggerL = 0u;
				sp.triggerR = 0u;
				Rollback::ApplySpringlessDigitalClickPassthrough(sp, /*allowed=*/true);
				FUZZ_CHECK("DomainD-InputPolicy", sp.triggerL >= 180u && sp.triggerR >= 180u,
					"Springless digital click passthrough must raise analog triggers");
				REACHED(InputShoulderRoutingAndSpringlessClick);
			}

			// Fuzz libwiiunet Smash4 HPAD wire pack/unpack + circle clamp + online START strip.
			{
				wiiunet::smash4::Smash4Pad in{};
				in.buttons = static_cast<uint16_t>(rng.NextU32());
				in.sx = static_cast<int8_t>(static_cast<int>(rng.Range(256u)) - 128);
				in.sy = static_cast<int8_t>(static_cast<int>(rng.Range(256u)) - 128);
				in.cx = static_cast<int8_t>(static_cast<int>(rng.Range(256u)) - 128);
				in.cy = static_cast<int8_t>(static_cast<int>(rng.Range(256u)) - 128);
				in.tl = static_cast<uint8_t>(rng.Range(256u));
				in.tr = static_cast<uint8_t>(rng.Range(256u));
				wiiunet::smash4::apply_online_button_policy(in, /*strip_start=*/true);
				FUZZ_CHECK("DomainD-HpadWire", (in.buttons & wiiunet::smash4::kBtnStart) == 0u,
					"Online START policy must strip kBtnStart");
				uint8_t wire[wiiunet::smash4::kSmash4InputSize]{};
				wiiunet::smash4::pack_smash4_pad(in, wire);
				const auto out = wiiunet::smash4::unpack_smash4_pad(wire);
				const int mainR2 = static_cast<int>(out.sx) * out.sx + static_cast<int>(out.sy) * out.sy;
				const int subR2 = static_cast<int>(out.cx) * out.cx + static_cast<int>(out.cy) * out.cy;
				const int mainLenFloor = static_cast<int>(std::sqrt(static_cast<float>(mainR2)));
				const int subLenFloor = static_cast<int>(std::sqrt(static_cast<float>(subR2)));
				FUZZ_CHECK("DomainD-HpadWire",
					std::abs(static_cast<int>(out.sx)) <= wiiunet::smash4::kStickMax &&
					std::abs(static_cast<int>(out.sy)) <= wiiunet::smash4::kStickMax &&
					std::abs(static_cast<int>(out.cx)) <= wiiunet::smash4::kSubstickMax &&
					std::abs(static_cast<int>(out.cy)) <= wiiunet::smash4::kSubstickMax &&
					mainLenFloor <= wiiunet::smash4::kStickMax &&
					subLenFloor <= wiiunet::smash4::kSubstickMax &&
					out.tl <= wiiunet::smash4::kTriggerMax &&
					out.tr <= wiiunet::smash4::kTriggerMax &&
					(out.buttons & 0xF000u) == 0u,
					"Unpacked Smash4Pad must satisfy retail nn_hpad axis, floor-radius, and trigger bounds");
				uint8_t wire2[wiiunet::smash4::kSmash4InputSize]{};
				wiiunet::smash4::pack_smash4_pad(out, wire2);
				FUZZ_CHECK("DomainD-HpadWire", std::memcmp(wire, wire2, sizeof(wire)) == 0,
					"Smash4Pad wire pack->unpack->pack must be canonical idempotent");
				REACHED(HpadWireRoundTripAndCircleClamp);
			}
		}

		bool all8Sampled = true;
		for (bool b : sampledPorts)
			all8Sampled = all8Sampled && b;
		FUZZ_CHECK("DomainD-Vctrl", all8Sampled, "All 8 VirtualControllerHub ports (0..7) must be exercised");
		REACHED(VctrlPort0To7AllSampled);
		FUZZ_CHECK("DomainD-Vctrl", sawVpad && sawKpad, "Both VPAD and KPAD virtual controllers must be exercised");
		REACHED(VctrlVpadAndKpadAllTypesSampled);

		// Reset MUST leave hub 100% inert (zero bleed).
		hub.Reset();
		FUZZ_CHECK("DomainD-Vctrl", !hub.IsActive() && !hub.HasVirtualGcDevice(),
			"Reset VirtualControllerHub must be completely inert");
		for (int p = 0; p < kMaxVirtualPorts; ++p)
		{
			VirtualDeviceKind outK{};
			bool outConn = false;
			Rollback::PadInput outP{};
			GameCube::PadStatus outG{}, outOrig{};
			FUZZ_CHECK("DomainD-Vctrl",
				!hub.TrySampleVirtualGcPort(p, 0, 0, false, outK, outConn, outP, outG, outOrig),
				"Inert hub must return false for all 8 ports");
		}
		REACHED(VctrlResetInertZeroBleed);
	}

	// -------------------------------------------------------------------------
	// 8. Domain E: Overflow O2/O3 Regressions (#128 mid-Results DC, 2d0e0fe, fb7f893)
	// -------------------------------------------------------------------------
	void VerifyOverflowO2O3Regressions()
	{
		// #128: P1 disconnects AFTER normal symmetric pre-xscene_result detach while
		// P2 is viewing native Results (autoSkipResults == false). P2 MUST transition
		// cleanly from kRunOriginal -> kReturnTrue once banner completes (0 deadlock!).
		{
			Smash4Online::MatchEndResultGateState gate{};
			gate.on_enter_result(300, false);
			gate.on_result_outcome_observed(Smash4Online::kEndReasonNormalOrSdFinal, 1u, false);
			const auto det = gate.on_update_result(
				true, false, true, false, false, 308, 308, false, true, false, false, false);
			FUZZ_CHECK("Overflow-128", det == Smash4Online::UpdateResultAction::kTriggerDetachAndHold,
				"Normal connected finish must detach at anchor+8");
			// First few ticks post-detach: peer still connected -> native Results (kRunOriginal).
			(void)gate.on_update_result(false, false, true, false, false, 308, 308, false, true, false, true, false);
			FUZZ_CHECK("Overflow-128",
				gate.on_is_result_finished(false, true, false, false, false, true, false, true, false) ==
				Smash4Online::IsResultFinishedAction::kRunOriginal,
				"Connected native Results must return kRunOriginal before peer disconnects");
			// Peer quits mid-Results -> P2 MUST finish cleanly within bounded ticks.
			bool exited = false;
			for (uint32_t t = 0u; t < Smash4Online::kMaxPostDetachAutoSkipTicks + 5u; ++t)
			{
				(void)gate.on_update_result(
					false, false, true, false, false, 308, 308, false, (t < 12u), (t >= 12u), true, /*peer_disc=*/(t == 2u));
				if (gate.on_is_result_finished(false, true, false, false, false, (t < 12u), (t >= 12u), true, false) ==
				    Smash4Online::IsResultFinishedAction::kReturnTrue)
				{
					exited = true;
					break;
				}
			}
			FUZZ_CHECK("Overflow-128", exited, "Mid-Results peer disconnect must exit Results cleanly");
			REACHED(Overflow128MidResultsPeerDisconnectExits);
		}

		// 2d0e0fe: Mii offscreen face/HUD RTT bake window + target extent filter.
		FUZZ_CHECK("Overflow-2d0e0fe",
			!ForGloryOnline::Extensions::IsMiiOffscreenBakeWindowActiveAt(1000u, 0u) &&
			ForGloryOnline::Extensions::IsMiiOffscreenBakeWindowActiveAt(1000u, 3500u) &&
			ForGloryOnline::Extensions::IsMiiOffscreenBakeWindowActiveAt(3500u, 3500u) &&
			!ForGloryOnline::Extensions::IsMiiOffscreenBakeWindowActiveAt(3501u, 3500u),
			"Mii offscreen bake window boundary check failed");
		FUZZ_CHECK("Overflow-2d0e0fe",
			ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(256u, 256u, 1u) &&
			ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(1024u, 1024u, 1u) &&
			!ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(1280u, 720u, 1u) &&
			!ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(1920u, 1080u, 1u) &&
			!ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(854u, 480u, 1u) &&
			!ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(512u, 512u, 0u),
			"Mii offscreen RTT target filter must allow <=1024 color RTTs and exclude TV/DRC/depth-only");
		REACHED(Overflow2d0e0feMiiBakeWindowAndTarget);

		// 2d0e0fe: S4CP peer Mii sync hold across all 3 Mii Fighter classes (1=Brawler, 2=Swordfighter, 3=Gunner).
		for (uint8_t fid = 1u; fid <= 3u; ++fid)
		{
			const uint8_t cls = static_cast<uint8_t>(fid - 1u);
			const uint8_t wrongCls = static_cast<uint8_t>((cls + 1u) % 3u);
			FUZZ_CHECK("Overflow-2d0e0fe",
				Smash4Online::ShouldWaitForS4cpPeerMii(true, fid, false, 0u, 0u) &&
				Smash4Online::ShouldWaitForS4cpPeerMii(true, fid, true, wrongCls, 449u) &&
				!Smash4Online::ShouldWaitForS4cpPeerMii(true, fid, true, cls, 0u) &&
				!Smash4Online::ShouldWaitForS4cpPeerMii(true, fid, false, 0u, 450u) &&
				!Smash4Online::ShouldWaitForS4cpPeerMii(false, fid, false, 0u, 0u),
				"S4CP Mii wait predicate failed for Mii class");
		}
		FUZZ_CHECK("Overflow-2d0e0fe",
			!Smash4Online::ShouldWaitForS4cpPeerMii(true, 4u, false, 0u, 0u),
			"Non-Mii fighter must never wait for S4MP Mii packet");
		REACHED(Overflow2d0e0feS4cpMiiAll3Classes);

		// fb7f893: Mod-ruleset custom Mii size policy & S4RM wire flags round-trip across all 256 byte values.
		FUZZ_CHECK("Overflow-fb7f893",
			!Smash4Online::ResolveOnlineCustomMiiSize(false, false, false, false) &&
			Smash4Online::ResolveOnlineCustomMiiSize(true, false, false, false) &&
			Smash4Online::ResolveOnlineCustomMiiSize(false, true, true, true) &&
			!Smash4Online::ResolveOnlineCustomMiiSize(true, true, true, false) &&
			Smash4Online::ResolveOnlineCustomMiiSize(true, true, false, false),
			"ResolveOnlineCustomMiiSize truth table failed");
		for (uint32_t raw = 0u; raw < 256u; ++raw)
		{
			bool hasOv = false;
			bool cust = false;
			Smash4Online::UnpackS4rmCustomMiiSizeFlags(static_cast<uint8_t>(raw), hasOv, cust);
			if (!hasOv)
				FUZZ_CHECK("Overflow-fb7f893", !cust, "Unset override bit must force customMiiSize=false");
			const uint8_t repacked = Smash4Online::PackS4rmCustomMiiSizeFlags(hasOv, cust);
			bool hasOv2 = false;
			bool cust2 = false;
			Smash4Online::UnpackS4rmCustomMiiSizeFlags(repacked, hasOv2, cust2);
			FUZZ_CHECK("Overflow-fb7f893", hasOv == hasOv2 && cust == cust2,
				"S4RM custom Mii size flags must round-trip cleanly");
		}
		REACHED(OverflowFb7f893CustomMiiSizeAndS4rmFlags);

		// S4RM bans + Room Handicap Policy wire byte: exhaustive 256-value round-trip & invariant check.
		for (uint32_t raw = 0u; raw < 256u; ++raw)
		{
			uint8_t bans = 0u;
			bool hasHc = false;
			bool hcOn = false;
			uint16_t hcMax = 0u;
			Smash4Online::UnpackS4rmBansAndHandicap(static_cast<uint8_t>(raw), bans, hasHc, hcOn, hcMax);
			FUZZ_CHECK("S4RM-Handicap", bans <= 5u, "Unpacked S4RM bans must stay <= 5");
			if (!hasHc)
				FUZZ_CHECK("S4RM-Handicap", !hcOn && hcMax == 0u, "Legacy S4RM byte must not claim handicap override");
			if (!hcOn)
				FUZZ_CHECK("S4RM-Handicap", hcMax == 0u, "Disabled handicap must force maxPct == 0");
			FUZZ_CHECK("S4RM-Handicap", hcMax <= Smash4Online::kMaxRoomCustomHandicapPct,
				"Unpacked S4RM handicap maxPct must stay <= 80%");
			const uint8_t repacked = Smash4Online::PackS4rmBansAndHandicap(bans, hasHc, hcOn, hcMax);
			uint8_t bans2 = 0u;
			bool hasHc2 = false;
			bool hcOn2 = false;
			uint16_t hcMax2 = 0u;
			Smash4Online::UnpackS4rmBansAndHandicap(repacked, bans2, hasHc2, hcOn2, hcMax2);
			FUZZ_CHECK("S4RM-Handicap",
				bans == bans2 && hasHc == hasHc2 && hcOn == hcOn2 && hcMax == hcMax2,
				"S4RM bans+handicap wire packing must be idempotent");
		}
		REACHED(S4rmHandicapBansRoundTripAll256);

		// S4RM trailing "S4RE" stage-extras (omegaStages + linkedStages) round-trip + initial stageForm symmetry.
		{
			FUZZ_CHECK("S4RM-StageExtras",
				Smash4Online::ResolveInitialMatchStageForm(true, 30u, true, { 30u }, false, {}) == 1u &&
				Smash4Online::ResolveInitialMatchStageForm(true, 1u, true, { 30u }, false, {}) == 0u &&
				Smash4Online::ResolveInitialMatchStageForm(true, 30u, true, {}, true, { 30u }) == 0u &&
				Smash4Online::ResolveInitialMatchStageForm(true, 30u, false, {}, true, { 30u }) == 0u &&
				Smash4Online::ResolveInitialMatchStageForm(false, 43u, false, {}, true, { 43u, 31u, 49u }) == 1u,
				"ResolveInitialMatchStageForm room/legacy/official truth table failed");
			REACHED(S4rmStageExtrasRoundTripAndHostileReject);
		}

		// U2 Direct CSS short-Z button target: Vanilla / 4xM 1.8.2 -> 0u (no costume/port-color swap),
		// 4xM Dev PortColors patch -> ZR/Z (0x0040).
		FUZZ_CHECK("Direct-ShortZ",
			Smash4Online::ResolveUnlockedCssShortZInjectButton(false) == 0u &&
			Smash4Online::ResolveUnlockedCssShortZInjectButton(true) == Smash4Online::kCssShortZCanonicalBtnZr,
			"Direct CSS short-Z button resolution mismatch");
		REACHED(DirectShortZVanillaVs4xmButtonTarget);

		// Ranked Bo3 Game 2+ post-strike StageSelectScene -> CSS return scene-stack & CEMU_AREA seqMgr fuzz:
		{
			SplitMix64 bo3Rng(0x424F3353535332ULL);
			constexpr uint32_t kSeq = 0x115F0CC8u;
			constexpr uint32_t kChild = 0x116A2040u;
			for (uint32_t i = 0u; i < 4096u; ++i)
			{
				const uint32_t mgrBucket = bo3Rng.Range(4u);
				const uint32_t seqMgr = (mgrBucket == 0u)
					? (0x0E000000u + (bo3Rng.NextU32() & 0x01BFFFFCu)) // CEMU_AREA default thread stack
					: (mgrBucket == 1u)
						? (0x10000000u + (bo3Rng.NextU32() & 0x1FFFFFFCu)) // MEM2
						: (mgrBucket == 2u)
							? (bo3Rng.NextU32() & 0x00FFFFFFu) // Invalid low VA
							: 0u;
				const uint32_t curBucket = bo3Rng.Range(3u);
				const uint32_t curScene = (curBucket == 0u) ? kChild : ((curBucket == 1u) ? kSeq : 0u);
				const uint8_t curIsExiting = bo3Rng.Bool() ? 1u : 0u;
				const uint32_t topState = bo3Rng.Range(6u);
				const bool hasPop = bo3Rng.Bool();
				const bool hasReplace = bo3Rng.Bool();

				const auto act = Smash4Online::ResolveSssReturnToCssAction(
					kSeq, seqMgr, curScene, curIsExiting, topState, hasPop, hasReplace);

				if (seqMgr < 0x01000000u || !hasReplace || curScene == 0u)
				{
					FUZZ_CHECK("Bo3-SSS-Return", act == Smash4Online::SssReturnToCssAction::None,
						"Invalid seqMgr/hooks/null curScene must fail closed to None");
				}
				else if (curScene == kSeq)
				{
					FUZZ_CHECK("Bo3-SSS-Return", act == Smash4Online::SssReturnToCssAction::RequestState1Direct,
						"Already on MeleeLocalSequenceScene must NEVER pop MeleeLocalSequenceScene");
					REACHED(Bo3Game2SceneStackNeverPopsMeleeLocalSeq);
				}
				else if (curIsExiting == 0u && hasPop && topState == 2u)
				{
					FUZZ_CHECK("Bo3-SSS-Return", act == Smash4Online::SssReturnToCssAction::PopChildViaRetailBack,
						"Live StageSelectScene under state 2 with valid stack/MEM2 seqMgr must pop via retail back");
					if (seqMgr >= 0x0E000000u && seqMgr < 0x10000000u)
						REACHED(Bo3Game2StackAllocatedSeqMgrPopToCss);
				}
				else if (curIsExiting != 0u)
				{
					FUZZ_CHECK("Bo3-SSS-Return",
						act != Smash4Online::SssReturnToCssAction::PopChildViaRetailBack &&
						act != Smash4Online::SssReturnToCssAction::PopChildAndReplaceState1,
						"Already-exiting child scene must NEVER double-pop");
				}
			}
		}
	}

	void FuzzDomainF_DirectLivenessAndRankedCharPick(SplitMix64& rng, uint32_t iterations)
	{
		using namespace Smash4Online;
		const std::array<uint8_t, 32> zeroManifest{};
		const EffectiveHandicapPolicy zeroHc{};
		const uint32_t iters = std::max<uint32_t>(iterations, 1000u);
		for (uint32_t i = 0u; i < iters; ++i)
		{
			// 1. Paired CSS & Direct SSS liveness monotonicity + S4KA/S4DC packet validation
			const bool pairedActive = rng.Bool();
			const bool heard = rng.Bool();
			const uint64_t silentMs = rng.Range(20000u);
			const bool cssTimedOut = EvaluatePairedCssPeerLiveness(pairedActive, heard, silentMs);
			if (!pairedActive && cssTimedOut)
				FailHard("DomainF", "EvaluatePairedCssPeerLiveness fired when inactive");
			if (pairedActive && heard && silentMs >= kPairedCssDeadPeerTimeoutMs)
			{
				if (!cssTimedOut)
					FailHard("DomainF", "EvaluatePairedCssPeerLiveness failed to time out heard peer >= 6s");
				REACHED(DirectPairedCssDeadPeerTimeout);
			}

			const bool sssTimedOut = EvaluateDirectSssPeerLiveness(pairedActive, heard, silentMs);
			if (pairedActive && heard && silentMs >= kS4ssDeadPeerTimeoutMs)
			{
				if (!sssTimedOut)
					FailHard("DomainF", "EvaluateDirectSssPeerLiveness failed to time out heard SSS peer >= 6s");
				REACHED(DirectSssDeadPeerTimeout);
			}

			const uint8_t sSlot = static_cast<uint8_t>(rng.Range(8u));
			const uint8_t lSlot = static_cast<uint8_t>(rng.Range(8u));
			const uint32_t mh = rng.NextU32() | 1u;
			const auto ka = MakePairedCssKeepalivePacket(sSlot, mh, i, true);
			const auto dc = MakePairedCssDisconnectPacket(sSlot, mh, 2u, i % 3u);
			if (IsValidRemoteKeepalivePacket(ka, lSlot, mh) != (sSlot != lSlot))
				FailHard("DomainF", "IsValidRemoteKeepalivePacket slot guard mismatch");
			if (IsValidRemoteDisconnectPacket(dc, lSlot, mh) != (sSlot != lSlot))
				FailHard("DomainF", "IsValidRemoteDisconnectPacket slot guard mismatch");

			// 2. Ranked Game 1 Blind Pick S4SK symmetry across arbitrary pre-search fighters
			MatchSetup a{}, b{};
			a.rankedMode = true;
			b.rankedMode = true;
			a.matchSeed = b.matchSeed = rng.NextU64();
			a.players[0].active = b.players[0].active = true;
			a.players[1].active = b.players[1].active = true;
			a.players[0].padSlot = b.players[0].padSlot = 9;
			a.players[1].padSlot = b.players[1].padSlot = 10;
			a.players[0].fighterId = static_cast<uint8_t>(rng.Range(60u));
			a.players[0].costumeId = static_cast<uint8_t>(rng.Range(8u));
			a.players[0].hasMii = (a.players[0].fighterId >= 1u && a.players[0].fighterId <= 3u);
			b.players[1].fighterId = static_cast<uint8_t>(rng.Range(60u));
			b.players[1].costumeId = static_cast<uint8_t>(rng.Range(8u));
			b.players[1].hasMii = (b.players[1].fighterId >= 1u && b.players[1].fighterId <= 3u);
			CanonicalizeSetupForPreMatchBlindPick(a, true);
			CanonicalizeSetupForPreMatchBlindPick(b, true);
			if (ComputeMatchSetupKeyPure(a, 0x03u, zeroManifest, 1u, 10u, 0u, false, true, false, zeroHc) !=
			    ComputeMatchSetupKeyPure(b, 0x03u, zeroManifest, 1u, 10u, 0u, false, true, false, zeroHc))
				FailHard("DomainF", "CanonicalizeSetupForPreMatchBlindPick broke S4SK symmetry");
			REACHED(RankedBlindPickS4skSymmetry);

			// 3. Game 2+ Loser NEVER prematurely auto-locks while waiting on Winner
			const int winnerSlot = static_cast<int>(rng.Range(3u)) - 1; // -1, 0, 1
			const int localSlot = static_cast<int>(rng.Range(2u));
			const bool myLocked = rng.Bool();
			const bool peerLocked = rng.Bool();
			const int64_t elapsedSec = static_cast<int64_t>(rng.Range(30u)) - 5ll;
			const auto td = EvaluateCharPickTimeout(false, winnerSlot, localSlot, myLocked, peerLocked, elapsedSec);
			if (winnerSlot >= 0 && localSlot != winnerSlot && !peerLocked)
			{
				if (td.shouldAutoLockLocal)
					FailHard("DomainF", "Game 2+ Loser auto-locked while waiting on Winner");
				if (elapsedSec >= static_cast<int64_t>(kCharPickGraceSeconds + kCharPickWaitTimeoutSeconds) &&
				    !myLocked && !td.shouldTimeoutPeer)
					FailHard("DomainF", "Game 2+ Loser failed to time out stalled Winner");
				REACHED(RankedCharPickLoserNeverPrematureAutoLocks);
			}

			// 4. Turn telemetry flips cleanly to (1 - winnerSlot) once Winner locks
			if (winnerSlot >= 0)
			{
				const bool winnerLocked = (localSlot == winnerSlot) ? myLocked : peerLocked;
				const int turn = ComputeCharPickTurnSlot(true, winnerSlot, localSlot, myLocked, peerLocked);
				const int expected = winnerLocked ? (1 - winnerSlot) : winnerSlot;
				if (turn != expected)
					FailHard("DomainF", "ComputeCharPickTurnSlot mismatch");
				if (winnerLocked)
					REACHED(RankedCharPickTurnFlipAfterWinnerLocks);
			}

			// 5. Random concealment preserves '?' for BOTH 0u and 200u after starter roll
			MatchSetup rs{};
			rs.players[0].active = true;
			rs.players[0].fighterId = rng.Bool() ? 0u : 200u;
			rs.players[1].active = true;
			rs.players[1].fighterId = static_cast<uint8_t>(4u + rng.Range(50u));
			MarkRandomPicksBeforeResolve(rs);
			rs.players[0].fighterId = 10u; // resolved starter
			if (!ShouldShowSssCardAsRandom(rs.players[0]) || ShouldShowSssCardAsRandom(rs.players[1]))
				FailHard("DomainF", "Random SSS concealment invariant violated");
			REACHED(RankedRandomSssConcealmentBoth0And200);

			// 6. CSS Chat top-offset handles hostileFloat() safely (never NaN/Inf/negative)
			const float hf = HostileFloat(rng);
			const float off = ComputeCssChatTopOffsetPx(hf);
			if (!std::isfinite(off) || off < 0.0f)
				FailHard("DomainF", "ComputeCssChatTopOffsetPx returned non-finite or negative offset");
		}
	}
} // namespace

int main(int argc, char** argv)
{
	uint64_t seed = 0x474C4F52594139ULL; // "GLORYA9"
	uint32_t iterations = 10000u;
	for (int i = 1; i < argc; ++i)
	{
		const std::string_view arg(argv[i]);
		if (arg.rfind("--seed=", 0u) == 0u)
			seed = std::strtoull(std::string(arg.substr(7u)).c_str(), nullptr, 0);
		else if (arg.rfind("--iterations=", 0u) == 0u)
			iterations = static_cast<uint32_t>(std::strtoul(std::string(arg.substr(13u)).c_str(), nullptr, 0));
	}

	const auto t0 = std::chrono::steady_clock::now();
	SplitMix64 rng(seed);

	VerifyDdminShrinkerSelfTest();
	FuzzDomainA_BoundaryAndLifecycle(rng, iterations);
	FuzzDomainB_RulesSssDirectZ(rng, iterations);
	FuzzDomainC_MatchEndResultGate(rng, iterations);
	FuzzDomainD_ControllersAndVirtualHub(rng, iterations);
	VerifyOverflowO2O3Regressions();
	FuzzDomainF_DirectLivenessAndRankedCharPick(rng, iterations);

	size_t unreached = 0u;
	uint64_t totalHits = 0u;
	for (size_t i = 0u; i < static_cast<size_t>(ReachId::Count); ++i)
	{
		totalHits += g_reachCounts[i];
		if (g_reachCounts[i] == 0u)
		{
			std::fprintf(stderr, "UNREACHED PATH: %s\n", ReachName(static_cast<ReachId>(i)));
			++unreached;
		}
	}

	const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - t0).count();

	std::printf(
		"CemuSmash4SessionFuzzTest: iterations=%u seed=0x%llx reached=%zu/%zu unreached=%zu total_hits=%llu elapsed_ms=%lld\n",
		iterations,
		static_cast<unsigned long long>(seed),
		static_cast<size_t>(ReachId::Count) - unreached,
		static_cast<size_t>(ReachId::Count),
		unreached,
		static_cast<unsigned long long>(totalHits),
		static_cast<long long>(elapsedMs));
	if (unreached != 0u)
		return 1;
	return 0;
}
