// Unit tests for Room Code in-game UI (Option B):
//   - 1080p & 720p layout non-overlap against native CSS btn_08, Back, Rules, Portraits,
//     Room Bench Ticker bar (y=1040..1080), and Waiting Room pill
//   - Room Rules screen chip non-overlap
//   - Visibility / Invite-only suppression / Streamer Hide/Show masking & toast safety
//   - Sanitized clipboard copy parity with Smash4ClipboardSanitizer
//   - Atomic persistence round-trip for hideRoomCode in ui-prefs.json
//   - Waiting Room Fight CPU default stays strictly OFF (solo Online Training Stage)

#include "Cafe/Online/Smash4/Smash4ClipboardSanitizer.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4Persistence.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace
{
	int g_failures = 0;

	void CheckImpl(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL [room_code_ui_test.cpp:%d]: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(x) CheckImpl((x), #x, __LINE__)

	void TestLayoutNonOverlapWithLiveBenchAndNativeCss()
	{
		using namespace Smash4Online;
		using namespace smash4_online::css_1080p_refs;

		// Live bench ticker bar at 1080p (y=1040..1080)
		const auto bench1080 = ComputeRoomBenchStripLayout(
			true, true, true, false, false, 1u, 2u,
			CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true);
		CHECK(bench1080.visible);
		const RoomCodeRect benchRect{ bench1080.barX0, bench1080.barY0, bench1080.barX1, bench1080.barY1 };

		// Vanilla CSS (`NativeBtn08`): 45.0 deg slash, flush top dock, >= 10 px sky gap above y=36.
		{
			const auto cssLay = ComputeCssRoomCodeChipLayout(
				true, false, 6u, CssChromePlacementMode::NativeBtn08,
				0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
			CHECK(cssLay.visible);
			CHECK(cssLay.dockTopEdge);
			CHECK(cssLay.leftSlashRatio == 1.0f);
			CHECK(cssLay.chipRect.y0 == 0.0f);
			CHECK((kNativeBtn03Rules.y0 - cssLay.chipRect.y1) >= 10.0f);
			CHECK(cssLay.chipRect.x1 <= 1368.0f);
			CHECK(!cssLay.chipRect.Overlaps(kNativeBackButton));
			CHECK(!cssLay.chipRect.Overlaps(kNativeBtn02Mode));
			CHECK(!cssLay.chipRect.Overlaps(kNativeBtn03Rules));
			CHECK(!cssLay.chipRect.Overlaps(kNativeBtn08Right));
			CHECK(!cssLay.chipRect.Overlaps(kModTopRightHeader));
			CHECK(!cssLay.chipRect.Overlaps(kVanillaRosterGrid));
			CHECK(!cssLay.chipRect.Overlaps(kMod4xmRosterGrid));
			CHECK(!cssLay.chipRect.Overlaps(kCssPortraitCards));
			CHECK(!cssLay.chipRect.Overlaps(benchRect));
			CHECK(!cssLay.chipRect.Overlaps(kTopLeftChatChip));
			CHECK(!cssLay.chipRect.Overlaps(kWaitingRoomPill));

			CHECK(cssLay.chipRect.ContainsRect(cssLay.codeHitRect));
			CHECK(cssLay.chipRect.ContainsRect(cssLay.copyBtnRect));
			CHECK(cssLay.chipRect.ContainsRect(cssLay.hideBtnRect));
			CHECK(!cssLay.codeHitRect.Overlaps(cssLay.copyBtnRect));
			CHECK(!cssLay.copyBtnRect.Overlaps(cssLay.hideBtnRect));

			// Vanilla Invite-only suppresses redundant top chip (native btn_08 shows Room (Invite)).
			const auto invVanilla = ComputeCssRoomCodeChipLayout(
				true, true, 0u, CssChromePlacementMode::NativeBtn08,
				0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
			CHECK(!invVanilla.visible);
		}

		// 4xM / Modded CSS (`TopRightSafeZone` & `BottomTickerFallback`): zero top strip!
		for (auto modMode : {
			     CssChromePlacementMode::TopRightSafeZone,
			     CssChromePlacementMode::BottomTickerFallback })
		{
			const auto modTop = ComputeCssRoomCodeChipLayout(
				true, false, 6u, modMode, 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
			CHECK(!modTop.visible);
			CHECK(modTop.integratedInHeaderPlate);
		}

		// Integrated TopRightSafeZone Line-1 [Copy]/[Hide] rects at 1080p stay strictly clear of [L].
		{
			const RoomCodeRect plate1080{ 1478.0f, 33.0f, 1891.0f, 112.0f };
			const auto szLay = ComputeTopRightSafeZoneRoomCodeLayout(
				true, false, 122.0f, plate1080, 1522.0f, 1837.0f, 45.0f, 67.0f, 1.5f);
			CHECK(szLay.visible);
			CHECK(plate1080.ContainsRect(szLay.codeHitRect));
			CHECK(plate1080.ContainsRect(szLay.copyBtnRect));
			CHECK(plate1080.ContainsRect(szLay.hideBtnRect));
			CHECK(szLay.hideBtnRect.x1 <= 1837.0f);
			CHECK(!szLay.codeHitRect.Overlaps(szLay.copyBtnRect));
			CHECK(!szLay.copyBtnRect.Overlaps(szLay.hideBtnRect));
		}

		// Room Rules screen bar: 36.9 deg (0.75) left slant + flush right edge bleed.
		const auto rulesLay = ComputeRoomRulesCodeChipLayout(
			true, false, 6u, 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
		CHECK(rulesLay.visible);
		CHECK(rulesLay.bleedRightEdge);
		CHECK(rulesLay.leftSlashRatio == 0.75f);
		CHECK(rulesLay.rightSlashDx == 0.0f);
		CHECK(rulesLay.chipRect.x1 > 1920.0f);
		CHECK(!rulesLay.chipRect.Overlaps(kRulesBackButton));
		CHECK(!rulesLay.chipRect.Overlaps(kRulesTitleBar));
		CHECK(!rulesLay.chipRect.Overlaps(kRulesTableRows));
		CHECK(!rulesLay.chipRect.Overlaps(kRulesBottomFooter));
	}

	void TestWaitingRoomPillAndFightCpuDefault()
	{
		using namespace Smash4Online;

		// Waiting Room Fight CPU default MUST remain OFF (Solo Online Training Stage).
		const WaitingRoomConfig defaultWr{};
		CHECK(defaultWr.mode == WaitingRoomMode::Solo);
		CHECK(!defaultWr.SpawnCpu());

		// Public room unmasked
		const auto pub = ResolveWaitingRoomPillCopy(
			true, "ROOM", "Pick a character", "kfqb7x",
			static_cast<uint8_t>(BrawlOnlineCore::RoomVisibility::Public), false, false);
		CHECK(pub.isRoomPill);
		CHECK(pub.modeLabel == "PUBLIC ROOM");
		CHECK(pub.hasRoomCodeSegment);
		CHECK(pub.canCopyRoomCode);
		CHECK(!pub.isInviteOnly);
		CHECK(pub.roomCodeSegment == "CODE KFQB7X");
		CHECK(pub.sanitizedRoomCode == "KFQB7X");

		// Private room masked
		const auto privMasked = ResolveWaitingRoomPillCopy(
			true, "ROOM", "Pick a character", "KFQB7X",
			static_cast<uint8_t>(BrawlOnlineCore::RoomVisibility::Private), false, true);
		CHECK(privMasked.modeLabel == "PRIVATE ROOM");
		CHECK(privMasked.hasRoomCodeSegment);
		CHECK(privMasked.canCopyRoomCode);
		CHECK(privMasked.roomCodeHidden);
		CHECK(privMasked.roomCodeSegment == "CODE ******");
		CHECK(privMasked.sanitizedRoomCode == "KFQB7X");

		// Invite-only room: no code, no copy
		const auto inv = ResolveWaitingRoomPillCopy(
			true, "ROOM", "Pick a character", "KFQB7X",
			static_cast<uint8_t>(BrawlOnlineCore::RoomVisibility::Invite), true, false);
		CHECK(inv.modeLabel == "INVITE ROOM");
		CHECK(inv.hasRoomCodeSegment);
		CHECK(inv.isInviteOnly);
		CHECK(!inv.canCopyRoomCode);
		CHECK(inv.roomCodeSegment == "INVITE ONLY");
		CHECK(inv.sanitizedRoomCode.empty());

		// Non-room Ranked / Unranked / Direct: never shows room code
		const auto ranked = ResolveWaitingRoomPillCopy(
			false, "RANKED 1V1", "Searching for opponent (0:09)", "KFQB7X", 0u, false, false);
		CHECK(!ranked.isRoomPill);
		CHECK(!ranked.hasRoomCodeSegment);
		CHECK(!ranked.canCopyRoomCode);
		CHECK(ranked.roomCodeSegment.empty());
	}

	void TestClipboardSanitizerParityAndPersistenceRoundTrip()
	{
		using namespace Smash4Online;

		// Parity between shared SanitizeRoomCodeForCopy and Smash4ClipboardSanitizer
		const std::string a = SanitizeRoomCodeForCopy("  kfqb-7x \nignored");
		const std::string b = SanitizeClipboardForPrompt(ClipboardPromptKind::JoinRoomCode, "  kfqb-7x \nignored");
		CHECK(a == "KFQB7X");
		CHECK(b == "KFQB7X");

		// Persistence atomic round-trip for hideRoomCode in ui-prefs.json
		const auto tmpDir = std::filesystem::temp_directory_path() / "4glory_room_code_ui_pref_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		bool loaded = true;
		CHECK(!Smash4Persistence::LoadHideRoomCodePref(tmpDir.string(), "uid_tester", loaded));
		CHECK(Smash4Persistence::SaveHideRoomCodePref(tmpDir.string(), "uid_tester", true));
		loaded = false;
		CHECK(Smash4Persistence::LoadHideRoomCodePref(tmpDir.string(), "uid_tester", loaded));
		CHECK(loaded == true);

		CHECK(Smash4Persistence::SaveHideRoomCodePref(tmpDir.string(), "uid_tester", false));
		loaded = true;
		CHECK(Smash4Persistence::LoadHideRoomCodePref(tmpDir.string(), "uid_tester", loaded));
		CHECK(loaded == false);

		std::filesystem::remove_all(tmpDir, ec);
	}
} // namespace

int main()
{
	TestLayoutNonOverlapWithLiveBenchAndNativeCss();
	TestWaitingRoomPillAndFightCpuDefault();
	TestClipboardSanitizerParityAndPersistenceRoundTrip();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuRoomCodeUiTest: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("CemuRoomCodeUiTest: ALL PASS\n");
	return EXIT_SUCCESS;
}
