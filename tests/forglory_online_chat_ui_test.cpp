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

// Stub for ForGloryOnlineChatUi.cpp's font cache lookup (falls back to default atlas font).
ImFont* ImGui_GetFont(float)
{
	return nullptr;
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
		// Crisp BrawlOnline scale: 14px at 720p, ~16.8px at 1080p, ~19.1px at 1440p,
		// capped at 22px at 4K (100% OS DPI) so text is crisp and readable at 1080p.
		const float px720 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(720.0f, 1.0f, 100);
		const float px1080 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1080.0f, 1.0f, 100);
		const float px1440 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1440.0f, 1.0f, 100);
		const float px4k = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(2160.0f, 1.0f, 100);
		CHAT_CHECK(std::fabs(px720 - 14.0f) < 0.05f);
		CHAT_CHECK(px1080 > 16.4f && px1080 < 17.3f);
		CHAT_CHECK(px1440 > 18.6f && px1440 < 19.6f);
		CHAT_CHECK(std::fabs(px4k - 22.0f) < 0.05f);

		// Hostile float safety (NaN / Inf / negative / zero).
		const float pxNan = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(
			std::numeric_limits<float>::quiet_NaN(), -1.0f, 100);
		CHAT_CHECK(std::isfinite(pxNan) && pxNan >= 13.5f && pxNan <= 22.0f);

		// Default state across CSS, SSS, and in-match is COLLAPSED compact 1-line bar.
		Harness h;
		h.StepFrame();
		h.StepFrame();
		bool vis = false, collapsed = false;
		float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(x0 >= 5.0f && x0 <= 9.0f);  // Clean CSS left inset without touching Go Back
		CHAT_CHECK(y0 >= 4.0f && y0 <= 7.0f);  // Clean 4-6px CSS top bezel margin
		CHAT_CHECK(x1 > x0 && y1 > y0 && (y1 - y0) < 48.0f);

		// In-match default also starts collapsed directly below top-left Ping with clean 6-8px gap.
		h.frame.onCss = false;
		h.frame.inMatch = true;
		const float pingH = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(1080.0f, 1.0f);
		const float chatOffset = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(1080.0f, 1.0f);
		CHAT_CHECK(pingH >= 20.0f && pingH < 40.0f);
		CHAT_CHECK(chatOffset >= pingH + 7.0f);
		const float pingBottomY = 8.0f + pingH;
		h.frame.topOffsetPx = chatOffset;
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && collapsed);
		CHAT_CHECK(x0 >= 7.0f && x0 <= 12.0f); // Left-aligned directly under Ping
		CHAT_CHECK(y0 >= pingBottomY + 6.0f);  // Clean 6-8px vertical gap below Ping strip above

		ForGloryOnline::OnlineChatUi::SetForceOpen(true);
		h.StepFrame();
		h.StepFrame();
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(vis, collapsed, x0, y0, x1, y1);
		CHAT_CHECK(vis && !collapsed);
		CHAT_CHECK(x0 >= 0.0f && x1 > x0 + 100.0f && y0 >= chatOffset - 0.5f && y1 > y0 + 50.0f);
		CHAT_CHECK(x1 < 1920.0f * 0.45f); // Default width stays compact top-left, never half the screen.

		std::printf("[PASS] TestBrawlOnlineFontScaleAndRenderedRect\n");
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
	std::printf("ALL ForGloryOnlineChatUi TESTS PASSED (8/8)\n");
	return 0;
}
