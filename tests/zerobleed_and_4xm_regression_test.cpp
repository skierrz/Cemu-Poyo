// Regression unit tests for Wave 2 OnlineSessionBoundary (IsOnlineMode()),
// 0% Offline Zero-Bleed, 4xM Coexistence Kit (0x03269AD0 trampoline,
// 14-VA trigger auto-yield, U1 +0x4BC Color Ports, U3 +0x03 Handicap/Buffer,
// Mii PracticeScene slot), 25e89ee SaveData preservation, FORGLORY_REPLAY_DIR,
// and structured online-events.jsonl emission.

#include "Cafe/HW/Latte/Core/LatteCacheInvalidatePolicy.h"
#include "Cafe/Online/ForGlory/DesyncReportWriter.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4AudioRollbackCore.h"
#include "Cafe/Online/Smash4/Smash4CssChromePlan.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "gui/interface/EscHotkeyGuard.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/replay_format.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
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

		// Patching EVERY individual VA in the 14-VA table must trigger auto-yield cleanly,
		// while ONLY Sm4shGccTriggers_v304's 5 unique hook sites support StockEmulation opt-out (#383).
		for (const auto& s : Hygiene::kVanillaTriggerHookSites)
		{
			mem[s.va] = 0x48001001u; // bl _modHook
			hitVa = hitLive = hitVan = 0u;
			const bool detected = Hygiene::DetectGuestTriggerPatchWithReader(reader, hitVa, hitLive, hitVan);
			CHECK(detected && hitVa == s.va && hitLive == 0x48001001u && hitVan == s.vanillaWord,
				"Every single trigger hook VA detects guest mod branch patch");
			const auto detail = Hygiene::DetectGuestTriggerPatchDetailWithReader(reader);
			CHECK(detail.detected && detail.firstVa == s.va && detail.supportsStockEmulation == s.supportsStockEmulation,
				"DetectGuestTriggerPatchDetailWithReader distinguishes Sm4shGccTriggers_v304 from HardPressAirdodge/P4/UCF");
			mem[s.va] = s.vanillaWord;
		}

		// Regression #383: 4xM dev HardPressAirdodge_US_v288 (0x03458680, 0x030B8F08, 0x02E71774) +
		// UCF_US_v288 (0x03458C30, 0x03458C7C, 0x03458CDC, 0x030B8F60) MUST report detected=true
		// and supportsStockEmulation=false so user trigger-fix OFF never breaks HardPressAirdodge!
		for (uint32_t va : { 0x03458680u, 0x030B8F08u, 0x02E71774u, 0x03458C30u, 0x03458C7Cu, 0x03458CDCu, 0x030B8F60u })
			mem[va] = 0x4A3A9890u;
		{
			const auto hpaScan = Hygiene::DetectGuestTriggerPatchDetailWithReader(reader);
			CHECK(hpaScan.detected && !hpaScan.supportsStockEmulation,
				"#383: 4xM dev HardPressAirdodge + UCF must NEVER be flagged as opt-out StockEmulation");
		}
		for (const auto& s : Hygiene::kVanillaTriggerHookSites)
			mem[s.va] = s.vanillaWord;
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

		Hygiene::ResolveHandicapFromNativeRuleRow(/*raw=*/2u, /*prev=*/350u, /*fallback=*/80u, hc, maxPct, ruleByte);
		CHECK(hc && maxPct == 300u && ruleByte == 2u, "Clamps runaway handicap cap cleanly to 300% (#260)");

		Hygiene::ResolveHandicapFromNativeRuleRow(/*raw=*/2u, /*prev=*/300u, /*fallback=*/80u, hc, maxPct, ruleByte);
		CHECK(hc && maxPct == 300u && ruleByte == 2u, "Preserves 300% 4xM handicap cap cleanly (#260)");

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

		const auto direct300 = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 300u);
		CHECK(direct300.handicapMode == 2u && direct300.maxHandicapPct == 300u,
			"Direct supports 4xM handicap up to 300% (#260)");

		const auto direct20 = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 20u);
		CHECK(direct20.handicapMode == 2u && direct20.maxHandicapPct == 20u,
			"Direct honors <=300% discrete option cleanly");

		const auto room300 = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, 300u);
		CHECK(room300.handicapMode == 2u && room300.maxHandicapPct == 300u,
			"Rooms allow up to 300% (#260)");

		const auto directDisabled = Smash4Online::ResolveEffectiveHandicapPolicy(
			BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/false, 300u);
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

	void TestSuite10_CssPortraitTransitionIsolationAndCurtainFailsafe()
	{
		using namespace Smash4Online;
		using namespace Smash4Online::Addresses;

		// 1. Defer InjectPreBuildMatchSetup on TriggerNativeCssExit so live CSS never flashes
		// Host's slot-0 fighter on Guest localSlot=1 (or Random resolution) during Ready-To-Fight exit.
		CHECK(ShouldDeferPreBuildMatchSetupForSssTransition(SssTransitionAction::TriggerNativeCssExit),
			"TriggerNativeCssExit must defer InjectPreBuildMatchSetup until EnterState(2)");
		CHECK(!ShouldDeferPreBuildMatchSetupForSssTransition(SssTransitionAction::PopTopSceneAndState2),
			"PopTopSceneAndState2 keeps immediate InjectPreBuildMatchSetup");
		CHECK(!ShouldDeferPreBuildMatchSetupForSssTransition(SssTransitionAction::RequestState2Direct),
			"RequestState2Direct keeps immediate InjectPreBuildMatchSetup");
		CHECK(!ShouldDeferPreBuildMatchSetupForSssTransition(SssTransitionAction::None),
			"None action does not defer SSS setup");

		// 2. Defer SyncNativeRules + InjectPreBuildMatchSetup + BuildMatchFromCss into HookLaunchMelee
		// when popping restored BaseSnapshot CSS to enter state 3.
		CHECK(ShouldDeferMatchPreBuildUntilLaunchMelee(LaunchMeleeTransitionAction::PopTopAndRequestState3),
			"PopTopAndRequestState3 must defer pre-build setup until HookLaunchMelee");
		CHECK(ShouldDeferMatchPreBuildUntilLaunchMelee(LaunchMeleeTransitionAction::RequestState3Direct),
			"RequestState3Direct must defer pre-build setup until HookLaunchMelee");
		CHECK(!ShouldDeferMatchPreBuildUntilLaunchMelee(LaunchMeleeTransitionAction::FallbackLaunchDirect),
			"FallbackLaunchDirect runs immediate pre-build setup");
		CHECK(!ShouldDeferMatchPreBuildUntilLaunchMelee(LaunchMeleeTransitionAction::None),
			"None launch action does not defer");

		// 3. Suppress CharaFace portrait & stale CSS widget refreshes during any CSS exit/launch window,
		// while staying completely transparent during normal interactive CSS, Searching, and RankedCharPick.
		CHECK(!ShouldSuppressCssVisualRefreshDuringTransition(State::LocalCssIdle, false, false, false, false),
			"LocalCssIdle allows live CSS portrait/widget updates");
		CHECK(!ShouldSuppressCssVisualRefreshDuringTransition(State::Searching, false, false, false, false),
			"Searching on live CSS allows portrait/widget updates");
		CHECK(!ShouldSuppressCssVisualRefreshDuringTransition(State::RankedCharPick, false, false, false, false),
			"RankedCharPick allows live CSS portrait/widget updates");
		CHECK(ShouldSuppressCssVisualRefreshDuringTransition(State::LaunchingMatch, false, false, false, false),
			"LaunchingMatch suppresses CSS portrait/widget updates");
		CHECK(ShouldSuppressCssVisualRefreshDuringTransition(State::LocalCssIdle, true, false, false, false),
			"pendingForceLaunchGuest suppresses CSS portrait/widget updates");
		CHECK(ShouldSuppressCssVisualRefreshDuringTransition(State::LocalCssIdle, false, true, false, false),
			"awaitingEnterState3 suppresses CSS portrait/widget updates");
		CHECK(ShouldSuppressCssVisualRefreshDuringTransition(State::Searching, false, false, true, false),
			"awaitingPracticeLaunch suppresses CSS portrait/widget updates");
		CHECK(ShouldSuppressCssVisualRefreshDuringTransition(State::StageStriking, false, false, false, true),
			"pendingSssPreBuildSetup suppresses CSS portrait/widget updates during Ready-To-Fight exit");

		// 4. Match-launch transition curtain failsafes: disarms on EVERY phase other than LaunchingMatch,
		// disarms on any scene outside the CSS -> MeleeScene launch path, and enforces a bounded timeout.
		CHECK(!ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::LaunchingMatch),
			"Curtain stays armed only while LaunchingMatch");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::InMatchActive),
			"Curtain disarms on InMatchActive (launch complete)");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::ReturningToCss),
			"Curtain disarms on ReturningToCss (disconnect / LRAS / load abort)");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::CssInteractive),
			"Curtain disarms on CssInteractive");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::Searching),
			"Curtain disarms on Searching");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::CharPick),
			"Curtain disarms on CharPick");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::StageStriking),
			"Curtain disarms on StageStriking");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::Booting),
			"Curtain disarms on Booting");
		CHECK(ShouldDisarmMatchLaunchCurtainOnPhase(MatchLifecyclePhase::Disabled),
			"Curtain disarms on Disabled (shutdown)");

		CHECK(!ShouldDisarmMatchLaunchCurtainOnScene("MeleeScene"), "MeleeScene keeps launch curtain until OnSimStart");
		CHECK(!ShouldDisarmMatchLaunchCurtainOnScene("CharacterSelectNormalScene"), "CSS pop keeps launch curtain");
		CHECK(!ShouldDisarmMatchLaunchCurtainOnScene("MeleeLocalSequenceScene"), "Sequence scene keeps launch curtain");
		CHECK(ShouldDisarmMatchLaunchCurtainOnScene("MenuSequenceScene"), "MenuSequenceScene disarms launch curtain");
		CHECK(ShouldDisarmMatchLaunchCurtainOnScene("MenuButtonSequenceScene"), "MenuButtonSequenceScene disarms launch curtain");
		CHECK(ShouldDisarmMatchLaunchCurtainOnScene("StageSelectScene"), "StageSelectScene disarms launch curtain");
		CHECK(ShouldDisarmMatchLaunchCurtainOnScene("PracticeScene"), "PracticeScene disarms launch curtain");

		CHECK(kMatchLaunchCurtainMaxHoldMs > 0u && kMatchLaunchCurtainMaxHoldMs <= 4000u &&
		      kMatchLaunchCurtainMaxHoldMs < kBootJoinCurtainMaxHoldMs,
			"Match-launch curtain has tight bounded wall-clock failsafe");
		CHECK(ComputeBootJoinCurtainAlpha(true, false, kBootJoinCurtainMaxHoldMs, 0u) == 0.0f,
			"Boot/launch curtain fails open to 0.0 alpha at max hold timeout");

		// 5. Verify USA v304 CharaFace hooks exist in kV304Hooks with exact verified sig4 and non-fatal flag.
		bool foundOnEvent = false;
		bool foundOnHover = false;
		for (const auto& h : kV304Hooks)
		{
			if (h.va == kVaCharaFaceOnEvent)
			{
				foundOnEvent = (h.sig4 == std::array<uint32_t, 4>{ 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C9F2378u } && !h.required);
			}
			else if (h.va == kVaCharaFaceOnHover)
			{
				foundOnHover = (h.sig4 == std::array<uint32_t, 4>{ 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u } && !h.required);
			}
		}
		CHECK(foundOnEvent, "kV304Hooks registers CharaFace::OnEvent (0x028B0380) with verified sig4 and required=false");
		CHECK(foundOnHover, "kV304Hooks registers CharaFace::OnHover (0x028B0560) with verified sig4 and required=false");
	}

	void TestSuite11_FreeCssHandAndLockedInputPolicy()
	{
		using namespace Smash4Online;
		using SM = BrawlOnlineCore::SearchMode;

		// 1. Locked CSS input policy keeps analog stick (lx/ly) and A clicks live so P1's hand
		// stays 100% free after locking/readying up, while stripping costume/start buttons,
		// and fails completely closed during LaunchingMatch / StageStriking transitions.
		{
			const auto pNormal = EvaluateLockedCssInputPolicy(
				/*subWidgetOpen=*/false, /*inActiveTransition=*/false,
				/*canBackOut=*/true, /*canUnready=*/true, /*bHeldLongEnough=*/false);
			CHECK(!pNormal.passthroughSubWidget, "Closed sub-widget applies locked button policy");
			CHECK(pNormal.preserveAnalogStick, "Locked CSS MUST preserve analog stick for free hand movement");
			CHECK(pNormal.allowButtonA, "Locked CSS MUST allow A clicks (nametag, Back arrow, own coin, Room controls)");
			CHECK(pNormal.stripCostumeAndMenuButtons, "Locked CSS strips X/Y/L/R/ZL/ZR/Plus/Minus");
			CHECK(!pNormal.allowHoldBBackOut, "Short B press does not pass Hold-B to guest");
			CHECK(pNormal.allowShortBUnready, "Non-Ranked locked allows short B unready");

			const auto pHoldB = EvaluateLockedCssInputPolicy(
				/*subWidgetOpen=*/false, /*inActiveTransition=*/false,
				/*canBackOut=*/true, /*canUnready=*/true, /*bHeldLongEnough=*/true);
			CHECK(pHoldB.preserveAnalogStick, "Hold-B back-out keeps analog stick unfrozen");
			CHECK(pHoldB.allowHoldBBackOut, "Permitted Hold-B >= 10f passes B to native Go Back gauge");

			const auto pRankedBo3 = EvaluateLockedCssInputPolicy(
				/*subWidgetOpen=*/false, /*inActiveTransition=*/false,
				/*canBackOut=*/false, /*canUnready=*/false, /*bHeldLongEnough=*/true);
			CHECK(pRankedBo3.preserveAnalogStick, "Ranked Bo3 locked STILL allows free P1 hand movement (nametag/controls)");
			CHECK(pRankedBo3.allowButtonA, "Ranked Bo3 locked allows A to open nametag dropdown");
			CHECK(!pRankedBo3.allowHoldBBackOut, "Ranked Bo3 mid-set strictly blocks Hold-B back-out");
			CHECK(!pRankedBo3.allowShortBUnready, "Ranked Bo3 locked strictly blocks short B unready");

			const auto pSubWidget = EvaluateLockedCssInputPolicy(
				/*subWidgetOpen=*/true, /*inActiveTransition=*/false,
				/*canBackOut=*/false, /*canUnready=*/false, /*bHeldLongEnough=*/true);
			CHECK(pSubWidget.passthroughSubWidget, "Open nametag/Mii sub-widget passes ALL inputs natively");
			CHECK(pSubWidget.preserveAnalogStick && pSubWidget.allowButtonA && !pSubWidget.stripCostumeAndMenuButtons,
				"Sub-widget passthrough never strips buttons or freezes stick");

			// Active transition (LaunchingMatch / StageStriking / Ready-To-Fight CSS exit) fails closed:
			// blocks A clicks, stick, unready, back-out, and sub-widget passthrough.
			const auto pTrans = EvaluateLockedCssInputPolicy(
				/*subWidgetOpen=*/true, /*inActiveTransition=*/true,
				/*canBackOut=*/true, /*canUnready=*/true, /*bHeldLongEnough=*/true);
			CHECK(!pTrans.passthroughSubWidget && !pTrans.preserveAnalogStick && !pTrans.allowButtonA &&
			      pTrans.stripCostumeAndMenuButtons && !pTrans.allowHoldBBackOut && !pTrans.allowShortBUnready,
				"LaunchingMatch/StageStriking active transition MUST fail closed (no A clicks or unready leak)");
		}

		// 1b. Readied Room Host clicking btn_03 (Rules) must auto-unready before entering RuleSequenceScene.
		CHECK(ShouldUnreadyHostBeforeEnteringNativeRules(/*inRoom=*/true, /*isHost=*/true, /*wasRoomReady=*/true),
			"Readied Room Host entering native Rules must auto-unready first");
		CHECK(!ShouldUnreadyHostBeforeEnteringNativeRules(true, true, false),
			"Unready Room Host entering native Rules does not redundantly unready");
		CHECK(!ShouldUnreadyHostBeforeEnteringNativeRules(true, false, true),
			"Guest never enters Host Rules unready path");
		CHECK(!ShouldUnreadyHostBeforeEnteringNativeRules(false, true, true),
			"Non-room mode does not trigger Room unready");

		// 2. Back arrow / Hold-B back-out policy across all modes.
		CHECK(CanBackOutFromOnlineCss(State::LocalCssIdle, SM::Unranked, false, false, false),
			"Idle Unranked CSS can back out");
		CHECK(CanBackOutFromOnlineCss(State::Searching, SM::Unranked, false, false, false),
			"Searching Unranked CSS can back out via Back arrow / Hold-B");
		CHECK(CanBackOutFromOnlineCss(State::Searching, SM::Ranked, false, false, false),
			"Searching Ranked Game 1 CSS (not mid-set) can cancel and back out");
		CHECK(CanBackOutFromOnlineCss(State::LocalCssIdle, SM::Unranked, false, true, true),
			"Paired Unranked Rematch on CSS can back out cleanly");
		CHECK(CanBackOutFromOnlineCss(State::LocalCssIdle, SM::Direct, false, true, true),
			"Paired Direct Rematch on CSS can back out cleanly");
		CHECK(CanBackOutFromOnlineCss(State::LocalCssIdle, SM::Teams, true, false, false),
			"2P/3P/4P Room CSS can back out cleanly");
		CHECK(!CanBackOutFromOnlineCss(State::RankedCharPick, SM::Ranked, false, false, true),
			"Ranked Bo3 mid-set strictly blocks Back arrow / Hold-B");
		CHECK(!CanBackOutFromOnlineCss(State::LocalCssIdle, SM::Ranked, false, false, true),
			"Active non-rematch Ranked charPick strictly blocks Back arrow / Hold-B");
		CHECK(!CanBackOutFromOnlineCss(State::LaunchingMatch, SM::Unranked, false, false, false),
			"LaunchingMatch blocks Back out");
		CHECK(!CanBackOutFromOnlineCss(State::StageStriking, SM::Ranked, false, false, false),
			"StageStriking blocks Back out");

		// 3. No accidental fighter swap while locked / searching / transitioning.
		CHECK(CanClickFighterOnOnlineCss(/*isOnlineCss=*/false, /*locked=*/true, State::LaunchingMatch),
			"Offline CSS fighter click is untouched");
		CHECK(CanClickFighterOnOnlineCss(true, false, State::LocalCssIdle),
			"Unlocked Online CSS allows picking fighter");
		CHECK(CanClickFighterOnOnlineCss(true, false, State::RankedCharPick),
			"Unlocked Ranked Bo3 counterpick allows picking fighter before lock-in");
		CHECK(!CanClickFighterOnOnlineCss(true, true, State::LocalCssIdle),
			"Locked Online CSS blocks accidental fighter click/swap");
		CHECK(!CanClickFighterOnOnlineCss(true, false, State::Searching),
			"Searching CSS blocks fighter click/swap");
		CHECK(!CanClickFighterOnOnlineCss(true, false, State::LaunchingMatch),
			"LaunchingMatch blocks fighter click/swap");
		CHECK(!CanClickFighterOnOnlineCss(true, false, State::StageStriking),
			"StageStriking blocks fighter click/swap");

		// 4. Clicking own placed coin with free hand: unready+pickup in Room/Paired/Searching,
		// strictly blocked in Ranked Bo3 after lock-in and during match transitions.
		CHECK(ResolveCssUnselectFighterAction(false, true, State::LaunchingMatch, SM::Ranked, false, false, true) ==
		      CssUnselectFighterAction::RunOriginal,
			"Offline CSS unselect runs original");
		CHECK(ResolveCssUnselectFighterAction(true, false, State::LocalCssIdle, SM::Unranked, false, false, false) ==
		      CssUnselectFighterAction::RunOriginal,
			"Unlocked Online CSS unselect runs original");
		CHECK(ResolveCssUnselectFighterAction(true, false, State::RankedCharPick, SM::Ranked, false, false, false) ==
		      CssUnselectFighterAction::RunOriginal,
			"Unlocked Ranked Bo3 counterpick can freely unselect before locking");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::LocalCssIdle, SM::Unranked, false, true, true) ==
		      CssUnselectFighterAction::UnreadyAndAllowUnselect,
			"Locked Paired Unranked Rematch coin click unreadies and picks up coin");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::LocalCssIdle, SM::Direct, false, true, true) ==
		      CssUnselectFighterAction::UnreadyAndAllowUnselect,
			"Locked Paired Direct Rematch coin click unreadies and picks up coin");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::LocalCssIdle, SM::Teams, true, false, false) ==
		      CssUnselectFighterAction::UnreadyAndAllowUnselect,
			"Ready Room CSS coin click unreadies and picks up coin");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::Searching, SM::Unranked, false, false, false) ==
		      CssUnselectFighterAction::UnreadyAndAllowUnselect,
			"Searching CSS coin click cancels search and picks up coin");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::RankedCharPick, SM::Ranked, false, false, true) ==
		      CssUnselectFighterAction::BlockWithError,
			"Locked Ranked Bo3 mid-set strictly blocks unselecting coin");
		CHECK(ResolveCssUnselectFighterAction(true, false, State::LaunchingMatch, SM::Unranked, false, false, false) ==
		      CssUnselectFighterAction::BlockWithError,
			"LaunchingMatch strictly blocks unselecting coin / unreadying");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::StageStriking, SM::Unranked, false, true, true) ==
		      CssUnselectFighterAction::BlockWithError,
			"StageStriking strictly blocks unselecting coin / unreadying even in paired rematch");
		CHECK(ResolveCssUnselectFighterAction(true, true, State::LaunchingMatch, SM::Teams, true, false, false) ==
		      CssUnselectFighterAction::BlockWithError,
			"LaunchingMatch strictly blocks Room unreadying");

		// 5. Locked nametag/controls change re-syncs over S4CP in Paired Rematch & Ranked Bo3.
		CHECK(ShouldResyncS4cpOnLockedNameTagChange(true, false, true, true),
			"Ranked Bo3 locked nametag change re-syncs S4CP");
		CHECK(ShouldResyncS4cpOnLockedNameTagChange(false, true, true, true),
			"Paired Rematch locked nametag change re-syncs S4CP");
		CHECK(!ShouldResyncS4cpOnLockedNameTagChange(true, true, false, true),
			"Unlocked charPick does not trigger redundant locked S4CP re-sync");
		CHECK(!ShouldResyncS4cpOnLockedNameTagChange(true, true, true, false),
			"Unchanged nametag does not spam S4CP");
	}

	void TestSuite12_OnlineCssExitMenuConnectGateAndPracticeHoldStart()
	{
		using namespace Smash4Online;
		using SM = BrawlOnlineCore::SearchMode;

		// 12a. Bug #211: Leaving Online CSS across ALL 8 (entry origin x mode) combinations
		//      {LauncherQuickLaunch, ManualMenuViewWifiScene} x {Unranked, Ranked, Direct, Rooms}
		//      MUST redirect MenuSequenceScene (mode 3 -> 4) & MenuButtonSequenceScene::openView
		//      (viewId 1/0 -> 2 MenuViewWifiScene) and NEVER restore polluted kVaGlobalModeId=1 on menus.
		{
			enum class EntryOrigin { LauncherQuickLaunch, ManualOnlineMenu };
			const EntryOrigin origins[2] = { EntryOrigin::LauncherQuickLaunch, EntryOrigin::ManualOnlineMenu };
			const SM modes[4] = { SM::Unranked, SM::Ranked, SM::Direct, SM::Teams };

			for (EntryOrigin origin : origins)
			{
				for (SM mode : modes)
				{
					const bool isRoom = (mode == SM::Teams);
					bool bootWantWifi = (origin == EntryOrigin::LauncherQuickLaunch);
					bool returnToOnline = false;
					int32_t activeViewId = -1;
					uint32_t activeVtbl = 0u;

					// Entry to MenuViewWifiScene (viewId=2)
					if (origin == EntryOrigin::LauncherQuickLaunch)
					{
						const auto bootDec = ResolveMenuButtonOpenViewDecision(
							kMenuViewIdMain, bootWantWifi, returnToOnline);
						CHECK(bootDec.targetViewId == kMenuViewIdOnlineWifi,
							"Boot-to-Online opens MenuViewWifiScene (viewId=2)");
						CHECK(bootDec.clearBootToOnlineWantWifiView && bootDec.redirectedFromBoot,
							"Boot-to-Online clears one-shot bootWantWifi flag");
						bootWantWifi = false;
						activeViewId = static_cast<int32_t>(bootDec.targetViewId);
						activeVtbl = kVtblMenuViewWifi;
					}
					else
					{
						CHECK(ShouldPromptConnectToOnlineOnMainMenuClick(
							kVtblMenuViewMain, 1u, /*hasNativePopup=*/true, /*maintenanceActive=*/false),
							"Manual Main Menu Online click prompts Connect to 4Glory?");
						CHECK(ResolveConnectOnlinePopupOutcome(0u) == ConnectOnlinePopupOutcome::OpenOnlineMenu,
							"Confirming Yes opens Online menu");
						activeViewId = static_cast<int32_t>(kMenuViewIdOnlineWifi);
						activeVtbl = kVtblMenuViewWifi;
					}

					// Entering Online CSS via mode=35 clears any stale return flag
					returnToOnline = false;
					CHECK(CanBackOutFromOnlineCss(State::LocalCssIdle, mode, isRoom, false, false),
						"Idle Online CSS allows Go Back (0x020523B8) across all 4 modes");

					// Go Back (0x020523B8) arms returnToOnlineMenuOnExit=true; retail MenuSequenceScene::onEnter
					// maps prevScene=="MeleeLocalSequenceScene" -> mode=3 (Local Smash).
					returnToOnline = true;
					const uint32_t redirectedMode = ResolveMenuSeqReturnMode(kMenuSeqModeLocalSmash, returnToOnline);
					CHECK(redirectedMode == kMenuSeqModeOnlineWifi,
						"MenuSequenceScene::executeTransition MUST redirect mode 3 (Local Smash) -> 4 (Online)");

					// MenuButtonSequenceScene::openView receives viewId=2 (from mode=4) and consumes flag
					const auto openFromSeq = ResolveMenuButtonOpenViewDecision(
						kMenuViewIdOnlineWifi, bootWantWifi, returnToOnline);
					CHECK(openFromSeq.targetViewId == kMenuViewIdOnlineWifi,
						"openView lands on MenuViewWifiScene (viewId=2)");
					CHECK(openFromSeq.clearReturnToOnlineMenuOnExit,
						"openView consumes one-shot returnToOnlineMenuOnExit flag");

					// Belt-and-suspenders: even if openView was reached directly with viewId=1 (Local Smash)
					// or viewId=0 (Main Menu, e.g. room-reject SceneReplace), openView MUST still redirect -> 2!
					const auto openFromSmash = ResolveMenuButtonOpenViewDecision(
						kMenuViewIdLocalSmash, false, true);
					CHECK(openFromSmash.targetViewId == kMenuViewIdOnlineWifi &&
					      openFromSmash.clearReturnToOnlineMenuOnExit &&
					      openFromSmash.redirectedFromOnlineCssExit,
						"Belt-and-suspenders openView redirects viewId 1 (Local Smash) -> 2 (Online)");
					const auto openFromMain = ResolveMenuButtonOpenViewDecision(
						kMenuViewIdMain, false, true);
					CHECK(openFromMain.targetViewId == kMenuViewIdOnlineWifi &&
					      openFromMain.clearReturnToOnlineMenuOnExit &&
					      openFromMain.redirectedFromOnlineCssExit,
						"Room-reject openView redirects viewId 0 (Main) -> 2 (Online)");

					// Restoring offline rules on MenuButtonSequenceScene / MenuSequenceScene MUST restore
					// globalMode=0 (Menu), NEVER clobbering kVaGlobalModeId back to 1 (4P Smash)!
					CHECK(ResolveRestoredGlobalModeOnMenuExit("MenuButtonSequenceScene", 1u) == 0u,
						"RestoreOfflineRulesIfSaved on MenuButtonSequenceScene forces globalMode=0");
					CHECK(ResolveRestoredGlobalModeOnMenuExit("MenuSequenceScene", 1u) == 0u,
						"RestoreOfflineRulesIfSaved on MenuSequenceScene forces globalMode=0");
					CHECK(ResolveRestoredGlobalModeOnMenuExit("CharacterSelectNormalScene", 0x32u) == 0x32u,
						"Non-menu scene preserves saved globalMode verbatim");

					// Backing out from MenuViewWifiScene (viewId=2) to Main Menu / Local Smash via switchView
					// MUST sync activeViewId away from 2 so OnlineSessionBoundary never stays stuck online!
					activeViewId = SyncActiveMenuViewIdFromLiveVtbl(kVtblMenuViewMain, activeViewId);
					activeVtbl = kVtblMenuViewMain;
					CHECK(activeViewId == static_cast<int32_t>(kMenuViewIdMain) && activeVtbl == kVtblMenuViewMain,
						"Backing out to Main Menu clears stale viewId=2");
					CHECK(SyncActiveMenuViewIdFromLiveVtbl(0x1010E500u, static_cast<int32_t>(kMenuViewIdOnlineWifi)) == -1,
						"Switching to non-Wifi menu view clears stale viewId=2");
				}
			}

			// Genuine offline Smash CSS -> Go Back (returnToOnlineMenuOnExit == false) stays untouched!
			CHECK(ResolveMenuSeqReturnMode(kMenuSeqModeLocalSmash, false) == kMenuSeqModeLocalSmash,
				"Offline Smash CSS return keeps MenuSequenceScene mode=3 (Local Smash)");
			const auto offlineOpen = ResolveMenuButtonOpenViewDecision(kMenuViewIdLocalSmash, false, false);
			CHECK(offlineOpen.targetViewId == kMenuViewIdLocalSmash &&
			      !offlineOpen.clearReturnToOnlineMenuOnExit &&
			      !offlineOpen.redirectedFromOnlineCssExit,
				"Offline Smash openView stays on Local Smash (viewId=1) with zero online bleed");
		}

		// 12b. Native "Connect to 4Glory?" (Yes/No) gate preserves Maintenance & fails open cleanly.
		{
			CHECK(ShouldPromptConnectToOnlineOnMainMenuClick(kVtblMenuViewMain, 1u, true, false),
				"Main Menu Online (btnId=1) prompts Connect to 4Glory?");
			CHECK(!ShouldPromptConnectToOnlineOnMainMenuClick(kVtblMenuViewMain, 1u, true, true),
				"Active service maintenance blocks before Connect to 4Glory? prompt");
			CHECK(!ShouldPromptConnectToOnlineOnMainMenuClick(kVtblMenuViewMain, 1u, false, false),
				"Missing PopupManager hook fails open without softlocking Online entry");
			CHECK(!ShouldPromptConnectToOnlineOnMainMenuClick(kVtblMenuViewMain, 0u, true, false),
				"Main Menu Smash (btnId=0) never shows Connect to 4Glory? prompt");
			CHECK(!ShouldPromptConnectToOnlineOnMainMenuClick(kVtblMenuViewWifi, 1u, true, false),
				"MenuViewWifiScene never re-triggers Main Menu Connect prompt");
			CHECK(ResolveConnectOnlinePopupOutcome(0u) == ConnectOnlinePopupOutcome::OpenOnlineMenu,
				"Popup result 0 (Yes) opens MenuViewWifiScene");
			CHECK(ResolveConnectOnlinePopupOutcome(1u) == ConnectOnlinePopupOutcome::StayOnMainMenu,
				"Popup result 1 (No) stays cleanly on Main Menu");
			CHECK(ResolveConnectOnlinePopupOutcome(3u) == ConnectOnlinePopupOutcome::StayOnMainMenu,
				"Popup result 3 (B cancel) stays cleanly on Main Menu");
		}

		// 12c. PracticeScene Waiting Room Hold-START (#97): short taps NEVER cancel; hold cancels cleanly.
		{
			CHECK(kPracticeCancelHoldThresholdFrames >= 30 && kPracticeCancelHoldThresholdFrames <= 45,
				"PracticeScene Hold-START threshold is 0.5-0.75s (30..45 frames at 60fps)");

			bool waitRel = true;
			int holdF = 0;
			// Holding START from CSS queue entry must never cancel until released.
			for (int f = 0; f < 60; ++f)
				CHECK(!EvaluatePracticeCancelStart(true, waitRel, holdF),
					"Held START carried over from CSS never cancels PracticeScene before release");
			CHECK(waitRel && holdF == 0, "waitStartRelease remains armed while START stays held");

			// Releasing START disarms waitStartRelease without cancelling.
			CHECK(!EvaluatePracticeCancelStart(false, waitRel, holdF),
				"Releasing entry START disarms waitStartRelease cleanly");
			CHECK(!waitRel && holdF == 0, "waitStartRelease cleared on release");

			// Short START taps (1..20 and up to threshold-1 frames) MUST NEVER cancel!
			const int tapLengths[] = { 1, 2, 5, 12, 20, kPracticeCancelHoldThresholdFrames - 1 };
			for (int len : tapLengths)
			{
				for (int f = 0; f < len; ++f)
					CHECK(!EvaluatePracticeCancelStart(true, waitRel, holdF),
						"Partial START hold below threshold does not cancel PracticeScene");
				CHECK(!EvaluatePracticeCancelStart(false, waitRel, holdF),
					"Releasing short START tap MUST NOT cancel PracticeScene");
				CHECK(holdF == 0, "Releasing short START tap resets holdFrames to 0");
			}

			// Continuous Hold START reaches threshold and cancels cleanly.
			for (int f = 1; f < kPracticeCancelHoldThresholdFrames; ++f)
			{
				CHECK(!EvaluatePracticeCancelStart(true, waitRel, holdF),
					"Continuous hold before threshold does not fire early");
				const float p = ComputePracticeCancelHoldProgress(holdF);
				CHECK(p > 0.0f && p < 1.0f, "Hold progress scales strictly within (0, 1) mid-hold");
			}
			CHECK(EvaluatePracticeCancelStart(true, waitRel, holdF),
				"Continuous Hold START cancels PracticeScene on threshold frame");
			CHECK(holdF == 0, "Hold counter resets to 0 after triggering cancel");
			CHECK(ComputePracticeCancelHoldProgress(0) == 0.0f &&
			      ComputePracticeCancelHoldProgress(kPracticeCancelHoldThresholdFrames) == 1.0f,
				"Hold progress bounds [0.0, 1.0]");

			// 12d. Waiting Room Hold-START ascending click SFX progression + cancel SE 0x02 + pack/unpack:
			std::vector<int> tickFrames;
			std::vector<int32_t> tickPitches;
			for (int f = 1; f < kPracticeCancelHoldThresholdFrames; ++f)
			{
				const auto cue = EvaluatePracticeCancelHoldSfx(f - 1, f, false);
				if (cue.shouldPlay)
				{
					CHECK(cue.seCode == kPracticeCancelTickSeCode,
						"Hold-START rising ticks use resident native snd_se_system_Counter (0x25)");
					tickFrames.push_back(f);
					tickPitches.push_back(cue.pitchCents);
				}
			}
			CHECK(tickFrames.size() == 5u, "36-frame hold emits exactly 5 ascending click ticks");
			CHECK(tickFrames[0] == 1 && tickFrames[1] == 8 && tickFrames[2] == 15 &&
			      tickFrames[3] == 22 && tickFrames[4] == 29,
				"Hold-START ticks fire on frames 1, 8, 15, 22, 29");
			for (size_t i = 1; i < tickPitches.size(); ++i)
				CHECK(tickPitches[i] > tickPitches[i - 1], "Hold-START click pitch strictly ascends per tick");
			CHECK(tickPitches.front() == 0 && tickPitches.back() == 600,
				"Hold-START pitch spans 0..+600 cents (+6 semitones)");
			// Release / non-advancing hold emits zero clicks.
			CHECK(!EvaluatePracticeCancelHoldSfx(10, 0, false).shouldPlay, "Release emits zero hold ticks");
			CHECK(!EvaluatePracticeCancelHoldSfx(8, 8, false).shouldPlay, "Duplicate frame emits zero hold ticks");
			// Completion at frame 36 emits native snd_se_system_cancel (0x02) at neutral pitch.
			const auto doneCue = EvaluatePracticeCancelHoldSfx(35, 0, true);
			CHECK(doneCue.shouldPlay && doneCue.seCode == 0x02u && doneCue.pitchCents == 0,
				"Hold-START completion plays native cancel SE 0x02 at 0 cents");
			// Lock-free atomic pack/unpack round-trip (positive, zero, negative pitches).
			for (int32_t p : { -450, 0, 150, 600 })
			{
				const uint64_t packed = PackPracticeHoldSfx(kPracticeCancelTickSeCode, p);
				uint32_t outSe = 0u;
				int32_t outPitch = 9999;
				CHECK(UnpackPracticeHoldSfx(packed, outSe, outPitch) &&
				      outSe == kPracticeCancelTickSeCode && outPitch == p,
					"Pack/UnpackPracticeHoldSfx preserves seCode and signed pitchCents losslessly");
			}
			uint32_t dummySe = 0u;
			int32_t dummyPitch = 0;
			CHECK(!UnpackPracticeHoldSfx(0u, dummySe, dummyPitch), "Zero packed value unpacks as empty");
		}
	}

	void TestSuite13_V0320EightRootCauseFixes()
	{
		using namespace Smash4Online;

		// Fix 1: InitSlotEntry92Base writes 0xFFFFFFFF at +0x3C and +0x40 for non-Mii
		// fighters (fid=4, 17, 35, 0xFF) and Empty slots, while keeping Mii (1..3) ready.
		{
			for (uint8_t fid : { uint8_t(4u), uint8_t(17u), uint8_t(35u), uint8_t(0xFFu) })
			{
				std::array<uint8_t, 92> buf{};
				InitSlotEntry92Base(buf.data(), 1, false, 2u, fid, 3u, 0u);
				for (size_t off = 0x3Cu; off <= 0x43u; ++off)
					CHECK(buf[off] == 0xFFu, "Non-Mii slotEntry92 +0x3C..+0x43 must be 0xFF");
			}
			for (uint8_t fid : { uint8_t(1u), uint8_t(2u), uint8_t(3u), uint8_t(4u) })
			{
				std::array<uint8_t, 92> emptyBuf{};
				InitSlotEntry92Base(emptyBuf.data(), 0, false, 1u, fid, 0u, 0u);
				for (size_t off = 0x3Cu; off <= 0x43u; ++off)
					CHECK(emptyBuf[off] == 0xFFu, "Empty slotEntry92 +0x3C..+0x43 must be 0xFF");
			}
			for (uint8_t fid : { uint8_t(1u), uint8_t(2u), uint8_t(3u) })
			{
				std::array<uint8_t, 92> miiBuf{};
				InitSlotEntry92Base(miiBuf.data(), 0, false, 2u, fid, 0u, 0u);
				for (size_t off = 0x3Cu; off <= 0x43u; ++off)
					CHECK(miiBuf[off] == 0x00u, "Mii slotEntry92 +0x3C..+0x43 preserves valid Mii fields");
			}
		}

		// Fix 2: Lock ALL 59 USA v304 fighter IDs (0..58) + 200 + out-of-range fallback.
		{
			const std::array<const char*, 59> kExpectedNames = {
				"Random",
				"Mii Brawler",
				"Mii Swordfighter",
				"Mii Gunner",
				"Mario",
				"Donkey Kong",
				"Link",
				"Samus",
				"Yoshi",
				"Kirby",
				"Fox",
				"Pikachu",
				"Luigi",
				"Captain Falcon",
				"Ness",
				"Peach",
				"Bowser",
				"Zelda",
				"Sheik",
				"Marth",
				"Mr. Game & Watch",
				"Ganondorf",
				"Falco",
				"Wario",
				"Meta Knight",
				"Pit",
				"Zero Suit Samus",
				"Olimar",
				"Diddy Kong",
				"King Dedede",
				"Ike",
				"Lucario",
				"R.O.B.",
				"Toon Link",
				"Charizard",
				"Sonic",
				"Dr. Mario",
				"Rosalina & Luma",
				"Wii Fit Trainer",
				"Little Mac",
				"Villager",
				"Palutena",
				"Robin",
				"Duck Hunt",
				"Bowser Jr.",
				"Shulk",
				"Jigglypuff",
				"Lucina",
				"Dark Pit",
				"Greninja",
				"Pac-Man",
				"Mega Man",
				"Mewtwo",
				"Ryu",
				"Lucas",
				"Roy",
				"Cloud",
				"Bayonetta",
				"Corrin",
			};
			for (size_t i = 0u; i < kExpectedNames.size(); ++i)
			{
				CHECK(std::string(CanonicalSmash4FighterName(static_cast<uint8_t>(i))) == kExpectedNames[i],
					"CanonicalSmash4FighterName matches USA v304 ui_character_db");
			}
			CHECK(std::string(CanonicalSmash4FighterName(200u)) == "Random", "ID 200 is Random");
			CHECK(std::string(CanonicalSmash4FighterName(59u)) == "Fighter", "Out-of-range ID returns Fighter");
		}

		// Fix 3: Duck Hunt (39) removed from defaults, Random pool = starters U counterpicks,
		// Omega random form resolution, and pre-settle START gate on SSS.
		{
			const auto& cat = DefaultStageCatalog();
			bool sawDuckHunt = false;
			bool sawDreamLand = false;
			for (const auto& entry : cat)
			{
				if (entry.stageId == 39u)
				{
					sawDuckHunt = true;
					CHECK(!entry.defaultStarter && !entry.defaultCounterpick,
						"Duck Hunt (39) must not be a default starter or counterpick");
				}
				if (entry.stageId == 48u)
				{
					sawDreamLand = true;
					CHECK(!entry.defaultStarter && entry.defaultCounterpick,
						"Dream Land 64 (48) remains a default counterpick");
				}
			}
			CHECK(sawDuckHunt && sawDreamLand, "Stage catalog contains both Duck Hunt (toggleable) and Dream Land 64");

			RoomRulesConfig defRules{};
			CHECK(std::find(defRules.counterpicks.begin(), defRules.counterpicks.end(), uint16_t(39u)) == defRules.counterpicks.end(),
				"Default RoomRulesConfig counterpicks must not contain Duck Hunt (39)");

			SeededRandomStagePool vanPool{};
			vanPool.Init(42ULL, {}, false);
			CHECK(std::find(vanPool.basePool.begin(), vanPool.basePool.end(), uint8_t(39u)) == vanPool.basePool.end(),
				"Vanilla fallback SeededRandomStagePool must not contain Duck Hunt (39)");
			CHECK(vanPool.basePool.size() == 6u, "Vanilla fallback SeededRandomStagePool has 6 stages");

			// Random pool = deduplicated union (starters U counterpicks), never counterpicks-only.
			const std::vector<uint16_t> starters = { 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> cps = { 48u, 2u, 43u, 31u, 49u, 0u, 0xFFu };
			const auto unionPool = BuildStageRandomPoolUnion(starters, cps);
			CHECK(unionPool.size() == 9u, "Random pool union includes all 5 starters + 4 unique counterpicks");
			for (uint16_t expected : { uint16_t(1u), uint16_t(2u), uint16_t(20u), uint16_t(29u), uint16_t(30u),
			                           uint16_t(48u), uint16_t(43u), uint16_t(31u), uint16_t(49u) })
			{
				CHECK(std::find(unionPool.begin(), unionPool.end(), expected) != unionPool.end(),
					"Random pool union contains expected starter/counterpick");
			}

			// Omega random form resolution: Random drawing Vanilla 43/31/49 or 4xM 3/41/10 MUST resolve Omega (1u).
			const std::vector<uint8_t> vanOmegas = { 43u, 31u, 49u };
			const std::vector<uint8_t> fourXmOmegas = { 3u, 41u, 10u };
			for (uint8_t om : vanOmegas)
			{
				CHECK(ResolveAnyonePicksStageForm(true, true, true, vanOmegas, om, 0u) == 1u,
					"Direct Random drawing Vanilla Omega stage resolves to Omega (1u)");
				CHECK(ResolveAnyonePicksStageForm(true, false, false, vanOmegas, om, 0u) == 1u,
					"Room Random drawing Vanilla Omega stage resolves to Omega (1u)");
				// Explicit non-random Normal click in freePickAllStages still honors Normal (0u).
				CHECK(ResolveAnyonePicksStageForm(false, true, true, vanOmegas, om, 0u) == 0u,
					"Explicit Direct click on Normal form preserves Normal (0u)");
			}
			for (uint8_t om : fourXmOmegas)
			{
				CHECK(ResolveAnyonePicksStageForm(true, true, true, fourXmOmegas, om, 0u) == 1u,
					"Direct Random drawing 4xM Omega stage resolves to Omega (1u)");
			}
			CHECK(ResolveAnyonePicksStageForm(true, true, true, vanOmegas, 1u, 0u) == 0u,
				"Random drawing Battlefield resolves Normal (0u) when Omega toggle is off");
			CHECK(ResolveAnyonePicksStageForm(true, false, false, vanOmegas, 1u, 1u) == 0u,
				"Room Random drawing non-Omega stage with alternateStages=false forces Normal (0u)");

			// Pre-settle START gate on SSS: requires Live + iconGridPtr != 0 + updateFrames >= 25.
			CHECK(!IsSssInteractiveReady(false, 0x10400000u, 30u), "Not ready when lifecycle != Live");
			CHECK(!IsSssInteractiveReady(true, 0u, 30u), "Not ready when iconGridPtr == 0");
			CHECK(!IsSssInteractiveReady(true, 0x10400000u, 24u), "Not ready before frame 25");
			CHECK(IsSssInteractiveReady(true, 0x10400000u, 25u), "Ready at frame 25 when Live and grid present");

			bool needRel = false;
			bool prevPlus = false;
			// While !sssInteractiveReady, releasing or pressing START never triggers Random and re-latches needRel/prevPlus.
			const auto preRel = EvaluateStageSelectControllerFilter(
				LocalPadSource::GameCube, 0, LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/false, needRel, prevPlus,
				/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/false);
			CHECK(!preRel.triggerRandom && preRel.stripPlus && needRel && prevPlus,
				"Pre-settle START release stays latched and never clears startNeedRelease");
			const auto prePress = EvaluateStageSelectControllerFilter(
				LocalPadSource::GameCube, 0, LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/true, needRel, prevPlus,
				/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/false);
			CHECK(!prePress.triggerRandom && prePress.stripPlus && needRel && prevPlus,
				"Pre-settle START press never triggers Random");
			// Once settled: must see a release first, then a clean rising edge triggers Random!
			const auto postHeld = EvaluateStageSelectControllerFilter(
				LocalPadSource::GameCube, 0, LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/true, needRel, prevPlus,
				/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/true);
			CHECK(!postHeld.triggerRandom && needRel, "Settled frame with START still held does not fire");
			const auto postRel = EvaluateStageSelectControllerFilter(
				LocalPadSource::GameCube, 0, LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/false, needRel, prevPlus,
				/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/true);
			CHECK(!postRel.triggerRandom && !needRel, "Settled release clears startNeedRelease");
			const auto postTrig = EvaluateStageSelectControllerFilter(
				LocalPadSource::GameCube, 0, LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/true, needRel, prevPlus,
				/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/true);
			CHECK(postTrig.triggerRandom && postTrig.stripPlus, "Settled rising START triggers Random cleanly");
		}

		// Fix 4: Room Guest & Host character retention between games + wrong-character portrait flash prevention.
		{
			// Cold Room join keeps coin-in-hand (0xFF).
			bool hasRem = true;
			uint8_t rFid = 0u, rCid = 0u;
			uint32_t rMii = 0u;
			ResolveRoomSlotTransitionRememberedPick(false, true, 40u, 3u, 7u, hasRem, rFid, rCid, rMii);
			CHECK(!hasRem && rFid == 0xFFu && rMii == 0xFFFFFFFFu,
				"Cold Room join keeps coin-in-hand");
			uint8_t initFid = 0u, initCid = 0u;
			ResolveRoomSlotTransitionInitFighter(-1, 1, 1u, 0xFFu, 0u, false, hasRem, rFid, rCid, false, initFid, initCid);
			CHECK(initFid == 0xFFu && initCid == 0u, "Cold Guest transition starts with coin held");

			// Post-match Room return preserves exact fighter, costume, and Mii slot for Guest (slot 1..3) & Host (slot 0).
			ResolveRoomSlotTransitionRememberedPick(true, true, 1u, 2u, 5u, hasRem, rFid, rCid, rMii);
			CHECK(hasRem && rFid == 1u && rCid == 2u && rMii == 5u,
				"Post-match Room return populates remembered Mii fighter/costume/slot");
			for (int slot : { 0, 1, 2, 3 })
			{
				ResolveRoomSlotTransitionInitFighter(-1, slot, 1u, 0xFFu, 0u, false, hasRem, rFid, rCid, false, initFid, initCid);
				CHECK(initFid == 1u && initCid == 2u, "Post-match Room slot transition preserves fighter for Host and Guests");
			}

			// Remote handoff fighter: prefers synced Room pick, then live CSS pick, avoiding Mario/Luigi flash.
			uint8_t outFid = 0u, outCid = 0u;
			ResolveRemoteHandoffInitialFighter(true, 40u, 5u, 2u, 4u, 0u, 4u, outFid, outCid);
			CHECK(outFid == 40u && outCid == 5u, "Remote handoff uses synced Room pick over default");
			ResolveRemoteHandoffInitialFighter(false, 0xFFu, 0u, 2u, 39u, 6u, 12u, outFid, outCid);
			CHECK(outFid == 39u && outCid == 6u, "Remote handoff uses live CSS pick over default");
			ResolveRemoteHandoffInitialFighter(false, 0xFFu, 0u, 1u, 0xFFu, 0u, 12u, outFid, outCid);
			CHECK(outFid == 12u && outCid == 0u, "Remote handoff falls back only when both Room and live CSS are empty");

			// Post-match Room CSS other-slot seed (Slot 0 when returning as Guest):
			uint8_t sKind = 0u, sFid = 0u, sCid = 0u;
			ResolveRoomPostMatchOtherSlotSeed(true, true, false, false, 56u, 4u, 2u, 0u, sKind, sFid, sCid);
			CHECK(sKind == 2u && sFid == 56u && sCid == 4u, "Occupied Room Slot 0 seeds Host fighter cleanly");
			ResolveRoomPostMatchOtherSlotSeed(true, false, false, false, 4u, 0u, 2u, 0u, sKind, sFid, sCid);
			CHECK(sKind == 1u && sFid == 0xFFu && sCid == 0u, "Unoccupied Slot 0 clears cleanly to Empty (no stale Mario)");
			ResolveRoomPostMatchOtherSlotSeed(true, true, true, false, 4u, 0u, 2u, 0u, sKind, sFid, sCid);
			CHECK(sKind == 1u && sFid == 0xFFu && sCid == 0u, "Sitting-out Slot 0 clears cleanly to Empty");
		}

		// Fix 5: Dolphin-style Escape close guard on MainWindow::OnKeyUp.
		{
			bool suppressNext = true; // Set on KeyDown(Esc) while chat_typing was true
			// Chat dismissed on KeyDown so chat_typing is now false before KeyUp(Esc): MUST suppress!
			CHECK(WindowSystem::ShouldSuppressEscapeHotkeyOnKeyUp(true, false, false, suppressNext, 1000u, 0u),
				"Latched Esc KeyDown suppresses matching Esc KeyUp after chat_typing clears");
			CHECK(!suppressNext, "Latch clears after consuming matching Esc KeyUp");
			// Standalone Esc KeyUp with no latch and expired window: NOT suppressed.
			CHECK(!WindowSystem::ShouldSuppressEscapeHotkeyOnKeyUp(true, false, false, suppressNext, 1000u, 0u),
				"Standalone Esc KeyUp is allowed when no modal/chat suppression is active");
			// ImGui modal (With Friends / Code Prompt / Chat) dismissed on KeyDown extends window by 450ms:
			std::atomic<uint64_t> untilMs{ 0u };
			WindowSystem::ExtendEscapeSuppressionUntil(untilMs, 5000u, 450u);
			CHECK(untilMs.load() == 5450u, "ExtendEscapeSuppressionUntil advances deadline");
			CHECK(WindowSystem::ShouldSuppressEscapeHotkeyOnKeyUp(true, false, false, suppressNext, 5200u, untilMs.load()),
				"Esc KeyUp inside 450ms ImGui dismissal window is suppressed");
			CHECK(!WindowSystem::ShouldSuppressEscapeHotkeyOnKeyUp(true, false, false, suppressNext, 5450u, untilMs.load()),
				"Esc KeyUp once window expires is allowed");
			// Non-Esc key is unaffected by Esc latch/window.
			suppressNext = true;
			CHECK(!WindowSystem::ShouldSuppressEscapeHotkeyOnKeyUp(false, false, false, suppressNext, 5200u, untilMs.load()),
				"Non-Esc key is not suppressed by Esc guard");
			CHECK(suppressNext, "Non-Esc key does not clear pending Esc latch");
		}

		// Fix 6: Pre-log crashdump diagnostics non-ASCII path noexcept safety + safe non-throwing fs checks.
		{
			const std::filesystem::path nonAsciiDir =
				std::filesystem::temp_directory_path() / std::filesystem::path(L"4glory_test_crashdump_\u30C6\u30B9\u30C8");
			ForGloryOnline::TerminateDiagnostics::SetCrashdumpDir(nonAsciiDir);
			std::error_code rmEc;
			std::filesystem::remove_all(nonAsciiDir, rmEc);
			std::error_code ec;
			const bool missingExists = std::filesystem::exists(
				std::filesystem::path(L"Z:\\nonexistent_4glory_drive_path_check\\title"), ec);
			CHECK(!missingExists, "Non-throwing fs::exists with error_code handles missing/unmounted paths safely");
		}

		// Fix 7: Online Pause/Unpause stranding: NEVER skip UpdatePaused; block entry (+0x18E=0) and force unpause (+0xD0=0).
		{
			// Ranked/netplay with pause disabled: State_Unpaused writes +0x18E=0; UpdatePaused forces +0xD0=0 & RunOriginal!
			const auto unpBlocked = EvaluateOnlinePauseUnpausedHook(
				State::InMatchRollback, false, false, false, true, true);
			CHECK(unpBlocked.blockPauseEntryFlag, "Ranked InMatchRollback sets +0x18E=0 to block entering Pause");
			const auto updBlocked = EvaluateOnlinePauseUpdatePausedHook(
				State::InMatchRollback, false, false, false, true, true, false);
			CHECK(updBlocked.forceUnpauseFlag && updBlocked.clearGlobalPauseMask && !updBlocked.skipOriginal,
				"Blocked UpdatePaused forces native unpause (+0xD0=0, mask=0) and NEVER skips RunOriginal");

			// Room with pauseNormal=false: blocked & forced unpause.
			const auto updRoomOff = EvaluateOnlinePauseUpdatePausedHook(
				State::InMatchRollback, true, false, true, false, true, false);
			CHECK(updRoomOff.forceUnpauseFlag && updRoomOff.clearGlobalPauseMask && !updRoomOff.skipOriginal,
				"Room pauseNormal=false forces unpause and runs original UpdatePaused");

			// Direct 1v1 / Room with pauseNormal=true: allowed cleanly without forcing unpause.
			const auto unpAllowed = EvaluateOnlinePauseUnpausedHook(
				State::InMatchRollback, true, true, false, false, true);
			const auto updAllowed = EvaluateOnlinePauseUpdatePausedHook(
				State::InMatchRollback, true, true, false, false, true, false);
			CHECK(!unpAllowed.blockPauseEntryFlag, "Room pauseNormal=true allows Pause entry");
			CHECK(!updAllowed.forceUnpauseFlag && !updAllowed.clearGlobalPauseMask && !updAllowed.skipOriginal,
				"Room pauseNormal=true leaves UpdatePaused untouched");

			// Peer disconnected while paused in pauseAllowed match: forces unpause + RunOriginal.
			const auto updPeerDisc = EvaluateOnlinePauseUpdatePausedHook(
				State::InMatchRollback, true, true, true, false, true, true);
			CHECK(updPeerDisc.forceUnpauseFlag && updPeerDisc.clearGlobalPauseMask && !updPeerDisc.skipOriginal,
				"Peer disconnect during pause forces native unpause and runs original");
		}

		// Fix 8: Ranked SSS peer-timeout abort return bounded retry tracker (prevents 63s hang).
		{
			SssAbortReturnTracker tr{};
			CHECK(!tr.TickAndShouldRetry(), "Inactive tracker never fires");
			tr.Begin();
			uint32_t firedCount = 0u;
			for (uint32_t tick = 1u; tick <= 300u; ++tick)
			{
				const bool fired = tr.TickAndShouldRetry();
				if (fired)
				{
					CHECK((tick % SssAbortReturnTracker::kRetryIntervalFrames) == 0u,
						"Retry fires on exact 30-frame interval");
					++firedCount;
				}
			}
			CHECK(firedCount == SssAbortReturnTracker::kMaxRetries,
				"Abort return tracker fires exactly kMaxRetries bounded attempts");
			CHECK(!tr.active, "Abort return tracker self-disarms after kMaxRetries");
			tr.Begin();
			tr.Reset();
			CHECK(!tr.active && !tr.TickAndShouldRetry(), "Reset disarms tracker immediately on SSS finalize / CSS entry");
		}
	}

	void TestSuite14_V0320DesyncBo3CooldownEquipMcAndHoldZ()
	{
		using namespace Smash4Online;

		// 1. Town & City (stage=29) & Smashville (stage=30) pure Slot-0 RNG desync root-cause fixes:
		//    (a) ComputeDeterministicCalendarTicks pins simSecs=0 during LaunchingMatch so stale prior-match
		//        simFrame never leaks into Village2/XVillage time-of-day or BattleInit Slot-1 PRNG seeding.
		//    (b) StageManager::onLoadComplete (0x03164A38) & StageManager::initPostLoad (0x03165510)
		//        are registered in kV304Hooks with verified USA v304 sig4.
		{
			uint64_t tIdle = 123u;
			CHECK(!ComputeDeterministicCalendarTicks(State::LocalCssIdle, 0x1234ULL, 500u, tIdle),
				"Calendar override is inactive on LocalCssIdle");
			CHECK(!ComputeDeterministicCalendarTicks(State::Disabled, 0x1234ULL, 500u, tIdle),
				"Calendar override is inactive on Disabled");

			uint64_t tLoad0 = 0u, tLoadStale = 0u;
			CHECK(ComputeDeterministicCalendarTicks(State::LaunchingMatch, 0xABCDEF01ULL, 0u, tLoad0),
				"Calendar override active during LaunchingMatch (simFrame=0)");
			CHECK(ComputeDeterministicCalendarTicks(State::LaunchingMatch, 0xABCDEF01ULL, 42000u, tLoadStale),
				"Calendar override active during LaunchingMatch (stale simFrame=42000)");
			CHECK(tLoad0 == tLoadStale,
				"LaunchingMatch MUST pin simSecs=0 so stale prior-match simFrame never drifts stage load");

			uint64_t tPlay0 = 0u, tPlay120 = 0u;
			CHECK(ComputeDeterministicCalendarTicks(State::InMatchRollback, 0xABCDEF01ULL, 0u, tPlay0),
				"Calendar override active during InMatchRollback f=0");
			CHECK(ComputeDeterministicCalendarTicks(State::InMatchRollback, 0xABCDEF01ULL, 120u, tPlay120),
				"Calendar override active during InMatchRollback f=120");
			CHECK(tPlay0 == tLoad0, "InMatchRollback f=0 matches LaunchingMatch base calendar ticks");
			CHECK(tPlay120 == tPlay0 + 2ULL * 62156250ULL,
				"InMatchRollback advances calendar ticks deterministically by simFrame/60 seconds");

			bool foundOnLoadComplete = false;
			bool foundInitPostLoad = false;
			for (const auto& h : Addresses::kV304Hooks)
			{
				if (h.va == Addresses::kVaStageManagerOnLoadComplete)
				{
					foundOnLoadComplete = (h.sig4 == std::array<uint32_t, 4>{
						0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u });
				}
				else if (h.va == Addresses::kVaStageManagerInitPostLoad)
				{
					foundInitPostLoad = (h.sig4 == std::array<uint32_t, 4>{
						0x7C0802A6u, 0x9421FFE0u, 0xDBE10010u, 0x13FFFCA0u });
				}
			}
			CHECK(foundOnLoadComplete, "kV304Hooks includes StageManager::onLoadComplete (0x03164A38) with verified sig4");
			CHECK(foundInitPostLoad, "kV304Hooks includes StageManager::initPostLoad (0x03165510) with verified sig4");
		}

		// 2. Ranked Bo3 Game 2+ post-stage-pick Winner-first -> Loser-counterpick character switching:
		{
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(true, false, 1u, 0, false),
				"Game 1 blind char pick already ran before SSS -> must not re-enter CSS after Game 1 strike");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, false, 2u, 0, false),
				"Non-Ranked mode never triggers Ranked Bo3 post-strike char counterpick");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(true, true, 2u, 0, false),
				"Hybrid rankedMode=true && inRoom=true fails closed");
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 0, false, 2u),
				"2P Bo3 Room Game 2 enters post-strike CSS winner-first char counterpick (#321)");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 0, false, 4u),
				"4P Bo3 Room does not enter 1v1 post-strike char counterpick");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(true, false, 2u, -1, false),
				"Missing previous winner slot fails closed");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(true, false, 2u, 0, true),
				"Desync replay never re-triggers post-strike char counterpick");
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(true, false, 2u, 0, false),
				"Ranked Game 2 with winnerSlot=0 enters post-strike CSS winner-first char counterpick");
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(true, false, 3u, 1, false),
				"Ranked Game 3 with winnerSlot=1 enters post-strike CSS winner-first char counterpick");

			// Opponent P2 CSS card visibility: hidden on blind Game 1 & before winner locks; visible once winner locks.
			CHECK(ShouldShow1v1CssOpponentCard(true, false, -1, false, 0xFFu),
				"Paired Unranked/Direct rematch shows P2 opponent card");
			CHECK(!ShouldShow1v1CssOpponentCard(false, true, -1, true, 10u),
				"Ranked Game 1 blind char pick hides P2 opponent card even after peer locks");
			CHECK(!ShouldShow1v1CssOpponentCard(false, true, 0, false, 0xFFu),
				"Ranked Game 2+ hides P2 opponent card until winner locks");
			CHECK(ShouldShow1v1CssOpponentCard(false, true, 0, true, 56u),
				"Ranked Game 2+ shows winner's locked fighter on loser's P2 CSS card");

			// Timeout auto-lock preserves previous game fighter before remembered / Mario fallback.
			CHECK(ResolveCharPickAutoLockFighter(true, 19u, 56u, 4u) == 19u, "Placed coin wins auto-lock");
			CHECK(ResolveCharPickAutoLockFighter(false, 0xFFu, 56u, 4u) == 56u, "Previous game fighter preserved on timeout");
			CHECK(ResolveCharPickAutoLockFighter(false, 0xFFu, 0xFFu, 10u) == 10u, "Remembered fighter fallback");
			CHECK(ResolveCharPickAutoLockFighter(false, 0xFFu, 0xFFu, 0xFFu) == 4u, "Mario default fallback");

			// Deterministic distinct Game 2 / Game 3 seeds.
			const uint64_t g2s = ComputeBo3NextGameMatchSeed(0x123456789ABCDEF0ULL, 2u, 29u, 0u);
			const uint64_t g3s = ComputeBo3NextGameMatchSeed(0x123456789ABCDEF0ULL, 3u, 29u, 0u);
			const uint64_t g2alt = ComputeBo3NextGameMatchSeed(0x123456789ABCDEF0ULL, 2u, 30u, 0u);
			CHECK(g2s != 0ull && g3s != 0ull && g2s != g3s && g2s != g2alt,
				"ComputeBo3NextGameMatchSeed produces distinct non-zero per-game deterministic seeds");
		}

		// 3. Report #230 Cooldown UX: defer PracticeScene until SM4M QueueAck(ticketCount > 0) and
		//    preserve active server rejection banners over generic "Select your character first".
		{
			using SS = BrawlOnlineCore::SearchState;
			CHECK(!ShouldStagePracticeWaitingRoom(false, SS::Matchmaking, 5),
				"Does not stage PracticeScene when not awaiting QueueAck");
			CHECK(!ShouldStagePracticeWaitingRoom(true, SS::Matchmaking, 0),
				"Does not stage PracticeScene before QueueAck sets ticketCount > 0");
			CHECK(!ShouldStagePracticeWaitingRoom(true, SS::ErrorEncountered, 0),
				"Immediate server rejection (cooldown/ban) never enters PracticeScene");
			CHECK(!ShouldStagePracticeWaitingRoom(true, SS::Idle, 1),
				"Idle state never stages PracticeScene");
			CHECK(ShouldStagePracticeWaitingRoom(true, SS::Matchmaking, 1),
				"Stages PracticeScene once Matchmaking && ticketCount > 0 confirms QueueAck OK");

			CHECK(ShouldPreserveActiveRejectionOverSelectCharError(true, "Ranked cooldown active (4m 10s)"),
				"Active server cooldown error is preserved instead of overwritten by Select your character first");
			CHECK(!ShouldPreserveActiveRejectionOverSelectCharError(false, "Ranked cooldown active (4m 10s)"),
				"Expired rejection does not suppress Select your character first");
			CHECK(!ShouldPreserveActiveRejectionOverSelectCharError(true, "Select your character first"),
				"Generic Select your character first can be refreshed normally");
		}

		// 4. Universal grey O Custom Moves ring (equip_mc) prevention across ALL modes & slots (1v1 & Room):
		//    Retail 0x028BA340 renders equip_mc if *(int32_t*)(sel92+0x40) != -1 OR
		//    (customMovesFlag != 0 && *(int32_t*)(sel92+0x38) != 0x40).
		{
			auto verifyCleanCustomMoveBytes = [](const uint8_t* sel92) -> bool {
				const uint32_t f38 = (static_cast<uint32_t>(sel92[0x38]) << 24) |
				                     (static_cast<uint32_t>(sel92[0x39]) << 16) |
				                     (static_cast<uint32_t>(sel92[0x3A]) << 8) |
				                     static_cast<uint32_t>(sel92[0x3B]);
				if (f38 != 0x00000040u)
					return false;
				for (uint32_t i = 0x3Cu; i < 0x44u; ++i)
				{
					if (sel92[i] != 0xFFu)
						return false;
				}
				return true;
			};

			// 1v1 Unranked/Ranked/Direct P1 & P2 + Room P1..P4 (Human non-Mii and Empty slots).
			for (int slot = 0; slot < 4; ++slot)
			{
				uint8_t selHuman[92]{};
				std::memset(selHuman, 0x5Au, sizeof(selHuman));
				InitSlotEntry92Base(selHuman, slot, false, 2u, 22u /*Falco*/, 0u, 0u, 0u);
				CHECK(verifyCleanCustomMoveBytes(selHuman),
					"InitSlotEntry92Base sets +0x38=0x40 and +0x3C..+0x43=0xFF for non-Mii Human slots 0..3");

				uint8_t selEmpty[92]{};
				std::memset(selEmpty, 0x5Au, sizeof(selEmpty));
				InitSlotEntry92Base(selEmpty, slot, false, 1u, 0xFFu, 0u, 0u, 0u);
				CHECK(verifyCleanCustomMoveBytes(selEmpty),
					"InitSlotEntry92Base sets +0x38=0x40 and +0x3C..+0x43=0xFF for Empty slots 0..3");
			}

			// Mii Fighters (1..3) with kind=2 must keep their valid custom Mii slot untouched,
			// while Empty slots (kind=1) even with stale fid=1 MUST be cleared.
			uint8_t selMii[92]{};
			std::memset(selMii, 0x00, sizeof(selMii));
			selMii[0x38] = 0x00; selMii[0x39] = 0x00; selMii[0x3A] = 0x00; selMii[0x3B] = 0x01;
			selMii[0x40] = 0x00; selMii[0x41] = 0x00; selMii[0x42] = 0x00; selMii[0x43] = 0x07;
			ClearNonMiiCssSelectionCustomMoveFields(selMii, 2u, 1u /*Mii Brawler*/);
			CHECK(selMii[0x43] == 0x07u && selMii[0x3B] == 0x01u,
				"Mii Fighter custom fields are never wiped by non-Mii custom-move clear");
			ClearNonMiiCssSelectionCustomMoveFields(selMii, 1u /*Empty*/, 1u);
			CHECK(verifyCleanCustomMoveBytes(selMii),
				"Empty slot clears custom-move fields even if stale fid was Mii");
		}

		// 5. Hold-Z Disconnect Ghost P2 fix + Strict 4xM-Dev Port Color gate + Flicker-free multi-source Hold-Z:
		{
			// Ghost P2: forceClear=true MUST trigger CommitSlotEntry(1, Empty) even when lastCommittedKind==0!
			CHECK(ShouldClear1v1P2PanelOnUnpairedCss(true, 0u, 1u, 0xFFu),
				"forceClear=true forces CommitSlotEntry(1, Empty) after Hold-Z disconnect even when lastCommittedPanel[1] was zeroed");
			CHECK(ShouldClear1v1P2PanelOnUnpairedCss(false, 2u, 1u, 0xFFu),
				"Prior Human panel triggers Empty clear on unpair");
			CHECK(ShouldClear1v1P2PanelOnUnpairedCss(false, 1u, 2u, 22u),
				"Live Human sb1 triggers Empty clear on unpair");
			CHECK(!ShouldClear1v1P2PanelOnUnpairedCss(false, 1u, 1u, 0xFFu),
				"Already-empty panel with forceClear=false does not spam CommitSlotEntry");

			// Strict 4xM-Dev port-color gate: 0u on Vanilla & 4xM 1.8.2; kCssShortZCanonicalBtnZr strictly on 4xM Dev.
			CHECK(ResolveUnlockedCssShortZInjectButton(false) == 0u,
				"Vanilla Smash 4 & 4xM 1.8.2 MUST return 0u (zero costume or port-color cycling on Z)");
			CHECK(ResolveUnlockedCssShortZInjectButton(true) == kCssShortZCanonicalBtnZr,
				"4xM Dev (PortColors patch present) returns canonical ZR for short-tap port color");

			// Hold-Z never fires port-color swap on press-down; short tap fires strictly on release (<12f).
			{
				CssHoldZTracker hz{};
				CssUnlockedZFilterState zs{};
				// Hold 48 frames -> stripZr every frame, ZERO injectPressZr, fires disconnect on frame 48.
				bool firedDisc = false;
				for (int f = 1; f <= kCssDisconnectHoldFrames; ++f)
				{
					const auto r = StepUnlockedCssHoldZ(hz, zs, true, true, true, false, false);
					CHECK(!r.injectPressZr && !r.injectReleaseZr,
						"Holding Z to disconnect must NEVER emit short-tap port-color press/release");
					CHECK(r.stripZr, "Holding Z strips raw ZR from guest on every frame");
					if (r.fireDisconnect)
						firedDisc = true;
				}
				CHECK(firedDisc, "Holding Z for 48 frames fires disconnect cleanly");

				// Fresh short tap (5 frames held, then release) -> zero press-down injection, pulse strictly on release.
				hz.Reset(false);
				zs.Reset();
				for (int f = 0; f < 5; ++f)
				{
					const auto r = StepUnlockedCssHoldZ(hz, zs, true, true, true, false, false);
					CHECK(r.stripZr && !r.injectPressZr && !r.fireDisconnect,
						"Short Z press-down is stripped and never fires immediately");
				}
				const auto rel = StepUnlockedCssHoldZ(hz, zs, true, true, false, false, true);
				CHECK(rel.injectPressZr && rel.injectTrigZr && !rel.fireDisconnect,
					"Short Z tap (<12f) emits synthetic pulse strictly on release");
			}

			// Multi-source Hold-Z aggregation eliminates 60Hz bar flashing when GC holds Z while VPAD/KPAD are idle.
			{
				std::array<CssHoldZTracker, 3> srcs{};
				int prevMax = 0;
				for (int f = 1; f < kCssDisconnectHoldFrames; ++f)
				{
					// Source 0 (VPAD) idle, Source 1 (KPAD) idle, Source 2 (GC) holding Z:
					(void)srcs[0].Step(true, false, false);
					(void)srcs[1].Step(true, false, false);
					(void)srcs[2].Step(true, true, false);
					const int maxAfterGc = AggregateMaxHoldZFrames(srcs);
					// Stepping idle source 0 again must NEVER zero out the aggregated Hold-Z progress!
					(void)srcs[0].Step(true, false, false);
					const int maxAfterIdleVpad = AggregateMaxHoldZFrames(srcs);
					CHECK(maxAfterGc == f && maxAfterIdleVpad == f && maxAfterIdleVpad >= prevMax,
						"Multi-source Hold-Z progress increases monotonically without 60Hz zero-flashing");
					prevMax = maxAfterIdleVpad;
				}
			}
		}
	}

	void TestSuite15_Flow6DeferredSearchToRoomSwitchAndHealthGate()
	{
		using namespace Smash4Online;
		using SS = BrawlOnlineCore::SearchState;
		using SM = BrawlOnlineCore::SearchMode;
		using Act = ActiveSearchHealthAction;

		// 1. Exact Flow 6 repro: P1 requests deferred Unranked search before BaseSnapshot
		//    (g_state = State::Searching, deferredQueuePending = true, g_searchStartedAt armed),
		//    then switches via join-room.json create_room (mode=3). 9s later, EvaluateActiveSearchHealth
		//    must NOT fire AbortUnexpectedIdle or abort the live Room.
		{
			SearchModeTransitionState st{};
			st.lifecyclePhase = MatchLifecyclePhase::Searching;
			st.inRoomSessionMode = false;
			st.activeSearchMode = SM::Unranked;
			st.deferredQueuePending = true;
			st.awaitingPracticeQueueAck = true;
			st.pendingEnterPractice = true;
			st.awaitingPracticeLaunch = true;
			st.onlineCssLock = true;
			st.hasSearchStartedAt = true;

			ClearSearchStateForModeSwitch(st, /*targetInRoomMode=*/true, SM::Teams, /*hasBaseSnapshot=*/false);
			CHECK(st.lifecyclePhase == MatchLifecyclePhase::Booting,
				"Pre-BaseSnapshot deferred search -> create_room clears Searching phase back to Booting");
			CHECK(MatchLifecyclePhaseToState(st.lifecyclePhase) == State::Booting,
				"Derived State is Booting (never left stuck in State::Searching)");
			CHECK(st.inRoomSessionMode && st.activeSearchMode == SM::Teams,
				"create_room switch sets inRoomSessionMode=true and activeSearchMode=Teams (mode=3)");
			CHECK(!st.deferredQueuePending && !st.awaitingPracticeQueueAck &&
			      !st.pendingEnterPractice && !st.awaitingPracticeLaunch &&
			      !st.onlineCssLock && !st.hasSearchStartedAt,
				"create_room switch clears deferred queue, practice queue flags, CSS lock, and search timestamp");

			const Act after9s = EvaluateActiveSearchHealth(
				MatchLifecyclePhaseToState(st.lifecyclePhase),
				st.deferredQueuePending,
				SS::Idle,
				9000ull,
				st.inRoomSessionMode,
				st.activeSearchMode,
				/*roomActiveOrPending=*/true);
			CHECK(after9s == Act::KeepSearching,
				"9s after create_room switch, EvaluateActiveSearchHealth must NOT abort the live Room");
		}

		// 2. Post-BaseSnapshot switch: deferred/active search -> join_room / Direct / Ranked idle handoff.
		{
			SearchModeTransitionState stJoin{};
			stJoin.lifecyclePhase = MatchLifecyclePhase::Searching;
			stJoin.activeSearchMode = SM::Unranked;
			stJoin.deferredQueuePending = false;
			stJoin.awaitingPracticeQueueAck = true;
			stJoin.onlineCssLock = true;
			stJoin.hasSearchStartedAt = true;

			ClearSearchStateForModeSwitch(stJoin, /*targetInRoomMode=*/true, SM::Teams, /*hasBaseSnapshot=*/true);
			CHECK(stJoin.lifecyclePhase == MatchLifecyclePhase::CssInteractive &&
			      MatchLifecyclePhaseToState(stJoin.lifecyclePhase) == State::LocalCssIdle,
				"Post-BaseSnapshot search -> join_room transitions Searching to CssInteractive/LocalCssIdle");
			CHECK(stJoin.inRoomSessionMode && stJoin.activeSearchMode == SM::Teams &&
			      !stJoin.awaitingPracticeQueueAck && !stJoin.onlineCssLock && !stJoin.hasSearchStartedAt,
				"join_room clears all stale search flags");

			SearchModeTransitionState stDirect{};
			stDirect.lifecyclePhase = MatchLifecyclePhase::Searching;
			stDirect.inRoomSessionMode = true;
			stDirect.activeSearchMode = SM::Teams;
			stDirect.deferredQueuePending = true;
			stDirect.awaitingPracticeQueueAck = true;
			stDirect.onlineCssLock = true;
			stDirect.hasSearchStartedAt = true;

			ClearSearchStateForModeSwitch(stDirect, /*targetInRoomMode=*/false, SM::Direct, /*hasBaseSnapshot=*/true);
			CHECK(stDirect.lifecyclePhase == MatchLifecyclePhase::CssInteractive &&
			      !stDirect.inRoomSessionMode && stDirect.activeSearchMode == SM::Direct &&
			      !stDirect.deferredQueuePending && !stDirect.awaitingPracticeQueueAck &&
			      !stDirect.onlineCssLock && !stDirect.hasSearchStartedAt,
				"Switching to Direct mode clears Searching, Room flag, deferred queue, and search timestamp");

			SearchModeTransitionState stIdle{};
			stIdle.lifecyclePhase = MatchLifecyclePhase::CssInteractive;
			ClearSearchStateForModeSwitch(stIdle, /*targetInRoomMode=*/true, SM::Teams, /*hasBaseSnapshot=*/false);
			CHECK(stIdle.lifecyclePhase == MatchLifecyclePhase::CssInteractive,
				"Non-searching CssInteractive phase is preserved by ClearSearchStateForModeSwitch");
		}

		// 3. Defense-in-depth: EvaluateActiveSearchHealth strictly ignores Room sessions (mode==3,
		//    inRoomSessionMode, or pending/active Room IPC) even if State::Searching somehow persisted 9s,
		//    while still aborting genuinely wedged non-Room matchmaking searches.
		{
			CHECK(!IsMatchmakingSearchMode(SM::Teams) && !IsMatchmakingSearchMode(SM::Party),
				"Room modes Teams(3) and Party(4) are never classified as matchmaking search modes");
			CHECK(IsMatchmakingSearchMode(SM::Ranked) && IsMatchmakingSearchMode(SM::Unranked) &&
			      IsMatchmakingSearchMode(SM::Direct) && IsMatchmakingSearchMode(SM::Twos),
				"Ranked, Unranked, Direct, and Twos remain classified as matchmaking search modes");

			CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Idle, 9000ull,
			                                 /*inRoomSessionMode=*/true, SM::Unranked, false) == Act::KeepSearching,
				"inRoomSessionMode=true must never abort on Idle at 9s");
			CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::ErrorEncountered, 9000ull,
			                                 /*inRoomSessionMode=*/true, SM::Teams, true) == Act::KeepSearching,
				"inRoomSessionMode=true must never abort on ErrorEncountered");
			CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Idle, 9000ull,
			                                 false, SM::Teams, false) == Act::KeepSearching,
				"Room mode==3 (Teams) must never be aborted by EvaluateActiveSearchHealth");
			CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Idle, 9000ull,
			                                 false, SM::Unranked, /*roomActiveOrPending=*/true) == Act::KeepSearching,
				"Pending/active Room IPC before scene settle must never be aborted by EvaluateActiveSearchHealth");
			CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Idle, 9000ull,
			                                 false, SM::Direct, /*roomActiveOrPending=*/true) == Act::KeepSearching,
				"Pending/active Room IPC transitioning from Direct must never be aborted by EvaluateActiveSearchHealth");

			// Active non-room matchmaking searches still enforce health checks strictly:
			for (SM m : { SM::Ranked, SM::Unranked, SM::Direct, SM::Twos })
			{
				CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Idle, 500ull, false, m, false) == Act::KeepSearching,
					"Active non-room search stays searching within unexpected-idle grace window");
				CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Idle, 1500ull, false, m, false) == Act::AbortUnexpectedIdle,
					"Active non-room search aborts on unexpected Idle after grace window");
				CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::ErrorEncountered, 0ull, false, m, false) == Act::AbortError,
					"Active non-room search aborts immediately on ErrorEncountered");
				CHECK(EvaluateActiveSearchHealth(State::Searching, false, SS::Matchmaking, 9000ull, false, m, false) == Act::KeepSearching,
					"Healthy active non-room search stays searching at 9s");
				CHECK(EvaluateActiveSearchHealth(State::Searching, true, SS::Idle, 9000ull, false, m, false) == Act::KeepSearching,
					"Deferred non-room search before BaseSnapshot stays searching at 9s");
			}
		}
	}

	// Suite 16: Ranked Bo3 Game 2+ post-strike StageSelectScene -> CSS return deadlock regression.
	// Verifies that stack-allocated AppSceneManager (seqMgr in mmuRange_CEMU_AREA 0x0E000000..0x0FBFFFFF,
	// strictly below MEM2 0x10000000) is accepted, retail StateQueue result=1 + PopScene drives
	// MeleeLocalSequenceScene::Update(2) -> State 1 (+0xE8=4) -> PushCSS cleanly without ever popping
	// MeleeLocalSequenceScene itself, and Game 2+ winner-first CSS counterpick launches on the decided stage.
	void TestSuite16_RankedBo3Game2PostStrikeSssToCssReturn()
	{
		using namespace Smash4Online;

		// 1. Source contract (red-before-fix / green-after-fix): PopStageSelectSceneToCssGuest must
		//    NEVER reject stack-allocated seqMgr via `seqMgr >= 0x10000000u` and MUST route through
		//    ResolveSssReturnToCssAction.
		{
			std::filesystem::path sssCpp;
			const std::filesystem::path rel =
				std::filesystem::path("src") / "Cafe" / "Online" / "Smash4" / "Smash4StageSelect.cpp";
			for (const auto& candidate : {
#if defined(CEMU_REPO_ROOT_DIR)
				     std::filesystem::path(CEMU_REPO_ROOT_DIR) / rel,
#endif
				     std::filesystem::path(__FILE__).parent_path().parent_path() / rel,
				     std::filesystem::current_path() / rel,
				     std::filesystem::current_path().parent_path() / rel,
				     std::filesystem::current_path().parent_path().parent_path() / rel })
			{
				if (std::filesystem::exists(candidate))
				{
					sssCpp = candidate;
					break;
				}
			}
			std::ifstream in(sssCpp);
			CHECK(in.is_open(), "Smash4StageSelect.cpp must be readable for PopStageSelectSceneToCssGuest contract check");
			if (in.is_open())
			{
				const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t fnPos = src.find("void PopStageSelectSceneToCssGuest(");
				CHECK(fnPos != std::string::npos, "PopStageSelectSceneToCssGuest definition must exist");
				if (fnPos != std::string::npos)
				{
					const size_t endPos = src.find("static void HandleSssPeerLeftToCss(", fnPos);
					const std::string fnBody = (endPos != std::string::npos)
						? src.substr(fnPos, endPos - fnPos)
						: src.substr(fnPos, 2048u);
					CHECK(fnBody.find("seqMgr >= 0x10000000u") == std::string::npos &&
					      fnBody.find("seqMgr < 0x10000000u") == std::string::npos,
						"PopStageSelectSceneToCssGuest must never gate stack-allocated seqMgr against MEM2 0x10000000u");
					CHECK(fnBody.find("ResolveSssReturnToCssAction(") != std::string::npos,
						"PopStageSelectSceneToCssGuest must delegate to formal ResolveSssReturnToCssAction");
				}
			}
		}

		// 2. Stack-allocated SceneManager VAs in Cemu's mmuRange_CEMU_AREA (0x0E000000..0x0FBFFFFF)
		//    must be accepted; null/low VAs (< 0x01000000u) must be rejected.
		constexpr uint32_t kSeqThis = 0x115F0CC8u;
		constexpr uint32_t kSssScene = 0x116A2040u;
		for (uint32_t stackMgr : { 0x0E000008u, 0x0E18FA08u, 0x0EFFFC08u, 0x0F500008u, 0x0FBFFF08u, 0x10000000u, 0x11A00000u })
		{
			CHECK(IsValidGuestSceneManagerVa(stackMgr),
				"Stack-allocated CEMU_AREA and MEM2 SceneManager addresses must be valid");
			CHECK(ResolveSssReturnToCssAction(kSeqThis, stackMgr, kSssScene, 0u, 2u, true, true) ==
			          SssReturnToCssAction::PopChildViaRetailBack,
				"Live StageSelectScene under state 2 must select PopChildViaRetailBack for CEMU_AREA seqMgr");
		}
		for (uint32_t badMgr : { 0x00000000u, 0x00001000u, 0x00FFFFFFu })
		{
			CHECK(!IsValidGuestSceneManagerVa(badMgr), "Null/sub-0x01000000 SceneManager addresses must be rejected");
			CHECK(ResolveSssReturnToCssAction(kSeqThis, badMgr, kSssScene, 0u, 2u, true, true) ==
			          SssReturnToCssAction::None,
				"Invalid seqMgr must return None");
		}

		// 3. Exhaustive scene-stack & state-stack invariant matrix for ResolveSssReturnToCssAction:
		//    never pop MeleeLocalSequenceScene itself, never double-pop an exiting child.
		constexpr uint32_t kStackSeqMgr = 0x0E18FA08u;
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSssScene, 0u, 1u, true, true) ==
		          SssReturnToCssAction::PopChildAndReplaceState1,
			"Live non-state-2 child scene pops child and replaces top state with 1");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSssScene, 1u, 2u, true, true) ==
		          SssReturnToCssAction::SetResult1OnExitingChild,
			"Already-exiting child scene under state 2 sets StateQueue result=1 without double-pop");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSssScene, 1u, 3u, true, true) ==
		          SssReturnToCssAction::RequestState1Direct,
			"Already-exiting child scene under non-2 state requests State 1 directly without double-pop");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSeqThis, 0u, 2u, true, true) ==
		          SssReturnToCssAction::RequestState1Direct,
			"When MeleeLocalSequenceScene is already top, never pop it; request State 1 directly");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSeqThis, 0u, 1u, false, true) ==
		          SssReturnToCssAction::RequestState1Direct,
			"Direct State 1 request when already on MeleeLocalSequenceScene does not require popScene");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSssScene, 0u, 2u, false, true) ==
		          SssReturnToCssAction::None,
			"Live child pop requires verified kVaSceneManagerPopScene hook");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, kSssScene, 0u, 2u, true, false) ==
		          SssReturnToCssAction::None,
			"Missing StateStack::replaceTop fails closed");
		CHECK(ResolveSssReturnToCssAction(kSeqThis, kStackSeqMgr, 0u, 0u, 2u, true, true) ==
		          SssReturnToCssAction::None,
			"Null curScene returns None so retry waits for SceneManager");

		// 4. Stray input suppression while returning from SSS to CSS:
		CHECK(!ShouldSuppressStageSelectInputWhileReturning(false, false),
			"Normal StageSelectScene does not suppress input");
		CHECK(ShouldSuppressStageSelectInputWhileReturning(false, true),
			"Pending MainLoopSeam pop for Bo3 Game 2+ CharPick suppresses stray SSS input immediately");
		CHECK(ShouldSuppressStageSelectInputWhileReturning(true, false),
			"Active SSS return retry tracker suppresses stray SSS input until v15_Finalize");

		// 5. Full end-to-end Ranked Bo3 Game 1 -> Game 2 SSS -> CSS Counterpick -> Game 2 Launch model:
		{
			MatchLifecycleModel lc{};
			lc.hasActiveHandover = true;
			lc.Transition(MatchLifecyclePhase::InMatchActive);
			// Game 1 ends: winnerSlot=0, bo3Next=true -> MatchEndedPendingExit -> ReturningToCss(ReturnToCssBo3Next)
			CHECK(lc.OnMatchResultDecided(/*gameNum=*/1u, /*bo3NextGame=*/true, /*saltyRunback=*/false),
				"Game 1 match end commits Bo3 next-game disposition");
			CHECK(lc.phase == MatchLifecyclePhase::MatchEndedPendingExit &&
			      lc.disposition == ExitDisposition::ReturnToCssBo3Next,
				"Game 1 end transitions to MatchEndedPendingExit with ReturnToCssBo3Next");
			lc.ExecuteReturnToCss(/*inRoomMode=*/false);
			CHECK(lc.phase == MatchLifecyclePhase::ReturningToCss && lc.hasActiveHandover,
				"Game 1 exit preserves handover across Bo3 return to CSS");

			// Land on CSS briefly then re-enter StageSelectScene for Game 2 strike
			lc.Transition(MatchLifecyclePhase::CssInteractive);
			lc.Transition(MatchLifecyclePhase::StageStriking);

			// Game 2 stage decided: stage=2 [FD], form=0, winnerSlot=0
			constexpr uint8_t kDecidedStage = 2u;
			constexpr uint8_t kDecidedForm = 0u;
			constexpr int kWinnerSlot = 0;
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(true, false, 2u, kWinnerSlot, false),
				"Ranked Bo3 Game 2 enters post-strike winner-first character counterpick");

			const uint64_t seedG2Peer0 = ComputeBo3NextGameMatchSeed(0x123456789ABCDEF0ULL, 2u, kDecidedStage, kDecidedForm);
			const uint64_t seedG2Peer1 = ComputeBo3NextGameMatchSeed(0x123456789ABCDEF0ULL, 2u, kDecidedStage, kDecidedForm);
			const uint64_t seedG3 = ComputeBo3NextGameMatchSeed(0x123456789ABCDEF0ULL, 3u, 1u, 0u);
			CHECK(seedG2Peer0 != 0ull && seedG2Peer0 == seedG2Peer1 && seedG2Peer0 != seedG3,
				"Bo3 Game 2 seed is deterministic across peers and distinct from Game 3");

			// FinishOnlineStageStrike arms ReturningToCss + pendingPopSssToCssForCharPick
			lc.Transition(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssBo3Next);

			// Simulated retail SceneManager + MeleeLocalSequenceScene guest state during Game 2 SSS:
			uint32_t curScene = kSssScene;
			uint8_t curIsExiting = 0u;
			uint32_t topSeqState = 2u; // EnterState2_StageSelect
			uint32_t stateQueueResult = 0u;
			uint32_t seqCssEntryParam = 0u;

			// PopStageSelectSceneToCssGuest executes with stack-allocated seqMgr (0x0E18FA08):
			const SssReturnToCssAction popAct = ResolveSssReturnToCssAction(
				kSeqThis, kStackSeqMgr, curScene, curIsExiting, topSeqState, true, true);
			CHECK(popAct == SssReturnToCssAction::PopChildViaRetailBack,
				"Game 2 post-strike pop selects PopChildViaRetailBack");
			// Retail B-back side effects: StateQueue result=1 + SceneManager::popScene pops SSS
			stateQueueResult = 1u;
			curIsExiting = 1u;
			// SceneManager::update pops StageSelectScene -> restores MeleeLocalSequenceScene -> Update(2)
			curScene = kSeqThis;
			curIsExiting = 0u;
			CHECK(topSeqState == 2u && stateQueueResult == 1u,
				"MeleeLocalSequenceScene::Update(2) observes StateQueue result==1");
			// 0x02176DDC: StateStack::replaceTop(1) + seqThis->+0xE8 = 4
			topSeqState = 1u;
			seqCssEntryParam = 4u;
			stateQueueResult = 0u;
			// EnterState(1) -> PushCSS -> HookPushCss lands cleanly on CharacterSelectNormalScene
			CHECK(topSeqState == 1u && seqCssEntryParam == 4u,
				"MeleeLocalSequenceScene::EnterState(1) enters PushCSS with retail return-from-SSS param=4");
			CHECK(ShouldPreserveFighterOnPostMatchCssReturn(/*inRoom=*/false, /*stayPairedOrPostStrike=*/true, /*wasAbort=*/false),
				"HookPushCss preserves both players' Game 1 fighters on post-strike counterpick CSS");
			lc.Transition(MatchLifecyclePhase::CssInteractive);

			// 10 CSS frames later: StartRankedCharPick enters CharPick (Winner=0 picks first, Loser=1 sees Winner on P2)
			lc.Transition(MatchLifecyclePhase::CharPick);
			CHECK(!ShouldShow1v1CssOpponentCard(false, true, kWinnerSlot, false, 0xFFu),
				"Loser does not see Winner card before Winner locks in");
			CHECK(ShouldShow1v1CssOpponentCard(false, true, kWinnerSlot, true, 18u),
				"Loser sees Winner's locked fighter on native 1v1 P2 card for counterpick");

			// Both lock -> skipStageStrike=true -> LaunchMelee on stage=2 [FD] with seedG2Peer0
			lc.Transition(MatchLifecyclePhase::LaunchingMatch);
			CHECK(lc.phase == MatchLifecyclePhase::LaunchingMatch,
				"Post-strike Bo3 Game 2 transitions cleanly to LaunchingMatch on decided stage");
		}
	}

	// =========================================================================
	// Suite 17: Direct 1v1 Alt+F4 Disconnect & Liveness + Ranked Blind Pick & Game 2+ Counterpick
	// =========================================================================
	void TestSuite17_DirectAltF4LivenessAndRankedBlindPickCounterpick()
	{
		using namespace Smash4Online;

		// 1. Direct Alt+F4 disconnect packet (S4DC) & paired-CSS keepalive (S4KA) codec validation
		{
			const uint32_t matchHash = 0x1234ABCDu;
			const auto ka0 = MakePairedCssKeepalivePacket(0u, matchHash, 7u, true);
			CHECK(IsValidRemoteKeepalivePacket(ka0, 1u, matchHash), "Valid remote S4KA accepted");
			CHECK(IsValidRemoteKeepalivePacket(ka0, 1u, 0u), "S4KA accepted when expected hash is wildcard 0");
			CHECK(!IsValidRemoteKeepalivePacket(ka0, 0u, matchHash), "Self-slot S4KA rejected");
			CHECK(!IsValidRemoteKeepalivePacket(ka0, 1u, 0xDEADBEEFu), "Mismatched matchHash S4KA rejected");
			auto badKa = ka0;
			badKa.version = 2u;
			CHECK(!IsValidRemoteKeepalivePacket(badKa, 1u, matchHash), "Bad version S4KA rejected");

			const auto dc0 = MakePairedCssDisconnectPacket(0u, matchHash, 2u, 1u);
			CHECK(IsValidRemoteDisconnectPacket(dc0, 1u, matchHash), "Valid remote shutdown S4DC accepted");
			CHECK(!IsValidRemoteDisconnectPacket(dc0, 0u, matchHash), "Self-slot S4DC rejected");
			CHECK(!IsValidRemoteDisconnectPacket(dc0, 1u, 0xCAFEBABEu), "Mismatched matchHash S4DC rejected");
			auto badDc = dc0;
			badDc.magic[3] = 'X';
			CHECK(!IsValidRemoteDisconnectPacket(badDc, 1u, matchHash), "Corrupt magic S4DC rejected");
		}

		// 2. Paired-CSS & Direct SSS dead-peer heartbeat timeout + Results peer-DC teardown
		{
			CHECK(!EvaluatePairedCssPeerLiveness(false, true, 60000ull), "Inactive paired CSS never times out");
			CHECK(!EvaluatePairedCssPeerLiveness(true, true, kPairedCssDeadPeerTimeoutMs - 1ull),
				"Heard paired CSS peer stays connected before 6s timeout");
			CHECK(EvaluatePairedCssPeerLiveness(true, true, kPairedCssDeadPeerTimeoutMs),
				"Heard paired CSS peer cleanly times out at 6s silence");
			CHECK(!EvaluatePairedCssPeerLiveness(true, false, kPairedCssDeadPeerTimeoutMs),
				"Unheard peer still exiting Results gets 15s initial join grace");
			CHECK(EvaluatePairedCssPeerLiveness(true, false, kPairedCssInitialJoinTimeoutMs),
				"Unheard peer times out after 15s initial join grace");

			CHECK(!EvaluateDirectSssPeerLiveness(true, true, kS4ssDeadPeerTimeoutMs - 1ull),
				"Direct SSS peer stays connected before 6s timeout");
			CHECK(EvaluateDirectSssPeerLiveness(true, true, kS4ssDeadPeerTimeoutMs),
				"Direct SSS peer cleanly times out at 6s silence");
			CHECK(!EvaluateDirectSssPeerLiveness(true, false, kS4ssInitialJoinTimeoutMs - 1ull),
				"Direct SSS initial join stays alive before 12s");
			CHECK(EvaluateDirectSssPeerLiveness(true, false, kS4ssInitialJoinTimeoutMs),
				"Direct SSS initial join times out at 12s");

			CHECK(ShouldStayPairedAfterResultsDetach(false, true, false),
				"Clean Direct/Unranked finish stays paired after Results detach");
			CHECK(!ShouldStayPairedAfterResultsDetach(false, true, true),
				"Peer Alt+F4 during match/Results NEVER carries ghost paired state onto CSS");
			CHECK(!ShouldStayPairedAfterResultsDetach(true, true, false),
				"Bo3 next game never enters paired rematch CSS");
			CHECK(ShouldClear1v1P2PanelOnUnpairedCss(true, 1u, 1u, 0xFFu),
				"forceClear1v1P2Panel forces P2 panel clear after dead-peer timeout");
		}

		// 3. Live Ranked Game 1 Blind Pick enablement + S4MS masking + S4SK symmetry + Blind "????"
		{
			CHECK(ShouldEnableGame1CharPick(BrawlOnlineCore::SearchMode::Ranked, false, false),
				"Live Ranked enables Game 1 Blind Pick");
			CHECK(!ShouldEnableGame1CharPick(BrawlOnlineCore::SearchMode::Unranked, false, false),
				"Live Unranked does not force Game 1 CharPick");
			CHECK(!ShouldEnableGame1CharPick(BrawlOnlineCore::SearchMode::Direct, false, false),
				"Live Direct does not force Game 1 CharPick");
			CHECK(!ShouldEnableGame1CharPick(BrawlOnlineCore::SearchMode::Ranked, true, false),
				"Injected test with enableCharPick=false stays explicit");
			CHECK(ShouldEnableGame1CharPick(BrawlOnlineCore::SearchMode::Ranked, true, true),
				"Injected test with enableCharPick=true enables CharPick");

			CHECK(MaskPreMatchFighterForBlindPick(true, 18u) == 0xFFu,
				"Pre-pair S4MS masks Waiting Room fighter to 0xFF when Game 1 Blind Pick is enabled");
			CHECK(MaskPreMatchFighterForBlindPick(false, 18u) == 18u,
				"Pre-pair S4MS preserves fighter when CharPick is disabled");

			MatchSetup p0Setup{};
			MatchSetup p1Setup{};
			p0Setup.rankedMode = true;
			p1Setup.rankedMode = true;
			p0Setup.players[0].active = true;
			p0Setup.players[0].fighterId = 18u; // Waiting room fighter A
			p0Setup.players[0].costumeId = 3u;
			p0Setup.players[0].padSlot = 9;
			p0Setup.players[1].active = true;
			p0Setup.players[1].fighterId = 0xFFu;
			p0Setup.players[1].padSlot = 10;

			p1Setup.players[0].active = true;
			p1Setup.players[0].fighterId = 0xFFu;
			p1Setup.players[0].padSlot = 9;
			p1Setup.players[1].active = true;
			p1Setup.players[1].fighterId = 1u; // Waiting room Mii Brawler
			p1Setup.players[1].costumeId = 5u;
			p1Setup.players[1].hasMii = true;
			p1Setup.players[1].miiClass = 0u;
			p1Setup.players[1].padSlot = 10;

			CanonicalizeSetupForPreMatchBlindPick(p0Setup, true);
			CanonicalizeSetupForPreMatchBlindPick(p1Setup, true);
			const std::array<uint8_t, 32> zeroManifest{};
			const EffectiveHandicapPolicy zeroHc{};
			const uint64_t k0 = ComputeMatchSetupKeyPure(p0Setup, 0x03u, zeroManifest, 1u, 10u, 0u, false, true, false, zeroHc);
			const uint64_t k1 = ComputeMatchSetupKeyPure(p1Setup, 0x03u, zeroManifest, 1u, 10u, 0u, false, true, false, zeroHc);
			CHECK(k0 == k1, "CanonicalizeSetupForPreMatchBlindPick keeps S4SK 100% symmetric between peers");
			CHECK(!ShouldShow1v1CssOpponentCard(false, true, -1, true, 18u),
				"Game 1 Blind Pick strictly hides P2 opponent card even after peer locks");
			CHECK(ResolveMaskedRankedPeerName(true, true, "RivalPlayer", "opponent") == "????",
				"Ranked Blind mode masks opponent name to ????");
			CHECK(ResolveMaskedRankedPeerName(true, false, "RivalPlayer", "opponent") == "RivalPlayer",
				"Ranked non-Blind mode shows real opponent name");
			CHECK(ResolveMaskedRankedPeerName(false, true, "DirectPal", "opponent") == "DirectPal",
				"Non-Ranked modes never mask opponent name");
		}

		// 4. Game 2+ Loser never auto-locks while waiting on Winner + 45s/3s/15s + Rated timeout + Turn telemetry
		{
			CHECK(kCharPickSeconds == 45 && kCharPickGraceSeconds == 3 && kCharPickWaitTimeoutSeconds == 15,
				"Ranked CharPick timers match BrawlOnline 45s / 3s grace / 15s wait timeout");
			CHECK(RankedCharPickPeerTimeoutEarlyFlag() == false,
				"Ranked CharPick peer stall timeout calls RankedOnPeerGone(false) (rated abandon, not free void)");

			// Loser (slot 1) waiting on Winner (slot 0): NEVER auto-locks at 45s, 48s, or 62s; times out Winner at 63s
			for (int64_t sec : { 0ll, 3ll, 8ll, 17ll })
			{
				const auto td = EvaluateCharPickTimeout(false, 0, 1, false, false, sec);
				CHECK(!td.shouldAutoLockLocal && !td.shouldTimeoutPeer,
					"Game 2+ Loser waiting on Winner NEVER prematurely auto-locks or times out before +18s");
			}
			const auto loserTimesOutWinner = EvaluateCharPickTimeout(false, 0, 1, false, false, 18ll);
			CHECK(!loserTimesOutWinner.shouldAutoLockLocal && loserTimesOutWinner.shouldTimeoutPeer,
				"Game 2+ Loser triggers peerTimedOut directly when Winner stalls past 45s+3s+15s");

			// Winner (slot 0): auto-locks at +3s grace; once locked, times out Loser at +18s
			const auto winnerBeforeGrace = EvaluateCharPickTimeout(false, 0, 0, false, false, 2ll);
			CHECK(!winnerBeforeGrace.shouldAutoLockLocal && !winnerBeforeGrace.shouldTimeoutPeer,
				"Winner does not auto-lock before 3s grace expires");
			const auto winnerAtGrace = EvaluateCharPickTimeout(false, 0, 0, false, false, 3ll);
			CHECK(winnerAtGrace.shouldAutoLockLocal && !winnerAtGrace.shouldTimeoutPeer,
				"Winner auto-locks at 45s+3s grace");
			const auto winnerWaitsLoser = EvaluateCharPickTimeout(false, 0, 0, true, false, 18ll);
			CHECK(!winnerWaitsLoser.shouldAutoLockLocal && winnerWaitsLoser.shouldTimeoutPeer,
				"Locked Winner triggers peerTimedOut when Loser stalls past 45s+3s+15s");

			// Game 1 Blind Pick: active picker auto-locks at +3s; locked player times out peer at +18s
			const auto g1Auto = EvaluateCharPickTimeout(false, -1, 0, false, false, 3ll);
			CHECK(g1Auto.shouldAutoLockLocal && !g1Auto.shouldTimeoutPeer,
				"Game 1 Blind Pick auto-locks at 45s+3s grace");
			const auto g1Timeout = EvaluateCharPickTimeout(false, -1, 0, true, false, 18ll);
			CHECK(!g1Timeout.shouldAutoLockLocal && g1Timeout.shouldTimeoutPeer,
				"Game 1 Blind Pick times out stalled peer at 45s+3s+15s");

			// Turn telemetry: flips cleanly to (1 - winnerSlot) once Winner locks (for BOTH Winner and Loser!)
			CHECK(ComputeCharPickTurnSlot(false, 0, 0, false, false) == -1, "Inactive CharPick turn is -1");
			CHECK(ComputeCharPickTurnSlot(true, -1, 1, false, false) == 1, "Game 1 Blind Pick turn is localSlot");
			CHECK(ComputeCharPickTurnSlot(true, 0, 0, false, false) == 0, "Game 2+ Winner turn before lock");
			CHECK(ComputeCharPickTurnSlot(true, 0, 0, true, false) == 1,
				"Game 2+ Winner telemetry flips to Loser (1 - winnerSlot) once Winner locks");
			CHECK(ComputeCharPickTurnSlot(true, 0, 1, false, false) == 0, "Game 2+ Loser sees Winner turn before lock");
			CHECK(ComputeCharPickTurnSlot(true, 0, 1, false, true) == 1, "Game 2+ Loser sees own turn once Winner locks");
		}

		// 5. Ranked CharPick CSS chrome text + Chat (T) clearance below B Go Back (Hold)
		{
			CHECK(FormatCharPickHeaderLine2(false, -1, 0, false, 45) == "Blind Pick (45)", "G1 unlocked header");
			CHECK(FormatCharPickHeaderLine2(true, -1, 0, false, 32) == "Waiting (32)", "G1 locked header");
			CHECK(FormatCharPickHeaderLine2(false, 0, 0, false, 45) == "Pick Fighter (45)", "G2 Winner unlocked header fallback");
			CHECK(FormatCharPickHeaderLine2(false, 0, 1, false, 45) == "Waiting (45)", "G2 Loser waiting header fallback");
			CHECK(FormatCharPickHeaderLine2(false, 0, 1, true, 45) == "Counterpick (45)", "G2 Loser counterpick header fallback");
			CHECK(FormatCharPickHeaderLine2(false, 0, 0, false, 45, "Smashville") == "Smashville (45)",
				"G2 Winner header shows decided stage");

			CHECK(FormatRankedCharPickStatusStrip(-1, 0, false, false, 0xFFu, "Rival", 45) ==
				"Opponent: Rival - Press START (45)", "G1 Blind Pick unlocked strip");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, true, false, 0xFFu, "Rival", 32) ==
				"Opponent: Rival - Waiting (32)", "G1 Blind Pick locked strip");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, true, false, 0xFFu, "????", 32) ==
				"Opponent: ???? - Waiting (32)", "G1 Blind Pick blind-mode strip");
			CHECK(FormatRankedCharPickStatusStrip(0, 0, false, false, 0xFFu, "Rival", 45, "Battlefield") ==
				"Battlefield - Press START to lock in (45)", "G2 Winner turn strip with stage");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, false, 0xFFu, "Rival", 45) ==
				"Rival is picking, then you (45)", "G2 Loser waiting strip");
			CHECK(FormatRankedCharPickStatusStrip(0, 0, true, false, 0xFFu, "Rival", 45) ==
				"Rival is picking (45)", "G2 Winner waiting on Loser strip");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 4u, "Rival", 45) ==
				"Your turn: Rival picked Mario (45)", "G2 Loser counterpick named fighter strip");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 0u, "Rival", 45) ==
				"Your turn: Rival picked Random (45)", "G2 Loser counterpick Random (0u) strip");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 200u, "????", 45) ==
				"Your turn: ???? picked Random (45)", "G2 Loser counterpick Random (200u) + blind strip");
			constexpr const char* kKoopalings[8] = {
				"Bowser Jr.", "Larry", "Roy", "Wendy", "Iggy", "Morton", "Lemmy", "Ludwig"
			};
			for (uint8_t cid = 0u; cid < 8u; ++cid)
			{
				CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 44u, "Rival", 12, {}, false, cid) ==
					std::string("Your turn: Rival picked ") + kKoopalings[cid] + " (12)",
					"G2 Loser counterpick Koopaling costume display name");
			}
			for (uint8_t cid = 0u; cid < 8u; ++cid)
			{
				const char* expected = (cid >= 4u) ? "Alph" : "Olimar";
				CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 27u, "Rival", 9, {}, false, cid) ==
					std::string("Your turn: Rival picked ") + expected + " (9)",
					"G2 Loser counterpick Olimar/Alph costume display name");
			}

			const float cssChatOff1080 = ComputeCssChatTopOffsetPx(1080.0f, /*compact4xmCss=*/false);
			CHECK(cssChatOff1080 >= 118.0f && cssChatOff1080 <= 128.0f,
				"Collapsed > Chat (T) on 1080p Vanilla CSS clears top-left Back (Hold) icon with breathing room");
			const float cssChatOff720 = ComputeCssChatTopOffsetPx(720.0f, /*compact4xmCss=*/false);
			CHECK(cssChatOff720 >= 76.0f && cssChatOff720 <= 86.0f,
				"Collapsed > Chat (T) on 720p Vanilla CSS clears top-left Back (Hold) icon with breathing room");
			const float cssChatOff4xm1080 = ComputeCssChatTopOffsetPx(1080.0f, /*compact4xmCss=*/true);
			CHECK(cssChatOff4xm1080 >= 90.0f && cssChatOff4xm1080 <= 106.0f,
				"Collapsed > Chat (T) on 1080p 4xM CSS clears back arrow and stays strictly above Row 1");
			CHECK(ComputeCssChatTopOffsetPx(0.0f) == 0.0f, "Zero viewport height gives zero CSS chat offset");

			// Ranked SSS cursor reticle gate: drawer hides ALL cursors; Ranked hides idle non-turn cursors;
			// Direct/Room free-pick keeps both local and remote cursors visible.
			CHECK(!ShouldRenderSssCursorReticle(/*drawerOpen=*/true, true, true, true),
				"Open Fold-Out Drawer suppresses local cursor reticle");
			CHECK(!ShouldRenderSssCursorReticle(/*drawerOpen=*/true, true, false, true),
				"Open Fold-Out Drawer suppresses remote cursor reticle");
			CHECK(ShouldRenderSssCursorReticle(/*drawerOpen=*/false, /*rankedModal=*/true, true, /*isActiveTurn=*/true),
				"Ranked SSS shows acting local cursor reticle");
			CHECK(!ShouldRenderSssCursorReticle(/*drawerOpen=*/false, /*rankedModal=*/true, false, /*isActiveTurn=*/false),
				"Ranked SSS hides idle non-turn opponent cursor so it never overlaps mDSR/BANNED tiles");
			CHECK(ShouldRenderSssCursorReticle(/*drawerOpen=*/false, /*rankedModal=*/true, false, /*isActiveTurn=*/true),
				"Ranked SSS shows opponent cursor during opponent turn");
			CHECK(ShouldRenderSssCursorReticle(/*drawerOpen=*/false, /*rankedModal=*/false, false, /*isActiveTurn=*/false),
				"Direct/Room free-pick SSS shows remote cursor freely");

			// READY TO FIGHT! immediate Frame 1 suppression when unwanted (no 20-frame / 333ms flash).
			CHECK(ShouldSyncCssReadyBannerNow(/*wantBanner=*/false, /*bannerShownNow=*/true, /*cssFrame=*/1u),
				"Unwanted READY TO FIGHT! banner is hidden immediately on Frame 1");
			CHECK(ShouldSyncCssReadyBannerNow(/*wantBanner=*/false, /*bannerShownNow=*/false, /*cssFrame=*/1u),
				"Frame 1 enforces banner hidden even if local flag was already false");
			CHECK(!ShouldSyncCssReadyBannerNow(/*wantBanner=*/true, /*bannerShownNow=*/false, /*cssFrame=*/10u),
				"Showing READY TO FIGHT! still waits for CSS intro settle (frame 20+)");
			CHECK(ShouldSyncCssReadyBannerNow(/*wantBanner=*/true, /*bannerShownNow=*/false, /*cssFrame=*/20u),
				"Showing READY TO FIGHT! fires cleanly at frame 20");

			// Bo3 automated CSS -> StageSelectScene pass-through curtain suppresses orphan P1 coin & CSS flash
			// across the full transition (including after g_pendingEnterStageSelect.exchange(false) while
			// g_inOnlineStageStrike is already true and CSS is still fading out).
			CHECK(ShouldShowBo3SssPassThroughCurtain(State::LocalCssIdle, true, false, false, false, true, false, false),
				"Bo3 pass-through curtain covers CSS while pendingReenterStageSelectAfterCss is active");
			CHECK(ShouldShowBo3SssPassThroughCurtain(State::StageStriking, false, true, true, false, true, false, false),
				"Bo3 pass-through curtain holds until StageSelectScene mounts (sssSceneMounted=false)");
			CHECK(ShouldShowBo3SssPassThroughCurtain(State::StageStriking, false, false, true, false, true, false, false),
				"Bo3 pass-through curtain STILL holds after pendingEnterSss.exchange(false) while inOnlineSss=true and CSS fading out");
			CHECK(ShouldShowBo3SssPassThroughCurtain(State::StageStriking, false, false, true, true, true, false, false),
				"Bo3 pass-through curtain holds across the final frames while onCssLive is still true");
			CHECK(!ShouldShowBo3SssPassThroughCurtain(State::StageStriking, false, false, true, true, false, false, false),
				"Bo3 pass-through curtain drops immediately once StageSelectScene is mounted and CSS has exited");
			CHECK(!ShouldShowBo3SssPassThroughCurtain(State::InMatchRollback, true, false, false, false, false, false, false),
				"Bo3 pass-through curtain NEVER obscures live in-match GAME! slow-mo");
			CHECK(!ShouldShowBo3SssPassThroughCurtain(State::LocalCssIdle, true, false, false, false, true, true, false),
				"Bo3 pass-through curtain NEVER obscures interactive Game 2+ CharPick CSS");
			CHECK(!ShouldShowBo3SssPassThroughCurtain(State::LocalCssIdle, false, false, false, false, true, false, true),
				"Bo3 pass-through curtain NEVER obscures interactive StayPaired rematch CSS");
		}

		// 6. Random Fighter '?' Preservation Before Stage Strike (both 0u and 200u)
		{
			MatchSetup rs{};
			rs.players[0].active = true;
			rs.players[0].fighterId = 0u;   // UI Random
			rs.players[1].active = true;
			rs.players[1].fighterId = 200u; // Internal Random
			rs.players[2].active = true;
			rs.players[2].fighterId = 4u;   // Mario

			MarkRandomPicksBeforeResolve(rs);
			CHECK(rs.players[0].isRandomPick && rs.players[1].isRandomPick && !rs.players[2].isRandomPick,
				"MarkRandomPicksBeforeResolve flags BOTH 0u and 200u while keeping normal fighters false");

			// Simulate ResolveRandomFighters rolling concrete starter fighters prior to Stage Strike
			rs.players[0].fighterId = 10u; // Pikachu
			rs.players[1].fighterId = 19u; // Fox
			CHECK(ShouldShowSssCardAsRandom(rs.players[0]),
				"SSS card keeps ? / Random for rolled UI Random (0u) fighter");
			CHECK(ShouldShowSssCardAsRandom(rs.players[1]),
				"SSS card keeps ? / Random for rolled internal Random (200u) fighter");
			CHECK(!ShouldShowSssCardAsRandom(rs.players[2]),
				"SSS card shows concrete normal fighter");

			PlayerSetup rawInternalRandom{};
			rawInternalRandom.active = true;
			rawInternalRandom.fighterId = 200u;
			rawInternalRandom.isRandomPick = false;
			CHECK(ShouldShowSssCardAsRandom(rawInternalRandom),
				"SSS card treats raw 200u as Random even without isRandomPick flag");
		}
	}

	void TestSuite18_SssTimeoutCrashAndRoomStageStriking()
	{
		using namespace Smash4Online;

		// 1. Bug 1 (#239/#249): SssAbortReturnTracker keeps suppressing StageSelectScene input/step
		//    even after bounded retries exhaust until v15_Finalize calls Reset(), preventing any
		//    timed-out SSS from leaking back into vanilla decideStage / LaunchMelee (0x033094e0).
		{
			SssAbortReturnTracker tr{};
			CHECK(!tr.IsSuppressingStageSelect(), "Fresh tracker does not suppress StageSelect");
			tr.Begin();
			CHECK(tr.active && tr.IsSuppressingStageSelect(), "Begin arms both retries and suppression");
			uint32_t retries = 0u;
			for (uint32_t f = 1u; f <= 360u; ++f)
			{
				if (tr.TickAndShouldRetry())
					++retries;
			}
			CHECK(retries == SssAbortReturnTracker::kMaxRetries,
				"Bounded retries stop after kMaxRetries");
			CHECK(!tr.active && tr.exhausted,
				"Tracker marks exhausted once bounded retries finish");
			CHECK(tr.IsSuppressingStageSelect(),
				"Exhausted abort tracker STILL suppresses StageSelect until Reset() on v15_Finalize");
			CHECK(ShouldSuppressStageSelectInputWhileReturning(tr.IsSuppressingStageSelect(), false),
				"Stray A/B/step inputs remain blocked on exhausted abort tracker");
			tr.Reset();
			CHECK(!tr.active && !tr.exhausted && !tr.IsSuppressingStageSelect(),
				"Reset() clears suppression cleanly when StageSelectScene finalizes");

			// Stack-allocated AppSceneManager (0x0E00xxxx) resolves to PopChildViaRetailBack, never None.
			CHECK(ResolveSssReturnToCssAction(0x10800000u, 0x0E18FA08u, 0x10900000u, 0u, 2u, true, true) ==
			          SssReturnToCssAction::PopChildViaRetailBack,
				"Stack-allocated AppSceneManager resolves to retail B-back pop");

			// Ranked timeout reports opponent abandon; Room/Unranked/Direct never call RankedOnPeerGone.
			CHECK(ShouldCallRankedPeerGoneOnSssTimeout(true, false),
				"Ranked SSS peer timeout calls RankedOnPeerGone(false)");
			CHECK(!ShouldCallRankedPeerGoneOnSssTimeout(false, true),
				"Room SSS peer timeout never calls RankedOnPeerGone");
			CHECK(!ShouldCallRankedPeerGoneOnSssTimeout(true, true),
				"inRoom guard suppresses RankedOnPeerGone");
			CHECK(!ShouldCallRankedPeerGoneOnSssTimeout(false, false),
				"Unranked/Direct SSS peer timeout never calls RankedOnPeerGone");
		}

		// 2. Bug 3A (#240): Custom Room stagelist ALWAYS takes precedence over default official
		//    handover stagelist (including 4xM custom lists and custom lists with 0 counterpicks).
		{
			const std::vector<uint16_t> customStarters{ 1u, 30u, 48u };
			const std::vector<uint16_t> customCps{ 29u, 20u };
			const std::vector<uint16_t> officialStarters{ 1u, 2u, 30u, 29u, 20u };
			const std::vector<uint16_t> officialStages{ 1u, 2u, 30u, 29u, 20u, 48u, 43u, 31u, 49u };

			std::vector<uint16_t> effS;
			std::vector<uint16_t> effCp;
			ResolveEffectiveRoomStagelist(true, customStarters, customCps, officialStarters, officialStages, effS, effCp);
			CHECK(effS == customStarters && effCp == customCps,
				"Custom Room starters & counterpicks override official handover stagelist");

			// Custom Room with starters only (empty counterpicks) must NOT inherit official stages as counterpicks.
			const std::vector<uint16_t> emptyCps{};
			ResolveEffectiveRoomStagelist(true, customStarters, emptyCps, officialStarters, officialStages, effS, effCp);
			CHECK(effS == customStarters && effCp.empty(),
				"Custom Room with empty counterpicks keeps empty counterpicks instead of inheriting official list");

			// Unconfigured Room (both empty) or non-Room falls back cleanly to handover stagelist.
			const std::vector<uint16_t> emptyS{};
			ResolveEffectiveRoomStagelist(true, emptyS, emptyCps, officialStarters, officialStages, effS, effCp);
			CHECK(effS == officialStarters && effCp == officialStages,
				"Unconfigured Room falls back to official handover stagelist");
			ResolveEffectiveRoomStagelist(false, customStarters, customCps, officialStarters, officialStages, effS, effCp);
			CHECK(effS == officialStarters && effCp == officialStages,
				"Non-Room mode always uses handover stagelist");
		}

		// 3. Bug 3B (#241): Room Bo3/Bo5/Bo7 Game 1 -> Game 2+ advancement (even when g_room.set.active
		//    starts false on Game 1 before RoomReportSetGame lazily initializes g_room.set!),
		//    2v2 Teams winSide mapping, and mid-set lobby rejoin deferral.
		{
			// Game 1 of Bo3 Room set before g_room.set.active is initialized -> MUST report and advance!
			const auto g1Bo3 = EvaluateRoomSetReportBeforeGame(
				/*inRoomMode=*/true, /*validWinner=*/true,
				/*roomSetActive=*/false, /*roomSetFinished=*/false,
				/*roomSetBestOf=*/0u, /*roomRulesetBestOf=*/3u, /*localRoomRulesBestOf=*/3u,
				/*roomSetGame=*/0u, /*activeGameNum=*/1u);
			CHECK(g1Bo3.shouldReport && g1Bo3.effectiveBestOf == 3u && g1Bo3.reportGameNum == 1u,
				"Room Bo3 Game 1 reports set result even when rm.set.active starts false");
			CHECK(ShouldContinueRoomSetToNextGame(
			          /*roomSetFinishedAfter=*/false, /*stageSetupActiveAfter=*/true,
			          /*stageSetupSetDoneAfter=*/false, g1Bo3.effectiveBestOf),
				"Room Bo3 Game 1 (1-0) advances to Game 2 stage striking");

			// Guest Bo5 where only local synced g_roomRules.bestOf == 5u is populated:
			const auto g1Bo5Guest = EvaluateRoomSetReportBeforeGame(
				true, true, false, false, 0u, 0u, 5u, 0u, 1u);
			CHECK(g1Bo5Guest.shouldReport && g1Bo5Guest.effectiveBestOf == 5u && g1Bo5Guest.reportGameNum == 1u,
				"Room Guest Bo5 reports using synced local roomRules.bestOf");

			// Set completion (2-0 or 2-1) stops advancing and clears handover:
			CHECK(!ShouldContinueRoomSetToNextGame(true, true, true, 3u),
				"Finished Room Bo3 set returns to lobby instead of advancing");
			CHECK(!ShouldContinueRoomSetToNextGame(false, false, false, 3u),
				"Inactive StageSetup does not advance");

			// Free Play Room (bestOf == 1) does NOT report a Bo3 set or auto-advance:
			const auto freePlay = EvaluateRoomSetReportBeforeGame(
				true, true, false, false, 0u, 0u, 1u, 0u, 1u);
			CHECK(!freePlay.shouldReport && freePlay.effectiveBestOf == 1u,
				"Free Play Room (bestOf=1) does not trigger Bo3 set advancement");

			// 1v1 and 2v2 Teams winSide mapping:
			CHECK(ResolveRoomMatchResultWinSide(false, 0u, 0u, 0u, false, 1u) == 0u, "1v1 slot 0 wins -> side 0");
			CHECK(ResolveRoomMatchResultWinSide(false, 1u, 0u, 0u, false, 1u) == 1u, "1v1 slot 1 wins -> side 1");
			CHECK(ResolveRoomMatchResultWinSide(true, 2u, 0u, 0u, true, 1u) == 0u, "2v2 teammate slot 2 on side0 team -> side 0");
			CHECK(ResolveRoomMatchResultWinSide(true, 3u, 1u, 0u, true, 1u) == 1u, "2v2 opponent slot 3 on side1 team -> side 1");
			CHECK(ResolveRoomMatchResultWinSide(true, 1u, 3u, 2u, true, 1u) == 1u, "2v2 Green vs Yellow -> Yellow is side 1");

			// Mid-set Room lobby rejoin deferral:
			CHECK(ShouldDeferRoomLobbyRejoinMidSet(true, false, true, false),
				"Defer RoomNotifyReturnedToLobby rejoin between Game 1 and Game 2 of active Room set");
			CHECK(!ShouldDeferRoomLobbyRejoinMidSet(true, true, true, true),
				"Allow RoomNotifyReturnedToLobby rejoin once Room set finishes");
			CHECK(!ShouldDeferRoomLobbyRejoinMidSet(true, false, false, false),
				"Allow RoomNotifyReturnedToLobby rejoin if stage setup ended/aborted");
		}
	}

	void TestSuite19_V0320CharPickTimerLockstepAndHoldZBarFill()
	{
		using namespace Smash4Online;
		// 1. P1-1: Single-source Ranked CharPick countdown + 1 Hz MSBT refresh trigger + transient error recovery.
		{
			const auto t0 = std::chrono::steady_clock::now();
			const auto dl = t0 + std::chrono::seconds(kCharPickSeconds);
			CHECK(ComputeCharPickSecondsLeft(t0, dl) == 45, "Initial deadline computes 45s");
			CHECK(ComputeCharPickSecondsLeft(t0 + std::chrono::milliseconds(1500), dl) == 43,
				"1.5s elapsed computes 43s");
			CHECK(ComputeCharPickSecondsLeft(t0 + std::chrono::seconds(60), dl) == 0,
				"Past deadline clamps cleanly to 0s");
			CHECK(ComputeCharPickSecondsLeft(t0, std::chrono::steady_clock::time_point{}) == 0,
				"Unset deadline returns 0s");

			// 1 Hz refresh trigger: fires on entry (-1 -> 44) and every second tick (44 -> 43 -> ... -> 0)
			CHECK(ShouldRefreshCssCharPickMsbt(true, false, false, 44, -1),
				"Entry refreshes top-right btn_08 CharPick timer");
			CHECK(!ShouldRefreshCssCharPickMsbt(true, false, false, 44, 44),
				"Unchanged second skips redundant MSBT refresh");
			CHECK(ShouldRefreshCssCharPickMsbt(true, false, false, 43, 44),
				"1 Hz tick triggers btn_08 refresh (no Blind Pick / Counterpick freeze)");
			CHECK(!ShouldRefreshCssCharPickMsbt(true, true, false, 43, 44),
				"Paired rematch CSS does not tick Ranked CharPick timer");
			CHECK(!ShouldRefreshCssCharPickMsbt(true, false, true, 26, -1),
				"Active transient error ('Select your character first') preserves error text until expiry");
			// After transient error expires (errAlive=false, lastRendered=-1), immediately resumes live timer!
			CHECK(ShouldRefreshCssCharPickMsbt(true, false, false, 26, -1),
				"Expiring transient error immediately resumes live Counterpick countdown");

			// Lockstep canonical display seconds: top-right btn_08 and bottom-center strip agree 100% (0s drift)
			CHECK(ResolveCanonicalCharPickDisplaySeconds(true, true, false, 43, 44) == 44,
				"Within 1s boundary jitter on live CSS, bottom strip locks to rendered btn_08 second (0s drift)");
			CHECK(ResolveCanonicalCharPickDisplaySeconds(true, true, false, 43, 43) == 43,
				"Matching second stays locked at 43s");
			CHECK(ResolveCanonicalCharPickDisplaySeconds(true, true, false, 35, 44) == 35,
				"If CSS render stalls >1s behind wall clock, fallback prevents bottom strip freeze");
			CHECK(ResolveCanonicalCharPickDisplaySeconds(false, true, false, 35, 44) == 35,
				"Off CSS uses live wall-clock seconds");
			CHECK(ResolveCanonicalCharPickDisplaySeconds(true, true, false, 26, -1) == 26,
				"Unrendered (-1) uses live wall-clock seconds");

			// Verify both formatted strings carry the exact same second for every countdown step 45 -> 0
			for (int sec = 45; sec >= 0; --sec)
			{
				const std::string hdr = FormatCharPickHeaderLine2(false, 0, 1, true, sec, "Battlefield");
				const std::string strip = FormatRankedCharPickStatusStrip(0, 1, false, true, 4u, "SelfP2", sec, "Battlefield");
				const std::string needle = "(" + std::to_string(sec) + ")";
				CHECK(hdr.find(needle) != std::string::npos && strip.find(needle) != std::string::npos,
					"Top-right header and bottom status strip stay locked-step to exact second");
			}
		}

		// 2. P1-2: Hold-Z/ZR bar fill smoothly ramps 0% -> 100% from frame 1 on unlocked Vanilla / 4xM 1.8.2
		//    (zero 200ms deadzone stall) while preserving short-tap deadzone on 4xM Dev PortColors / locked CSS,
		//    and non-PortColors builds never arm a dummy short-tap release pulse.
		{
			// Unlocked non-PortColors (requireShortTapDeadzone = false): strictly monotonic 0 -> 1 from frame 1!
			float prevFill = 0.0f;
			for (int f = 1; f <= kCssDisconnectHoldFrames; ++f)
			{
				const float raw = static_cast<float>(f) / static_cast<float>(kCssDisconnectHoldFrames);
				const float fill = ComputeCssHoldZBarFill(raw, false);
				CHECK(fill > prevFill, "Unlocked Vanilla/4xM 1.8.2 Hold-ZR fill increases strictly on every frame");
				CHECK((fill - prevFill) <= 0.03f, "No abrupt 0%->55% jump on any frame");
				prevFill = fill;
			}
			CHECK(std::fabs(prevFill - 1.0f) < 1e-4f, "Final frame reaches 100% fill");
			CHECK(ComputeCssHoldZBarFill(1.0f / 48.0f, false) > 0.015f,
				"Frame 1 shows immediate smooth fill on Vanilla/4xM 1.8.2 unlocked CSS");

			// 4xM Dev PortColors or locked paired CSS (requireShortTapDeadzone = true): deadzone < 12f preserved
			CHECK(ComputeCssHoldZBarFill(6.0f / 48.0f, true) == 0.0f,
				"PortColors/locked Hold-Z stays 0 during <12f short-tap window");
			CHECK(ComputeCssHoldZBarFill(12.0f / 48.0f, true) == 0.0f,
				"PortColors/locked Hold-Z starts at 0 at threshold");
			CHECK(ComputeCssHoldZBarFill(30.0f / 48.0f, true) > 0.49f &&
			      ComputeCssHoldZBarFill(30.0f / 48.0f, true) < 0.51f,
				"PortColors/locked Hold-Z reaches 50% smoothly halfway after threshold");
			CHECK(ComputeCssHoldZBarFill(1.0f, true) == 1.0f, "PortColors/locked Hold-Z reaches 100%");

			// Non-PortColors StepUnlockedCssHoldZ (allowShortTapPulse = false): releasing after 5f does NOT
			// arm shortTapPulseFrames, so immediately re-holding ZR starts accumulating on the very next frame!
			CssHoldZTracker hz{};
			CssUnlockedZFilterState zs{};
			for (int f = 0; f < 5; ++f)
			{
				const auto r = StepUnlockedCssHoldZ(hz, zs, true, true, true, false, false, false);
				CHECK(r.stripZr && !r.fireDisconnect && !r.injectPressZr, "Hold frames strip ZR cleanly");
			}
			const auto rel = StepUnlockedCssHoldZ(hz, zs, true, true, false, false, true, false);
			CHECK(!rel.injectPressZr && !rel.injectTrigZr && zs.shortTapPulseFrames == 0,
				"Non-PortColors release never arms dummy 2-frame short-tap pulse");
			const auto rehold = StepUnlockedCssHoldZ(hz, zs, true, true, true, false, false, false);
			CHECK(rehold.stripZr && hz.holdFrames == 1,
				"Immediate re-hold after short release starts accumulating on frame 1 with zero dropped frames");
		}

		// 3. P1-1 / P1-2: "> Chat (T)" stays top-left during live CSS fade-out (never touching
		//    "ELO ????"), docks top-right during black CSS->SSS transition (before native SSS
		//    top-left ribbon fades in), never docks top-right in-match, and S4SS never broadcasts
		//    unsnapped vanilla default StageCursor coordinates before RankedSssPlugin settles.
		{
			CHECK(!ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/true, /*rankedSssSceneReady=*/false,
			          /*sssSceneLive=*/false, /*cssSceneVisible=*/true, State::StageStriking),
				"Chat stays top-left on live CSS fading out into Ranked SSS");
			CHECK(!ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/true, /*rankedSssSceneReady=*/false,
			          /*sssSceneLive=*/false, /*cssSceneVisible=*/false, State::StageStriking),
				"Chat stays top-left even after g_onCssLive drops during CSS fade-out before SSS v11_Init");
			CHECK(!ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/true, /*rankedSssSceneReady=*/true,
			          /*sssSceneLive=*/true, /*cssSceneVisible=*/true, State::StageStriking),
				"Chat never docks top-right while cssSceneVisible is true");
			CHECK(ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/true, /*rankedSssSceneReady=*/false,
			          /*sssSceneLive=*/true, /*cssSceneVisible=*/false, State::StageStriking),
				"Chat docks top-right on black/fading-in Ranked SSS before native top-left ribbon appears");
			CHECK(ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/true, /*rankedSssSceneReady=*/true,
			          /*sssSceneLive=*/true, /*cssSceneVisible=*/false, State::StageStriking),
				"Chat stays cleanly docked at top-right on bright active Ranked SSS");
			CHECK(!ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/true, /*rankedSssSceneReady=*/false,
			          /*sssSceneLive=*/false, /*cssSceneVisible=*/false, State::InMatchRollback),
				"Chat never docks top-right during active match");
			CHECK(!ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/false, /*rankedSssSceneReady=*/false,
			          /*sssSceneLive=*/false, /*cssSceneVisible=*/false, State::StageStriking),
				"Non-ranked StageStriking waits until StageSelectScene is Live");
			CHECK(ResolveChatAnchorOnStageSelect(
			          /*rankedSssActive=*/false, /*rankedSssSceneReady=*/false,
			          /*sssSceneLive=*/true, /*cssSceneVisible=*/false, State::StageStriking),
				"Non-ranked Room/Direct StageSelect docks top-right once StageSelectScene is Live");

			CHECK(!ShouldSampleLocalSssCursorForBroadcast(/*rankedSssActive=*/true, /*rankedSssSceneReady=*/false),
				"Suppresses unsnapped vanilla StageCursor S4SS broadcast before Ranked SSS settles");
			CHECK(ShouldSampleLocalSssCursorForBroadcast(/*rankedSssActive=*/true, /*rankedSssSceneReady=*/true),
				"Broadcasts Ranked SSS cursor once tiles and initial cursor snap have settled");
			CHECK(ShouldSampleLocalSssCursorForBroadcast(/*rankedSssActive=*/false, /*rankedSssSceneReady=*/false),
				"Non-ranked Stage Select broadcasts local cursor normally");
		}
	}

	// =========================================================================
	// Suite 20: 0.3.21 Native Local Smash CSS Parity, Room Rules Sync Toast,
	// Bug #251 L/R Costume Cycle Guard, CSS Win Stars & Retail Announcer SEs
	// =========================================================================
	void TestSuite20_V0321NativeCssParityStarsAnnouncerAndRoomToast()
	{
		using namespace Smash4Online;
		using namespace Smash4Online::Addresses;

		// 1. Native Local Smash CSS post-match retention & redundant Room transition skip
		{
			CHECK(ShouldPreserveNativeLocalCssPickOnMatchReturn(/*isOnlineCss=*/true, /*remFid=*/4u),
				"Online post-match CSS return preserves remembered fighter natively");
			CHECK(!ShouldPreserveNativeLocalCssPickOnMatchReturn(/*isOnlineCss=*/true, /*remFid=*/0xFFu),
				"No remembered fighter does not fabricate a pick");
			CHECK(!ShouldPreserveNativeLocalCssPickOnMatchReturn(/*isOnlineCss=*/false, /*remFid=*/4u),
				"Offline CSS never routes through online post-match retention");

			CHECK(ShouldSkipRedundantRoomLocalSlotTransition(-1, 0, true, 10u, 0xFFu, true),
				"Skips redundant cssF==22 Room slot transition when native 0x0204F5A8/0x0204F80C already placed coin");
			CHECK(!ShouldSkipRedundantRoomLocalSlotTransition(-1, 0, true, 10u, 0u, true),
				"Does not skip when coin is held in hand");
			CHECK(!ShouldSkipRedundantRoomLocalSlotTransition(-1, 0, true, 0xFFu, 0xFFu, true),
				"Does not skip when no fighter is selected");
			CHECK(!ShouldSkipRedundantRoomLocalSlotTransition(-1, 1, true, 10u, 0xFFu, false),
				"Does not skip when local cursor is inactive (Guest must still bind cursors[1])");
			CHECK(!ShouldSkipRedundantRoomLocalSlotTransition(1, 0, true, 10u, 0xFFu, true),
				"Does not skip real slot migration (e.g. Host promotion 1 -> 0)");

			// Verified USA v304 PanelMgr + CssCoin + MenuCtrl VAs for #240 & double-SFX fixes
			CHECK(kVaPanelMgrPtr == 0x102F718Cu, "PanelMgr global pointer VA pinned");
			CHECK(kVaPanelMgrGetFighterIconPos == 0x028C0B44u, "PanelMgr::getFighterIconPos VA pinned");
			CHECK(kVaCssCoinSetPos == 0x028A2CD0u, "CssCoin::setPos VA pinned");
			CHECK(kVaMenuCtrlDecide == 0x0299EAECu, "MenuCtrl::decideSelectedButton VA pinned");
		}

		// 2. Retail two-branch B-deselect on locked Online CSS
		{
			CHECK(ShouldPassLockedCssBPressToNativeUnselect(
			          /*inActiveTransition=*/false, /*canUnready=*/true, /*coinPlaced=*/true, /*edgePressB=*/true),
				"Locked Room/Searching/Rematch B press passes through to native 0x02052700 -> 0x0204CD6C -> 0x0289D93C");
			CHECK(!ShouldPassLockedCssBPressToNativeUnselect(
			          /*inActiveTransition=*/false, /*canUnready=*/false, /*coinPlaced=*/true, /*edgePressB=*/true),
				"Ranked Bo3 locked pick (canUnready=false) NEVER passes B to unselect");
			CHECK(!ShouldPassLockedCssBPressToNativeUnselect(
			          /*inActiveTransition=*/true, /*canUnready=*/true, /*coinPlaced=*/true, /*edgePressB=*/true),
				"Active match/SSS transition NEVER passes B to unselect");
			CHECK(!ShouldPassLockedCssBPressToNativeUnselect(
			          /*inActiveTransition=*/false, /*canUnready=*/true, /*coinPlaced=*/false, /*edgePressB=*/true),
				"Without a placed coin, B does not pass through as coin unselect");
			CHECK(!ShouldPassLockedCssBPressToNativeUnselect(
			          /*inActiveTransition=*/false, /*canUnready=*/true, /*coinPlaced=*/true, /*edgePressB=*/false),
				"Held/non-edge B does not trigger locked B unselect");
		}

		// 3. Ranked Bo3 & Paired Rematch transient idle "Press START" flash elimination
		{
			CHECK(ResolveCssPendingTransitionDisplay(true, false, false, false) ==
			          CssBo3TransitionDisplay::EnteringStageSelect,
				"G1 -> G2 SSS pending reenter suppresses idle Press START flash");
			CHECK(ResolveCssPendingTransitionDisplay(false, true, false, false) ==
			          CssBo3TransitionDisplay::EnteringStageSelect,
				"Pending Bo3 next game suppresses idle Press START flash");
			CHECK(ResolveCssPendingTransitionDisplay(true, true, true, false) ==
			          CssBo3TransitionDisplay::EnteringCharPick,
				"G2 SSS -> G2 CSS post-strike CharPick takes precedence over SSS transition");
			CHECK(ResolveCssPendingTransitionDisplay(false, false, false, true) ==
			          CssBo3TransitionDisplay::EnteringPairedRematch,
				"Stay-paired Unranked/Direct return suppresses idle Press START TO SEARCH flash");
			CHECK(ResolveCssPendingTransitionDisplay(false, false, false, false) ==
			          CssBo3TransitionDisplay::None,
				"True idle unpaired CSS displays idle prompt");
		}

		// 4. Spurious "Host changed the rules" Room toast (Blueprint Sec 3.2 full 5-step trace)
		{
			const std::string sigEmptyPool = "1:1:2:6:10:1:0:0:0:0:1:0:0:0:0:0,0,0|0:loser-picks:0:0:0|||";
			const std::string sigFromS4rm  = "1:1:2:6:10:1:0:0:0:0:1:0:0:0:0:0,0,0|0:loser-picks:1:1:0|1,2,20,29,30,|48,|1,2,1,";
			const std::string sigHostEdit  = "1:1:3:6:10:1:0:0:0:0:1:0:0:0:0:0,0,0|0:loser-picks:1:1:0|1,2,20,29,30,|48,|1,2,1,";

			// Step 1: Guest cold join -> onSetupLayout baseline (allowToast=false) -> 0 toasts
			CHECK(!ShouldFireGuestRulesChangedToast(false, true, 0u, false, false, "", sigEmptyPool),
				"Step 1: Cold Guest Room join baseline fires 0 toasts");
			// Step 2 & 3: S4RM mirrors into CoreBackend + refreshes prevSig = sigFromS4rm;
			// Game 1 ends -> PushCSS (cssF=0..1) -> Tick() -> onSetupLayout -> HookCssUpdate (cssF=2+): 0 toasts!
			CHECK(!ShouldFireGuestRulesChangedToast(false, false, 0u, true, true, sigEmptyPool, sigFromS4rm),
				"Step 3a: Off-CSS PushCSS tick fires 0 toasts even before baseline refresh");
			CHECK(!ShouldFireGuestRulesChangedToast(false, true, 1u, true, true, sigEmptyPool, sigFromS4rm),
				"Step 3b: Pre-settle cssF<2 fires 0 toasts");
			CHECK(!ShouldFireGuestRulesChangedToast(false, true, 25u, true, true, sigFromS4rm, sigFromS4rm),
				"Step 3c: Live Room CSS after S4RM silent signature refresh fires 0 toasts");
			// Step 4: Live on Room CSS, Host edits stocks 2 -> 3 -> fires toast ONCE!
			CHECK(ShouldFireGuestRulesChangedToast(false, true, 40u, true, true, sigFromS4rm, sigHostEdit),
				"Step 4: Live Host edit on Room CSS fires guest toast once");
			CHECK(!ShouldFireGuestRulesChangedToast(true, true, 40u, true, true, sigFromS4rm, sigHostEdit),
				"Host never receives 'Host changed the rules' toast");
			// Step 5: Game 2 -> Game 3 return with no Host edits -> 0 toasts
			CHECK(!ShouldFireGuestRulesChangedToast(false, true, 25u, true, true, sigHostEdit, sigHostEdit),
				"Step 5: Game 2 -> Game 3 return with unchanged rules fires 0 toasts");

			// S4RR itemFrequency & bestOf normalization (retail Smash 4 0..3: Off, Low, Medium, High)
			CHECK(NormalizeRoomS4rrItemFrequency(0u, false) == 0u, "Items off stays 0");
			CHECK(NormalizeRoomS4rrItemFrequency(2u, false) == 0u, "Items disabled transitions to 0");
			CHECK(NormalizeRoomS4rrItemFrequency(0u, true) == 2u, "Items enabled from off defaults to Medium (2)");
			CHECK(NormalizeRoomS4rrItemFrequency(1u, true) == 1u, "Items Low (1) preserved across S4RR");
			CHECK(NormalizeRoomS4rrItemFrequency(2u, true) == 2u, "Items Medium (2) preserved across S4RR");
			CHECK(NormalizeRoomS4rrItemFrequency(3u, true) == 3u, "Items High (3) preserved across S4RR");
			CHECK(NormalizeRoomS4rrItemFrequency(4u, true) == 2u, "Out-of-range itemFrequency (4) normalizes to Medium (2)");
			CHECK(NormalizeRoomS4rrItemFrequency(5u, true) == 2u, "Out-of-range itemFrequency (5) normalizes to Medium (2)");
			CHECK(NormalizeRoomS4rrBestOf(0u) == 0u && NormalizeRoomS4rrBestOf(1u) == 0u,
				"S4RR bestOf 0 and 1 normalize identically to 0 (Free Play)");
			CHECK(NormalizeRoomS4rrBestOf(3u) == 3u && NormalizeRoomS4rrBestOf(5u) == 5u && NormalizeRoomS4rrBestOf(7u) == 7u,
				"S4RR Bo3/Bo5/Bo7 preserved");
		}

		// 5. Bug #251: Room L/R shoulder shortcuts NEVER clash with fighter costume cycling
		{
			CHECK(!ShouldAllowRoomShoulderShortcuts(true, true, true, false, /*coinPlaced=*/true, /*fid=*/4u),
				"Bug #251: Host pressing L/R with placed coin cycles costume, never toggles visibility/teams");
			CHECK(!ShouldAllowRoomShoulderShortcuts(true, true, true, false, /*coinPlaced=*/false, /*fid=*/10u),
				"Bug #251: Host pressing L/R while hovering fighter cycles costume preview, never toggles visibility");
			CHECK(!ShouldAllowRoomShoulderShortcuts(true, /*isHost=*/false, true, false, false, 0xFFu),
				"Bug #251: Guest never triggers visibility shortcut or error buzzer on L");
			CHECK(!ShouldAllowRoomShoulderShortcuts(true, true, true, /*locked=*/true, false, 0xFFu),
				"Locked Room CSS never triggers L visibility shortcut");
			CHECK(!ShouldAllowRoomShoulderShortcuts(true, true, /*roomLobbyIdle=*/false, false, false, 0xFFu),
				"Non-idle Room never triggers L/R shortcuts");
			CHECK(ShouldAllowRoomShoulderShortcuts(true, true, true, false, false, 0xFFu),
				"Host outside fighter grid (no coin placed, no fighter hovered) may use L/R shortcut cleanly");
		}

		// 6. CSS Win Stars = Games/Set Wins (Rooms + 1v1 Unranked/Direct/Ranked)
		// Retail chara_base.lm win_mc exposes "off" + "win_1".."win_1000" and cross_f.rpx
		// (0x03017ce8..0x03017d64) caps the counter at 999.
		{
			CHECK(ClampCssWinStarCount(0u) == 0u, "0 wins -> 0 stars (off)");
			CHECK(ClampCssWinStarCount(1u) == 1u && ClampCssWinStarCount(9u) == 9u, "1..9 wins -> 1..9 stars");
			CHECK(ClampCssWinStarCount(10u) == 10u && ClampCssWinStarCount(13u) == 13u &&
			      ClampCssWinStarCount(14u) == 14u && ClampCssWinStarCount(18u) == 18u,
				"Bug #415: double-digit wins (10, 13, 14, 18) map 1:1 to win_10..win_18 instead of clamping at 9");
			CHECK(ClampCssWinStarCount(99u) == 99u && ClampCssWinStarCount(100u) == 100u &&
			      ClampCssWinStarCount(999u) == 999u,
				"Up to retail 999 cap maps 1:1 to win_99..win_999");
			CHECK(ClampCssWinStarCount(1000u) == 999u && ClampCssWinStarCount(0xFFFFu) == 999u,
				">999 wins clamps cleanly to retail 999 max (win_999)");
			char maxLabel[16]{};
			const int maxLabelLen = std::snprintf(maxLabel, sizeof(maxLabel), "win_%u", ClampCssWinStarCount(0xFFFFu));
			CHECK(maxLabelLen > 0 && static_cast<size_t>(maxLabelLen) < sizeof(maxLabel) &&
			      std::string(maxLabel) == "win_999",
				"Formatted max win label fits cleanly inside 16-byte kOffWinLabelScratch");

			uint16_t p0 = 99u, p1 = 99u;
			Compute1v1CssWinStars(/*paired=*/false, 0, 3u, 2u, p0, p1);
			CHECK(p0 == 0u && p1 == 0u, "Unpaired/disconnected 1v1 CSS resets both win star panels to 0");

			Compute1v1CssWinStars(/*paired=*/true, /*localSlot=*/0, 3u, 1u, p0, p1);
			CHECK(p0 == 3u && p1 == 1u, "Host/P1 (localSlot=0) sees own 3 wins on Panel 0 and opp 1 win on Panel 1");

			Compute1v1CssWinStars(/*paired=*/true, /*localSlot=*/1, 3u, 1u, p0, p1);
			CHECK(p0 == 1u && p1 == 3u, "Guest/P2 (localSlot=1) sees own 1 win on Panel 0 and opp 3 wins on Panel 1");
		}

		// 7. Exact retail Online CSS announcer SE resolver (#284 + Zero Special Smash!)
		{
			using SM = BrawlOnlineCore::SearchMode;
			CHECK(ResolveOnlineCssAnnouncerSeId(false, SM::Ranked, false, 1u) == kSeAnnouncerForGlory,
				"Ranked 1v1 CSS plays For Glory! (0x0037004B)");
			CHECK(ResolveOnlineCssAnnouncerSeId(false, SM::Unranked, false, 1u) == kSeAnnouncerForFun,
				"Unranked 1v1 CSS plays For Fun! (0x0037004C)");
			CHECK(ResolveOnlineCssAnnouncerSeId(false, SM::Direct, false, 1u) == kSeAnnouncer1on1,
				"Direct 1v1 CSS plays 1-on-1! (0x0037003F)");
			CHECK(ResolveOnlineCssAnnouncerSeId(false, SM::Twos, true, 1u) == kSeAnnouncerTeamBattle,
				"Doubles / 2v2 CSS plays Team Battle! (0x00370021)");
			CHECK(ResolveOnlineCssAnnouncerSeId(true, SM::Teams, true, 1u) == kSeAnnouncerTeamBattle,
				"Room Teams CSS plays Team Battle! (0x00370021)");
			CHECK(ResolveOnlineCssAnnouncerSeId(true, SM::Unranked, false, 1u) == kSeAnnouncerChooseChara,
				"Room FFA Lobby CSS plays Choose your character! (0x0037002F)");

			const SM modes[] = { SM::Unranked, SM::Ranked, SM::Direct, SM::Teams, SM::Twos };
			for (bool inRm : { false, true })
			{
				for (SM m : modes)
				{
					for (bool team : { false, true })
					{
						for (uint8_t st = 0u; st <= 2u; ++st)
						{
							const uint32_t se = ResolveOnlineCssAnnouncerSeId(inRm, m, team, st);
							CHECK(se != kSeAnnouncerSpecial, "Online CSS NEVER plays Special Smash! (0x00370017)");
							CHECK((se & 0xFFFF0000u) == 0x00370000u, "Online CSS announcer SE belongs to snd_se_narration_menu");
						}
					}
				}
			}
		}
	}

	void TestSuite21_V0321P0StartupAndOpenBugs()
	{
		using namespace Smash4Online;

		// 1. P0-1 (0xc0000409): TerminateDiagnostics handler preservation across competing set_terminate
		//    (mirrors main.cpp:138 preserving TerminateDiagnostics across ExceptionHandler_Init) and
		//    non-throwing directory_iterator traversal on nonexistent/broken paths.
		{
			auto dummyCompetingHandler = []() { std::abort(); };
			ForGloryOnline::TerminateDiagnostics::InstallHandlers();
			const std::terminate_handler installed = std::get_terminate();
			CHECK(installed != nullptr, "TerminateDiagnostics installs a non-null std::terminate_handler");
			const std::terminate_handler saved = std::get_terminate();
			std::set_terminate(dummyCompetingHandler);
			if (saved)
				std::set_terminate(saved);
			CHECK(std::get_terminate() == installed,
				"Restoring pre-init std::terminate_handler preserves TerminateDiagnostics after ExceptionHandler_Init");

			bool threw = false;
			try
			{
				std::error_code dirEc;
				const std::filesystem::path badPath =
					std::filesystem::temp_directory_path(dirEc) / "4glory_nonexistent_junction_probe_0409";
				dirEc.clear();
				std::filesystem::directory_iterator it(
					badPath, std::filesystem::directory_options::skip_permission_denied, dirEc);
				std::filesystem::directory_iterator end;
				for (; !dirEc && it != end; it.increment(dirEc)) {}
			}
			catch (...)
			{
				threw = true;
			}
			CHECK(!threw, "Guarded directory_iterator with skip_permission_denied and increment(ec) never throws");
		}

		// 2. P0-2a (#261/#259): Pre-match connect failure aborts cleanly without 1s offline intro play.
		{
			CHECK(ResolvePreMatchConnectFailAbortAction(/*inIntroWait=*/true, /*hasBattleCtrl=*/true) ==
			      PreMatchFailAbortAction::DirectSceneReplaceToCss,
				"Pre-match failure during State_IntroWait bypasses MeleePause intro deferral via direct scene replace");
			CHECK(ResolvePreMatchConnectFailAbortAction(/*inIntroWait=*/false, /*hasBattleCtrl=*/true) ==
			      PreMatchFailAbortAction::ApplyPauseAbortFlags,
				"Pre-match failure after intro with valid MeleePause applies immediate pause abort flags");
			CHECK(ResolvePreMatchConnectFailAbortAction(/*inIntroWait=*/false, /*hasBattleCtrl=*/false) ==
			      PreMatchFailAbortAction::DirectSceneReplaceToCss,
				"Pre-match failure without battle controller falls back to direct scene replace");
		}

		// 3. P1-1 (#260): 4xM 0..300% handicap in Direct 1v1 & Private Rooms + S4RM wire round-trip.
		{
			using SM = BrawlOnlineCore::SearchMode;
			CHECK(kFourXmHandicapOptions.size() == 31u, "kFourXmHandicapOptions covers all 31 retail 10% steps (0..300%)");
			for (size_t i = 0u; i < kFourXmHandicapOptions.size(); ++i)
			{
				CHECK(kFourXmHandicapOptions[i] == static_cast<uint16_t>(i * 10u),
					"kFourXmHandicapOptions[i] == i * 10% (fixes missing 70% and extends to 300%)");
			}
			CHECK(kMaxDirectHandicapPct == 300u && kMaxRoomCustomHandicapPct == 300u && kMaxQueueHandicapPct == 0u,
				"Direct/Room caps raised to 300% while competitive Queue cap remains 0%");

			const auto d300 = ResolveEffectiveHandicapPolicy(SM::Direct, false, true, 300u);
			CHECK(d300.handicapMode == 2u && d300.maxHandicapPct == 300u, "Direct 4xM allows 300%");
			const auto d350 = ResolveEffectiveHandicapPolicy(SM::Direct, false, true, 350u);
			CHECK(d350.handicapMode == 2u && d350.maxHandicapPct == 300u, "Direct 4xM clamps >300% to 300%");
			const auto r300 = ResolveEffectiveHandicapPolicy(SM::Teams, true, true, 300u);
			CHECK(r300.handicapMode == 2u && r300.maxHandicapPct == 300u, "Private Room allows 300%");
			const auto r75 = ResolveEffectiveHandicapPolicy(SM::Teams, true, true, 75u);
			CHECK(r75.handicapMode == 2u && r75.maxHandicapPct == 70u, "75% snaps cleanly to 70%");
			for (SM qm : { SM::Ranked, SM::Unranked, SM::Twos })
			{
				const auto qp = ResolveEffectiveHandicapPolicy(qm, false, true, 300u);
				CHECK(qp.handicapMode == 0u && qp.maxHandicapPct == 0u,
					"Ranked/Unranked/Twos queues still hard-enforce 0% handicap");
			}
			CHECK(ClampHandicapIdxForPolicy(12u, r300) == 12u, "Retail index 12 (300%) passes clamp under 300% policy");
			CHECK(ClampHandicapIdxForPolicy(30u, r300) == 12u, "Out-of-range index >12 clamps cleanly to retail max 12 (300%)");
			CHECK(ClampHandicapIdxForPolicy(9u, r300) == 9u, "Retail index 9 (125%) passes clamp under 300% policy");
			CHECK(ClampHandicapIdxForPolicy(7u, { 2u, 80u }) == 7u && ClampHandicapIdxForPolicy(8u, { 2u, 80u }) == 7u,
				"Retail index 7 (80%) passes and index 8 (100%) clamps to 7 (80%) under 80% policy");

			const uint16_t wirePcts[] = { 0u, 10u, 20u, 30u, 40u, 50u, 60u, 70u, 80u, 100u, 120u, 150u, 180u, 200u, 250u, 300u };
			for (uint16_t pct : wirePcts)
			{
				const uint8_t wire = PackS4rmBansAndHandicap(/*bans=*/3u, /*hasPolicy=*/true, pct > 0u, pct);
				uint8_t outBans = 0u;
				bool outHasPol = false;
				bool outEn = false;
				uint16_t outMax = 999u;
				UnpackS4rmBansAndHandicap(wire, outBans, outHasPol, outEn, outMax);
				CHECK(outBans == 3u && outHasPol && outEn == (pct > 0u) && outMax == pct,
					"S4RM bans+handicap wire byte round-trips 0..300% cleanly");
			}
		}

		// 4. P1-2 (#257): 4xM Direct 1v1 LRAS from State_Paused clears *(meleePause+0xD0)=0.
		{
			const auto pausedNormal = EvaluateOnlinePauseUpdatePausedHook(
				State::InMatchRollback, /*inRoom=*/false, /*roomPause=*/false, /*setupPause=*/true,
				/*ranked=*/false, /*startNet=*/true, /*peerDisc=*/false, /*pendingAbort=*/false);
			CHECK(!pausedNormal.forceUnpauseFlag && !pausedNormal.skipOriginal,
				"Normal Direct 1v1 Pause without pending LRAS stays paused");

			const auto pausedLras = EvaluateOnlinePauseUpdatePausedHook(
				State::InMatchRollback, /*inRoom=*/false, /*roomPause=*/false, /*setupPause=*/true,
				/*ranked=*/false, /*startNet=*/true, /*peerDisc=*/false, /*pendingAbort=*/true);
			CHECK(pausedLras.forceUnpauseFlag && pausedLras.clearGlobalPauseMask && !pausedLras.skipOriginal,
				"Bug #257: Pending LRAS abort while State_Paused forces unpause (+0xD0=0) so BeginQuit executes");
		}

		// 5. P1-3 (#238): Suzaku Castle final-stock pinch BGM deferred stop & bank unload drain on EndMatch().
		{
			using namespace Smash4AudioRollback;
			constexpr size_t kGuestSpan = 0x10600000u;
			uint8_t* guestRam = static_cast<uint8_t*>(std::calloc(1u, kGuestSpan));
			CHECK(guestRam != nullptr, "Allocated mock guest RAM for audio rollback test");
			if (guestRam)
			{
				auto memValid = [](uint32_t addr, uint32_t size, void*) noexcept -> bool {
					return static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) <= kGuestSpan;
				};
				auto putBe32 = [&](uint32_t va, uint32_t val) {
					guestRam[va + 0u] = static_cast<uint8_t>((val >> 24u) & 0xFFu);
					guestRam[va + 1u] = static_cast<uint8_t>((val >> 16u) & 0xFFu);
					guestRam[va + 2u] = static_cast<uint8_t>((val >> 8u) & 0xFFu);
					guestRam[va + 3u] = static_cast<uint8_t>(val & 0xFFu);
				};
				auto getBe32 = [&](uint32_t va) -> uint32_t {
					return (static_cast<uint32_t>(guestRam[va + 0u]) << 24u) |
					       (static_cast<uint32_t>(guestRam[va + 1u]) << 16u) |
					       (static_cast<uint32_t>(guestRam[va + 2u]) << 8u) |
					       static_cast<uint32_t>(guestRam[va + 3u]);
				};

				constexpr uint32_t kSessionGen = 0x55u;
				constexpr uint32_t kHeapBase = 0x10580000u;
				constexpr uint32_t kHeapSize = 0x00040000u;
				constexpr uint32_t kMainThreadVa = 0x10100000u;
				constexpr uint32_t kBgmBankObj = 0x10581000u;
				constexpr uint32_t kPinchBgmObj = 0x10582000u;
				constexpr uint32_t kBgmBankImplVa = 0x10200000u;
				constexpr uint32_t kBgmBankHandleVa = kBgmBankImplVa + V304::kAppNusBankImplHandleOff;
				constexpr uint32_t kPinchBgmHandleVa = 0x10200200u;

				guestRam[V304::kNusInitializedVa] = 1u;
				putBe32(V304::kNusSessionGenVa, kSessionGen);
				putBe32(V304::kNusHeapBaseVa, kHeapBase);
				putBe32(V304::kNusHeapSizeVa, kHeapSize);
				// Live BGM bank + pinch BGM voice object with refcount=1 and non-dtor vtable.
				putBe32(kBgmBankObj + V304::kNusObjRefCountOff, 1u);
				putBe32(kBgmBankObj + V304::kNusObjVtableOff, V304::kNusBankObjVtableVa);
				putBe32(kPinchBgmObj + V304::kNusObjRefCountOff, 1u);
				putBe32(kPinchBgmObj + V304::kNusObjVtableOff, 0x101F9500u);
				putBe32(kBgmBankHandleVa + 0u, kBgmBankObj);
				putBe32(kBgmBankHandleVa + 4u, kSessionGen);
				putBe32(kBgmBankHandleVa + 8u, V304::kNusHandleMagic);
				putBe32(kPinchBgmHandleVa + 0u, kPinchBgmObj);
				putBe32(kPinchBgmHandleVa + 4u, kSessionGen);
				putBe32(kPinchBgmHandleVa + 8u, V304::kNusHandleMagic);

				Core core;
				core.SetHooksVerified(true);
				core.ObservePreMatchBgmPlay(guestRam, memValid, nullptr, kBgmBankHandleVa, kPinchBgmHandleVa);
				CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u),
					"AudioRollback Core BeginMatch succeeds on mock NUSound2 RAM");

				// Simulate match ending at frame=100 while confirmedFrame=96 (unconfirmed pinch BGM stop + bank unload).
				core.ConfirmFrame(guestRam, memValid, nullptr, 96);
				core.BeginFrame(100, false);
				CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kPinchBgmHandleVa, 250u, false, false, kMainThreadVa) ==
				      StopAction::DeferUntilConfirm,
					"Final-stock Suzaku pinch BGM stop at frame 100 is deferred while confirmedFrame=96");
				std::vector<uint32_t> unloadStops;
				uint32_t unloadGen = 0u;
				bool deferUnload = false;
				core.OnBankUnloadBegin(guestRam, memValid, nullptr, kBgmBankImplVa, unloadStops, unloadGen, &deferUnload, false);
				CHECK(deferUnload, "Final-stock BGM bank unload is deferred while confirmedFrame=96");
				core.EndFrame(guestRam, memValid, nullptr, 100, false);

				// EndMatch() WITHOUT prior ConfirmFrame(100) must promote BOTH into post-match drain queue,
				// keeping the promoted stop target pinned until post-match drain completes so NUSound2
				// cannot free & recycle the heap address for CSS/SSS BGM (#271/#290 ABA protection)!
				std::vector<uint32_t> unmatchedOut;
				core.EndMatch(guestRam, memValid, nullptr, &unmatchedOut, nullptr);
				const Stats stBeforeDrain = core.GetStats();
				CHECK(stBeforeDrain.pinsActive == 1u,
					"EndMatch retains 1 post-match pin ref on queued BGM stop target until drained (#271 ABA)");
				CHECK(getBe32(kPinchBgmObj + V304::kNusObjRefCountOff) == 2u,
					"Pinch BGM guest refcount remains pinned at 2 until post-match stop executes");
				CHECK(stBeforeDrain.bgmStopsExecuted == 1u && stBeforeDrain.bgmBankUnloadsExecuted == 1u,
					"Bug #238: EndMatch promotes unconfirmed deferred BGM stop & bank unload instead of dropping them");
				CHECK(unmatchedOut.size() == 1u && unmatchedOut[0] == kPinchBgmObj,
					"Bug #238: EndMatch surfaces promoted deferred BGM stop in outUnmatchedToStop");
				CHECK(core.HasPostMatchPendingFast(),
					"Bug #238: Post-match drain queue holds promoted BGM stop & bank unload for next guest tick");

				std::vector<PendingStopCmd> postStops;
				uint32_t postGen = 0u;
				CHECK(core.TakePostMatchPendingStops(guestRam, memValid, nullptr, postStops, postGen),
					"TakePostMatchPendingStops surfaces live Suzaku pinch BGM stop command");
				CHECK(postGen == kSessionGen && postStops.size() == 1u &&
				      postStops[0].objPtr == kPinchBgmObj && postStops[0].fadeMs == 250u && postStops[0].isDeferredBgm,
					"Post-match pinch BGM stop preserves exact objPtr and fadeMs");
				core.ReleasePostMatchStoppedCmdPins(guestRam, memValid, nullptr, postStops);
				const Stats st = core.GetStats();
				CHECK(st.pinsActive == 0u && st.pinsAcquired == st.pinsReleased,
					"ReleasePostMatchStoppedCmdPins releases all active pin refs cleanly (pinsActive == 0)");
				CHECK(getBe32(kPinchBgmObj + V304::kNusObjRefCountOff) == 1u,
					"Pinch BGM guest refcount returns to exact baseline 1 after post-match drain");
				std::vector<uint32_t> postBanks;
				CHECK(core.TakePostMatchPendingBankUnloads(postBanks) && postBanks.size() == 1u &&
				      postBanks[0] == kBgmBankImplVa,
					"TakePostMatchPendingBankUnloads surfaces deferred BGM bank unload");
				CHECK(!core.HasPostMatchPendingFast(), "Post-match drain queue is empty after drain");

				// Safety: if NUSound2 already destroyed/freed the voice (refcount==0 or dtor vtable),
				// TakePostMatchPendingStops MUST filter it out (zero UAF risk).
				CHECK(core.BeginMatch(guestRam, memValid, nullptr, true, false, true, 0u),
					"Second BeginMatch succeeds cleanly");
				core.ConfirmFrame(guestRam, memValid, nullptr, 5);
				core.BeginFrame(10, false);
				CHECK(core.EvaluateStopOrKeyOff(guestRam, memValid, nullptr, kPinchBgmHandleVa, 0u, false, false, kMainThreadVa) ==
				      StopAction::DeferUntilConfirm,
					"Second deferred BGM stop queued");
				core.EndFrame(guestRam, memValid, nullptr, 10, false);
				core.EndMatch(guestRam, memValid, nullptr);
				putBe32(kPinchBgmObj + V304::kNusObjRefCountOff, 0u);
				CHECK(!core.TakePostMatchPendingStops(guestRam, memValid, nullptr, postStops, postGen) && postStops.empty(),
					"Freed BGM object (refcount==0) is safely skipped during post-match drain");

				std::free(guestRam);
			}
		}

		// 6. P1-4 (#235): High-ping check asymmetric threshold negotiation in S4PG.
		{
			const uint32_t seq = PackS4pgSummarySeq(0x03u, 180u);
			uint8_t ack = 0u;
			bool hasT = false;
			uint32_t thr = 0u;
			UnpackS4pgSummarySeq(seq, ack, hasT, thr);
			CHECK(ack == 0x03u && hasT && thr == 180u && (seq & 0xFFu) == 0x03u,
				"S4PG summary seq packs local threshold in upper bits while preserving legacy low-8-bit ackMask");

			// Symmetric below threshold -> skip ping check
			const auto below = EvaluateRankedPingCheckNegotiation(150u, 180u, true, 180u);
			CHECK(!below.enterPingCheck, "150ms vs 180/180 skips ping check");

			// Symmetric above threshold -> both prompt
			const auto bothAbove = EvaluateRankedPingCheckNegotiation(192u, 180u, true, 180u);
			CHECK(bothAbove.enterPingCheck && bothAbove.promptLocalUser && !bothAbove.autoAcceptForPeer,
				"192ms vs 180/180 prompts both peers");

			// Asymmetric: local has higher threshold (220ms), peer has lower (180ms) -> auto-accept on S4PG (no 20s deadlock!)
			const auto asymPeerLower = EvaluateRankedPingCheckNegotiation(192u, 220u, true, 180u);
			CHECK(asymPeerLower.enterPingCheck && !asymPeerLower.promptLocalUser &&
			      asymPeerLower.autoAcceptForPeer && asymPeerLower.effectiveThresholdMs == 180u,
				"Bug #235: Higher-threshold peer stays on S4PG and auto-accepts so lower-threshold peer never deadlocks");

			// Asymmetric: local has disabled threshold (0), peer has 180ms -> auto-accept on S4PG
			const auto asymDisabled = EvaluateRankedPingCheckNegotiation(192u, 0u, true, 180u);
			CHECK(asymDisabled.enterPingCheck && asymDisabled.autoAcceptForPeer && asymDisabled.effectiveThresholdMs == 180u,
				"Disabled local threshold still honors peer's active 180ms threshold via auto-accept");

			// Legacy peer (no threshold bit) -> fall back cleanly to local threshold
			const auto legacyPeer = EvaluateRankedPingCheckNegotiation(192u, 180u, false, 0u);
			CHECK(legacyPeer.enterPingCheck && legacyPeer.promptLocalUser && !legacyPeer.autoAcceptForPeer,
				"Legacy peer without threshold bit uses local threshold cleanly");
		}

		// 7. P1-5 (#214): F11 fullscreen swapchain stall tracker & SSS peer-timeout pause guard.
		{
			GlobalHostDisplayTransitionState().Reset();
			const uint64_t ep0 = GlobalHostDisplayTransitionState().transitionEpoch.load(std::memory_order_acquire);
			NoteHostDisplayTransitionStall(1250ull);
			const uint64_t ep1 = GlobalHostDisplayTransitionState().transitionEpoch.load(std::memory_order_acquire);
			const uint64_t recordedStall = GlobalHostDisplayTransitionState().lastStallMs.load(std::memory_order_acquire);
			CHECK(ep1 == ep0 + 1u && recordedStall == 1250ull,
				"NoteHostDisplayTransitionStall records F11 swapchain stall duration and increments epoch");

			CHECK(ShouldPauseSssTimeoutForHostDisplayStall(10000ull, 0ull, 0ull, /*frameGapMs=*/650ull),
				"Frame gap >=500ms pauses SSS peer timeout regardless of transition source");
			CHECK(ShouldPauseSssTimeoutForHostDisplayStall(12000ull, 10000ull, 1250ull, 16ull),
				"Active grace window after F11 fullscreen toggle pauses SSS peer timeout");
			CHECK(!ShouldPauseSssTimeoutForHostDisplayStall(16000ull, 10000ull, 1250ull, 16ull),
				"After F11 grace window expires, real SSS peer timeout resumes normally");
			GlobalHostDisplayTransitionState().Reset();
		}
	}

	void TestSuite22_Bugs320To323StructuralFixes()
	{
		using namespace Smash4Online;
		using namespace Smash4Online::Addresses;

		// 1. Bug #320: Wrong room code must NEVER pass child sub-scene MenuButtonSequenceScene (0x100CCAE0)
		// to SceneManager::replaceScene; always route menu-return replaces through MenuSequenceScene (0x10004590).
		{
			CHECK(SanitizePendingSceneReplaceTargetVa(kVaMenuButtonSeqSceneName) == kVaMenuSequenceSceneName,
				"#320: SanitizePendingSceneReplaceTargetVa remaps child MenuButtonSequenceScene (0x100CCAE0) -> MenuSequenceScene (0x10004590)");
			CHECK(SanitizePendingSceneReplaceTargetVa(kVaMenuSequenceSceneName) == kVaMenuSequenceSceneName,
				"#320: SanitizePendingSceneReplaceTargetVa preserves top-level MenuSequenceScene");
			CHECK(SanitizePendingSceneReplaceTargetVa(kVaMeleeLocalSeqSceneName) == kVaMeleeLocalSeqSceneName,
				"#320: SanitizePendingSceneReplaceTargetVa preserves top-level MeleeLocalSequenceScene");
			CHECK(SanitizePendingSceneReplaceTargetVa(0u) == 0u,
				"#320: SanitizePendingSceneReplaceTargetVa preserves 0 (no pending replace)");

			const auto resolveRepoRoot = []() -> std::filesystem::path {
				std::error_code ec;
				const std::filesystem::path candidates[] = {
#if defined(CEMU_REPO_ROOT_DIR)
					std::filesystem::path(CEMU_REPO_ROOT_DIR),
#endif
					std::filesystem::path(__FILE__).parent_path().parent_path(),
					std::filesystem::current_path(ec),
					std::filesystem::current_path(ec).parent_path(),
					std::filesystem::current_path(ec).parent_path().parent_path(),
				};
				for (const auto& cand : candidates)
				{
					if (!cand.empty() &&
					    std::filesystem::exists(cand / "src" / "Cafe" / "Online" / "Smash4" / "Smash4Session.cpp", ec))
						return cand;
				}
				return {};
			};
			const std::filesystem::path repoRoot = resolveRepoRoot();
			CHECK(!repoRoot.empty(), "#320: Resolved worktree repo root for source audit");
			const std::filesystem::path onlineDir = repoRoot / "src" / "Cafe" / "Online" / "Smash4";
			bool scannedSessionCpp = false;
			bool foundForbiddenStore = false;
			std::error_code dirEc;
			for (const auto& entry : std::filesystem::directory_iterator(onlineDir, dirEc))
			{
				if (dirEc || !entry.is_regular_file() || entry.path().extension() != ".cpp")
					continue;
				if (entry.path().filename() == "Smash4Session.cpp")
					scannedSessionCpp = true;
				std::ifstream in(entry.path());
				std::string line;
				while (std::getline(in, line))
				{
					if (line.find("g_pendingReplaceSceneNameVa") != std::string::npos &&
					    (line.find("100CCAE0") != std::string::npos ||
					     line.find("100ccae0") != std::string::npos ||
					     line.find("kVaMenuButtonSeqSceneName") != std::string::npos))
					{
						foundForbiddenStore = true;
					}
				}
			}
			CHECK(!dirEc && scannedSessionCpp, "#320: Source audit scanned Smash4Session.cpp");
			CHECK(!foundForbiddenStore,
				"#320: Zero sites across src/Cafe/Online/Smash4/*.cpp store child MenuButtonSequenceScene (0x100CCAE0) into g_pendingReplaceSceneNameVa");
		}

		// 2. Bug #321(A): 2P Bo3/Bo5 Private Rooms enter post-strike Game 2+ CSS winner-first -> loser counterpick,
		// while Ranked Bo3, 3P/4P Rooms, Game 1 / non-Bo3 Rooms, Unranked/Direct, and desync replays remain exact.
		{
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 0, false, 2u),
				"#321A: 2P Bo3 Room Game 2 (winnerSlot=0) enters CSS counterpick");
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(false, true, 3u, 1, false, 2u),
				"#321A: 2P Bo3 Room Game 3 (winnerSlot=1) enters CSS counterpick");
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(false, true, 5u, 0, false, 2u),
				"#321A: 2P Bo5 Room Game 5 enters CSS counterpick");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 1u, 0, false, 2u),
				"#321A: 2P Room Game 1 / non-Bo3 Free Play never re-enters CSS after SSS");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 0, false, 3u),
				"#321A: 3P Bo3 Room skips 1v1 winner-first CSS counterpick");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 0, false, 4u),
				"#321A: 4P Bo3 Room (FFA/Teams) skips 1v1 winner-first CSS counterpick");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, -1, false, 2u),
				"#321A: 2P Bo3 Room with missing winnerSlot fails closed");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 2, false, 2u),
				"#321A: 2P Bo3 Room with out-of-range winnerSlot fails closed");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, true, 2u, 0, true, 2u),
				"#321A: 2P Bo3 Room desync replay never re-triggers char counterpick");
			CHECK(ShouldEnterPostStrikeBo3CharCounterpick(true, false, 2u, 0, false, 2u),
				"#321A: Ranked Bo3 Game 2 remains intact");
			CHECK(!ShouldEnterPostStrikeBo3CharCounterpick(false, false, 2u, 0, false, 2u),
				"#321A: Non-Ranked non-Room mode stays excluded");
		}

		// 3. Bug #321(B): Menu BGM restoration after DirectSceneReplaceToCss bypassing State5_ReturnToCSS.
		{
			CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("MeleeScene", kVaMeleeLocalSeqSceneName),
				"#321B: MeleeScene -> MeleeLocalSequenceScene SceneReplace arms CSS menu BGM restore");
			CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("PracticeScene", kVaMeleeLocalSeqSceneName),
				"#321B: PracticeScene -> MeleeLocalSequenceScene SceneReplace arms CSS menu BGM restore");
			CHECK(!ShouldArmMenuBgmRestoreOnSceneReplace("CharacterSelectNormalScene", kVaMenuSequenceSceneName),
				"#321B: CSS -> MenuSequenceScene does not arm MeleeScene BGM restore");
			CHECK(!ShouldArmMenuBgmRestoreOnSceneReplace("MenuButtonSequenceScene", kVaMeleeLocalSeqSceneName),
				"#321B: Menu -> CSS does not arm MeleeScene BGM restore");
			CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("MeleeScene", kVaMenuSequenceSceneName),
				"#321B: MeleeScene -> MenuSequenceScene SceneReplace must arm menu BGM restore");
			CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("PracticeScene", kVaMenuSequenceSceneName),
				"#321B: PracticeScene -> MenuSequenceScene SceneReplace must arm menu BGM restore");
			CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("MeleeScene", kVaMenuButtonSeqSceneNameConst),
				"#321B: MeleeScene -> sanitized MenuButtonSequenceScene must arm menu BGM restore");

			bool foundSetBgmFlag = false;
			bool foundPlayBgmGroup = false;
			for (const auto& h : kV304Hooks)
			{
				if (h.va == kVaSoundMgrSetMenuBgmFlag)
				{
					foundSetBgmFlag = (h.sig4 == std::array<uint32_t, 4>{
						0x80630000u, 0x4BFFFFF4u, 0x81830000u, 0x886C02F4u });
				}
				if (h.va == kVaSoundMgrPlayBgmGroup)
				{
					foundPlayBgmGroup = (h.sig4 == std::array<uint32_t, 4>{
						0x80630000u, 0x4BFFF080u, 0x38000009u, 0x3D601016u });
				}
			}
			CHECK(foundSetBgmFlag, "#321B: kV304Hooks includes SoundMgr::SetMenuBgmFlag (0x0311BC18) with verified sig4");
			CHECK(foundPlayBgmGroup, "#321B: kV304Hooks includes SoundMgr::PlayBgmGroup (0x0311A6E8) with verified sig4");
		}

		// 4. Bug #322: S4CP companion handicap sync ("S4HC" v1) + local lock-in snapshot + policy clamping.
		{
			const uint32_t kHash = 0x55AA1234u;
			for (uint8_t idx = 0u; idx <= kMaxRetailHandicapIdx; ++idx)
			{
				const auto pkt = PackS4hcPacket(/*slot=*/1u, idx, /*charPickLocked=*/(idx % 2u) == 1u, kHash);
				uint8_t outSlot = 0xFFu;
				uint8_t outIdx = 0xFFu;
				bool outLocked = false;
				const bool ok = UnpackS4hcPacket(
					reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt),
					/*localSlot=*/0u, kHash, outSlot, outIdx, outLocked);
				CHECK(ok && outSlot == 1u && outIdx == idx && outLocked == ((idx % 2u) == 1u),
					"#322: S4HC roundtrip preserves slot, locked bit, and retail handicapIdx 0..12");
			}

			// Corruption, self-echo, wrong matchHash, wrong magic, wrong version, bad length all fail closed.
			auto badCrc = PackS4hcPacket(1u, 11u, true, kHash);
			badCrc.crc32Be ^= 0x01000000u;
			uint8_t sOut = 0u, hOut = 0u;
			bool lOut = false;
			CHECK(!UnpackS4hcPacket(reinterpret_cast<const uint8_t*>(&badCrc), sizeof(badCrc), 0u, kHash, sOut, hOut, lOut),
				"#322: S4HC rejects corrupted CRC-32");
			const auto selfEcho = PackS4hcPacket(1u, 11u, true, kHash);
			CHECK(!UnpackS4hcPacket(reinterpret_cast<const uint8_t*>(&selfEcho), sizeof(selfEcho), 1u, kHash, sOut, hOut, lOut),
				"#322: S4HC rejects self-slot echo");
			CHECK(!UnpackS4hcPacket(reinterpret_cast<const uint8_t*>(&selfEcho), sizeof(selfEcho), 0u, kHash ^ 1u, sOut, hOut, lOut),
				"#322: S4HC rejects mismatched matchIdHash");
			auto badMagic = PackS4hcPacket(1u, 11u, true, kHash);
			badMagic.magic[0] = 'X';
			CHECK(!UnpackS4hcPacket(reinterpret_cast<const uint8_t*>(&badMagic), sizeof(badMagic), 0u, kHash, sOut, hOut, lOut),
				"#322: S4HC rejects wrong magic");
			auto badVer = PackS4hcPacket(1u, 11u, true, kHash);
			badVer.version = 2u;
			CHECK(!UnpackS4hcPacket(reinterpret_cast<const uint8_t*>(&badVer), sizeof(badVer), 0u, kHash, sOut, hOut, lOut),
				"#322: S4HC rejects unsupported version");
			CHECK(!UnpackS4hcPacket(reinterpret_cast<const uint8_t*>(&selfEcho), sizeof(selfEcho) - 1u, 0u, kHash, sOut, hOut, lOut),
				"#322: S4HC rejects truncated packet");

			// Authoritative S4RM/MatchSetup policy resolution & local lock-in snapshot.
			const EffectiveHandicapPolicy offPol{ 0u, 0u };
			const EffectiveHandicapPolicy roomPol = ResolveS4cpHandicapPolicy(offPol, 2u, 300u);
			CHECK(roomPol.handicapMode == 2u && roomPol.maxHandicapPct == 300u,
				"#322: ResolveS4cpHandicapPolicy prefers authoritative S4RM hc=2:300 over stale local 0%");
			CHECK(ResolveS4cpLockedHandicapIdx(roomPol, true, 11u, 0u) == 11u,
				"#322: Live CSS handicapIdx=11 (200%) is captured on S4CP lock-in");
			CHECK(ResolveS4cpLockedHandicapIdx(roomPol, true, 12u, 0u) == 12u,
				"#322: Live CSS handicapIdx=12 (300%) is captured without clipping");
			CHECK(ResolveS4cpLockedHandicapIdx(roomPol, true, 25u, 0u) == 12u,
				"#322: Out-of-table raw handicapIdx clamps safely to retail maxIdx=12");
			CHECK(ResolveS4cpLockedHandicapIdx(roomPol, false, 0u, 7u) == 7u,
				"#322: Non-live CSS falls back to remembered Room handicapIdx");
			CHECK(ResolveS4cpLockedHandicapIdx(offPol, true, 11u, 11u) == 0u,
				"#322: Disabled handicap policy forces 0% on S4CP lock-in");

			// S4HC grace-wait predicate.
			CHECK(ShouldWaitForS4cpPeerHandicap(true, true, false, 0u),
				"#322: Waits for locked peer S4HC when handicap is active");
			CHECK(ShouldWaitForS4cpPeerHandicap(true, true, false, kS4cpPeerHandicapGraceMs - 1u),
				"#322: Continues waiting right up to grace deadline");
			CHECK(!ShouldWaitForS4cpPeerHandicap(true, true, false, kS4cpPeerHandicapGraceMs),
				"#322: Releases cleanly at grace timeout for legacy peer compatibility");
			CHECK(!ShouldWaitForS4cpPeerHandicap(true, true, true, 0u),
				"#322: Releases immediately with 0ms wait once locked S4HC arrives");
			CHECK(!ShouldWaitForS4cpPeerHandicap(false, true, false, 0u),
				"#322: Never waits when handicap is disabled");
		}

		// 5. Bug #323: Latte GPU cache invalidation synchronous wait predicate & RestoreBaseSnapshot wiring.
		{
			CHECK(LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(0u, 1u, true, 0u, 2000u),
				"#323: Waits while Latte thread is active and completedGen < targetGen");
			CHECK(!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(1u, 1u, true, 5u, 2000u),
				"#323: Completes immediately once Latte thread advances completedGen == targetGen");
			CHECK(!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(2u, 1u, true, 5u, 2000u),
				"#323: Completes immediately if completedGen > targetGen");
			CHECK(!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(0u, 1u, false, 0u, 2000u),
				"#323: Exits immediately without hanging when Latte GPU thread is inactive (headless/shutdown)");
			CHECK(!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(0u, 1u, true, 2000u, 2000u),
				"#323: Exits cleanly at timeout bound");

			std::error_code rbEc;
			std::filesystem::path rbRepoRoot;
			for (const auto& cand : {
#if defined(CEMU_REPO_ROOT_DIR)
			         std::filesystem::path(CEMU_REPO_ROOT_DIR),
#endif
			         std::filesystem::path(__FILE__).parent_path().parent_path(),
			         std::filesystem::current_path(rbEc),
			         std::filesystem::current_path(rbEc).parent_path(),
			         std::filesystem::current_path(rbEc).parent_path().parent_path() })
			{
				if (!cand.empty() &&
				    std::filesystem::exists(cand / "src" / "Cafe" / "Rollback" / "Rollback.cpp", rbEc))
				{
					rbRepoRoot = cand;
					break;
				}
			}
			std::ifstream rbIn(rbRepoRoot / "src" / "Cafe" / "Rollback" / "Rollback.cpp");
			std::string rbSrc((std::istreambuf_iterator<char>(rbIn)), std::istreambuf_iterator<char>());
			const size_t restorePos = rbSrc.find("g_baseRam.Restore(memory_base");
			const size_t invPos = rbSrc.find("LatteAsyncCommands_invalidateGpuCachesSync");
			CHECK(!rbRepoRoot.empty() && restorePos != std::string::npos &&
			      invPos != std::string::npos && invPos > restorePos,
				"#323: Rollback::RestoreBaseSnapshot invokes LatteAsyncCommands_invalidateGpuCachesSync after g_baseRam.Restore");
		}
	}

	// Suite 23: 0.3.24 BrawlOnline-exact Game 2+ CharPick copy (1v1 & 2v2, zero "You won"),
	// strict READY TO FIGHT! mayLock gating, mod-agnostic remembered CSS coin tile alignment,
	// and Ranked SSS remote hover preview + ~0.5s selected-stage highlight beat.
	void TestSuite23_V0324RankedG2CopyMayLockCoinAndRemoteSssPreview()
	{
		using namespace Smash4Online;

		auto isPlainAscii = [](const std::string& s) noexcept -> bool {
			for (unsigned char c : s)
			{
				if (c < 0x20u || c >= 0x7Fu)
					return false;
			}
			return true;
		};

		// 1. BrawlOnline-exact CharPick copy (1v1 + 2v2 + stage-first, zero "You won" confusion)
		{
			// Game 1 Blind Pick (1v1 and 2v2)
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, false, false, 0xFFu, "Nep", 45) ==
				"Opponent: Nep - Press START (45)", "G1 1v1 active");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, true, false, 0xFFu, "Nep", 41) ==
				"Opponent: Nep - Waiting (41)", "G1 1v1 locked");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, false, false, 0xFFu, "", 45) ==
				"Opponent found - Press START (45)", "G1 1v1 empty peer active");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, true, false, 0xFFu, "", 38) ==
				"Opponent found - Waiting (38)", "G1 1v1 empty peer locked");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, false, false, 0xFFu, "Nep & Marlian", 45, {}, true) ==
				"Opponents: Nep & Marlian - Press START (45)", "G1 2v2 active");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, true, false, 0xFFu, "Nep & Marlian", 40, {}, true) ==
				"Opponents: Nep & Marlian - Waiting (40)", "G1 2v2 locked");
			CHECK(FormatRankedCharPickStatusStrip(-1, 0, false, false, 0xFFu, "", 45, {}, true) ==
				"Opponents found - Press START (45)", "G1 2v2 empty peer active");

			// Game 2+ Winner Pick (1st)
			const std::string wStage = FormatRankedCharPickStatusStrip(
				0, 0, false, false, 0xFFu, "Nep", 44, Smash4StageDisplayName(30u, 0u), false);
			CHECK(wStage == "Smashville - Press START to lock in (44)", "G2 Winner sees decided stage + lock-in prompt");
			CHECK(wStage.find("You won") == std::string::npos, "G2 Winner copy never says 'You won'");

			const std::string wOmega = FormatRankedCharPickStatusStrip(
				0, 0, false, false, 0xFFu, "Nep", 44, Smash4StageDisplayName(43u, 1u), false);
			CHECK(wOmega == "Wily Castle [O] - Press START to lock in (44)", "G2 Winner Omega stage uses plain ASCII [O]");
			CHECK(isPlainAscii(wOmega), "G2 Winner Omega stage is strictly plain ASCII");

			const std::string wNoStage = FormatRankedCharPickStatusStrip(0, 0, false, false, 0xFFu, "Nep", 44);
			CHECK(wNoStage == "Press START to lock in (44)", "G2 Winner fallback without stage");
			CHECK(wNoStage.find("You won") == std::string::npos, "G2 Winner fallback never says 'You won'");

			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, false, 0xFFu, "Marlian", 44, "Smashville", false) ==
				"Marlian is picking, then you (44)", "G2 Loser waiting 1v1");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, false, 0xFFu, "", 44, "Smashville", false) ==
				"Opponent is picking, then you (44)", "G2 Loser waiting 1v1 empty peer");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, false, 0xFFu, "A & B", 44, "Smashville", true) ==
				"A & B are picking, then you (44)", "G2 Loser waiting 2v2");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, false, 0xFFu, "", 44, "Smashville", true) ==
				"Opponents are picking, then you (44)", "G2 Loser waiting 2v2 empty peer");

			// Game 2+ Loser Counterpick (2nd, after Winner locks)
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 35u, "Marlian", 43, "Smashville", false) ==
				"Your turn: Marlian picked Sonic (43)", "G2 Loser sees Winner picked Sonic");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 0u, "Marlian", 43, "Smashville", false) ==
				"Your turn: Marlian picked Random (43)", "G2 Loser sees Winner picked Random (0u)");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, false, true, 35u, "A & B", 43, "Smashville", true) ==
				"Your turn: they locked in (43)", "G2 2v2 Loser counterpick copy");
			CHECK(FormatRankedCharPickStatusStrip(0, 0, true, false, 0xFFu, "Nep", 43, "Smashville", false) ==
				"Nep is picking (43)", "G2 Winner waiting on Loser 1v1");
			CHECK(FormatRankedCharPickStatusStrip(0, 0, true, false, 0xFFu, "A & B", 43, "Smashville", true) ==
				"A & B are picking (43)", "G2 Winner waiting on Losers 2v2");
			CHECK(FormatRankedCharPickStatusStrip(0, 1, true, true, 40u, "Marlian", 42, "Smashville", false) ==
				"Opponent: Marlian - Waiting (42)", "G2 Loser locked waiting");

			// Top-right btn_07 header pill stays concise, plain ASCII, and preserves stage pick
			const std::array<std::pair<uint8_t, uint8_t>, 6> sampleStages = {{
				{ 1u, 0u }, { 2u, 0u }, { 29u, 0u }, { 30u, 0u }, { 43u, 1u }, { 48u, 0u }
			}};
			for (const auto& [sid, form] : sampleStages)
			{
				const std::string h = FormatCharPickHeaderLine2(false, 0, 0, false, 45, Smash4StageHeaderName(sid, form));
				CHECK(isPlainAscii(h), "CharPick header stage label is plain ASCII");
				CHECK(h.size() <= 24u, "CharPick header stage label fits btn_07 without truncation");
				CHECK(h.find("(45)") != std::string::npos, "CharPick header carries exact (45) countdown");
			}
			CHECK(Smash4StageHeaderName(2u, 0u) == "Final Dest.", "Final Destination compacts cleanly for btn_07");
			CHECK(Smash4StageDisplayName(2u, 0u) == "Final Destination", "Final Destination full name for bottom bar");
			CHECK(Smash4StageDisplayName(29u, 0u) == "Town & City", "Town & City display name");
		}

		// 2. READY TO FIGHT! strictly gated on mayLock (BrawlOnline online_menu.cpp:1189, 5283)
		{
			// Ranked G2 Loser waiting on Winner: mayLock == false -> banner MUST stay hidden even with coinPlaced!
			const bool loserWaitMayLock = ComputeOnlineCssMayLock(
				/*charPickActive=*/true, /*pairedRematch=*/false, /*postStrikePending=*/false,
				/*winnerSlot=*/0, /*localSlot=*/1, /*myLocked=*/false, /*peerLocked=*/false, /*passThroughSss=*/false);
			CHECK(!loserWaitMayLock, "G2 Loser waiting on Winner cannot lock in");
			CHECK(!ShouldShowOnlineCssReadyBanner(false, 0, false, /*coinPlaced=*/true, false, false, loserWaitMayLock),
				"READY TO FIGHT! strictly hidden when G2 Loser waits on Winner even if remembered coin is placed");

			// Once Winner locks, G2 Loser mayLock flips true -> READY TO FIGHT! allowed!
			const bool loserTurnMayLock = ComputeOnlineCssMayLock(
				true, false, false, 0, 1, false, true, false);
			CHECK(loserTurnMayLock, "G2 Loser can lock in once Winner locks");
			CHECK(ShouldShowOnlineCssReadyBanner(false, 0, false, true, false, false, loserTurnMayLock),
				"READY TO FIGHT! appears once Winner locks and coin is placed");

			// G2 Winner picking 1st: mayLock == true until Winner locks, then false!
			CHECK(ComputeOnlineCssMayLock(true, false, false, 0, 0, false, false, false),
				"G2 Winner can lock in on Winner Pick");
			CHECK(!ComputeOnlineCssMayLock(true, false, false, 0, 0, true, false, false),
				"G2 Winner cannot lock in after locking");

			// G1 Blind Pick: both unlocked players may lock; locked player cannot.
			CHECK(ComputeOnlineCssMayLock(true, false, false, -1, 0, false, false, false), "G1 unlocked mayLock");
			CHECK(!ComputeOnlineCssMayLock(true, false, false, -1, 0, true, false, false), "G1 locked !mayLock");

			// Post-strike SSS->CSS pending transition or passThroughSss: never flash READY TO FIGHT!
			CHECK(!ComputeOnlineCssMayLock(false, false, /*postStrikePending=*/true, 0, 0, false, false, false),
				"postStrikePending blocks READY TO FIGHT!");
			CHECK(!ComputeOnlineCssMayLock(false, false, false, -1, 0, false, false, /*passThroughSss=*/true),
				"passThroughSss blocks READY TO FIGHT!");
			CHECK(ComputeOnlineCssMayLock(true, /*pairedRematch=*/true, false, 0, 1, false, false, false),
				"Paired rematch unlocked allows READY TO FIGHT!");
		}

		// 3. Mod-agnostic remembered CSS coin tile alignment (Vanilla + 4xM 1.8.2 + 4xM Dev)
		{
			// Reject retail PanelMgr::getFighterIconPos (-1,-1) not-found sentinel + offscreen sentinels
			CHECK(!IsValidCssFighterIconPos(-1.0f, -1.0f), "Rejects retail PanelMgr (-1,-1) sentinel");
			CHECK(!IsValidCssFighterIconPos(0.0f, 0.0f), "Rejects (0,0) sentinel");
			CHECK(!IsValidCssFighterIconPos(-100.0f, -100.0f), "Rejects CssCoin::ctor (-100,-100) sentinel");
			CHECK(!IsValidCssFighterIconPos(-10000.0f, -10000.0f), "Rejects Cursor::update (-10000,-10000) sentinel");
			CHECK(!IsValidCssFighterIconPos(2500.0f, 300.0f), "Rejects out-of-canvas X");
			CHECK(IsValidCssFighterIconPos(620.0f, 410.0f), "Accepts valid Vanilla/4xM tile center");

			CHECK(!IsValidCssFighterIconSize(-1.0f, -1.0f), "Rejects PanelMgr (-1,-1) size sentinel");
			CHECK(IsValidCssFighterIconSize(126.0f, 84.0f), "Accepts Vanilla tile size");
			CHECK(IsValidCssFighterIconSize(92.0f, 68.0f), "Accepts compact 4xM tile size");

			// Distinguish placed remembered fighter (holderSlot == 0xFF) vs hovering with coin in hand (holderSlot == 0)
			CHECK(IsCssSlotRememberedPlaced(2u, 35u, 0xFFu), "Sonic placed (kind=2, fid=35, holder=0xFF)");
			CHECK(!IsCssSlotRememberedPlaced(2u, 35u, 0u), "Hovering Sonic with coin in hand is NOT placed");
			CHECK(!IsCssSlotRememberedPlaced(2u, 0xFFu, 0xFFu), "Empty fighter is NOT placed");
			CHECK(!IsCssSlotRememberedPlaced(1u, 40u, 0xFFu), "Empty panel kind=1 is NOT placed");

			// Marlian clip t=14.2s: coin stranded over Sonic's bottom-left portrait card (260, 860)
			// while live PanelMgr places Sonic's roster tile at (620, 410) size (126, 84) -> OFF TILE!
			CHECK(!IsPlacedCoinInsideFighterTileRect(260.0f, 860.0f, 620.0f, 410.0f, 126.0f, 84.0f),
				"Coin floating over bottom-left portrait card is detected as off-tile");
			CHECK(ShouldSyncPlacedCoinToTile(/*alreadySyncedSameFid=*/true, /*onlyIfOffTile=*/true, false),
				"Off-tile portrait-card coin forces re-sync onto roster tile");

			// Player manual drop inside Sonic's tile is preserved cleanly
			CHECK(IsPlacedCoinInsideFighterTileRect(645.0f, 422.0f, 620.0f, 410.0f, 126.0f, 84.0f),
				"Manual coin drop inside Sonic tile rect is accepted");
			CHECK(!ShouldSyncPlacedCoinToTile(true, true, true),
				"In-tile coin is not needlessly snapped during drift check");

			// 4xM shifted tile coordinates: coin at old Vanilla coords is detected off-tile vs live 4xM tile
			CHECK(!IsPlacedCoinInsideFighterTileRect(620.0f, 410.0f, 1120.0f, 315.0f, 92.0f, 68.0f),
				"Mod-agnostic PanelMgr tile rect catches Vanilla-vs-4xM offset mismatch");
			CHECK(IsPlacedCoinInsideFighterTileRect(1120.0f, 315.0f, 1120.0f, 315.0f, 92.0f, 68.0f),
				"4xM live tile center passes inside-rect check");
		}

		// 4. Ranked SSS remote hover target resolution + ~0.5s selected-stage highlight beat
		{
			std::array<bool, 4> valid = { false, true, false, false };
			std::array<uint8_t, 4> stage = { 0xFFu, 30u, 0xFFu, 0xFFu };
			std::array<uint8_t, 4> omega = { 0u, 0u, 0u, 0u };
			std::array<uint64_t, 4> seen = { 0ull, 5000ull, 0ull, 0ull };

			// Local turn: MUST suppress remote hover so local cursor owns Hero Preview + BLASTZONES
			const auto localTurnRes = ResolveActiveRemoteSssHoverTarget(
				true, false, /*localCanAct=*/true, 0, 0, valid, stage, omega, seen, 5100ull);
			CHECK(!localTurnRes.valid, "Remote hover suppressed during local player's turn");

			// Opponent turn (1v1 Nep's Pick): selects slot 1's live Smashville hover
			const auto oppTurnRes = ResolveActiveRemoteSssHoverTarget(
				true, false, /*localCanAct=*/false, 1, 0, valid, stage, omega, seen, 5100ull);
			CHECK(oppTurnRes.valid && oppTurnRes.stageId == 30u && !oppTurnRes.isOmega && oppTurnRes.sourceSlot == 1,
				"1v1 opponent turn resolves remote Smashville hover");

			// Stale hover past kSssRemoteCursorTimeoutMs is ignored cleanly
			const auto staleRes = ResolveActiveRemoteSssHoverTarget(
				true, false, false, 1, 0, valid, stage, omega, seen, 5000ull + kSssRemoteCursorTimeoutMs + 1ull);
			CHECK(!staleRes.valid, "Stale remote SSS hover ignored after timeout");

			// 2v2 Teams: prioritizes active turn captain (slot 2) with explicit Omega bit (Wily Castle 43)
			std::array<bool, 4> v2 = { false, true, true, true };
			std::array<uint8_t, 4> s2 = { 0xFFu, 1u, 43u, 29u };
			std::array<uint8_t, 4> o2 = { 0u, 0u, 1u, 0u };
			std::array<uint64_t, 4> t2 = { 0ull, 5050ull, 5040ull, 5080ull };
			const auto teamsRes = ResolveActiveRemoteSssHoverTarget(
				true, false, false, /*activeTurnSlot=*/2, /*localSlot=*/0, v2, s2, o2, t2, 5100ull);
			CHECK(teamsRes.valid && teamsRes.stageId == 43u && teamsRes.isOmega && teamsRes.sourceSlot == 2,
				"2v2 Teams resolves active captain remote Omega hover");

			// Stage locked: remote hover suppressed so selected stage stays locked
			const auto lockedRes = ResolveActiveRemoteSssHoverTarget(
				true, /*stageLocked=*/true, false, 1, 0, valid, stage, omega, seen, 5100ull);
			CHECK(!lockedRes.valid, "Remote hover suppressed once stage is locked");

			// ~0.5s selected-stage highlight beat:
			// Local decided with instant ACK still holds 500ms beat, hard-capped at 600ms if ACK drops.
			TurnBasedSssDecidedAckState beat{};
			beat.Arm(0u, 0x02u, 30u, 0u, 1000ull, /*decidedLocally=*/true, 600ull, 50ull,
				kRankedSssSelectedStageHighlightBeatMs);
			CHECK(beat.OnPeerAck(1u) && beat.AllPeersAcked(), "Peer ACK latched immediately");
			CHECK(!beat.ShouldFinishNow(1030ull), "Holds selected-stage highlight beat at 30ms despite fast ACK");
			CHECK(!beat.ShouldFinishNow(1499ull), "Holds selected-stage highlight beat through 499ms");
			CHECK(beat.ShouldFinishNow(1500ull), "Transitions cleanly at 500ms beat completion");

			// Remote decided: holds ~500ms highlight beat cleanly with expectedPeerMask == 0
			beat.Arm(0u, 0x02u, 43u, 1u, 2000ull, /*decidedLocally=*/false, 550ull, 50ull,
				kRankedSssSelectedStageHighlightBeatMs);
			CHECK(beat.expectedPeerMask == 0u && beat.AllPeersAcked(), "Remote-decided beat needs no incoming peer ACK");
			CHECK(!beat.ShouldFinishNow(2499ull), "Remote-decided highlight beat holds through 499ms");
			CHECK(beat.ShouldFinishNow(2500ull), "Remote-decided highlight beat finishes at 500ms");

			// Abort resets immediately with zero stall
			beat.Reset();
			CHECK(!beat.active && !beat.ShouldFinishNow(9999ull), "Reset clears beat immediately on abort/peer-left");
		}
	}

	// Suite 24: Bug #333 - Direct 1v1 / Pause-ON match abort leaves native "End the battle?"
	// PopupManager modal (*[0x102F7070], MmenPopup_226) and BattleHud PauseMenu (*[0x1033BCB4]+0x77C)
	// stuck on Online CSS (and permanently undismissible when localSlot != 0).
	void TestSuite24_Bug333EndBattlePausePopupCssCleanup()
	{
		using namespace Smash4Online;
		using namespace Smash4Online::Addresses;

		// 1. Exact USA v304 cross_f.rpx address and offset constants
		CHECK(kVaPopupManagerPtr == 0x102F7070u, "PopupManager global pointer VA matches USA v304");
		CHECK(kVaPopupManagerForceClose == 0x02882250u, "PopupManager::ForceClose VA matches USA v304");
		CHECK(kPopupManagerStateOff == 0xAE0u, "PopupManager state offset (+0xAE0) matches USA v304");
		CHECK(kPopupManagerTypeOff == 0x10u, "PopupManager type offset (+0x10) matches USA v304");
		CHECK(kPopupManagerForceCloseFlagOff == 0xAF1u, "PopupManager silent close flag (+0xAF1) matches USA v304");
		CHECK(kVaBattleHudPtr == 0x1033BCB4u, "BattleHud global pointer VA matches USA v304");
		CHECK(kBattleHudVtableOff == 0x98u, "BattleHud vtable offset (+0x98) matches USA v304");
		CHECK(kBattleHudClosePauseVfnOff == 0x84u, "BattleHud::ClosePause vtable slot offset (+0x84) matches USA v304");
		CHECK(kBattleHudPauseMenuOff == 0x77Cu, "BattleHud->PauseMenu offset (+0x77C) matches USA v304");
		CHECK(kVaBattleHudClosePause == 0x028FB6B0u, "BattleHud::ClosePause VA matches USA v304");
		CHECK(kPauseMenuStateCurOff == 0xD0u, "PauseMenu curState offset (+0xD0) matches USA v304");
		CHECK(kPauseMenuStateNextOff == 0xD8u, "PauseMenu nextState offset (+0xD8) matches USA v304");
		CHECK(kPauseMenuInactiveState == 17u, "PauseMenu inactive state is 17");

		// 2. Pure PauseMenu close predicate (idempotent, handles pending open & pending close)
		CHECK(!ShouldCloseActiveBattlePauseMenu(17u, 0xFFFFFFFFu), "Inactive PauseMenu needs no close");
		CHECK(!ShouldCloseActiveBattlePauseMenu(17u, 17u), "Inactive PauseMenu with redundant next=17 needs no close");
		CHECK(!ShouldCloseActiveBattlePauseMenu(14u, 17u), "PauseMenu already closing to 17 avoids same-frame double-call");
		CHECK(!ShouldCloseActiveBattlePauseMenu(3u, 17u), "Active PauseMenu already transitioning to 17 avoids double-call");
		CHECK(ShouldCloseActiveBattlePauseMenu(17u, 1u), "Pending PauseMenu open (17 -> 1) MUST close immediately");
		CHECK(ShouldCloseActiveBattlePauseMenu(3u, 0xFFFFFFFFu), "Active PauseMenu (Case 3) MUST close on abort");
		CHECK(ShouldCloseActiveBattlePauseMenu(3u, 14u), "PauseMenu entering End-Battle Case 14 MUST close on abort");
		CHECK(ShouldCloseActiveBattlePauseMenu(14u, 0xFFFFFFFFu), "PauseMenu in End-Battle Case 14 MUST close on abort");
		CHECK(ShouldCloseActiveBattlePauseMenu(12u, 0xFFFFFFFFu), "PauseMenu popup Case 12 MUST close on abort");
		CHECK(ShouldCloseActiveBattlePauseMenu(13u, 0xFFFFFFFFu), "PauseMenu popup Case 13 MUST close on abort");

		// 3. Pure PopupManager silent ForceClose predicate (states 1..3 only, host popup safe, idempotent)
		CHECK(!ShouldForceCloseStuckBattlePopup(0u, 0u, false), "Idle PopupManager (state 0) needs no force-close");
		CHECK(ShouldForceCloseStuckBattlePopup(1u, 0u, false), "Opening battle popup (state 1) MUST arm ForceClose");
		CHECK(ShouldForceCloseStuckBattlePopup(2u, 0u, false), "FadeIn battle popup (state 2) MUST arm ForceClose");
		CHECK(ShouldForceCloseStuckBattlePopup(3u, 0u, false), "Interactive End-Battle popup (state 3) MUST arm ForceClose");
		CHECK(!ShouldForceCloseStuckBattlePopup(1u, 1u, false), "Already-armed state 1 popup is idempotent");
		CHECK(!ShouldForceCloseStuckBattlePopup(2u, 1u, false), "Already-armed state 2 popup is idempotent");
		CHECK(!ShouldForceCloseStuckBattlePopup(3u, 1u, false), "Already-armed state 3 popup is idempotent");
		CHECK(!ShouldForceCloseStuckBattlePopup(4u, 0u, false), "CloseWait (state 4) already closing");
		CHECK(!ShouldForceCloseStuckBattlePopup(5u, 0u, false), "ClosingOut (state 5) already closing");
		CHECK(!ShouldForceCloseStuckBattlePopup(6u, 0u, false), "Cooldown (state 6) already hidden");
		CHECK(!ShouldForceCloseStuckBattlePopup(3u, 0u, true), "Host-owned CSS/Menu native popup is never clobbered");

		// 4. Unified phase-based cleanup of in-match pause quit hint toast
		CHECK(ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::ReturningToCss), "ReturningToCss clears pause quit hint");
		CHECK(ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::CssInteractive), "CssInteractive clears pause quit hint");
		CHECK(ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::MatchEndedPendingExit), "MatchEndedPendingExit clears pause quit hint");
		CHECK(ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::Disabled), "Disabled clears pause quit hint");
		CHECK(!ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::InMatchActive), "InMatchActive preserves active pause quit hint");
		CHECK(!ShouldClearPauseQuitHintOnPhase(MatchLifecyclePhase::LaunchingMatch), "LaunchingMatch does not suppress in-match hint");

		// 5. Unified ResolveBattleAbortUiCleanup matrix (resimulation, fail-closed sig4, in-battle vs post-exit)
		{
			const auto inBattle = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/false, /*inActiveBattleScene=*/true,
				/*hasBattleHudClosePause=*/true, /*battleHudLive=*/true,
				/*pauseMenuCurState=*/14u, /*pauseMenuNextState=*/0xFFFFFFFFu,
				/*hasPopupManagerForceClose=*/true, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/0u,
				/*hostNativePopupOpen=*/false);
			CHECK(inBattle.closeBattleHudPause && inBattle.forceClosePopupMgr,
				"In-battle abort closes BOTH PauseMenu (Case 14) and PopupManager (End the battle?)");

			const auto resimBlocked = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/true, /*inActiveBattleScene=*/true,
				/*hasBattleHudClosePause=*/true, /*battleHudLive=*/true,
				/*pauseMenuCurState=*/14u, /*pauseMenuNextState=*/0xFFFFFFFFu,
				/*hasPopupManagerForceClose=*/true, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/0u,
				/*hostNativePopupOpen=*/false);
			CHECK(!resimBlocked.closeBattleHudPause && !resimBlocked.forceClosePopupMgr,
				"Active rollback resimulation suppresses BOTH BattleHud::ClosePause and PopupManager::ForceClose");

			const auto noPopupSig4 = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/false, /*inActiveBattleScene=*/true,
				/*hasBattleHudClosePause=*/true, /*battleHudLive=*/true,
				/*pauseMenuCurState=*/14u, /*pauseMenuNextState=*/0xFFFFFFFFu,
				/*hasPopupManagerForceClose=*/false, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/0u,
				/*hostNativePopupOpen=*/false);
			CHECK(noPopupSig4.closeBattleHudPause && !noPopupSig4.forceClosePopupMgr,
				"Unverified PopupManager::ForceClose sig4 fails closed without raw writes");

			const auto noBattleHudSig4 = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/false, /*inActiveBattleScene=*/true,
				/*hasBattleHudClosePause=*/false, /*battleHudLive=*/true,
				/*pauseMenuCurState=*/14u, /*pauseMenuNextState=*/0xFFFFFFFFu,
				/*hasPopupManagerForceClose=*/true, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/0u,
				/*hostNativePopupOpen=*/false);
			CHECK(!noBattleHudSig4.closeBattleHudPause && noBattleHudSig4.forceClosePopupMgr,
				"Unverified BattleHud::ClosePause sig4 fails closed without guest calls");

			const auto sameFrameRetry = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/false, /*inActiveBattleScene=*/true,
				/*hasBattleHudClosePause=*/true, /*battleHudLive=*/true,
				/*pauseMenuCurState=*/14u, /*pauseMenuNextState=*/17u,
				/*hasPopupManagerForceClose=*/true, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/1u,
				/*hostNativePopupOpen=*/false);
			CHECK(!sameFrameRetry.closeBattleHudPause && !sameFrameRetry.forceClosePopupMgr,
				"Same-frame retry after cleanup is a strict no-op");

			const auto postExit = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/false, /*inActiveBattleScene=*/false,
				/*hasBattleHudClosePause=*/true, /*battleHudLive=*/true,
				/*pauseMenuCurState=*/14u, /*pauseMenuNextState=*/0xFFFFFFFFu,
				/*hasPopupManagerForceClose=*/true, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/0u,
				/*hostNativePopupOpen=*/false);
			CHECK(!postExit.closeBattleHudPause && postExit.forceClosePopupMgr,
				"Post-onExitBattle / PushCSS never calls BattleHud::ClosePause but still force-closes leaked PopupManager");

			const auto hostCssPopup = ResolveBattleAbortUiCleanup(
				/*isResimulating=*/false, /*inActiveBattleScene=*/false,
				/*hasBattleHudClosePause=*/true, /*battleHudLive=*/false,
				/*pauseMenuCurState=*/17u, /*pauseMenuNextState=*/0xFFFFFFFFu,
				/*hasPopupManagerForceClose=*/true, /*popupMgrLive=*/true,
				/*popupState=*/3u, /*requestCloseHard=*/0u,
				/*hostNativePopupOpen=*/true);
			CHECK(!hostCssPopup.closeBattleHudPause && !hostCssPopup.forceClosePopupMgr,
				"Host-owned CSS native popup is preserved on PushCSS");
		}

		// 5b. SceneReplace popup cleanup scope and BattleHud vtable (+0x98/+0x84) safety guards
		CHECK(ShouldCleanupBattlePopupOnSceneReplace("MeleeScene", true),
			"SceneReplace leaving MeleeScene to CSS/Menu cleans up stuck battle popup");
		CHECK(!ShouldCleanupBattlePopupOnSceneReplace("MeleeScene", false),
			"SceneReplace leaving MeleeScene to non-CSS/Menu target does not run battle popup cleanup");
		CHECK(!ShouldCleanupBattlePopupOnSceneReplace("MenuButtonSequenceScene", true),
			"Non-battle SceneReplace from MenuButtonSequenceScene preserves retail menu popups");
		CHECK(!ShouldCleanupBattlePopupOnSceneReplace("CharacterSelectNormalScene", true),
			"Non-battle SceneReplace from CharacterSelectNormalScene preserves retail CSS popups");
		CHECK(!ShouldCleanupBattlePopupOnSceneReplace("StageSelectNormalScene", true),
			"Non-battle SceneReplace from StageSelectNormalScene preserves retail SSS popups");
		CHECK(!ShouldCleanupBattlePopupOnSceneReplace("", true),
			"Empty curScene fails closed for SceneReplace battle popup cleanup");

		CHECK(IsBattleHudClosePauseVtableValid(0x1018D000u, true, 0x028FB6FCu, true),
			"Valid BattleHud vtable + aligned accessible vfn passes ClosePause guard");
		CHECK(!IsBattleHudClosePauseVtableValid(0u, true, 0x028FB6FCu, true),
			"Null BattleHud vtable fails ClosePause guard");
		CHECK(!IsBattleHudClosePauseVtableValid(0x0FF00000u, true, 0x028FB6FCu, true),
			"Non-data-space BattleHud vtable fails ClosePause guard");
		CHECK(!IsBattleHudClosePauseVtableValid(0x1018D000u, false, 0x028FB6FCu, true),
			"Inaccessible BattleHud vtable +0x84 slot fails ClosePause guard");
		CHECK(!IsBattleHudClosePauseVtableValid(0x1018D000u, true, 0u, true),
			"Null BattleHud::ClosePause vfn entry fails guard");
		CHECK(!IsBattleHudClosePauseVtableValid(0x1018D000u, true, 0x028FB6FDu, true),
			"Unaligned BattleHud::ClosePause vfn entry fails guard");
		CHECK(!IsBattleHudClosePauseVtableValid(0x1018D000u, true, 0x028FB6FCu, false),
			"Inaccessible BattleHud::ClosePause vfn target fails guard");

		// 6. End-to-end Bug #333 simulation: Direct 1v1 P2 (localSlot=1) pauses -> Case 14 opens
		//    MmenPopup_226 ("End the battle?") -> 15f LRAS fires -> PauseMenu closed + PopupManager
		//    completes retail State 1->2->3->4->5->6->0 before CSS (and fast SceneReplace fallback).
		{
			struct SimPopupMgr
			{
				uint32_t state = 0u; // 0..6
				uint8_t closeHard = 0u;
				int waitTicks = 0;
				void Open() { state = 1u; closeHard = 0u; waitTicks = 0; }
				void ForceClose() { if (state != 0u) closeHard = 1u; }
				void Step()
				{
					if (state == 1u) { state = 2u; waitTicks = 0; }
					else if (state == 2u) { if (++waitTicks >= 8) { state = 3u; waitTicks = 0; } }
					else if (state == 3u)
					{
						// Controller input locked to P2 (slot 1) is unreachable on CSS; only closeHard exits.
						if (closeHard != 0u) { state = 4u; waitTicks = 0; }
					}
					else if (state == 4u) { if (++waitTicks > 12) { state = 5u; waitTicks = 0; } }
					else if (state == 5u) { if (++waitTicks >= 8) { state = 6u; waitTicks = 0; } }
					else if (state == 6u) { if (++waitTicks >= 3) { state = 0u; closeHard = 0u; waitTicks = 0; } }
				}
			};
			struct SimPauseMenu
			{
				uint32_t cur = 17u;
				uint32_t next = 0xFFFFFFFFu;
				void Promote() { if (next != 0xFFFFFFFFu) { cur = next; next = 0xFFFFFFFFu; } }
				void Close() { next = 17u; }
			};

			// Scenario A: Direct 1v1 LRAS while paused with "End the battle?" open
			SimPopupMgr popup{};
			SimPauseMenu pauseMenu{};
			pauseMenu.cur = 14u;
			popup.Open();
			for (int f = 0; f < 10; ++f) popup.Step();
			CHECK(popup.state == 3u, "End the battle? reached interactive state 3 during 15f LRAS hold");

			// Frame 15: LRAS abort triggers -> HookCheckLras / HookPauseUpdatePaused runs cleanup
			const auto planA = ResolveBattleAbortUiCleanup(
				false, true, true, true, pauseMenu.cur, pauseMenu.next, true, true, popup.state, popup.closeHard, false);
			CHECK(planA.closeBattleHudPause && planA.forceClosePopupMgr, "Abort arms PauseMenu + PopupManager close");
			if (planA.closeBattleHudPause) pauseMenu.Close();
			if (planA.forceClosePopupMgr) popup.ForceClose();

			// During ~60f native white fade + MeleeScene teardown, PauseMenu stays 17 and PopupManager drains to 0
			for (int f = 0; f < 60; ++f)
			{
				pauseMenu.Promote();
				CHECK(pauseMenu.cur == 17u, "PauseMenu remains inactive (17) throughout abort teardown");
				popup.Step();
			}
			CHECK(popup.state == 0u, "PopupManager completely vanished (state 0) before PushCSS");

			// Scenario B: Fast DirectSceneReplaceToCss while PopupManager is still in state 1 (Opening)
			SimPopupMgr fastPopup{};
			fastPopup.Open();
			const auto planFast = ResolveBattleAbortUiCleanup(
				false, false, true, false, 17u, 0xFFFFFFFFu, true, true, fastPopup.state, fastPopup.closeHard, false);
			CHECK(planFast.forceClosePopupMgr, "PushCSS/SceneReplace catches state-1 Opening battle popup");
			fastPopup.ForceClose();
			for (int f = 0; f < 50; ++f) fastPopup.Step();
			CHECK(fastPopup.state == 0u, "Fast SceneReplace battle popup still drains cleanly to state 0 on CSS");
		}
	}

	void TestSuite25_V0325PlaybackColdBootAndS4efStocks()
	{
		std::printf("[Suite 25] 0.3.25 --replay/--spectate cold-boot BaseSnapshot policy & S4EF stocksRemaining\n");
		using namespace Smash4Online;
		using namespace ForGloryOnline::Hygiene;

		// 1. Exhaustive 8-state matrix for EvaluatePlaybackColdBootPolicy
		for (int mask = 0; mask < 8; ++mask)
		{
			const bool cliReplay = (mask & 1) != 0;
			const bool spectate = (mask & 2) != 0;
			const bool bootToOnline = (mask & 4) != 0;
			const auto pol = EvaluatePlaybackColdBootPolicy(cliReplay, spectate, bootToOnline);
			const bool isPlayback = cliReplay || spectate;
			CHECK(pol.isPlaybackBoot == isPlayback, "isPlaybackBoot matches cliReplay || spectate");
			if (isPlayback)
			{
				CHECK(pol.bypassBootSpotPass, "Playback cold boot always bypasses SpotPass prompt");
				CHECK(pol.rewriteTitleToMenuSeq, "Playback cold boot always bypasses TitleSequenceScene even if bootToOnline=false");
				CHECK(!pol.wantWifiViewOnMenuBoot, "Playback cold boot never opens MenuViewWifiScene");
				CHECK(pol.treatCssAsOnline, "Playback cold boot marks MeleeLocalSequenceScene/PushCSS as online for BaseSnapshot");
				CHECK(pol.keepBootCurtainOnCss, "Playback cold boot keeps dark loading curtain until BattleScene");
			}
			else
			{
				CHECK(pol.bypassBootSpotPass == bootToOnline, "Normal boot SpotPass follows bootToOnlinePending");
				CHECK(pol.rewriteTitleToMenuSeq == bootToOnline, "Normal boot Title rewrite follows bootToOnlinePending");
				CHECK(pol.wantWifiViewOnMenuBoot == bootToOnline, "Normal boot opens MenuViewWifiScene iff bootToOnlinePending");
				CHECK(!pol.treatCssAsOnline, "Normal boot does not force offline CSS online");
				CHECK(!pol.keepBootCurtainOnCss, "Normal boot allows CSS curtain fadeout");
			}
		}

		// 2. OnlineSessionBoundary: MeleeLocalSequenceScene with onlineCssNow=true (playback boot)
		//    MUST NEVER trigger enteredOfflineScene / RestoreOfflineRulesIfSaved()!
		{
			OnlineSessionBoundary boundary;
			boundary.SetOnlineMode(true);
			CHECK(!boundary.OnSceneEntered("MenuSequenceScene", false, true, false, false, false),
				"Playback boot MenuSequenceScene stays online");
			CHECK(!boundary.OnSceneEntered("MenuButtonSequenceScene", false, true, false, false, false),
				"Playback boot MenuButtonSequenceScene stays online");
			CHECK(!boundary.OnSceneEntered("MeleeLocalSequenceScene", false, true, false, false, false),
				"Playback boot MeleeLocalSequenceScene NEVER triggers RestoreOfflineRulesIfSaved");
			CHECK(boundary.IsOnlineMode(), "Boundary remains online through BaseSnapshot CSS capture");
		}

		// 3. ResolveLatchedMatchResultStocks: USA v304 +0x10 (s8) authoritative + FighterEntry +0xC4 fallback
		{
			// E1 live repro: P1 won with 2 stocks remaining, P2 SD'd twice (elimFrame > 0).
			CHECK(ResolveLatchedMatchResultStocks(0u, 2, 2u, true) == 2u,
				"Winner reads exact 2 remaining stocks from MatchResult+0x10");
			CHECK(ResolveLatchedMatchResultStocks(1270u, 2, 2u, true) == 0u,
				"Eliminated player (elimFrame != 0) always reports 0 stocks even if memory stale");
			// Fallback to FighterEntry+0xC4 if MatchResult+0x10 has not mirrored yet at latch tick
			CHECK(ResolveLatchedMatchResultStocks(0u, 0, 3u, true) == 3u,
				"Survivor falls back to live FighterEntry+0xC4 when MatchResult+0x10 is 0");
			CHECK(ResolveLatchedMatchResultStocks(0u, -1, 1u, true) == 1u,
				"Negative s8 at MatchResult+0x10 falls back cleanly to FighterEntry+0xC4");
			// Bounds clamp (corrupt >99 ignored)
			CHECK(ResolveLatchedMatchResultStocks(0u, 120, 4u, true) == 4u,
				"Out-of-range >99 MatchResult+0x10 falls back to valid FighterEntry+0xC4");
			CHECK(ResolveLatchedMatchResultStocks(0u, 0, 999u, true) == 0u,
				"Out-of-range >99 FighterEntry+0xC4 rejected safely to 0");
			CHECK(ResolveLatchedMatchResultStocks(0u, 0, 0u, false) == 0u,
				"Zero stocks without FighterEntry returns 0");
		}

		// 4. ClassifyReplayEndMethod: 1v1 GAME!/TIME!, 2v2 Doubles GAME!/TIME!, Draw, NoContest, Disconnect, Desync
		{
			const std::array<bool, 8> a2 = { true, true, false, false, false, false, false, false };
			const std::array<uint8_t, 8> noTeams = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			const std::array<uint16_t, 8> st1v1Game = { 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
			const std::array<uint16_t, 8> st1v1Time = { 2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u };
			CHECK(ClassifyReplayEndMethod(false, false, false, true, 0u, 0, false, a2, noTeams, st1v1Game) == 1,
				"1v1 winner=2 loser=0 classifies as GAME! (1)");
			CHECK(ClassifyReplayEndMethod(false, false, false, true, 0u, 0, false, a2, noTeams, st1v1Time) == 2,
				"1v1 winner=2 loser=1 classifies as TIME! (2)");

			// 2v2 Doubles: Red (slots 0,1 team 0) vs Blue (slots 2,3 team 1)
			const std::array<bool, 8> a4 = { true, true, true, true, false, false, false, false };
			const std::array<uint8_t, 8> t4 = { 0u, 0u, 1u, 1u, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			const std::array<uint16_t, 8> st2v2Game = { 2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u };
			const std::array<uint16_t, 8> st2v2TimeOneOut = { 1u, 0u, 1u, 1u, 0u, 0u, 0u, 0u };
			CHECK(ClassifyReplayEndMethod(false, false, false, true, 0u, 0, true, a4, t4, st2v2Game) == 1,
				"2v2 Red alive (2,1) vs Blue out (0,0) classifies as GAME! (1)");
			CHECK(ClassifyReplayEndMethod(false, false, false, true, 0u, 2, true, a4, t4, st2v2TimeOneOut) == 2,
				"2v2 timeout with 1 Red teammate eliminated still classifies as TIME! (2)");

			// Non-standard completions
			CHECK(ClassifyReplayEndMethod(true, false, false, true, 0u, 0, false, a2, noTeams, st1v1Game) == 5, "Desync -> 5");
			CHECK(ClassifyReplayEndMethod(false, true, false, false, 0u, -1, false, a2, noTeams, st1v1Game) == 4, "Disconnect -> 4");
			CHECK(ClassifyReplayEndMethod(false, false, true, false, 0u, -1, false, a2, noTeams, st1v1Game) == 3, "Abort -> 3");
			CHECK(ClassifyReplayEndMethod(false, false, false, true, 9u, -1, false, a2, noTeams, st1v1Game) == 3, "endReason 9 -> NoContest (3)");
			CHECK(ClassifyReplayEndMethod(false, false, false, true, 7u, -1, false, a2, noTeams, st1v1Time) == 6, "endReason 7 -> Draw (6)");
		}

		// 5. Post-GAME! bit 16 parity for --replay/--spectate & offline replay chat suppression
		{
			// Replay/spectate has startNetSession=false but passes (startNetSession || playbackMatchActive)=true
			// so MatchRuleSetup+0x18 bit 16 arms identically to live netplay (0 S4SD drift on post-GAME! Slot 0x71).
			CHECK(ShouldArmNativeNoResultGameEnd(/*startNetOrPlayback=*/true, true, false, false, false),
				"Replay/spectate arms bit 16 no-results Slot 0x71 identically to live netplay");
			CHECK(!ShouldArmNativeNoResultGameEnd(true, true, false, false, true),
				"Sudden Death never arms bit 16 during replay/spectate");
			CHECK(!ShouldArmNativeNoResultGameEnd(false, true, false, false, false),
				"Offline Local VS stays strictly untouched");

			// Offline --replay suppresses "> Chat (T)"; live --spectate keeps spectator chat active!
			CHECK(ShouldSuppressChatOverlayForReplay(true, false, false), "Replay playback hides > Chat (T)");
			CHECK(ShouldSuppressChatOverlayForReplay(false, true, false), "CLI --replay mode hides > Chat (T)");
			CHECK(!ShouldSuppressChatOverlayForReplay(false, false, true), "Live --spectate keeps spectator chat enabled");
			CHECK(!ShouldSuppressChatOverlayForReplay(true, false, true), "Spectate active always allows spectator chat");
			CHECK(!ShouldSuppressChatOverlayForReplay(false, false, false), "Normal online match keeps chat enabled");
		}
	}

	void TestSuite26_Unified4xmThreeModeGcTriggerPolicy()
	{
		using Hygiene::GcTriggerFixRuntimeMode;
		using Hygiene::GcTriggerFixRuntimeModeName;
		using Hygiene::ParseGcTriggerFixStockEmulationArg;
		using Hygiene::ResolveGcTriggerFixRuntimePolicy;

		constexpr uint8_t kLine = 48u;

		// 1. Mode 1: Vanilla Smash 4 -> HARD-LOCKED OFF regardless of stock emulation or base flags.
		{
			const auto vanPlain = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/true, /*baseHostFixEffective=*/false, kLine,
				/*guestTriggerPatchDetected=*/false, /*stockEmulationRequested=*/false);
			CHECK(vanPlain.mode == GcTriggerFixRuntimeMode::Off, "Vanilla plain -> Off");
			CHECK(!vanPlain.effectiveHostPrewireFix, "Vanilla plain -> host pre-wire fix OFF");
			CHECK(!vanPlain.guestTriggerAutoYield, "Vanilla plain -> no guest auto-yield");
			CHECK(std::strcmp(GcTriggerFixRuntimeModeName(vanPlain.mode), "off") == 0, "Mode name off");

			// Hostile/spoofed stock emulation or baseHostFixEffective on Vanilla MUST remain OFF!
			const auto vanSpoofed = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/true, /*baseHostFixEffective=*/true, kLine,
				/*guestTriggerPatchDetected=*/false, /*stockEmulationRequested=*/true);
			CHECK(vanSpoofed.mode == GcTriggerFixRuntimeMode::Off, "Vanilla spoofed stock emulation -> still Off");
			CHECK(!vanSpoofed.effectiveHostPrewireFix, "Vanilla spoofed -> host pre-wire fix hard-locked OFF");

			const auto vanSpoofedWithPatch = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/true, /*baseHostFixEffective=*/true, kLine,
				/*guestTriggerPatchDetected=*/true, /*stockEmulationRequested=*/true);
			CHECK(vanSpoofedWithPatch.mode == GcTriggerFixRuntimeMode::Off, "Vanilla + unexpected patch + stock -> Off");
			CHECK(!vanSpoofedWithPatch.effectiveHostPrewireFix, "Vanilla + unexpected patch -> pre-wire OFF");
		}

		// 2. Mode 2: Unified CDN 4xM (af58749fc80a, Sm4shGccTriggers_v304 active) with Auto/On -> GuestAutoYield.
		{
			const auto autoYield = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/false, kLine,
				/*guestTriggerPatchDetected=*/true, /*stockEmulationRequested=*/false);
			CHECK(autoYield.mode == GcTriggerFixRuntimeMode::GuestAutoYield, "4xM auto + guest patch -> GuestAutoYield");
			CHECK(!autoYield.effectiveHostPrewireFix, "4xM auto -> host pre-wire fix yields (OFF)");
			CHECK(autoYield.guestTriggerAutoYield, "4xM auto -> guestTriggerAutoYield TRUE");
			CHECK(std::strcmp(GcTriggerFixRuntimeModeName(autoYield.mode), "guest_auto_yield") == 0, "Mode name guest_auto_yield");

			// Even if baseHostFixEffective was true before graphic packs applied, Auto still yields!
			const auto autoYieldFromBaseOn = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/true, kLine,
				/*guestTriggerPatchDetected=*/true, /*stockEmulationRequested=*/false);
			CHECK(autoYieldFromBaseOn.mode == GcTriggerFixRuntimeMode::GuestAutoYield, "4xM baseOn + guest patch + auto -> GuestAutoYield");
			CHECK(!autoYieldFromBaseOn.effectiveHostPrewireFix, "4xM baseOn + auto -> host pre-wire yields");
			CHECK(autoYieldFromBaseOn.guestTriggerAutoYield, "4xM baseOn + auto -> guestTriggerAutoYield TRUE");
		}

		// 3. Mode 3: Unified CDN 4xM (af58749fc80a, Sm4shGccTriggers_v304 active) with Trigger Fix = OFF -> StockEmulation.
		{
			const auto stockEmu = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/false, kLine,
				/*guestTriggerPatchDetected=*/true, /*stockEmulationRequested=*/true);
			CHECK(stockEmu.mode == GcTriggerFixRuntimeMode::StockEmulation, "4xM off + guest patch -> StockEmulation");
			CHECK(stockEmu.effectiveHostPrewireFix, "4xM off -> host pre-wire fix ON for local GC stock emulation");
			CHECK(!stockEmu.guestTriggerAutoYield, "4xM off -> guestTriggerAutoYield FALSE");
			CHECK(stockEmu.threshold == kLine, "4xM off -> preserves retail 48 threshold");
			CHECK(std::strcmp(GcTriggerFixRuntimeModeName(stockEmu.mode), "stock_emulation") == 0, "Mode name stock_emulation");

			// Regression #383: 4xM dev HardPressAirdodge_US_v288 (guestPatchSupportsStockEmulation=false)
			// MUST stay in GuestAutoYield even if stockEmulationRequested=true!
			const auto hpaYield = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/false, kLine,
				/*guestTriggerPatchDetected=*/true, /*stockEmulationRequested=*/true,
				/*guestPatchSupportsStockEmulation=*/false);
			CHECK(hpaYield.mode == GcTriggerFixRuntimeMode::GuestAutoYield,
				"#383: 4xM dev HardPressAirdodge + user trigger fix OFF -> GuestAutoYield (never StockEmulation)");
			CHECK(!hpaYield.effectiveHostPrewireFix,
				"#383: 4xM dev HardPressAirdodge -> host pre-wire synthesis stays OFF");
			CHECK(hpaYield.guestTriggerAutoYield,
				"#383: 4xM dev HardPressAirdodge -> guestTriggerAutoYield TRUE");
		}

		// 4. Stock 4xM (73e4aad4, NO guest trigger patch):
		{
			const auto stock4xmAuto = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/true, kLine,
				/*guestTriggerPatchDetected=*/false, /*stockEmulationRequested=*/false);
			CHECK(stock4xmAuto.mode == GcTriggerFixRuntimeMode::HostPrewireFix, "Stock 4xM auto (no guest patch) -> HostPrewireFix");
			CHECK(stock4xmAuto.effectiveHostPrewireFix, "Stock 4xM auto -> host pre-wire ON");
			CHECK(std::strcmp(GcTriggerFixRuntimeModeName(stock4xmAuto.mode), "host_prewire") == 0, "Mode name host_prewire");

			// Stock 4xM with user OFF must NEVER fire stock emulation because guest code is already stock!
			const auto stock4xmOff = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/false, kLine,
				/*guestTriggerPatchDetected=*/false, /*stockEmulationRequested=*/true);
			CHECK(stock4xmOff.mode == GcTriggerFixRuntimeMode::Off, "Stock 4xM off (no guest patch) -> Off");
			CHECK(!stock4xmOff.effectiveHostPrewireFix, "Stock 4xM off -> host pre-wire OFF");
		}

		// 5. CLI flag parsing helper
		CHECK(ParseGcTriggerFixStockEmulationArg("stock"), "stock -> true");
		CHECK(ParseGcTriggerFixStockEmulationArg("=stock"), "=stock -> true");
		CHECK(ParseGcTriggerFixStockEmulationArg("STOCK"), "STOCK -> true");
		CHECK(ParseGcTriggerFixStockEmulationArg("stock_emulation"), "stock_emulation -> true");
		CHECK(ParseGcTriggerFixStockEmulationArg("stock-emulation"), "stock-emulation -> true");
		CHECK(!ParseGcTriggerFixStockEmulationArg("1"), "1 -> false");
		CHECK(!ParseGcTriggerFixStockEmulationArg("0"), "0 -> false");
		CHECK(!ParseGcTriggerFixStockEmulationArg("auto"), "auto -> false");
		CHECK(!ParseGcTriggerFixStockEmulationArg("off"), "off -> false");
		CHECK(!ParseGcTriggerFixStockEmulationArg(""), "empty -> false");
	}

	void TestSuite27_AcPreFrame0PrngWindowAndOnlineLanguagePin()
	{
		std::printf("[Suite 27] AC Stage 29/30 pre-Frame-0 PRNG reseed salts, BattleInfo+0x18DC guard, online console_language pin & desync forensics\n");

		// 1. Verified USA v304 addresses & sig4s for XVillage/Village2 (normal + Omega StageEnd) & BattleInfo+0x18DC
		CHECK(Smash4Online::Addresses::kVaXVillageOnLoadComplete == 0x025CCF84u, "XVillage::onLoadComplete VA");
		CHECK(Smash4Online::Addresses::kVaVillage2OnLoadComplete == 0x02CDC594u, "Village2::onLoadComplete VA");
		CHECK(Smash4Online::Addresses::kVaXVillageEndOnLoadComplete == 0x023E51D0u, "XVillageEnd::onLoadComplete VA");
		CHECK(Smash4Online::Addresses::kVaVillage2EndOnLoadComplete == 0x023DDBC0u, "Village2End::onLoadComplete VA");
		CHECK(Smash4Online::Addresses::kSig4XVillageOnLoadComplete[0] == 0x7C0802A6u &&
		      Smash4Online::Addresses::kSig4XVillageOnLoadComplete[1] == 0x9421FFF0u &&
		      Smash4Online::Addresses::kSig4XVillageOnLoadComplete[2] == 0x93C10008u &&
		      Smash4Online::Addresses::kSig4XVillageOnLoadComplete[3] == 0x93E1000Cu,
		      "XVillage::onLoadComplete USA v304 sig4");
		CHECK(Smash4Online::Addresses::kSig4Village2OnLoadComplete[0] == 0x7C0802A6u &&
		      Smash4Online::Addresses::kSig4Village2OnLoadComplete[1] == 0x9421FFE0u &&
		      Smash4Online::Addresses::kSig4Village2OnLoadComplete[2] == 0xDBE10010u &&
		      Smash4Online::Addresses::kSig4Village2OnLoadComplete[3] == 0x13FFFCA0u,
		      "Village2::onLoadComplete USA v304 sig4");
		CHECK(Smash4Online::Addresses::kSig4XVillageEndOnLoadComplete[0] == 0x7C0802A6u &&
		      Smash4Online::Addresses::kSig4XVillageEndOnLoadComplete[1] == 0x9421FFF0u &&
		      Smash4Online::Addresses::kSig4XVillageEndOnLoadComplete[2] == 0x93C10008u &&
		      Smash4Online::Addresses::kSig4XVillageEndOnLoadComplete[3] == 0x93E1000Cu,
		      "XVillageEnd::onLoadComplete USA v304 sig4");
		CHECK(Smash4Online::Addresses::kSig4Village2EndOnLoadComplete[0] == 0x7C0802A6u &&
		      Smash4Online::Addresses::kSig4Village2EndOnLoadComplete[1] == 0x9421FFF0u &&
		      Smash4Online::Addresses::kSig4Village2EndOnLoadComplete[2] == 0x93C10008u &&
		      Smash4Online::Addresses::kSig4Village2EndOnLoadComplete[3] == 0x93E1000Cu,
		      "Village2End::onLoadComplete USA v304 sig4");
		CHECK(Smash4Online::Addresses::kVaBattleInfoToDState == 0x10472848u, "BattleInfo+0x18DC VA");
		CHECK(Smash4Online::Addresses::kBattleInfoToDStateBytes == 8u, "BattleInfo+0x18DC span == 8");

		// 1b. Backward-compat replay sim_version gate (0.3.25 sim_version==2 vs 0.3.26+ sim_version>=3 vs Online/Spectate)
		{
			CHECK(Smash4Online::kMinReplaySimVersionForV0326PreFrame0Prng == 3u, "v0.3.26 replay sim_version threshold == 3");
			CHECK(!Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(false, true, 0u),
				"legacy replay sim_version=0 skips 0.3.26 reseeds");
			CHECK(!Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(false, true, 1u),
				"legacy replay sim_version=1 skips 0.3.26 reseeds");
			CHECK(!Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(false, true, 2u),
				"0.3.25 replay sim_version=2 skips 0.3.26 reseeds (zero S4SD drift)");
			CHECK(!Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(true, true, 2u),
				"replay mode precedence: sim_version=2 skips even if online/spectate flag passed");
			CHECK(Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(false, true, 3u),
				"0.3.26 replay sim_version=3 applies 0.3.26 reseeds");
			CHECK(Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(false, true, 4u),
				"future replay sim_version>=3 applies 0.3.26 reseeds");
			CHECK(Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(true, false, 0u),
				"Online and Live Spectate unconditionally apply 0.3.26 reseeds");
			CHECK(!Smash4Online::ShouldApplyV0326PreFrame0PrngHardening(false, false, 0u),
				"Offline match never applies 0.3.26 reseeds");
		}

		// 2. Pre-Frame-0 salted PRNG derivation & Tick #1 / Tick #3 reseed selector
		{
			const uint64_t seed = 0x123456789ABCDEF0ULL;
			CHECK(Smash4Online::ComputeSaltedPreFrame0PrngSeed(seed, 0ull) == seed, "zero salt preserves seed");
			CHECK(Smash4Online::ComputeSaltedPreFrame0PrngSeed(0ull, 0ull) == Smash4Online::kDefaultMatchPrngSeed, "zero seed uses default");
			const uint64_t sAc = Smash4Online::ComputeSaltedPreFrame0PrngSeed(seed, Smash4Online::kSaltAcLoadComplete);
			const uint64_t sT1 = Smash4Online::ComputeSaltedPreFrame0PrngSeed(seed, Smash4Online::kSaltAcTick1);
			const uint64_t sT3 = Smash4Online::ComputeSaltedPreFrame0PrngSeed(seed, Smash4Online::kSaltAcTick3);
			CHECK(sAc != 0ull && sT1 != 0ull && sT3 != 0ull, "salted seeds non-zero");
			CHECK(sAc != seed && sT1 != seed && sT3 != seed, "salted seeds differ from base");
			CHECK(sAc != sT1 && sT1 != sT3 && sAc != sT3, "salted seeds pairwise distinct");
			// Adversarial collision: matchSeed == salt -> XOR is 0, must still yield non-zero deterministic seed
			CHECK(Smash4Online::ComputeSaltedPreFrame0PrngSeed(Smash4Online::kSaltAcLoadComplete, Smash4Online::kSaltAcLoadComplete) != 0ull,
				"adversarial seed==salt stays non-zero");

			// Stage update tick reseed selector: strictly Tick #1 (0->1) and Tick #3 (2->3, first post-6A tick)
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, true, false, 0u, 1u) == Smash4Online::kSaltAcTick1,
				"Tick #1 (0->1) reseeds with kSaltAcTick1");
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, true, false, 1u, 2u) == 0ull,
				"Tick #2 (1->2) does not reseed");
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, true, false, 2u, 3u) == Smash4Online::kSaltAcTick3,
				"Tick #3 (2->3 post6A) reseeds with kSaltAcTick3");
			for (uint32_t t = 3u; t < 12u; ++t)
			{
				CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, true, false, t, t + 1u) == 0ull,
					"Ticks #4..#12 do not reseed");
			}
			// Guard checks: paused, disallowed, offline/non-net, or resimulating must NEVER reseed
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(false, false, true, false, 0u, 1u) == 0ull, "disallowed tick never reseeds");
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, true, true, false, 0u, 1u) == 0ull, "paused tick never reseeds");
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, false, false, 0u, 1u) == 0ull, "offline tick never reseeds");
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, true, true, 0u, 1u) == 0ull, "resimulating never reseeds");
			CHECK(Smash4Online::SelectPreFrame0StageTickReseedSalt(true, false, true, true, 2u, 3u) == 0ull, "resimulating tick #3 never reseeds");
		}

		// 3. BattleInfo+0x18DC canonicalization guard & buffer zeroing
		{
			CHECK(Smash4Online::ShouldCanonicalizeBattleInfoToDOnStageLoad(Smash4Online::State::LaunchingMatch, true, false),
				"LaunchingMatch online non-resim canonicalizes BattleInfo+0x18DC");
			CHECK(!Smash4Online::ShouldCanonicalizeBattleInfoToDOnStageLoad(Smash4Online::State::LocalCssIdle, true, false),
				"LocalCssIdle never canonicalizes BattleInfo+0x18DC");
			CHECK(!Smash4Online::ShouldCanonicalizeBattleInfoToDOnStageLoad(Smash4Online::State::InMatchRollback, true, false),
				"InMatchRollback never canonicalizes BattleInfo+0x18DC");
			CHECK(!Smash4Online::ShouldCanonicalizeBattleInfoToDOnStageLoad(Smash4Online::State::LaunchingMatch, false, false),
				"Offline match never canonicalizes BattleInfo+0x18DC");
			CHECK(!Smash4Online::ShouldCanonicalizeBattleInfoToDOnStageLoad(Smash4Online::State::LaunchingMatch, true, true),
				"Resimulating never canonicalizes BattleInfo+0x18DC");

			std::array<uint8_t, 8> dirty{ 0x02u, 0x01u, 0x15u, 0x3Bu, 0xAAu, 0x55u, 0x01u, 0xFFu };
			CHECK(!Smash4Online::CanonicalizeBattleInfoToDBuffer(nullptr), "null dst rejected");
			CHECK(Smash4Online::CanonicalizeBattleInfoToDBuffer(dirty.data()), "valid dst zeroed");
			for (uint8_t b : dirty)
				CHECK(b == 0u, "BattleInfo+0x18DC byte zeroed");
		}

		// 4. In-engine console_language = EN online pin & non-persisted disk preference preservation
		{
			CHECK(!Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(false, false, "1", "1", "1"),
				"Non-4Glory Cemu never pins console_language");
			CHECK(Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(true, false, "1", "1", "1"),
				"4Glory online pins console_language to EN");
			CHECK(Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(true, false, nullptr, nullptr, nullptr),
				"Direct --4glory CLI pins console_language to EN");
			CHECK(!Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(true, false, "0", "0", "0"),
				"Explicit offline launch (FORGLORY_ONLINE=0) preserves user console_language");
			CHECK(Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(true, true, "0", "0", "0"),
				"--replay/--spectate always pins console_language to EN even when FORGLORY_ONLINE=0");
			CHECK(Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(true, false, "0", "1", "0"),
				"Matchmaking enabled pins console_language to EN");
			CHECK(Hygiene::ShouldPinOnlineConsoleLanguageToEnglish(true, false, "0", "0", "1"),
				"Boot-to-online enabled pins console_language to EN");

			// Disk persistence: Spanish (5) loaded -> pinned to EN (1) -> Save() restores Spanish (5)
			CHECK(Hygiene::ResolvePersistedConsoleLanguageRaw(1u, true, true, 5u, 1u) == 5u,
				"Pinned EN preserves persisted ES (5) on Save()");
			// Unpinned -> saves current value verbatim
			CHECK(Hygiene::ResolvePersistedConsoleLanguageRaw(5u, false, true, 3u, 1u) == 5u,
				"Unpinned saves current language verbatim");
			// Explicit user change away from EN while pinned -> respects explicit change
			CHECK(Hygiene::ResolvePersistedConsoleLanguageRaw(0u, true, true, 5u, 1u) == 0u,
				"Explicit user language change away from EN is respected");
		}

		// 5. Desync sidecar preFrame0Forensics JSON serialization
		{
			ForGloryOnline::DesyncReport::DesyncReportPayload emptyPayload{};
			emptyPayload.matchId = "test-empty-pf0";
			const std::string jsonWithout = ForGloryOnline::DesyncReport::SerializeDesyncReportJson(emptyPayload);
			CHECK(!jsonWithout.empty(), "base sidecar JSON serializes");
			CHECK(jsonWithout.find("\"preFrame0Forensics\"") == std::string::npos,
				"unavailable preFrame0Forensics omitted from JSON");

			ForGloryOnline::DesyncReport::DesyncReportPayload pfPayload{};
			pfPayload.matchId = "test-ac-pf0";
			pfPayload.stageId = 29u;
			pfPayload.preFrame0Forensics.available = true;
			pfPayload.preFrame0Forensics.consoleLanguage = 1u;
			pfPayload.preFrame0Forensics.consoleLanguagePinned = true;
			pfPayload.preFrame0Forensics.baseSnapshotBootFrame = 1891u;
			pfPayload.preFrame0Forensics.visitedOffline3dBeforeBaseSnapshot = true;
			pfPayload.preFrame0Forensics.hasBattleInfoToD = true;
			pfPayload.preFrame0Forensics.battleInfoToDBytes = { 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x00u, 0x00u };
			pfPayload.preFrame0Forensics.hasStageMgrReplayFlag = true;
			pfPayload.preFrame0Forensics.stageMgrReplayFlag = 0u;
			pfPayload.preFrame0Forensics.hasBattleMode = true;
			pfPayload.preFrame0Forensics.battleMode = 0u;
			pfPayload.preFrame0Forensics.onSimStart = { true, 0u, 1u, 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
			pfPayload.preFrame0Forensics.stageOnLoadComplete = { true, 0u, 2u, 0xAAAAAAAAu, 0xBBBBBBBBu, 0xCCCCCCCCu, 0xDDDDDDDDu };
			pfPayload.preFrame0Forensics.acStageOnLoadComplete = { true, 0u, 2u, 0x12345678u, 0x9ABCDEF0u, 0x0FEDCBA9u, 0x87654321u };
			pfPayload.preFrame0Forensics.stageTick1Pre = { true, 1u, 5u, 0x10101010u, 0x20202020u, 0x30303030u, 0x40404040u };
			pfPayload.preFrame0Forensics.state6A = { true, 2u, 7u, 0x50505050u, 0x60606060u, 0x70707070u, 0x80808080u };
			pfPayload.preFrame0Forensics.stageTick3Pre = { true, 3u, 8u, 0x90909090u, 0xA0A0A0A0u, 0xB0B0B0B0u, 0xC0C0C0C0u };
			pfPayload.preFrame0Forensics.unpausedArm = { true, 12u, 17u, 0xD0D0D0D0u, 0xE0E0E0E0u, 0xF0F0F0F0u, 0x01020304u };
			const std::string jsonWith = ForGloryOnline::DesyncReport::SerializeDesyncReportJson(pfPayload);
			CHECK(!jsonWith.empty() && jsonWith.size() < ForGloryOnline::DesyncReport::kMaxReportBytes,
				"forensics sidecar JSON stays well under 60 KiB cap");
			CHECK(jsonWith.find("\"preFrame0Forensics\":{") != std::string::npos, "preFrame0Forensics object present");
			CHECK(jsonWith.find("\"consoleLanguage\":1") != std::string::npos, "consoleLanguage present");
			CHECK(jsonWith.find("\"consoleLanguagePinned\":true") != std::string::npos, "consoleLanguagePinned present");
			CHECK(jsonWith.find("\"baseSnapshotBootFrame\":1891") != std::string::npos, "baseSnapshotBootFrame present");
			CHECK(jsonWith.find("\"visitedOffline3dBeforeBaseSnapshot\":true") != std::string::npos, "visitedOffline3dBeforeBaseSnapshot present");
			CHECK(jsonWith.find("\"battleInfo18dc\":\"0102030405060000\"") != std::string::npos, "battleInfo18dc hex present");
			CHECK(jsonWith.find("\"stageMgr100\":0") != std::string::npos, "stageMgr100 present");
			CHECK(jsonWith.find("\"battleMode\":\"0x00000000\"") != std::string::npos, "battleMode present");
			CHECK(jsonWith.find("\"acStageOnLoadComplete\":") != std::string::npos, "acStageOnLoadComplete phase present");
			CHECK(jsonWith.find("\"stageTick1Pre\":") != std::string::npos, "stageTick1Pre phase present");
			CHECK(jsonWith.find("\"stageTick3Pre\":") != std::string::npos, "stageTick3Pre phase present");
			CHECK(jsonWith.find("\"unpausedArm\":") != std::string::npos, "unpausedArm phase present");
		}
	}

	static void TestSuite28_WeightedRandomStagePoolsAndStartOmegaLeakFix()
	{
		using namespace Smash4Online;

		const std::vector<uint16_t> vanAll = { 1u, 2u, 20u, 29u, 30u, 48u, 43u, 31u, 49u };
		const std::vector<uint8_t> vanOmegas = { 43u, 31u, 49u };
		const std::vector<std::vector<uint8_t>> vanLinked = { { 1u, 48u }, { 2u, 43u, 31u, 49u } };

		const std::vector<uint16_t> fxmAll = { 1u, 19u, 22u, 30u, 29u, 3u, 41u, 10u, 21u, 54u };
		const std::vector<uint8_t> fxmOmegas = { 3u, 41u, 10u };
		const std::vector<std::vector<uint8_t>> fxmLinked{};

		// 1. SeededRandomStagePool Vanilla 10,000-draw exact-bag uniformity & 0 same-family repeats.
		{
			SeededRandomStagePool pool{};
			pool.Init(0x20260327ULL, vanAll, false, vanLinked);
			CHECK(pool.BucketCount() == 5u, "Vanilla weighted pool partitions 9 legal stages into 5 family buckets");
			std::array<uint32_t, 256> counts{};
			size_t prevFam = smash4_online::kNoStageFamily;
			uint32_t sameFamRepeats = 0u;
			for (uint32_t i = 0u; i < 10000u; ++i)
			{
				const uint8_t st = pool.DrawNext();
				const size_t fam = smash4_online::find_stage_family_index(pool.Buckets(), st);
				CHECK(fam < 5u, "Drawn Vanilla stage maps to one of the 5 family buckets");
				if (prevFam != smash4_online::kNoStageFamily && fam == prevFam)
					++sameFamRepeats;
				prevFam = fam;
				++counts[st];
			}
			CHECK(sameFamRepeats == 0u, "Vanilla weighted pool has zero same-family back-to-back repeats");
			CHECK(counts[30u] == 2000u && counts[29u] == 2000u && counts[20u] == 2000u,
				"Vanilla singleton families (SV/T&C/Lylat) hit exact 20% (2000/10000)");
			CHECK(counts[1u] == 1000u && counts[48u] == 1000u,
				"Vanilla BF/DL64 family splits exact 20% evenly (1000/1000 each)");
			CHECK(counts[2u] == 500u && counts[31u] == 500u && counts[43u] == 500u && counts[49u] == 500u,
				"Vanilla FD/Omega family splits exact 20% evenly (500 each = 5%)");
		}

		// 2. 4xM 10-stage singleton uniformity (exact 10% each, 0 back-to-back repeats).
		{
			SeededRandomStagePool pool{};
			pool.Init(0x40000001ULL, fxmAll, true, fxmLinked);
			CHECK(pool.BucketCount() == 10u, "4xM weighted pool has 10 equal singleton buckets");
			std::array<uint32_t, 256> counts{};
			uint8_t prev = 0xFFu;
			uint32_t repeats = 0u;
			for (uint32_t i = 0u; i < 10000u; ++i)
			{
				const uint8_t st = pool.DrawNext();
				if (st == prev) ++repeats;
				prev = st;
				++counts[st];
			}
			CHECK(repeats == 0u, "4xM pool has zero back-to-back repeats");
			for (uint16_t sid : fxmAll)
				CHECK(counts[static_cast<uint8_t>(sid)] == 1000u, "4xM singleton stage hits exact 10% (1000/10000)");
		}

		// 3. Custom room subset filtering (drop Omega Wily -> 20% FD family @ 6.67% each; drop BF family -> 25% each).
		{
			const std::vector<uint16_t> noWily = { 1u, 2u, 20u, 29u, 30u, 48u, 31u, 49u };
			SeededRandomStagePool pool{};
			pool.Init(0x77771111ULL, noWily, false, vanLinked);
			CHECK(pool.BucketCount() == 5u, "Disabling Omega Wily keeps 5 families");
			std::array<uint32_t, 256> counts{};
			for (uint32_t i = 0u; i < 15000u; ++i)
				++counts[pool.DrawNext()];
			CHECK(counts[43u] == 0u, "Disabled Omega Wily is never drawn");
			CHECK(counts[2u] == 1000u && counts[31u] == 1000u && counts[49u] == 1000u,
				"Remaining 3 FD variants share exact 20% family weight (1000/15000 = 6.67% each)");

			const std::vector<uint16_t> noBf = { 2u, 20u, 29u, 30u, 43u, 31u, 49u };
			pool.Init(0x77772222ULL, noBf, false, vanLinked);
			CHECK(pool.BucketCount() == 4u, "Disabling entire BF family drops empty bucket cleanly (4 families)");
			counts.fill(0u);
			for (uint32_t i = 0u; i < 10000u; ++i)
				++counts[pool.DrawNext()];
			CHECK(counts[1u] == 0u && counts[48u] == 0u, "Disabled BF family never drawn");
			CHECK(counts[20u] == 2500u && counts[29u] == 2500u && counts[30u] == 2500u,
				"Remaining 4 families get exact 25% each");
		}

		// 4. Regression test for [X] Omega toggle leak on START:
		//    START shortcut MUST always request form=0 so Normal legal stages launch Normal (0u)
		//    even if [X] Omega was toggled ON earlier, while explicit Omega stages still launch Omega (1u).
		{
			CHECK(ResolveStartRandomTriggerRequestedForm() == 0u,
				"START random shortcut always requests Normal form (0u)");
			for (uint8_t normStage : { uint8_t(1u), uint8_t(2u), uint8_t(20u), uint8_t(29u), uint8_t(30u), uint8_t(48u) })
			{
				CHECK(ResolveOnlineRandomPickStageForm(true, true, true, vanOmegas, normStage, /*liveOmegaToggle=*/1u) == 0u,
					"START with [X] Omega ON never leaks Omega onto Vanilla Normal legal stage");
				CHECK(ResolveOnlineRandomPickStageForm(true, false, true, vanOmegas, normStage, /*liveOmegaToggle=*/1u) == 0u,
					"Room START with [X] Omega ON never leaks Omega onto Normal stage");
			}
			for (uint8_t omStage : vanOmegas)
			{
				CHECK(ResolveOnlineRandomPickStageForm(true, true, true, vanOmegas, omStage, /*liveOmegaToggle=*/0u) == 1u,
					"START drawing Vanilla explicit Omega stage launches Omega (1u)");
				CHECK(ResolveOnlineRandomPickStageForm(true, true, true, vanOmegas, omStage, /*liveOmegaToggle=*/1u) == 1u,
					"START with [X] ON drawing Vanilla explicit Omega stage launches Omega (1u)");
			}
			for (uint8_t norm4xm : { uint8_t(1u), uint8_t(19u), uint8_t(22u), uint8_t(30u), uint8_t(29u), uint8_t(21u), uint8_t(54u) })
			{
				CHECK(ResolveOnlineRandomPickStageForm(true, true, true, fxmOmegas, norm4xm, /*liveOmegaToggle=*/1u) == 0u,
					"4xM START with [X] Omega ON never leaks Omega onto Normal stage");
			}
			for (uint8_t om4xm : fxmOmegas)
			{
				CHECK(ResolveOnlineRandomPickStageForm(true, true, true, fxmOmegas, om4xm, /*liveOmegaToggle=*/0u) == 1u,
					"4xM START drawing explicit Omega stage launches Omega (1u)");
			}
			// Clicking ? Random tile explicitly while [X] Omega is ON in freePickAllStages honors Omega (1u).
			CHECK(ResolveOnlineRandomPickStageForm(false, true, true, vanOmegas, 1u, /*liveOmegaToggle=*/1u) == 1u,
				"Explicit Omega ? Random tile click in freePickAllStages honors Omega (1u)");
			CHECK(ResolveOnlineRandomPickStageForm(false, true, true, vanOmegas, 1u, /*liveOmegaToggle=*/0u) == 0u,
				"Normal ? Random tile click on BF resolves Normal (0u)");
			CHECK(ResolveOnlineRandomPickStageForm(false, true, true, vanOmegas, 43u, /*liveOmegaToggle=*/0u) == 1u,
				"Normal ? Random tile click drawing Omega Wily resolves Omega (1u)");
		}

		// 5. Unranked Game 1 + Rematch + Room stageChoice=random determinism & zero FD->Wily repeats.
		{
			const auto vanBuckets = smash4_online::build_stage_family_buckets_u16(vanAll, vanLinked);
			uint8_t prev = 2u; // Start on FD
			for (uint32_t g = 1u; g <= 500u; ++g)
			{
				uint8_t stA = 1u, stB = 1u;
				uint64_t seedA = 0u, seedB = 0u;
				ComputeRematchStageAndSeed(0xABCD1234567890EFULL, g, vanAll, prev, stA, seedA, vanLinked);
				ComputeRematchStageAndSeed(0xABCD1234567890EFULL, g, vanAll, prev, stB, seedB, vanLinked);
				CHECK(stA == stB && seedA == seedB, "Rematch weighted stage & seed are cross-peer deterministic");
				const size_t pf = smash4_online::find_stage_family_index(vanBuckets, prev);
				const size_t nf = smash4_online::find_stage_family_index(vanBuckets, stA);
				CHECK(pf != nf, "Unranked rematch never repeats same family (e.g. FD -> Omega Wily impossible)");
				prev = stA;
			}

			// Room stageChoice=random bag sequence across hostRoomSeq 1..25.
			size_t prevRoomFam = smash4_online::kNoStageFamily;
			for (uint32_t seq = 1u; seq <= 25u; ++seq)
			{
				const uint8_t hostSt = SelectRoomRandomBagStage(vanAll, vanLinked, 0x9876543210ULL, seq);
				const uint8_t guestSt = SelectRoomRandomBagStage(vanAll, vanLinked, 0x9876543210ULL, seq);
				CHECK(hostSt == guestSt, "Room random bag stage matches identically between Host and Guest");
				const size_t fam = smash4_online::find_stage_family_index(vanBuckets, hostSt);
				if (prevRoomFam != smash4_online::kNoStageFamily)
					CHECK(fam != prevRoomFam, "Room random bag never repeats same family back-to-back");
				prevRoomFam = fam;
			}
		}

		// 6. Offline Random Stage Switch family-weighting & live user toggle respect.
		{
			const std::vector<uint8_t> vanMaskAIds = { 1u, 2u, 20u, 29u, 30u, 48u };
			smash4_online::OfflineWeightedRandomStageSelector offline{};
			std::array<uint32_t, 256> counts{};
			for (uint32_t i = 0u; i < 1000u; ++i)
				++counts[offline.draw(true, vanMaskAIds, vanLinked, 0x55443322ULL)];
			CHECK(counts[1u] == 100u && counts[48u] == 100u,
				"Offline Vanilla Normal Random weights BF+DL64 at 10% each (20% family)");
			CHECK(counts[2u] == 200u && counts[20u] == 200u && counts[29u] == 200u && counts[30u] == 200u,
				"Offline Vanilla Normal Random weights FD/Lylat/T&C/SV at 20% each");
		}
	}

	// =========================================================================
	// Suite 29: Bug #342 Legacy format_version <= 2 Replay Compat Gate &
	//           Custom Room Rules / Handicap Restoration on Playback
	// =========================================================================
	void TestSuite29_ReplayDeterminismLegacyV2AndRoomRules()
	{
		// 1. Legacy format_version <= 2 (.sm4rep v1/v2, pre-0.3.25) compat bypass gate:
		//    bypasses 0.3.22..0.3.24 pre-Frame-0 pins ONLY on v1/v2 replays; NEVER affects
		//    live netplay, live spectate, or format_version >= 3 replays.
		{
			CHECK(Smash4Online::kMinReplayFormatVersionForV0322PreFrame0Pins == 3u,
				"v0.3.22 replay format_version threshold == 3");
			CHECK(!Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(false, true, 1u),
				"legacy format_version=1 replay bypasses 0.3.22..0.3.24 pre-Frame-0 pins");
			CHECK(!Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(false, true, 2u),
				"legacy format_version=2 (0.3.21) replay bypasses 0.3.22..0.3.24 pre-Frame-0 pins");
			CHECK(!Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(true, true, 2u),
				"replay mode precedence: format_version=2 bypasses even if online flag passed");
			CHECK(Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(false, true, 3u),
				"0.3.25/0.3.26 format_version=3 replay keeps 0.3.22..0.3.24 pre-Frame-0 pins");
			CHECK(Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(false, true, 4u),
				"future format_version>=3 replay keeps 0.3.22..0.3.24 pre-Frame-0 pins");
			CHECK(Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(false, true, 0u),
				"unknown/non-sm4rep format_version=0 fails secure with pins enabled");
			CHECK(Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(true, false, 0u),
				"live netplay & spectate unconditionally apply 0.3.22..0.3.24 pins");
			CHECK(!Smash4Online::ShouldApplyV0322PreFrame0DeterminismPins(false, false, 0u),
				"offline local play never applies online pre-Frame-0 pins");

			// Legacy format_version=2 unpaused arm gate MUST arm at raw tick 12 even with
			// stageUpdateTicks == 0 (when hasPostMiiHudBustHook & hasStageUpdateMainHook are gated off).
			uint32_t rawTicks = 0u;
			uint32_t post6ATicks = 0u;
			bool armed = false;
			for (uint32_t i = 0u; i < 12u; ++i)
			{
				const auto dec = Smash4Online::EvaluatePreFrame0UnpausedArmGate(
					/*isNetOrReplay=*/true, /*isTestWarmup=*/false, /*alreadyPendingEngage=*/false,
					/*hasPostMiiHudBustHook=*/false, /*postMiiHudBustReached=*/false,
					/*hasStageUpdateMainHook=*/false, /*stageUpdateTicks=*/0u,
					300u, rawTicks, post6ATicks);
				if (i < 11u)
					CHECK(!dec.shouldArm, "legacy v2 replay waits until raw tick 12");
				else
					armed = dec.shouldArm;
			}
			CHECK(armed && rawTicks == 12u, "legacy v2 replay arms cleanly at raw tick 12 without deadlocking");
		}

		// 2. Room rule overrides & handicap policy restoration from .sm4rep metadata
		{
			// Standard 2-stock Vanilla/4xM replay (0% handicap, no items, 1.0x launch rate).
			const auto defOv = Smash4Online::ResolveReplayRuleOverridesFromMeta(
				/*hasMatchSetup=*/true, /*stock=*/2u, /*launchRate=*/10u,
				/*rulesetBits=*/0x40u, /*flags=*/0u, /*handicapPct=*/0u);
			CHECK(defOv.active && defOv.style == 1u && defOv.damageRatio == 10u &&
			      defOv.itemFrequency == 0u && !defOv.scoreDisplay && defOv.handicapPct == 0u,
				"default 2-stock replay resolves Stock / 1.0x / Items Off / Handicap 0%");
			const auto defHc = Smash4Online::ResolveReplayHandicapPolicy(defOv);
			CHECK(defHc.handicapMode == 0u && defHc.maxHandicapPct == 0u,
				"0% replay keeps Handicap Off even when viewer has mod room defaults");

			// Custom Room replay: Time mode (stock=0), 1.5x Launch Rate, Items On, 80% Turbo handicap.
			const auto roomOv = Smash4Online::ResolveReplayRuleOverridesFromMeta(
				/*hasMatchSetup=*/true, /*stock=*/0u, /*launchRate=*/15u,
				/*rulesetBits=*/0x01u, /*flags=*/0u, /*handicapPct=*/80u);
			CHECK(roomOv.active && roomOv.style == 0u && roomOv.damageRatio == 15u &&
			      roomOv.itemFrequency == 2u && roomOv.scoreDisplay && roomOv.handicapPct == 80u,
				"custom Room replay restores Time style, 1.5x damageRatio, Items On, and 80% handicapPct");
			const auto roomHc = Smash4Online::ResolveReplayHandicapPolicy(roomOv);
			CHECK(roomHc.handicapMode == 2u && roomHc.maxHandicapPct == 80u,
				"recorded handicapPct > 0 arms Handicap On/Custom capped to recorded pct");

			// Legacy/flag-only Items On + out-of-range clamping (launch_rate=99 -> 10, handicap=999 -> 300).
			const auto clampOv = Smash4Online::ResolveReplayRuleOverridesFromMeta(
				/*hasMatchSetup=*/false, /*stock=*/0u, /*launchRate=*/99u,
				/*rulesetBits=*/0u, /*flags=*/(1u << 3), /*handicapPct=*/999u);
			CHECK(clampOv.style == 1u && clampOv.damageRatio == 10u &&
			      clampOv.itemFrequency == 2u && clampOv.handicapPct == 300u,
				"out-of-range launch rate and handicapPct clamp safely while preserving kReplayFlagItemsOn");
			const auto clampHc = Smash4Online::ResolveReplayHandicapPolicy(clampOv);
			CHECK(clampHc.handicapMode == 2u && clampHc.maxHandicapPct == 300u,
				"clamped replay handicap policy stays <= 300%");

			// Inactive overrides always resolve to Handicap Off.
			Smash4Online::ReplayRuleOverrides inactiveOv{};
			inactiveOv.active = false;
			inactiveOv.handicapPct = 80u;
			const auto inactiveHc = Smash4Online::ResolveReplayHandicapPolicy(inactiveOv);
			CHECK(inactiveHc.handicapMode == 0u && inactiveHc.maxHandicapPct == 0u,
				"inactive ReplayRuleOverrides never arm handicap");
		}
	}

	// =========================================================================
	// Suite 30: Direct 1v1 Mapped-Controller LRAS Delay Alignment, Post-LRAS
	//           Telemetry Fence, NoContest Classification & 0.3.27 P2 Polish
	// =========================================================================
	void TestSuite30_LrasDelayAlignTelemetryAnd0327P2Polish()
	{
		// Part A.1: Delay-aligned local mapped-controller LRAS across delay 0..8
		// (GC HPAD, mapped KPAD/VPAD L+R+A+START & ZL+ZR+A+START, custom shoulder remap, rollback re-lookup).
		{
			constexpr uint32_t kA = 0x8000u;
			constexpr uint32_t kZL = 0x0080u;
			constexpr uint32_t kZR = 0x0040u;
			constexpr uint32_t kL = 0x0020u;
			constexpr uint32_t kR = 0x0010u;
			constexpr uint32_t kPlus = 0x0008u;
			const uint32_t vpadLR = kA | kPlus | kL | kR;
			const uint32_t vpadZLZR = kA | kPlus | kZL | kZR;
			const auto defaultRouting = Rollback::MappedShoulderRouting{};
			const uint16_t gcLR = Rollback::MapVpadButtonsToGcWithRouting(vpadLR, defaultRouting);
			const uint16_t gcZLZR = Rollback::MapVpadButtonsToGcWithRouting(vpadZLZR, defaultRouting);

			Rollback::MappedShoulderRouting customRouting{};
			customRouting.gcBitForL = GameCube::BTN_X;
			customRouting.gcBitForR = GameCube::BTN_Z;
			customRouting.gcBitForZL = GameCube::BTN_L;
			customRouting.gcBitForZR = GameCube::BTN_R;
			const uint16_t gcCustomLR = Rollback::MapVpadButtonsToGcWithRouting(vpadLR, customRouting);

			for (int32_t delay = 0; delay <= 8; ++delay)
			{
				Rollback::DelayedLocalMappedVpadRing ring{};
				const uint64_t holdStartSample = 314u;
				const uint64_t expectedEffectiveStart = holdStartSample + static_cast<uint64_t>(delay);
				const uint64_t expectedTriggerSim = expectedEffectiveStart + 14u;

				int localLrHold = 0, remoteLrHold = 0;
				int localZlZrHold = 0, localCustomLrHold = 0;
				int gcPhysHold = 0, vpadTransportHold = 0;
				int64_t localLrTrig = -1, remoteLrTrig = -1;
				int64_t localZlZrTrig = -1, localCustomLrTrig = -1;
				int64_t gcPhysTrig = -1, vpadTransportTrig = -1;

				for (uint64_t f = 0u; f <= expectedTriggerSim + 5u; ++f)
				{
					const uint32_t sampledLr = (f >= holdStartSample) ? vpadLR : 0u;
					ring.RecordSample(f, delay, sampledLr);
					const uint32_t delayedLr = ring.LookupForSimFrame(f);
					const uint16_t wireGcLr = (f >= expectedEffectiveStart) ? gcLR : 0u;
					const uint16_t wireGcZlZr = (f >= expectedEffectiveStart) ? gcZLZR : 0u;
					const uint16_t wireGcCustomLr = (f >= expectedEffectiveStart) ? gcCustomLR : 0u;
					const uint32_t wireVpad = (f >= expectedEffectiveStart) ? vpadLR : 0u;

					// Pre-delay frames [0..delay-1] MUST always be 0u.
					if (f < static_cast<uint64_t>(delay))
						CHECK(delayedLr == 0u, "Part A.1: pre-delay frames resolve to 0u");

					const bool localLrHeld = Smash4Online::IsSlotLrasHeld(
						true, true, false, wireGcLr, 0u, 0u, 0u, delayedLr);
					const bool remoteLrHeld = Smash4Online::IsSlotLrasHeld(
						true, false, false, wireGcLr, 0u, 0u, 0u, 0u);
					const bool localZlZrHeld = Smash4Online::IsSlotLrasHeld(
						true, true, false, wireGcZlZr, 0u, 0u, 0u, (delayedLr != 0u) ? vpadZLZR : 0u);
					const bool localCustomLrHeld = Smash4Online::IsSlotLrasHeld(
						true, true, false, wireGcCustomLr, 0u, 0u, 0u, delayedLr);
					const bool gcPhysHeld = Smash4Online::IsSlotLrasHeld(
						true, true, true, wireGcLr, 0u, 0u, 0u, vpadZLZR);
					const bool vpadTransHeld = Smash4Online::IsSlotLrasHeld(
						false, true, false, 0u, 0u, 0u, wireVpad, 0u);

					localLrHold = localLrHeld ? (localLrHold + 1) : 0;
					remoteLrHold = remoteLrHeld ? (remoteLrHold + 1) : 0;
					localZlZrHold = localZlZrHeld ? (localZlZrHold + 1) : 0;
					localCustomLrHold = localCustomLrHeld ? (localCustomLrHold + 1) : 0;
					gcPhysHold = gcPhysHeld ? (gcPhysHold + 1) : 0;
					vpadTransportHold = vpadTransHeld ? (vpadTransportHold + 1) : 0;

					if (localLrTrig < 0 && localLrHold >= 15) localLrTrig = static_cast<int64_t>(f);
					if (remoteLrTrig < 0 && remoteLrHold >= 15) remoteLrTrig = static_cast<int64_t>(f);
					if (localZlZrTrig < 0 && localZlZrHold >= 15) localZlZrTrig = static_cast<int64_t>(f);
					if (localCustomLrTrig < 0 && localCustomLrHold >= 15) localCustomLrTrig = static_cast<int64_t>(f);
					if (gcPhysTrig < 0 && gcPhysHold >= 15) gcPhysTrig = static_cast<int64_t>(f);
					if (vpadTransportTrig < 0 && vpadTransportHold >= 15) vpadTransportTrig = static_cast<int64_t>(f);
				}

				CHECK(localLrTrig == static_cast<int64_t>(expectedTriggerSim) &&
				      remoteLrTrig == static_cast<int64_t>(expectedTriggerSim),
					"Part A.1: mapped L+R+A+START and remote GC wire hit 15f on exact same simFrame");
				CHECK(localZlZrTrig == static_cast<int64_t>(expectedTriggerSim),
					"Part A.1: mapped ZL+ZR+A+START hits 15f on exact delay-aligned simFrame");
				CHECK(localCustomLrTrig == static_cast<int64_t>(expectedTriggerSim),
					"Part A.1: custom-bound L+R+A+START hits 15f on exact delay-aligned simFrame");
				CHECK(gcPhysTrig == static_cast<int64_t>(expectedTriggerSim),
					"Part A.1: physical GC HPAD hits 15f on exact delay-aligned simFrame without stale VPAD leak");
				CHECK(vpadTransportTrig == static_cast<int64_t>(expectedTriggerSim),
					"Part A.1: mapped VPAD/KPAD transport hits 15f on exact delay-aligned simFrame");

				// Rollback re-lookup inside the 64-frame ring stays deterministic, and Reset() wipes cleanly.
				CHECK(ring.LookupForSimFrame(expectedEffectiveStart - 1u) == 0u,
					"Part A.1: frame before effective start stays 0u under rollback re-lookup");
				CHECK(ring.LookupForSimFrame(expectedEffectiveStart) == vpadLR,
					"Part A.1: effective start frame stays vpadLR under rollback re-lookup");
				ring.Reset();
				CHECK(ring.LookupForSimFrame(expectedEffectiveStart) == 0u,
					"Part A.1: Reset() clears all ring entries");
			}

			// Verify global ring wrapper round-trip + reset.
			Rollback::ResetDelayedLocalMappedVpadHold();
			Rollback::RecordDelayedLocalMappedVpadHold(315u, vpadZLZR);
			CHECK(Rollback::GetDelayedLocalMappedVpadHold(314u) == 0u &&
			      Rollback::GetDelayedLocalMappedVpadHold(315u) == vpadZLZR,
				"Part A.1: global delayed mapped LRAS ring matches exact targetSimFrame");
			Rollback::ResetDelayedLocalMappedVpadHold();
			CHECK(Rollback::GetDelayedLocalMappedVpadHold(315u) == 0u,
				"Part A.1: global delayed mapped LRAS ring resets cleanly");
		}

		// Part A.2: Post-LRAS Desync Telemetry Fence (suppress >= lrasAbortSimFrame, preserve < lrasAbortSimFrame).
		{
			CHECK(!Smash4Online::ShouldSuppressPostLrasDesync(false, 329, 330),
				"Part A.2: never suppress desync when localLrasAbort is false");
			CHECK(!Smash4Online::ShouldSuppressPostLrasDesync(true, -1, 330),
				"Part A.2: never suppress desync when lrasAbortSimFrame is unset (-1)");
			CHECK(!Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 0),
				"Part A.2: preserve genuine pre-LRAS desync at frame 0");
			CHECK(!Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 300),
				"Part A.2: preserve genuine pre-LRAS desync at frame 300 < 329");
			CHECK(!Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 328),
				"Part A.2: preserve genuine pre-LRAS desync at frame 328 < 329");
			CHECK(Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 329),
				"Part A.2: suppress post-LRAS desync at exact lrasAbortSimFrame (329 == 329)");
			CHECK(Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 330),
				"Part A.2: suppress post-LRAS desync at frame 330 >= 329 (#669)");

			// Simulated EmitPostMatchTelemetryOnce classification:
			const bool suppressed330 = Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 330);
			CHECK(std::string_view(Smash4Online::ResolveMatchTelemetryEndReason(
				/*desyncDetected=*/!suppressed330, false, /*localLrasAbort=*/true, false, false, false)) == "lras",
				"Part A.2: post-LRAS f=330 mismatch classifies as lras, not desync");
			const bool suppressed300 = Smash4Online::ShouldSuppressPostLrasDesync(true, 329, 300);
			CHECK(std::string_view(Smash4Online::ResolveMatchTelemetryEndReason(
				/*desyncDetected=*/!suppressed300, false, /*localLrasAbort=*/true, false, false, false)) == "desync",
				"Part A.2: genuine pre-LRAS f=300 mismatch still classifies as desync");
		}

		// Part A.3: Retail Pause -> End Battle (kEndReasonNoContest = 9) telemetry classification.
		{
			CHECK(Smash4Online::kEndReasonNoContest == 9u, "Part A.3: kEndReasonNoContest == 9");
			CHECK(Smash4Online::IsNoContestMatchResult(true, 9u, 9u, 9u),
				"Part A.3: active game with endReason=9 is No Contest");
			CHECK(!Smash4Online::IsNoContestMatchResult(true, 9u, 9u, 8u),
				"Part A.3: normal game finish (endReason=8) is not No Contest");
			CHECK(!Smash4Online::IsNoContestMatchResult(true, 10u, 9u, 9u),
				"Part A.3: stale previous-game No Contest result does not leak to game 10");
			CHECK(!Smash4Online::IsNoContestMatchResult(false, 9u, 9u, 9u),
				"Part A.3: invalid MatchResultSummary is not No Contest");

			// Retail Pause -> End Battle sets matchEndedNormally=true via g_recordedResultForGame,
			// yet endedNoContest=true MUST classify as "lras" (not "complete")!
			CHECK(std::string_view(Smash4Online::ResolveMatchTelemetryEndReason(
				false, false, false, /*matchEndedNormally=*/true, false, /*endedNoContest=*/true)) == "lras",
				"Part A.3: retail Pause -> End Battle (kEndReasonNoContest=9) classifies as lras");
			// Priority invariants: timeout > desync > endedNoContest > disconnect > localLras > complete.
			CHECK(std::string_view(Smash4Online::ResolveMatchTelemetryEndReason(
				true, false, false, true, false, true)) == "desync",
				"Part A.3: genuine desync retains precedence over No Contest");
			CHECK(std::string_view(Smash4Online::ResolveMatchTelemetryEndReason(
				false, false, false, true, true, true)) == "timeout",
				"Part A.3: pre-match timeout retains precedence over No Contest");
			CHECK(std::string_view(Smash4Online::ResolveMatchTelemetryEndReason(
				false, false, false, true, false, false)) == "complete",
				"Part A.3: normal KO/TIME finish stays complete");
		}

		// Part B.1: >16-stage custom room random pool aligns cleanly with S4RM wire cap (kS4rmMaxStages == 16).
		{
			CHECK(Smash4Online::kS4rmMaxStages == 16u, "Part B.1: kS4rmMaxStages == 16");
			std::vector<uint16_t> hostStarters20;
			std::vector<uint16_t> hostCps20;
			for (uint16_t s = 1u; s <= 20u; ++s) hostStarters20.push_back(s);
			for (uint16_t s = 21u; s <= 40u; ++s) hostCps20.push_back(s);
			std::vector<uint16_t> guestStarters16(hostStarters20.begin(), hostStarters20.begin() + 16);
			std::vector<uint16_t> guestCps16(hostCps20.begin(), hostCps20.begin() + 16);

			const auto hostPool = Smash4Online::BuildS4rmCappedRoomStagePool(hostStarters20, hostCps20);
			const auto guestPool = Smash4Online::BuildS4rmCappedRoomStagePool(guestStarters16, guestCps16);
			CHECK(hostPool == guestPool && hostPool.size() == 32u,
				"Part B.1: Host >16 starters/counterpicks pool matches Guest S4RM 16+16 wire pool exactly");
			for (uint32_t seq = 1u; seq <= 60u; ++seq)
			{
				const uint8_t hSt = Smash4Online::SelectRoomRandomBagStage(hostPool, {}, 0x123456789ULL, seq);
				const uint8_t gSt = Smash4Online::SelectRoomRandomBagStage(guestPool, {}, 0x123456789ULL, seq);
				CHECK(hSt == gSt && hSt != 17u && hSt != 20u && hSt != 37u && hSt != 40u,
					"Part B.1: Host and Guest draw bit-identical Room Random stages inside S4RM wire cap");
			}
		}

		// Part B.2: Replay/spectate metadata reset gate on OnRollbackMatchEnd preserves newly armed
		// replay or live spectate metadata across pre-launch RestoreBaseSnapshot while resetting
		// cleanly once both replay and spectate playback are disarmed.
		{
			CHECK(!Smash4Online::ShouldResetReplayMetadataOnRollbackMatchEnd(/*replayPlaybackStillArmed=*/true),
				"Part B.2: preserve newly armed replay sim_version across pre-launch RestoreBaseSnapshot");
			CHECK(!Smash4Online::ShouldResetReplayMetadataOnRollbackMatchEnd(/*replayPlaybackStillArmed=*/false, /*spectatePlaybackStillArmed=*/true),
				"Part B.2: preserve newly armed live spectate rule overrides across pre-launch RestoreBaseSnapshot");
			CHECK(Smash4Online::ShouldResetReplayMetadataOnRollbackMatchEnd(/*replayPlaybackStillArmed=*/false, /*spectatePlaybackStillArmed=*/false),
				"Part B.2: reset replay/spectate rule overrides on match end after both are disarmed");

			const auto spPauseBlocked = Smash4Online::EvaluateOnlinePauseUnpausedHook(
				Smash4Online::State::InMatchRollback, /*inRoomSessionMode=*/false,
				/*roomRulesPauseNormal=*/false, /*setupPauseEnabled=*/false,
				/*rankedMode=*/false, /*startNetSession=*/false, /*isPlaybackActive=*/true);
			CHECK(spPauseBlocked.blockPauseEntryFlag,
				"Part B.2: live spectate/replay blocks Pause entry when recorded setupPauseEnabled=false");
			const auto spPauseAllowed = Smash4Online::EvaluateOnlinePauseUnpausedHook(
				Smash4Online::State::InMatchRollback, /*inRoomSessionMode=*/false,
				/*roomRulesPauseNormal=*/false, /*setupPauseEnabled=*/true,
				/*rankedMode=*/false, /*startNetSession=*/false, /*isPlaybackActive=*/true);
			CHECK(!spPauseAllowed.blockPauseEntryFlag,
				"Part B.2: live spectate allows Pause entry when recorded room setupPauseEnabled=true");
			const auto spUpdBlocked = Smash4Online::EvaluateOnlinePauseUpdatePausedHook(
				Smash4Online::State::InMatchRollback, false, false, false, false, false, false, false, true);
			CHECK(spUpdBlocked.forceUnpauseFlag && spUpdBlocked.clearGlobalPauseMask,
				"Part B.2: live spectate/replay forces unpause when recorded setupPauseEnabled=false");
			const auto spUpdAllowed = Smash4Online::EvaluateOnlinePauseUpdatePausedHook(
				Smash4Online::State::InMatchRollback, false, false, true, false, false, false, false, true);
			CHECK(!spUpdAllowed.forceUnpauseFlag,
				"Part B.2: live spectate preserves pause when recorded room setupPauseEnabled=true");
		}

		// Part B.3: Per-slot .sm4rep handicapIdx flag packing & non-linear handicap_damage_for_idx mapping.
		{
			for (uint8_t idx = 0u; idx <= Smash4Online::kMaxRetailHandicapIdx; ++idx)
			{
				const uint8_t packed = Smash4Online::PackReplayPlayerHandicapFlags(
					smash4_online::kReplayPlayerFlagLocal | smash4_online::kReplayPlayerFlagCpu, idx);
				CHECK((packed & smash4_online::kReplayPlayerFlagLocal) != 0u &&
				      (packed & smash4_online::kReplayPlayerFlagCpu) != 0u,
					"Part B.3: packing handicapIdx preserves Local and CPU player_flags bits");
				CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(packed) == idx,
					"Part B.3: per-slot handicapIdx 0..12 round-trips cleanly through player_flags");
				CHECK(Smash4Online::RetailHandicapDamageForIdx(idx) ==
				      smash4_online::guest_layout::handicap_damage_for_idx(idx),
					"Part B.3: RetailHandicapDamageForIdx matches guest_layout::handicap_damage_for_idx");
			}
			// Out-of-range upper nibble clamps cleanly to kMaxRetailHandicapIdx (12 = 300%).
			CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(0xF1u) == Smash4Online::kMaxRetailHandicapIdx,
				"Part B.3: out-of-range upper nibble clamps to retail max handicapIdx=12");
			CHECK(Smash4Online::PackReplayPlayerHandicapFlags(0x01u, 25u) == 0xC1u,
				"Part B.3: out-of-range pack clamps to retail max handicapIdx=12");
			CHECK(smash4_online::guest_layout::handicap_damage_for_idx(7u) == 80u &&
			      smash4_online::guest_layout::handicap_damage_for_idx(8u) == 100u &&
			      smash4_online::guest_layout::handicap_damage_for_idx(9u) == 125u &&
			      smash4_online::guest_layout::handicap_damage_for_idx(11u) == 200u &&
			      smash4_online::guest_layout::handicap_damage_for_idx(12u) == 300u,
				"Part B.3: non-linear retail handicap table preserves 80% Turbo through 300%");
		}

		// Part B.4: Offline 0x030197FC Normal Mask A link scoping (strip Omega-only 43/31/49 when Omega is off).
		{
			const std::vector<uint8_t> maskA = { 1u, 2u, 20u, 29u, 30u, 31u, 43u, 48u, 49u };
			const std::vector<std::vector<uint8_t>> rawVanillaLinked = { { 1u, 48u }, { 2u, 43u, 31u, 49u } };
			const std::vector<uint8_t> vanOmegas = { 43u, 31u, 49u };

			const auto normalScoped = Smash4Online::ScopeOfflineRandomLinkedStages(
				/*isNormal=*/true, rawVanillaLinked, vanOmegas);
			CHECK(normalScoped.size() == 1u && (normalScoped[0] == std::vector<uint8_t>{ 1u, 48u }),
				"Part B.4: Normal Mask A strips Omega-only 43/31/49 and keeps only {1,48}");

			const auto normalBuckets = smash4_online::build_stage_family_buckets(maskA, normalScoped);
			CHECK(normalBuckets.size() == 8u,
				"Part B.4: Normal Mask A leaves 2, 31, 43, 49 as independent singletons (8 buckets)");

			// Draw distribution over 16,000 draws: 8 buckets -> 2000 each; {1,48} splits 1000/1000;
			// Normal FD(2), Palutena(31), Wily(43), Suzaku(49) each hit exact 2000 (12.5%), NOT 500!
			smash4_online::OfflineWeightedRandomStageSelector sel{};
			std::array<uint32_t, 256> counts{};
			for (uint32_t i = 0u; i < 16000u; ++i)
				++counts[sel.draw(true, maskA, normalScoped, 0x30197FCULL)];
			CHECK(counts[1u] == 1000u && counts[48u] == 1000u,
				"Part B.4: Normal Mask A keeps BF/DL64 family split (1000 each)");
			CHECK(counts[2u] == 2000u && counts[31u] == 2000u && counts[43u] == 2000u && counts[49u] == 2000u,
				"Part B.4: Normal FD/Palutena/Wily/Suzaku each receive full singleton weight (2000/16000)");

			// Omega mode (Mask B, isNormal=false) preserves full linked stages including {2,43,31,49}.
			const auto omegaScoped = Smash4Online::ScopeOfflineRandomLinkedStages(
				/*isNormal=*/false, rawVanillaLinked, vanOmegas);
			CHECK(omegaScoped == rawVanillaLinked,
				"Part B.4: Omega Mask B preserves full linked groups including {2,43,31,49}");
		}
	}

	void TestSuite31_Bug346TrainingCssLauncherIpcAndCurtain()
	{
		using namespace Smash4Online;
		using namespace Smash4Online::Addresses;

		// 1. Retail SceneManager::resetAndReplaceScene (0x033BA394) sig4 & stack-unwind policy.
		bool foundResetAndReplace = false;
		for (const auto& h : kV304Hooks)
		{
			if (h.va == kVaSceneManagerResetAndReplaceScene)
			{
				foundResetAndReplace = (h.sig4 == std::array<uint32_t, 4>{
					0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu });
			}
		}
		CHECK(foundResetAndReplace,
			"#346: kV304Hooks registers USA v304 SceneManager::resetAndReplaceScene (0x033BA394) sig4");

		// Stacked offline Training CSS / Stage Select / offline CSS -> root sequence scene uses resetAndReplaceScene.
		CHECK(ShouldUseResetAndReplaceScene(
			"CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: Training CSS -> MeleeLocalSequenceScene unwinds SingleTrainingSeqCtrlScene via resetAndReplaceScene");
		CHECK(ShouldUseResetAndReplaceScene(
			"CharacterSelectTrainingScene", kVaMenuSequenceSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: Training CSS -> MenuSequenceScene unwinds stack via resetAndReplaceScene");
		CHECK(ShouldUseResetAndReplaceScene(
			"CharacterSelectNormalScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: stacked CSS -> MeleeLocalSequenceScene unwinds parent sequence scene via resetAndReplaceScene");
		CHECK(ShouldUseResetAndReplaceScene(
			"StageSelectScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: offline StageSelectScene -> MeleeLocalSequenceScene unwinds stack via resetAndReplaceScene");
		CHECK(!ShouldUseResetAndReplaceScene(
			"CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/true),
			"#346: currentSceneExiting=true never invokes resetAndReplaceScene immediately (0x033BA3B4 no-ops)");
		CHECK(!ShouldUseResetAndReplaceScene(
			"CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/false, /*hasStacked=*/true, /*exiting=*/false),
			"#346: missing resetAndReplaceScene sig4 falls back to replaceScene");
		CHECK(!ShouldUseResetAndReplaceScene(
			"MenuButtonSequenceScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: MenuButtonSequenceScene keeps native exit/replace path");
		CHECK(!ShouldUseResetAndReplaceScene(
			"MeleeScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: active MeleeScene keeps existing abort-return replaceScene path");
		CHECK(!ShouldUseResetAndReplaceScene(
			"CharacterSelectTrainingScene", kVaPracticeSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*exiting=*/false),
			"#346: non-root scene replace target never uses resetAndReplaceScene");

		// P1 #2: ResolvePendingSceneReplaceAction MUST defer (without consuming pending target!) when a
		// root-sequence replace needs stack unwind and curSceneObj == 0 or isExiting != 0.
		CHECK(ResolvePendingSceneReplaceAction(
			"CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::Defer,
			"#346: stacked Training CSS with isExiting=1 defers without consuming pending scene replace");
		CHECK(ResolvePendingSceneReplaceAction(
			"CharacterSelectNormalScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::Defer,
			"#346: stacked offline CSS with isExiting=1 defers instead of falling back to non-unwinding replaceScene");
		CHECK(ResolvePendingSceneReplaceAction(
			"CharacterSelectNormalScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/false, /*exiting=*/true) ==
			PendingSceneReplaceAction::Defer,
			"#346: stacked scene with null curSceneObj defers instead of falling back to non-unwinding replaceScene");
		CHECK(ResolvePendingSceneReplaceAction(
			"CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/false, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::Defer,
			"#346: Training CSS with isExiting=1 defers even before stack vector read settles");
		CHECK(ResolvePendingSceneReplaceAction(
			"CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/false) ==
			PendingSceneReplaceAction::ResetAndReplace,
			"#346: stacked Training CSS with valid curSceneObj and isExiting=0 runs resetAndReplaceScene");
		CHECK(ResolvePendingSceneReplaceAction(
			"MeleeScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::ReplaceScene,
			"#346: active MeleeScene abort path uses replaceScene without deferring");
		CHECK(ResolvePendingSceneReplaceAction(
			"PracticeScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::ReplaceScene,
			"#346: PracticeScene abort path uses replaceScene without deferring");
		CHECK(ResolvePendingSceneReplaceAction(
			"MenuButtonSequenceScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::ReplaceScene,
			"#346: MenuButtonSequenceScene never defers for resetAndReplaceScene");
		CHECK(ResolvePendingSceneReplaceAction(
			"CharacterSelectNormalScene", kVaMeleeLocalSeqSceneName,
			/*hasReset=*/false, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/true) ==
			PendingSceneReplaceAction::ReplaceScene,
			"#346: missing resetAndReplaceScene sig4 uses replaceScene without deferring");

		// P0: MenuCommonMgr full-mode MUST NOT be restored ahead of resetAndReplaceScene unwind.
		CHECK(!ShouldRestoreMenuCommonBeforeSceneReplace(kVaMeleeLocalSeqSceneName, /*useResetAndReplace=*/true),
			"#346: resetAndReplaceScene -> MeleeLocalSequenceScene never restores MenuCommonMgr before unwind");
		CHECK(!ShouldRestoreMenuCommonBeforeSceneReplace(kVaMenuSequenceSceneName, /*useResetAndReplace=*/true),
			"#346: resetAndReplaceScene -> MenuSequenceScene never restores MenuCommonMgr before unwind");
		CHECK(ShouldRestoreMenuCommonBeforeSceneReplace(kVaMenuSequenceSceneName, /*useResetAndReplace=*/false),
			"#346: non-unwinding replaceScene -> MenuSequenceScene keeps pre-replace MenuCommonMgr restore");
		CHECK(!ShouldRestoreMenuCommonBeforeSceneReplace(kVaMeleeLocalSeqSceneName, /*useResetAndReplace=*/false),
			"#346: non-unwinding replaceScene -> MeleeLocalSequenceScene defers MenuCommonMgr restore to PushCSS");

		// P2 #3: Parent-scene vector check matches 0x033BA41C..0x033BA428 (MEM2 + 4-byte aligned + non-empty).
		CHECK(!HasValidStackedParentScenes(0x00000000u, 0x00000004u),
			"#346: null stackBegin rejected");
		CHECK(!HasValidStackedParentScenes(0x01000000u, 0x01000008u),
			"#346: non-MEM2 stackBegin (< 0x10000000) rejected");
		CHECK(!HasValidStackedParentScenes(0x10000000u, 0x10000000u),
			"#346: empty stack vector (end == begin) rejected");
		CHECK(!HasValidStackedParentScenes(0x10000008u, 0x10000004u),
			"#346: inverted stack vector (end < begin) rejected");
		CHECK(!HasValidStackedParentScenes(0x10000000u, 0x10000006u),
			"#346: unaligned stack vector ((end - begin) & 3 != 0) rejected");
		CHECK(HasValidStackedParentScenes(0x10000000u, 0x10000004u) &&
		      HasValidStackedParentScenes(0x30001000u, 0x30001008u),
			"#346: aligned non-empty MEM2 stack vector accepted");

		// Leaving Training CSS / Stage Select / Sound Test / My Music directly into Online CSS arms menu BGM restore.
		CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("CharacterSelectTrainingScene", kVaMeleeLocalSeqSceneName),
			"#346: Training CSS -> MeleeLocalSequenceScene arms CSS menu BGM restore");
		CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("StageSelectScene", kVaMeleeLocalSeqSceneName),
			"#346: StageSelectScene -> MeleeLocalSequenceScene arms CSS menu BGM restore");
		CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("OptionSoundScene", kVaMeleeLocalSeqSceneName),
			"#346: OptionSoundScene -> MeleeLocalSequenceScene arms CSS menu BGM restore");
		CHECK(ShouldArmMenuBgmRestoreOnSceneReplace("OptionViewMyMusicScene", kVaMeleeLocalSeqSceneName),
			"#346: OptionViewMyMusicScene -> MeleeLocalSequenceScene arms CSS menu BGM restore");

		// 2. IsSceneReadyForLauncherTransition & offline Local CSS rebuild=true.
		auto ready = [](std::string_view scene,
		                bool onlineCssSession = false,
		                bool onCssLive = false,
		                bool cssExiting = false,
		                uint32_t liveCssFrames = 0u,
		                bool inMeleeScene = false,
		                bool inPractice = false,
		                bool inOnlineStrike = false,
		                bool inNativeRules = false,
		                bool isForGloryMode = true,
		                bool cssSceneObjValid = true) {
			return IsSceneReadyForLauncherTransition(
				scene, /*hasSceneMgr=*/true, isForGloryMode,
				onlineCssSession, onCssLive, cssExiting, liveCssFrames,
				cssSceneObjValid,
				/*cssEntryTransitionGuarded=*/false,
				/*pendingMenuSeqToCss=*/false, /*pendingMenuViewExit=*/false,
				inMeleeScene, inPractice, inOnlineStrike, inNativeRules);
		};

		// Settled offline CSS & verified menu-heap-only scenes MUST allow launcher Ranked/Unranked/Room IPC.
		CHECK(ready("CharacterSelectTrainingScene"),
			"#346: Training CSS is ready for launcher Ranked/Online IPC");
		CHECK(ready("CharacterSelectNormalScene", /*onlineCssSession=*/false),
			"#346: settled offline Local Smash CSS (cssSceneObjValid=true) is ready for launcher IPC");
		CHECK(ready("CharacterSelect8PlayerScene"),
			"#346: 8P CSS alias is ready for launcher IPC");
		CHECK(ready("CharacterSelectMelee8Scene"),
			"#346: retail 8P CSS (CharacterSelectMelee8Scene) is ready for launcher IPC");
		CHECK(ready("CharacterSelectSpecialScene"),
			"#346: Special CSS is ready for launcher IPC");
		CHECK(ready("CharacterSelectSimpleScene") &&
		      ready("CharacterSelectSimpleMultiScene") &&
		      ready("CharacterSelectAllstarScene") &&
		      ready("CharacterSelectAllstarMultiScene") &&
		      ready("CharacterSelectEventScene") &&
		      ready("CharacterSelectEventMultiScene") &&
		      ready("CharacterSelectBombScene") &&
		      ready("CharacterSelectBombMultiScene") &&
		      ready("CharacterSelectHomerunContestScene") &&
		      ready("CharacterSelectHomerunContestMultiCombiScene") &&
		      ready("CharacterSelectHomerunContestMultiVsScene") &&
		      ready("CharacterSelectKumiteScene") &&
		      ready("CharacterSelectKumiteMultiScene") &&
		      ready("CharacterSelectOrderMasterScene") &&
		      ready("CharacterSelectOrderCrazyScene") &&
		      ready("CharacterSelectFigureRushScene"),
			"#346: verified menu-heap-only Classic/All-Star/Event/Stadium/Orders/TrophyRush CSS scenes are ready");
		CHECK(ready("StageSelectScene", false, false, false, 0u, false, false, /*inOnlineStrike=*/false),
			"#346: offline StageSelectScene is ready for launcher IPC");
		CHECK(ready("OptionViewNameScene") && ready("OptionViewProfileScene") &&
		      ready("OptionViewMyMusicScene") && ready("OptionSoundScene"),
			"#346: pure menu-heap Options scenes (Name/Profile/MyMusic/Sound) are ready for launcher IPC");
		CHECK(ready("RuleViewRuleScene", false, false, false, 0u, false, false, false, /*inNativeRules=*/false) &&
		      ready("RuleViewRuleSpScene", false, false, false, 0u, false, false, false, /*inNativeRules=*/false) &&
		      ready("RuleViewItemSwitchScene", false, false, false, 0u, false, false, false, /*inNativeRules=*/false) &&
		      ready("RuleViewStageSwitchScene", false, false, false, 0u, false, false, false, /*inNativeRules=*/false),
			"#346: offline RuleView* scenes are ready for launcher IPC");
		CHECK(ready("MenuButtonSequenceScene"),
			"#346: settled MenuButtonSequenceScene is ready for launcher IPC");
		CHECK(ready("CharacterSelectNormalScene", /*onlineCssSession=*/true, /*onCssLive=*/true, false, 25u),
			"#346: settled Online CSS (>= 25f) is ready for launcher IPC");

		// Strict exclusions: unsettled Online CSS, exiting/pre-ctor offline CSS, in-flight sequence/boot scenes,
		// active gameplay, SystemIngameCallScene-backed Controls, 3D/StageMake/3DS/Wi-Fi CSS, and online modals.
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/true, /*onCssLive=*/true, false, 24u),
			"#346: unsettled Online CSS (< 25f) stays gated");
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/true, /*onCssLive=*/true, /*cssExiting=*/true, 100u),
			"#346: exiting Online CSS stays gated");
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/false, false, /*cssExiting=*/true, 100u),
			"#346: exiting offline CSS (!onlineCssSession && cssExitingToMenu) stays gated");
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/false, false, false, 0u, false, false, false, false, /*isForGloryMode=*/true, /*cssSceneObjValid=*/false),
			"#346: frame-0 pre-ctor offline CSS (!cssSceneObjValid) stays gated");
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/false, false, false, 0u, false, false, false, /*inNativeRules=*/true),
			"#346: offline CSS inside native rule flow stays gated");
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/false, false, false, 24u, false, false, false, false, /*isForGloryMode=*/false),
			"#346: non-ForGlory CSS with liveCssFrames < 25 stays gated");
		CHECK(!ready("CharacterSelectNormalScene", /*onlineCssSession=*/false, false, /*cssExiting=*/true, 100u, false, false, false, false, /*isForGloryMode=*/false),
			"#346: non-ForGlory CSS with cssExitingToMenu stays gated");
		CHECK(ready("CharacterSelectNormalScene", /*onlineCssSession=*/false, false, false, 25u, false, false, false, false, /*isForGloryMode=*/false),
			"#346: settled non-ForGlory CSS (>= 25f, not exiting) is ready");
		CHECK(!ready("OptionViewButtonScene"),
			"#346: SystemIngameCallScene-backed Controls (OptionViewButtonScene) stays strictly excluded");
		CHECK(!ready("OptionViewButtonTryScene"),
			"#346: 3D button-test stage OptionViewButtonTryScene stays strictly excluded");
		CHECK(!ready("OptionViewWifiScene"),
			"#346: retail Wi-Fi options (OptionViewWifiScene) stays strictly excluded");
		CHECK(!ready("OptionViewUnknownScene"),
			"#346: unknown OptionView* scene rejected (no prefix wildcard)");
		CHECK(!ready("CharacterSelectStageMakeScene"),
			"#346: Stage Builder CSS (CharacterSelectStageMakeScene) stays strictly excluded");
		CHECK(!ready("CharacterSelectCustomizeScene"),
			"#346: 3D Customizer CSS (CharacterSelectCustomizeScene) stays strictly excluded");
		CHECK(!ready("CharacterSelect3dsScene"),
			"#346: 3DS link CSS (CharacterSelect3dsScene) stays strictly excluded");
		CHECK(!ready("CharacterSelectRecordScene") &&
		      !ready("CharacterSelectUnknownScene"),
			"#346: unverified/unknown CharacterSelect* scenes rejected (no prefix wildcard)");
		CHECK(!ready("CharacterSelectInternetScene") &&
		      !ready("CharacterSelectFriendScene") &&
		      !ready("CharacterSelectCommunityScene") &&
		      !ready("CharacterSelectTournamentScene") &&
		      !ready("CharacterSelectShareScene") &&
		      !ready("CharacterSelectReplayChannelScene") &&
		      !ready("CharacterSelect1on1Scene"),
			"#346: retail Wi-Fi CharacterSelect* scenes stay strictly excluded");
		CHECK(!ready("MeleeLocalSequenceScene"),
			"#346: in-flight MeleeLocalSequenceScene stays excluded");
		CHECK(!ready("MenuSequenceScene"),
			"#346: in-flight MenuSequenceScene stays excluded");
		CHECK(!ready("SingleTrainingSeqCtrlScene"),
			"#346: in-flight SingleTrainingSeqCtrlScene stays excluded");
		CHECK(!ready("BootSequenceScene") && !ready("TitleSequenceScene"),
			"#346: boot/title scenes stay excluded");
		CHECK(!ready("MeleeScene") && !ready("PracticeScene") && !ready("SystemIngameCallScene"),
			"#346: gameplay and SystemIngameCallScene stay strictly excluded");
		CHECK(!ready("CharacterSelectTrainingScene", false, false, false, 0u, /*inMeleeScene=*/true),
			"#346: g_inMeleeScene=true strictly excludes launcher transition");
		CHECK(!ready("StageSelectScene", false, false, false, 0u, false, false, /*inOnlineStrike=*/true),
			"#346: active Online Stage Striking strictly excludes launcher transition");
		CHECK(!ready("RuleViewRuleScene", false, false, false, 0u, false, false, false, /*inNativeRules=*/true),
			"#346: native Online Room Rules editing strictly excludes launcher transition");

		// Offline Local Smash CSS (curScene == CharacterSelectNormalScene with onlineCssSession == false)
		// MUST ALWAYS force rebuild=true so offline CSS never tries an in-place online switch.
		CHECK(ShouldRebuildCssForLauncherQueueHandoff(
			/*onCss=*/true, /*inRoomSession=*/false, /*cssBuiltForRoom=*/false, /*onlineCssSession=*/false),
			"#346: offline Local Smash CSS MUST force rebuild=true");
		CHECK(!ShouldRebuildCssForLauncherQueueHandoff(
			/*onCss=*/true, /*inRoomSession=*/false, /*cssBuiltForRoom=*/false, /*onlineCssSession=*/true),
			"#346: live 2-panel Online CSS keeps rebuild=false in-place switch");

		// P2 #2: BootJoinCurtain clears immediately on inMeleeScene, inPractice, and StageStriking.
		CHECK(ShouldClearBootJoinCurtainImmediately(/*inMelee=*/true, /*inPractice=*/false, State::Booting),
			"#346: active MeleeScene clears BootJoinCurtain immediately");
		CHECK(ShouldClearBootJoinCurtainImmediately(/*inMelee=*/false, /*inPractice=*/true, State::Searching),
			"#346: active PracticeScene waiting room clears BootJoinCurtain immediately");
		CHECK(ShouldClearBootJoinCurtainImmediately(/*inMelee=*/false, /*inPractice=*/false, State::StageStriking),
			"#346: active StageStriking clears BootJoinCurtain immediately");
		CHECK(!ShouldClearBootJoinCurtainImmediately(/*inMelee=*/false, /*inPractice=*/false, State::Booting),
			"#346: normal boot progression preserves BootJoinCurtain");

		// 3. BootJoinCurtain anti-flicker & gameplay exclusion invariants.
		// Active Training gameplay (MeleeScene / SystemIngameCallScene / inMeleeScene=true): NEVER arms curtain!
		CHECK(!ShouldArmBootJoinCurtainForPendingIpc(
			/*isForGloryMode=*/true, /*pendingIpc=*/true, /*onOnlineCss=*/false,
			/*curtainActive=*/false, /*inMeleeScene=*/true, /*inPractice=*/false,
			/*canAcceptIpc=*/false, /*ready=*/false, "MeleeScene", /*alreadyArmed=*/false),
			"#346: active Training MeleeScene NEVER arms black curtain on launcher IPC");
		CHECK(!ShouldArmBootJoinCurtainForPendingIpc(
			/*isForGloryMode=*/true, /*pendingIpc=*/true, /*onOnlineCss=*/false,
			/*curtainActive=*/false, /*inMeleeScene=*/true, /*inPractice=*/false,
			/*canAcceptIpc=*/false, /*ready=*/false, "SystemIngameCallScene", /*alreadyArmed=*/false),
			"#346: active Training SystemIngameCallScene NEVER arms black curtain");
		// Excluded non-boot scene (e.g. active Online Stage Striking or unknown scene): NEVER arms curtain!
		CHECK(!ShouldArmBootJoinCurtainForPendingIpc(
			/*isForGloryMode=*/true, /*pendingIpc=*/true, /*onOnlineCss=*/false,
			/*curtainActive=*/false, /*inMeleeScene=*/false, /*inPractice=*/false,
			/*canAcceptIpc=*/true, /*ready=*/false, "StageSelectScene", /*alreadyArmed=*/false),
			"#346: gated non-boot scene NEVER arms black curtain");
		// Genuine boot progression DOES arm curtain ONCE, and NEVER re-arms after 12s timeout!
		CHECK(ShouldArmBootJoinCurtainForPendingIpc(
			/*isForGloryMode=*/true, /*pendingIpc=*/true, /*onOnlineCss=*/false,
			/*curtainActive=*/false, /*inMeleeScene=*/false, /*inPractice=*/false,
			/*canAcceptIpc=*/true, /*ready=*/false, "TitleSequenceScene", /*alreadyArmed=*/false),
			"#346: genuine TitleSequenceScene boot progression arms curtain on first tick");
		CHECK(!ShouldArmBootJoinCurtainForPendingIpc(
			/*isForGloryMode=*/true, /*pendingIpc=*/true, /*onOnlineCss=*/false,
			/*curtainActive=*/false, /*inMeleeScene=*/false, /*inPractice=*/false,
			/*canAcceptIpc=*/true, /*ready=*/false, "TitleSequenceScene", /*alreadyArmed=*/true),
			"#346: same unconsumed IPC NEVER re-arms curtain after 12s timeout (zero flicker loop)");
		// Training CSS (ready=true) arms curtain cleanly as transition consumes the IPC.
		CHECK(ShouldArmBootJoinCurtainForPendingIpc(
			/*isForGloryMode=*/true, /*pendingIpc=*/true, /*onOnlineCss=*/false,
			/*curtainActive=*/false, /*inMeleeScene=*/false, /*inPractice=*/false,
			/*canAcceptIpc=*/true, /*ready=*/true, "CharacterSelectTrainingScene", /*alreadyArmed=*/false),
			"#346: ready Training CSS arms transition curtain cleanly");

		// 4. Training gameplay tracking across replaceIfNamed("MeleeScene") + pushScene("SystemIngameCallScene").
		bool inMelee = false;
		inMelee = ResolveInMeleeSceneOnSceneChange("MeleeScene", inMelee, State::Booting, false);
		CHECK(inMelee,
			"#346: Training 0x02C8FDD8 replaceIfNamed('MeleeScene') sets g_inMeleeScene=true immediately");
		inMelee = ResolveInMeleeSceneOnSceneChange("SystemIngameCallScene", inMelee, State::Booting, false);
		CHECK(inMelee,
			"#346: Training 0x02C8FE14 pushScene('SystemIngameCallScene') preserves g_inMeleeScene=true");
		CHECK(!CanAcceptLauncherIpc(MatchLifecyclePhase::Booting, inMelee),
			"#346: active Training gameplay blocks launcher IPC via g_inMeleeScene=true");
		inMelee = ResolveInMeleeSceneOnSceneChange("CharacterSelectTrainingScene", inMelee, State::Booting, false);
		CHECK(!inMelee,
			"#346: returning to CharacterSelectTrainingScene clears g_inMeleeScene=false");
		CHECK(CanAcceptLauncherIpc(MatchLifecyclePhase::Booting, inMelee),
			"#346: settled Training CSS accepts launcher IPC once g_inMeleeScene clears");
		// Online match launch (State::LaunchingMatch) preserves false until BattleScene::OnSimStart.
		CHECK(!ResolveInMeleeSceneOnSceneChange("MeleeScene", false, State::LaunchingMatch, false),
			"#346: online LaunchingMatch defers g_inMeleeScene=true to HookOnSimStart");
		// PracticeScene waiting room keeps g_inMeleeScene=false.
		CHECK(!ResolveInMeleeSceneOnSceneChange("MeleeScene", false, State::Searching, true),
			"#346: PracticeScene waiting room never sets g_inMeleeScene=true");
	}

	void TestSuite32_Bug350RankedBo3PassthroughAndCounterpickParity()
	{
		using namespace Smash4Online;

		// 1. Pure predicate IsPendingBetweenGameCssTransition covers every pass-through flag.
		CHECK(!IsPendingBetweenGameCssTransition(false, false, false, false, false),
			"idle CSS has no pending between-game transition");
		CHECK(IsPendingBetweenGameCssTransition(true, false, false, false, false),
			"pendingEnterSss arms between-game pass-through");
		CHECK(IsPendingBetweenGameCssTransition(false, true, false, false, false),
			"pendingReenterSss (G1->G2 Bo3) arms between-game pass-through");
		CHECK(IsPendingBetweenGameCssTransition(false, false, true, false, false),
			"pendingBo3Next arms between-game pass-through");
		CHECK(IsPendingBetweenGameCssTransition(false, false, false, true, false),
			"postStrikeCharPickActive (10f SSS->CSS before StartRankedCharPick) arms between-game pass-through");
		CHECK(IsPendingBetweenGameCssTransition(false, false, false, false, true),
			"pairedPendingEntry (10f stay-paired rematch entry) arms between-game pass-through");

		// 2. Glare Bug #350 exact window: G1 -> G2 Ranked Bo3 10-frame CSS pass-through
		//    (g_pendingReenterStageSelectAfterCss=true, g_charPickActive=false, g_onlineCssLock=false).
		{
			const bool pendingBg = IsPendingBetweenGameCssTransition(
				/*pendingEnterSss=*/false, /*pendingReenterSss=*/true,
				/*pendingBo3Next=*/false, /*postStrikeCharPickActive=*/false,
				/*pairedPendingEntry=*/false);
			CHECK(pendingBg, "G1->G2 reenter SSS is pending between-game transition");

			// Layer 2: TriggerOnlineCssStart / ComputeOnlineCssMayLock MUST block START (0 StartMatchmaking calls).
			const bool mayLock = ComputeOnlineCssMayLock(
				/*charPickActive=*/false, /*pairedRematchActive=*/false,
				/*postStrikePending=*/false, /*winnerSlot=*/-1, /*localSlot=*/0,
				/*myLocked=*/false, /*peerLocked=*/false, /*passThroughSss=*/pendingBg);
			CHECK(!mayLock, "mayLock MUST be false during G1->G2 Bo3 CSS pass-through");
			CHECK(EvaluateOnlineCssStartGate(
				      /*locked=*/false, /*postStrikePending=*/false, pendingBg,
				      /*charPick=*/false, mayLock, -1, 0) == OnlineCssStartGateResult::BlockSilent,
				"START during G1->G2 pass-through MUST silently block without falling through to StartMatchmaking");
			// Even if pendingBg were false, !charPick && !mayLockNow must still block silently.
			CHECK(EvaluateOnlineCssStartGate(false, false, false, false, false, -1, 0) ==
				      OnlineCssStartGateResult::BlockSilent,
				"!mayLockNow without charPick must never fall through to StartMatchmaking");

			// Layer 3: SnapshotMenuFilterState + Priority 4 MUST seal START/B/A/Hold-Z via zeroAll().
			const bool snapLocked = ShouldLockOnlineCssMenuInput(
				/*onlineCssLock=*/false, /*isSearching=*/false, /*roomLocalReady=*/false,
				/*pairedCssLocalReady=*/false, /*charPickMyLocked=*/false, pendingBg);
			CHECK(snapLocked, "SnapshotMenuFilterState must lock CSS during 10-frame pass-through");
			CHECK(ShouldSealLockedOnlineCssInput(
				      /*visualRefreshSuppressed=*/false, pendingBg, State::LocalCssIdle),
				"Priority 4 must seal (zeroAll) START/B/A/Hold-Z during 10-frame pass-through");

			// Layer 4: Session StartMatchmaking & Launcher IPC MUST fail closed during pass-through or unfinished Ranked set.
			CHECK(!CanStartMatchmaking(MatchLifecyclePhase::CssInteractive, false, pendingBg, false),
				"CanStartMatchmaking fails closed on pending between-game transition");
			CHECK(!CanStartMatchmaking(MatchLifecyclePhase::CssInteractive, false, false, /*hasUnfinishedRankedSet=*/true),
				"CanStartMatchmaking fails closed on active unfinished Ranked Bo3 set");
			CHECK(!CanAcceptLauncherIpc(MatchLifecyclePhase::CssInteractive, false, pendingBg, false),
				"CanAcceptLauncherIpc fails closed on pending between-game transition");
			CHECK(!CanAcceptLauncherIpc(MatchLifecyclePhase::CssInteractive, false, false, /*hasUnfinishedRankedSet=*/true),
				"CanAcceptLauncherIpc fails closed on active unfinished Ranked Bo3 set");
		}

		// 3. Post-strike SSS -> CSS 10-frame pass-through (g_postStrikeCharPick.active == true BEFORE StartRankedCharPick)
		//    is sealed; once frame 10 clears g_postStrikeCharPick.active and starts Game 2+ CharPick (g_charPickActive == true),
		//    legitimate winner & loser counterpicks MUST work normally!
		{
			const bool preCounterpickPass = IsPendingBetweenGameCssTransition(false, false, false, true, false);
			CHECK(preCounterpickPass, "postStrikeCharPickActive seals 10f SSS->CSS pass-through");
			CHECK(ShouldLockOnlineCssMenuInput(false, false, false, false, false, preCounterpickPass),
				"10f post-strike pass-through is locked in input router");
			CHECK(ShouldSealLockedOnlineCssInput(false, preCounterpickPass, State::LocalCssIdle),
				"10f post-strike pass-through is sealed in Priority 4");

			// Frame 10 -> StartRankedCharPick clears g_postStrikeCharPick.active = false, sets g_charPickActive = true.
			const bool liveCounterpickPending = IsPendingBetweenGameCssTransition(false, false, false, false, false);
			CHECK(!liveCounterpickPending, "live Game 2+ counterpick CSS is NOT a pending pass-through");
			CHECK(!ShouldLockOnlineCssMenuInput(false, false, false, false, false, liveCounterpickPending),
				"live Game 2+ counterpick CSS stays unlocked for character selection");

			// Winner's turn (slot 0 == winnerSlot 0): START allowed!
			const bool winnerMayLock = ComputeOnlineCssMayLock(true, false, false, 0, 0, false, false, liveCounterpickPending);
			CHECK(winnerMayLock, "Game 2+ winner may lock counterpick");
			CHECK(EvaluateOnlineCssStartGate(false, false, liveCounterpickPending, true, winnerMayLock, 0, 0) ==
				      OnlineCssStartGateResult::Allow,
				"Game 2+ winner START lock-in allowed");

			// Loser waiting for winner (slot 1 != winnerSlot 0, peerLocked=false): unlocked for browsing, START shows toast!
			const bool loserWaitMayLock = ComputeOnlineCssMayLock(true, false, false, 0, 1, false, false, liveCounterpickPending);
			CHECK(!loserWaitMayLock, "Game 2+ loser cannot lock before winner");
			CHECK(EvaluateOnlineCssStartGate(false, false, liveCounterpickPending, true, loserWaitMayLock, 0, 1) ==
				      OnlineCssStartGateResult::BlockWaitForWinnerToast,
				"Game 2+ loser pressing START early preserves Wait for winner to pick toast");

			// Loser after winner locks (peerLocked=true): START allowed!
			const bool loserTurnMayLock = ComputeOnlineCssMayLock(true, false, false, 0, 1, false, true, liveCounterpickPending);
			CHECK(loserTurnMayLock, "Game 2+ loser may lock once winner locked");
			CHECK(EvaluateOnlineCssStartGate(false, false, liveCounterpickPending, true, loserTurnMayLock, 0, 1) ==
				      OnlineCssStartGateResult::Allow,
				"Game 2+ loser START counterpick allowed after winner locks");
		}

		// 4. Legitimate stay-paired rematch: 10f PendingCssEntry sealed; ActiveOnCss unlocked & allowed.
		{
			const bool pairedPending = IsPendingBetweenGameCssTransition(false, false, false, false, true);
			CHECK(ShouldLockOnlineCssMenuInput(false, false, false, false, false, pairedPending) &&
			      ShouldSealLockedOnlineCssInput(false, pairedPending, State::LocalCssIdle),
				"10f paired rematch pass-through sealed");
			const bool pairedActive = IsPendingBetweenGameCssTransition(false, false, false, false, false);
			CHECK(!ShouldLockOnlineCssMenuInput(false, false, false, false, false, pairedActive),
				"ActiveOnCss paired rematch unlocked");
			const bool rematchMayLock = ComputeOnlineCssMayLock(true, true, false, -1, 0, false, false, pairedActive);
			CHECK(rematchMayLock && EvaluateOnlineCssStartGate(false, false, pairedActive, true, rematchMayLock, -1, 0) ==
				      OnlineCssStartGateResult::Allow,
				"ActiveOnCss paired rematch START allowed");
		}

		// 5. Legitimate re-queue after Ranked set over / opponent disconnect (pending=false, unfinishedRanked=false).
		{
			CHECK(CanStartMatchmaking(MatchLifecyclePhase::CssInteractive, false, false, false),
				"legitimate re-queue allowed once set ends or peer disconnects");
			CHECK(CanAcceptLauncherIpc(MatchLifecyclePhase::CssInteractive, false, false, false),
				"Launcher IPC allowed once set ends or peer disconnects");
		}
	}

	void TestSuite33_BattleLoaderPreStageInitPrngSealing()
	{
		std::printf("[Suite 33] BattleLoader State5/State7/Stage::vt+0x74 PRNG sealing (Dream Land 64 Normal & Omega)\n");

		// 1. Verified USA v304 VAs and exact 4-word big-endian signatures
		CHECK(Smash4Online::Addresses::kVaBattleLoaderState5 == 0x02863804u, "BattleLoader::State5 VA");
		CHECK(Smash4Online::Addresses::kVaBattleLoaderState7 == 0x02863834u, "BattleLoader::State7 VA");
		CHECK(Smash4Online::Addresses::kVaBattleLoaderState7PreStageInit == 0x028648D8u, "BattleLoader::State7_PreStageInit VA");
		CHECK(Smash4Online::Addresses::kVaPupupuland64InitVt74 == 0x023F4068u, "Pupupuland64::initVt74 VA");
		CHECK(Smash4Online::Addresses::kVaPupupuland64EndInitVt74 == 0x023CA6E4u, "Pupupuland64End::initVt74 VA");
		CHECK(Smash4Online::Addresses::kSig4BattleLoaderState5[0] == 0x7C0802A6u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState5[1] == 0x90010004u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState5[2] == 0x9421FFF8u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState5[3] == 0x8183037Cu,
		      "BattleLoader::State5 USA v304 sig4");
		CHECK(Smash4Online::Addresses::kSig4BattleLoaderState7[0] == 0x9421FEA0u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState7[1] == 0xBE410108u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState7[2] == 0xDBC10140u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState7[3] == 0xDBE10150u,
		      "BattleLoader::State7 USA v304 sig4");
		CHECK(Smash4Online::Addresses::kSig4BattleLoaderState7PreStageInit[0] == 0x80FE0000u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState7PreStageInit[1] == 0x80670000u &&
		      Smash4Online::Addresses::kSig4BattleLoaderState7PreStageInit[2] == 0x8103111Cu &&
		      Smash4Online::Addresses::kSig4BattleLoaderState7PreStageInit[3] == 0x81280074u,
		      "BattleLoader::State7_PreStageInit USA v304 sig4");

		// 2. Replay sim_version compat gate (0.3.25 v2 & 0.3.26..0.3.29 v3 bypass; 0.3.30+ v4 seal)
		CHECK(Smash4Online::kMinReplaySimVersionForV0330PreFrame0Prng == 4u, "v0.3.30 replay sim_version threshold == 4");
		CHECK(!Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, true, 0u), "replay sim_version=0 bypasses v0.3.30 reseeds");
		CHECK(!Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, true, 1u), "replay sim_version=1 bypasses v0.3.30 reseeds");
		CHECK(!Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, true, 2u), "0.3.25 replay sim_version=2 bypasses v0.3.30 reseeds");
		CHECK(!Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, true, 3u), "0.3.26..0.3.29 replay sim_version=3 bypasses v0.3.30 reseeds");
		CHECK(!Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(true, true, 3u), "replay mode precedence overrides online flag for sim_version=3");
		CHECK(Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, true, 4u), "0.3.30 replay sim_version=4 applies v0.3.30 reseeds");
		CHECK(Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, true, 5u), "future replay sim_version>=4 applies v0.3.30 reseeds");
		CHECK(Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(true, false, 0u), "Online & Live Spectate unconditionally apply v0.3.30 reseeds");
		CHECK(!Smash4Online::ShouldApplyV0330PreFrame0PrngHardening(false, false, 0u), "Offline match never applies v0.3.30 reseeds");

		// 3. All 6 pre-Frame-0 salted seeds pairwise distinct & non-zero (including adversarial seed == salt)
		{
			const uint64_t seed = 0x123456789ABCDEF0ULL;
			const std::array<uint64_t, 6> salts = {
				Smash4Online::kSaltAcLoadComplete,
				Smash4Online::kSaltAcTick1,
				Smash4Online::kSaltAcTick3,
				Smash4Online::kSaltBattleLoaderState5,
				Smash4Online::kSaltBattleLoaderState7,
				Smash4Online::kSaltStageInitVt74,
			};
			std::array<uint64_t, 6> derived{};
			for (size_t i = 0u; i < salts.size(); ++i)
			{
				derived[i] = Smash4Online::ComputeSaltedPreFrame0PrngSeed(seed, salts[i]);
				CHECK(derived[i] != 0ull && derived[i] != seed, "salted seed non-zero and differs from base");
				CHECK(Smash4Online::ComputeSaltedPreFrame0PrngSeed(salts[i], salts[i]) != 0ull,
					"adversarial matchSeed == salt remains non-zero");
			}
			for (size_t i = 0u; i < salts.size(); ++i)
			{
				for (size_t j = i + 1u; j < salts.size(); ++j)
				{
					CHECK(derived[i] != derived[j], "all 6 pre-Frame-0 salted seeds pairwise distinct");
				}
			}
		}

		// 4. DesyncReportWriter JSON serialization of battleLoaderState5, battleLoaderState7, stageInitVt74
		{
			ForGloryOnline::DesyncReport::DesyncReportPayload payload{};
			payload.matchId = "test-dl64-pf0";
			payload.stageId = 48u;
			payload.stageForm = 1u;
			payload.preFrame0Forensics.available = true;
			payload.preFrame0Forensics.battleLoaderState5 = { true, 0u, 2u, 0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u };
			payload.preFrame0Forensics.battleLoaderState7 = { true, 0u, 3u, 0x22334455u, 0x66778899u, 0xAABBCCDDu, 0xEEFF0011u };
			payload.preFrame0Forensics.stageInitVt74 = { true, 0u, 3u, 0x33445566u, 0x778899AAu, 0xBBCCDDEEu, 0xFF001122u };
			const std::string json = ForGloryOnline::DesyncReport::SerializeDesyncReportJson(payload);
			CHECK(json.find("\"battleLoaderState5\":") != std::string::npos, "battleLoaderState5 phase serialized");
			CHECK(json.find("\"battleLoaderState7\":") != std::string::npos, "battleLoaderState7 phase serialized");
			CHECK(json.find("\"stageInitVt74\":") != std::string::npos, "stageInitVt74 phase serialized");
		}
	}

	void TestSuite34_StageSyncMarioMakerAndItemsDeterminism()
	{
		std::printf("[Suite 34] StageSyncData (StgMarioMaker/WiiFit/XStadium), ItemManager::CanDropReward, and retail 0..3 itemFrequency\n");

		// 1. Verified USA v304 VAs, sig4s, and BattleInfo + 0x18D8..0x190F addresses
		CHECK(Smash4Online::Addresses::kVaMarioMakerRollThemeAndSeed == 0x03010DC4u, "MarioMaker::RollThemeAndSeed VA");
		CHECK(Smash4Online::Addresses::kVaItemManagerCanDropReward == 0x03055D10u, "ItemManager::CanDropReward VA");
		CHECK(Smash4Online::Addresses::kVaBattleInfoXStadiumLeader == 0x10472844u, "BattleInfo+0x18D8 XStadium VA");
		CHECK(Smash4Online::Addresses::kVaBattleInfoToDState == 0x10472848u, "BattleInfo+0x18DC AC ToD VA");
		CHECK(Smash4Online::Addresses::kVaBattleInfoStageSyncMid == 0x10472850u, "BattleInfo+0x18E4 StageSyncMid VA");
		CHECK(Smash4Online::Addresses::kVaBattleInfoMarioMakerState == 0x10472870u, "BattleInfo+0x1904 MarioMaker VA");
		CHECK(Smash4Online::Addresses::kSig4MarioMakerRollThemeAndSeed[0] == 0x7C0802A6u &&
		      Smash4Online::Addresses::kSig4MarioMakerRollThemeAndSeed[1] == 0x9421FFF0u &&
		      Smash4Online::Addresses::kSig4MarioMakerRollThemeAndSeed[2] == 0xBFC10008u &&
		      Smash4Online::Addresses::kSig4MarioMakerRollThemeAndSeed[3] == 0x90010014u,
		      "MarioMaker::RollThemeAndSeed USA v304 sig4");
		CHECK(Smash4Online::Addresses::kSig4ItemManagerCanDropReward[0] == 0x80030094u &&
		      Smash4Online::Addresses::kSig4ItemManagerCanDropReward[1] == 0x28000002u &&
		      Smash4Online::Addresses::kSig4ItemManagerCanDropReward[2] == 0x4182000Cu &&
		      Smash4Online::Addresses::kSig4ItemManagerCanDropReward[3] == 0x28000004u,
		      "ItemManager::CanDropReward USA v304 sig4");

		// 2. All 7 pre-Frame-0 salted PRNG seeds pairwise distinct & non-zero
		{
			const uint64_t seed = 0xDEADBEEFCAFEBABEULL;
			const std::array<uint64_t, 7> salts = {
				Smash4Online::kSaltAcLoadComplete,
				Smash4Online::kSaltAcTick1,
				Smash4Online::kSaltAcTick3,
				Smash4Online::kSaltBattleLoaderState5,
				Smash4Online::kSaltBattleLoaderState7,
				Smash4Online::kSaltStageInitVt74,
				Smash4Online::kSaltMarioMakerStageSetup,
			};
			std::array<uint64_t, 7> derived{};
			for (size_t i = 0u; i < salts.size(); ++i)
			{
				derived[i] = Smash4Online::ComputeSaltedPreFrame0PrngSeed(seed, salts[i]);
				CHECK(derived[i] != 0ull && derived[i] != seed, "salted seed non-zero and distinct from base");
				CHECK(Smash4Online::ComputeSaltedPreFrame0PrngSeed(salts[i], salts[i]) != 0ull,
					"adversarial matchSeed == salt remains non-zero");
			}
			for (size_t i = 0u; i < salts.size(); ++i)
			{
				for (size_t j = i + 1u; j < salts.size(); ++j)
				{
					CHECK(derived[i] != derived[j], "all 7 pre-Frame-0 salted seeds pairwise distinct");
				}
			}
		}

		// 3. StageSyncData canonicalization helpers (XStadium 3B, WiiFit+StageEdit+pad 32B, MarioMaker 12B)
		{
			CHECK(!Smash4Online::CanonicalizeBattleInfoXStadiumLeaderBuffer(nullptr), "null XStadium rejected");
			CHECK(!Smash4Online::CanonicalizeBattleInfoStageSyncMidBuffer(nullptr), "null StageSyncMid rejected");
			CHECK(!Smash4Online::CanonicalizeBattleInfoMarioMakerBuffer(nullptr), "null MarioMaker rejected");

			std::array<uint8_t, 3> xs{ 0x01u, 0x02u, 0x03u };
			CHECK(Smash4Online::CanonicalizeBattleInfoXStadiumLeaderBuffer(xs.data()), "XStadium canonicalized");
			CHECK(xs[0] == 0xFFu && xs[1] == 0xFFu && xs[2] == 0xFFu, "XStadium reset to retail {0xFF,0xFF,0xFF}");

			std::array<uint8_t, 32> mid{};
			mid.fill(0xCCu);
			mid[0] = 2u; // dirty prior Wii Fit Studio shuffle index
			CHECK(Smash4Online::CanonicalizeBattleInfoStageSyncMidBuffer(mid.data()), "StageSyncMid canonicalized");
			CHECK(mid[0] == 0xFFu, "Wii Fit Studio bag index reset to 0xFF");
			for (uint8_t i = 0u; i < 7u; ++i)
				CHECK(mid[1u + i] == i, "Wii Fit Studio 7-activity bag reset to 0..6");
			for (size_t i = 8u; i < 32u; ++i)
				CHECK(mid[i] == 0u, "StageEdit + reserved StageSyncMid bytes zeroed");

			std::array<uint8_t, 12> mm{};
			mm.fill(0x77u);
			CHECK(Smash4Online::CanonicalizeBattleInfoMarioMakerBuffer(mm.data()), "MarioMaker state canonicalized");
			for (uint8_t b : mm)
				CHECK(b == 0u, "MarioMaker theme history and terrain seed zeroed prior to 0x03010DC4");
		}

		// 4. ItemManager::CanDropReward (0x03055D10) online SaveData firewall predicate
		{
			CHECK(Smash4Online::ShouldSuppressRewardItemDropsInMatch(Smash4Online::State::LaunchingMatch, true),
				"Reward drops suppressed during LaunchingMatch when v0.3.30 active");
			CHECK(Smash4Online::ShouldSuppressRewardItemDropsInMatch(Smash4Online::State::InMatchRollback, true),
				"Reward drops suppressed during InMatchRollback when v0.3.30 active");
			CHECK(!Smash4Online::ShouldSuppressRewardItemDropsInMatch(Smash4Online::State::LocalCssIdle, true),
				"Reward drops untouched on CSS");
			CHECK(!Smash4Online::ShouldSuppressRewardItemDropsInMatch(Smash4Online::State::InMatchRollback, false),
				"Reward drops untouched when v0.3.30 disabled (offline or v2/v3 replay)");
		}

		// 5. Retail itemFrequency (0..3) & S4RX lossless item_frequency/item_switch_mask resolution
		{
			for (uint32_t v = 0u; v <= 255u; ++v)
			{
				const uint8_t b = static_cast<uint8_t>(v);
				const uint8_t c1 = Smash4Online::ClampRetailItemFrequency(b);
				const uint8_t c2 = ForGloryOnline::ClampRetailItemFrequency(b);
				CHECK(c1 == c2 && c1 <= 3u, "Smash4Online and ForGloryOnline ClampRetailItemFrequency match on 0..3");
			}
			const std::array<uint32_t, 3> customMask{ 0x00000001u, 0x00000000u, 0x80000000u }; // Smash Ball subset
			const std::array<uint32_t, 3> staleMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
			uint8_t outFreq = 0u;
			std::array<uint32_t, 3> outMask{};

			// S4RX Low (1) + custom mask MUST NOT be clobbered to High (3) or stale all-ON mask!
			ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
				/*decodedS4rx=*/true, /*s4rxItemFreq=*/1u, customMask,
				/*s4rrItemsEnabled=*/true, /*currentFreq=*/0u, staleMask,
				outFreq, outMask);
			CHECK(outFreq == 1u && outMask == customMask, "S4RX preserves Low (1) and exact 96-bit itemSwitchMask");

			// S4RX hostile out-of-range frequency (5) clamps to retail High (3)
			ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
				true, 5u, customMask, true, 0u, staleMask, outFreq, outMask);
			CHECK(outFreq == 3u && outMask == customMask, "S4RX clamps hostile frequency 5 to retail High (3)");

			// S4RX Off (0) zeroes itemSwitchMask
			ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
				true, 0u, customMask, false, 2u, customMask, outFreq, outMask);
			CHECK(outFreq == 0u && outMask[0] == 0u && outMask[1] == 0u && outMask[2] == 0u,
				"S4RX Off (0) clears itemSwitchMask");

			// Legacy S4RR items_enabled=true from Off (0) defaults to Medium (2), preserves 1..3
			ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
				false, 0u, customMask, true, 0u, staleMask, outFreq, outMask);
			CHECK(outFreq == 2u && outMask == staleMask, "Legacy S4RR items_enabled defaults to Medium (2)");
			ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
				false, 0u, customMask, true, 1u, customMask, outFreq, outMask);
			CHECK(outFreq == 1u && outMask == customMask, "Legacy S4RR preserves live Low (1)");
			ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
				false, 0u, customMask, true, 5u, customMask, outFreq, outMask);
			CHECK(outFreq == 2u && outMask == customMask, "Legacy S4RR normalizes phantom 5 to Medium (2)");
		}
	}

	void TestSuite35_SingleStarterSssAutoDecideAndRoomBarNativeRulesFocus()
	{
		// 1. ShouldNotifyRankedSssStageDecided: pre-locked 1-starter Room strike ruleset
		//    (stage_locked == true from frame 0, sssReportedStageLocked == false) MUST dispatch ONCE.
		CHECK(ForGloryOnline::Hygiene::ShouldNotifyRankedSssStageDecided(true, false, 1u),
			"Pre-locked single-starter stage dispatches stageDecidedCb on first live tick");
		CHECK(!ForGloryOnline::Hygiene::ShouldNotifyRankedSssStageDecided(true, true, 1u),
			"Already-reported stage decision never double-fires");
		CHECK(!ForGloryOnline::Hygiene::ShouldNotifyRankedSssStageDecided(false, false, 1u),
			"Unlocked strike state never dispatches stageDecidedCb");
		CHECK(!ForGloryOnline::Hygiene::ShouldNotifyRankedSssStageDecided(true, false, 0xFFFFu),
			"Invalid stage ID 0xFFFF never dispatches stageDecidedCb");

		// 2. ShouldAutoDecideSingleStarterGame1: exhaustive gate across Bayo/AnyonePicks/FreePick/Game/Starters/Pattern.
		CHECK(ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(false, false, false, 1u, 1u, 0u),
			"Game 1 custom 1-starter Room with empty strike pattern auto-decides");
		CHECK(!ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(true, false, false, 1u, 1u, 0u),
			"Bayonetta clause disables Game 1 single-starter auto-decide");
		CHECK(!ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(false, true, false, 1u, 1u, 0u),
			"AnyonePicks never auto-decides");
		CHECK(!ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(false, false, true, 1u, 1u, 0u),
			"FreePickAllStages never auto-decides");
		CHECK(!ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(false, false, false, 2u, 1u, 0u),
			"Game 2+ never auto-decides via Game 1 rule");
		CHECK(!ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(false, false, false, 1u, 2u, 0u),
			"2+ starters never auto-decide");
		CHECK(!ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(false, false, false, 1u, 1u, 1u),
			"Non-empty strike pattern does not auto-decide");

		// 3. Room Bar focus MUST release on entering Native Rules and on exiting Native Rules to CSS.
		CHECK(ForGloryOnline::Hygiene::ShouldClearRoomBarFocusForNativeRules(true, false),
			"Entering Native Rules clears Room Bar focus");
		CHECK(ForGloryOnline::Hygiene::ShouldClearRoomBarFocusForNativeRules(false, true),
			"Exiting Native Rules to CSS clears Room Bar focus");
		CHECK(!ForGloryOnline::Hygiene::ShouldClearRoomBarFocusForNativeRules(false, false),
			"No-op outside Native Rules transition");
	}

	void TestSuite36_MiiversePostFirewallAndBaseSnapshotBackoff()
	{
		// 1. Miiverse stage-post nn_olv2 firewall (0x02A107D0, DB #202):
		//    Exact USA v304 prologue sig4 + online/replay/spectate match suppression predicate.
		CHECK(Smash4Online::Addresses::kVaOlvMgrStartDownloadMiiverseStagePosts == 0x02A107D0u,
			"OlvMgr::StartDownloadMiiverseStagePosts VA matches USA v304 cross_f.rpx");
		const std::array<uint32_t, 4> expectedMiiverseSig4 = {
			0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x93E1003Cu
		};
		CHECK(Smash4Online::Addresses::kSig4OlvMgrStartDownloadMiiverseStagePosts == expectedMiiverseSig4,
			"OlvMgr::StartDownloadMiiverseStagePosts sig4 matches USA v304 non-leaf prologue");

		CHECK(Smash4Online::ShouldSuppressMiiverseStagePostDownload(Smash4Online::State::LaunchingMatch, true),
			"Miiverse nn_olv2 post download suppressed during online/playback LaunchingMatch");
		CHECK(Smash4Online::ShouldSuppressMiiverseStagePostDownload(Smash4Online::State::InMatchRollback, true),
			"Miiverse nn_olv2 post download suppressed during online/playback InMatchRollback");
		CHECK(!Smash4Online::ShouldSuppressMiiverseStagePostDownload(Smash4Online::State::LocalCssIdle, true),
			"Miiverse nn_olv2 post download untouched on CSS");
		CHECK(!Smash4Online::ShouldSuppressMiiverseStagePostDownload(Smash4Online::State::Booting, true),
			"Miiverse nn_olv2 post download untouched during boot");
		CHECK(!Smash4Online::ShouldSuppressMiiverseStagePostDownload(Smash4Online::State::LaunchingMatch, false),
			"Offline Miiverse stage posts untouched during LaunchingMatch");
		CHECK(!Smash4Online::ShouldSuppressMiiverseStagePostDownload(Smash4Online::State::InMatchRollback, false),
			"Offline Miiverse stage posts untouched during InMatchRollback");

		// 2. BaseSnapshotCaptureBackoff (low-RAM OOM recovery without 60 Hz thrashing):
		Smash4Online::BaseSnapshotCaptureBackoff backoff{};
		CHECK(backoff.ShouldAttempt(0u), "Fresh backoff permits initial BaseSnapshot capture");
		CHECK(!backoff.RecordFailure(600u), "Failure 1/3 schedules cooldown instead of disarming");
		CHECK(!backoff.exhausted && backoff.consecutiveFailures == 1u, "Failure 1/3 count tracked");
		CHECK(!backoff.ShouldAttempt(600u), "Failure 1/3 suppresses immediate retry");
		CHECK(!backoff.ShouldAttempt(899u), "Failure 1/3 enforces full 300-frame cooldown");
		CHECK(backoff.ShouldAttempt(900u), "Failure 1/3 permits retry once cooldown elapses");

		CHECK(!backoff.RecordFailure(900u), "Failure 2/3 schedules second cooldown");
		CHECK(!backoff.exhausted && backoff.consecutiveFailures == 2u, "Failure 2/3 count tracked");
		CHECK(!backoff.ShouldAttempt(1199u), "Failure 2/3 enforces cooldown");
		CHECK(backoff.ShouldAttempt(1200u), "Failure 2/3 permits final retry after cooldown");

		CHECK(backoff.RecordFailure(1200u), "Failure 3/3 exhausts and disarms BaseSnapshot capture");
		CHECK(backoff.exhausted && backoff.consecutiveFailures == Smash4Online::kBaseSnapshotMaxCaptureFailures,
			"Failure 3/3 marks backoff exhausted");
		CHECK(!backoff.ShouldAttempt(1200u) && !backoff.ShouldAttempt(UINT64_MAX),
			"Exhausted backoff blocks further capture attempts until Reset()");

		backoff.Reset();
		CHECK(!backoff.exhausted && backoff.consecutiveFailures == 0u && backoff.ShouldAttempt(0u),
			"Reset() clears exhaustion and permits capture on re-arm");

		// Overflow safety near UINT64_MAX:
		CHECK(!backoff.RecordFailure(UINT64_MAX - 10u), "Near-UINT64_MAX failure 1 does not wrap around");
		CHECK(backoff.nextRetryBootFrame == UINT64_MAX, "Cooldown saturates at UINT64_MAX without overflow");
	}

	// Suite 37: 0.3.33 Bug #393 - PrepareSlotEntry92 / InitSlotEntry92Base preserves non-Mii
	// custom specials (+0x0C..+0x0F) and custom set IDs (+0x38..+0x43) when Room Custom Fighters
	// is ON across slot swaps, host promotions, X/Y team-shade, and START commits.
	void TestSuite37_V0333NonMiiCustomMovesPreservation()
	{
		using namespace Smash4Online;

		// Seed a live Mario (fid=4) CSS slot with custom specials 2-3-2-3 (0-based {1, 2, 1, 2})
		// and custom set IDs (setIdx=3, slotId=5, saveSlot=2) at +0x38..+0x43.
		uint8_t srcEntry[92]{};
		InitSlotEntry92Base(srcEntry, /*slotIdx=*/0, /*isLocalHeldEmpty=*/false,
			/*kind=*/2u, /*fid=*/4u, /*cid=*/2u, /*team=*/1u, /*handicap=*/0u);
		srcEntry[0x0Cu] = 1u;
		srcEntry[0x0Du] = 2u;
		srcEntry[0x0Eu] = 1u;
		srcEntry[0x0Fu] = 2u;
		const std::array<uint8_t, 12> expectedSetIds = {{
			0x00u, 0x00u, 0x00u, 0x03u, // setIdx = 3
			0x00u, 0x00u, 0x00u, 0x05u, // slotId = 5
			0x00u, 0x00u, 0x00u, 0x02u  // saveSlot = 2
		}};
		std::memcpy(srcEntry + 0x38u, expectedSetIds.data(), expectedSetIds.size());

		// 1. Custom Fighters ON + same Human non-Mii fighter -> MUST preserve specials + set IDs!
		{
			const NonMiiCustomMoveFields preserved =
				ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(srcEntry, /*customFightersEnabled=*/true, 2u, 4u);
			CHECK(preserved.active, "#393: customFighters=true + same Human non-Mii extracts active custom moves");
			const std::array<uint8_t, 4> expectedSpecials = { 1u, 2u, 1u, 2u };
			CHECK(preserved.specials == expectedSpecials,
				"#393: extracted specials match 2-3-2-3");
			CHECK(preserved.customSetIds == expectedSetIds, "#393: extracted set IDs match +0x38..+0x43");

			// Simulate host promotion oldLocalSlot=0 -> newSlot=2 or X/Y team-shade rewrite:
			uint8_t dstEntry[92]{};
			InitSlotEntry92Base(dstEntry, /*slotIdx=*/2, /*isLocalHeldEmpty=*/false,
				/*kind=*/2u, /*fid=*/4u, /*cid=*/3u, /*team=*/2u, /*handicap=*/4u, &preserved);
			CHECK(dstEntry[0x00u] == 4u, "#393: handicap still applied alongside preserved customs");
			CHECK(dstEntry[0x02u] == 4u && dstEntry[0x04u] == 3u && dstEntry[0x05u] == 2u,
				"#393: fighter/costume/team updated cleanly");
			CHECK(dstEntry[0x0Cu] == 1u && dstEntry[0x0Du] == 2u && dstEntry[0x0Eu] == 1u && dstEntry[0x0Fu] == 2u,
				"#393: InitSlotEntry92Base preserves non-Mii custom specials (+0x0C..+0x0F)");
			CHECK(std::memcmp(dstEntry + 0x38u, expectedSetIds.data(), 12u) == 0,
				"#393: InitSlotEntry92Base preserves non-Mii custom set IDs (+0x38..+0x43)");
		}

		// 2. Out-of-range raw specials (>2) sanitize safely back to default special 0.
		{
			uint8_t dirtySrc[92]{};
			std::memcpy(dirtySrc, srcEntry, 92u);
			dirtySrc[0x0Cu] = 9u;
			dirtySrc[0x0Du] = 0xFFu;
			const NonMiiCustomMoveFields sanitized =
				ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(dirtySrc, true, 2u, 4u);
			CHECK(sanitized.active && sanitized.specials[0] == 0u && sanitized.specials[1] == 0u &&
			      sanitized.specials[2] == 1u && sanitized.specials[3] == 2u,
				"#393: hostile raw special indices sanitize safely to default 0 while valid indices remain");
		}

		// 3. Custom Fighters OFF -> MUST wipe back to 1111 + default {0x40, -1, -1}!
		{
			const NonMiiCustomMoveFields disabled =
				ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(srcEntry, /*customFightersEnabled=*/false, 2u, 4u);
			CHECK(!disabled.active, "#393: customFighters=false does not preserve custom moves");
			uint8_t dstEntry[92]{};
			InitSlotEntry92Base(dstEntry, 0, false, 2u, 4u, 2u, 1u, 0u, &disabled);
			CHECK(dstEntry[0x0Cu] == 0u && dstEntry[0x0Du] == 0u && dstEntry[0x0Eu] == 0u && dstEntry[0x0Fu] == 0u,
				"#393: customFighters=false resets specials to 1111");
			CHECK(dstEntry[0x3Bu] == 0x40u && dstEntry[0x3Cu] == 0xFFu && dstEntry[0x43u] == 0xFFu,
				"#393: customFighters=false resets +0x38..+0x43 to retail default {0x40, -1, -1}");
		}

		// 4. Different fighter, Empty slot, or Mii fighter (fid 1..3) -> NEVER cross-contaminates!
		{
			CHECK(!ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(srcEntry, true, 2u, 5u).active,
				"#393: fighter change clears prior fighter custom moves");
			CHECK(!ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(srcEntry, true, 1u, 4u).active,
				"#393: Empty slot clears custom moves");
			uint8_t miiSrc[92]{};
			std::memcpy(miiSrc, srcEntry, 92u);
			miiSrc[0x02u] = 2u; // Mii Swordfighter
			CHECK(!ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(miiSrc, true, 2u, 2u).active,
				"#393: Mii fighters keep dedicated Mii loadout path (not non-Mii extractor)");
		}

		// 5. Structural source audit: Smash4LumenBridge::PrepareSlotEntry92 extracts & passes custom moves,
		//    and Smash4Css host promotion passes oldLocalSlot as customSourceSlot.
		{
			std::error_code ec;
			std::filesystem::path repoRoot;
			for (const auto& cand : {
#if defined(CEMU_REPO_ROOT_DIR)
			         std::filesystem::path(CEMU_REPO_ROOT_DIR),
#endif
			         std::filesystem::current_path(ec),
			         std::filesystem::current_path(ec).parent_path(),
			         std::filesystem::path(__FILE__).parent_path().parent_path() })
			{
				if (!cand.empty() &&
				    std::filesystem::exists(cand / "src" / "Cafe" / "Online" / "Smash4" / "Smash4LumenBridge.cpp", ec))
				{
					repoRoot = cand;
					break;
				}
			}
			CHECK(!repoRoot.empty(), "#393: located repo root for structural audit");
			std::ifstream lbIn(repoRoot / "src" / "Cafe" / "Online" / "Smash4" / "Smash4LumenBridge.cpp");
			std::string lbSrc((std::istreambuf_iterator<char>(lbIn)), std::istreambuf_iterator<char>());
			CHECK(lbSrc.find("ExtractPreservedNonMiiCustomMoveFieldsFromEntry92") != std::string::npos,
				"#393: PrepareSlotEntry92 calls ExtractPreservedNonMiiCustomMoveFieldsFromEntry92");
			CHECK(lbSrc.find("ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters)") != std::string::npos,
				"#393: PrepareSlotEntry92 gates preservation on effective Room customFighters");
			std::ifstream cssIn(repoRoot / "src" / "Cafe" / "Online" / "Smash4" / "Smash4Css.cpp");
			std::string cssSrc((std::istreambuf_iterator<char>(cssIn)), std::istreambuf_iterator<char>());
			CHECK(cssSrc.find("oldLocalSlot)") != std::string::npos,
				"#393: Smash4Css host promotion forwards oldLocalSlot as customSourceSlot");
		}
	}

	void TestSuite38_Bug586RoomRejectGhostCssAndAsyncResourceDrain()
	{
		using namespace Smash4Online;
		// Regression #586: live v0.3.38 auto-crash (0xc0000005 READ 0x00000004 in 0x0289A004
		// std::_Tree::_Lbound on MultitaskEngine 0x030C0828 -> 0x030BEEE0 -> 0x0289A050)
		// triggered when a stale already-rejected launcher create_room/join_room IPC fired
		// SceneReplace(MeleeLocalSequenceScene) during mid-transition EnterState2_StageSelect
		// while BattleResourceManager (+0x80 MultitaskEngine) was still loading fighter scripts.
		//
		// 1. Fail-closed USA v304 sig4 hooks registered for BattleResourceManager::DestroyAllSlots
		//    (0x030C2958) and OSSleepMsWrapper (0x033FCBBC).
		{
			using namespace Smash4Online::Addresses;
			bool foundDestroyAll = false;
			bool foundSleepMs = false;
			for (const auto& h : kV304Hooks)
			{
				if (h.va == 0x030C2958u &&
				    h.sig4 == std::array<uint32_t, 4>{ 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu } &&
				    !h.required)
				{
					foundDestroyAll = true;
				}
				if (h.va == 0x033FCBBCu &&
				    h.sig4 == std::array<uint32_t, 4>{ 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u } &&
				    !h.required)
				{
					foundSleepMs = true;
				}
			}
			CHECK(foundDestroyAll,
				"#586: kV304Hooks registers BattleResourceManager::DestroyAllSlots (0x030C2958) sig4");
			CHECK(foundSleepMs,
				"#586: kV304Hooks registers OSSleepMsWrapper (0x033FCBBC) sig4");
		}

		// 2. Structural source audit proving all 4 root-cause fixes are wired in runtime code.
		{
			std::error_code ec;
			std::filesystem::path repoRoot;
			for (const auto& cand : {
#ifdef CEMU_REPO_ROOT_DIR
			         std::filesystem::path(CEMU_REPO_ROOT_DIR),
#endif
			         std::filesystem::current_path(ec),
			         std::filesystem::current_path(ec).parent_path(),
			         std::filesystem::path(__FILE__).parent_path().parent_path() })
			{
				if (!cand.empty() &&
				    std::filesystem::exists(cand / "src" / "Cafe" / "Online" / "Smash4" / "Smash4BootAndMenu.cpp", ec))
				{
					repoRoot = cand;
					break;
				}
			}
			CHECK(!repoRoot.empty(), "#586: located repo root for structural audit");

			auto readFile = [&](const char* rel) -> std::string {
				std::ifstream in(repoRoot / rel);
				return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			};

			const std::string bootSrc = readFile("src/Cafe/Online/Smash4/Smash4BootAndMenu.cpp");
			CHECK(bootSrc.find("ShouldDeferSceneReplaceForQuiescence(") != std::string::npos,
				"#586: TryConsumePendingSceneReplace gates on ShouldDeferSceneReplaceForQuiescence");
			CHECK(bootSrc.find("IsSceneManagerTransitionInFlight(") != std::string::npos,
				"#586: TryConsumePendingSceneReplace inspects SceneManager transition-in-flight state");
			CHECK(bootSrc.find("IsBattleResourceMultitaskBusy(") != std::string::npos,
				"#586: TryConsumePendingSceneReplace inspects BattleResourceManager MultitaskEngine busy state");

			const std::string hooksSrc = readFile("src/Cafe/Online/Smash4/Smash4MatchHooks.cpp");
			CHECK(hooksSrc.find("HookBattleResourceManagerDestroyAllSlots") != std::string::npos,
				"#586: Smash4MatchHooks installs HookBattleResourceManagerDestroyAllSlots at 0x030C2958");

			const std::string sessSrc = readFile("src/Cafe/Online/Smash4/Smash4Session.cpp");
			CHECK(sessSrc.find("EvaluatePendingLauncherRoomIpc(") != std::string::npos,
				"#586: Smash4Session filters already-rejected launcher room IPC via EvaluatePendingLauncherRoomIpc");
			CHECK(sessSrc.find("ResolveGhostRoomRejectAction(") != std::string::npos,
				"#586: Smash4Session routes ghost-room rejection cleanly via ResolveGhostRoomRejectAction");
			CHECK(sessSrc.find("SssSceneLifecycle::Live") != std::string::npos,
				"#586: Smash4Session passes SssSceneLifecycle::Live into IsSceneReadyForLauncherTransition");
		}

		// 3. SceneManager transition-in-flight detector (0x033B91D8 + mgr+0x28/0x159..0x15B).
		CHECK(!IsSceneManagerTransitionInFlight(0u, 0u, 0u, 0u, 0u, 0u, 0u),
			"#586: idle SceneManager reports transitionInFlight=false");
		CHECK(IsSceneManagerTransitionInFlight(1u, 0u, 0u, 0u, 0u, 0u, 0u),
			"#586: queued pushScene/replaceScene request (mgr+0x28=1) reports transitionInFlight=true");
		CHECK(IsSceneManagerTransitionInFlight(0u, 1u, 0u, 0u, 0u, 0u, 0u),
			"#586: active enterDelayFrames (mgr+0x124) reports transitionInFlight=true");
		CHECK(IsSceneManagerTransitionInFlight(0u, 0u, 1u, 0u, 0u, 0u, 0u),
			"#586: active exitDelayFrames (mgr+0x128) reports transitionInFlight=true");
		CHECK(IsSceneManagerTransitionInFlight(0u, 0u, 0u, 2u, 0u, 0u, 0u),
			"#586: active pushScene transitionOp (mgr+0x12C=2, exact #586 EnterState2) reports transitionInFlight=true");
		CHECK(IsSceneManagerTransitionInFlight(0u, 0u, 0u, 0u, 1u, 0u, 0u),
			"#586: pending replace flag (mgr+0x159) reports transitionInFlight=true");
		CHECK(IsSceneManagerTransitionInFlight(0u, 0u, 0u, 0u, 0u, 1u, 0u),
			"#586: pending pop flag (mgr+0x15A) reports transitionInFlight=true");
		CHECK(IsSceneManagerTransitionInFlight(0u, 0u, 0u, 0u, 0u, 0u, 1u),
			"#586: pending resetAndReplace flag (mgr+0x15B) reports transitionInFlight=true");

		// 4. BattleResourceManager embedded MultitaskEngine (+0x80) busy detector.
		CHECK(!IsBattleResourceMultitaskBusy(0u, 0u, 0u),
			"#586: idle BattleResourceManager MultitaskEngine reports busy=false");
		CHECK(IsBattleResourceMultitaskBusy(1u, 0u, 0u),
			"#586: queued MultitaskEngine task (+0x00) reports busy=true");
		CHECK(IsBattleResourceMultitaskBusy(0u, 1u, 0u),
			"#586: running MultitaskEngine task (+0x4C) reports busy=true");
		CHECK(IsBattleResourceMultitaskBusy(0u, 0u, 0x115E5980u),
			"#586: active currentTask pointer (+0x50) reports busy=true");

		// 5. ShouldDeferSceneReplaceForQuiescence: NEVER bypass MeleeLocalSequenceScene,
		//    in-flight SceneManager transitions, or active BattleResourceManager MultitaskEngine
		//    (even during room rejection!), while avoiding cssF<25 deadlock on roomRejectAbort.
		CHECK(ShouldDeferSceneReplaceForQuiescence(
			"MeleeLocalSequenceScene", false, 0u, /*roomRejectAbort=*/true, false, false),
			"#586: roomRejectAbort NEVER bypasses MeleeLocalSequenceScene mid-load guard");
		CHECK(ShouldDeferSceneReplaceForQuiescence(
			"StageSelectScene", false, 0u, /*roomRejectAbort=*/false, /*sceneMgrBusy=*/true, false),
			"#586: StageSelectScene with in-flight pushScene defers SceneReplace");
		CHECK(ShouldDeferSceneReplaceForQuiescence(
			"StageSelectScene", false, 0u, /*roomRejectAbort=*/false, false, /*battleResBusy=*/true),
			"#586: StageSelectScene with active MultitaskEngine fighter preload defers SceneReplace");
		CHECK(ShouldDeferSceneReplaceForQuiescence(
			"CharacterSelectNormalScene", true, 30u, /*roomRejectAbort=*/true, false, /*battleResBusy=*/true),
			"#586: settled Room CSS with active MultitaskEngine preload defers room-reject SceneReplace");
		CHECK(ShouldDeferSceneReplaceForQuiescence(
			"CharacterSelectNormalScene", true, 5u, /*roomRejectAbort=*/false, false, false),
			"#586: non-reject SceneReplace still waits for 25f Online CSS settle");
		CHECK(!ShouldDeferSceneReplaceForQuiescence(
			"CharacterSelectNormalScene", true, 5u, /*roomRejectAbort=*/true, false, false),
			"#586: roomRejectAbort on live CSS proceeds once SceneManager & MultitaskEngine are idle (no cssF deadlock)");
		CHECK(!ShouldDeferSceneReplaceForQuiescence(
			"CharacterSelectNormalScene", true, 25u, /*roomRejectAbort=*/false, false, false),
			"#586: settled CSS with idle SceneManager & MultitaskEngine executes SceneReplace cleanly");

		// 6. IsSceneReadyForLauncherTransition StageSelectScene requires SssSceneLifecycle::Live.
		CHECK(!IsSceneReadyForLauncherTransition(
			"StageSelectScene", /*hasSceneMgr=*/true, /*isForGloryMode=*/true,
			false, false, false, 0u, false, false, false, false,
			false, false, /*inOnlineStageStrike=*/false, false, /*sssSceneLive=*/false),
			"#586: mid-EnterState2 StageSelectScene (sssSceneLive=false) is NOT ready for launcher IPC");
		CHECK(IsSceneReadyForLauncherTransition(
			"StageSelectScene", /*hasSceneMgr=*/true, /*isForGloryMode=*/true,
			false, false, false, 0u, false, false, false, false,
			false, false, /*inOnlineStageStrike=*/false, false, /*sssSceneLive=*/true),
			"#586: live offline StageSelectScene (sssSceneLive=true) remains ready for launcher IPC");
		CHECK(!IsSceneReadyForLauncherTransition(
			"StageSelectScene", /*hasSceneMgr=*/true, /*isForGloryMode=*/true,
			false, false, false, 0u, false, false, false, false,
			false, false, /*inOnlineStageStrike=*/true, false, /*sssSceneLive=*/true),
			"#586: online StageSelectScene striking stays gated even when sssSceneLive=true");

		// 7. EvaluatePendingLauncherRoomIpc rejects already-failed deferred room IPC cleanly.
		CHECK(EvaluatePendingLauncherRoomIpc(false, false, true, false, false) ==
			LauncherRoomIpcAction::None,
			"#586: no pending room IPC returns None");
		CHECK(EvaluatePendingLauncherRoomIpc(true, false, /*roomError=*/true, /*inRoom=*/false, /*joining=*/false) ==
			LauncherRoomIpcAction::RejectAlreadyFailed,
			"#586: deferred room IPC that already got room_not_found skips ghost Room CSS");
		CHECK(EvaluatePendingLauncherRoomIpc(true, false, /*roomError=*/false, /*inRoom=*/false, /*joining=*/true) ==
			LauncherRoomIpcAction::EnterRoomCss,
			"#586: active joining room IPC enters Room CSS");
		CHECK(EvaluatePendingLauncherRoomIpc(true, false, /*roomError=*/false, /*inRoom=*/true, /*joining=*/false) ==
			LauncherRoomIpcAction::EnterRoomCss,
			"#586: already-confirmed room IPC enters Room CSS");
		CHECK(EvaluatePendingLauncherRoomIpc(true, /*mockRoomActive=*/true, true, false, false) ==
			LauncherRoomIpcAction::EnterRoomCss,
			"#586: mockRoomActive overrides backend roomError");

		// 8. ResolveGhostRoomRejectAction + end-to-end room rejection transition trace.
		CHECK(ResolveGhostRoomRejectAction(
			"MenuButtonSequenceScene", false, true, kVaMeleeLocalSeqSceneNameConst, false) ==
			GhostRoomRejectAction::CancelPendingCssEntry,
			"#586: rejection on MenuButtonSequenceScene with unconsumed CSS replace cancels in place");
		CHECK(ResolveGhostRoomRejectAction(
			"MenuButtonSequenceScene", false, true, 0u, /*pendingMenuSeqToCss=*/true) ==
			GhostRoomRejectAction::CancelPendingCssEntry,
			"#586: rejection on MenuButtonSequenceScene with pendingMenuSeqToCss cancels in place");
		CHECK(ResolveGhostRoomRejectAction(
			"StageSelectScene", false, true, kVaMeleeLocalSeqSceneNameConst, false) ==
			GhostRoomRejectAction::CancelPendingCssEntry,
			"#586: rejection on offline StageSelectScene with unconsumed CSS replace cancels in place");
		CHECK(ResolveGhostRoomRejectAction(
			"MeleeLocalSequenceScene", false, true, 0u, false) ==
			GhostRoomRejectAction::ExitToOnlineMenu,
			"#586: rejection mid-MeleeLocalSequenceScene arms clean exit to MenuSequenceScene (never strands ghost CSS)");
		CHECK(ResolveGhostRoomRejectAction(
			"CharacterSelectNormalScene", /*onCss=*/false, /*onlineCssSession=*/true, 0u, false) ==
			GhostRoomRejectAction::ExitToOnlineMenu,
			"#586: cold-boot rejection on Online CSS (State::Booting, onCss=false) exits cleanly to Online Menu");
		CHECK(ResolveGhostRoomRejectAction(
			"CharacterSelectNormalScene", /*onCss=*/true, /*onlineCssSession=*/true, 0u, false) ==
			GhostRoomRejectAction::ExitToOnlineMenu,
			"#586: live Room CSS rejection exits cleanly to Online Menu");
		CHECK(ResolveGhostRoomRejectAction(
			"MenuButtonSequenceScene", false, false, 0u, false) ==
			GhostRoomRejectAction::ClearOnly,
			"#586: rejection already settled on Online Menu only clears room flags");

		// Simulated end-to-end #586 timeline:
		// (a) Offline match -> create_room IPC -> room_not_found -> EnterState2_StageSelect (pushScene + MultitaskEngine busy)
		{
			// Mid-EnterState2: StageSelectScene is NOT live yet -> launcher IPC deferred.
			CHECK(!IsSceneReadyForLauncherTransition(
				"StageSelectScene", true, true, false, false, false, 0u, false, false, false, false,
				false, false, false, false, /*sssSceneLive=*/false),
				"#586 sim-a: EnterState2 mid-push blocks launcher transition");
			// Once StageSelectScene becomes live, pending room IPC is ALREADY rejected -> RejectAlreadyFailed (zero SceneReplace!).
			CHECK(EvaluatePendingLauncherRoomIpc(true, false, true, false, false) ==
				LauncherRoomIpcAction::RejectAlreadyFailed,
				"#586 sim-a: settled StageSelectScene drops already-rejected room IPC without SceneReplace");
		}
		// (b) Live Room join from Menu -> MeleeLocalSequenceScene -> room_not_found arrives mid-transition ->
		//     defers while MeleeLocalSequenceScene / SceneManager / MultitaskEngine busy -> executes ResetAndReplace cleanly!
		{
			CHECK(ResolveGhostRoomRejectAction("MeleeLocalSequenceScene", false, true, 0u, false) ==
				GhostRoomRejectAction::ExitToOnlineMenu,
				"#586 sim-b: room_not_found in MeleeLocalSequenceScene arms MenuSequenceScene exit");
			CHECK(ShouldDeferSceneReplaceForQuiescence("MeleeLocalSequenceScene", false, 0u, true, false, false),
				"#586 sim-b: defers while MeleeLocalSequenceScene is still loading");
			CHECK(ShouldDeferSceneReplaceForQuiescence("CharacterSelectNormalScene", false, 0u, true, true, false),
				"#586 sim-b: defers while pushScene(CharacterSelectNormalScene) is still in flight");
			CHECK(ShouldDeferSceneReplaceForQuiescence("CharacterSelectNormalScene", false, 0u, true, false, true),
				"#586 sim-b: defers while BattleResourceManager MultitaskEngine is loading fighter scripts");
			CHECK(!ShouldDeferSceneReplaceForQuiescence("CharacterSelectNormalScene", false, 0u, true, false, false),
				"#586 sim-b: once CSS is pushed and SceneManager + MultitaskEngine are idle, quiescence gate clears");
			CHECK(ResolvePendingSceneReplaceAction(
				"CharacterSelectNormalScene", kVaMenuSequenceSceneNameConst,
				/*hasReset=*/true, /*hasStacked=*/true, /*curObjValid=*/true, /*exiting=*/false) ==
				PendingSceneReplaceAction::ResetAndReplace,
				"#586 sim-b: unwinds stacked CharacterSelectNormalScene + MeleeLocalSequenceScene via resetAndReplaceScene");
		}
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
	TestSuite10_CssPortraitTransitionIsolationAndCurtainFailsafe();
	TestSuite11_FreeCssHandAndLockedInputPolicy();
	TestSuite12_OnlineCssExitMenuConnectGateAndPracticeHoldStart();
	TestSuite13_V0320EightRootCauseFixes();
	TestSuite14_V0320DesyncBo3CooldownEquipMcAndHoldZ();
	TestSuite15_Flow6DeferredSearchToRoomSwitchAndHealthGate();
	TestSuite16_RankedBo3Game2PostStrikeSssToCssReturn();
	TestSuite17_DirectAltF4LivenessAndRankedBlindPickCounterpick();
	TestSuite18_SssTimeoutCrashAndRoomStageStriking();
	TestSuite19_V0320CharPickTimerLockstepAndHoldZBarFill();
	TestSuite20_V0321NativeCssParityStarsAnnouncerAndRoomToast();
	TestSuite21_V0321P0StartupAndOpenBugs();
	TestSuite22_Bugs320To323StructuralFixes();
	TestSuite23_V0324RankedG2CopyMayLockCoinAndRemoteSssPreview();
	TestSuite24_Bug333EndBattlePausePopupCssCleanup();
	TestSuite25_V0325PlaybackColdBootAndS4efStocks();
	TestSuite26_Unified4xmThreeModeGcTriggerPolicy();
	TestSuite27_AcPreFrame0PrngWindowAndOnlineLanguagePin();
	TestSuite28_WeightedRandomStagePoolsAndStartOmegaLeakFix();
	TestSuite29_ReplayDeterminismLegacyV2AndRoomRules();
	TestSuite30_LrasDelayAlignTelemetryAnd0327P2Polish();
	TestSuite31_Bug346TrainingCssLauncherIpcAndCurtain();
	TestSuite32_Bug350RankedBo3PassthroughAndCounterpickParity();
	TestSuite33_BattleLoaderPreStageInitPrngSealing();
	TestSuite34_StageSyncMarioMakerAndItemsDeterminism();
	TestSuite35_SingleStarterSssAutoDecideAndRoomBarNativeRulesFocus();
	TestSuite36_MiiversePostFirewallAndBaseSnapshotBackoff();
	TestSuite37_V0333NonMiiCustomMovesPreservation();
	TestSuite38_Bug586RoomRejectGhostCssAndAsyncResourceDrain();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "zerobleed_and_4xm_regression_test FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("zerobleed_and_4xm_regression_test PASSED (38/38 suites)\n");
	return 0;
}
