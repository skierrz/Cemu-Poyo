#include "Cafe/Online/Smash4/Smash4ReplayOverlay.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Rollback/Rollback.h"
#include "imgui/imgui_extension.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

namespace Smash4ReplayOverlay
{
namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr std::array<float, 5> kSpeedPresets = { 0.25f, 0.5f, 1.0f, 2.0f, 4.0f };
	constexpr auto kAutoHideIdleDuration = std::chrono::seconds(3);
	constexpr int32_t kJump10SecFrames = 600;     // 10s at 60 fps
	constexpr int32_t kClipBeforeFrames = 1200;   // 20s default pre-roll (BrawlOnline parity)
	constexpr int32_t kMinClipFrames = 60;        // 1s minimum clip duration
	constexpr float kHandleDragThresholdPx = 4.0f;

	bool s_manuallyHidden = false;
	bool s_draggingScrubber = false;
	float s_dragRatio = 0.0f;
	ImVec2 s_lastMousePos{ -1.0f, -1.0f };
	Clock::time_point s_lastMouseMove = Clock::now();
	bool s_mouseInitialized = false;

	// Seek-bar Clip mode state (BrawlOnline ReplayOverlayUI restraint).
	bool s_clipMode = false;
	std::string s_clipReplayPath;
	int32_t s_clipStart = 0;
	int32_t s_clipEnd = 60;
	int s_clipHandle = 0;          // 0 = none, 1 = start handle, 2 = end handle
	float s_clipPressX = 0.0f;
	bool s_clipDragged = false;

	ImU32 WithAlpha(ImU32 col, int alpha) noexcept
	{
		return (col & ~IM_COL32_A_MASK) | (static_cast<ImU32>(std::clamp(alpha, 0, 255)) << IM_COL32_A_SHIFT);
	}

	std::string FormatClock60(int32_t frames)
	{
		const int32_t totalSec = std::max<int32_t>(frames, 0) / 60;
		const int32_t mins = totalSec / 60;
		const int32_t secs = totalSec % 60;
		char buf[32]{};
		std::snprintf(buf, sizeof(buf), "%d:%02d", mins, secs);
		return std::string(buf);
	}

	std::string FormatClipLabel(int32_t startFrame, int32_t endFrame)
	{
		const int32_t durSec = std::max<int32_t>(1, (endFrame - startFrame + 30) / 60);
		char buf[64]{};
		std::snprintf(buf, sizeof(buf), "Clip %s - %s (%d s)",
		              FormatClock60(startFrame).c_str(),
		              FormatClock60(endFrame).c_str(),
		              durSec);
		return std::string(buf);
	}

	std::string FormatSpeedLabel(float speed)
	{
		if (std::fabs(speed - 0.25f) < 0.05f) return "0.25x";
		if (std::fabs(speed - 0.5f) < 0.05f)  return "0.5x";
		if (std::fabs(speed - 1.0f) < 0.05f)  return "1x";
		if (std::fabs(speed - 2.0f) < 0.05f)  return "2x";
		if (std::fabs(speed - 4.0f) < 0.05f)  return "4x";
		char buf[16]{};
		std::snprintf(buf, sizeof(buf), "%.2gx", static_cast<double>(speed));
		return std::string(buf);
	}

	float CycleSpeedPreset(float current, int delta) noexcept
	{
		size_t bestIdx = 2u; // 1x
		float bestDiff = 100.0f;
		for (size_t i = 0; i < kSpeedPresets.size(); ++i)
		{
			const float d = std::fabs(kSpeedPresets[i] - current);
			if (d < bestDiff)
			{
				bestDiff = d;
				bestIdx = i;
			}
		}
		if (delta > 0)
			return kSpeedPresets[(bestIdx + 1u) % kSpeedPresets.size()];
		if (delta < 0)
			return kSpeedPresets[(bestIdx + kSpeedPresets.size() - 1u) % kSpeedPresets.size()];
		return kSpeedPresets[bestIdx];
	}

	void ExitClipMode()
	{
		s_clipMode = false;
		s_clipHandle = 0;
		s_clipDragged = false;
		Rollback::ReplayControlSetPlaybackStop(-1);
	}

	// ---- Clean vector transport & clip icons (BrawlOnline ReplayOverlayUI restraint) ----
	void DrawIconPlay(ImDrawList* dl, ImVec2 c, float s, ImU32 col)
	{
		const float h = s * 0.58f;
		const float w = h * 0.86f;
		const float x = c.x - w * 0.38f;
		dl->AddTriangleFilled(ImVec2(x, c.y - h * 0.5f), ImVec2(x, c.y + h * 0.5f), ImVec2(x + w, c.y), col);
	}

	void DrawIconPause(ImDrawList* dl, ImVec2 c, float s, ImU32 col)
	{
		const float h = s * 0.58f;
		const float w = s * 0.19f;
		const float gap = s * 0.16f;
		const float r = w * 0.25f;
		dl->AddRectFilled(ImVec2(c.x - gap * 0.5f - w, c.y - h * 0.5f), ImVec2(c.x - gap * 0.5f, c.y + h * 0.5f), col, r);
		dl->AddRectFilled(ImVec2(c.x + gap * 0.5f, c.y - h * 0.5f), ImVec2(c.x + gap * 0.5f + w, c.y + h * 0.5f), col, r);
	}

	void DrawIconScissors(ImDrawList* dl, ImVec2 c, float s, ImU32 col)
	{
		const float r = s * 0.16f;
		const float t = std::max(1.2f, s * 0.085f);
		const ImVec2 ringTop(c.x - s * 0.24f, c.y - s * 0.20f);
		const ImVec2 ringBot(c.x - s * 0.24f, c.y + s * 0.20f);
		dl->AddCircle(ringTop, r, col, 12, t);
		dl->AddCircle(ringBot, r, col, 12, t);
		dl->AddLine(ImVec2(ringTop.x + r * 0.85f, ringTop.y + r * 0.35f), ImVec2(c.x + s * 0.34f, c.y + s * 0.24f), col, t);
		dl->AddLine(ImVec2(ringBot.x + r * 0.85f, ringBot.y - r * 0.35f), ImVec2(c.x + s * 0.34f, c.y - s * 0.24f), col, t);
	}

	void DrawStar(ImDrawList* dl, ImVec2 c, float r, ImU32 col)
	{
		constexpr float kPi = 3.14159265358979323846f;
		ImVec2 pts[10]{};
		for (int i = 0; i < 10; ++i)
		{
			const float a = -kPi * 0.5f + static_cast<float>(i) * (kPi / 5.0f);
			const float rad = (i % 2 == 0) ? r : (r * 0.44f);
			pts[i] = ImVec2(c.x + std::cos(a) * rad, c.y + std::sin(a) * rad);
		}
		for (int i = 0; i < 5; ++i)
		{
			dl->AddTriangleFilled(c, pts[i * 2], pts[(i * 2 + 1) % 10], col);
			dl->AddTriangleFilled(c, pts[(i * 2 + 1) % 10], pts[(i * 2 + 2) % 10], col);
		}
	}

	void AddShadowText(ImDrawList* dl, ImFont* font, float sz, ImVec2 pos, ImU32 col, const char* text)
	{
		dl->AddText(font, sz, ImVec2(pos.x + 1.0f, pos.y + 1.0f), IM_COL32(0, 0, 0, 180), text);
		dl->AddText(font, sz, pos, col, text);
	}

	void RenderTopRightToasts(ImDrawList* dl,
	                          ImFont* smallFont,
	                          float gx, float gy, float gw, float sc,
	                          const Smash4Online::ReplayOverlaySnapshot& snap)
	{
		const float toastW = 248.0f * sc;
		const float padX = 12.0f * sc;
		const float padY = 8.0f * sc;
		const float gapY = 8.0f * sc;
		const float rad = 6.0f * sc;
		const float titleSz = std::clamp(13.0f * sc, 11.0f, 24.0f);
		const float subSz = std::clamp(12.0f * sc, 10.5f, 22.0f);
		const float tx0 = gx + gw - 20.0f * sc - toastW;
		float ty = gy + 16.0f * sc;

		// Subtle monochrome local feedback toast ("Clip Saved" / "Rendering...").
		if (snap.localToastActive && !snap.localToastText.empty())
		{
			const ImVec2 ts = smallFont->CalcTextSizeA(titleSz, FLT_MAX, 0.0f, snap.localToastText.c_str());
			const float pillW = std::max(118.0f * sc, ts.x + 2.0f * padX);
			const float pillH = ts.y + 2.0f * padY;
			const float px0 = gx + gw - 20.0f * sc - pillW;
			dl->AddRectFilled(ImVec2(px0, ty), ImVec2(px0 + pillW, ty + pillH), IM_COL32(12, 14, 20, 232), rad);
			dl->AddRect(ImVec2(px0, ty), ImVec2(px0 + pillW, ty + pillH), IM_COL32(255, 255, 255, 42), rad, 0, 1.0f);
			AddShadowText(dl, smallFont, titleSz,
			              ImVec2(px0 + (pillW - ts.x) * 0.5f, ty + (pillH - ts.y) * 0.5f),
			              IM_COL32(244, 246, 250, 255),
			              snap.localToastText.c_str());
			ty += pillH + gapY;
		}

		// Launcher render progress toasts from `<comm>.overlay.json` (monochrome restraint, zero side-tab bars).
		int shownCount = 0;
		for (auto it = snap.toasts.rbegin(); it != snap.toasts.rend() && shownCount < 3; ++it)
		{
			const auto& t = *it;
			if (!t.toast)
				continue;
			++shownCount;

			const bool isRendering = (t.state == "rendering" || t.state == "queued");
			const bool isError = (t.state == "error");
			const float btnH = (t.folder ? 24.0f * sc : 0.0f);
			const float progH = (isRendering ? 3.0f * sc : 0.0f);
			const float cardH = padY * 2.0f + titleSz + 4.0f * sc + subSz +
			                    (t.folder ? (6.0f * sc + btnH) : 0.0f) +
			                    (isRendering ? (6.0f * sc + progH) : 0.0f);

			dl->AddRectFilled(ImVec2(tx0, ty), ImVec2(tx0 + toastW, ty + cardH), IM_COL32(12, 14, 20, 232), rad);
			dl->AddRect(ImVec2(tx0, ty), ImVec2(tx0 + toastW, ty + cardH),
			            isError ? IM_COL32(255, 110, 110, 110) : IM_COL32(255, 255, 255, 38),
			            rad, 0, 1.0f);

			const std::string title = t.label.empty() ? "Replay Clip" : t.label;
			const std::string sub = t.text.empty() ? (isRendering ? "Rendering..." : "Saved") : t.text;
			AddShadowText(dl, smallFont, titleSz, ImVec2(tx0 + padX, ty + padY), IM_COL32(244, 246, 250, 255), title.c_str());
			const ImU32 subCol = isError ? IM_COL32(255, 128, 128, 240) : IM_COL32(204, 210, 222, 235);
			AddShadowText(dl, smallFont, subSz, ImVec2(tx0 + padX, ty + padY + titleSz + 4.0f * sc), subCol, sub.c_str());

			if (isRendering)
			{
				const float py = ty + cardH - padY - progH;
				const float pw = toastW - 2.0f * padX;
				dl->AddRectFilled(ImVec2(tx0 + padX, py), ImVec2(tx0 + padX + pw, py + progH), IM_COL32(255, 255, 255, 42), progH * 0.5f);
				const float fillW = std::max(pw * std::clamp(t.progress, 0.0f, 1.0f), (t.state == "queued" ? 0.0f : 6.0f * sc));
				if (fillW > 0.5f)
					dl->AddRectFilled(ImVec2(tx0 + padX, py), ImVec2(tx0 + padX + fillW, py + progH), IM_COL32(242, 244, 248, 245), progH * 0.5f);
			}

			if (t.folder && !t.id.empty())
			{
				const float by = ty + cardH - padY - btnH;
				const float bw = toastW - 2.0f * padX;
				ImGui::SetNextWindowPos(ImVec2(tx0 + padX, by), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(bw, btnH), ImGuiCond_Always);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
				ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
				const ImGuiWindowFlags toastWinFlags =
					ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
					ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
				const std::string winId = "##ReplayToastBtn_" + t.id;
				if (ImGui::Begin(winId.c_str(), nullptr, toastWinFlags))
				{
					const bool clicked = ImGui::InvisibleButton("##OpenFolder", ImVec2(bw, btnH));
					const bool hovered = ImGui::IsItemHovered();
					dl->AddRectFilled(ImVec2(tx0 + padX, by), ImVec2(tx0 + padX + bw, by + btnH),
					                  hovered ? IM_COL32(64, 70, 84, 242) : IM_COL32(42, 46, 56, 224),
					                  4.0f * sc);
					dl->AddRect(ImVec2(tx0 + padX, by), ImVec2(tx0 + padX + bw, by + btnH),
					            IM_COL32(255, 255, 255, 42), 4.0f * sc, 0, 1.0f);
					const char* lbl = "Show in folder";
					const ImVec2 ls = smallFont->CalcTextSizeA(subSz, FLT_MAX, 0.0f, lbl);
					AddShadowText(dl, smallFont, subSz,
					              ImVec2(tx0 + padX + (bw - ls.x) * 0.5f, by + (btnH - ls.y) * 0.5f),
					              IM_COL32(244, 246, 250, 255), lbl);
					if (clicked)
						Smash4Online::NotifyReplayShowRender(t.id);
				}
				ImGui::End();
				ImGui::PopStyleVar(2);
			}

			ty += cardH + gapY;
		}
	}
} // namespace

void Render(const Vector2f& windowSize, float fontSize)
{
	const auto hud = Rollback::GetReplayPlaybackHudState();
	if (!hud.active || hud.totalFrames == 0u || hud.renderMode)
		return;

	// Reset clip mode if playback switched to a different replay file.
	if (s_clipMode && s_clipReplayPath != hud.replayPath)
		ExitClipMode();

	Smash4Theme::RequestLoad();
	const auto& pal = Smash4Theme::GetPalette();
	const auto s4f = Smash4Theme::GetFonts();
	ImFont* baseFont = ImGui_GetFont(fontSize);
	ImFont* bodyFont = s4f.body ? s4f.body : baseFont;
	ImFont* smallFont = s4f.small ? s4f.small : bodyFont;
	if (!bodyFont || !smallFont)
		return;

	const float winW = windowSize.x;
	const float winH = windowSize.y;
	float gw = winW;
	float gh = winW * (9.0f / 16.0f);
	if (gh > winH)
	{
		gh = winH;
		gw = winH * (16.0f / 9.0f);
	}
	const float gx = (winW - gw) * 0.5f;
	const float gy = (winH - gh) * 0.5f;
	const float sc = std::clamp(gh / 720.0f, 0.55f, 3.0f);

	ImDrawList* dl = ImGui::GetForegroundDrawList();
	const ImGuiIO& io = ImGui::GetIO();
	const auto now = Clock::now();
	const auto overlaySnap = Smash4Online::GetReplayOverlaySnapshot();

	// Always render active top-right monochrome toasts (even while bottom seek bar is auto-hidden).
	RenderTopRightToasts(dl, smallFont, gx, gy, gw, sc, overlaySnap);

	// Track mouse movement for 3s auto-hide.
	if (!s_mouseInitialized)
	{
		s_mouseInitialized = true;
		s_lastMousePos = io.MousePos;
		s_lastMouseMove = now;
	}
	else if (std::fabs(io.MousePos.x - s_lastMousePos.x) > 1.5f ||
	         std::fabs(io.MousePos.y - s_lastMousePos.y) > 1.5f ||
	         ImGui::IsMouseClicked(ImGuiMouseButton_Left))
	{
		s_lastMousePos = io.MousePos;
		s_lastMouseMove = now;
	}

	// Keyboard transport shortcuts (when not typing into any text input).
	if (!io.WantTextInput)
	{
		if (ImGui::IsKeyPressed(ImGuiKey_H, false) || ImGui::IsKeyPressed(ImGuiKey_Minus, false))
		{
			s_manuallyHidden = !s_manuallyHidden;
			s_lastMouseMove = now;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
		{
			if (s_clipMode && hud.paused && hud.currentFrame >= s_clipEnd - 1)
			{
				Rollback::ReplayControlSeekToFrame(s_clipStart);
				Rollback::ReplayControlSetPaused(false);
			}
			else
			{
				Rollback::ReplayControlTogglePause();
			}
			s_lastMouseMove = now;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_Period, true) ||
		    (!io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_RightArrow, true)))
		{
			Rollback::ReplayControlStepForward(1);
			s_lastMouseMove = now;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_Comma, true) ||
		    (!io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true)))
		{
			Rollback::ReplayControlStepBackward(1);
			s_lastMouseMove = now;
		}
		if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_RightArrow, true))
		{
			Rollback::ReplayControlSeekRelative(kJump10SecFrames);
			s_lastMouseMove = now;
		}
		if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true))
		{
			Rollback::ReplayControlSeekRelative(-kJump10SecFrames);
			s_lastMouseMove = now;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false))
		{
			Rollback::ReplayControlSetSpeed(CycleSpeedPreset(hud.speed, +1));
			s_lastMouseMove = now;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false))
		{
			Rollback::ReplayControlSetSpeed(CycleSpeedPreset(hud.speed, -1));
			s_lastMouseMove = now;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		{
			if (s_clipMode)
				ExitClipMode();
			else
				Rollback::ReplayControlRequestExit();
		}
	}

	// Whisper-quiet frameless notice ONLY on genuine S4SD / checksum sync drift.
	if (hud.driftCount > 0u)
	{
		const float noticeSz = std::clamp(13.0f * sc, 11.0f, 26.0f);
		const float nx = gx + 18.0f * sc;
		const float ny = gy + 14.0f * sc;
		const ImU32 driftCol = IM_COL32(255, 108, 108, 235);
		AddShadowText(dl, smallFont, noticeSz, ImVec2(nx, ny), driftCol, "Sync drift detected");
	}

	const int32_t maxFrame = (hud.endFrame > 0 && static_cast<uint32_t>(hud.endFrame) < hud.totalFrames)
		? hud.endFrame
		: static_cast<int32_t>(hud.totalFrames);
	const int32_t clampedFrame = std::clamp<int32_t>(hud.currentFrame, 0, std::max<int32_t>(1, maxFrame));

	const float padX = 24.0f * sc;
	const float innerPadX = 14.0f * sc;
	const float barH = 58.0f * sc;
	const float barX0 = gx + padX;
	const float barX1 = gx + gw - padX;
	const float barW = std::max(280.0f * sc, barX1 - barX0);
	const float barY1 = gy + gh - 8.0f * sc;
	const float barY0 = barY1 - barH;
	const float barRad = 8.0f * sc;
	const float contentX0 = barX0 + innerPadX;
	const float contentW = std::max(220.0f * sc, barW - 2.0f * innerPadX);

	const bool mouseInBar = (io.MousePos.x >= barX0 - 12.0f * sc && io.MousePos.x <= barX0 + barW + 12.0f * sc &&
	                         io.MousePos.y >= barY0 - 16.0f * sc && io.MousePos.y <= gy + gh);
	if (mouseInBar || s_draggingScrubber || s_clipMode)
		s_lastMouseMove = now;

	const bool idleExpired = (now - s_lastMouseMove) >= kAutoHideIdleDuration;
	const bool showBar = !s_manuallyHidden && (hud.paused || hud.seeking || hud.reachedEnd || s_draggingScrubber || s_clipMode || !idleExpired);
	if (!showBar)
		return;

	// Compact dark monochrome floating bar with subtle 1px outline (zero colored accent bars).
	dl->AddRectFilled(ImVec2(barX0, barY0), ImVec2(barX0 + barW, barY1), IM_COL32(12, 14, 20, 232), barRad);
	dl->AddRect(ImVec2(barX0, barY0), ImVec2(barX0 + barW, barY1), IM_COL32(255, 255, 255, 36), barRad, 0, 1.0f);

	ImGui::SetNextWindowPos(ImVec2(barX0, barY0), ImGuiCond_Always);
	ImGui::SetNextWindowSize(ImVec2(barW, barH), ImGuiCond_Always);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	const ImGuiWindowFlags winFlags =
		ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
		ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;

	if (ImGui::Begin("##Smash4ReplayBar", nullptr, winFlags))
	{
		// ---- 1. Clickable & draggable timeline scrubber + clip trim handles + gold stars ----
		const float scrubH = 14.0f * sc;
		const float trackH = 3.5f * sc;
		const float scrubY0 = barY0 + 6.0f * sc;
		const float trackY = scrubY0 + scrubH * 0.5f;

		ImGui::SetCursorPos(ImVec2(contentX0 - barX0, scrubY0 - barY0));
		ImGui::InvisibleButton("##ReplayScrubber", ImVec2(contentW, scrubH));
		const bool scrubHovered = ImGui::IsItemHovered();
		const bool scrubActive = ImGui::IsItemActive();

		const float safeMaxF = static_cast<float>(std::max<int32_t>(1, maxFrame));
		const float liveRatio = std::clamp(static_cast<float>(clampedFrame) / safeMaxF, 0.0f, 1.0f);
		const float clipStartX = contentX0 + contentW * std::clamp(static_cast<float>(s_clipStart) / safeMaxF, 0.0f, 1.0f);
		const float clipEndX = contentX0 + contentW * std::clamp(static_cast<float>(s_clipEnd) / safeMaxF, 0.0f, 1.0f);
		const float handleHitR = 9.0f * sc;

		if (s_clipMode && ImGui::IsItemActivated())
		{
			const float mx = io.MousePos.x;
			const float dStart = std::fabs(mx - clipStartX);
			const float dEnd = std::fabs(mx - clipEndX);
			if (dStart <= handleHitR && dStart <= dEnd)
			{
				s_clipHandle = 1;
				s_clipPressX = mx;
				s_clipDragged = false;
			}
			else if (dEnd <= handleHitR)
			{
				s_clipHandle = 2;
				s_clipPressX = mx;
				s_clipDragged = false;
			}
			else
			{
				s_clipHandle = 0;
			}
		}

		if (s_clipMode && s_clipHandle != 0)
		{
			if (scrubActive)
			{
				if (!s_clipDragged && std::fabs(io.MousePos.x - s_clipPressX) >= kHandleDragThresholdPx * sc)
					s_clipDragged = true;
				if (s_clipDragged)
				{
					const float ratio = std::clamp((io.MousePos.x - contentX0) / contentW, 0.0f, 1.0f);
					const int32_t frame = static_cast<int32_t>(std::lround(ratio * safeMaxF));
					if (s_clipHandle == 1)
						s_clipStart = std::clamp<int32_t>(frame, 0, std::max<int32_t>(0, s_clipEnd - kMinClipFrames));
					else
						s_clipEnd = std::clamp<int32_t>(frame, std::min<int32_t>(maxFrame, s_clipStart + kMinClipFrames), maxFrame);
				}
			}
			else
			{
				const int32_t previewFrame = (s_clipHandle == 1) ? s_clipStart : s_clipEnd;
				Rollback::ReplayControlSetPlaybackStop(s_clipEnd);
				Rollback::ReplayControlSetPaused(true);
				Rollback::ReplayControlSeekToFrame(previewFrame);
				s_clipHandle = 0;
				s_clipDragged = false;
			}
		}
		else if (scrubActive)
		{
			s_draggingScrubber = true;
			s_dragRatio = std::clamp((io.MousePos.x - contentX0) / contentW, 0.0f, 1.0f);
		}
		else if (s_draggingScrubber)
		{
			s_draggingScrubber = false;
			int32_t targetF = static_cast<int32_t>(std::lround(s_dragRatio * safeMaxF));
			// Clicking directly on a gold star jumps cleanly to that highlight/clip's start frame.
			if (!s_clipMode)
			{
				const float clickX = contentX0 + contentW * s_dragRatio;
				for (const auto& m : overlaySnap.marks)
				{
					if (!m.path.empty() && m.path != hud.replayPath)
						continue;
					const float starX = contentX0 + contentW * std::clamp(static_cast<float>(m.startFrame) / safeMaxF, 0.0f, 1.0f);
					if (std::fabs(clickX - starX) <= 8.0f * sc)
					{
						targetF = m.startFrame;
						break;
					}
				}
			}
			Rollback::ReplayControlSeekToFrame(targetF);
		}

		const float shownRatio = s_draggingScrubber ? s_dragRatio : liveRatio;
		const float effTrackH = (scrubHovered || s_draggingScrubber || s_clipMode) ? (trackH * 1.45f) : trackH;
		const float fillX = contentX0 + contentW * shownRatio;

		dl->AddRectFilled(
			ImVec2(contentX0, trackY - effTrackH * 0.5f),
			ImVec2(contentX0 + contentW, trackY + effTrackH * 0.5f),
			IM_COL32(255, 255, 255, 68),
			effTrackH * 0.5f);

		if (s_clipMode)
		{
			const float cx0 = contentX0 + contentW * std::clamp(static_cast<float>(s_clipStart) / safeMaxF, 0.0f, 1.0f);
			const float cx1 = contentX0 + contentW * std::clamp(static_cast<float>(s_clipEnd) / safeMaxF, 0.0f, 1.0f);
			if (cx1 > cx0 + 1.0f)
			{
				dl->AddRectFilled(
					ImVec2(cx0, trackY - effTrackH * 0.7f),
					ImVec2(cx1, trackY + effTrackH * 0.7f),
					IM_COL32(242, 244, 248, 220),
					effTrackH * 0.5f);
			}
			// Crisp vertical clip-range trim handles
			const float gripW = 4.0f * sc;
			const float gripH = 13.0f * sc;
			dl->AddRectFilled(ImVec2(cx0 - gripW * 0.5f, trackY - gripH * 0.5f),
			                  ImVec2(cx0 + gripW * 0.5f, trackY + gripH * 0.5f),
			                  IM_COL32(255, 255, 255, 255), 2.0f * sc);
			dl->AddRectFilled(ImVec2(cx1 - gripW * 0.5f, trackY - gripH * 0.5f),
			                  ImVec2(cx1 + gripW * 0.5f, trackY + gripH * 0.5f),
			                  IM_COL32(255, 255, 255, 255), 2.0f * sc);
		}
		else
		{
			if (fillX > contentX0 + 1.0f)
			{
				dl->AddRectFilled(
					ImVec2(contentX0, trackY - effTrackH * 0.5f),
					ImVec2(fillX, trackY + effTrackH * 0.5f),
					IM_COL32(242, 244, 248, 250),
					effTrackH * 0.5f);
			}
			// Gold highlight/clip stars along the scrubber (BrawlOnline parity).
			for (const auto& m : overlaySnap.marks)
			{
				if (!m.path.empty() && m.path != hud.replayPath)
					continue;
				const float sx = contentX0 + contentW * std::clamp(static_cast<float>(m.startFrame) / safeMaxF, 0.0f, 1.0f);
				DrawStar(dl, ImVec2(sx, trackY), 4.6f * sc, IM_COL32(246, 200, 76, 245));
			}
		}

		const float thumbR = (scrubHovered || s_draggingScrubber) ? (6.0f * sc) : (4.2f * sc);
		dl->AddCircleFilled(ImVec2(fillX, trackY), thumbR, pal.textPrimary, 18);

		// Hover / drag timestamp tooltip above the floating bar.
		if (scrubHovered || s_draggingScrubber || s_clipHandle != 0)
		{
			const float hoverRatio = s_draggingScrubber
				? s_dragRatio
				: std::clamp((io.MousePos.x - contentX0) / contentW, 0.0f, 1.0f);
			const int32_t hoverFrame = (s_clipHandle == 1)
				? s_clipStart
				: (s_clipHandle == 2)
					? s_clipEnd
					: static_cast<int32_t>(std::lround(hoverRatio * safeMaxF));
			const std::string tip = FormatClock60(hoverFrame);
			const float tipSz = std::clamp(13.0f * sc, 11.0f, 24.0f);
			const ImVec2 ts = smallFont->CalcTextSizeA(tipSz, FLT_MAX, 0.0f, tip.c_str());
			const float tipX = (s_clipHandle == 1) ? clipStartX : (s_clipHandle == 2) ? clipEndX : (contentX0 + contentW * hoverRatio);
			const float tx = std::clamp(tipX - ts.x * 0.5f, contentX0, contentX0 + contentW - ts.x);
			const float ty = barY0 - ts.y - 8.0f * sc;
			dl->AddRectFilled(
				ImVec2(tx - 6.0f * sc, ty - 3.0f * sc),
				ImVec2(tx + ts.x + 6.0f * sc, ty + ts.y + 3.0f * sc),
				IM_COL32(14, 16, 22, 236), 4.0f * sc);
			dl->AddRect(
				ImVec2(tx - 6.0f * sc, ty - 3.0f * sc),
				ImVec2(tx + ts.x + 6.0f * sc, ty + ts.y + 3.0f * sc),
				IM_COL32(255, 255, 255, 36), 4.0f * sc, 0, 1.0f);
			dl->AddText(smallFont, tipSz, ImVec2(tx, ty), pal.textPrimary, tip.c_str());
		}

		// ---- 2. Control Row ----
		const float rowY = scrubY0 + scrubH + 4.0f * sc;
		const float btnH = 28.0f * sc;
		const float iconBtnW = 32.0f * sc;
		const float gap = 6.0f * sc;
		const float labelSz = std::clamp(13.5f * sc, 12.0f, 26.0f);
		const float smallSz = std::clamp(12.5f * sc, 11.0f, 24.0f);
		const float btnRad = 5.0f * sc;
		const ImU32 txtPrimary = IM_COL32(244, 246, 250, 255);
		const ImU32 txtSecondary = IM_COL32(212, 218, 228, 255);

		auto drawTextButton = [&](const char* id, float x, float w, const char* text, ImU32 textCol, bool subtlePill, bool emphasis = false) -> bool {
			ImGui::SetCursorPos(ImVec2(x - barX0, rowY - barY0));
			const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, btnH));
			const bool hovered = ImGui::IsItemHovered();
			if (hovered || subtlePill || emphasis)
			{
				const ImU32 bg = emphasis
					? (hovered ? IM_COL32(244, 246, 250, 255) : IM_COL32(226, 230, 238, 245))
					: subtlePill
						? (hovered ? IM_COL32(64, 70, 84, 242) : IM_COL32(42, 46, 56, 224))
						: IM_COL32(255, 255, 255, 40);
				dl->AddRectFilled(ImVec2(x, rowY), ImVec2(x + w, rowY + btnH), bg, btnRad);
				if (subtlePill && !emphasis)
				{
					const ImU32 bdr = hovered ? IM_COL32(255, 255, 255, 64) : IM_COL32(255, 255, 255, 36);
					dl->AddRect(ImVec2(x, rowY), ImVec2(x + w, rowY + btnH), bdr, btnRad, 0, 1.0f);
				}
			}
			const ImVec2 ts = smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, text);
			const ImU32 finalTextCol = emphasis ? IM_COL32(14, 16, 22, 255) : (hovered ? txtPrimary : textCol);
			if (emphasis)
				dl->AddText(smallFont, labelSz, ImVec2(x + (w - ts.x) * 0.5f, rowY + (btnH - ts.y) * 0.5f), finalTextCol, text);
			else
				AddShadowText(dl, smallFont, labelSz, ImVec2(x + (w - ts.x) * 0.5f, rowY + (btnH - ts.y) * 0.5f), finalTextCol, text);
			return clicked;
		};

		float cx = contentX0;

		// Play / Pause icon button
		{
			ImGui::SetCursorPos(ImVec2(cx - barX0, rowY - barY0));
			if (ImGui::InvisibleButton("##ReplayPlayPause", ImVec2(iconBtnW, btnH)))
			{
				if (s_clipMode && hud.paused && hud.currentFrame >= s_clipEnd - 1)
				{
					Rollback::ReplayControlSeekToFrame(s_clipStart);
					Rollback::ReplayControlSetPaused(false);
				}
				else
				{
					Rollback::ReplayControlTogglePause();
				}
			}
			const bool hovered = ImGui::IsItemHovered();
			if (hovered)
				dl->AddRectFilled(ImVec2(cx, rowY), ImVec2(cx + iconBtnW, rowY + btnH), IM_COL32(255, 255, 255, 40), btnRad);
			const ImVec2 center(cx + iconBtnW * 0.5f, rowY + btnH * 0.5f);
			if (hud.paused || hud.reachedEnd)
				DrawIconPlay(dl, center, 18.0f * sc, txtPrimary);
			else
				DrawIconPause(dl, center, 18.0f * sc, txtPrimary);
			cx += iconBtnW + gap;
		}

		const float pillPadX = 10.0f * sc;
		if (s_clipMode)
		{
			// Clip mode bar: range readout + Cancel / Save as highlight / Render (w/ Music) / Render (No Music)
			const std::string rangeLbl = FormatClipLabel(s_clipStart, s_clipEnd);
			const ImVec2 rsz = smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, rangeLbl.c_str());
			AddShadowText(dl, smallFont, labelSz, ImVec2(cx, rowY + (btnH - rsz.y) * 0.5f), txtPrimary, rangeLbl.c_str());

			const float noMusicW = std::max(84.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "No Music").x) + 2.0f * pillPadX);
			const float renderW = std::max(122.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Render (w/ Music)").x) + 2.0f * pillPadX);
			const float saveW = std::max(114.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Save Highlight").x) + 2.0f * pillPadX);
			const float cancelW = std::max(68.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Cancel").x) + 2.0f * pillPadX);
			float rx = contentX0 + contentW;

			rx -= noMusicW;
			if (drawTextButton("##ClipRenderNoMusic", rx, noMusicW, "No Music", txtPrimary, true))
			{
				Smash4Online::NotifyReplayClipRenderRequested(hud.replayPath, s_clipStart, s_clipEnd, /*music=*/false, /*isManualClip=*/true, rangeLbl);
				ExitClipMode();
			}

			rx -= (gap + renderW);
			if (drawTextButton("##ClipRenderMusic", rx, renderW, "Render (w/ Music)", txtPrimary, true, /*emphasis=*/true))
			{
				Smash4Online::NotifyReplayClipRenderRequested(hud.replayPath, s_clipStart, s_clipEnd, /*music=*/true, /*isManualClip=*/true, rangeLbl);
				ExitClipMode();
			}

			rx -= (gap + saveW);
			if (drawTextButton("##ClipSave", rx, saveW, "Save Highlight", txtPrimary, true))
			{
				Smash4Online::NotifyReplayClipSaved(hud.replayPath, s_clipStart, s_clipEnd);
				ExitClipMode();
			}

			rx -= (gap + cancelW);
			if (drawTextButton("##ClipCancel", rx, cancelW, "Cancel", txtSecondary, true))
			{
				ExitClipMode();
			}
		}
		else
		{
			// Standard playback controls
			const float jumpW = 44.0f * sc;
			const float stepW = 36.0f * sc;
			if (drawTextButton("##ReplayBack10", cx, jumpW, "-10s", txtSecondary, false))
				Rollback::ReplayControlSeekRelative(-kJump10SecFrames);
			cx += jumpW + gap * 0.5f;

			if (drawTextButton("##ReplayStepBack", cx, stepW, "-1f", txtSecondary, false))
				Rollback::ReplayControlStepBackward(1);
			cx += stepW + gap * 0.5f;

			if (drawTextButton("##ReplayStepFwd", cx, stepW, "+1f", txtSecondary, false))
				Rollback::ReplayControlStepForward(1);
			cx += stepW + gap * 0.5f;

			if (drawTextButton("##ReplayFwd10", cx, jumpW, "+10s", txtSecondary, false))
				Rollback::ReplayControlSeekRelative(kJump10SecFrames);
			cx += jumpW + gap * 1.6f;

			// Time readout: MM:SS / MM:SS
			const int32_t displayFrame = s_draggingScrubber
				? static_cast<int32_t>(std::lround(s_dragRatio * safeMaxF))
				: clampedFrame;
			const std::string timeText = FormatClock60(displayFrame) + " / " + FormatClock60(maxFrame);
			const ImVec2 timeSz = smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, timeText.c_str());
			AddShadowText(dl, smallFont, labelSz, ImVec2(cx, rowY + (btnH - timeSz.y) * 0.5f), txtPrimary, timeText.c_str());

			// Right-aligned pills: Clip, Speed, Hide (H), Exit.
			const std::string speedLbl = FormatSpeedLabel(hud.speed);
			const float exitW = std::max(54.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Exit").x) + 2.0f * pillPadX);
			const float hideW = std::max(74.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Hide (H)").x) + 2.0f * pillPadX);
			const float speedW = std::max(54.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, speedLbl.c_str()).x) + 2.0f * pillPadX);
			const float clipW = std::max(68.0f * sc, 18.0f * sc + std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Clip").x) + 2.0f * pillPadX);
			float rx = contentX0 + contentW;

			rx -= exitW;
			if (drawTextButton("##ReplayExit", rx, exitW, "Exit", txtPrimary, true))
				Rollback::ReplayControlRequestExit();

			rx -= (gap + hideW);
			if (drawTextButton("##ReplayHide", rx, hideW, "Hide (H)", txtSecondary, true))
				s_manuallyHidden = true;

			rx -= (gap + speedW);
			const bool nonNormalSpeed = std::fabs(hud.speed - 1.0f) > 0.05f;
			if (drawTextButton("##ReplaySpeed", rx, speedW, speedLbl.c_str(),
			                   nonNormalSpeed ? txtPrimary : txtSecondary, true))
			{
				Rollback::ReplayControlSetSpeed(CycleSpeedPreset(hud.speed, +1));
			}

			// Clip button (scissors icon + "Clip")
			rx -= (gap + clipW);
			if (maxFrame >= kMinClipFrames)
			{
				ImGui::SetCursorPos(ImVec2(rx - barX0, rowY - barY0));
				const bool clickedClip = ImGui::InvisibleButton("##ReplayEnterClip", ImVec2(clipW, btnH));
				const bool hoveredClip = ImGui::IsItemHovered();
				dl->AddRectFilled(ImVec2(rx, rowY), ImVec2(rx + clipW, rowY + btnH),
				                  hoveredClip ? IM_COL32(64, 70, 84, 242) : IM_COL32(42, 46, 56, 224), btnRad);
				dl->AddRect(ImVec2(rx, rowY), ImVec2(rx + clipW, rowY + btnH),
				            hoveredClip ? IM_COL32(255, 255, 255, 64) : IM_COL32(255, 255, 255, 36), btnRad, 0, 1.0f);
				const ImVec2 clipTxtSz = smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Clip");
				const float iconSz = 14.0f * sc;
				const float totalInner = iconSz + 5.0f * sc + clipTxtSz.x;
				const float ix = rx + (clipW - totalInner) * 0.5f;
				DrawIconScissors(dl, ImVec2(ix + iconSz * 0.5f, rowY + btnH * 0.5f), iconSz, hoveredClip ? txtPrimary : txtSecondary);
				AddShadowText(dl, smallFont, labelSz,
				              ImVec2(ix + iconSz + 5.0f * sc, rowY + (btnH - clipTxtSz.y) * 0.5f),
				              hoveredClip ? txtPrimary : txtSecondary, "Clip");
				if (clickedClip)
				{
					s_clipMode = true;
					s_clipReplayPath = hud.replayPath;
					s_clipEnd = std::clamp<int32_t>(std::max<int32_t>(clampedFrame, kMinClipFrames), kMinClipFrames, maxFrame);
					s_clipStart = std::clamp<int32_t>(s_clipEnd - kClipBeforeFrames, 0, std::max<int32_t>(0, s_clipEnd - kMinClipFrames));
					s_clipHandle = 0;
					s_clipDragged = false;
					Rollback::ReplayControlSetPlaybackStop(s_clipEnd);
					Rollback::ReplayControlSetPaused(true);
					Rollback::ReplayControlSeekToFrame(s_clipStart);
				}
			}

			// Subtle seeking label when fast-forwarding to a scrub target.
			if (hud.seeking)
			{
				const char* seekTxt = "Seeking...";
				const ImVec2 ss = smallFont->CalcTextSizeA(smallSz, FLT_MAX, 0.0f, seekTxt);
				const float sx = rx - gap * 1.8f - ss.x;
				if (sx > cx + timeSz.x + 12.0f * sc)
					AddShadowText(dl, smallFont, smallSz, ImVec2(sx, rowY + (btnH - ss.y) * 0.5f), WithAlpha(txtSecondary, 220), seekTxt);
			}
		}
	}
	ImGui::End();
	ImGui::PopStyleVar(2);
}

} // namespace Smash4ReplayOverlay
