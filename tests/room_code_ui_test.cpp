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

#include <cmath>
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

	void TestCopyFeedbackSuppressesRedundantToastWhenInlineVisible()
	{
		using namespace Smash4Online;

		// (a) Waiting Room banner & visible Room Code chip: clicking Copy flips inline green
		// "[Copied!]" button without emitting a duplicate overlapping transient toast.
		for (auto surface : {
			     RoomCodeSurface::WaitingRoom,
			     RoomCodeSurface::CssHeader,
			     RoomCodeSurface::RoomRules })
		{
			const auto disp = ResolveRoomCodeDisplayState(
				surface, true, true, true, false, false,
				"WCQR3A", RoomCodeVisibility::Public, false, false, false);
			CHECK(disp.visible);
			CHECK(disp.canCopy);

			const bool inlineVis = IsInlineRoomCodeCopyButtonVisible(
				surface, disp.visible, disp.isInviteOnly, disp.canCopy,
				/*modalOrChatOpen=*/false, /*quickChatOpen=*/false,
				CssChromePlacementMode::NativeBtn08, /*hasCssHeaderLine1=*/true);
			CHECK(inlineVis);

			const auto plan = ResolveRoomCodeCopyFeedback(disp, inlineVis);
			CHECK(plan.shouldCopyClipboard);
			CHECK(plan.activateInlineCopiedFlash);
			CHECK(!plan.emitToast);
			CHECK(plan.toastText.empty());
		}

		// (b) Ctrl+C when inline "[Copied!]" button is hidden (e.g. Quick Chat covering CSS/Rules
		// chip, or TopRightSafeZone with empty header line 1) still emits a clean fallback toast,
		// and streamer Hide mode never leaks the raw code in the toast.
		{
			const auto dispVisibleCode = ResolveRoomCodeDisplayState(
				RoomCodeSurface::CssHeader, true, true, true, false, false,
				"WCQR3A", RoomCodeVisibility::Public, false, false, false);
			const bool inlineHiddenByQuickChat = IsInlineRoomCodeCopyButtonVisible(
				RoomCodeSurface::CssHeader, dispVisibleCode.visible, dispVisibleCode.isInviteOnly,
				dispVisibleCode.canCopy, /*modalOrChatOpen=*/true, /*quickChatOpen=*/true,
				CssChromePlacementMode::NativeBtn08, /*hasCssHeaderLine1=*/true);
			CHECK(!inlineHiddenByQuickChat);
			const auto plan = ResolveRoomCodeCopyFeedback(dispVisibleCode, inlineHiddenByQuickChat);
			CHECK(plan.shouldCopyClipboard);
			CHECK(plan.activateInlineCopiedFlash);
			CHECK(plan.emitToast);
			CHECK(plan.toastText == "Copied room code WCQR3A");

			const bool inlineHiddenInRules = IsInlineRoomCodeCopyButtonVisible(
				RoomCodeSurface::RoomRules, dispVisibleCode.visible, dispVisibleCode.isInviteOnly,
				dispVisibleCode.canCopy, /*modalOrChatOpen=*/true, /*quickChatOpen=*/true,
				CssChromePlacementMode::NativeBtn08, /*hasCssHeaderLine1=*/true);
			CHECK(!inlineHiddenInRules);

			const bool inlineHiddenEmptyModHeader = IsInlineRoomCodeCopyButtonVisible(
				RoomCodeSurface::CssHeader, dispVisibleCode.visible, dispVisibleCode.isInviteOnly,
				dispVisibleCode.canCopy, /*modalOrChatOpen=*/false, /*quickChatOpen=*/false,
				CssChromePlacementMode::TopRightSafeZone, /*hasCssHeaderLine1=*/false);
			CHECK(!inlineHiddenEmptyModHeader);

			// Hidden/streamer mode: fallback toast must never leak the raw code.
			const auto dispMasked = ResolveRoomCodeDisplayState(
				RoomCodeSurface::CssHeader, true, true, true, false, false,
				"WCQR3A", RoomCodeVisibility::Private, false, /*hideRoomCode=*/true, false);
			const auto maskedPlan = ResolveRoomCodeCopyFeedback(dispMasked, /*inlineCopiedButtonVisible=*/false);
			CHECK(maskedPlan.shouldCopyClipboard);
			CHECK(maskedPlan.activateInlineCopiedFlash);
			CHECK(maskedPlan.emitToast);
			CHECK(maskedPlan.toastText == "Room code copied");
			CHECK(maskedPlan.toastText.find("WCQR3A") == std::string::npos);
		}

		// (c) Invite-only room has no copyable code or inline button -> emits invite-only toast.
		{
			const auto invDisp = ResolveRoomCodeDisplayState(
				RoomCodeSurface::WaitingRoom, true, true, true, false, false,
				"WCQR3A", RoomCodeVisibility::Invite, true, false, false);
			const bool inlineVis = IsInlineRoomCodeCopyButtonVisible(
				RoomCodeSurface::WaitingRoom, invDisp.visible, invDisp.isInviteOnly,
				invDisp.canCopy, false, false, CssChromePlacementMode::NativeBtn08, true);
			CHECK(!inlineVis);
			const auto invPlan = ResolveRoomCodeCopyFeedback(invDisp, inlineVis);
			CHECK(!invPlan.shouldCopyClipboard);
			CHECK(!invPlan.activateInlineCopiedFlash);
			CHECK(invPlan.emitToast);
			CHECK(!invPlan.toastText.empty());
		}
	}

	void TestTransientToastStacksCompactlyBelowWaitingRoomBanner()
	{
		using namespace Smash4Online;

		struct ViewportCase
		{
			float gy;
			float gw;
			float gh;
			float sc;
		};
		const ViewportCase cases[] = {
			{ 0.0f,  1280.0f,  720.0f, 1.0f },
			{ 0.0f,  1920.0f, 1080.0f, 1.5f },
			{ 0.0f,  2560.0f, 1440.0f, 2.0f },
			{ 0.0f,  3840.0f, 2160.0f, 3.0f },
			{ 40.0f, 1778.0f, 1000.0f, 1000.0f / 720.0f },
		};

		for (const auto& vc : cases)
		{
			const auto banner = ComputeWaitingRoomBannerVerticalBand(true, vc.gy, vc.gh, vc.sc);
			CHECK(banner.active);
			CHECK(banner.bottomY > banner.topY);

			const auto normalTopToast = ComputeTransientToastLayout(
				/*onOnlineCss=*/false, /*inPracticeQueue=*/false, vc.gy, vc.gw, vc.gh, vc.sc);
			CHECK(!normalTopToast.compactBelowWaitingBanner);
			CHECK(normalTopToast.topY == banner.topY); // Same top anchor when no banner is present

			const auto waitingToast = ComputeTransientToastLayout(
				/*onOnlineCss=*/false, /*inPracticeQueue=*/true, vc.gy, vc.gw, vc.gh, vc.sc);
			CHECK(waitingToast.compactBelowWaitingBanner);
			const float expectedGap = std::round(8.0f * vc.sc);
			CHECK(waitingToast.bannerBottomY == banner.bottomY);
			CHECK(waitingToast.minBannerGap == expectedGap);
			CHECK(waitingToast.topY >= banner.bottomY + expectedGap);
			CHECK(waitingToast.bottomY > waitingToast.topY);

			// Compact (~0.85x) tighter pill than normal toast.
			CHECK(waitingToast.fontSize < normalTopToast.fontSize);
			CHECK(waitingToast.height < normalTopToast.height);
			CHECK(waitingToast.padX < normalTopToast.padX);

			// Zero bounding-box overlap between the Waiting Room banner and the stacked toast.
			const RoomCodeRect bannerRect{ 380.0f, banner.topY, 1540.0f, banner.bottomY };
			const RoomCodeRect toastRect{ 700.0f, waitingToast.topY, 1220.0f, waitingToast.bottomY };
			CHECK(!toastRect.Overlaps(bannerRect));

			// Even if onOnlineCss were set simultaneously, active Waiting Room banner still wins.
			const auto waitingWithCssFlag = ComputeTransientToastLayout(
				/*onOnlineCss=*/true, /*inPracticeQueue=*/true, vc.gy, vc.gw, vc.gh, vc.sc);
			CHECK(waitingWithCssFlag.compactBelowWaitingBanner);
			CHECK(waitingWithCssFlag.topY >= banner.bottomY + expectedGap);

			// Outside Waiting Room on CSS: anchors cleanly in the lower open CSS band (~0.805).
			const auto cssToast = ComputeTransientToastLayout(
				/*onOnlineCss=*/true, /*inPracticeQueue=*/false, vc.gy, vc.gw, vc.gh, vc.sc);
			CHECK(!cssToast.compactBelowWaitingBanner);
			CHECK(cssToast.topY == std::round(vc.gy + 0.805f * vc.gh));
		}

		// Inactive Waiting Room banner reports active=false.
		const auto inactiveBanner = ComputeWaitingRoomBannerVerticalBand(false, 0.0f, 1080.0f, 1.5f);
		CHECK(!inactiveBanner.active);
		CHECK(inactiveBanner.height == 0.0f);
	}
} // namespace

int main()
{
	TestLayoutNonOverlapWithLiveBenchAndNativeCss();
	TestWaitingRoomPillAndFightCpuDefault();
	TestClipboardSanitizerParityAndPersistenceRoundTrip();
	TestCopyFeedbackSuppressesRedundantToastWhenInlineVisible();
	TestTransientToastStacksCompactlyBelowWaitingRoomBanner();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuRoomCodeUiTest: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("CemuRoomCodeUiTest: ALL PASS\n");
	return EXIT_SUCCESS;
}
