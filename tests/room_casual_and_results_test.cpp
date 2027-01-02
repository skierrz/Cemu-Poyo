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

		// PlayerCustom equipment with Allow Stat Changes ON: 1-stat or 1-bonus difference MUST diverge S4SK
		MatchSetup customA = base;
		customA.casual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom);
		customA.casual.allow_equip_stats = true;
		customA.casual.equip_stat_cap = smash4_online::kMaxEquipStatCap;
		customA.players[0].equipment.attack = 40;
		customA.players[0].equipment.bonus_ids = { smash4_online::kEquipBonusSmoothLander, 0xFFu, 0xFFu };
		MatchSetup customB = customA;
		customB.players[0].equipment.attack = 41;
		CHECK(ComputeMatchSetupKeyPure(customA, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) !=
		      ComputeMatchSetupKeyPure(customB, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc));

		// PlayerCustom equipment with Allow Stat Changes OFF (default): tampered player stats clamp to 0/0/0 -> identical S4SK!
		MatchSetup customLockedA = base;
		customLockedA.casual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom);
		customLockedA.casual.allow_equip_stats = false;
		customLockedA.casual.equip_stat_cap = 150u;
		customLockedA.players[0].equipment.attack = 40;
		customLockedA.players[0].equipment.bonus_ids = { smash4_online::kEquipBonusSmoothLander, 0xFFu, 0xFFu };
		MatchSetup customLockedB = customLockedA;
		customLockedB.players[0].equipment.attack = 120;
		CHECK(ComputeMatchSetupKeyPure(customLockedA, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc) ==
		      ComputeMatchSetupKeyPure(customLockedB, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc));

		// SLAJ preset uses authentic retail Wii U 0 / 0 / +23 speed with allow_equip_stats == false.
		CHECK(!slaj.casual.allow_equip_stats);
		CHECK(slaj.casual.global_equipment.attack == 0 &&
		      slaj.casual.global_equipment.defense == 0 &&
		      slaj.casual.global_equipment.speed == smash4_online::kSlajRetailSpeedStat);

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
		CHECK(kVaResultInitControllers == 0x02181DCCu);
		CHECK(kSig4ResultInitControllers[0] == 0x9421FFE0u);
		CHECK(kSig4ResultInitControllers[1] == 0xBF810010u);
		CHECK(kSig4ResultInitControllers[2] == 0x7C0802A6u);
		CHECK(kSig4ResultInitControllers[3] == 0x90010024u);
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

	// Regression tests for #1324 P1 #1 (S4RC -> S4RM Guest casual rules preservation),
	// P1 #2 (S4EQ -> S4RC out-of-order equipment re-resolution & S4SK determinism),
	// and P2 (bonus cycle order uniqueness + unused preset slot naming).
	void TestS4rmCasualPreservationAndS4eqOutOfOrderReResolve()
	{
		using namespace Smash4Online;

		// P1 #1: Inbound S4RM arriving after S4RC (or on Burst 2+) MUST preserve Guest casual rules.
		{
			struct FakeGuestRulesConfig
			{
				uint8_t style = 1u;
				uint8_t stocks = 3u;
				uint8_t timeMinutes = 8u;
				uint8_t damageRatio = 10u;
				bool teamAttack = true;
				bool pauseNormal = true;
				uint8_t itemFrequency = 0u;
				bool hazards = false;
				bool scoreDisplay = true;
				bool damageGauge = true;
				bool stockControl = false;
				bool customFighters = true;
				bool handicap = false;
				uint16_t handicapMaxPercent = 0u;
				bool hasHandicapPolicyOverride = false;
				bool hasRulesetHandicapPolicy = false;
				bool hasCustomMiiSizeOverride = false;
				bool customMiiSize = false;
				std::array<uint32_t, 3> itemSwitchMask{ 0u, 0u, 0u };
				smash4_online::RoomCasualRules casual{};
			};

			smash4_online::RoomCasualRules rxCasual{};
			rxCasual.show_results = true;
			rxCasual.sd_penalty_2 = true;
			rxCasual.sudden_death_mode = 1u;
			rxCasual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal);
			rxCasual.allow_equip_stats = true;
			rxCasual.equip_stat_cap = 150u;
			rxCasual.global_equipment.attack = 40;
			rxCasual.global_equipment.defense = -10;
			rxCasual.global_equipment.speed = 25;
			rxCasual.global_equipment.bonus_ids = { 28u, 12u, smash4_online::kEquipBonusNone };
			rxCasual.special_smash.enabled = true;
			rxCasual.special_smash.vital = 2u;
			rxCasual.special_smash.stamina_hp = 180u;
			rxCasual.special_smash.weight = 1u;
			rxCasual.special_smash.speed = 2u;

			// Step 1: S4RC populates CoreBackend RoomRulesSnapshot + g_roomRules.casual.
			BrawlOnlineCore::RoomRulesSnapshot curSnapshot{};
			curSnapshot.valid = true;
			ApplyRoomCasualRulesToSnapshot(rxCasual, curSnapshot);

			FakeGuestRulesConfig syncedGuestRules{};
			syncedGuestRules.stocks = 4u;
			syncedGuestRules.timeMinutes = 7u;
			syncedGuestRules.casual = rxCasual;

			// Step 2: S4RM arrives afterward (reordered or Burst 2+) and merges legacy fields.
			const BrawlOnlineCore::RoomRulesSnapshot afterS4rm =
				MergeS4rmLegacyRulesIntoSnapshot(curSnapshot, syncedGuestRules);
			CHECK(afterS4rm.valid);
			CHECK(afterS4rm.stocks == 4u);
			CHECK(afterS4rm.timeMinutes == 7u);
			CHECK(afterS4rm.showResults == true);
			CHECK(afterS4rm.sdPenalty2 == true);
			CHECK(afterS4rm.suddenDeathMode == 1u);
			CHECK(afterS4rm.equipmentMode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal));
			CHECK(afterS4rm.allowEquipStats == true);
			CHECK(afterS4rm.equipStatCap == 150u);
			CHECK(afterS4rm.globalEquipAttack == 40);
			CHECK(afterS4rm.globalEquipDefense == -10);
			CHECK(afterS4rm.globalEquipSpeed == 25);
			CHECK(afterS4rm.globalEquipBonuses[0] == 28u && afterS4rm.globalEquipBonuses[1] == 12u);
			CHECK(afterS4rm.specialSmashEnabled == true);
			CHECK(afterS4rm.specialVital == 2u);
			CHECK(afterS4rm.specialStaminaHp == 180u);
			CHECK(afterS4rm.specialWeight == 1u);
			CHECK(afterS4rm.specialSpeed == 2u);
		}

		// P1 #2: Out-of-order S4EQ -> S4RC re-resolves both Host's cached S4EQ and Guest's local CSS loadout,
		// yielding bit-identical S4SK between Host and Guest.
		{
			std::array<uint8_t, 32> manifest{};
			manifest[0] = 0x42u;
			const EffectiveHandicapPolicy noHc{ 0u, 0u };
			auto isNeutralEq = [](const smash4_online::EquipmentLoadout& e) noexcept {
				return e.attack == 0 && e.defense == 0 && e.speed == 0 && !e.has_any_bonus();
			};

			smash4_online::RoomCasualRules hostCasual{};
			hostCasual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom);
			hostCasual.allow_equip_stats = true;
			hostCasual.equip_stat_cap = 120u;
			hostCasual.show_results = true;

			smash4_online::EquipmentLoadout hostEq{};
			hostEq.attack = 150; // clamped to 120 by equip_stat_cap
			hostEq.defense = 20;
			hostEq.speed = 60;
			hostEq.bonus_ids = { 28u, 6u, smash4_online::kEquipBonusNone };

			smash4_online::EquipmentLoadout guestCssEq{};
			guestCssEq.attack = 35;
			guestCssEq.defense = 45;
			guestCssEq.speed = -15;
			guestCssEq.bonus_ids = { 12u, smash4_online::kEquipBonusNone, smash4_online::kEquipBonusNone };

			// Build Host authoritative setup (Host already has S4RC and receives Guest's S4EQ).
			MatchSetup hostSetup{};
			hostSetup.stageId = 32u;
			hostSetup.stockCount = 2u;
			hostSetup.timeMinutes = 6u;
			hostSetup.casual = hostCasual;
			hostSetup.players[0].active = true;
			hostSetup.players[0].fighterId = 4u;
			hostSetup.players[0].padSlot = 9;
			hostSetup.players[0].equipment = hostCasual.resolve_slot_equipment(true, hostEq);
			hostSetup.players[1].active = true;
			hostSetup.players[1].fighterId = 7u;
			hostSetup.players[1].padSlot = 10;
			hostSetup.players[1].equipment = hostCasual.resolve_slot_equipment(true, guestCssEq);

			// Build Guest setup starting with STALE equipment_mode == 0 (Off).
			MatchSetup guestSetup{};
			guestSetup.stageId = 32u;
			guestSetup.stockCount = 2u;
			guestSetup.timeMinutes = 6u;
			guestSetup.casual = {}; // stale pre-S4RC: equipment_mode == 0
			guestSetup.players[0].active = true;
			guestSetup.players[0].fighterId = 4u;
			guestSetup.players[0].padSlot = 9;
			guestSetup.players[1].active = true;
			guestSetup.players[1].fighterId = 7u;
			guestSetup.players[1].padSlot = 10;

			// Step 1 (Out-of-order): Host's S4EQ arrives on Guest BEFORE Host's S4RC.
			smash4_online::S4eqLoadoutPacket hostEqPkt{};
			hostEqPkt.slot = 0u;
			hostEqPkt.equipment = hostCasual.resolve_slot_equipment(true, hostEq);
			std::array<smash4_online::S4eqLoadoutPacket, 8> rawEquipPkts{};
			std::array<bool, 8> hasRawEquipPkt{};
			rawEquipPkts[0] = hostEqPkt;
			hasRawEquipPkt[0] = true;
			ApplyRawS4eqPacketToSlot(guestSetup, hostEqPkt);
			// Before S4RC arrives, Guest's slot 0 is neutral (mode 0).
			CHECK(isNeutralEq(guestSetup.players[0].equipment));

			// Step 2: Host's S4RC arrives -> Guest re-resolves cached rawEquipPkts[0] AND its own localCssEquip.
			ApplyS4rcCasualRulesAndReResolveEquipment(
				guestSetup, /*localSlot=*/1u, hostCasual, rawEquipPkts, hasRawEquipPkt,
				/*hasLocalCssLoadout=*/true, guestCssEq);

			CHECK(guestSetup.players[0].equipment.attack == 120);
			CHECK(guestSetup.players[0].equipment.bonus_ids[0] == 6u &&
			      guestSetup.players[0].equipment.bonus_ids[1] == 28u);
			CHECK(guestSetup.players[1].equipment.attack == 35);
			CHECK(guestSetup.players[1].equipment.defense == 45);
			CHECK(guestSetup.players[1].equipment.bonus_ids[0] == 12u);

			const uint64_t hostKey = ComputeMatchSetupKeyPure(
				hostSetup, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc);
			const uint64_t guestKey = ComputeMatchSetupKeyPure(
				guestSetup, 0x03u, manifest, 1u, 10u, 0u, false, true, false, noHc);
			CHECK(hostKey == guestKey);

			// Step 3: S4RC switching to kHostGlobal overrides both slots cleanly; switching to kOff zeroes both.
			smash4_online::RoomCasualRules globalCasual{};
			globalCasual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal);
			globalCasual.global_equipment.bonus_ids = { 28u, smash4_online::kEquipBonusNone, smash4_online::kEquipBonusNone };
			ApplyS4rcCasualRulesAndReResolveEquipment(
				guestSetup, 1u, globalCasual, rawEquipPkts, hasRawEquipPkt, true, guestCssEq);
			CHECK(guestSetup.players[0].equipment.attack == 0 && guestSetup.players[0].equipment.bonus_ids[0] == 28u);
			CHECK(guestSetup.players[1].equipment.attack == 0 && guestSetup.players[1].equipment.bonus_ids[0] == 28u);

			smash4_online::RoomCasualRules offCasual{};
			ApplyS4rcCasualRulesAndReResolveEquipment(
				guestSetup, 1u, offCasual, rawEquipPkts, hasRawEquipPkt, true, guestCssEq);
			CHECK(isNeutralEq(guestSetup.players[0].equipment));
			CHECK(isNeutralEq(guestSetup.players[1].equipment));
		}

		// P2: PickNextUnusedLoadoutPresetName picks lowest unused "Set N" (deleting Set 1 never overwrites Set 2).
		{
			std::vector<smash4_online::FighterSavedLoadoutPreset> presets{};
			CHECK(PickNextUnusedLoadoutPresetName(presets) == "Set 1");
			smash4_online::FighterSavedLoadoutPreset p2{};
			p2.name = "Set 2";
			presets.push_back(p2);
			CHECK(PickNextUnusedLoadoutPresetName(presets) == "Set 1");
			smash4_online::FighterSavedLoadoutPreset p1{};
			p1.name = "Set 1";
			presets.push_back(p1);
			CHECK(PickNextUnusedLoadoutPresetName(presets) == "Set 3");
		}

		// P2: curated_equipment_bonus_order() has exactly one kEquipBonusNone at index 0.
		{
			const auto& order = smash4_online::curated_equipment_bonus_order();
			CHECK(!order.empty());
			CHECK(order[0] == smash4_online::kEquipBonusNone);
			for (size_t i = 1u; i < order.size(); ++i)
				CHECK(order[i] != smash4_online::kEquipBonusNone);
		}
	}

	void TestRoomPremadeCustomSpecialsLoadoutLatchAndPresetsViewport()
	{
		using namespace Smash4Online;

		// Root Cause A: Match setup MUST preserve live non-Mii guest premade custom specials {1,2,1,0}
		// whenever the 4Glory Loadout Editor was untouched (specials_authoritative == false).
		{
			const std::array<uint8_t, 4> livePremade{ 1u, 2u, 1u, 0u };
			const std::array<uint8_t, 4> untouchedDefault{ 0u, 0u, 0u, 0u };
			const auto preserved = ResolveRoomLocalNonMiiCustomSpecials(
				/*customSpecialsEnabled=*/true, /*fighterId=*/4u, livePremade,
				/*hasLoadout=*/true, /*loadoutSpecialsAuthoritative=*/false, untouchedDefault);
			CHECK(preserved == livePremade);

			// Also works for modded DLC fighters (e.g. Bayonetta fid=57).
			const auto preservedDlc = ResolveRoomLocalNonMiiCustomSpecials(
				true, 57u, livePremade, true, false, untouchedDefault);
			CHECK(preservedDlc == livePremade);

			// When user actively edited specials in Loadout Editor (specials_authoritative == true),
			// editor specials (including explicit 1111 reset) DO take precedence cleanly.
			const std::array<uint8_t, 4> editedSp{ 2u, 0u, 2u, 1u };
			CHECK(ResolveRoomLocalNonMiiCustomSpecials(true, 4u, livePremade, true, true, editedSp) == editedSp);
			CHECK(ResolveRoomLocalNonMiiCustomSpecials(true, 4u, livePremade, true, true, untouchedDefault) == untouchedDefault);

			// Mii fighters stay on the dedicated Mii path (never overwritten here).
			CHECK(ResolveRoomLocalNonMiiCustomSpecials(true, 1u, livePremade, true, true, editedSp) == livePremade);
		}

		// Root Cause B: IsModdedSmash4Game detects 4xM / non-vanilla slugs & mod names cleanly.
		{
			CHECK(!IsModdedSmash4Game("", ""));
			CHECK(!IsModdedSmash4Game("vanilla", ""));
			CHECK(!IsModdedSmash4Game("smash4", "default"));
			CHECK(IsModdedSmash4Game("4xm", ""));
			CHECK(IsModdedSmash4Game("vanilla", "4xM 1.8.2"));
			CHECK(IsModdedSmash4Game("custom-mod", "custom-mod"));
		}

		// Root Cause C.1: TryLoadFighterLoadoutsOnce MUST NOT latch loadedFlag=true when onlineDir is empty;
		// retrying once onlineDir is populated loads persisted fighter_loadouts.json cleanly.
		{
			std::error_code ec;
			const auto tmpDir = std::filesystem::temp_directory_path(ec) / "cemu_room_loadout_retry_685_test";
			std::filesystem::remove_all(tmpDir, ec);
			smash4_online::FighterLoadoutsStore saved{};
			smash4_online::FighterSavedLoadoutPreset p{};
			p.name = "Set 1";
			p.specials = { 2u, 1u, 0u, 2u };
			p.equipment.attack = 40;
			CHECK(smash4_online::upsert_fighter_saved_preset(saved, 57u, p));
			smash4_online::remember_fighter_last_loadout(saved, 57u, p.specials, p.equipment, p.name);
			CHECK(smash4_online::save_fighter_loadouts_file(tmpDir, saved));

			bool loadedFlag = false;
			smash4_online::FighterLoadoutsStore runtimeStore{};
			// Early boot call with empty onlineDir MUST return false and leave loadedFlag == false.
			CHECK(!TryLoadFighterLoadoutsOnce(loadedFlag, "", runtimeStore));
			CHECK(!loadedFlag);
			CHECK(runtimeStore.fighters.empty());

			// Subsequent call after onlineDir is populated MUST succeed and load the saved DLC preset.
			CHECK(TryLoadFighterLoadoutsOnce(loadedFlag, tmpDir.string(), runtimeStore));
			CHECK(loadedFlag);
			const auto* entry = smash4_online::find_fighter_loadouts_entry(runtimeStore, 57u);
			CHECK(entry != nullptr);
			CHECK((entry->last_specials == std::array<uint8_t, 4>{ 2u, 1u, 0u, 2u }));
			CHECK(entry->presets.size() == 1u);
			std::filesystem::remove_all(tmpDir, ec);
		}

		// Root Cause C.2: Presets viewport exposes ALL up-to-8 presets (rows 2..9) cleanly without truncation.
		{
			// 8 presets -> totalRows == 10 (Save, Reset, Set 1..Set 8).
			const auto vpTop = ComputeLoadoutPresetsViewport(8u, 0u, 0u, 6u);
			CHECK(vpTop.totalRows == 10u);
			CHECK(vpTop.startRow == 0u);
			CHECK(vpTop.visibleRows == 6u);
			CHECK(!vpTop.hasMoreAbove);
			CHECK(vpTop.hasMoreBelow);

			// Navigating focus down through rows 6..9 scrolls viewport smoothly so Set 5..Set 8 are visible!
			size_t scroll = vpTop.startRow;
			for (size_t row = 0u; row < 10u; ++row)
			{
				const auto vp = ComputeLoadoutPresetsViewport(8u, row, scroll, 6u);
				CHECK(row >= vp.startRow && row < vp.startRow + vp.visibleRows);
				scroll = vp.startRow;
			}
			const auto vpEnd = ComputeLoadoutPresetsViewport(8u, 9u, scroll, 6u);
			CHECK(vpEnd.startRow == 4u);
			CHECK(vpEnd.startRow + vpEnd.visibleRows == 10u);
			CHECK(vpEnd.hasMoreAbove);
			CHECK(!vpEnd.hasMoreBelow);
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
	TestS4rmCasualPreservationAndS4eqOutOfOrderReResolve();
	TestRoomPremadeCustomSpecialsLoadoutLatchAndPresetsViewport();
	std::printf("CemuRoomCasualAndResultsTest: ALL PASS\n");
	return 0;
}
