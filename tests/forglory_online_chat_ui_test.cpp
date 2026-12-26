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
#include "imgui/imgui_extension.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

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

		// BrawlOnline parity: Chat (T) MUST start collapsed as a compact 1-line bar on CSS,
		// SSS, and in-match gameplay (never covering portraits or playfield by default).
		ImGuiWindow* win = h.ChatWindow();
		CHAT_CHECK(win != nullptr);
		CHAT_CHECK(win->Collapsed);
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::ShowsLines());
		CHAT_CHECK(!ForGloryOnline::OnlineChatUi::IsTyping());
		CHAT_CHECK(!h.keyboardBlocked);

		// 1. Click expand triangle on collapsed pill.
		const ImVec2 expandBtn = h.CollapseButtonCenter(win);
		h.ClickAt(expandBtn);
		CHAT_CHECK(win->WantCollapseToggle);

		// Next frame must expand and STAY expanded (no double-toggle back to collapsed!).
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

		// 2. Click collapse triangle while open (advance past double-click window first).
		for (int i = 0; i < 30; ++i)
			h.StepFrame();
		const ImVec2 collapseBtn = h.CollapseButtonCenter(win);
		h.ClickAt(collapseBtn);
		CHAT_CHECK(win->WantCollapseToggle);

		// Next frame must collapse and STAY collapsed.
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
		// ~16.0px at 1440p, capped at 18.0px at 4K (100% OS DPI).
		const float px720 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(720.0f, 1.0f, 100);
		const float px1080 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1080.0f, 1.0f, 100);
		const float px1440 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1440.0f, 1.0f, 100);
		const float px4k = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(2160.0f, 1.0f, 100);
		CHAT_CHECK(std::fabs(px720 - 13.0f) < 0.05f);
		CHAT_CHECK(px1080 > 14.4f && px1080 < 15.0f);
		CHAT_CHECK(px1440 > 15.7f && px1440 < 16.3f);
		CHAT_CHECK(std::fabs(px4k - 18.0f) < 0.05f);

		// Hostile float safety (NaN / Inf / negative / zero).
		const float pxNan = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(
			std::numeric_limits<float>::quiet_NaN(), -1.0f, 100);
		CHAT_CHECK(std::isfinite(pxNan) && pxNan >= 12.0f && pxNan <= 18.0f);

		// Default state across CSS, SSS, and in-match is COLLAPSED compact 1-line bar.
		// On CSS, collapsed "> Chat (T)" anchors at bottom-right with zero overlap against
		// native top-left "(B) Go Back" [0..0.18*W, 0..0.10*H], top banner, roster grid, or P1 card.
		Harness h;
		h.StepFrame();
		h.StepFrame();
		bool vis = false, collapsed = false;
		float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(x0 >= 1920.0f * 0.80f && x1 <= 1920.0f - 6.0f);
		CHAT_CHECK(y0 >= 1080.0f * 0.955f && y1 <= 1080.0f - 2.0f);
		CHAT_CHECK(x1 > x0 && y1 > y0 && (y1 - y0) < 40.0f);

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
		CHAT_CHECK(x0 >= 7.0f && x1 > x0 + 100.0f && y0 >= pingY1 + 7.0f && y1 > y0 + 50.0f);
		CHAT_CHECK(x1 < 1920.0f * 0.45f);

		std::printf("[PASS] TestBrawlOnlineFontScaleAndRenderedRect\n");
	}

	// Regression for Flow 27 R2 microscopic "> Chat (T)" bug:
	// Frame 1 falls back to a large 28px Smash4Theme font before ImGui_GetFont(15) finishes precaching;
	// Frame 2+ switches to the 15px precached font. Collapsed title-bar font size MUST match target
	// ComputeChatFontPx() on BOTH Frame 1 and Frame 2+ at both 720p and 1080p (never stuck at 0.55x!).
	void TestCollapsedTitleBarFontScalingAcrossFontSwap()
	{
		for (const auto& [resW, resH] : std::array<std::pair<float, float>, 2>{ { { 1280.0f, 720.0f }, { 1920.0f, 1080.0f } } })
		{
			Harness h;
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

	void TestCssAnchorAvoidsGoBackAndMatchesCleanInMatchPill()
	{
		struct Case
		{
			float w;
			float h;
			float scale;
			bool isRoom;
		};
		const std::array<Case, 5> cases = { {
			{ 1280.0f, 720.0f, 1.0f, true },
			{ 1280.0f, 720.0f, 1.0f, false },
			{ 1280.0f, 720.0f, 1.25f, true },
			{ 1920.0f, 1080.0f, 1.0f, true },
			{ 1920.0f, 1080.0f, 1.0f, false },
		} };

		for (const auto& tc : cases)
		{
			Harness h;
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(tc.w, tc.h);
			h.frame.safeX = 0.0f;
			h.frame.safeY = 0.0f;
			h.frame.safeW = tc.w;
			h.frame.safeH = tc.h;
			h.frame.scale = tc.scale;
			h.frame.onCss = true;
			h.frame.inMatch = false;
			h.frame.onStageSelect = false;
			h.frame.isRoom = tc.isRoom;
			h.frame.topLeftBoxRightPx = 0.0f;
			h.frame.topOffsetPx = 0.0f;

			// 1. Collapsed CSS pill must stay inside safe viewport with 0.0 px overlap against:
			//    - native top-left "(B) Go Back" [0..0.18*W, 0..0.10*H]
			//    - top mode/stock/room-code banner [0..W, 0..0.114*H]
			//    - fighter portrait grid (Vanilla & 4xM) [0..W, 0.12*H..0.55*H]
			//    - P1 card & 4xM Buffer pill [0..0.265*W, 0.55*H..H]
			//    - Direct/Unranked Tap Z / Hold Z cue [0.38*W..0.62*W, 0.92*H..0.97*H]
			//    - P1-P4 nameplates [0..W, 0.87*H..0.935*H] and magnifying glass [0..W, 0.933*H..0.9585*H]
			h.StepFrame();
			h.StepFrame();
			bool vis = false, collapsed = false;
			float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, cx0, cy0, cx1, cy1);
			CHAT_CHECK(vis && collapsed);
			CHAT_CHECK(cx0 >= 0.0f && cx1 <= tc.w && cy0 >= 0.0f && cy1 <= tc.h);
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.0f, 0.0f, 0.18f * tc.w, 0.10f * tc.h));
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.0f, 0.0f, tc.w, 0.114f * tc.h));
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.0f, 0.12f * tc.h, tc.w, 0.55f * tc.h));
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.0f, 0.55f * tc.h, 0.265f * tc.w, tc.h));
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.38f * tc.w, 0.92f * tc.h, 0.62f * tc.w, 0.97f * tc.h));
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.0f, 0.87f * tc.h, tc.w, 0.935f * tc.h));
			CHAT_CHECK(!RectsOverlap(cx0, cy0, cx1, cy1, 0.0f, 0.933f * tc.h, tc.w, 0.9585f * tc.h));
			const float cssCollapsedW = cx1 - cx0;

			// 2. Expanded CSS default window must also avoid Go Back, top banner, portrait grid, and P1 card.
			ForGloryOnline::OnlineChatUi::SetForceOpen(true);
			h.StepFrame();
			h.StepFrame();
			float ex0 = 0.0f, ey0 = 0.0f, ex1 = 0.0f, ey1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, ex0, ey0, ex1, ey1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(ex0 >= 0.0f && ex1 <= tc.w && ey0 >= 0.0f && ey1 <= tc.h);
			CHAT_CHECK(!RectsOverlap(ex0, ey0, ex1, ey1, 0.0f, 0.0f, 0.18f * tc.w, 0.10f * tc.h));
			CHAT_CHECK(!RectsOverlap(ex0, ey0, ex1, ey1, 0.0f, 0.0f, tc.w, 0.114f * tc.h));
			CHAT_CHECK(!RectsOverlap(ex0, ey0, ex1, ey1, 0.0f, 0.12f * tc.h, tc.w, 0.55f * tc.h));
			CHAT_CHECK(!RectsOverlap(ex0, ey0, ex1, ey1, 0.0f, 0.55f * tc.h, 0.265f * tc.w, tc.h));

			// Re-collapse and transition into an active match.
			ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			h.StepFrame();
			h.StepFrame();
			// Capture clean CSS collapsed width after unread is cleared for 1:1 width parity check.
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, cx0, cy0, cx1, cy1);
			CHAT_CHECK(vis && collapsed);
			const float cleanCssCollapsedW = cx1 - cx0;
			CHAT_CHECK(cleanCssCollapsedW <= cssCollapsedW + 1.0f);

			// 3. In-Match transition must preserve the exact top-left Ping-above-Chat vertical stack
			//    and collapsed CSS pill width must match collapsed In-Match pill width (no stray "+" glyph).
			h.frame.onCss = false;
			h.frame.inMatch = true;
			const float pingH = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(tc.h, tc.scale);
			const float chatOffset = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(tc.h, tc.scale);
			const float padEdge = std::round(8.0f * tc.scale);
			const float pingY1 = padEdge + pingH;
			h.frame.topLeftBoxRightPx = 0.0f;
			h.frame.topOffsetPx = chatOffset;
			h.StepFrame();
			h.StepFrame();

			float mx0 = 0.0f, my0 = 0.0f, mx1 = 0.0f, my1 = 0.0f;
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, mx0, my0, mx1, my1);
			CHAT_CHECK(vis && collapsed);
			CHAT_CHECK(std::fabs(mx0 - padEdge) <= 1.0f);
			CHAT_CHECK(my0 >= pingY1 + std::round(7.0f * tc.scale));
			CHAT_CHECK(std::fabs(cleanCssCollapsedW - (mx1 - mx0)) <= 1.0f);

			// Expanded In-Match default window must still open cleanly top-left below Ping.
			ForGloryOnline::OnlineChatUi::SetForceOpen(true);
			h.StepFrame();
			h.StepFrame();
			ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, mx0, my0, mx1, my1);
			CHAT_CHECK(vis && !collapsed);
			CHAT_CHECK(std::fabs(mx0 - padEdge) <= 1.0f);
			CHAT_CHECK(my0 >= pingY1 + std::round(7.0f * tc.scale));
			CHAT_CHECK(mx1 < tc.w * 0.45f);
		}
		std::printf("[PASS] TestCssAnchorAvoidsGoBackAndMatchesCleanInMatchPill\n");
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
	TestCssAnchorAvoidsGoBackAndMatchesCleanInMatchPill();
	std::printf("ALL ForGloryOnlineChatUi TESTS PASSED (11/11)\n");
	return 0;
}
