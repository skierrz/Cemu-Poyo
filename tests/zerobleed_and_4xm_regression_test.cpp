// Regression unit tests for Wave 2 OnlineSessionBoundary (IsOnlineMode()),
// 0% Offline Zero-Bleed, 4xM Coexistence Kit (0x03269AD0 trampoline,
// 14-VA trigger auto-yield, U1 +0x4BC Color Ports, U3 +0x03 Handicap/Buffer,
// Mii PracticeScene slot), 25e89ee SaveData preservation, FORGLORY_REPLAY_DIR,
// and structured online-events.jsonl emission.

#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

#define CHECK(cond, msg)                                                                               \
	do                                                                                                 \
	{                                                                                                  \
		if (!(cond))                                                                                   \
		{                                                                                              \
			std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, (msg), #cond);        \
			++g_failures;                                                                              \
		}                                                                                              \
	} while (0)

	namespace Hygiene = ForGloryOnline::Hygiene;

	void WriteBe32Vec(std::vector<uint8_t>& buf, size_t off, uint32_t v)
	{
		buf[off + 0u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
		buf[off + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
		buf[off + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
		buf[off + 3u] = static_cast<uint8_t>(v & 0xFFu);
	}

	static int g_modeCbCount = 0;
	static bool g_modeCbLast = false;
	void TestModeChangeCb(bool active) noexcept
	{
		++g_modeCbCount;
		g_modeCbLast = active;
	}

	void TestSuite1_OnlineSessionBoundaryAndZeroBleed()
	{
		Hygiene::OnlineSessionBoundary b;
		g_modeCbCount = 0;
		g_modeCbLast = false;
		b.SetModeChangeCallback(&TestModeChangeCb);

		CHECK(!b.IsOnlineMode(), "OnlineSessionBoundary must start false");
		CHECK(!b.ShouldSuppressEmptySdDuringBoot(), "Boot SD suppress starts false");

		// Entering Online menus sets IsOnlineMode() true.
		CHECK(!b.OnSceneEntered("MenuViewWifiScene", false, false, true), "MenuViewWifiScene is online");
		CHECK(b.IsOnlineMode(), "MenuViewWifiScene activates online mode");
		CHECK(g_modeCbCount == 1 && g_modeCbLast, "Mode callback fires on false->true");
		const uint64_t ep1 = b.GetOnlineModeEpoch();
		CHECK(ep1 == 1u, "Online mode epoch increments on transition");

		// Idempotent SetOnlineMode(true) does not refire callback or bump epoch.
		b.SetOnlineMode(true);
		CHECK(g_modeCbCount == 1 && b.GetOnlineModeEpoch() == ep1, "Idempotent SetOnlineMode does not re-notify");

		// EVERY offline boundary scene MUST clear IsOnlineMode() to false.
		const std::array<const char*, 6> kOfflineScenes = {
			"MenuSequenceScene",
			"CharacterSelectMeleeScene",
			"CharacterSelectTrainingScene",
			"CharacterSelect8PlayerScene",
			"CharacterSelectSpecialScene",
			"RuleSequenceScene",
		};
		for (const char* sc : kOfflineScenes)
		{
			b.SetOnlineMode(true);
			const bool cleared = b.OnSceneEntered(sc, /*inOnlineRoom=*/false, /*onlineCssSession=*/false, /*onlineMenuViewActive=*/false);
			CHECK(cleared, "Offline scene must report offline boundary entry");
			CHECK(!b.IsOnlineMode(), "Offline scene must clear IsOnlineMode()");
		}

		// RuleSequenceScene / RuleViewRuleScene INSIDE an active Online Room MUST keep IsOnlineMode() true!
		b.SetOnlineMode(true);
		CHECK(!b.OnSceneEntered("RuleSequenceScene", /*inOnlineRoom=*/true, true, false),
			"In-room RuleSequenceScene is not an offline boundary");
		CHECK(b.IsOnlineMode(), "In-room RuleSequenceScene keeps IsOnlineMode() true");
		CHECK(!b.OnSceneEntered("RuleViewRuleScene", /*inOnlineRoom=*/true, true, false),
			"In-room RuleViewRuleScene keeps online mode");
		CHECK(b.IsOnlineMode(), "In-room RuleViewRuleScene stays online");

		// Offline MeleeLocalSequenceScene (onlineCssSession=false) clears online mode; online CSS preserves it.
		CHECK(!b.OnSceneEntered("MeleeLocalSequenceScene", false, /*onlineCssSession=*/true, false),
			"Online MeleeLocalSequenceScene stays online");
		CHECK(b.IsOnlineMode(), "Online CSS stays in online mode");
		CHECK(b.OnSceneEntered("MeleeLocalSequenceScene", false, /*onlineCssSession=*/false, false),
			"Offline MeleeLocalSequenceScene clears online mode");
		CHECK(!b.IsOnlineMode(), "Offline Smash CSS is offline");

		// MenuSequenceScene during boot-to-online or menuSeqToCss transition stays online.
		b.SetOnlineMode(true);
		CHECK(!b.OnSceneEntered("MenuSequenceScene", false, false, false, /*bootToOnlinePending=*/true, false),
			"Boot-to-online MenuSequenceScene preserves online mode");
		CHECK(b.IsOnlineMode(), "Boot-to-online stays online");

		// MenuButtonSequenceScene clears online mode when leaving online menu view (back to offline Main Menu).
		CHECK(b.OnSceneEntered("MenuButtonSequenceScene", false, false, /*onlineMenuViewActive=*/false),
			"Backing out to offline MenuButtonSequenceScene clears online mode");
		CHECK(!b.IsOnlineMode(), "Offline Main Menu is not online mode");

		// Boot-phase empty SD suppression strictly tracks boot-phase state and resets cleanly.
		b.SetBootSdSuppressActive(true);
		CHECK(b.ShouldSuppressEmptySdDuringBoot(), "Boot SD suppress true during boot phase");
		b.SetBootSdSuppressActive(false);
		CHECK(!b.ShouldSuppressEmptySdDuringBoot(), "Boot SD suppress false post-boot for offline SD replays/album");

		// Snapshot restore epoch increments monotonically and Reset clears everything.
		const uint64_t se0 = b.GetSnapshotRestoreEpoch();
		const uint64_t se1 = b.BumpSnapshotRestoreEpoch();
		CHECK(se1 == se0 + 1u, "BumpSnapshotRestoreEpoch increments monotonically");
		b.SetOnlineMode(true);
		b.SetBootSdSuppressActive(true);
		b.Reset();
		CHECK(!b.IsOnlineMode() && !b.ShouldSuppressEmptySdDuringBoot() && b.GetSnapshotRestoreEpoch() > se1,
			"Reset clears online/boot flags and bumps snapshot epoch");

		// MSBT context guard: offline Yes/No popups must NEVER receive "Play"/"Cancel" overrides.
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, false, false, false, "MmelChara_9"),
			"Offline context blocks CSS MSBT override");
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, true, false, false, "MmenPopup_button_1"),
			"Offline popup never applies MmenPopup_button_1");
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(false, true, false, false, "MmenPopup_button_2"),
			"Offline popup never applies MmenPopup_button_2");
		CHECK(!Hygiene::ShouldApplyMsbtOverrideInContext(true, false, false, false, "MmenPopup_button_2"),
			"Closed popup never applies MmenPopup_button_2 even in online mode");
		CHECK(Hygiene::ShouldApplyMsbtOverrideInContext(true, true, false, false, "MmenPopup_button_1"),
			"Online active popup allows MmenPopup_button_1");
		CHECK(Hygiene::ShouldApplyMsbtOverrideInContext(true, true, false, false, "MmenPopup_button_2"),
			"Online active popup allows MmenPopup_button_2");
		CHECK(Hygiene::ShouldApplyMsbtOverrideInContext(false, false, true, false, "MmenWifi_0"),
			"Online menu view allows menu MSBT override");
		CHECK(Hygiene::ShouldApplyMsbtOverrideInContext(false, false, false, true, "MmelStage_55"),
			"Online stage strike allows SSS MSBT override");
	}

	void TestSuite2_OfflineStageSwitchAndSaveDataPreservation()
	{
		// Verify appState + 0xF4..0x114 range covers stageSwitchMaskA (16B) + stageSwitchMaskB (16B) + customStages (1B).
		CHECK(Hygiene::kAppStageSwitchRangeOff == 0xF4u, "Stage switch range starts at appState+0xF4");
		CHECK(Hygiene::kAppStageSwitchRangeSize == 0x21u, "Stage switch range covers 0xF4..0x114 inclusive (33 bytes)");
		CHECK(Hygiene::kAppStageSwitchRangeOff + Hygiene::kAppStageSwitchRangeSize - 1u == 0x114u,
			"Last byte of stage switch snapshot is 0x114 (customStages)");

		// Simulate live guest SaveData preservation across BaseSnapshot restore (25e89ee).
		constexpr uint32_t kSaveMgrVa = 0x12000000u;
		constexpr uint32_t kSysBufVa = 0x13000000u;
		constexpr uint32_t kMiiMgrVa = 0x14000000u;
		constexpr uint32_t kMiiInnerVa = 0x14001000u;
		constexpr uint32_t kMiiSlotsBufVa = 0x14010000u;
		constexpr uint32_t kMaxMiiSlots = 24u; // 9 base + 15 SaveData slots

		const size_t totalSaveBlock = Hygiene::kSaveAccountDataOff + Hygiene::kSaveAccountDataSize;
		std::vector<uint8_t> liveSaveBlock(totalSaveBlock, 0u);
		WriteBe32Vec(liveSaveBlock, 0x00u, Hygiene::kSaveSystemDataSize);
		WriteBe32Vec(liveSaveBlock, 0x04u, Hygiene::kSaveFormatVersion);
		WriteBe32Vec(liveSaveBlock, Hygiene::kSaveAccountDataOff + 0x00u, Hygiene::kSaveAccountDataSize);
		WriteBe32Vec(liveSaveBlock, Hygiene::kSaveAccountDataOff + 0x04u, Hygiene::kSaveFormatVersion);

		// Simulate a user creating a custom Nametag/KeyConfig and custom Mii AFTER BaseSnapshot capture.
		liveSaveBlock[Hygiene::kSaveProfilesOff + 0x10u] = 0xABu;
		liveSaveBlock[Hygiene::kSaveMiiTableOff + 0x20u] = 0xCDu;
		liveSaveBlock[Hygiene::kSaveAccountDataOff + 0x40u] = 0xEFu;

		std::vector<uint8_t> liveMiiBuf(kMaxMiiSlots * Hygiene::kGuestMiiFflSize, 0u);
		liveMiiBuf[Hygiene::kGuestMiiSaveSlotBase * Hygiene::kGuestMiiFflSize + 5u] = 0x77u;

		auto makeReaders = [&](std::vector<uint8_t>& saveMem, std::vector<uint8_t>& miiMem) {
			auto readBe32 = [=](uint32_t va, uint32_t& out) noexcept -> bool {
				if (va == Hygiene::kSaveDataManagerPtrVa) { out = kSaveMgrVa; return true; }
				if (va == kSaveMgrVa) { out = kSysBufVa; return true; }
				if (va == Hygiene::kGuestMiiManagerPtrVa) { out = kMiiMgrVa; return true; }
				if (va == kMiiMgrVa) { out = kMiiInnerVa; return true; }
				if (va == kMiiInnerVa + 0x74u) { out = kMaxMiiSlots; return true; }
				if (va == kMiiInnerVa + 0x10u) { out = kMiiSlotsBufVa; return true; }
				return false;
			};
			auto readBytes = [&](uint32_t va, uint8_t* dst, size_t len) noexcept -> bool {
				if (va >= kSysBufVa && va + len <= kSysBufVa + saveMem.size())
				{
					std::memcpy(dst, saveMem.data() + (va - kSysBufVa), len);
					return true;
				}
				if (va >= kMiiSlotsBufVa && va + len <= kMiiSlotsBufVa + miiMem.size())
				{
					std::memcpy(dst, miiMem.data() + (va - kMiiSlotsBufVa), len);
					return true;
				}
				return false;
			};
			auto writeBytes = [&](uint32_t va, const uint8_t* src, size_t len) noexcept -> bool {
				if (va >= kSysBufVa && va + len <= kSysBufVa + saveMem.size())
				{
					std::memcpy(saveMem.data() + (va - kSysBufVa), src, len);
					return true;
				}
				if (va >= kMiiSlotsBufVa && va + len <= kMiiSlotsBufVa + miiMem.size())
				{
					std::memcpy(miiMem.data() + (va - kMiiSlotsBufVa), src, len);
					return true;
				}
				return false;
			};
			return std::make_tuple(readBe32, readBytes, writeBytes);
		};

		auto [readBe32Live, readBytesLive, writeBytesLive] = makeReaders(liveSaveBlock, liveMiiBuf);
		Hygiene::LiveSaveDataPreservationSnapshot snap{};
		CHECK(Hygiene::CaptureLiveSaveDataBeforeBaseRestore(snap, readBe32Live, readBytesLive),
			"CaptureLiveSaveDataBeforeBaseRestore succeeds on valid SaveData");
		CHECK(snap.IsValid() && snap.hasAccountData && snap.guestMiiSlotCount == (kMaxMiiSlots - Hygiene::kGuestMiiSaveSlotBase),
			"Snapshot captures systemData, accountData, and GuestMiiManager slots");

		// Rewind guest RAM back to stale BaseSnapshot (zeroing user's new Nametag, Mii, Account edit).
		std::vector<uint8_t> rewoundSaveBlock(totalSaveBlock, 0u);
		WriteBe32Vec(rewoundSaveBlock, 0x00u, Hygiene::kSaveSystemDataSize);
		WriteBe32Vec(rewoundSaveBlock, 0x04u, Hygiene::kSaveFormatVersion);
		WriteBe32Vec(rewoundSaveBlock, Hygiene::kSaveAccountDataOff + 0x00u, Hygiene::kSaveAccountDataSize);
		WriteBe32Vec(rewoundSaveBlock, Hygiene::kSaveAccountDataOff + 0x04u, Hygiene::kSaveFormatVersion);
		std::vector<uint8_t> rewoundMiiBuf(kMaxMiiSlots * Hygiene::kGuestMiiFflSize, 0u);

		auto [readBe32Post, readBytesPost, writeBytesPost] = makeReaders(rewoundSaveBlock, rewoundMiiBuf);
		const auto res = Hygiene::RestoreLiveSaveDataAfterBaseRestore(snap, readBe32Post, readBytesPost, writeBytesPost);
		CHECK(res.restoredSystemData && res.profilesChanged && res.miiTableChanged,
			"Restore detects and restores modified Nametag/KeyConfig profiles and Mii table");
		CHECK(res.restoredAccountData && res.restoredGuestMiiSlots,
			"Restore preserves account_data.bin and GuestMiiManager slots");
		CHECK(rewoundSaveBlock[Hygiene::kSaveProfilesOff + 0x10u] == 0xABu, "Custom Nametag/KeyConfig preserved");
		CHECK(rewoundSaveBlock[Hygiene::kSaveMiiTableOff + 0x20u] == 0xCDu, "Custom Mii table preserved");
		CHECK(rewoundSaveBlock[Hygiene::kSaveAccountDataOff + 0x40u] == 0xEFu, "account_data.bin preserved");
		CHECK(rewoundMiiBuf[Hygiene::kGuestMiiSaveSlotBase * Hygiene::kGuestMiiFflSize + 5u] == 0x77u,
			"GuestMiiManager SaveData slot preserved");
	}

	void TestSuite3_LumenMcSetLabelBranchTrampoline()
	{
		// Exact USA v304 vanilla prologue at 0x03269AD0.
		CHECK(Hygiene::IsValidLumenMcSetLabelEntry({ 0x7C0802A6u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }),
			"Vanilla kVaLumenMcSetLabel sig4 passes");

		// 4xM [PortColors_US_v288] `0x03269AD0 = b _pcrLmHook` (opcode 18 branch trampoline).
		CHECK(Hygiene::IsPowerPcBranchTrampolineWord(0x48001234u), "Forward b is valid PPC branch trampoline");
		CHECK(Hygiene::IsPowerPcBranchTrampolineWord(0x4BFFF100u), "Backward b is valid PPC branch trampoline");
		CHECK(Hygiene::IsPowerPcBranchTrampolineWord(0x48000001u), "bl is valid PPC branch trampoline");
		CHECK(Hygiene::IsValidLumenMcSetLabelEntry({ 0x4859A000u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }),
			"4XM PortColors b _pcrLmHook trampoline at 0x03269AD0 passes");
		CHECK(Hygiene::IsValidLumenMcSetLabelEntry({ 0x4BFFFC00u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }),
			"Backward PPC branch trampoline at 0x03269AD0 passes");

		// Reject non-branch garbage or corrupted trailing prologue words.
		CHECK(!Hygiene::IsPowerPcBranchTrampolineWord(0x60000000u), "nop is not a branch trampoline");
		CHECK(!Hygiene::IsPowerPcBranchTrampolineWord(0x4E800020u), "blr is not opcode-18 branch trampoline");
		CHECK(!Hygiene::IsValidLumenMcSetLabelEntry({ 0x60000000u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }),
			"Non-branch word0 rejected");
		CHECK(!Hygiene::IsValidLumenMcSetLabelEntry({ 0x4859A000u, 0x00000000u, 0x93810008u, 0x7C9C2378u }),
			"Corrupted word1 rejected");
		CHECK(!Hygiene::IsValidLumenMcSetLabelEntry({ 0x4859A000u, 0x9421FFE8u, 0xDEADBEEFu, 0x7C9C2378u }),
			"Corrupted word2 rejected");
		CHECK(!Hygiene::IsValidLumenMcSetLabelEntry({ 0x4859A000u, 0x9421FFE8u, 0x93810008u, 0x00000000u }),
			"Corrupted word3 rejected");
	}

	void TestSuite4_FourteenVaTriggerHookDetector()
	{
		CHECK(Hygiene::kVanillaTriggerHookSites.size() == 14u, "Trigger hook table has all 14 verified VAs");

		// Verify all 3 UCF_US_v288 exits are present with exact vanilla word 0x7FE3FB78 (mr r3, r31).
		auto hasSite = [](uint32_t va, uint32_t word) {
			for (const auto& s : Hygiene::kVanillaTriggerHookSites)
				if (s.va == va && s.vanillaWord == word)
					return true;
			return false;
		};
		CHECK(hasSite(0x03458C30u, 0x7FE3FB78u), "UCF_US_v288 exit #1 (0x03458C30) present");
		CHECK(hasSite(0x03458C7Cu, 0x7FE3FB78u), "UCF_US_v288 exit #2 (0x03458C7C) present");
		CHECK(hasSite(0x03458CDCu, 0x7FE3FB78u), "UCF_US_v288 exit #3 (0x03458CDC) present");
		CHECK(hasSite(0x030B8F60u, 0x8183007Cu), "Sm4shGccTriggers / UCF mapper check (0x030B8F60) present");
		CHECK(hasSite(0x03458640u, 0x7C0802A6u), "Project 4 PadGc::update entry (0x03458640) present");
		CHECK(hasSite(0x030B7A5Cu, 0xBB210014u), "Sm4shGccTriggers exit (0x030B7A5C) present");

		// Vanilla memory: zero false positives.
		std::map<uint32_t, uint32_t> mem;
		for (const auto& s : Hygiene::kVanillaTriggerHookSites)
			mem[s.va] = s.vanillaWord;
		auto reader = [&](uint32_t va, uint32_t& out) noexcept -> bool {
			auto it = mem.find(va);
			if (it == mem.end())
				return false;
			out = it->second;
			return true;
		};
		uint32_t hitVa = 0u, hitLive = 0u, hitVan = 0u;
		CHECK(!Hygiene::DetectGuestTriggerPatchWithReader(reader, hitVa, hitLive, hitVan),
			"Vanilla instructions never falsely trigger guest trigger auto-yield");

		// Patching EVERY individual VA in the 14-VA table must trigger auto-yield cleanly.
		for (const auto& s : Hygiene::kVanillaTriggerHookSites)
		{
			mem[s.va] = 0x48001001u; // bl _modHook
			hitVa = hitLive = hitVan = 0u;
			const bool detected = Hygiene::DetectGuestTriggerPatchWithReader(reader, hitVa, hitLive, hitVan);
			CHECK(detected && hitVa == s.va && hitLive == 0x48001001u && hitVan == s.vanillaWord,
				"Every single trigger hook VA detects guest mod branch patch");
			mem[s.va] = s.vanillaWord;
		}
	}

	void TestSuite5_U1ColorPortsPlus0x4BCParity()
	{
		// Verified USA v304 cross_f.rpx constants (Smash4Internal.h):
		constexpr uint32_t kVaAppState = 0x1048A790u;
		constexpr uint32_t kVaCssSelectionBlock = 0x1048BDCCu;
		constexpr uint32_t kCssPadSlotsOff = 0x4ACu;

		CHECK(kVaCssSelectionBlock + Hygiene::kCssColorPortPadSlotsOff == 0x1048C288u,
			"U1 Color Ports pad-slot table VA matches 0x1048C288");

		// Test Room Host (slot 0), Room Guests (slots 1, 2, 3), and Clear (-1).
		for (int localSlot : { -1, 0, 1, 2, 3 })
		{
			const bool human = (localSlot >= 0);
			const auto padSlots = Smash4Online::BuildOnlineCssEntryPadSlots(
				localSlot, human, Smash4Online::LocalPadSource::GameCube, /*gcPort=*/0u);
			std::map<uint32_t, uint8_t> guestMem;
			Hygiene::WriteAllCssPadSlotTables(
				kVaAppState,
				kVaCssSelectionBlock,
				kCssPadSlotsOff,
				padSlots,
				[&](uint32_t va, uint8_t val) noexcept { guestMem[va] = val; });

			for (uint32_t s = 0u; s < 8u; ++s)
			{
				const uint8_t expected = (human && static_cast<int>(s) == localSlot) ? 9u : 0xFFu;
				const uint32_t appVa = kVaAppState + 0xB58u + s * 12u;
				const uint32_t gs4acVa = kVaCssSelectionBlock + kCssPadSlotsOff + s;
				const uint32_t pcr4bcVa = kVaCssSelectionBlock + Hygiene::kCssColorPortPadSlotsOff + s;
				CHECK(guestMem[appVa] == expected, "appState+0xB58 slot matches");
				CHECK(guestMem[gs4acVa] == expected, "LocalCssBlock+0x4AC slot matches");
				CHECK(guestMem[pcr4bcVa] == expected, "U1 LocalCssBlock+0x4BC (0x1048C288) slot matches +0x4AC");
			}
		}
	}

	void TestSuite6_U3HandicapBufferAndModePolicy()
	{
		// U3: +0x03 Handicap / 4xM Input Buffer row preservation on native Rules exit.
		bool hc = false;
		uint16_t maxPct = 0u;
		uint8_t ruleByte = 0u;

		Hygiene::ResolveHandicapFromNativeRuleRow(/*raw=*/2u, /*prev=*/0u, /*fallback=*/80u, hc, maxPct, ruleByte);
		CHECK(hc && maxPct == 80u && ruleByte == 2u, "Enabling Handicap on native Room Rules keeps +0x03 == 2 and defaults Room cap to 80%");

		Hygiene::ResolveHandicapFromNativeRuleRow(/*raw=*/1u, /*prev=*/30u, /*fallback=*/80u, hc, maxPct, ruleByte);
		CHECK(hc && maxPct == 30u && ruleByte == 2u, "Preserves existing room handicapMaxPercent when turning/keeping Handicap ON");

		Hygiene::ResolveHandicapFromNativeRuleRow(/*raw=*/2u, /*prev=*/300u, /*fallback=*/80u, hc, maxPct, ruleByte);
		CHECK(hc && maxPct == 80u && ruleByte == 2u, "Clamps runaway handicap cap cleanly to 80%");

		Hygiene::ResolveHandicapFromNativeRuleRow(/*raw=*/0u, /*prev=*/80u, /*fallback=*/80u, hc, maxPct, ruleByte);
		CHECK(!hc && maxPct == 0u && ruleByte == 0u, "Disabling Handicap sets handicap=false and +0x03 == 0");

		// Direct 30% cap vs Queue 0% cap vs Room 80% cap policy separation.
		const auto qRanked = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Ranked, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 80u);
		CHECK(qRanked.handicapMode == 0u && qRanked.maxHandicapPct == 0u, "Ranked queue enforces 0% handicap cap");

		const auto qUnranked = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Unranked, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 30u);
		CHECK(qUnranked.handicapMode == 0u && qUnranked.maxHandicapPct == 0u, "Unranked queue enforces 0% handicap cap");

		const auto qTwos = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Twos, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 30u);
		CHECK(qTwos.handicapMode == 0u && qTwos.maxHandicapPct == 0u, "Twos queue enforces 0% handicap cap");

		const auto direct30 = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 80u);
		CHECK(direct30.handicapMode == 2u && direct30.maxHandicapPct == 30u,
			"Direct caps 4xM handicap at 30% (blocks >=40% Turbo Mode)");

		const auto direct20 = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 20u);
		CHECK(direct20.handicapMode == 2u && direct20.maxHandicapPct == 20u,
			"Direct honors <=30% discrete option cleanly");

		const auto room80 = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, 80u);
		CHECK(room80.handicapMode == 2u && room80.maxHandicapPct == 80u,
			"Rooms allow up to 80% (Turbo Mode)");

		const auto directDisabled = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/false, 30u);
		CHECK(directDisabled.handicapMode == 0u && directDisabled.maxHandicapPct == 0u,
			"Vanilla / disabled mod keeps Direct handicap OFF");
	}

	void TestSuite7_CelMiiPracticeSceneSlot()
	{
		CHECK(Hygiene::ResolveValidCssMiiSaveSlot(4u, 0u, 1u) == Hygiene::kInvalidMiiSaveSlot,
			"Non-Mii fighter returns invalid Mii slot");
		CHECK(Hygiene::ResolveValidCssMiiSaveSlot(1u, 17u, 42u) == 17u,
			"Live valid CSS Mii slot (<99) is preserved");
		CHECK(Hygiene::ResolveValidCssMiiSaveSlot(2u, 0xFFFFFFFFu, 42u) == 42u,
			"Remembered valid Mii slot is used when live CSS slot was cleared");
		CHECK(Hygiene::ResolveValidCssMiiSaveSlot(1u, 0xFFFFFFFFu, 0xFFFFFFFFu) == 0u,
			"Mii Brawler falls back to default SaveData slot 0");
		CHECK(Hygiene::ResolveValidCssMiiSaveSlot(2u, 0xFFFFFFFFu, 99u) == 1u,
			"Mii Swordfighter falls back to default SaveData slot 1");
		CHECK(Hygiene::ResolveValidCssMiiSaveSlot(3u, 120u, 0xFFFFFFFFu) == 2u,
			"Mii Gunner falls back to default SaveData slot 2 (never 0xFFFFFFFF)");
	}

	void TestSuite8_ForGloryReplayDirResolution()
	{
		const std::filesystem::path onlineDir = std::filesystem::path("C:/sandbox/online");
		const std::filesystem::path explicitDir = std::filesystem::path("D:/explicit/replays");

		CHECK(Hygiene::ResolveReplayDirectory(onlineDir, explicitDir, "E:/env/replays") == explicitDir,
			"Explicit replayDir takes top priority");
		CHECK(Hygiene::ResolveReplayDirectory(onlineDir, {}, "  \"E:/custom/slp_replays\"  ") ==
		      std::filesystem::path("E:/custom/slp_replays"),
			"FORGLORY_REPLAY_DIR overrides default <onlineDir>/replays and trims quotes/spaces");
		CHECK(Hygiene::ResolveReplayDirectory(onlineDir, {}, "") == (onlineDir / "replays"),
			"Empty FORGLORY_REPLAY_DIR falls back to <onlineDir>/replays");
		CHECK(Hygiene::ResolveReplayDirectory(onlineDir, {}, nullptr) == (onlineDir / "replays"),
			"Null FORGLORY_REPLAY_DIR falls back to <onlineDir>/replays");
		CHECK(Hygiene::ResolveReplayDirectory({}, {}, nullptr).empty(),
			"Empty onlineDir + null env yields empty path");
	}

	void TestSuite9_OnlineEventsJsonlSchemaAndProdZeroSpam()
	{
		std::error_code ec;
		const auto tmpRoot = std::filesystem::temp_directory_path(ec) / "cemu_zerobleed_events_test";
		std::filesystem::remove_all(tmpRoot, ec);
		std::filesystem::create_directories(tmpRoot, ec);

		// 1. Production mode (no --harness-port, no FORGLORY_EVENTS_JSONL) -> disabled, ZERO disk files!
		{
			Hygiene::OnlineEventLogger logger;
			logger.Configure(tmpRoot, /*harnessPortSet=*/false, nullptr);
			CHECK(!logger.IsEnabled(), "Prod mode leaves OnlineEventLogger disabled");
			logger.Emit("push_css", 10u, "CharacterSelectNormalScene", true, "local_css_idle", "{}");
			CHECK(!std::filesystem::exists(tmpRoot / "online-events.jsonl", ec),
				"Prod mode creates zero online-events.jsonl disk spam");
		}

		// 2. Explicit env disable ("0" / "false") suppresses even when harness port is set.
		{
			Hygiene::OnlineEventLogger logger;
			logger.Configure(tmpRoot, /*harnessPortSet=*/true, "0");
			CHECK(!logger.IsEnabled(), "FORGLORY_EVENTS_JSONL=0 disables event stream");
		}

		// 3. Enabled via --harness-port -> writes all 12 lifecycle events cleanly to <onlineDir>/online-events.jsonl.
		const std::array<const char*, 12> kEvents = {
			"menu_click",
			"css_lock",
			"s4cp_sync",
			"s4sk_match",
			"sss_enter",
			"sss_confirm",
			"match_result",
			"results_detach",
			"push_css",
			"quit_reason",
			"offline_scene_enter",
			"base_snapshot_capture",
		};
		{
			Hygiene::OnlineEventLogger logger;
			logger.Configure(tmpRoot, /*harnessPortSet=*/true, nullptr);
			CHECK(logger.IsEnabled(), "--harness-port enables OnlineEventLogger");
			CHECK(logger.OutputPath() == (tmpRoot / "online-events.jsonl"),
				"Default event stream writes to <onlineDir>/online-events.jsonl");

			uint64_t frame = 100u;
			for (const char* ev : kEvents)
			{
				const bool online = (std::string_view(ev) != "offline_scene_enter");
				const std::string fields =
					std::string("{\"tag\":") + Hygiene::JsonEscapeString("quote\"slash\\ctrl\n") + "}";
				logger.Emit(ev, frame++, "CharacterSelectNormalScene", online, "local_css_idle", fields);
			}
			logger.Shutdown();
		}

		std::ifstream in(tmpRoot / "online-events.jsonl");
		CHECK(in.is_open(), "online-events.jsonl exists after harness run");
		std::vector<std::string> lines;
		std::string line;
		while (std::getline(in, line))
		{
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			if (!line.empty())
				lines.push_back(line);
		}
		in.close();
		CHECK(lines.size() == kEvents.size(), "All 12 structured lifecycle events written as 12 JSONL lines");
		for (size_t i = 0u; i < lines.size() && i < kEvents.size(); ++i)
		{
			CHECK(Hygiene::ValidateJsonNestingDepth(lines[i], 16u), "Every JSONL line is balanced valid JSON");
			CHECK(lines[i].find(std::string("\"seq\":") + std::to_string(i + 1u)) != std::string::npos,
				"Monotonic seq field present");
			CHECK(lines[i].find("\"ts_ms\":") != std::string::npos, "ts_ms field present");
			CHECK(lines[i].find("\"boot_frame\":") != std::string::npos, "boot_frame field present");
			CHECK(lines[i].find(std::string("\"event\":\"") + kEvents[i] + "\"") != std::string::npos,
				"Exact event name present");
			CHECK(lines[i].find("\"scene\":\"CharacterSelectNormalScene\"") != std::string::npos,
				"scene field present");
			CHECK(lines[i].find("\"online_mode\":") != std::string::npos, "online_mode field present");
			CHECK(lines[i].find("\"state\":\"local_css_idle\"") != std::string::npos, "state field present");
			CHECK(lines[i].find("\"fields\":{\"tag\":\"quote\\\"slash\\\\ctrl\\n\"}") != std::string::npos,
				"Escaped fields JSON object present");
		}

		// 4. Custom file path via FORGLORY_EVENTS_JSONL.
		const auto customFile = tmpRoot / "custom_dir" / "trace.jsonl";
		{
			Hygiene::OnlineEventLogger logger;
			const std::string customStr = customFile.string();
			logger.Configure(tmpRoot, /*harnessPortSet=*/false, customStr.c_str());
			CHECK(logger.IsEnabled() && logger.OutputPath() == customFile,
				"FORGLORY_EVENTS_JSONL custom path creates parent dir and opens target file");
			logger.Emit("s4sk_match", 500u, "MeleeScene", true, "launching", "{\"matched\":true}");
			logger.Shutdown();
		}
		CHECK(std::filesystem::exists(customFile, ec), "Custom FORGLORY_EVENTS_JSONL file created");

		std::filesystem::remove_all(tmpRoot, ec);
	}
} // namespace

int main()
{
	TestSuite1_OnlineSessionBoundaryAndZeroBleed();
	TestSuite2_OfflineStageSwitchAndSaveDataPreservation();
	TestSuite3_LumenMcSetLabelBranchTrampoline();
	TestSuite4_FourteenVaTriggerHookDetector();
	TestSuite5_U1ColorPortsPlus0x4BCParity();
	TestSuite6_U3HandicapBufferAndModePolicy();
	TestSuite7_CelMiiPracticeSceneSlot();
	TestSuite8_ForGloryReplayDirResolution();
	TestSuite9_OnlineEventsJsonlSchemaAndProdZeroSpam();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "zerobleed_and_4xm_regression_test FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("zerobleed_and_4xm_regression_test PASSED (9/9 suites)\n");
	return 0;
}
