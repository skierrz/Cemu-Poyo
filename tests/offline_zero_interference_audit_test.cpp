// Dedicated Offline 0%-Interference Mod-Agnostic Audit Suite (`Vanilla`, `4xM 1.8.2`, `4xM Dev`)
// + Training Mode & Pre-Existing Non-Factory `system_data.bin` `[0x1074..0x1097]` Verification.
//
// Proves zero unintended online-plugin bleed across offline Local Smash (1P-8P), Training Mode,
// Classic, All-Star, Smash Tour, Events, Stadium, Orders, Vault, and Options while confirming
// all intentional global/offline behaviors stay 100% intact.

#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/host.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/wave1_policy.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

#define CHECK(cond, msg)                                                                        \
	do                                                                                          \
	{                                                                                           \
		if (!(cond))                                                                            \
		{                                                                                       \
			std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, (msg), #cond);  \
			++g_failures;                                                                       \
		}                                                                                       \
	} while (0)

	namespace Hygiene = ForGloryOnline::Hygiene;
	namespace S4 = Smash4Online;

	std::array<uint8_t, 32> ParseHex32(std::string_view hex)
	{
		std::array<uint8_t, 32> out{};
		auto nib = [](char c) -> uint8_t {
			if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
			if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + (c - 'a'));
			if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + (c - 'A'));
			return 0u;
		};
		for (size_t i = 0u; i < 32u && (i * 2u + 1u) < hex.size(); ++i)
			out[i] = static_cast<uint8_t>((nib(hex[i * 2u]) << 4u) | nib(hex[i * 2u + 1u]));
		return out;
	}

	void WriteBe32Vec(std::vector<uint8_t>& buf, size_t off, uint32_t v)
	{
		buf[off + 0u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
		buf[off + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
		buf[off + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
		buf[off + 3u] = static_cast<uint8_t>(v & 0xFFu);
	}

	// Suite 1: Exhaustive Offline Scene Boundary Matrix (Verified USA v304 cross_f.rpx Scenes)
	void TestSuite1_OfflineSceneBoundaryMatrix()
	{
		Hygiene::OnlineSessionBoundary boundary;

		// Verified USA v304 cross_f.rpx Training Mode scenes MUST be recognized by
		// IsTrainingModeScene AND clear IsOnlineMode().
		// (Real Training sequence is SingleTrainingSeqCtrlScene -> CharacterSelectTrainingScene
		//  -> StageSelectScene -> MeleeScene with GlobalModeId == 0x0B.)
		const std::array<const char*, 2> kTrainingScenes = {
			"SingleTrainingSeqCtrlScene",
			"CharacterSelectTrainingScene",
		};
		for (const char* sc : kTrainingScenes)
		{
			CHECK(Hygiene::IsTrainingModeScene(sc), "Training scene recognized by IsTrainingModeScene");
			boundary.SetOnlineMode(true);
			CHECK(boundary.OnSceneEntered(sc, false, false, false), "Training scene clears OnlineSessionBoundary");
			CHECK(!boundary.IsOnlineMode(), "IsOnlineMode() is false in Training Mode");
		}
		CHECK(!Hygiene::IsTrainingModeScene("StageSelectScene"), "Shared StageSelectScene is gated by GlobalModeId, not IsTrainingModeScene");
		CHECK(!Hygiene::IsTrainingModeScene("MeleeScene"), "Local VS MeleeScene is not Training Mode");
		CHECK(!Hygiene::IsTrainingModeScene("PracticeScene"), "Online waiting-room PracticeScene is not offline Training Mode");

		// Verified USA v304 cross_f.rpx offline Solo/Group/Smash Tour/Classic/All-Star/Events/
		// Stadium/Orders/Vault/Mii/Options/Challenges scenes MUST clear IsOnlineMode().
		const std::array<const char*, 43> kOfflineScenes = {
			"MenuSequenceScene",
			"TitleSequenceScene",
			"TitleViewTitleScene",
			"ModeMenuScene",
			"CharacterSelectMeleeScene",
			"CharacterSelectMelee8Scene",
			"CharacterSelect8PlayerScene",
			"CharacterSelectSpecialScene",
			"SingleSimpleSeqCtrlScene",
			"CharacterSelectSimpleScene",
			"CharacterSelectSimpleMultiScene",
			"SingleAllstarSeqCtrlScene",
			"CharacterSelectAllstarScene",
			"CharacterSelectAllstarMultiScene",
			"SingleEventSeqCtrlScene",
			"CharacterSelectEventScene",
			"CharacterSelectEventMultiScene",
			"WorldSmashSequenceScene",
			"WorldSmashViewSelectMiiScene",
			"WorldSmashViewSelectMapScene",
			"WorldSmashScene",
			"SingleKumiteSeqCtrlScene",
			"CharacterSelectKumiteScene",
			"CharacterSelectKumiteMultiScene",
			"BombSeqScene",
			"CharacterSelectBombScene",
			"CharacterSelectBombMultiScene",
			"HomerunSeqScene",
			"CharacterSelectHomerunContestScene",
			"CharacterSelectHomerunContestMultiVsScene",
			"CharacterSelectHomerunContestMultiCombiScene",
			"SingleOrderMasterSeqCtrlScene",
			"SingleOrderCrazySeqCtrlScene",
			"CharacterSelectOrderMasterScene",
			"CharacterSelectOrderCrazyScene",
			"ColSequenceScene",
			"ColFigShopSequenceScene",
			"ColRecordVsSequenceScene",
			"ColReplaySequenceScene",
			"RushSeqScene",
			"StageMakeSequenceScene",
			"CustomizeSequenceScene",
			"NfpSequenceScene",
		};
		for (const char* sc : kOfflineScenes)
		{
			boundary.SetOnlineMode(true);
			CHECK(boundary.OnSceneEntered(sc, false, false, false), "Offline scene triggers boundary exit");
			CHECK(!boundary.IsOnlineMode(), "Offline scene clears IsOnlineMode()");
		}

		const std::array<const char*, 6> kMoreOfflineScenes = {
			"CharaMakeSequenceScene",
			"OptionSequenceScene",
			"MenuCleargetterSequenceScene",
			"CommonClearGetterScene",
			"MeleeViewClearGetterScene",
			"RuleSequenceScene",
		};
		for (const char* sc : kMoreOfflineScenes)
		{
			boundary.SetOnlineMode(true);
			CHECK(boundary.OnSceneEntered(sc, false, false, false), "Offline utility/challenge scene triggers boundary exit");
			CHECK(!boundary.IsOnlineMode(), "Offline utility/challenge scene clears IsOnlineMode()");
		}

		// Offline MeleeLocalSequenceScene (onlineCssSession=false) clears online mode.
		boundary.SetOnlineMode(true);
		CHECK(boundary.OnSceneEntered("MeleeLocalSequenceScene", false, false, false),
			"Offline MeleeLocalSequenceScene clears OnlineSessionBoundary");
		CHECK(!boundary.IsOnlineMode(), "Offline MeleeLocalSequenceScene sets IsOnlineMode()=false");

		// In-Room native Rules preserves IsOnlineMode()=true; offline Rules clears it.
		boundary.SetOnlineMode(true);
		CHECK(!boundary.OnSceneEntered("RuleViewStageSwitchScene", /*inOnlineRoom=*/true, true, false),
			"In-room Stage Switch stays online");
		CHECK(boundary.IsOnlineMode(), "In-room Stage Switch keeps IsOnlineMode()=true");
		CHECK(boundary.OnSceneEntered("RuleViewStageSwitchScene", /*inOnlineRoom=*/false, false, false),
			"Offline Stage Switch clears online mode");
		CHECK(!boundary.IsOnlineMode(), "Offline Stage Switch sets IsOnlineMode()=false");
	}

	// Suite 2: CSS, Same-Skin Ditto Shading & MSBT Zero-Bleed Offline
	void TestSuite2_CssDittoAndMsbtZeroBleedOffline()
	{
		// Duplicate costume bypass MUST stay OFF in offline CSS.
		CHECK(!S4::ShouldAllowDuplicateCssCostume(/*onlineCssSession=*/false),
			"Offline CSS preserves retail duplicate-costume prevention");
		CHECK(S4::ShouldAllowDuplicateCssCostume(/*onlineCssSession=*/true),
			"Online CSS allows duplicate costumes");

		// Same-skin ditto shading MUST NEVER fire in offline matches.
		std::array<S4::SameSkinSlotInput, 8> ditto{};
		ditto[0] = { true, 4u, 0u, false };
		ditto[1] = { true, 4u, 0u, false };
		ditto[2] = { true, 4u, 0u, false };
		ditto[3] = { true, 4u, 0u, false };
		const auto offlineSubColors = S4::ComputeSameSkinSubColors(ditto, 8u, /*onlineMatchEnabled=*/false);
		for (uint8_t sc : offlineSubColors)
			CHECK(sc == 0u, "Offline ditto sub_color must remain 0");

		const auto onlineSubColors = S4::ComputeSameSkinSubColors(ditto, 8u, /*onlineMatchEnabled=*/true);
		CHECK(onlineSubColors[0] == 0u && onlineSubColors[1] > 0u,
			"Online ditto sub_color brightening works when onlineMatchEnabled=true");

		// Coin entry snap MUST NOT fire in offline CSS.
		CHECK(!S4::ShouldSnapHeldCoinToHandOnCssEntry(
			/*onOnlineCss=*/false, /*entrySnapPending=*/true, true, true, 0.0f, 0.0f, 320.0f, 240.0f),
			"Offline CSS coin never snapped by online coin-snap hook");

		// Live online CSS update loop MUST stay disabled during match/practice/stage-strike/scene transitions.
		CHECK(!S4::CanRunLiveOnlineCssUpdate(
			S4::State::InMatchRollback, false, false, false, false, false, false),
			"Online CSS update loop blocked during InMatchRollback");
		CHECK(!S4::CanRunLiveOnlineCssUpdate(
			S4::State::LocalCssIdle, false, false, false, true, false, false),
			"Online CSS update loop blocked during PracticeQueue");

		// Room cursor activation helper strictly scopes to localSlot when inRoom=true.
		CHECK(S4::CanActivateRoomCssCursor(/*inRoom=*/true, /*localSlot=*/2, /*sittingOut=*/false, 2u),
			"Room CSS allows local slot cursor activation");
		CHECK(!S4::CanActivateRoomCssCursor(/*inRoom=*/true, /*localSlot=*/2, /*sittingOut=*/false, 0u),
			"Room CSS rejects non-local slot cursor activation");

		// MSBT overrides MUST NOT bleed into offline menus, CSS, SSS, or Yes/No popups.
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, false, false, false, "MmelChara_9"),
			"Offline CSS blocks online MSBT overrides");
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, true, false, false, "MmenPopup_button_1"),
			"Offline Yes/No popup never gets online button_1 override");
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, true, false, false, "MmenPopup_button_2"),
			"Offline Yes/No popup never gets online button_2 override");
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, false, false, false, "MmelStage_55"),
			"Offline SSS never gets online stage header override");
	}

	// Suite 3: Rumble Isolation, Multi-Port Input Routing & Offline Input Delay Zero-Bleed
	void TestSuite3_RumbleInputRoutingAndOfflineDelayZeroBleed()
	{
		// Regression for Bug #2: Slot 0's rumble-OFF tag MUST NOT globally mute P2..P8 rumble
		// in Offline Local Smash or Training Mode!
		const uint32_t gcRumbleOffMask = 0x00001000u; // GC bit 0x8000 cleared, Pro bit set
		const uint32_t proRumbleOffMask = 0x00008000u; // Pro bit 0x1000 cleared, GC bit set

		CHECK(!S4::ShouldApplyLocalTagHostRumbleMute(
			/*onlineMode=*/false, /*inOnlineStageStrike=*/false, S4::State::LocalCssIdle,
			/*inPracticeQueue=*/false, /*hasActiveTag=*/true, gcRumbleOffMask, S4::LocalPadSource::GameCube),
			"Offline Local Smash / Training GC rumble never globally muted by Slot 0 tag");
		CHECK(!S4::ShouldApplyLocalTagHostRumbleMute(
			/*onlineMode=*/false, /*inOnlineStageStrike=*/false, S4::State::Booting,
			/*inPracticeQueue=*/false, /*hasActiveTag=*/true, proRumbleOffMask, S4::LocalPadSource::Kpad),
			"Offline Local Smash / Training Pro/WPAD rumble never globally muted by Slot 0 tag");

		// Online sessions STILL enforce the local player's tag rumble-off preference.
		CHECK(S4::ShouldApplyLocalTagHostRumbleMute(
			/*onlineMode=*/true, false, S4::State::InMatchRollback, false,
			true, gcRumbleOffMask, S4::LocalPadSource::GameCube),
			"Online rollback match honors local tag GC rumble-off");
		CHECK(S4::ShouldApplyLocalTagHostRumbleMute(
			/*onlineMode=*/false, false, S4::State::LocalCssIdle, /*inPracticeQueue=*/true,
			true, proRumbleOffMask, S4::LocalPadSource::Kpad),
			"Online Practice Queue honors local tag Pro rumble-off");
		CHECK(S4::ShouldApplyLocalTagHostRumbleMute(
			/*onlineMode=*/false, false, S4::State::RankedCharPick, false,
			true, gcRumbleOffMask, S4::LocalPadSource::GameCube),
			"Ranked blind character pick honors local tag GC rumble-off");

		// Offline Local Smash 2P-8P: secondary VPAD/KPAD channels and GC ports MUST NEVER be neutralized.
		CHECK(!S4::ShouldFilterGcAdapterBlockSecondaryPorts(
			/*onlineCssSession=*/false, /*hasCodePrompt=*/false, /*inStageStrike=*/false),
			"Offline Local Smash never blocks secondary GC adapter ports 2..8");
		CHECK(!S4::ShouldNeutralizeInactiveGcPort(/*blockOthers=*/false, /*inPracticeQueue=*/false),
			"Offline inactive GC ports pass straight through");

		S4::LocalOnlinePadBinding binding{};
		binding.source = S4::LocalPadSource::GameCube;
		binding.gcPort = 0u;
		binding.explicitlyChosen = true;
		for (int ch = 0; ch < 7; ++ch)
		{
			const auto route = S4::EvaluatePadChannelOnlineRoute(
				S4::LocalPadSource::Kpad, ch, binding,
				/*onlineCssSession=*/false, /*inStageStrike=*/false, /*inPracticeQueue=*/false,
				S4::CodePromptKind::None, /*isLaunchingMatch=*/false,
				/*hasActiveInputNow=*/true, /*canSwitch=*/false);
			CHECK(route != S4::PadChannelOnlineRoute::NeutralizeSecondary,
				"Offline KPAD channels 0..6 are never neutralized");
		}

		// Offline input delay: 0f by default when not requested, ONLY active in offline match/Training
		// gameplay scenes (never menus/CSS/SSS), and always suppressed during online play.
		CHECK(ForGloryOnline::IsOfflineMatchGameplayScene("MeleeScene"),
			"Offline MeleeScene allows user-requested offline delay");
		CHECK(ForGloryOnline::IsOfflineMatchGameplayScene("TrainingScene"),
			"Offline TrainingScene allows user-requested offline delay");
		CHECK(ForGloryOnline::IsOfflineMatchGameplayScene("MeleeTrainingScene"),
			"Offline MeleeTrainingScene allows user-requested offline delay");
		CHECK(!ForGloryOnline::IsOfflineMatchGameplayScene("SingleTrainingSeqCtrlScene"),
			"Training sequence/menu shell does not apply offline gameplay delay");
		CHECK(!ForGloryOnline::IsOfflineMatchGameplayScene("CharacterSelectTrainingScene"),
			"Training CSS does not apply offline gameplay delay");
		CHECK(!ForGloryOnline::IsOfflineMatchGameplayScene("CharacterSelectNormalScene"),
			"Local CSS does not apply offline gameplay delay");
		CHECK(!ForGloryOnline::IsOfflineMatchGameplayScene("StageSelectScene"),
			"Local SSS does not apply offline gameplay delay");
		CHECK(!ForGloryOnline::IsOfflineMatchGameplayScene("MenuButtonSequenceScene"),
			"Main Menu does not apply offline gameplay delay");

		ForGloryOnline::OfflineDelayRuntimeState gate{};
		gate.inOfflineMatch = true;
		CHECK(gate.AllowsOfflineDelay(), "Offline gameplay gate allows delay when requested");
		gate.inOnlineSession = true;
		CHECK(!gate.AllowsOfflineDelay(), "Online session suppresses offline delay");
		gate.inOnlineSession = false;
		gate.replayPlayback = true;
		CHECK(!gate.AllowsOfflineDelay(), "Replay playback suppresses offline delay");
	}

	// Suite 4: Stage Select, Training Mode Random Stage & Mod-Agnostic Linked Stages
	void TestSuite4_StageSelectTrainingAndModAgnosticLinkedStages()
	{
		// Offline Local VS Random Stage Switch runs for Local 4P (0x01), Special (0x31), and 8P (0x32).
		CHECK(Hygiene::IsOfflineLocalVsGlobalMode(Hygiene::kGlobalModeLocal4pSmash), "0x01 is Local 4P Smash");
		CHECK(Hygiene::IsOfflineLocalVsGlobalMode(Hygiene::kGlobalModeSpecialSmash), "0x31 is Special Smash");
		CHECK(Hygiene::IsOfflineLocalVsGlobalMode(Hygiene::kGlobalMode8pSmash), "0x32 is 8-Player Smash");
		CHECK(!Hygiene::IsOfflineLocalVsGlobalMode(Hygiene::kGlobalModeTraining), "0x0B Training is NOT Local VS");
		CHECK(!Hygiene::IsOfflineLocalVsGlobalMode(0x00u), "0x00 is NOT Local VS");

		for (uint32_t vsMode : { Hygiene::kGlobalModeLocal4pSmash, Hygiene::kGlobalModeSpecialSmash, Hygiene::kGlobalMode8pSmash })
		{
			CHECK(!S4::ShouldBypassOfflineRandomStageHook(
				false, false, false, false, false, false, false, false, false,
				Hygiene::IsTrainingModeScene("StageSelectScene"), vsMode),
				"Offline Local VS Random Stage Switch runs normally on shared StageSelectScene");
		}

		// Real retail USA v304 Training Mode sequence:
		// SingleTrainingSeqCtrlScene -> CharacterSelectTrainingScene -> StageSelectScene (g_currentScene = "StageSelectScene")
		// with GlobalModeId (0x104882A8) == 11u (0x0B). HookStageRandomPickStage MUST bypass!
		CHECK(S4::ShouldBypassOfflineRandomStageHook(
			false, false, false, false, false, false, false, false, false,
			Hygiene::IsTrainingModeScene("StageSelectScene"), Hygiene::kGlobalModeTraining),
			"Training Mode on shared StageSelectScene (GlobalModeId=11) bypasses offline Random Stage Switch hook");
		CHECK(S4::ShouldBypassOfflineRandomStageHook(
			false, false, false, false, false, false, false, false, false,
			Hygiene::IsTrainingModeScene("CharacterSelectTrainingScene"), Hygiene::kGlobalModeLocal4pSmash),
			"Training CSS scene also bypasses offline Random Stage Switch hook");
		CHECK(S4::ShouldBypassOfflineRandomStageHook(
			false, false, false, false, false, false, false, false, false,
			false, /*non-VS mode e.g. Classic/Solo=*/0x02u),
			"Non-Local-VS global modes bypass offline Local VS Random Stage Switch hook");

		// Online / Replay / Spectate all bypass offline Random Stage Switch hook.
		CHECK(S4::ShouldBypassOfflineRandomStageHook(true, false, false, false, false, false, false, false, false, false, Hygiene::kGlobalModeLocal4pSmash),
			"Online stage strike bypasses offline random hook");
		CHECK(S4::ShouldBypassOfflineRandomStageHook(false, true, false, false, false, false, false, false, false, false, Hygiene::kGlobalModeLocal4pSmash),
			"Online mode bypasses offline random hook");
		CHECK(S4::ShouldBypassOfflineRandomStageHook(false, false, true, false, false, false, false, false, false, false, Hygiene::kGlobalModeLocal4pSmash),
			"CLI replay bypasses offline random hook");
		CHECK(S4::ShouldBypassOfflineRandomStageHook(false, false, false, false, true, false, false, false, false, false, Hygiene::kGlobalModeLocal4pSmash),
			"Spectate bypasses offline random hook");

		// Regression for Bug #4: Vanilla linked-stage fallback applies ONLY to Vanilla,
		// NEVER to unlisted mods / 4xM Dev without a ruleset overlay!
		CHECK(Hygiene::ShouldUseVanillaFallbackLinkedStages(/*modOverlayActive=*/false, /*nonVanillaManifest=*/false),
			"Vanilla uses Vanilla linked-stage families");
		CHECK(!Hygiene::ShouldUseVanillaFallbackLinkedStages(/*modOverlayActive=*/false, /*nonVanillaManifest=*/true),
			"4xM Dev / unlisted custom mod NEVER inherits Vanilla BF/DL64 or FD/Wily/Palutena/Suzaku stage links");
		CHECK(!Hygiene::ShouldUseVanillaFallbackLinkedStages(/*modOverlayActive=*/true, /*nonVanillaManifest=*/true),
			"Active mod ruleset (4xM 1.8.2 / custom 4glory-ruleset.json) uses its own ruleset, not Vanilla fallback");
	}

	// Suite 5: Mod-Agnostic Trigger-Fix Matrix (Vanilla vs 4xM 1.8.2 vs 4xM Dev)
	void TestSuite5_TriggerFixModAgnosticMatrix()
	{
		// 1. Vanilla: hard-locked OFF regardless of user toggle.
		{
			const auto pol = Hygiene::ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/true, /*policyEnabled=*/true, /*threshold=*/43u,
				/*guestPatchDetected=*/false, /*stockEmulationRequested=*/false, false);
			CHECK(pol.mode == Hygiene::GcTriggerFixRuntimeMode::Off && !pol.effectiveHostPrewireFix,
				"Vanilla hard-locks GC trigger fix OFF");
		}
		// 2. 4xM 1.8.2 (Sm4shGccTriggers_v304, supportsStockEmulation=true):
		//    - User ON -> GuestAutoYield
		//    - User OFF -> StockEmulation
		{
			const auto polOn = Hygiene::ResolveGcTriggerFixRuntimePolicy(
				false, true, 43u, true, /*stockEmulationRequested=*/false, /*supportsStockEmulation=*/true);
			CHECK(polOn.mode == Hygiene::GcTriggerFixRuntimeMode::GuestAutoYield && polOn.guestTriggerAutoYield,
				"4xM 1.8.2 with trigger fix ON yields cleanly to guest Sm4shGccTriggers");
			const auto polOff = Hygiene::ResolveGcTriggerFixRuntimePolicy(
				false, false, 43u, true, /*stockEmulationRequested=*/true, /*supportsStockEmulation=*/true);
			CHECK(polOff.mode == Hygiene::GcTriggerFixRuntimeMode::StockEmulation,
				"4xM 1.8.2 with trigger fix OFF engages local pre-wire StockEmulation");
		}
		// 3. 4xM Dev (HardPressAirdodge_US_v288 + UCF_US_v288, supportsStockEmulation=false):
		//    NEVER engages StockEmulation even if user toggled trigger fix OFF!
		{
			const auto polDevOff = Hygiene::ResolveGcTriggerFixRuntimePolicy(
				false, false, 43u, true, /*stockEmulationRequested=*/true, /*supportsStockEmulation=*/false);
			CHECK(polDevOff.mode == Hygiene::GcTriggerFixRuntimeMode::GuestAutoYield && polDevOff.guestTriggerAutoYield,
				"4xM Dev HardPressAirdodge + UCF never corrupted by StockEmulation");
		}
	}

	// Suite 6: Intentional Global/Offline Behaviors Intact (Tiebreak, Tags/Controls, SaveData, #373)
	void TestSuite6_IntentionalOfflineBehaviorsIntact()
	{
		// 1. All-modes Stock TIME! lowest-percent tiebreak works offline and skips Sudden Death.
		{
			smash4_online::guest_layout::CompetitiveTimeoutTiebreakInput in{};
			in.enabled = true;
			in.match_style = 1u; // Stock
			in.is_team_battle = false;
			in.num_winners = 2u;
			in.end_reason = smash4_online::guest_layout::kMatchEndReasonTimeUp;
			in.in_sudden_death = 0u;
			in.slots[0] = { true, 0u, false, 0u, 0u, 2, 18.4f };
			in.slots[1] = { true, 1u, false, 0u, 0u, 2, 91.2f };
			const auto r = smash4_online::guest_layout::resolve_competitive_stock_timeout_tiebreak(in);
			CHECK(r.resolved && r.winner_slot == 0u && r.winner_percent == 18u && r.runner_up_percent == 91u,
				"Offline Stock TIME! tiebreak awards win to lower integer percent");
		}

		// 2. Persistent Tag Overlay preserves Local Smash P2-P8 tags across Online visits and
		//    flows Training/Local Slot 0 tag edits seamlessly.
		{
			Hygiene::OnlinePersistentTagOverlay overlay{};
			const std::array<uint8_t, 8> offlineTags = { 3u, 7u, 12u, 19u, 0x78u, 0x78u, 0x78u, 0x78u };
			uint8_t cand = 0x78u;
			CHECK(overlay.SnapshotOnOnlineEnter(offlineTags, cand, false) && cand == 3u,
				"Entering Online adopts Local/Training Slot 0 tag while snapshotting P2-P8");
			overlay.OnOnlineLocalTagChanged(5u);
			std::array<uint8_t, 8> restored{};
			CHECK(overlay.BuildOfflineRestoreTable(5u, true, restored),
				"Exiting Online builds non-destructive offline tag table");
			CHECK(restored[0] == 5u && restored[1] == 7u && restored[2] == 12u && restored[3] == 19u,
				"Online tag carries back to Slot 0 while P2-P4 offline tags stay 100% intact");
		}

		// 3. Boot Slot 0 tag seeding never steals a tag owned by P2-P8 and never overrides explicit "No Name".
		{
			const std::array<uint8_t, 8> liveEmpty = { 0x78u, 5u, 0x78u, 0x78u, 0x78u, 0x78u, 0x78u, 0x78u };
			CHECK(Hygiene::ShouldSeedOfflineAppDbcSlot0(false, false, false, 3u, liveEmpty),
				"Boot seeds Slot 0 tag for Local Smash / Training when unused by P2-P8");
			CHECK(!Hygiene::ShouldSeedOfflineAppDbcSlot0(false, false, false, 5u, liveEmpty),
				"Boot never steals tag already held by offline P2");
			CHECK(!Hygiene::ShouldSeedOfflineAppDbcSlot0(false, false, /*cleared=*/true, 3u, liveEmpty),
				"Boot never overrides explicit user No Name clear");
		}

		// 4. #373 PhotoSaveTask softlock guard active cleanly in offline & online Pause menus.
		CHECK(S4::ShouldInterceptPhotoSaveTaskStart(), "#373 PhotoSaveTask softlock guard remains active");
	}

	// Suite 7: Live Guest RAM + Disk Pre-Existing Non-Factory system_data.bin [0x1074..0x1097]
	// across Vanilla, 4xM 1.8.2, and 4xM Dev (including Online -> Offline round-trip restore).
	class GuestSaveMockHost final
		: public smash4_online::ISmash4Host
		, public smash4_online::IGuestMemHost
		, public smash4_online::IHookHost
		, public smash4_online::IVfsHost
		, public smash4_online::IOverlayHost
		, public smash4_online::INetHost
		, public smash4_online::IRollbackHost
	{
	public:
		static constexpr uint32_t kSaveMgrVa = 0x10900000u;
		static constexpr uint32_t kSysBufVa = 0x20000000u;

		GuestSaveMockHost()
		{
			AddRegion(smash4_online::plugins::save_layout::kSaveManagerPtrVa, 0x40u);
			AddRegion(kSaveMgrVa, 0x40u);
			AddRegion(smash4_online::guest_layout::kAddrAppState, 0x400u);
			AddRegion(kSysBufVa, smash4_online::plugins::save_layout::kSystemDataSize);
			AddRegion(smash4_online::plugins::mod_ruleset_v304::kVaAppStateBackupRules, 0x400u);
			(void)write_be32(smash4_online::plugins::save_layout::kSaveManagerPtrVa, kSaveMgrVa);
			(void)write_be32(kSaveMgrVa, kSysBufVa);
			PlantSig4(smash4_online::plugins::mod_ruleset_v304::kVaLoadRulesAndSwitchesFromSave,
				smash4_online::plugins::mod_ruleset_v304::kSig4LoadRulesAndSwitchesFromSave);
			PlantSig4(smash4_online::plugins::mod_ruleset_v304::kVaAppStateBackupRules,
				smash4_online::plugins::mod_ruleset_v304::kSig4AppStateBackupRules);
		}

		void AddRegion(uint32_t base, size_t sz) { regions_.push_back({ base, std::vector<uint8_t>(sz, 0u) }); }
		void PlantSig4(uint32_t va, const std::array<uint32_t, 4>& s)
		{
			for (size_t i = 0u; i < 4u; ++i) (void)write_be32(va + static_cast<uint32_t>(i * 4u), s[i]);
		}
		void SetManifest(const std::array<uint8_t, 32>& m) { manifest_ = m; }
		void SetEnv(std::string k, std::string v) { env_[std::move(k)] = std::move(v); }
		void SetOnlineDir(std::filesystem::path d) { onlineDir_ = std::move(d); }
		void LoadSys(const std::vector<uint8_t>& buf) { (void)write_bytes(kSysBufVa, buf.data(), buf.size()); }
		std::vector<uint8_t> DumpSys() const
		{
			std::vector<uint8_t> out(smash4_online::plugins::save_layout::kSystemDataSize, 0u);
			(void)read_bytes(kSysBufVa, out.data(), out.size());
			return out;
		}

		smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
		const char* engine_name() const noexcept override { return "cemu-offline-audit"; }
		smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
		smash4_online::IHookHost& hooks() noexcept override { return *this; }
		smash4_online::IVfsHost& vfs() noexcept override { return *this; }
		smash4_online::IOverlayHost& overlay() noexcept override { return *this; }
		smash4_online::INetHost& net() noexcept override { return *this; }
		smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
		const char* get_env_4glory(const char* name) const noexcept override
		{
			auto it = env_.find(name ? name : "");
			return it == env_.end() ? nullptr : it->second.c_str();
		}
		void log(smash4_online::LogLevel, std::string_view, std::string_view) const noexcept override {}
		bool is_accessible(uint32_t va, size_t sz) const noexcept override { return Find(va, sz) != nullptr; }
		bool read_bytes(uint32_t va, void* dst, size_t sz) const noexcept override
		{
			const auto* r = Find(va, sz);
			if (!r || !dst) return false;
			std::memcpy(dst, r->second.data() + (va - r->first), sz);
			return true;
		}
		bool write_bytes(uint32_t va, const void* src, size_t sz) noexcept override
		{
			auto* r = FindMut(va, sz);
			if (!r || !src) return false;
			std::memcpy(r->second.data() + (va - r->first), src, sz);
			return true;
		}
		void mark_dirty(uint32_t, size_t) noexcept override {}
		uint32_t alloc_scratch(uint32_t, uint32_t) noexcept override { return 0u; }
		bool verify_sig4(uint32_t va, const std::array<uint32_t, 4>& s) const noexcept override
		{
			if (!is_accessible(va, 16u)) return false;
			for (size_t i = 0u; i < 4u; ++i)
				if (read_be32(va + static_cast<uint32_t>(i * 4u)) != s[i]) return false;
			return true;
		}
		uint64_t title_id() const noexcept override { return smash4_online::guest_layout::kTitleIdUsa; }
		uint32_t rpx_hash() const noexcept override { return smash4_online::guest_layout::kRpxHashUsaV304; }
		uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
		bool requires_guest_nex_bypass() const noexcept override { return false; }
		bool register_hook(uint32_t, smash4_online::GuestHookFn, void*, uint32_t) noexcept override { return true; }
		void unregister_hook(uint32_t) noexcept override {}
		smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext&, uint32_t, const smash4_online::GuestCallArgs&) noexcept override { return {}; }
		void call_original(smash4_online::GuestCallContext&) noexcept override {}
		bool read_whole(std::string_view, std::vector<uint8_t>&, size_t) const override { return false; }
		bool read_slice(std::string_view, uint64_t, uint32_t, std::vector<uint8_t>&) const override { return false; }
		bool detile_gx2_surface(const smash4_online::Gx2DetileParams&, const uint8_t*, size_t, uint8_t*, size_t) const noexcept override { return false; }
		std::filesystem::path online_dir() const override { return onlineDir_; }
		std::filesystem::path replay_dir() const override { return {}; }
		std::filesystem::path font_assets_dir() const override { return {}; }
		smash4_online::OverlayTextureId create_rgba_texture(uint32_t, uint32_t, const uint8_t*) override { return nullptr; }
		void destroy_texture(smash4_online::OverlayTextureId) override {}

		uint64_t monotonic_now_ms() const noexcept override { return 1000ull; }
		std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return manifest_; }
		bool is_non_vanilla_mod_active() const noexcept override { return smash4_online::derive_non_vanilla_mod_active(manifest_); }
		bool configure_handover(const smash4_online::MatchHandoverPlan&, std::string*) override { return false; }
		bool connect_handover_pre_match(uint64_t) override { return false; }
		void disconnect_handover() override {}
		bool has_active_handover() const noexcept override { return false; }
		bool is_transport_connected() const noexcept override { return false; }
		bool is_peer_disconnected() const noexcept override { return false; }
		void poll_transport_only() override {}
		bool send_setup_action(uint8_t, uint8_t, std::span<const uint8_t>, uint32_t) override { return false; }
		size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>&) override { return 0u; }
		void post_json_https_async(smash4_online::HttpPostRequest, std::function<void(smash4_online::HttpPostResponse)>) override {}

		bool capture_base_snapshot(int32_t) override { return false; }
		bool has_base_snapshot() const noexcept override { return false; }
		void clear_base_snapshot() override {}
		bool restore_base_snapshot(int32_t&) override { return false; }
		bool engage_match_rollback(int32_t, const smash4_online::RollbackMatchConfig&) override { return false; }
		void disengage_match_rollback(bool, bool) override {}
		bool reset_for_next_match_in_set(uint32_t, uint64_t, bool) override { return false; }
		bool is_rollback_active() const noexcept override { return false; }
		bool is_resimulating() const noexcept override { return false; }
		int32_t current_sim_frame() const noexcept override { return 0; }
		int32_t confirmed_sim_frame() const noexcept override { return 0; }
		uint64_t boot_swap_count() const noexcept override { return 0u; }
		float peer_rtt_ms() const noexcept override { return 0.0f; }
		uint32_t recent_rollback_depth() const noexcept override { return 0u; }
		int effective_input_delay() const noexcept override { return 0; }
		void set_user_input_delay(int) noexcept override {}
		bool get_confirmed_buttons(int32_t, std::array<uint16_t, 8>&) const noexcept override { return false; }
		void record_confirmed_digest(int32_t, uint64_t, const wiiunet::smash4::CrossplayDigestV2&) noexcept override {}
		void rebase_deterministic_timebase(uint64_t) noexcept override {}
		void set_online_start_strip(bool) noexcept override {}
		uint16_t poll_local_hpad_buttons() const noexcept override { return 0u; }
		void set_popup_input_drain_active(bool) noexcept override {}
		smash4_online::LocalPadSource active_local_pad_source() const noexcept override { return smash4_online::LocalPadSource{}; }
		uint32_t active_local_gc_port() const noexcept override { return 0u; }

	private:
		const std::pair<uint32_t, std::vector<uint8_t>>* Find(uint32_t va, size_t sz) const noexcept
		{
			for (const auto& r : regions_)
				if (va >= r.first && static_cast<uint64_t>(va - r.first) + sz <= r.second.size())
					return &r;
			return nullptr;
		}
		std::pair<uint32_t, std::vector<uint8_t>>* FindMut(uint32_t va, size_t sz) noexcept
		{
			for (auto& r : regions_)
				if (va >= r.first && static_cast<uint64_t>(va - r.first) + sz <= r.second.size())
					return &r;
			return nullptr;
		}
		std::vector<std::pair<uint32_t, std::vector<uint8_t>>> regions_;
		std::map<std::string, std::string> env_;
		std::filesystem::path onlineDir_;
		std::array<uint8_t, 32> manifest_{};
	};

	void TestSuite7_PreExistingSaveRandomStageSeedingAcrossMods()
	{
		using namespace smash4_online::plugins;
		using namespace smash4_online::plugins::save_layout;
		using namespace smash4_online::plugins::mod_ruleset_v304;

		const auto kVanillaSha = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		const auto kVanillaNoDlcSha = smash4_online::kCanonicalVanillaUsaV304NoDlcManifestSha256;
		const auto k4xm182Sha = smash4_online::kCanonicalListedModManifests[4];
		const auto k4xmDevSha = ParseHex32("99887766554433221100ffeeddccbbaa0123456789abcdef0123456789abcdef");

		auto makeCustomSave = []() {
			std::vector<uint8_t> sys(kSystemDataSize, 0u);
			WriteBe32Vec(sys, 0x00u, kSystemDataSize);
			WriteBe32Vec(sys, 0x04u, kFormatVersion);
			WriteBe32Vec(sys, 0x08u, kGameVersionV304);
			sys[kSaveItemFrequencyOff] = 0x03u; // High (non-factory)
			sys[kSaveItemSwitchMaskOff + 0u] = 0xA5u;
			sys[kSaveStageSwitchMaskAOff + 0u] = 0x4Eu; // Custom stage bits
			sys[kSaveStageSwitchMaskBOff + 2u] = 0x19u;
			WriteBe32Vec(sys, kOptionsNoticeFlagsOff, kOptionsRandomCustomStagesBit | 0x00000001u);
			for (uint32_t slot = kDlcF2SlotFirst; slot <= kDlcF2SlotLast; ++slot)
				(void)set_save_bitfield(sys.data(), sys.size(), kStagesOff, slot, kStagesStride, 0x01u);
			return sys;
		};

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_offline_audit_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		// 1. Vanilla (+DLC & No-DLC) pre-existing non-factory save: [0x1074..0x1097] preserved 100% untouched.
		for (const auto& vsha : { kVanillaSha, kVanillaNoDlcSha })
		{
			GuestSaveMockHost host;
			host.SetManifest(vsha);
			const auto vdir = tmpDir / ((vsha == kVanillaSha) ? "vanilla_dlc" : "vanilla_nodlc");
			host.SetOnlineDir(vdir);
			std::filesystem::create_directories(vdir, ec);
			const auto pre = makeCustomSave();
			host.LoadSys(pre);
			ModRulesetPlugin mr(host);
			mr.set_vanilla_local_seeding_enabled(true);
			CHECK(mr.install_hooks(), "Vanilla ModRulesetPlugin hooks install");
			(void)mr.resolve_from_host_context();
			CHECK(mr.is_vanilla_local_seed_eligible(), "Canonical Vanilla manifest is eligible for Vanilla local seeding");
			mr.set_online_mode(false);
			mr.set_suspended_for_online_room(true);
			mr.on_scene_change("MenuSequenceScene");
			mr.on_scene_change("MeleeLocalSequenceScene");
			const auto after = host.DumpSys();
			CHECK(std::memcmp(after.data() + kSaveModRulesetSpanStart, pre.data() + kSaveModRulesetSpanStart, 36u) == 0,
				"Vanilla never clobbers pre-existing non-factory [0x1074..0x1097]");
			CHECK(mr.vanilla_local_rules().stage_switch_seeded,
				"Vanilla records stage_switch_seeded=true on pre-existing customized save");
		}

		// 2. 4xM 1.8.2 Online -> Offline round-trip: live sys_buf [0x1074..0x1097] restored before
		//    offline auto-save so player's pre-existing switches survive both RAM and disk flush!
		{
			GuestSaveMockHost host;
			host.SetManifest(k4xm182Sha);
			host.SetEnv("MOD_KEY", "4xm");
			host.SetOnlineDir(tmpDir / "4xm182");
			std::filesystem::create_directories(tmpDir / "4xm182", ec);
			const auto pre = makeCustomSave();
			host.LoadSys(pre);

			SaveUnlockPlugin su(host);
			su.capture_disk_baseline_range(0u, pre.data(), pre.size());
			ModRulesetPlugin mr(host);
			mr.set_before_sys_buf_write_callback([&]() { (void)su.capture_live_baseline_if_needed(); });
			mr.set_vanilla_local_seeding_enabled(true);
			CHECK(mr.install_hooks(), "4xM 1.8.2 ModRulesetPlugin hooks install");
			CHECK(mr.resolve_from_host_context() && mr.is_overlay_active(), "4xM 1.8.2 ruleset resolves");

			// Offline stays untouched
			mr.set_online_mode(false);
			mr.set_suspended_for_online_room(true);
			mr.on_scene_change("MenuSequenceScene");
			CHECK(!mr.has_live_sys_buf_overlay(), "4xM 1.8.2 offline does not overlay sys_buf");

			// Enter Online -> overlays sys_buf
			mr.set_online_mode(true);
			mr.set_suspended_for_online_room(false);
			su.set_mod_ruleset_overlay_active(true);
			mr.on_scene_change("MeleeLocalSequenceScene");
			CHECK(mr.has_live_sys_buf_overlay(), "4xM 1.8.2 online overlays live sys_buf");

			// Cross-thread race window: SetOnlineMode(false) flipped before live sys_buf restore runs.
			// Protection MUST stay armed fail-closed and local baseline sync MUST stay blocked!
			CHECK(Hygiene::ShouldProtectModRulesetDiskWrite(
				/*onlineMode=*/false, /*modOverlayActive=*/true, /*hasLiveSysBufOverlay=*/mr.has_live_sys_buf_overlay()),
				"Disk write protection stays armed across SetOnlineMode(false) -> restore race window");
			CHECK(!Hygiene::ShouldRecordLocalSaveWriteSwitches(
				/*onlineMode=*/false, /*protectModRuleset=*/true, /*hasLiveSysBufOverlay=*/mr.has_live_sys_buf_overlay()),
				"Baseline sync blocked while live sys_buf overlay is still present");

			// Failed restore path (e.g., sys_buf temporarily unmapped): restore returns false ->
			// has_live_sys_buf_overlay() MUST stay true, disk protection MUST stay armed fail-closed,
			// and any FSA disk write during this window MUST still be sanitized back to pre-online baseline!
			(void)host.write_be32(kSaveManagerPtrVa, 0u);
			CHECK(!su.restore_live_sys_buf_switches_from_baseline(),
				"Unmapped SaveManager pointer causes restore_live_sys_buf_switches_from_baseline() to return false");
			CHECK(mr.has_live_sys_buf_overlay(),
				"Failed restore keeps has_live_sys_buf_overlay() true (fail-closed)");
			const bool protectAfterFailedRestore = Hygiene::ShouldProtectModRulesetDiskWrite(
				false, mr.is_overlay_active(), mr.has_live_sys_buf_overlay());
			CHECK(protectAfterFailedRestore,
				"Failed restore keeps disk protection armed fail-closed");
			su.set_mod_ruleset_overlay_active(protectAfterFailedRestore);
			std::vector<uint8_t> dirtyDiskWrite = host.DumpSys();
			CHECK(std::memcmp(dirtyDiskWrite.data() + kSaveModRulesetSpanStart, pre.data() + kSaveModRulesetSpanStart, 36u) != 0,
				"Unrestored sys_buf still carries 4xM 1.8.2 online switches");
			CHECK(su.sanitize_disk_write_range(0u, dirtyDiskWrite.data(), dirtyDiskWrite.size()),
				"FSA disk write sanitized while restore is pending");
			CHECK(std::memcmp(dirtyDiskWrite.data() + kSaveModRulesetSpanStart, pre.data() + kSaveModRulesetSpanStart, 36u) == 0,
				"Sanitized disk write preserves pre-existing [0x1074..0x1097] even when restore transiently failed");

			// Re-map SaveManager pointer -> retry restore succeeds cleanly -> protection disarms!
			(void)host.write_be32(kSaveManagerPtrVa, GuestSaveMockHost::kSaveMgrVa);
			CHECK(su.restore_live_sys_buf_switches_from_baseline(), "Online->Offline retry restores live sys_buf switches");
			mr.on_live_sys_buf_overlay_restored();
			CHECK(!mr.has_live_sys_buf_overlay(), "Successful restore clears has_live_sys_buf_overlay()");
			mr.set_online_mode(false);
			mr.set_suspended_for_online_room(true);
			const bool protectAfterCleanRestore = Hygiene::ShouldProtectModRulesetDiskWrite(
				false, mr.is_overlay_active(), mr.has_live_sys_buf_overlay());
			CHECK(!protectAfterCleanRestore, "Clean restore disarms mod ruleset disk protection offline");
			CHECK(Hygiene::ShouldRecordLocalSaveWriteSwitches(false, protectAfterCleanRestore, mr.has_live_sys_buf_overlay()),
				"Clean restore re-enables recording genuine offline local switch edits");
			su.set_mod_ruleset_overlay_active(protectAfterCleanRestore);

			const auto after = host.DumpSys();
			CHECK(std::memcmp(after.data() + kSaveModRulesetSpanStart, pre.data() + kSaveModRulesetSpanStart, 36u) == 0,
				"4xM 1.8.2 Online->Offline restores pre-existing [0x1074..0x1097] byte-for-byte");
			CHECK((after[kOptionsNoticeFlagsOff] & 0x20u) == (pre[kOptionsNoticeFlagsOff] & 0x20u),
				"4xM 1.8.2 Online->Offline restores bit 29 of 0x1098");
		}

		// 3. 4xM Dev (unlisted custom hash + MOD_DIR): zero Vanilla seeding, zero offline mutation!
		{
			GuestSaveMockHost host;
			host.SetManifest(k4xmDevSha);
			host.SetEnv("MOD_KEY", "4xm-dev");
			host.SetEnv("MOD_DIR", "C:/mods/4XM-Dev");
			host.SetOnlineDir(tmpDir / "4xmdev");
			std::filesystem::create_directories(tmpDir / "4xmdev", ec);
			const auto pre = makeCustomSave();
			host.LoadSys(pre);
			ModRulesetPlugin mr(host);
			mr.set_vanilla_local_seeding_enabled(true);
			CHECK(mr.install_hooks(), "4xM Dev ModRulesetPlugin hooks install");
			(void)mr.resolve_from_host_context();
			CHECK(!mr.is_vanilla_local_seed_eligible(), "4xM Dev is never eligible for Vanilla local seeding");
			mr.set_online_mode(false);
			mr.set_suspended_for_online_room(true);
			mr.on_scene_change("MenuSequenceScene");
			mr.on_scene_change("SingleTrainingSeqCtrlScene");
			mr.on_scene_change("MeleeLocalSequenceScene");
			const auto after = host.DumpSys();
			CHECK(std::memcmp(after.data() + kSaveModRulesetSpanStart, pre.data() + kSaveModRulesetSpanStart, 36u) == 0,
				"4xM Dev leaves pre-existing [0x1074..0x1097] 100% untouched offline");
		}

		std::filesystem::remove_all(tmpDir, ec);
	}

	// Suite 8: Training Modpack Save Unlock + Boot Dialog Suppression + Random Stage Switch Seeding
	void TestSuite8_TrainingModpackSaveUnlockSpotPassAndStageSwitch()
	{
		using namespace smash4_online::plugins;
		using namespace smash4_online::plugins::save_layout;

		// 1. Training Mode / Offline Mode SpotPass & Boot Dialog Suppression Policy:
		//    Passing suppressBootDialogs=true skips BootSequenceScene state 5 (SpotPass)
		//    WITHOUT rewriting TitleSequenceScene -> MenuSequenceScene or booting to Online!
		const auto tmBoot = S4::EvaluatePlaybackColdBootPolicy(
			/*cliReplayEnabled=*/false,
			/*spectateEnabled=*/false,
			/*bootToOnlinePending=*/false,
			/*suppressBootDialogs=*/true);
		CHECK(tmBoot.bypassBootSpotPass, "Training Mode suppresses BootViewNetworkConfirmScene (SpotPass)");
		CHECK(!tmBoot.rewriteTitleToMenuSeq, "Training Mode does not hijack Title screen to Online");
		CHECK(!tmBoot.wantWifiViewOnMenuBoot, "Training Mode does not open Wifi menu on boot");
		CHECK(!tmBoot.isPlaybackBoot, "Training Mode is not playback boot");

		// 2. SaveUnlockPlugin unlocks 100% roster/stages/customs AND clears SpotPass/eShop/menu-NEW
		//    notice bits in live system_data.bin + adjacent account_data.bin on BootViewUpdateAutoGetScene.
		{
			GuestSaveMockHost host;
			host.AddRegion(GuestSaveMockHost::kSysBufVa + kAccountDataInLiveBlockOff, kAccountDataSize);
			std::vector<uint8_t> sys(kSystemDataSize, 0u);
			WriteBe32Vec(sys, 0x00u, kSystemDataSize);
			WriteBe32Vec(sys, 0x04u, kFormatVersion);
			sys[0x001074u] = 0x02u;
			std::memset(sys.data() + 0x001075u, 0xFF, 35u);
			host.LoadSys(sys);

			std::vector<uint8_t> acc(kAccountDataSize, 0u);
			WriteBe32Vec(acc, 0x00u, kAccountDataSize);
			WriteBe32Vec(acc, 0x04u, kFormatVersion);
			// Fresh save has SpotPass prompt bit (0x80000000) and menu NEW dots set!
			WriteBe32Vec(acc, kAccountFlagsOff, kAccountSpotPassPromptBit | kAccountMenuNewDotsClearMask);
			CHECK(host.write_bytes(GuestSaveMockHost::kSysBufVa + kAccountDataInLiveBlockOff, acc.data(), acc.size()),
				"Write fresh account_data.bin in live RAM");

			SaveUnlockPlugin su(host);
			su.refresh_from_env();
			CHECK(su.unlock_all_enabled(), "SaveUnlockPlugin unlock_all enabled by default in Training Mode");
			CHECK(su.skip_notifications_enabled(), "SaveUnlockPlugin skip_notifications enabled by default");
			CHECK(su.should_suppress_empty_sd_during_boot(), "Empty-SD boot dialog suppressed during boot phase");

			su.on_scene_change("BootViewUpdateAutoGetScene");
			CHECK(su.has_unlock_overlay_applied(), "SaveUnlockPlugin applied 100% live unlocks at boot");
			const auto patchedSys = host.DumpSys();
			CHECK(get_save_bitfield(patchedSys.data(), patchedSys.size(), kFightersOff, 0u, kFightersStride) == 0x7u,
				"Unlockable base fighters unlocked");
			CHECK(get_save_bitfield(patchedSys.data(), patchedSys.size(), kStagesOff, 0u, kStagesStride) == 0x7u,
				"Unlockable base stages unlocked");
			const uint32_t accFlags = host.read_be32(
				GuestSaveMockHost::kSysBufVa + kAccountDataInLiveBlockOff + kAccountFlagsOff);
			CHECK((accFlags & kAccountSpotPassPromptBit) == 0u, "SpotPass prompt bit cleared in account_data.bin");
			CHECK((accFlags & kAccountFlagsSeenMask) == kAccountFlagsSeenMask, "First-time account notice bits marked seen");
		}

		// 3. ModRulesetPlugin seeds competitive Vanilla Random Stage Switch on Training Mode
		//    with isolated training_local_rules.json and preserves customized switches untouched.
		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_offline_audit_tm_seed";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);
		{
			GuestSaveMockHost host;
			host.SetManifest({});
			host.SetEnv("MOD_KEY", "training-modpack");
			host.SetEnv("OFFLINE_TRAINING_MODPACK", "1");
			host.SetOnlineDir(tmpDir);
			std::vector<uint8_t> factorySys(kSystemDataSize, 0u);
			WriteBe32Vec(factorySys, 0x00u, kSystemDataSize);
			WriteBe32Vec(factorySys, 0x04u, kFormatVersion);
			factorySys[0x001074u] = 0x02u;
			std::memset(factorySys.data() + 0x001075u, 0xFF, 35u);
			host.LoadSys(factorySys);

			ModRulesetPlugin mr(host);
			mr.set_vanilla_local_seeding_enabled(true);
			CHECK(mr.install_hooks(), "Training Modpack ModRulesetPlugin hooks install");
			(void)mr.resolve_from_host_context();
			CHECK(mr.is_vanilla_local_seed_eligible(), "Training Modpack eligible for Vanilla Random Stage Switch seeding");
			mr.set_online_mode(false);
			mr.on_scene_change("SingleTrainingSeqCtrlScene");
			const auto after = host.DumpSys();
			CHECK(after[0x001074u] == 0u, "Training Modpack seeds Items OFF on factory-default save");
			CHECK((after[0x00107Eu] & 0x06u) == 0x06u, "Training Modpack seeds BF + FD on Random Stage Switch");
		}
		std::filesystem::remove_all(tmpDir, ec);
	}
} // namespace

int main()
{
	TestSuite1_OfflineSceneBoundaryMatrix();
	TestSuite2_CssDittoAndMsbtZeroBleedOffline();
	TestSuite3_RumbleInputRoutingAndOfflineDelayZeroBleed();
	TestSuite4_StageSelectTrainingAndModAgnosticLinkedStages();
	TestSuite5_TriggerFixModAgnosticMatrix();
	TestSuite6_IntentionalOfflineBehaviorsIntact();
	TestSuite7_PreExistingSaveRandomStageSeedingAcrossMods();
	TestSuite8_TrainingModpackSaveUnlockSpotPassAndStageSwitch();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "offline_zero_interference_audit_test FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("offline_zero_interference_audit_test PASSED (8/8 suites)\n");
	return 0;
}
