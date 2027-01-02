// SPDX-License-Identifier: GPL-2.0-or-later
// Headless ImGui regression test for ForGloryOnline::OnlineChatUi.
// Verifies:
//   1. ImGui::FindWindowByName("###OnlineChat") resolves the Chat (T) window.
//   2. Single click on the title-bar collapse triangle collapses the window and
//      keeps it collapsed on subsequent frames (no ImGui 1.89.5 SetNextWindowCollapsed
//      + WantCollapseToggle double-toggle).
//   3. Single click on the collapsed pill arrow expands the window back open and
//      keeps it expanded on subsequent frames.
//   4. Hotkey Activate() (T) from collapsed peeks open, clears stray input chars,
//      acquires typing / blockKeyboardFn(true), and Esc cleanly releases typing
//      and folds back to the collapsed pill.
//   5. Clicking collapse while actively typing collapses and releases typing.
//   6. Clicking inside the chat message area (outside ##input) never captures typing.
//   7. Empty Enter exits typing; non-empty Enter calls sendFn and Esc exits typing.
//   8. Simultaneous WantCollapseToggle + programmatic override (SetForceOpen / Activate)
//      never inverts the requested state.
//   9. Esc during refocusFrames immediately cancels refocus and releases typing.

#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/Smash4/Smash4ClipboardSanitizer.h"
#include "imgui/imgui_extension.h"
#include "imgui/imgui_cjk_fallback.h"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using uint8 = uint8_t;
using uint32 = uint32_t;
#ifndef cemu_assert_debug
#define cemu_assert_debug(x) ((void)(x))
#endif
#include "util/helpers/StringBuf.h"

// Stub for ForGloryOnlineChatUi.cpp's font cache lookup (configurable per test).
static ImFont* g_stubPrecachedFont = nullptr;
ImFont* ImGui_GetFont(float)
{
	return g_stubPrecachedFont;
}

namespace
{
	constexpr const char* kChatWindowId = "###OnlineChat";

#define CHAT_CHECK(cond)                                                                         \
	do                                                                                           \
	{                                                                                            \
		if (!(cond))                                                                             \
		{                                                                                        \
			std::fprintf(stderr, "CHAT_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			std::exit(1);                                                                        \
		}                                                                                        \
	} while (0)

	struct Harness
	{
		ImGuiContext* ctx = nullptr;
		std::filesystem::path tempDir;
		ForGloryOnline::OnlineChatUi::FrameInput frame{};
		bool keyboardBlocked = false;
		std::vector<std::string> sentMessages;

		Harness()
		{
			tempDir = std::filesystem::temp_directory_path() / "forglory_chat_ui_test";
			std::error_code ec;
			std::filesystem::remove_all(tempDir, ec);
			std::filesystem::create_directories(tempDir, ec);

			ctx = ImGui::CreateContext();
			ImGui::SetCurrentContext(ctx);
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			io.DeltaTime = 1.0f / 60.0f;
			unsigned char* pixels = nullptr;
			int w = 0;
			int h = 0;
			io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(tempDir);

			frame.active = true;
			frame.onCss = true;
			frame.safeX = 0.0f;
			frame.safeY = 0.0f;
			frame.safeW = 1920.0f;
			frame.safeH = 1080.0f;
			frame.scale = 1.0f;
			frame.fallbackFont = io.Fonts->Fonts[0];
			frame.members.push_back({ "me", "Clark", "CLRK#111", true, true, false, 0 });
			frame.members.push_back({ "opp", "Opponent", "OPP#222", false, true, false, 1 });
			frame.lines.push_back({ 1, 0, "opp", "Opponent", "ggs", 1 });
			frame.sendFn = [this](const std::string& msg) {
				sentMessages.push_back(msg);
				return true;
			};
			frame.blockKeyboardFn = [this](bool blocked) {
				keyboardBlocked = blocked;
			};
		}

		~Harness()
		{
			ForGloryOnline::OnlineChatUi::Reset();
			if (ctx)
				ImGui::DestroyContext(ctx);
			std::error_code ec;
			std::filesystem::remove_all(tempDir, ec);
		}

		void StepFrame(ImVec2 mousePos = ImVec2(-FLT_MAX, -FLT_MAX), bool mouseDown = false)
		{
			ImGuiIO& io = ImGui::GetIO();
			io.DeltaTime = 1.0f / 60.0f;
			io.MousePos = mousePos;
			io.MouseDown[0] = mouseDown;
			ImGui::NewFrame();
			ForGloryOnline::OnlineChatUi::Display(frame);
			ImGui::EndFrame();
		}

		ImGuiWindow* ChatWindow() const
		{
			return ImGui::FindWindowByName(kChatWindowId);
		}

		// Compute the exact center of the title-bar CollapseButton in ImGui 1.89.5
		// (see imgui.cpp RenderWindowTitleBarContents: collapse_button_pos.x = title_bar_rect.Min.x,
		//  bb = [pos, pos + FontSize + FramePadding * 2]).
		ImVec2 CollapseButtonCenter(const ImGuiWindow* win) const
		{
			CHAT_CHECK(win != nullptr);
			const ImRect bar = win->TitleBarRect();
			const float padX = std::round(6.0f * frame.scale);
			const float fontSize = win->CalcFontSize();
			const float btnW = fontSize + 2.0f * padX;
			return ImVec2(bar.Min.x + btnW * 0.5f, (bar.Min.y + bar.Max.y) * 0.5f);
		}

		void ClickAt(ImVec2 pos)
		{
			// Hover -> Press -> Release (standard ImGui ButtonBehavior click lifecycle).
			StepFrame(pos, false);
			StepFrame(pos, true);
			StepFrame(pos, false);
		}
	};

	void TestCollapseAndExpandByTriangleClick()
	{
		Harness h;
		h.StepFrame();
		h.StepFrame();

		// Fresh profile (no saved chat-ui.ini) starts collapsed as compact top-left "> Chat (T)" pill.
		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr);
		CHAT_CHECK(win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		// 1. Click expand triangle on collapsed pill -> expands and STAYS expanded at top-left.
		const ImVec2 expandBtn = h.CollapseButtonCenter(win);
		h.ClickAt(expandBtn);
		CHAT_CHECK(win->WantCollapseToggle);

		h.StepFrame();
		CHAT_CHECK(!win->Collapsed);
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		for (int i = 0; i < 4; ++i)
		{
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
		}

		// 2. Click collapse triangle while open -> collapses and STAYS collapsed (no 1.89.5 double-toggle).
		for (int i = 0; i < 30; ++i)
			h.StepFrame();
		const ImVec2 collapseBtn = h.CollapseButtonCenter(win);
		h.ClickAt(collapseBtn);
		CHAT_CHECK(win->WantCollapseToggle);

		h.StepFrame();
		CHAT_CHECK(win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		for (int i = 0; i < 4; ++i)
		{
			h.StepFrame();
			CHAT_CHECK(win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		}

		std::printf("[PASS] TestCollapseAndExpandByTriangleClick\n");
	}

	void TestActivatePeekAndEscapeFoldBack()
	{
		Harness h;
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::SetForceOpen(false);
		h.StepFrame();
		h.StepFrame();

		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr && win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());

		// Trigger T hotkey (with a stray 't' character queued) -> must peek open without typing 't'.
		ImGui::GetIO().AddInputCharacter('t');
		ForGloryOnline::OnlineChatUi::Activate();
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(!win->Collapsed);
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(h.keyboardBlocked);

		// Press Esc down, then release Esc -> must stop typing and fold back to pill.
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
		h.StepFrame();
		h.StepFrame();

		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);
		CHAT_CHECK(win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());

		std::printf("[PASS] TestActivatePeekAndEscapeFoldBack\n");
	}

	void TestCollapseWhileTypingReleasesKeyboard()
	{
		Harness h;
		h.StepFrame();
		h.StepFrame();

		ForGloryOnline::OnlineChatUi::Activate();
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(h.keyboardBlocked);

		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr && !win->Collapsed);
		h.ClickAt(h.CollapseButtonCenter(win));
		h.StepFrame();

		CHAT_CHECK(win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		std::printf("[PASS] TestCollapseWhileTypingReleasesKeyboard\n");
	}

	void TestClickMessageAreaDoesNotCaptureTyping()
	{
		Harness h;
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();

		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr && !win->Collapsed);
		const ImVec2 midMsgArea(win->Pos.x + win->Size.x * 0.5f, win->Pos.y + win->Size.y * 0.5f);
		h.ClickAt(midMsgArea);
		h.StepFrame();

		CHAT_CHECK(!win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		std::printf("[PASS] TestClickMessageAreaDoesNotCaptureTyping\n");
	}

	void TestEnterEmptyAndSendFlow()
	{
		Harness h;
		h.StepFrame();
		h.StepFrame();

		// Empty Enter exits typing.
		ForGloryOnline::OnlineChatUi::Activate();
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::IsTyping());

		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
		h.StepFrame();
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);
		CHAT_CHECK(h.sentMessages.empty());

		// Non-empty Enter sends message, keeps typing, then Esc exits typing.
		ForGloryOnline::OnlineChatUi::Activate();
		h.StepFrame();
		h.StepFrame();
		ImGui::GetIO().AddInputCharacter('g');
		ImGui::GetIO().AddInputCharacter('g');
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
		h.StepFrame();
		CHAT_CHECK(h.sentMessages.size() == 1u);
		CHAT_CHECK(h.sentMessages[0] == "gg");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::IsTyping());

		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
		h.StepFrame();
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		std::printf("[PASS] TestEnterEmptyAndSendFlow\n");
	}

	void TestSimultaneousToggleAndProgrammaticOverride()
	{
		Harness h;
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();

		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr && !win->Collapsed);

		// Simulate WantCollapseToggle + SetForceOpen(false) on the same frame -> must collapse.
		win->WantCollapseToggle = true;
		ForGloryOnline::OnlineChatUi::SetForceOpen(false);
		h.StepFrame();
		CHAT_CHECK(win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());

		// Simulate WantCollapseToggle + Activate() on the same frame -> must open.
		win->WantCollapseToggle = true;
		ForGloryOnline::OnlineChatUi::Activate();
		h.StepFrame();
		CHAT_CHECK(!win->Collapsed);
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

		std::printf("[PASS] TestSimultaneousToggleAndProgrammaticOverride\n");
	}

	void TestEscapeDuringRefocusWindow()
	{
		Harness h;
		h.StepFrame();
		h.StepFrame();

		// Activate and immediately press Esc on the very next frame.
		ForGloryOnline::OnlineChatUi::Activate();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
		h.StepFrame();
		h.StepFrame();

		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		std::printf("[PASS] TestEscapeDuringRefocusWindow\n");
	}

	void TestBrawlOnlineFontScaleAndRenderedRect()
	{
		// Exact BrawlOnline OnlineChatUI.cpp scale: 13.0px at 720p, ~14.7px at 1080p,
		// ~16.0px at 1440p; above 1440p (e.g. 4K where Cemu reports dpiScale = 1.0), scales
		// effective DPI with max(dpi, safeH / 1080) for ~29.4px (2x 1080p proportion).
		const float px720 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(720.0f, 1.0f, 100);
		const float px1080 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1080.0f, 1.0f, 100);
		const float px1440 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1440.0f, 1.0f, 100);
		const float px4k = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(2160.0f, 1.0f, 100);
		const float px4kDpi2 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(2160.0f, 2.0f, 100);
		const float px4kDpi25 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(2160.0f, 2.5f, 100);
		CHAT_CHECK(std::fabs(px720 - 13.0f) < 0.05f);
		CHAT_CHECK(px1080 > 14.4f && px1080 < 15.0f);
		CHAT_CHECK(px1440 > 15.7f && px1440 < 16.3f);
		CHAT_CHECK(std::fabs(px4k - (2.0f * px1080)) < 0.05f);
		CHAT_CHECK(px4k > 28.8f && px4k < 30.0f);
		CHAT_CHECK(std::fabs(px4k - px4kDpi2) < 0.05f);
		CHAT_CHECK(px4kDpi25 > px4k + 2.0f);

		// Hostile float safety (NaN / Inf / negative / zero).
		const float pxNan = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(
			std::numeric_limits<float>::quiet_NaN(), -1.0f, 100);
		CHAT_CHECK(std::isfinite(pxNan) && pxNan >= 12.0f && pxNan <= 18.0f);

		// Fresh profile starts collapsed as BrawlOnline top-left pill (8px margin, standard height).
		Harness h;
		h.StepFrame();
		h.StepFrame();
		bool vis = false, collapsed = false;
		float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f);
		CHAT_CHECK(y0 >= 7.0f && y0 <= 9.0f);
		CHAT_CHECK(x1 > x0 && y1 > y0 && (y1 - y0) < 48.0f);

		// Explicit expand opens cleanly at TOP-LEFT (never jumping to bottom-right).
		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && !collapsed);
		CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f);
		CHAT_CHECK(y0 >= 7.0f && y0 <= 9.0f);
		CHAT_CHECK(x1 > x0 + 100.0f && x1 < 1920.0f * 0.45f);
		CHAT_CHECK(y1 > y0 + 50.0f && y1 < 1080.0f * 0.45f);

		// Explicit collapse on CSS folds cleanly back to BrawlOnline top-left pill.
		ForGloryOnline::OnlineChatUi::SetForceOpen(false);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f);
		CHAT_CHECK(y0 >= 7.0f && y0 <= 9.0f);
		CHAT_CHECK(x1 > x0 && y1 > y0 && (y1 - y0) < 48.0f);

		// Locked 2026-12-23 top-left vertical stack: minimal Ping sits at top-left, and collapsed
		// "> Chat (T)" sits cleanly BELOW Ping left-aligned (zero overlap!).
		h.frame.onCss = false;
		h.frame.inMatch = true;
		const float pingH = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(1080.0f, 1.0f);
		const float chatOffset = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(1080.0f, 1.0f);
		CHAT_CHECK(pingH >= 18.0f && pingH < 36.0f);
		CHAT_CHECK(chatOffset >= pingH + 7.0f);
		const float pingY0 = 8.0f;
		const float pingY1 = pingY0 + pingH;
		h.frame.topLeftBoxRightPx = 0.0f;
		h.frame.topOffsetPx = chatOffset;
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f);         // Left-aligned with top-left Ping box!
		CHAT_CHECK(y0 >= pingY1 + 7.0f);              // Cleanly stacked BELOW Ping (zero overlap!)
		CHAT_CHECK((y1 - y0) >= pingH - 2.0f && (y1 - y0) <= pingH + 3.0f); // Crisp matching height!

		// Expanded Chat also opens cleanly below the top-left Ping box so Ping stays unobstructed.
		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && !collapsed);
		CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f);
		CHAT_CHECK(x1 > x0 + 100.0f && y0 >= pingY1 + 7.0f && y1 > y0 + 50.0f);
		CHAT_CHECK(x1 < 1920.0f * 0.45f);

		std::printf("[PASS] TestBrawlOnlineFontScaleAndRenderedRect\n");
	}

	void WriteIniWindowLine(const std::filesystem::path& dir, const std::string& windowValue);

	// Regression for Flow 27 R2 microscopic "> Chat (T)" bug:
	// Frame 1 falls back to a large 28px Smash4Theme font before ImGui_GetFont(15) finishes precaching;
	// Frame 2+ switches to the 15px precached font. Collapsed title-bar font size MUST match target
	// ComputeChatFontPx() on BOTH Frame 1 and Frame 2+ at both 720p and 1080p (never stuck at 0.55x!).
	void TestCollapsedTitleBarFontScalingAcrossFontSwap()
	{
		for (const auto& [resW, resH] : std::array<std::pair<float, float>, 2>{ { { 1280.0f, 720.0f }, { 1920.0f, 1080.0f } } })
		{
			Harness h;
			// Pre-seed a saved collapsed preference so Frame 1 renders the collapsed title bar
			// directly (SetForceOpen(false) is intentionally a no-op when !IsShown()).
			WriteIniWindowLine(h.tempDir, "4 0 0 2000 2000 1 0");
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(h.tempDir);

			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(resW, resH);
			h.frame.safeW = resW;
			h.frame.safeH = resH;
			h.frame.scale = 1.0f;
			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.frame.topLeftBoxRightPx = 0.0f;
			h.frame.topOffsetPx = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(resH, 1.0f);

			const float expectedPx = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(resH, 1.0f, 100);
			ImFontConfig cfg28{};
			cfg28.SizePixels = 28.0f;
			ImFont* font28 = io.Fonts->AddFontDefault(&cfg28);
			ImFontConfig cfgExact{};
			cfgExact.SizePixels = std::round(expectedPx);
			ImFont* fontExact = io.Fonts->AddFontDefault(&cfgExact);
			unsigned char* pixels = nullptr;
			int aw = 0, ah = 0;
			io.Fonts->Build();
			io.Fonts->GetTexDataAsRGBA32(&pixels, &aw, &ah);

			// Frame 1: ImGui_GetFont returns nullptr -> falls back to 28px font.
			g_stubPrecachedFont = nullptr;
			h.frame.fallbackFont = font28;
			h.StepFrame();
			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);
			CHAT_CHECK(std::fabs(win->FontWindowScale - 1.0f) < 0.001f);
			CHAT_CHECK(std::fabs(font28->Scale - 1.0f) < 0.001f); // Scale cleanly restored after Display()!
			bool vis = false, collapsed = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && collapsed);
			const float expectedH = expectedPx + 8.0f;
			CHAT_CHECK(std::fabs((y1 - y0) - expectedH) < 2.0f);
			CHAT_CHECK((x1 - x0) >= 65.0f);

			// Frame 2+: ImGui_GetFont returns the exact precached font -> MUST NOT stay stuck at 0.55x!
			g_stubPrecachedFont = fontExact;
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(win->Collapsed);
			CHAT_CHECK(std::fabs(win->FontWindowScale - 1.0f) < 0.001f);
			CHAT_CHECK(std::fabs(fontExact->Scale - 1.0f) < 0.001f);
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && collapsed);
			CHAT_CHECK(std::fabs((y1 - y0) - expectedH) < 2.0f);
			CHAT_CHECK((x1 - x0) >= 65.0f);
			const float pingY1 = 8.0f + ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(resH, 1.0f);
			CHAT_CHECK(y0 >= pingY1 + 7.0f);

			g_stubPrecachedFont = nullptr;
		}
		std::printf("[PASS] TestCollapsedTitleBarFontScalingAcrossFontSwap\n");
	}

	void TestPerSessionCollapsePersistenceUnreadBadgeAndDisableChat()
	{
		Harness h;
		h.StepFrame();
		h.StepFrame();

		// 1. User expands, then explicitly collapses chat -> persists across match/CSS/group transitions!
		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();
		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr && !win->Collapsed);

		// Simulate user clicking collapse triangle while open.
		win->WantCollapseToggle = true;
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(win->Collapsed);

		// Simulate match end (active=false), CSS return, Stage Select, and Match 2 (new groupNumber).
		h.frame.active = false;
		h.StepFrame();
		h.frame.active = true;
		h.frame.groupNumber = 2u;
		h.frame.onCss = false;
		h.frame.onStageSelect = true;
		h.StepFrame();
		h.frame.onStageSelect = false;
		h.frame.inMatch = true;
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(win->Collapsed); // MUST remain minimized across matches until explicitly reopened!

		// 2. Unread badge on minimized "> Chat (T)" pill widens the bar for peer messages and clears on open.
		bool vis = false, collapsed = false;
		float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		const float baseCollapsedW = x1 - x0;

		ForGloryOnline::OnlineChatUi::LineInfo peerMsg{};
		peerMsg.id = 10u;
		peerMsg.kind = 0u; // Peer message
		peerMsg.uid = "p2";
		peerMsg.name = "Opponent";
		peerMsg.text = "ggs";
		h.frame.lines.push_back(peerMsg);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK((x1 - x0) > baseCollapsedW + 20.0f); // Title now includes " - 1 unread"

		// Expanding clears unread count; re-collapsing returns to base compact width.
		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::SetForceOpen(false);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(std::fabs((x1 - x0) - baseCollapsedW) < 2.0f);

		// 3. Disable In-Game Chat hides BOTH chat window and Quick-Chat compass.
		ForGloryOnline::OnlineChatUi::SetDisabledForTest(true);
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::IsDisabled());
		h.frame.quickChat.open = true;
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(!vis);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsShown());
		ForGloryOnline::OnlineChatUi::SetDisabledForTest(false);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsDisabled());

		std::printf("[PASS] TestPerSessionCollapsePersistenceUnreadBadgeAndDisableChat\n");
	}

	bool RectsOverlap(float ax0, float ay0, float ax1, float ay1,
	                  float bx0, float by0, float bx1, float by1) noexcept
	{
		return ax0 < bx1 && ax1 > bx0 && ay0 < by1 && ay1 > by0;
	}

	std::string ReadIniFile(const std::filesystem::path& dir)
	{
		std::ifstream f(dir / "chat-ui.ini");
		std::ostringstream ss;
		ss << f.rdbuf();
		return ss.str();
	}

	void WriteIniWindowLine(const std::filesystem::path& dir, const std::string& windowValue)
	{
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		std::ofstream f(dir / "chat-ui.ini", std::ios::trunc);
		f << "[Online]\n";
		f << "ChatTextSize = 100\n";
		f << "ChatWindow = " << windowValue << "\n";
		f << "DisableChat = false\n";
		f << "ChatKey = T\n";
	}

	void TestExpandedChatStaysTopLeftAcrossModesAndResolutions()
	{
		struct Case
		{
			float dispW;
			float dispH;
			float safeX;
			float safeY;
			float safeW;
			float safeH;
			float scale;
			bool onCss;
			bool isRoom;
		};
		const std::array<Case, 10> cases = { {
			// 16:9 standard & HiDPI across CSS, Room, Direct, and Online menus
			{ 1280.0f, 720.0f, 0.0f, 0.0f, 1280.0f, 720.0f, 1.0f, true, true },
			{ 1280.0f, 720.0f, 0.0f, 0.0f, 1280.0f, 720.0f, 1.0f, true, false },
			{ 1280.0f, 720.0f, 0.0f, 0.0f, 1280.0f, 720.0f, 1.25f, true, true },
			{ 1280.0f, 720.0f, 0.0f, 0.0f, 1280.0f, 720.0f, 1.5f, true, true },
			{ 1920.0f, 1080.0f, 0.0f, 0.0f, 1920.0f, 1080.0f, 1.0f, true, true },
			{ 1920.0f, 1080.0f, 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true, false },
			{ 2560.0f, 1440.0f, 0.0f, 0.0f, 2560.0f, 1440.0f, 1.0f, false, false },
			{ 3840.0f, 2160.0f, 0.0f, 0.0f, 3840.0f, 2160.0f, 2.0f, true, true },
			// 21:9 ultrawide (pillarboxed 16:9 safe rect)
			{ 2560.0f, 1080.0f, 320.0f, 0.0f, 1920.0f, 1080.0f, 1.0f, true, true },
			{ 3440.0f, 1440.0f, 440.0f, 0.0f, 2560.0f, 1440.0f, 1.25f, true, false },
		} };

		for (const auto& tc : cases)
		{
			Harness h;
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(tc.dispW, tc.dispH);
			h.frame.safeX = tc.safeX;
			h.frame.safeY = tc.safeY;
			h.frame.safeW = tc.safeW;
			h.frame.safeH = tc.safeH;
			h.frame.scale = tc.scale;
			h.frame.onCss = tc.onCss;
			h.frame.inMatch = false;
			h.frame.onStageSelect = false;
			h.frame.isRoom = tc.isRoom;
			h.frame.topLeftBoxRightPx = 0.0f;
			h.frame.topOffsetPx = 0.0f;

			const float padEdge = std::round(8.0f * tc.scale);
			const float expectedCollapsedY = tc.safeY + padEdge;
			// Bottom-right Cemu OSD region must NEVER be touched by default chat.
			const float osdX0 = tc.safeX + tc.safeW * 0.65f;
			const float osdY0 = tc.safeY + tc.safeH * 0.70f;
			const float osdX1 = tc.safeX + tc.safeW;
			const float osdY1 = tc.safeY + tc.safeH;

			// 1. Fresh launch starts collapsed as a standard BrawlOnline TOP-LEFT pill (no CSS squishing).
			h.StepFrame();
			h.StepFrame();
			bool vis = false, collapsed = false;
			float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, cx0, cy0, cx1, cy1);
			CHAT_CHECK(vis && collapsed);
			CHAT_CHECK(std::fabs(cx0 - (tc.safeX + padEdge)) <= 1.0f);
			CHAT_CHECK(std::fabs(cy0 - expectedCollapsedY) <= 1.0f);
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, osdX0, osdY0, osdX1, osdY1));

			// 2. Click expand triangle from top-left pill -> MUST expand cleanly in place at TOP-LEFT!
			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			float ex0 = 0.0f, ey0 = 0.0f, ex1 = 0.0f, ey1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, ex0, ey0, ex1, ey1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(std::fabs(ex0 - (tc.safeX + padEdge)) <= 1.0f);
			CHAT_CHECK(std::fabs(ey0 - (tc.safeY + padEdge)) <= 1.0f);
			CHAT_CHECK(ex1 <= tc.safeX + tc.safeW * 0.45f);
			CHAT_CHECK(ey1 <= tc.safeY + tc.safeH * 0.45f);
			CHAT_CHECK(!RectsOverlap(ex0, ey0, ex1, ey1, osdX0, osdY0, osdX1, osdY1));

			// 3. Collapse (now 0 unread) and re-expand: standard BrawlOnline pill size preserved.
			for (int i = 0; i < 30; ++i)
				h.StepFrame();
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, cx0, cy0, cx1, cy1);
			CHAT_CHECK(vis && collapsed);
			const float cleanCssCollapsedW = cx1 - cx0;
			const float cleanCssCollapsedH = cy1 - cy0;
			for (int i = 0; i < 30; ++i)
				h.StepFrame();
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, ex0, ey0, ex1, ey1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(std::fabs(ex0 - (tc.safeX + padEdge)) <= 1.0f);
			CHAT_CHECK(std::fabs(ey0 - (tc.safeY + padEdge)) <= 1.0f);
			CHAT_CHECK(ex1 <= tc.safeX + tc.safeW * 0.45f);
			CHAT_CHECK(!RectsOverlap(ex0, ey0, ex1, ey1, osdX0, osdY0, osdX1, osdY1));

			// 4. Transition CSS -> In-Match with top-left Ping: expanded panel shifts smoothly below Ping.
			h.frame.onCss = false;
			h.frame.inMatch = true;
			const float pingH = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(tc.safeH, tc.scale);
			const float chatOffset = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(tc.safeH, tc.scale);
			const float pingY1 = tc.safeY + padEdge + pingH;
			h.frame.topOffsetPx = chatOffset;
			h.StepFrame();
			h.StepFrame();
			float mx0 = 0.0f, my0 = 0.0f, mx1 = 0.0f, my1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, mx0, my0, mx1, my1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(std::fabs(mx0 - (tc.safeX + padEdge)) <= 1.0f);
			CHAT_CHECK(my0 >= pingY1 + std::round(7.0f * tc.scale));
			CHAT_CHECK(mx1 <= tc.safeX + tc.safeW * 0.45f);
			CHAT_CHECK(!RectsOverlap(mx0, my0, mx1, my1, osdX0, osdY0, osdX1, osdY1));

			// Clicking inside chat in-match must NOT falsely mark a custom drag position.
			h.ClickAt(ImVec2(mx0 + (mx1 - mx0) * 0.5f, my0 + (my1 - my0) * 0.5f));
			h.StepFrame();

			// Returning to CSS (topOffsetPx = 0) returns cleanly to top-left safeY + padEdge.
			h.frame.inMatch = false;
			h.frame.onCss = tc.onCss;
			h.frame.topOffsetPx = 0.0f;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, ex0, ey0, ex1, ey1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(std::fabs(ex0 - (tc.safeX + padEdge)) <= 1.0f);
			CHAT_CHECK(std::fabs(ey0 - (tc.safeY + padEdge)) <= 1.0f);

			// Collapsed pill size matches BrawlOnline parity identically between CSS and in-match.
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.frame.topOffsetPx = chatOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, mx0, my0, mx1, my1);
			CHAT_CHECK(vis && collapsed);
			CHAT_CHECK(std::fabs(mx0 - (tc.safeX + padEdge)) <= 1.0f);
			CHAT_CHECK(my0 >= pingY1 + std::round(7.0f * tc.scale));
			const float matchCollapsedW = mx1 - mx0;
			const float matchCollapsedH = my1 - my0;
			CHAT_CHECK(std::fabs(cleanCssCollapsedW - matchCollapsedW) <= 1.0f);
			CHAT_CHECK(std::fabs(cleanCssCollapsedH - matchCollapsedH) <= 1.0f);
		}
		std::printf("[PASS] TestExpandedChatStaysTopLeftAcrossModesAndResolutions\n");
	}

	void TestNonMinimizedPreferencePersistsAcrossScenesTeardownAndRestarts()
	{
		const std::filesystem::path sharedDir =
			std::filesystem::temp_directory_path() / "forglory_chat_ui_persist_test";
		std::error_code ec;
		std::filesystem::remove_all(sharedDir, ec);
		std::filesystem::create_directories(sharedDir, ec);

		auto makeFreshHarness = [&](std::unique_ptr<Harness>& out) {
			out = std::make_unique<Harness>();
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(sharedDir);
		};

		// 1. Fresh launch starts MINIMIZED; once player clicks expand, OPEN preference persists across
		//    CSS -> SSS (auto-collapse) -> Match -> CSS -> Teardown -> Group changes -> Restart!
		{
			std::unique_ptr<Harness> h;
			makeFreshHarness(h);
			h->frame.onCss = true;
			h->frame.inMatch = false;
			h->frame.onStageSelect = false;
			h->StepFrame();
			h->StepFrame();
			ImGuiWindow* win = h->ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());

			// User explicitly opens chat -> userCollapsed becomes false and persists.
			h->ClickAt(h->CollapseButtonCenter(win));
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

			// Enter Stage Select -> temporarily auto-collapses without overwriting open pref.
			h->frame.onCss = false;
			h->frame.onStageSelect = true;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);

			// Enter Match -> automatically restores OPEN at top-left below Ping!
			h->frame.onStageSelect = false;
			h->frame.inMatch = true;
			h->frame.topOffsetPx = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(1080.0f, 1.0f);
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

			// Return to CSS -> stays OPEN!
			h->frame.inMatch = false;
			h->frame.onCss = true;
			h->frame.topOffsetPx = 0.0f;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);

			// Simulate Smash4Session.cpp:2024 / RoomLeave() teardown calling SetForceOpen(false)
			// right as chatSessionOpen flips false -> next session MUST STILL START OPEN!
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			h->frame.active = false;
			h->StepFrame();
			h->frame.active = true;
			h->frame.groupNumber = 2u;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

			// Simulate 1-frame RoomLeave() thread race: SetForceOpen(false) runs 1 frame BEFORE active flips false.
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			h->StepFrame(); // 1 stale active frame
			h->frame.active = false;
			h->StepFrame();
			h->frame.active = true;
			h->frame.groupNumber = 3u;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

			// Simulate Smash4OverlayUi.cpp:876 early-return skip + RoomLeave() (Smash4Session.cpp:2445):
			// Display(active=false) clears IsShown(), then RoomLeave() calls SetForceOpen(false) while
			// !IsShown(), and RenderInteractiveChat skips Display() until the NEXT room/match turns active=true!
			h->frame.active = false;
			h->StepFrame();
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsShown());
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			// No Display(active=false) frame here - Smash4OverlayUi.cpp:876 skips Display() while !IsShown()!
			h->frame.active = true;
			h->frame.groupNumber = 4u;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

			// Simulate direct group change (Group 4 -> Group 5) with active staying true (no !active frame)
			// after a transient SetForceOpen(false) on Group 4 -> MUST clear override and restore open pref!
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
			h->frame.groupNumber = 5u;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

			// Collapse then explicitly reopen -> persists OPEN across process restart!
			h->ClickAt(h->CollapseButtonCenter(win));
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
			for (int i = 0; i < 30; ++i)
				h->StepFrame();
			h->ClickAt(h->CollapseButtonCenter(win));
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
		}

		// 2. Restart after explicit reopen -> MUST start OPEN at TOP-LEFT!
		{
			std::unique_ptr<Harness> h;
			makeFreshHarness(h);
			// Simulate fresh-launch RoomLeave() before chat was ever shown (IsShown() == false, Display skipped).
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			h->StepFrame();
			h->StepFrame();
			ImGuiWindow* win = h->ChatWindow();
			CHAT_CHECK(win != nullptr && !win->Collapsed);
			bool vis = false, collapsed = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && !collapsed && x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f);

			// Now explicitly minimize -> persists MINIMIZED across scenes AND restart!
			h->ClickAt(h->CollapseButtonCenter(win));
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);

			// Transient SetForceOpen(true) on Group A must NOT leak across a direct Group A -> B change!
			ForGloryOnline::OnlineChatUi::SetForceOpen(true);
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			h->frame.groupNumber = 9u;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);

			h->frame.onCss = false;
			h->frame.onStageSelect = true;
			h->StepFrame();
			h->frame.onStageSelect = false;
			h->frame.inMatch = true;
			h->frame.topOffsetPx = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(1080.0f, 1.0f);
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
		}

		// 3. Restart after explicit minimize -> MUST start MINIMIZED at TOP-LEFT, and expand at TOP-LEFT!
		{
			std::unique_ptr<Harness> h;
			makeFreshHarness(h);
			h->StepFrame();
			h->StepFrame();
			ImGuiWindow* win = h->ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);
			bool vis = false, collapsed = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && collapsed && x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f &&
			           (y1 - y0) < 48.0f);

			h->ClickAt(h->CollapseButtonCenter(win));
			h->StepFrame();
			h->StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && !collapsed && x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f);
		}

		std::filesystem::remove_all(sharedDir, ec);
		std::printf("[PASS] TestNonMinimizedPreferencePersistsAcrossScenesTeardownAndRestarts\n");
	}

	void TestLegacyGeometryMigrationAndExplicitUserDragPersistence()
	{
		const std::filesystem::path migDir =
			std::filesystem::temp_directory_path() / "forglory_chat_ui_migration_test";
		std::error_code ec;

		// Case 1: Legacy v2 open top-left (exact Clark chat-ui.ini: "2 78 208 3414 3153 0")
		// MUST migrate to OPEN at TOP-LEFT (never reset to minimized!).
		{
			std::filesystem::remove_all(migDir, ec);
			WriteIniWindowLine(migDir, "2 78 208 3414 3153 0");
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(migDir);
			h.StepFrame();
			h.StepFrame();
			bool vis = false, collapsed = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f);
			CHAT_CHECK(x1 < 1920.0f * 0.45f);
			const std::string ini = ReadIniFile(migDir);
			CHAT_CHECK(ini.find("ChatWindow = 4 ") != std::string::npos);
		}

		// Case 2: Legacy v2 explicitly collapsed ("2 78 208 3414 3153 1")
		// MUST preserve collapsed=true and anchor at TOP-LEFT when expanded.
		{
			std::filesystem::remove_all(migDir, ec);
			WriteIniWindowLine(migDir, "2 78 208 3414 3153 1");
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(migDir);
			h.StepFrame();
			h.StepFrame();
			bool vis = false, collapsed = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && collapsed);
			CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f &&
			           (y1 - y0) < 48.0f);
			h.ClickAt(h.CollapseButtonCenter(h.ChatWindow()));
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && !collapsed && x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f);
		}

		// Case 3: Buggy 0.3.18 v3 auto-anchored bottom-right (both c8db7c72 5.5% margin and 4605044c 8px margin,
		// both open=0 and collapsed=1) -> MUST reset position to TOP-LEFT, preserve collapsed pref, and write v4!
		for (const auto& [savedLine, expectCollapsed] : std::array<std::pair<std::string, bool>, 3>{ {
			{ "3 7766 8352 1682 1630 0", false },
			{ "3 7766 8352 1682 1630 1", true },
			{ "3 8276 8343 1682 1630 0", false },
		} })
		{
			std::filesystem::remove_all(migDir, ec);
			WriteIniWindowLine(migDir, savedLine);
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(migDir);
			h.StepFrame();
			h.StepFrame();
			bool vis = false, collapsed = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
			CHAT_CHECK(vis && collapsed == expectCollapsed);
			if (expectCollapsed)
				CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f &&
				           (y1 - y0) < 48.0f);
			else
				CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f);
			if (expectCollapsed)
			{
				h.ClickAt(h.CollapseButtonCenter(h.ChatWindow()));
				h.StepFrame();
				h.StepFrame();
				ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
				CHAT_CHECK(vis && !collapsed);
				CHAT_CHECK(x0 >= 7.0f && x0 <= 9.0f && y0 >= 7.0f && y0 <= 9.0f);
			}
			const std::string ini = ReadIniFile(migDir);
			CHAT_CHECK(ini.find("ChatWindow = 4 ") != std::string::npos);
		}

		// Case 4: Explicit user drag in v4 (even to bottom-right!) MUST persist cleanly across
		// collapse/expand, scene transitions, and full restart!
		{
			std::filesystem::remove_all(migDir, ec);
			std::filesystem::create_directories(migDir, ec);
			float draggedX = 0.0f;
			float draggedY = 0.0f;
			{
				Harness h;
				ForGloryOnline::OnlineChatUi::Reset();
				ForGloryOnline::OnlineChatUi::Configure(migDir);
				h.StepFrame();
				h.StepFrame();
				ImGuiWindow* win = h.ChatWindow();
				CHAT_CHECK(win != nullptr && win->Collapsed);
				// Explicitly open chat first, then drag by title bar to bottom-right area.
				h.ClickAt(h.CollapseButtonCenter(win));
				h.StepFrame();
				h.StepFrame();
				CHAT_CHECK(!win->Collapsed);

				// Drag by the title bar (to the right of the collapse triangle) to bottom-right area.
				const ImRect bar = win->TitleBarRect();
				const ImVec2 dragStart(bar.Min.x + 80.0f, (bar.Min.y + bar.Max.y) * 0.5f);
				const ImVec2 dragEnd(dragStart.x + 1200.0f, dragStart.y + 620.0f);
				h.StepFrame(dragStart, false);
				h.StepFrame(dragStart, true);
				h.StepFrame(dragEnd, true);
				h.StepFrame(dragEnd, false);
				h.StepFrame();

				bool vis = false, collapsed = false;
				float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
				ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
				CHAT_CHECK(vis && !collapsed);
				CHAT_CHECK(x0 > 1000.0f && y0 > 500.0f);
				draggedX = x0;
				draggedY = y0;

				const std::string ini = ReadIniFile(migDir);
				CHAT_CHECK(ini.find("ChatWindow = 4 ") != std::string::npos);
				CHAT_CHECK(ini.find(" 0 1\n") != std::string::npos);
			}

			// Full restart -> explicit v4 customPos=1 drag MUST persist (even in bottom-right)!
			{
				Harness h;
				ForGloryOnline::OnlineChatUi::Reset();
				ForGloryOnline::OnlineChatUi::Configure(migDir);
				h.StepFrame();
				h.StepFrame();
				bool vis = false, collapsed = false;
				float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
				ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
				CHAT_CHECK(vis && !collapsed);
				CHAT_CHECK(std::fabs(x0 - draggedX) <= 2.0f);
				CHAT_CHECK(std::fabs(y0 - draggedY) <= 2.0f);

				// Collapse to top-left pill, then expand -> returns to user's explicit dragged pos!
				ImGuiWindow* win = h.ChatWindow();
				h.ClickAt(h.CollapseButtonCenter(win));
				h.StepFrame();
				h.StepFrame();
				ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
				CHAT_CHECK(vis && collapsed && x0 >= 7.0f && x0 <= 9.0f);

				for (int i = 0; i < 30; ++i)
					h.StepFrame();
				h.ClickAt(h.CollapseButtonCenter(win));
				h.StepFrame();
				h.StepFrame();
				ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
				CHAT_CHECK(vis && !collapsed);
				CHAT_CHECK(std::fabs(x0 - draggedX) <= 2.0f);
				CHAT_CHECK(std::fabs(y0 - draggedY) <= 2.0f);
			}
		}

		std::filesystem::remove_all(migDir, ec);
		std::printf("[PASS] TestLegacyGeometryMigrationAndExplicitUserDragPersistence\n");
	}

	void TestClipboardSanitizerMatrixAndEnsureClipboard()
	{
		using Smash4Online::ClipboardPromptKind;
		using Smash4Online::CodePromptKind;
		using Smash4Online::SanitizeClipboardForPrompt;

		// 1. EnsureClipboardInstalled must be safe without an active ImGui context, and wire callbacks once active.
		CHAT_CHECK(ImGui::GetCurrentContext() == nullptr);
		ForGloryOnline::OnlineChatUi::EnsureClipboardInstalled();
		{
			Harness h;
			ImGuiIO& io = ImGui::GetIO();
			io.GetClipboardTextFn = nullptr;
			io.SetClipboardTextFn = nullptr;
			ForGloryOnline::OnlineChatUi::EnsureClipboardInstalled();
			CHAT_CHECK(io.GetClipboardTextFn != nullptr);
			CHAT_CHECK(io.SetClipboardTextFn != nullptr);
			const auto prevGet = io.GetClipboardTextFn;
			const auto prevSet = io.SetClipboardTextFn;
			ForGloryOnline::OnlineChatUi::EnsureClipboardInstalled();
			CHAT_CHECK(io.GetClipboardTextFn == prevGet);
			CHAT_CHECK(io.SetClipboardTextFn == prevSet);

			// 1b. Unified clipboard handlers on all platforms: inert without handlers, passed through with them.
			using ForGloryOnline::OnlineChatUi::SetClipboardHandlers;
			static std::string s_clipboard;
			s_clipboard = "untouched";
			SetClipboardHandlers(nullptr, nullptr);
			ImGui::SetClipboardText("dropped");
			CHAT_CHECK(std::string(ImGui::GetClipboardText()).empty());
			CHAT_CHECK(s_clipboard == "untouched");

			SetClipboardHandlers([]() { return s_clipboard; }, [](std::string_view text) { s_clipboard = text; });
			CHAT_CHECK(std::string(ImGui::GetClipboardText()) == "untouched");
			ImGui::SetClipboardText("h\xC3\xA9llo ABCD#123");
			CHAT_CHECK(s_clipboard == "h\xC3\xA9llo ABCD#123");
			CHAT_CHECK(std::string(ImGui::GetClipboardText()) == "h\xC3\xA9llo ABCD#123");
			SetClipboardHandlers(nullptr, nullptr);
		}

		// 2. DirectConnectCode: whitespace, multiline, optional "4g:" prefix, single '#', fullwidth ASCII, clamp.
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "  abcd#123  ", true) == "ABCD#123");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "\r\n  \t \n  abcd#123 \r\nEFGH#999", true) == "ABCD#123");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "  4g: ab cd#123  ", true) == "ABCD#123");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "4G:ABCD#123", true) == "ABCD#123");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "  4g:   ", true).empty());
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "ab##cd#12#3", true) == "AB#CD123");
		// Fullwidth UTF-8: U+3000 + U+FF41..U+FF44, U+FF03, U+FF11..U+FF13 (fullwidth "abcd#123")
		const std::string fwDirect =
			"\xE3\x80\x80\xEF\xBD\x81\xEF\xBD\x82\xEF\xBD\x83\xEF\xBD\x84"
			"\xEF\xBC\x83\xEF\xBC\x91\xEF\xBC\x92\xEF\xBC\x93";
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, fwDirect, true) == "ABCD#123");
		// Control chars (<0x20) and DEL/non-ASCII (>=0x7F) dropped; emoji-only first line does not fall through to line 2.
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, std::string("a\x01\x1F" "b#1\x7F" "2", 8), true) == "AB#12");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "\xF0\x9F\x94\xA5\nABCD#123", true).empty());
		// Max length clamping (10 for direct append/paste, 12 for SetKeypadText).
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "ABCDE#1234567", true) == "ABCDE#1234");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "ABCDE#1234567", false) == "ABCDE#123456");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::DirectConnectCode, "   \r\n\t  ", true).empty());

		// 3. JoinRoomCode: A-Z excluding I/O and 2-9, max 6 chars, fullwidth folding.
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::JoinRoomCode, "  i o 0 1 a q t d x 7 9  \nZZZZZZ", true) == "AQTDX7");
		const std::string fwRoom = "\xEF\xBD\x81\xEF\xBD\x91\xEF\xBD\x94\xEF\xBD\x84\xEF\xBD\x98\xEF\xBC\x97";
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::JoinRoomCode, fwRoom, true) == "AQTDX7");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::JoinRoomCode, "IO01#!", true).empty());

		// 4. RulesetCode: consonants only (no A/E/I/O/U/Y or digits), max 6 chars.
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::RulesetCode, "  a e i o u y 1 2 n q r b t w z \nBCDFGH", true) == "NQRBTW");
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::RulesetCode, "AEIOUY12345#", true).empty());

		// 5. Non-keypad prompts return empty; forward-declared CodePromptKind overload matches ClipboardPromptKind.
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::None, "ABCD#123", true).empty());
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::WithFriendsMenu, "ABCD#123", true).empty());
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::RoomRulesModal, "ABCD#123", true).empty());
		CHAT_CHECK(SanitizeClipboardForPrompt(ClipboardPromptKind::RankedPingPopup, "ABCD#123", true).empty());
		CHAT_CHECK(SanitizeClipboardForPrompt(static_cast<CodePromptKind>(2u), "4g: abcd#123", true) == "ABCD#123");
		CHAT_CHECK(SanitizeClipboardForPrompt(static_cast<CodePromptKind>(3u), "aqtdx7", true) == "AQTDX7");
		CHAT_CHECK(SanitizeClipboardForPrompt(static_cast<CodePromptKind>(6u), "nqrbtw", true) == "NQRBTW");

		std::printf("[PASS] TestClipboardSanitizerMatrixAndEnsureClipboard\n");
	}

	void TestInMatchIdleEmptyFadeAndSubHeaderDedup()
	{
		using ForGloryOnline::OnlineChatUi::FrameInput;
		using ForGloryOnline::OnlineChatUi::ShouldDisplayMenuBarCode;

		// 1. Sub-header duplicate code suppression (P1-2):
		//    1v1/Direct where opponent display name == connect code ("LOC#2" / "LOC#2") MUST suppress duplicate right label!
		{
			FrameInput f{};
			f.code = "LOC#2";
			f.members.push_back({ "me", "LOC#1", "LOC#1", true, true, false, 0 });
			f.members.push_back({ "opp", "LOC#2", "LOC#2", false, true, false, 1 });
			CHAT_CHECK(!ShouldDisplayMenuBarCode(f));

			// Case-insensitive + whitespace safety
			f.code = " loc#2 ";
			CHAT_CHECK(!ShouldDisplayMenuBarCode(f));

			// Distinct display name + connect code in 1v1 -> keep code visible!
			f.code = "OPP#222";
			f.members[1].name = "Opponent";
			CHAT_CHECK(ShouldDisplayMenuBarCode(f));

			// Room code distinct from opponent name -> keep room code visible!
			f.isRoom = true;
			f.code = "7DQS34";
			f.members[1].name = "SelfP2";
			CHAT_CHECK(ShouldDisplayMenuBarCode(f));

			// Empty room (only me) -> keep room code visible!
			f.members.resize(1u);
			CHAT_CHECK(ShouldDisplayMenuBarCode(f));

			// Empty code -> never display!
			f.code.clear();
			CHAT_CHECK(!ShouldDisplayMenuBarCode(f));
		}

		// 2. BrawlOnline in-match idle fade (0.35f after 8s, hoverable, zero GAME! special-casing):
		{
			Harness h;
			h.frame.lines.clear();
			h.frame.lastMessageMs = 0u;
			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.frame.matchEnding = false;
			h.StepFrame();
			h.StepFrame();

			// Explicitly expand chat on CSS -> visible at full alpha (1.0f).
			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() > 0.99f);

			// Move pointer well outside the chat box so hover doesn't keep it bright.
			ImGui::GetIO().AddMousePosEvent(1100.0f, 650.0f);
			h.StepFrame();

			// Enter match with no recent messages -> dims to BrawlOnline FADED_ALPHA (0.35f), NOT 0.0f!
			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 0.35f) < 0.02f);

			// Hovering the faded chat window restores full opacity (1.0f) because NoInputs is NOT set!
			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			ImGui::GetIO().AddMousePosEvent((x0 + x1) * 0.5f, (y0 + y1) * 0.5f);
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() > 0.99f);
			ImGui::GetIO().AddMousePosEvent(1100.0f, 650.0f);
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 0.35f) < 0.02f);

			// Pressing T (Activate) immediately snaps chat back to full opacity (1.0f)!
			ForGloryOnline::OnlineChatUi::Activate();
			h.StepFrame();
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() > 0.99f);
			// Esc exits typing -> idle match chat fades back to 0.35f!
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
			h.StepFrame();
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 0.35f) < 0.02f);

			// Stale message (>8s old) -> stays dimmed at 0.35f.
			h.frame.lines.push_back({ 2u, 0u, "opp", "Opponent", "nice stock", 1 });
			h.frame.lastMessageMs = 1u;
			h.StepFrame();
			CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 0.35f) < 0.02f);

			// Recent message (within 8s) -> full opacity (1.0f), even during GAME! (matchEnding=true).
			const uint64_t nowMs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			h.frame.lastMessageMs = nowMs;
			h.frame.matchEnding = true;
			h.StepFrame();
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() > 0.99f);

			// Returning to CSS keeps full opacity (1.0f) & open state!
			h.frame.matchEnding = false;
			h.frame.inMatch = false;
			h.frame.onCss = true;
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() > 0.99f);
		}

		std::printf("[PASS] TestInMatchIdleEmptyFadeAndSubHeaderDedup\n");
	}

	void TestJapaneseCjkFontFallbackMergeAndAtlasBounds()
	{
		// 1. ValidateFontCollectionBuffer rejects corrupt / truncated / out-of-range FontNo buffers.
		{
			const uint8_t garbage[16] = { 'B', 'A', 'D', '!', 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 16 };
			CHAT_CHECK(!ImGuiCjkFallback::ValidateFontCollectionBuffer(garbage, sizeof(garbage), 0));
			CHAT_CHECK(!ImGuiCjkFallback::ValidateFontCollectionBuffer(garbage, 4u, 0));

			// Valid minimal TTC header with 1 font pointing to TrueType sfnt at offset 16.
			uint8_t validTtc[32]{};
			validTtc[0] = 't'; validTtc[1] = 't'; validTtc[2] = 'c'; validTtc[3] = 'f';
			validTtc[8] = 0; validTtc[9] = 0; validTtc[10] = 0; validTtc[11] = 1; // numFonts = 1
			validTtc[12] = 0; validTtc[13] = 0; validTtc[14] = 0; validTtc[15] = 16; // offset[0] = 16
			validTtc[16] = 0x00; validTtc[17] = 0x01; validTtc[18] = 0x00; validTtc[19] = 0x00;
			CHAT_CHECK(ImGuiCjkFallback::ValidateFontCollectionBuffer(validTtc, sizeof(validTtc), 0));
			CHAT_CHECK(!ImGuiCjkFallback::ValidateFontCollectionBuffer(validTtc, sizeof(validTtc), 1));
			CHAT_CHECK(!ImGuiCjkFallback::ValidateFontCollectionBuffer(validTtc, sizeof(validTtc), -1));
		}

		// 2. Discover OS-installed Japanese font and verify real ImFontAtlas merge + <= 4096x4096 cap.
		ImGuiCjkFallback::DiscoveredOsFont discovered{};
		const bool foundOsFont = ImGuiCjkFallback::DiscoverOsJapaneseFont(discovered);
#if defined(_WIN32)
		CHAT_CHECK(foundOsFont);
#endif
		if (foundOsFont)
		{
			ImFontAtlas atlas;
			// Mirror production Cemu + Smash4Theme text font stack (Chat 15px, HUD 18px, Gothic 18/28, Folk 20/40).
			const float sizes[] = { 15.0f, 18.0f, 20.0f, 28.0f, 40.0f };
			std::vector<ImFont*> fonts;
			for (float sz : sizes)
			{
				ImFontConfig baseCfg{};
				baseCfg.SizePixels = sz;
				ImFont* f = atlas.AddFontDefault(&baseCfg);
				CHAT_CHECK(f != nullptr);
				CHAT_CHECK(ImGuiCjkFallback::MergeJapaneseFallbackIntoAtlas(&atlas, sz));
				fonts.push_back(f);
			}
			// Simulate Smash 4 custom bitmap font rects + many extra dynamic window-resize font sizes;
			// atlas MUST still stay strictly <= 4096x4096!
			for (int r = 0; r < 600; ++r)
				(void)atlas.AddCustomRectRegular(28, 28);
			for (int extra = 0; extra < 6; ++extra)
			{
				const float sz = 14.0f + static_cast<float>(extra) * 2.0f;
				ImFontConfig baseCfg{};
				baseCfg.SizePixels = sz;
				ImFont* f = atlas.AddFontDefault(&baseCfg);
				CHAT_CHECK(f != nullptr);
				(void)ImGuiCjkFallback::MergeJapaneseFallbackIntoAtlas(&atlas, sz);
			}

			unsigned char* pixels = nullptr;
			int atlasW = 0;
			int atlasH = 0;
			CHAT_CHECK(atlas.Build());
			atlas.GetTexDataAsRGBA32(&pixels, &atlasW, &atlasH);
			CHAT_CHECK(pixels != nullptr);
			CHAT_CHECK(atlasW > 0 && atlasW <= ImGuiCjkFallback::kMaxCjkAtlasDim);
			CHAT_CHECK(atlasH > 0 && atlasH <= ImGuiCjkFallback::kMaxCjkAtlasDim);

			// Verify Katakana (U+30ED, U+30AF, U+30B5, U+30B9) + Hiragana + Kanji resolve cleanly
			// to real non-fallback glyphs (glyph->Codepoint != '?') on the primary Chat/HUD/Theme fonts.
			const ImWchar kKatakana[] = { 0x30EDu, 0x30AFu, 0x30B5u, 0x30B9u };
			const ImWchar kHiragana[] = { 0x3042u, 0x3044u, 0x3093u };
			const ImWchar kKanji[] = { 0x65E5u, 0x672Cu, 0x8A9Eu, 0x5927u };
			for (size_t idx = 0; idx < 4u; ++idx)
			{
				ImFont* f = fonts[idx];
				for (ImWchar cp : kKatakana)
				{
					const ImFontGlyph* g = f->FindGlyphNoFallback(cp);
					CHAT_CHECK(g != nullptr && g->Codepoint == cp && g->Codepoint != static_cast<ImWchar>('?') && g->AdvanceX > 0.0f);
				}
				for (ImWchar cp : kHiragana)
				{
					const ImFontGlyph* g = f->FindGlyphNoFallback(cp);
					CHAT_CHECK(g != nullptr && g->Codepoint == cp && g->AdvanceX > 0.0f);
				}
				for (ImWchar cp : kKanji)
				{
					const ImFontGlyph* g = f->FindGlyphNoFallback(cp);
					CHAT_CHECK(g != nullptr && g->Codepoint == cp && g->AdvanceX > 0.0f);
				}
				// Latin ASCII glyphs remain intact.
				const ImFontGlyph* gA = f->FindGlyphNoFallback(static_cast<ImWchar>('A'));
				CHAT_CHECK(gA != nullptr && gA->Codepoint == static_cast<ImWchar>('A'));
			}
			// 40px display font also resolves Katakana/Hiragana without fallback '?'!
			for (ImWchar cp : kKatakana)
			{
				const ImFontGlyph* g = fonts[4]->FindGlyphNoFallback(cp);
				CHAT_CHECK(g != nullptr && g->Codepoint == cp && g->AdvanceX > 0.0f);
			}

			// Verify ClearTexData() frees CPU pixel buffers while preserving TexReady/glyph metrics.
			atlas.ClearTexData();
			CHAT_CHECK(atlas.TexPixelsAlpha8 == nullptr && atlas.TexPixelsRGBA32 == nullptr);
			CHAT_CHECK(atlas.IsBuilt() && atlas.TexWidth == atlasW && atlas.TexHeight == atlasH);
			CHAT_CHECK(fonts[0]->FindGlyphNoFallback(0x65E5u) != nullptr);

			// 3. HiDPI 2560x1600 boot order regression: LatteShaderCache requests 50px & 33px BEFORE
			//    Chat/Smash4Theme fonts (15, 18, 20, 28, 40). Oversized >30px fonts must use Compact
			//    Kana so they never consume the Full Kanji budget or inflate the atlas to 4096x4096 (64 MiB)!
			{
				ImFontAtlas hidpiAtlas;
				const float hidpiBootSizes[] = { 50.0f, 33.0f, 15.0f, 18.0f, 20.0f, 28.0f, 40.0f };
				std::vector<ImFont*> hidpiFonts;
				for (float sz : hidpiBootSizes)
				{
					ImFontConfig baseCfg{};
					baseCfg.SizePixels = sz;
					ImFont* f = hidpiAtlas.AddFontDefault(&baseCfg);
					CHAT_CHECK(f != nullptr);
					CHAT_CHECK(ImGuiCjkFallback::MergeJapaneseFallbackIntoAtlas(&hidpiAtlas, sz));
					hidpiFonts.push_back(f);
				}
				unsigned char* hpPixels = nullptr;
				int hpW = 0, hpH = 0;
				CHAT_CHECK(hidpiAtlas.Build());
				hidpiAtlas.GetTexDataAsRGBA32(&hpPixels, &hpW, &hpH);
				CHAT_CHECK(hpPixels != nullptr);
				CHAT_CHECK(hpW > 0 && hpW <= 4096 && hpH > 0 && hpH <= 2048);
				// Primary Chat/Theme fonts (indices 2..5 = 15, 18, 20, 28) MUST retain full Kanji!
				for (size_t idx = 2u; idx <= 5u; ++idx)
				{
					for (ImWchar cp : kKanji)
					{
						const ImFontGlyph* g = hidpiFonts[idx]->FindGlyphNoFallback(cp);
						CHAT_CHECK(g != nullptr && g->Codepoint == cp && g->AdvanceX > 0.0f);
					}
				}
				// Oversized boot fonts (50px, 33px) and 40px display still resolve Katakana cleanly.
				for (size_t idx : { size_t{ 0 }, size_t{ 1 }, size_t{ 6 } })
				{
					for (ImWchar cp : kKatakana)
					{
						const ImFontGlyph* g = hidpiFonts[idx]->FindGlyphNoFallback(cp);
						CHAT_CHECK(g != nullptr && g->Codepoint == cp && g->AdvanceX > 0.0f);
					}
				}
				hidpiAtlas.ClearTexData();
				CHAT_CHECK(hidpiAtlas.TexPixelsAlpha8 == nullptr && hidpiAtlas.TexPixelsRGBA32 == nullptr);
			}
			std::printf("[PASS] TestJapaneseCjkFontFallbackMergeAndAtlasBounds (atlas=%dx%d, font=%s)\n",
				atlasW, atlasH, discovered.path.filename().string().c_str());
		}
		else
		{
			std::printf("[PASS] TestJapaneseCjkFontFallbackMergeAndAtlasBounds (no OS JP font on host)\n");
		}
	}

	void TestGame1ToCssRematchNoDropAndCustomDragPreservation()
	{
		const std::filesystem::path dir =
			std::filesystem::temp_directory_path() / "forglory_chat_ui_g1_css_rematch_test";
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		std::filesystem::create_directories(dir, ec);

		constexpr float kSafeH = 1080.0f;
		constexpr float kScale = 1.0f;
		const float kPad = std::round(8.0f * kScale);
		const float kVanillaCssOffset = std::round(kSafeH * 0.105f); // 113px (clears B Go Back; never ~31% / 329px!)
		const float k4xmCssOffset = std::round(kSafeH * 0.090f);     // 97px
		const float kMatchPingOffset =
			ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(kSafeH, kScale);
		const float kPingBottomY = kPad + ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(kSafeH, kScale);

		// 1. Default auto-anchored chat across Pre-Game-1 CSS -> SSS -> Game 1 (below Ping) -> Rematch CSS:
		//    Must stay cleanly in top-left (~11.2% Vanilla / ~9.7% 4xM), NEVER drop to ~31% height,
		//    and clicking/collapsing across transitions must NEVER falsely latch customPos=1!
		{
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.frame.onStageSelect = false;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();

			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && coll);
			CHAT_CHECK(std::fabs(y0 - (kPad + kVanillaCssOffset)) <= 1.0f);
			CHAT_CHECK(y0 < kSafeH * 0.15f); // Strictly top-left, never ~31%!

			// Expand on pre-Game-1 CSS -> opens cleanly below Back icon, well above P1 card & Rows 3-5.
			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			const float preG1OpenY = y0;
			CHAT_CHECK(std::fabs(preG1OpenY - (kPad + kVanillaCssOffset)) <= 1.0f);
			CHAT_CHECK(y1 < kSafeH * 0.45f); // Never touches READY TO FIGHT! or P1 card!

			// Enter Stage Select -> auto-collapses top-right.
			h.frame.onCss = false;
			h.frame.onStageSelect = true;
			h.frame.topOffsetPx = 0.0f;
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(win->Collapsed);

			// Enter Game 1 In-Match -> expands cleanly directly below top-left Ping HUD (zero overlap!).
			h.frame.onStageSelect = false;
			h.frame.inMatch = true;
			h.frame.topOffsetPx = kMatchPingOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(y0 >= kPingBottomY + 7.0f);
			CHAT_CHECK(std::fabs(y0 - (kPad + kMatchPingOffset)) <= 1.0f);

			// Click inside open chat during Game 1 -> must NOT falsely latch customPos!
			h.ClickAt(ImVec2((x0 + x1) * 0.5f, (y0 + y1) * 0.5f));
			h.StepFrame();

			// Return from Game 1 -> Rematch CSS: MUST match pre-Game-1 top-left anchor identically!
			h.frame.inMatch = false;
			h.frame.onCss = true;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(y0 - preG1OpenY) <= 1.0f);
			CHAT_CHECK(y0 < kSafeH * 0.15f);

			// Verify 4xM compact CSS offset tracks identically cleanly without latching customPos.
			h.frame.topOffsetPx = k4xmCssOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(y0 - (kPad + k4xmCssOffset)) <= 1.0f);
		}

		// 2. Explicit user drag to TOP-LEFT (x < 11% width, y ~ 14px, overlapping B Go Back (Hold)):
		//    - Temporarily shifts below CSS "B Go Back (Hold)" icon on CSS (never covers Back button!).
		//    - Temporarily shifts below top-left Ping HUD during Game 1 (never covers Ping!).
		//    - Cleanly RESTORES back to user's saved y ~ 14px on Waiting Room (topOffsetPx = 0)!
		{
			std::filesystem::remove_all(dir, ec);
			std::filesystem::create_directories(dir, ec);
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();

			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);

			// Explicitly drag upward near top-left (x ~ 48px < 11% safeW, y ~ 14px).
			const ImRect bar = win->TitleBarRect();
			const ImVec2 dragStart(bar.Min.x + 80.0f, (bar.Min.y + bar.Max.y) * 0.5f);
			const ImVec2 dragEnd(dragStart.x + 40.0f, dragStart.y - 108.0f);
			h.StepFrame(dragStart, false);
			h.StepFrame(dragStart, true);
			h.StepFrame(dragEnd, true);
			h.StepFrame(dragEnd, false);
			h.StepFrame();
			h.StepFrame();

			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			const float customX = x0;
			// On CSS, top-left custom drag overlapping B Go Back (Hold) MUST clamp below topOffsetPx!
			CHAT_CHECK(y0 >= (kPad + kVanillaCssOffset - 1.0f));

			// Enter Game 1 In-Match -> temporarily clears top-left Ping HUD!
			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.frame.topOffsetPx = kMatchPingOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(y0 >= kPingBottomY + 7.0f);

			// Click inside chat while temporarily Ping-clamped -> MUST NOT overwrite saved customY!
			h.ClickAt(ImVec2((x0 + x1) * 0.5f, (y0 + y1) * 0.5f));
			h.StepFrame();

			// Return to CSS -> stays cleanly below B Go Back (Hold) while preserving customX!
			h.frame.inMatch = false;
			h.frame.onCss = true;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(x0 - customX) <= 1.5f);
			CHAT_CHECK(y0 >= (kPad + kVanillaCssOffset - 1.0f));

			// Enter Waiting Room (non-CSS, non-Match, topOffsetPx = 0) -> restores exact user-dragged y <= 24px!
			h.frame.onCss = false;
			h.frame.inMatch = false;
			h.frame.topOffsetPx = 0.0f;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(x0 - customX) <= 1.5f);
			CHAT_CHECK(y0 <= 24.0f);
		}

		// 3. Explicit user drag to TOP-RIGHT (x > 1100, y ~ 16px):
		//    Must stay at top-right y ~ 16px during BOTH CSS AND In-Match (never shifted down by left Ping!).
		{
			std::filesystem::remove_all(dir, ec);
			std::filesystem::create_directories(dir, ec);
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();

			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();

			const ImRect bar = win->TitleBarRect();
			const ImVec2 dragStart(bar.Min.x + 80.0f, (bar.Min.y + bar.Max.y) * 0.5f);
			const ImVec2 dragEnd(dragStart.x + 1250.0f, dragStart.y - 105.0f);
			h.StepFrame(dragStart, false);
			h.StepFrame(dragStart, true);
			h.StepFrame(dragEnd, true);
			h.StepFrame(dragEnd, false);
			h.StepFrame();

			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(x0 > 1100.0f && y0 <= 24.0f);
			const float trX = x0;
			const float trY = y0;

			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.frame.topOffsetPx = kMatchPingOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(x0 - trX) <= 1.5f);
			CHAT_CHECK(std::fabs(y0 - trY) <= 1.5f);
		}

		std::filesystem::remove_all(dir, ec);
		std::printf("[PASS] TestGame1ToCssRematchNoDropAndCustomDragPreservation\n");
	}

	void TestSpectateFramelessChatNoFadeViewerListAndPillParity()
	{
		// 1. Pure viewer-line formatter: empty, 3 viewers, >4 viewer truncation +N, fallback to members, dedup.
		{
			std::vector<ForGloryOnline::OnlineChatUi::MemberInfo> empty;
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::FormatSpectatorViewersLine(empty, empty, 0u).empty());
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::FormatSpectatorViewersLine(empty, empty, 3u).empty());

			std::vector<ForGloryOnline::OnlineChatUi::MemberInfo> viewers(3);
			viewers[0].name = "Kenji";
			viewers[1].name = "MarthMain";
			viewers[2].name = "SpectatorOne";
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::FormatSpectatorViewersLine(viewers, empty, 3u) ==
				"Viewers: Kenji, MarthMain, SpectatorOne");

			// Fallback to members when spectatorsList is empty + deduplicate repeated names.
			std::vector<ForGloryOnline::OnlineChatUi::MemberInfo> members(6);
			members[0].name = "Alpha";
			members[1].name = "Beta";
			members[2].name = "Alpha"; // duplicate
			members[3].name = "Gamma";
			members[4].name = "Delta";
			members[5].name = "Epsilon";
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::FormatSpectatorViewersLine(empty, members, 6u, false, 4u) ==
				"Viewers: Alpha, Beta, Gamma, Delta +2");
		}

		// 2. Shared spectate HUD font scale parity (720p -> 13px, 1080p -> 19px, 1440p -> 25px).
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::ComputeSpectateHudFontPx(720.0f) - 13.0f) <= 0.1f);
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::ComputeSpectateHudFontPx(1080.0f) - 19.0f) <= 0.1f);
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::ComputeSpectateHudFontPx(1440.0f) - 25.0f) <= 0.1f);

		// 3. Frameless Spectate Chat: collapsed pill -> click expands -> NEVER idle-fades in-match ->
		//    auto-requests spectator list once -> clicking Hide collapses back to pill.
		Harness h;
		ForGloryOnline::OnlineChatUi::Reset();
		h.frame.safeW = 1920.0f;
		h.frame.safeH = 1080.0f;
		h.frame.scale = 1.0f;
		h.frame.inMatch = true;
		h.frame.isSpectate = true;
		h.frame.lastMessageMs = 0u; // Would trigger 0.35f idle fade on normal in-match chat!
		h.frame.spectateViewerCount = 3u;
		h.frame.groupNumber = 42u;
		int listReqCount = 0;
		h.frame.requestSpectatorsListFn = [&](bool) { ++listReqCount; };

		h.StepFrame();
		h.StepFrame();
		bool vis = false, coll = false;
		float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
		CHAT_CHECK(vis && coll);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 1.0f) <= 0.001f);
		// Pill height matches top-right LIVE/BUFFERING pill at 1080p (19 + 2*5 + 2*6 = 41px).
		const float pillH = y1 - y0;
		CHAT_CHECK(pillH >= 38.0f && pillH <= 44.0f);

		// Click center of collapsed pill -> expands frameless Spectator Chat card.
		h.ClickAt(ImVec2((x0 + x1) * 0.5f, (y0 + y1) * 0.5f));
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
		CHAT_CHECK(vis && !coll);
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
		// MUST remain full opacity (1.0f), never 0.35f idle-faded!
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 1.0f) <= 0.001f);
		// Auto-requested spectator list once on expand when spectatorsList was empty.
		CHAT_CHECK(listReqCount == 1);

		// Subsequent frames stay expanded, full opacity, and do not spam spectator list requests.
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 1.0f) <= 0.001f);
		CHAT_CHECK(listReqCount == 1);

		// Click top-right "Hide" button inside frameless header -> collapses cleanly back to pill.
		h.ClickAt(ImVec2(x1 - 36.0f, y0 + 26.0f));
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
		CHAT_CHECK(vis && coll);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(std::fabs(ForGloryOnline::OnlineChatUi::GetLastRenderedAlpha() - 1.0f) <= 0.001f);

		std::printf("[PASS] TestSpectateFramelessChatNoFadeViewerListAndPillParity\n");
	}

	int ReadIniCollapsedFlag(const std::filesystem::path& dir)
	{
		const std::string ini = ReadIniFile(dir);
		const size_t pos = ini.find("ChatWindow = ");
		if (pos == std::string::npos)
			return -1;
		const size_t start = pos + std::strlen("ChatWindow = ");
		const size_t eol = ini.find('\n', start);
		std::istringstream ss(ini.substr(start, eol == std::string::npos ? std::string::npos : (eol - start)));
		int ver = 0, x = 0, y = 0, w = 0, h = 0, c = -1, custom = 0;
		if (!(ss >> ver >> x >> y >> w >> h >> c >> custom))
			return -1;
		return (ver == 4) ? c : -1;
	}

	void TestPersistentToggleSpectateLeakPeekAndDoubleClick()
	{
		const std::filesystem::path dir =
			std::filesystem::temp_directory_path() / "forglory_chat_ui_0326_persist_test";
		std::error_code ec;

		auto makeBoot = [&](std::unique_ptr<Harness>& out) {
			out = std::make_unique<Harness>();
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
		};

		auto doubleClickTitleBar = [](Harness& h, const ImGuiWindow* win) {
			CHAT_CHECK(win != nullptr);
			const ImRect bar = win->TitleBarRect();
			const float padX = std::round(6.0f * h.frame.scale);
			const float btnW = win->CalcFontSize() + 2.0f * padX;
			const ImVec2 titleTextPt(bar.Min.x + btnW + 24.0f, (bar.Min.y + bar.Max.y) * 0.5f);
			// Hover first so HoveredWindow == win and HoveredId == 0.
			h.StepFrame(titleTextPt, false);
			// Click 1
			h.StepFrame(titleTextPt, true);
			h.StepFrame(titleTextPt, false);
			// Click 2 within MouseDoubleClickTime -> MouseClickedCount[0] == 2 in Begin()
			h.StepFrame(titleTextPt, true);
			h.StepFrame(titleTextPt, false);
		};

		// (d) 0.3.25 REGRESSION: Minimized (c=1) -> Spectate match (isSpectate=true) -> Normal match (isSpectate=false)
		//     MUST stay minimized AND keep c=1 in chat-ui.ini!
		{
			std::filesystem::remove_all(dir, ec);
			WriteIniWindowLine(dir, "4 41 112 1682 1630 1 0");
			std::unique_ptr<Harness> h;
			makeBoot(h);
			h->frame.isSpectate = true;
			h->frame.inMatch = true;
			h->frame.onCss = false;
			h->frame.groupNumber = 100u;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Leave spectate and start normal game -> MUST remain minimized (never read existingWin->Collapsed == false!).
			h->frame.isSpectate = false;
			h->frame.inMatch = true;
			h->frame.onCss = false;
			h->frame.groupNumber = 101u;
			h->StepFrame();
			h->StepFrame();
			ImGuiWindow* win = h->ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Reboot after Spectate -> Normal transition -> STILL minimized (c=1)!
			makeBoot(h);
			h->frame.isSpectate = false;
			h->frame.inMatch = true;
			h->frame.onCss = false;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && h->ChatWindow()->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
		}

		// (c) Minimized (c=1) -> Press T peek -> type/send -> click inside chat -> match starts / Esc / click outside
		//     MUST fold back to minimized AND chat-ui.ini MUST stay c=1!
		{
			std::filesystem::remove_all(dir, ec);
			WriteIniWindowLine(dir, "4 41 112 1682 1630 1 0");
			std::unique_ptr<Harness> h;
			makeBoot(h);
			h->frame.onCss = true;
			h->frame.inMatch = false;
			h->frame.onStageSelect = false;
			h->StepFrame();
			h->StepFrame();
			ImGuiWindow* win = h->ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);

			// Press T -> peek opens, type & send "gg", then click INSIDE chat message area!
			ForGloryOnline::OnlineChatUi::Activate();
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::IsTyping());
			ImGui::GetIO().AddInputCharacter('g');
			ImGui::GetIO().AddInputCharacter('g');
			h->StepFrame();
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
			h->StepFrame();
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
			h->StepFrame();
			CHAT_CHECK(h->sentMessages.size() == 1u && h->sentMessages[0] == "gg");

			// Click inside chat window (releases input focus while hovering chat).
			const ImVec2 insideChat(win->Pos.x + win->Size.x * 0.5f, win->Pos.y + win->Size.y * 0.5f);
			h->ClickAt(insideChat);
			h->StepFrame();
			// chat-ui.ini MUST STILL be c=1 (clicking inside a peek MUST NEVER overwrite userCollapsed!).
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Now Match Starts -> peek MUST immediately fold back to minimized!
			h->frame.onCss = false;
			h->frame.inMatch = true;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Second peek: press T -> click inside -> press Esc -> folds back to minimized, c=1 intact!
			ForGloryOnline::OnlineChatUi::Activate();
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			h->ClickAt(ImVec2(win->Pos.x + win->Size.x * 0.5f, win->Pos.y + win->Size.y * 0.5f));
			h->StepFrame();
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
			h->StepFrame();
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Third peek: press T -> click inside -> click OUTSIDE chat -> folds back to minimized, c=1 intact!
			ForGloryOnline::OnlineChatUi::Activate();
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			h->ClickAt(ImVec2(win->Pos.x + win->Size.x * 0.5f, win->Pos.y + win->Size.y * 0.5f));
			h->StepFrame();
			h->ClickAt(ImVec2(1400.0f, 800.0f));
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Fourth peek: press T on CSS -> active=false -> active=true -> folds back, c=1 intact!
			ForGloryOnline::OnlineChatUi::Activate();
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!win->Collapsed);
			h->frame.active = false;
			h->StepFrame();
			h->frame.active = true;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(win->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
		}

		// (a) + (b) + (e) + (f): Full Minimized/Expanded toggle persistence (chevron AND title-bar double-click),
		//     across Game 1 -> Stage Select -> Game 2 -> SetForceOpen(false) teardown -> Reboots, plus zero .tmp leaks!
		{
			std::filesystem::remove_all(dir, ec);
			WriteIniWindowLine(dir, "4 41 112 1682 1630 1 0");
			// (a) Minimized (c=1) -> Game 1 -> SSS -> Game 2 -> Reboot -> STILL minimized (c=1).
			{
				std::unique_ptr<Harness> h;
				makeBoot(h);
				h->frame.onCss = false;
				h->frame.inMatch = true;
				h->frame.onStageSelect = false;
				h->frame.groupNumber = 1u;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(h->ChatWindow()->Collapsed);
				CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());

				// Stage Select -> Game 2 start
				h->frame.inMatch = false;
				h->frame.onStageSelect = true;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(h->ChatWindow()->Collapsed);
				h->frame.onStageSelect = false;
				h->frame.inMatch = true;
				h->frame.groupNumber = 2u;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(h->ChatWindow()->Collapsed);
				CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
			}
			// Reboot -> STILL minimized (c=1), then expand via TITLE-BAR DOUBLE-CLICK -> immediately c=0!
			{
				std::unique_ptr<Harness> h;
				makeBoot(h);
				h->frame.onCss = true;
				h->frame.inMatch = false;
				h->StepFrame();
				h->StepFrame();
				ImGuiWindow* win = h->ChatWindow();
				CHAT_CHECK(win != nullptr && win->Collapsed);

				doubleClickTitleBar(*h, win);
				h->StepFrame();
				CHAT_CHECK(!win->Collapsed);
				CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 0);
				CHAT_CHECK(!std::filesystem::exists(dir / "chat-ui.ini.tmp"));

				// (b) Expanded (c=0) -> Game 1 -> Stage Select (temp collapsed) -> Game 2 (restores expanded!).
				h->frame.onCss = false;
				h->frame.inMatch = true;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(!win->Collapsed);

				h->frame.inMatch = false;
				h->frame.onStageSelect = true;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(win->Collapsed); // Temporarily collapsed on Stage Select
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 0); // Disk pref untouched!

				h->frame.onStageSelect = false;
				h->frame.inMatch = true;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(!win->Collapsed); // Restores expanded on Game 2 start!
				CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());

				// (f) SetForceOpen(false) teardown does NOT corrupt c=0!
				ForGloryOnline::OnlineChatUi::SetForceOpen(false);
				h->StepFrame();
				h->frame.active = false;
				h->StepFrame();
				h->frame.active = true;
				h->frame.groupNumber = 7u;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(!win->Collapsed);
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 0);
			}
			// Reboot -> STILL expanded (c=0), then minimize via TITLE-BAR DOUBLE-CLICK -> immediately c=1!
			{
				std::unique_ptr<Harness> h;
				makeBoot(h);
				h->frame.onCss = true;
				h->frame.inMatch = false;
				h->StepFrame();
				h->StepFrame();
				ImGuiWindow* win = h->ChatWindow();
				CHAT_CHECK(win != nullptr && !win->Collapsed);

				for (int i = 0; i < 30; ++i)
					h->StepFrame();
				doubleClickTitleBar(*h, win);
				h->StepFrame();
				CHAT_CHECK(win->Collapsed);
				CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
				CHAT_CHECK(!std::filesystem::exists(dir / "chat-ui.ini.tmp"));

				// (f) SetForceOpen(false) / SetForceOpen(true) teardown does NOT corrupt c=1!
				ForGloryOnline::OnlineChatUi::SetForceOpen(true);
				h->StepFrame();
				CHAT_CHECK(!win->Collapsed);
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
				ForGloryOnline::OnlineChatUi::SetForceOpen(false);
				h->StepFrame();
				h->frame.active = false;
				h->StepFrame();
				h->frame.active = true;
				h->frame.groupNumber = 8u;
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(win->Collapsed);
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
			}
			// Reboot -> STILL minimized (c=1)!
			{
				std::unique_ptr<Harness> h;
				makeBoot(h);
				h->StepFrame();
				h->StepFrame();
				CHAT_CHECK(h->ChatWindow() != nullptr && h->ChatWindow()->Collapsed);
				CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
			}
		}

		// ImGui context recreation (existingWin == nullptr while s.placed == true & DisplaySize unchanged)
		// MUST NEVER pop chat open or overwrite c=1!
		{
			std::filesystem::remove_all(dir, ec);
			WriteIniWindowLine(dir, "4 41 112 1682 1630 1 0");
			std::unique_ptr<Harness> h;
			makeBoot(h);
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && h->ChatWindow()->Collapsed);

			// Destroy and recreate ImGui context without calling OnlineChatUi::Reset() (same 1920x1080 DisplaySize).
			ImGui::DestroyContext(h->ctx);
			h->ctx = ImGui::CreateContext();
			ImGui::SetCurrentContext(h->ctx);
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			io.DeltaTime = 1.0f / 60.0f;
			unsigned char* pixels = nullptr;
			int w = 0, ht = 0;
			io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &ht);
			h->frame.fallbackFont = io.Fonts->Fonts[0];

			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && h->ChatWindow()->Collapsed);
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);
		}

		// Spectate explicit toggle (pill click / Hide button) persists across normal matches and reboots,
		// AND DisplaySize (0,0) -> valid -> resize never corrupts saved c=0 / c=1!
		{
			std::filesystem::remove_all(dir, ec);
			WriteIniWindowLine(dir, "4 41 112 1682 1630 1 0");
			std::unique_ptr<Harness> h;
			makeBoot(h);
			h->frame.isSpectate = true;
			h->frame.inMatch = true;
			h->frame.onCss = false;
			h->StepFrame();
			h->StepFrame();
			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && coll);

			// Click Spectate collapsed pill -> expands and writes c=0 immediately!
			h->ClickAt(ImVec2((x0 + x1) * 0.5f, (y0 + y1) * 0.5f));
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 0);

			// Leave Spectate -> Normal match stays expanded!
			h->frame.isSpectate = false;
			h->frame.inMatch = true;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && !h->ChatWindow()->Collapsed);
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 0);

			// Enter Spectate and click Hide -> collapses and writes c=1 immediately!
			h->frame.isSpectate = true;
			h->StepFrame();
			h->StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			h->ClickAt(ImVec2(x1 - 36.0f, y0 + 26.0f));
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Reboot with initial (0,0) DisplaySize frame followed by 1920x1080, then resize to 1280x720:
			// Must faithfully restore c=1 and never flip!
			makeBoot(h);
			ImGui::GetIO().DisplaySize = ImVec2(0.0f, 0.0f);
			h->StepFrame();
			ImGui::GetIO().DisplaySize = ImVec2(1920.0f, 1080.0f);
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && h->ChatWindow()->Collapsed);
			ImGui::GetIO().DisplaySize = ImVec2(1280.0f, 720.0f);
			h->frame.safeW = 1280.0f;
			h->frame.safeH = 720.0f;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && h->ChatWindow()->Collapsed);
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 1);

			// Verify same (0,0) boot resilience for saved expanded c=0!
			WriteIniWindowLine(dir, "4 41 112 1682 1630 0 0");
			makeBoot(h);
			ImGui::GetIO().DisplaySize = ImVec2(0.0f, 0.0f);
			h->StepFrame();
			ImGui::GetIO().DisplaySize = ImVec2(1920.0f, 1080.0f);
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && !h->ChatWindow()->Collapsed);
			CHAT_CHECK(ForGloryOnline::OnlineChatUi::ShowsLines());
			ImGui::GetIO().DisplaySize = ImVec2(1280.0f, 720.0f);
			h->frame.safeW = 1280.0f;
			h->frame.safeH = 720.0f;
			h->StepFrame();
			h->StepFrame();
			CHAT_CHECK(h->ChatWindow() != nullptr && !h->ChatWindow()->Collapsed);
			CHAT_CHECK(ReadIniCollapsedFlag(dir) == 0);
		}

		std::filesystem::remove_all(dir, ec);
		std::printf("[PASS] TestPersistentToggleSpectateLeakPeekAndDoubleClick\n");
	}

	void TestExhaustiveCollapseStateMachineInvariants()
	{
		using ForGloryOnline::OnlineChatUi::ApplyExplicitUserToggle;
		using ForGloryOnline::OnlineChatUi::CollapseState;
		using ForGloryOnline::OnlineChatUi::CollapseStepInput;
		using ForGloryOnline::OnlineChatUi::CollapseStepResult;
		using ForGloryOnline::OnlineChatUi::EffectiveCollapsed;
		using ForGloryOnline::OnlineChatUi::StepCollapseState;

		// Exhaustively verify all 2^11 = 2048 boolean state configurations across non-user and user inputs.
		uint64_t checkedTransitions = 0u;
		uint64_t reachedNonUserPreserved = 0u;
		uint64_t reachedExplicitToggle = 0u;
		uint64_t reachedStageSelectRoundTrip = 0u;
		uint64_t reachedSpectateRoundTrip = 0u;
		uint64_t reachedPeekFoldOnMatchStart = 0u;
		uint64_t reachedTeardownRestore = 0u;

		for (uint32_t stateBits = 0u; stateBits < (1u << 11); ++stateBits)
		{
			CollapseState base{};
			base.userCollapsed            = ((stateBits >> 0) & 1u) != 0u;
			base.hasForceOverride         = ((stateBits >> 1) & 1u) != 0u;
			base.forceCollapsed           = ((stateBits >> 2) & 1u) != 0u;
			base.stageSelectAutoCollapsed = ((stateBits >> 3) & 1u) != 0u;
			base.ignoredAutoCollapsed     = ((stateBits >> 4) & 1u) != 0u;
			base.peek                     = ((stateBits >> 5) & 1u) != 0u;
			base.initialized              = ((stateBits >> 6) & 1u) != 0u;
			base.prevActive               = ((stateBits >> 7) & 1u) != 0u;
			base.prevOnStageSelect        = ((stateBits >> 8) & 1u) != 0u;
			base.prevInMatch              = ((stateBits >> 9) & 1u) != 0u;
			base.prevIsSpectate           = ((stateBits >> 10) & 1u) != 0u;
			base.prevGroupNumber          = 1u;

			// Invariant I1: NO non-user input (userToggled == false) can EVER mutate userCollapsed!
			for (uint32_t inBits = 0u; inBits < (1u << 7); ++inBits)
			{
				for (int forceReq : { -1, 0, 1 })
				{
					CollapseState st = base;
					CollapseStepInput in{};
					in.active        = ((inBits >> 0) & 1u) != 0u;
					in.onCss         = ((inBits >> 1) & 1u) != 0u;
					in.onStageSelect = ((inBits >> 2) & 1u) != 0u;
					in.inMatch       = ((inBits >> 3) & 1u) != 0u;
					in.isSpectate    = ((inBits >> 4) & 1u) != 0u;
					in.allIgnored    = ((inBits >> 5) & 1u) != 0u;
					in.activateReq   = ((inBits >> 6) & 1u) != 0u;
					in.groupNumber   = (in.active && (inBits & 1u)) ? 2u : 1u;
					in.forceOpenReq  = forceReq;
					in.userToggled   = false;

					const CollapseStepResult res = StepCollapseState(st, in);
					CHAT_CHECK(st.userCollapsed == base.userCollapsed);
					CHAT_CHECK(!res.userPreferenceChanged);
					CHAT_CHECK(res.collapsed == EffectiveCollapsed(st));
					++checkedTransitions;
					++reachedNonUserPreserved;
				}
			}

			// Invariant I2: Explicit user toggle always sets userCollapsed, clears transients, and returns target!
			for (bool target : { false, true })
			{
				CollapseState st = base;
				CollapseStepInput in{};
				in.active = true;
				in.groupNumber = 1u;
				in.userToggled = true;
				in.userToggleTargetCollapsed = target;
				const CollapseStepResult res = StepCollapseState(st, in);
				CHAT_CHECK(st.userCollapsed == target);
				CHAT_CHECK(res.userPreferenceChanged);
				CHAT_CHECK(res.collapsed == target);
				CHAT_CHECK(!st.hasForceOverride && !st.peek && !st.stageSelectAutoCollapsed && !st.ignoredAutoCollapsed);
				++reachedExplicitToggle;
			}

			// Invariant I3: Session teardown (active=false) + fresh normal match always restores userCollapsed!
			{
				CollapseState st = base;
				CollapseStepInput off{};
				off.active = false;
				(void)StepCollapseState(st, off);
				CHAT_CHECK(st.userCollapsed == base.userCollapsed);
				CHAT_CHECK(!st.hasForceOverride && !st.peek && !st.stageSelectAutoCollapsed);

				CollapseStepInput nextMatch{};
				nextMatch.active = true;
				nextMatch.inMatch = true;
				nextMatch.groupNumber = 99u;
				const CollapseStepResult res = StepCollapseState(st, nextMatch);
				CHAT_CHECK(st.userCollapsed == base.userCollapsed);
				CHAT_CHECK(res.collapsed == base.userCollapsed);
				++reachedTeardownRestore;
			}
		}

		// Invariants I4, I5, I6 for both userCollapsed = true (minimized) and false (expanded):
		for (bool prefCollapsed : { true, false })
		{
			// I4: Stage Select round-trip restores exact userCollapsed on Game Start!
			{
				CollapseState st{};
				ApplyExplicitUserToggle(st, prefCollapsed);
				CollapseStepInput css{};
				css.active = true; css.onCss = true; css.groupNumber = 1u;
				CHAT_CHECK(StepCollapseState(st, css).collapsed == prefCollapsed);

				CollapseStepInput sss{};
				sss.active = true; sss.onStageSelect = true; sss.groupNumber = 1u;
				CHAT_CHECK(StepCollapseState(st, sss).collapsed == true);
				CHAT_CHECK(st.userCollapsed == prefCollapsed);

				CollapseStepInput gameStart{};
				gameStart.active = true; gameStart.inMatch = true; gameStart.groupNumber = 1u;
				CHAT_CHECK(StepCollapseState(st, gameStart).collapsed == prefCollapsed);
				CHAT_CHECK(st.userCollapsed == prefCollapsed);
				++reachedStageSelectRoundTrip;
			}

			// I5: Spectate -> Normal Match round-trip preserves exact userCollapsed!
			{
				CollapseState st{};
				ApplyExplicitUserToggle(st, prefCollapsed);
				CollapseStepInput sp{};
				sp.active = true; sp.inMatch = true; sp.isSpectate = true; sp.groupNumber = 10u;
				CHAT_CHECK(StepCollapseState(st, sp).collapsed == prefCollapsed);

				CollapseStepInput norm{};
				norm.active = true; norm.inMatch = true; norm.isSpectate = false; norm.groupNumber = 11u;
				CHAT_CHECK(StepCollapseState(st, norm).collapsed == prefCollapsed);
				CHAT_CHECK(st.userCollapsed == prefCollapsed);
				++reachedSpectateRoundTrip;
			}
		}

		// I6: Minimized -> T peek:
		//   - When NOT typing (wasTyping=false), Match start / Stage Select / Spectate / Group / Session end folds back!
		//   - When actively typing (wasTyping=true), Match start / Stage Select NEVER cuts off typing mid-message
		//     (arms deferredAutoClose and folds cleanly as soon as typing finishes); hard context switches
		//     (Spectate / Group change / Session end) still fold immediately.
		for (int transitionKind = 0; transitionKind < 5; ++transitionKind)
		{
			// (a) Not actively typing -> always folds immediately.
			{
				CollapseState st{};
				ApplyExplicitUserToggle(st, true);
				CollapseStepInput css{};
				css.active = true; css.onCss = true; css.groupNumber = 1u;
				CHAT_CHECK(StepCollapseState(st, css).collapsed == true);

				CollapseStepInput act = css;
				act.activateReq = true;
				CHAT_CHECK(StepCollapseState(st, act).collapsed == false);
				CHAT_CHECK(st.peek && st.userCollapsed);

				CollapseStepInput next = css;
				next.wasTyping = false;
				if (transitionKind == 0)      { next.onCss = false; next.inMatch = true; }        // Match start
				else if (transitionKind == 1) { next.onCss = false; next.onStageSelect = true; }  // Stage Select
				else if (transitionKind == 2) { next.isSpectate = true; }                         // Enter Spectate
				else if (transitionKind == 3) { next.groupNumber = 2u; }                          // Group change
				else                          { next.active = false; }                            // Session end
				const CollapseStepResult res = StepCollapseState(st, next);
				CHAT_CHECK(!st.peek);
				CHAT_CHECK(st.userCollapsed == true);
				CHAT_CHECK(res.collapsed == true);
			}

			// (b) Actively typing -> same-session Match start / Stage Select preserves typing focus and defers fold!
			{
				CollapseState st{};
				ApplyExplicitUserToggle(st, true);
				CollapseStepInput css{};
				css.active = true; css.onCss = true; css.groupNumber = 1u;
				CHAT_CHECK(StepCollapseState(st, css).collapsed == true);

				CollapseStepInput act = css;
				act.activateReq = true;
				CHAT_CHECK(StepCollapseState(st, act).collapsed == false);

				CollapseStepInput next = css;
				next.wasTyping = true;
				if (transitionKind == 0)      { next.onCss = false; next.inMatch = true; }
				else if (transitionKind == 1) { next.onCss = false; next.onStageSelect = true; }
				else if (transitionKind == 2) { next.isSpectate = true; }
				else if (transitionKind == 3) { next.groupNumber = 2u; }
				else                          { next.active = false; }
				const CollapseStepResult res = StepCollapseState(st, next);
				CHAT_CHECK(st.userCollapsed == true);
				if (transitionKind < 2)
				{
					CHAT_CHECK(st.peek);
					CHAT_CHECK(st.deferredAutoClose);
					CHAT_CHECK(res.collapsed == false);
					CHAT_CHECK(!res.clearTypingForSceneChange);

					// Finishing typing immediately folds chat cleanly.
					CollapseStepInput done = next;
					done.wasTyping = false;
					const CollapseStepResult doneRes = StepCollapseState(st, done);
					CHAT_CHECK(!st.peek);
					CHAT_CHECK(!st.deferredAutoClose);
					CHAT_CHECK(doneRes.collapsed == true);
				}
				else
				{
					CHAT_CHECK(!st.peek);
					CHAT_CHECK(res.collapsed == true);
					if (transitionKind < 4)
						CHAT_CHECK(res.clearTypingForSceneChange);
				}
			}
			++reachedPeekFoldOnMatchStart;
		}

		CHAT_CHECK(reachedNonUserPreserved == 2048u * 128u * 3u);
		CHAT_CHECK(reachedExplicitToggle == 2048u * 2u);
		CHAT_CHECK(reachedTeardownRestore == 2048u);
		CHAT_CHECK(reachedStageSelectRoundTrip == 2u);
		CHAT_CHECK(reachedSpectateRoundTrip == 2u);
		CHAT_CHECK(reachedPeekFoldOnMatchStart == 5u);
		std::printf("[PASS] TestExhaustiveCollapseStateMachineInvariants (transitions=%llu)\n",
			static_cast<unsigned long long>(checkedTransitions));
	}

	void TestStringBufDynamicGrowthAndShrink()
	{
		// Verify StringBuf grows cleanly beyond a tiny initial allocation across add(const char*),
		// add(std::string_view), and addFmt(...) up past 256 KiB (matching GLSL/MSL emission).
		StringBuf sb(64u);
		CHAT_CHECK(sb.isValid());
		std::string expected;
		expected.reserve(320 * 1024);

		sb.add("#version 430\n");
		expected += "#version 430\n";
		sb.add(static_cast<const char*>(nullptr));
		sb.add("");
		sb.add(std::string_view{});

		for (int i = 0; i < 6000; ++i)
		{
			sb.addFmt("// line {:05d} val={:08x}\n", i, static_cast<unsigned>(i * 2654435761u));
			expected += fmt::format("// line {:05d} val={:08x}\n", i, static_cast<unsigned>(i * 2654435761u));
			sb.add("vec4 tmp = vec4(1.0, 2.0, 3.0, 4.0);\n");
			expected += "vec4 tmp = vec4(1.0, 2.0, 3.0, 4.0);\n";
		}

		CHAT_CHECK(sb.getLen() == expected.size());
		CHAT_CHECK(sb.getLen() > 256u * 1024u);
		CHAT_CHECK(std::memcmp(sb.c_str(), expected.data(), expected.size() + 1u) == 0);

		sb.shrink_to_fit();
		CHAT_CHECK(sb.getLen() == expected.size());
		CHAT_CHECK(std::memcmp(sb.c_str(), expected.data(), expected.size() + 1u) == 0);

		sb.reset();
		CHAT_CHECK(sb.getLen() == 0u && sb.c_str()[0] == '\0');

		// Zero initial buffer grows cleanly on first formatted write.
		StringBuf zeroSb(0u);
		CHAT_CHECK(zeroSb.isValid());
		zeroSb.addFmt("shader_{:04x}", 0x1234u);
		CHAT_CHECK(std::string_view(zeroSb.c_str(), zeroSb.getLen()) == "shader_1234");
		zeroSb.add("_tail");
		CHAT_CHECK(std::string_view(zeroSb.c_str(), zeroSb.getLen()) == "shader_1234_tail");

		std::printf("[PASS] TestStringBufDynamicGrowthAndShrink (peak=%zu B)\n", expected.size());
	}

	void TestChatKeyHotkeysAndFunctionKeys()
	{
		ForGloryOnline::OnlineChatUi::SetChatKey("`T`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 'T');
		ForGloryOnline::OnlineChatUi::SetChatKey("`RETURN`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 13);
		ForGloryOnline::OnlineChatUi::SetChatKey("`TAB`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 9);
		ForGloryOnline::OnlineChatUi::SetChatKey("`SPACE`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 32);
		ForGloryOnline::OnlineChatUi::SetChatKey("`SLASH`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == '/');
		ForGloryOnline::OnlineChatUi::SetChatKey("`F1`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 340);
		ForGloryOnline::OnlineChatUi::SetChatKey("`F5`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 344);
		ForGloryOnline::OnlineChatUi::SetChatKey("`F12`");
		CHAT_CHECK(ForGloryOnline::OnlineChatUi::GetChatKeyWxCode() == 351);
		ForGloryOnline::OnlineChatUi::SetChatKey("`T`");
		std::printf("[PASS] TestChatKeyHotkeysAndFunctionKeys\n");
	}

	void TestResizeWithoutMoveOptionsResetPositionAnd4KScale()
	{
		const std::filesystem::path dir =
			std::filesystem::temp_directory_path() / "forglory_chat_ui_resize_reset_4k_test";
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		std::filesystem::create_directories(dir, ec);

		constexpr float kSafeH = 1080.0f;
		constexpr float kScale = 1.0f;
		const float kPad = std::round(8.0f * kScale);
		const float kVanillaCssOffset = std::round(kSafeH * 0.105f); // 113px
		const float kMatchPingOffset =
			ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(kSafeH, kScale);

		// 1. Resizing auto-anchored chat in Waiting Room (topOffsetPx = 0) must NOT latch customPos=1:
		//    Must continue tracking topOffsetPx across CSS (B Go Back) and Match (Ping)!
		{
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
			h.frame.onCss = false;
			h.frame.inMatch = false;
			h.frame.onStageSelect = false;
			h.frame.topOffsetPx = 0.0f;
			h.StepFrame();
			h.StepFrame();

			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);

			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			const float origW = x1 - x0;
			const float origH = y1 - y0;
			CHAT_CHECK(std::fabs(y0 - kPad) <= 1.0f);

			// Drag bottom-right resize grip without moving top-left position.
			const ImVec2 gripStart(x1 - 4.0f, y1 - 4.0f);
			const ImVec2 gripEnd(gripStart.x + 80.0f, gripStart.y + 60.0f);
			h.StepFrame(gripStart, false);
			h.StepFrame(gripStart, true);
			h.StepFrame(gripEnd, true);
			h.StepFrame(gripEnd, false);
			h.StepFrame();
			h.StepFrame();

			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK((x1 - x0) > origW + 50.0f);
			CHAT_CHECK((y1 - y0) > origH + 40.0f);
			const float resizedW = x1 - x0;
			const float resizedH = y1 - y0;

			// Persisted chat-ui.ini MUST keep customPos = 0!
			const std::string iniAfterResize = ReadIniFile(dir);
			CHAT_CHECK(iniAfterResize.find("ChatWindow = 4 ") != std::string::npos);
			CHAT_CHECK(iniAfterResize.find(" 0 0\n") != std::string::npos);

			// Transition Waiting Room -> CSS -> chat MUST shift cleanly below B Go Back (Hold)
			// while preserving the resized dimensions!
			h.frame.onCss = true;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(y0 - (kPad + kVanillaCssOffset)) <= 1.0f);
			CHAT_CHECK(std::fabs((x1 - x0) - resizedW) <= 2.0f);
			CHAT_CHECK(std::fabs((y1 - y0) - resizedH) <= 2.0f);

			// Transition CSS -> Match -> tracks top-left Ping offset cleanly!
			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.frame.topOffsetPx = kMatchPingOffset;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(y0 - (kPad + kMatchPingOffset)) <= 1.0f);
		}

		// 2. Options -> Increase font size updates auto-anchored size cleanly (no customPos latch),
		//    and Options -> Reset position clears customPos=true back to DefaultGeometry & saves ini!
		{
			std::filesystem::remove_all(dir, ec);
			std::filesystem::create_directories(dir, ec);
			Harness h;
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.frame.topOffsetPx = kVanillaCssOffset;
			h.StepFrame();
			h.StepFrame();

			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr);
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);

			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			const float defaultW = x1 - x0;

			// Open Options menu and click "Increase font size" (first item in popup).
			auto openOptionsMenu = [&]() -> ImGuiWindow* {
				const ImRect mb = win->MenuBarRect();
				h.ClickAt(ImVec2(mb.Min.x + 26.0f, (mb.Min.y + mb.Max.y) * 0.5f));
				h.StepFrame();
				ImGuiContext* g = ImGui::GetCurrentContext();
				if (g && !g->OpenPopupStack.empty())
					return g->OpenPopupStack.back().Window;
				return nullptr;
			};

			ImGuiWindow* optPop = openOptionsMenu();
			CHAT_CHECK(optPop != nullptr);
			h.ClickAt(ImVec2(optPop->Pos.x + optPop->Size.x * 0.5f, optPop->Pos.y + 12.0f));
			h.StepFrame();
			h.StepFrame();
			// Close popup by clicking neutral background outside chat.
			h.ClickAt(ImVec2(1800.0f, 900.0f));
			h.StepFrame();
			h.StepFrame();

			// Auto-anchored chat grew cleanly for the larger fontPx without latching customPos=1!
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK((x1 - x0) > defaultW + 10.0f);
			CHAT_CHECK(std::fabs(y0 - (kPad + kVanillaCssOffset)) <= 1.0f);

			// Drag chat to center-right -> latches customPos = 1 in chat-ui.ini.
			const ImRect bar = win->TitleBarRect();
			const ImVec2 dragStart(bar.Min.x + 80.0f, (bar.Min.y + bar.Max.y) * 0.5f);
			const ImVec2 dragEnd(dragStart.x + 700.0f, dragStart.y + 260.0f);
			h.StepFrame(dragStart, false);
			h.StepFrame(dragStart, true);
			h.StepFrame(dragEnd, true);
			h.StepFrame(dragEnd, false);
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(x0 > 600.0f && y0 > 300.0f);
			CHAT_CHECK(ReadIniFile(dir).find(" 0 1\n") != std::string::npos);

			// Open Options menu and click "Reset position" (bottom item in popup).
			optPop = openOptionsMenu();
			CHAT_CHECK(optPop != nullptr);
			h.ClickAt(ImVec2(optPop->Pos.x + optPop->Size.x * 0.5f, optPop->Pos.y + optPop->Size.y - 12.0f));
			h.StepFrame();
			h.StepFrame();

			// Window MUST immediately return to top-left DefaultGeometry and save customPos = 0!
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			CHAT_CHECK(std::fabs(x0 - kPad) <= 1.5f);
			CHAT_CHECK(std::fabs(y0 - (kPad + kVanillaCssOffset)) <= 1.5f);
			CHAT_CHECK(ReadIniFile(dir).find(" 0 0\n") != std::string::npos);

			// Verify subsequent Waiting Room -> CSS transition tracks topOffsetPx cleanly again.
			h.frame.onCss = false;
			h.frame.topOffsetPx = 0.0f;
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(std::fabs(y0 - kPad) <= 1.5f);
		}

		// 3. 4K (3840x2160) with low Cemu dpiScale = 1.0 renders proportional chat dimensions (not tiny 18px).
		{
			std::filesystem::remove_all(dir, ec);
			std::filesystem::create_directories(dir, ec);
			Harness h;
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(3840.0f, 2160.0f);
			ForGloryOnline::OnlineChatUi::Reset();
			ForGloryOnline::OnlineChatUi::Configure(dir);
			h.frame.safeW = 3840.0f;
			h.frame.safeH = 2160.0f;
			h.frame.scale = 1.0f;
			h.frame.onCss = true;
			h.frame.topOffsetPx = std::round(2160.0f * 0.105f);
			h.StepFrame();
			h.StepFrame();

			ForGloryOnline::OnlineChatUi::SetForceOpen(true);
			h.StepFrame();
			h.StepFrame();
			bool vis = false, coll = false;
			float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, coll, x0, y0, x1, y1);
			CHAT_CHECK(vis && !coll);
			// At 29.4px font, 22*fontPx ~ 646px wide and 12*fontPx ~ 352px tall (vs ~396x216 when broken at 18px).
			CHAT_CHECK((x1 - x0) > 580.0f);
			CHAT_CHECK((y1 - y0) > 300.0f);
			CHAT_CHECK(y0 >= h.frame.topOffsetPx + 7.0f);
		}

		std::filesystem::remove_all(dir, ec);
		std::printf("[PASS] TestResizeWithoutMoveOptionsResetPositionAnd4KScale\n");
	}
	void TestTypingIndicatorFormatterAndLocalSignal()
	{
		using namespace ForGloryOnline::OnlineChatUi;

		// 1. Pure formatter: 0 peers, 1 peer (animated dots 0/1/2), 2+ peers, ignores self/hidden, deduplicates UIDs.
		std::vector<MemberInfo> members;
		members.push_back({ "me", "Clark", "CLRK#111", true, true, false, true, 0 });
		members.push_back({ "u1", "Alice", "ALIC#101", false, true, false, false, 1 });
		CHAT_CHECK(FormatTypingIndicator(members, 0).empty()); // self typing is never shown

		members[1].typing = true;
		CHAT_CHECK(FormatTypingIndicator(members, 0) == "Alice is typing.");
		CHAT_CHECK(FormatTypingIndicator(members, 1) == "Alice is typing..");
		CHAT_CHECK(FormatTypingIndicator(members, 2) == "Alice is typing...");
		CHAT_CHECK(FormatTypingIndicator(members, 5) == "Alice is typing...");

		// Duplicate UID is deduplicated.
		members.push_back({ "u1", "Alice", "ALIC#101", false, true, false, true, 1 });
		CHAT_CHECK(FormatTypingIndicator(members, 2) == "Alice is typing...");

		// Hidden peer is never shown.
		members.push_back({ "u2", "HiddenPeer", "HID#999", false, true, true, true, 2 });
		CHAT_CHECK(FormatTypingIndicator(members, 2) == "Alice is typing...");

		// Second visible peer switches to multi-peer format.
		members.push_back({ "u3", "Bob", "BOB#202", false, true, false, true, 3 });
		CHAT_CHECK(FormatTypingIndicator(members, 0) == "2 players are typing.");
		CHAT_CHECK(FormatTypingIndicator(members, 1) == "2 players are typing..");
		CHAT_CHECK(FormatTypingIndicator(members, 2) == "2 players are typing...");

		// Third visible peer -> "3 players are typing..."
		members.push_back({ "u4", "Charlie", "CHAR#303", false, true, false, true, 0 });
		CHAT_CHECK(FormatTypingIndicator(members, 2) == "3 players are typing...");

		// Long name is cleanly truncated without double ellipses.
		std::vector<MemberInfo> longMembers;
		longMembers.push_back({ "u9", "SuperLongPlayerTagNameBeyondTwentyChars", "LONG#999", false, true, false, true, 1 });
		CHAT_CHECK(FormatTypingIndicator(longMembers, 2, 12u) == "SuperLongPla is typing...");

		// Whitespace check.
		CHAT_CHECK(!HasNonWhitespaceInput(""));
		CHAT_CHECK(!HasNonWhitespaceInput("   \t\r\n  "));
		CHAT_CHECK(HasNonWhitespaceInput(" g "));

		// 2. Live ImGui Display(): local typingSignalFn fires true ONLY when focused + non-empty,
		//    false on whitespace-only, false on send, and false on Esc/blur; peer typing renders cleanly
		//    in both collapsed and expanded states.
		Harness h;
		bool lastTypingSignal = false;
		int trueCount = 0;
		h.frame.typingSignalFn = [&](bool t) {
			lastTypingSignal = t;
			if (t) ++trueCount;
		};
		h.frame.members[1].typing = true; // peer actively typing

		// Collapsed state renders peer typing badge beside "> Chat (T)" cleanly.
		h.StepFrame();
		CHAT_CHECK(h.ChatWindow() != nullptr && h.ChatWindow()->Collapsed);
		CHAT_CHECK(!lastTypingSignal);

		// Press T -> focused but empty input -> typingSignal must remain false!
		Activate();
		h.StepFrame();
		h.StepFrame();
		CHAT_CHECK(IsTyping());
		CHAT_CHECK(!lastTypingSignal);

		// Type whitespace only -> still false!
		ImGui::GetIO().AddInputCharacter(' ');
		h.StepFrame();
		CHAT_CHECK(!lastTypingSignal);

		// Type real text -> typingSignal becomes true!
		ImGui::GetIO().AddInputCharacter('g');
		ImGui::GetIO().AddInputCharacter('g');
		h.StepFrame();
		CHAT_CHECK(IsTyping());
		CHAT_CHECK(lastTypingSignal);
		CHAT_CHECK(trueCount >= 1);

		// Press Enter -> sends message, clears input -> typingSignal immediately drops to false!
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
		h.StepFrame();
		CHAT_CHECK(h.sentMessages.size() == 1u && h.sentMessages[0] == "gg");
		CHAT_CHECK(!lastTypingSignal);

			// Type again then press Esc -> blur drops typingSignal to false!
		h.StepFrame();
		ImGui::GetIO().AddInputCharacter('h');
		h.StepFrame();
		CHAT_CHECK(lastTypingSignal);
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
		h.StepFrame();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
		h.StepFrame();
		CHAT_CHECK(!IsTyping());
		CHAT_CHECK(!lastTypingSignal);

		std::printf("[PASS] TestTypingIndicatorFormatterAndLocalSignal\n");
	}

	void TestChatAutoClosePolicyAndTypingFocusGuard()
	{
		using namespace ForGloryOnline::OnlineChatUi;

		// 1. Pure state machine tests for autoCloseOnScreenChange = true.
		{
			CollapseState st{};
			ApplyExplicitUserToggle(st, false); // player expanded chat

			CollapseStepInput css{};
			css.active = true;
			css.onCss = true;
			css.groupNumber = 1u;
			css.autoCloseOnScreenChange = true;
			CHAT_CHECK(StepCollapseState(st, css).collapsed == false);

			// CSS -> Match (not typing) -> auto-collapses without mutating userCollapsed!
			CollapseStepInput match = css;
			match.onCss = false;
			match.inMatch = true;
			const auto rMatch = StepCollapseState(st, match);
			CHAT_CHECK(rMatch.collapsed == true);
			CHAT_CHECK(st.screenChangeAutoCollapsed == true);
			CHAT_CHECK(st.userCollapsed == false); // I1 preserved!

			// Player expands during match -> opens cleanly.
			CollapseStepInput reopen = match;
			reopen.userToggled = true;
			reopen.userToggleTargetCollapsed = false;
			CHAT_CHECK(StepCollapseState(st, reopen).collapsed == false);
			CHAT_CHECK(!st.screenChangeAutoCollapsed);

			// Match -> CSS while actively typing -> NEVER cuts off typing!
			CollapseStepInput backCss = match;
			backCss.inMatch = false;
			backCss.onCss = true;
			backCss.wasTyping = true;
			const auto rTyping = StepCollapseState(st, backCss);
			CHAT_CHECK(rTyping.collapsed == false);
			CHAT_CHECK(!rTyping.clearTypingForSceneChange);
			CHAT_CHECK(st.deferredAutoClose == true);

			// As soon as typing finishes (send/Esc/blur), deferred auto-close collapses cleanly!
			CollapseStepInput afterTyping = backCss;
			afterTyping.wasTyping = false;
			const auto rDone = StepCollapseState(st, afterTyping);
			CHAT_CHECK(rDone.collapsed == true);
			CHAT_CHECK(!st.deferredAutoClose);
			CHAT_CHECK(st.screenChangeAutoCollapsed == true);

			// Toggling autoCloseOnScreenChange OFF live restores expanded preference immediately!
			CollapseStepInput disableLive = afterTyping;
			disableLive.autoCloseOnScreenChange = false;
			const auto rLiveOff = StepCollapseState(st, disableLive);
			CHAT_CHECK(rLiveOff.collapsed == false);
			CHAT_CHECK(!st.screenChangeAutoCollapsed);
		}

		// 2. CSS -> Stage Select -> Match with autoCloseOnScreenChange=true stays collapsed on Match!
		{
			CollapseState st{};
			ApplyExplicitUserToggle(st, false);
			CollapseStepInput css{};
			css.active = true; css.onCss = true; css.groupNumber = 1u; css.autoCloseOnScreenChange = true;
			CHAT_CHECK(StepCollapseState(st, css).collapsed == false);

			CollapseStepInput sss = css;
			sss.onCss = false; sss.onStageSelect = true;
			CHAT_CHECK(StepCollapseState(st, sss).collapsed == true);

			CollapseStepInput match = sss;
			match.onStageSelect = false; match.inMatch = true;
			CHAT_CHECK(StepCollapseState(st, match).collapsed == true);
			CHAT_CHECK(st.userCollapsed == false);
		}

		// 3. Full ImGui Harness integration test: autoCloseOnScreenChange live toggle + mid-message send!
		{
			Harness h;
			SetAutoCloseOnScreenChange(true);
			CHAT_CHECK(IsAutoCloseOnScreenChangeEnabled());

			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.StepFrame();
			h.StepFrame();
			ImGuiWindow* win = h.ChatWindow();
			CHAT_CHECK(win != nullptr && win->Collapsed);

			// Expand chat explicitly on CSS, focus input, and start typing mid-message.
			h.ClickAt(h.CollapseButtonCenter(win));
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);
			Activate();
			h.StepFrame();
			h.StepFrame();
			ImGui::GetIO().AddInputCharacter('g');
			ImGui::GetIO().AddInputCharacter('l');
			h.StepFrame();
			CHAT_CHECK(IsTyping());
			CHAT_CHECK(!win->Collapsed);

			// Match starts mid-message! Must NOT cut off typing or collapse yet!
			h.frame.onCss = false;
			h.frame.inMatch = true;
			h.StepFrame();
			CHAT_CHECK(IsTyping());
			CHAT_CHECK(!win->Collapsed);

			// Player finishes typing "hf" and presses Enter -> sends "glhf", releases focus, and auto-collapses!
			ImGui::GetIO().AddInputCharacter('h');
			ImGui::GetIO().AddInputCharacter('f');
			h.StepFrame();
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
			h.StepFrame();
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
			h.StepFrame();
			h.StepFrame();
			CHAT_CHECK(h.sentMessages.size() == 1u && h.sentMessages[0] == "glhf");
			CHAT_CHECK(!IsTyping());
			CHAT_CHECK(win->Collapsed);

			// Live toggle OFF restores expanded preference on next frame!
			SetAutoCloseOnScreenChange(false);
			CHAT_CHECK(!IsAutoCloseOnScreenChangeEnabled());
			h.StepFrame();
			CHAT_CHECK(!win->Collapsed);
		}

		std::printf("[PASS] TestChatAutoClosePolicyAndTypingFocusGuard\n");
	}

} // namespace

int main()
{
	TestCollapseAndExpandByTriangleClick();
	TestActivatePeekAndEscapeFoldBack();
	TestCollapseWhileTypingReleasesKeyboard();
	TestClickMessageAreaDoesNotCaptureTyping();
	TestEnterEmptyAndSendFlow();
	TestSimultaneousToggleAndProgrammaticOverride();
	TestEscapeDuringRefocusWindow();
	TestBrawlOnlineFontScaleAndRenderedRect();
	TestCollapsedTitleBarFontScalingAcrossFontSwap();
	TestPerSessionCollapsePersistenceUnreadBadgeAndDisableChat();
	TestExpandedChatStaysTopLeftAcrossModesAndResolutions();
	TestNonMinimizedPreferencePersistsAcrossScenesTeardownAndRestarts();
	TestLegacyGeometryMigrationAndExplicitUserDragPersistence();
	TestClipboardSanitizerMatrixAndEnsureClipboard();
	TestInMatchIdleEmptyFadeAndSubHeaderDedup();
	TestJapaneseCjkFontFallbackMergeAndAtlasBounds();
	TestGame1ToCssRematchNoDropAndCustomDragPreservation();
	TestSpectateFramelessChatNoFadeViewerListAndPillParity();
	TestPersistentToggleSpectateLeakPeekAndDoubleClick();
	TestExhaustiveCollapseStateMachineInvariants();
	TestStringBufDynamicGrowthAndShrink();
	TestChatKeyHotkeysAndFunctionKeys();
	TestResizeWithoutMoveOptionsResetPositionAnd4KScale();
	TestTypingIndicatorFormatterAndLocalSignal();
	TestChatAutoClosePolicyAndTypingFocusGuard();
	std::printf("ALL ForGloryOnlineChatUi TESTS PASSED (25/25)\n");
	return 0;
}
