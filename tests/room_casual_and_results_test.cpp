// Unit & integration tests for Opt-In Room Show Results Screen (ViewingResults)
// and Casual Room Suite (SLAJ/SLHG/Custom Equipment, Special Smash, Quick Casual Wins,
// Competitive Firewall, and In-CSS All-Fighter Loadout Editor).

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "smash4_online/casual_rules.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#define CHECK(expr)                                                              \
	do                                                                           \
	{                                                                            \
		if (!(expr))                                                             \
		{                                                                        \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
			std::exit(1);                                                        \
		}                                                                        \
	} while (0)

namespace
{
	void TestViewingResultsLifecycleAndGate()
	{
		using namespace Smash4Online;

		CHECK(MatchLifecyclePhaseToState(MatchLifecyclePhase::ViewingResults) == State::ViewingResults);
		CHECK(std::string(MatchLifecyclePhaseToString(MatchLifecyclePhase::ViewingResults)) == "viewing_results");
		CHECK(ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::ViewingResults));

		// Bounded exit ceilings (Free-Play 60s = 3600f, Bo3 15s = 900f)
		CHECK(!ShouldAutoExitViewingResults(false, 0u));
		CHECK(!ShouldAutoExitViewingResults(false, smash4_online::kViewingResultsFreePlayMaxFrames - 1u));
		CHECK(ShouldAutoExitViewingResults(false, smash4_online::kViewingResultsFreePlayMaxFrames));
		CHECK(!ShouldAutoExitViewingResults(true, smash4_online::kViewingResultsBo3MaxFrames - 1u));
		CHECK(ShouldAutoExitViewingResults(true, smash4_online::kViewingResultsBo3MaxFrames));

		// Whisper-quiet Bo3 countdown cue: hidden on Free-Play and early Bo3 (>10s remain), shown <=10s
		CHECK(ComputeViewingResultsCountdownSeconds(false, 3500u) == 0);
		CHECK(ComputeViewingResultsCountdownSeconds(true, 0u) == 0);
		CHECK(ComputeViewingResultsCountdownSeconds(true, 299u) == 0);
		CHECK(ComputeViewingResultsCountdownSeconds(true, 300u) == 10);
		CHECK(ComputeViewingResultsCountdownSeconds(true, 840u) == 1);
		CHECK(ComputeViewingResultsCountdownSeconds(true, 900u) == 0);

		// Critical MatchEndResultGateState fix:
		// Wall-clock host_detach_triggered with match_result_committed == true and NO peer disconnect
		// must NOT falsely force-skip opt-in Room Results Screen (auto_skip_results == false).
		MatchEndResultGateState gate{};
		gate.on_finalize_winner(4000, false);
		gate.mark_match_result_committed();
		gate.on_result_outcome_observed(kEndReasonNormalOrSdFinal, 1u, false);
		gate.host_detach_triggered = true;
		CHECK(!gate.should_force_finish_after_banner(/*auto_skip_results=*/false, /*peer_disconnected=*/false));
		CHECK(gate.should_force_finish_after_banner(/*auto_skip_results=*/true, /*peer_disconnected=*/false));
		CHECK(gate.should_force_finish_after_banner(/*auto_skip_results=*/false, /*peer_disconnected=*/true));

		// Uncommitted host_detach_triggered MUST still fail-closed and force finish.
		MatchEndResultGateState uncommitted{};
		uncommitted.host_detach_triggered = true;
		CHECK(uncommitted.should_force_finish_after_banner(false, false));

		// LRAS / No Contest ALWAYS skips Results even when opt-in Room Show Results is ON.
		MatchEndResultGateState noContest{};
		noContest.mark_match_result_committed();
		noContest.on_result_outcome_observed(kEndReasonNoContest, 0u, false);
		CHECK(noContest.should_force_finish_after_banner(false, false));

		// Stalled peer (sets peer_disconnected_during_result) ALWAYS forces finish cleanly.
		MatchEndResultGateState stalled{};
		stalled.on_finalize_winner(5000, false);
		stalled.mark_match_result_committed();
		CHECK(stalled.should_host_force_detach(true, true, false, false, true, false, kMatchEndHostStallDetachMs, 1000u));
		CHECK(stalled.should_force_finish_after_banner(false, false));
	}

	void TestSuddenDeathTiebreakPolicy()
	{
		using namespace Smash4Online;

		// Competitive % Tiebreak (mode 0) keeps exact existing behavior everywhere
		CHECK(ShouldUseCompetitiveTimeoutTiebreak(true, true, false, false, 3u, false, 2u, 0u));
		CHECK(ShouldUseCompetitiveTimeoutTiebreak(true, false, true, false, 1u, false, 2u, 0u));
		CHECK(ShouldApplyCompetitiveTimeoutTiebreakNow(true, false, 0u, 0u));

		// Rooms with Classic Sudden Death (1) or Sudden Death Off (2) disable lower-% tiebreak
		CHECK(!ShouldUseCompetitiveTimeoutTiebreak(true, false, true, false, 1u, false, 2u, 1u));
		CHECK(!ShouldUseCompetitiveTimeoutTiebreak(true, false, true, false, 1u, false, 2u, 2u));
		CHECK(!ShouldApplyCompetitiveTimeoutTiebreakNow(true, false, 0u, 1u));
		CHECK(!ShouldApplyCompetitiveTimeoutTiebreakNow(true, false, 0u, 2u));

		// Competitive Firewall: outside Rooms (inRoom == false), tiebreak stays ON regardless
		CHECK(ShouldUseCompetitiveTimeoutTiebreak(true, true, false, false, 3u, false, 2u, 1u));
		CHECK(ShouldUseCompetitiveTimeoutTiebreak(true, false, false, true, 0u, false, 2u, 2u));
	}

	void TestS4skCasualAndEquipmentDeterminism()
	{
		using namespace Smash4Online;

		std::array<uint8_t, 32> manifest{};
		manifest[0] = 0xABu;
		manifest[31] = 0xCDu;
		const EffectiveHandicapPolicy noHc{ 0u, 0u };

		MatchSetup base{};
		base.stageId = 1u;
		base.stockCount = 2u;
		base.timeMinutes = 6u;
		base.players[0].active = true;
		base.players[0].fighterId = 4u;
		base.players[0].padSlot = 9;
		base.players[1].active = true;
		base.players[1].fighterId = 12u;
		base.players[1].padSlot = 10;

		const uint64_t kDefault = ComputeMatchSetupKeyPure(
			base, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc);

		// Competitive Firewall strips all casual settings outside rooms -> exact same S4SK!
		MatchSetup firewalled = base;
		firewalled.casual.show_results = true;
		smash4_online::apply_host_equipment_preset(firewalled.casual, smash4_online::HostEquipmentPresetKind::kSlhg);
		firewalled.casual.enforce_competitive_firewall(/*in_room=*/false);
		CHECK(ComputeMatchSetupKeyPure(firewalled, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) == kDefault);

		// SLAJ diverges from default
		MatchSetup slaj = base;
		smash4_online::apply_host_equipment_preset(slaj.casual, smash4_online::HostEquipmentPresetKind::kSlaj);
		const uint64_t kSlaj = ComputeMatchSetupKeyPure(slaj, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc);
		CHECK(kSlaj != kDefault);

		// HostGlobal ignores differing local player picks (both peers hash identical HostGlobal SLAJ)
		MatchSetup slajPeerDirty = slaj;
		slajPeerDirty.players[0].equipment.attack = 120;
		slajPeerDirty.players[0].equipment.bonus_ids = { 50u, 0xFFu, 0xFFu };
		CHECK(ComputeMatchSetupKeyPure(slajPeerDirty, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) == kSlaj);

		// SLHG diverges from SLAJ (Heavy Gravity + Smooth Lander only)
		MatchSetup slhg = base;
		smash4_online::apply_host_equipment_preset(slhg.casual, smash4_online::HostEquipmentPresetKind::kSlhg);
		const uint64_t kSlhg = ComputeMatchSetupKeyPure(slhg, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc);
		CHECK(kSlhg != kDefault && kSlhg != kSlaj);

		// PlayerCustom equipment: 1-stat or 1-bonus difference MUST diverge S4SK
		MatchSetup customA = base;
		customA.casual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom);
		customA.players[0].equipment.attack = 40;
		customA.players[0].equipment.bonus_ids = { smash4_online::kEquipBonusSmoothLander, 0xFFu, 0xFFu };
		MatchSetup customB = customA;
		customB.players[0].equipment.attack = 41;
		CHECK(ComputeMatchSetupKeyPure(customA, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) !=
		      ComputeMatchSetupKeyPure(customB, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc));

		// Special Smash Stamina HP difference MUST diverge S4SK
		MatchSetup stam150 = base;
		stam150.casual.special_smash.enabled = true;
		stam150.casual.special_smash.vital = static_cast<uint8_t>(smash4_online::SpecialVital::kStamina);
		stam150.casual.special_smash.stamina_hp = 150u;
		MatchSetup stam200 = stam150;
		stam200.casual.special_smash.stamina_hp = 200u;
		CHECK(ComputeMatchSetupKeyPure(stam150, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) !=
		      ComputeMatchSetupKeyPure(stam200, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc));

		// SD Penalty & Sudden Death Mode MUST diverge S4SK
		MatchSetup sd2 = base;
		sd2.casual.sd_penalty_2 = true;
		CHECK(ComputeMatchSetupKeyPure(sd2, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) != kDefault);
		MatchSetup sdOff = base;
		sdOff.casual.sudden_death_mode = static_cast<uint8_t>(smash4_online::SuddenDeathMode::kOff);
		CHECK(ComputeMatchSetupKeyPure(sdOff, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) != kDefault);
	}

	void TestScratchArenaAndAddressInvariants()
	{
		using namespace Smash4Online::Addresses;

		CHECK(kOffEquipSlotScratch + kEquipSlotScratchBytes <= kOffPopupParamScratch);
		CHECK(kOffSfxHandleScratch + 0x30u <= kOffEquipSlotScratch);
		CHECK(kOffEquipSlotScratch + kEquipSlotScratchBytes <= kScratchArenaTotalBytes);
		ScratchArenaLayout lay{ 0x01800000u };
		CHECK(lay.VaEquipSlotScratch() == 0x01800000u + kOffEquipSlotScratch);
		CHECK(kVaApplyCustomSlotEquipment == 0x03012270u);
		CHECK(kVaResultIsPerPlayerReadyMode == 0x02181D68u);
		CHECK(kVaResultCanSaveReplay == 0x02186DD8u);
		CHECK(kVaAppStateStaminaHpBase == 0x1048901Cu);
	}

	void TestLiveQaInteractionFixesA1A2A3()
	{
		using namespace Smash4Online;

		// A.1: RuleViewRuleScene sets onCss=false while inNativeRuleFlow=true and prompt=None.
		// FilterCanonicalMenuInput MUST NOT early-return before reaching the (X) Casual Rules hook.
		CHECK(ShouldRouteCanonicalInputPastCssGate(/*onCss=*/false, /*inNativeRuleFlow=*/true, CodePromptKind::None));
		CHECK(ShouldRouteCanonicalInputPastCssGate(/*onCss=*/true, /*inNativeRuleFlow=*/false, CodePromptKind::None));
		CHECK(ShouldRouteCanonicalInputPastCssGate(/*onCss=*/false, /*inNativeRuleFlow=*/false, CodePromptKind::RoomRulesModal));
		CHECK(!ShouldRouteCanonicalInputPastCssGate(/*onCss=*/false, /*inNativeRuleFlow=*/false, CodePromptKind::None));

		// A.2: Toggling Custom Fighters / SD Penalty / Score Display / Damage Gauge in RoomRulesModal
		// MUST persist across RuleViewRuleScene::exit_scene even when retail guest widget writes stale bytes.
		{
			NativeRuleModalEditTracker tracker{};
			tracker.RecordCustomFightersEdit(/*guestByteBeforeEdit=*/0u);
			tracker.RecordSdPenaltyEdit(/*guestByteBeforeEdit=*/0xFFu);
			tracker.RecordScoreDisplayEdit(/*guestByteBeforeEdit=*/0u);
			tracker.RecordDamageGaugeEdit(/*guestByteBeforeEdit=*/1u);
			// Second modal toggle preserves the original pre-modal guest baseline
			tracker.RecordCustomFightersEdit(/*guestByteBeforeEdit=*/1u);

			bool customFighters = true;
			bool sdPenalty2 = true;
			bool scoreDisplay = true;
			bool damageGauge = false;
			// Retail RuleViewRuleScene::exit_scene writes back stale pre-modal widget values (0, 0xFF, 0, 1):
			tracker.ResolveExitValues(0u, 0xFFu, 0u, 1u, customFighters, sdPenalty2, scoreDisplay, damageGauge);
			CHECK(customFighters == true);
			CHECK(sdPenalty2 == true);
			CHECK(scoreDisplay == true);
			CHECK(damageGauge == false);

			// If user ALSO subsequently changes a native widget row on RuleViewRuleScene to a different byte:
			bool customFighters2 = false;
			bool sdPenalty2_2 = false;
			bool scoreDisplay2 = false;
			bool damageGauge2 = true;
			tracker.ResolveExitValues(1u, 0xFEu, 1u, 0u, customFighters2, sdPenalty2_2, scoreDisplay2, damageGauge2);
			CHECK(customFighters2 == true);
			CHECK(sdPenalty2_2 == true);
			CHECK(scoreDisplay2 == true);
			CHECK(damageGauge2 == false);
		}

		// A.3: Room All-Fighter Loadout Picker open trigger MUST use Z/ZR (and badge hover + A),
		// with ZERO overlap with D-Pad Quick Chat, while Mii-only 1v1/Offline preserves D-Pad + badge A.
		{
			const uint32_t roomClosedNoHover = ResolveCssLoadoutClosedOpenTriggerMask(/*useAllFighterEditor=*/true, /*cursorOverBadge=*/false);
			CHECK((roomClosedNoHover & kCssMiiPickerBtnZR) == kCssMiiPickerBtnZR);
			CHECK((roomClosedNoHover & kCssMiiPickerDpadMask) == 0u);
			CHECK((roomClosedNoHover & kCssMiiPickerBtnA) == 0u);

			const uint32_t roomClosedHover = ResolveCssLoadoutClosedOpenTriggerMask(/*useAllFighterEditor=*/true, /*cursorOverBadge=*/true);
			CHECK((roomClosedHover & kCssMiiPickerBtnZR) == kCssMiiPickerBtnZR);
			CHECK((roomClosedHover & kCssMiiPickerBtnA) == kCssMiiPickerBtnA);
			CHECK((roomClosedHover & kCssMiiPickerDpadMask) == 0u);

			const uint32_t miiOnlyClosed = ResolveCssLoadoutClosedOpenTriggerMask(/*useAllFighterEditor=*/false, /*cursorOverBadge=*/false);
			CHECK((miiOnlyClosed & kCssMiiPickerDpadMask) == kCssMiiPickerDpadMask);
			CHECK((miiOnlyClosed & kCssMiiPickerBtnZR) == 0u);

			ModalInputCrossSourceDeduper deduper{};
			// Pressing D-Pad UP while closed in Room All-Fighter mode MUST NOT open picker (leaves D-Pad to QuickChat)
			CHECK(FilterCssMiiSpecialsClosedOpenTrigger(deduper, 0u, 100u, 1000000, false, kCssMiiPickerBtnUp, kCssMiiPickerBtnUp, true) == 0u);
			// Pressing Z/ZR while closed in Room All-Fighter mode MUST open picker cleanly on VPAD or GC
			CHECK(FilterCssMiiSpecialsClosedOpenTrigger(deduper, 0u, 101u, 1016667, false, kCssMiiPickerBtnZR, 0u, true) == kCssMiiPickerBtnZR);
			// Hovering badge + pressing A MUST open picker cleanly
			CHECK(FilterCssMiiSpecialsClosedOpenTrigger(deduper, 0u, 102u, 1033334, true, kCssMiiPickerBtnA, 0u, true) == kCssMiiPickerBtnA);
		}
	}
} // namespace

int main()
{
	TestViewingResultsLifecycleAndGate();
	TestSuddenDeathTiebreakPolicy();
	TestS4skCasualAndEquipmentDeterminism();
	TestScratchArenaAndAddressInvariants();
	TestLiveQaInteractionFixesA1A2A3();
	std::printf("CemuRoomCasualAndResultsTest: ALL PASS\n");
	return 0;
}
