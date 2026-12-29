#include "Cafe/Online/Smash4/Smash4ReplayOverlay.h"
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
	constexpr int32_t kJump10SecFrames = 600; // 10s at 60 fps

	bool s_manuallyHidden = false;
	bool s_draggingScrubber = false;
	float s_dragRatio = 0.0f;
	ImVec2 s_lastMousePos{ -1.0f, -1.0f };
	Clock::time_point s_lastMouseMove = Clock::now();
	bool s_mouseInitialized = false;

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

	// ---- Clean vector transport icons (BrawlOnline ReplayOverlayUI restraint) ----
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

	void AddShadowText(ImDrawList* dl, ImFont* font, float sz, ImVec2 pos, ImU32 col, const char* text)
	{
		dl->AddText(font, sz, ImVec2(pos.x + 1.0f, pos.y + 1.0f), IM_COL32(0, 0, 0, 180), text);
		dl->AddText(font, sz, pos, col, text);
	}
} // namespace

void Render(const Vector2f& windowSize, float fontSize)
{
	const auto hud = Rollback::GetReplayPlaybackHudState();
	if (!hud.active || hud.totalFrames == 0u)
		return;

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
			Rollback::ReplayControlTogglePause();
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
	if (mouseInBar || s_draggingScrubber)
		s_lastMouseMove = now;

	const bool idleExpired = (now - s_lastMouseMove) >= kAutoHideIdleDuration;
	const bool showBar = !s_manuallyHidden && (hud.paused || hud.seeking || hud.reachedEnd || s_draggingScrubber || !idleExpired);
	if (!showBar)
		return;

	// Compact dark monochrome floating bar with subtle 1px outline (zero colored accent bars)
	// so the scrubber and time readout stay crisp over bottom fighter nameplates and bright stages.
	dl->AddRectFilled(
		ImVec2(barX0, barY0),
		ImVec2(barX0 + barW, barY1),
		IM_COL32(12, 14, 20, 232),
		barRad);
	dl->AddRect(
		ImVec2(barX0, barY0),
		ImVec2(barX0 + barW, barY1),
		IM_COL32(255, 255, 255, 36),
		barRad,
		0,
		1.0f);

	// Invisible ImGui hit window covering the bottom playback bar so clicks never leak.
	ImGui::SetNextWindowPos(ImVec2(barX0, barY0), ImGuiCond_Always);
	ImGui::SetNextWindowSize(ImVec2(barW, barH), ImGuiCond_Always);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	const ImGuiWindowFlags winFlags =
		ImGuiWindowFlags_NoDecoration |
		ImGuiWindowFlags_NoBackground |
		ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoFocusOnAppearing |
		ImGuiWindowFlags_NoNav;

	if (ImGui::Begin("##Smash4ReplayBar", nullptr, winFlags))
	{
		// ---- 1. Clickable & draggable timeline scrubber ----
		const float scrubH = 14.0f * sc;
		const float trackH = 3.5f * sc;
		const float scrubY0 = barY0 + 6.0f * sc;
		const float trackY = scrubY0 + scrubH * 0.5f;

		ImGui::SetCursorPos(ImVec2(contentX0 - barX0, scrubY0 - barY0));
		ImGui::InvisibleButton("##ReplayScrubber", ImVec2(contentW, scrubH));
		const bool scrubHovered = ImGui::IsItemHovered();
		const bool scrubActive = ImGui::IsItemActive();

		const float liveRatio = (maxFrame > 0)
			? std::clamp(static_cast<float>(clampedFrame) / static_cast<float>(maxFrame), 0.0f, 1.0f)
			: 0.0f;

		if (scrubActive)
		{
			s_draggingScrubber = true;
			s_dragRatio = std::clamp((io.MousePos.x - contentX0) / contentW, 0.0f, 1.0f);
		}
		else if (s_draggingScrubber)
		{
			s_draggingScrubber = false;
			const int32_t targetF = static_cast<int32_t>(std::lround(s_dragRatio * static_cast<float>(maxFrame)));
			Rollback::ReplayControlSeekToFrame(targetF);
		}

		const float shownRatio = s_draggingScrubber ? s_dragRatio : liveRatio;
		const float effTrackH = (scrubHovered || s_draggingScrubber) ? (trackH * 1.45f) : trackH;
		const float fillX = contentX0 + contentW * shownRatio;

		dl->AddRectFilled(
			ImVec2(contentX0, trackY - effTrackH * 0.5f),
			ImVec2(contentX0 + contentW, trackY + effTrackH * 0.5f),
			IM_COL32(255, 255, 255, 68),
			effTrackH * 0.5f);
		if (fillX > contentX0 + 1.0f)
		{
			dl->AddRectFilled(
				ImVec2(contentX0, trackY - effTrackH * 0.5f),
				ImVec2(fillX, trackY + effTrackH * 0.5f),
				IM_COL32(242, 244, 248, 250),
				effTrackH * 0.5f);
		}
		const float thumbR = (scrubHovered || s_draggingScrubber) ? (6.0f * sc) : (4.2f * sc);
		dl->AddCircleFilled(ImVec2(fillX, trackY), thumbR, pal.textPrimary, 18);

		// Hover / drag timestamp tooltip above the floating bar.
		if (scrubHovered || s_draggingScrubber)
		{
			const float hoverRatio = s_draggingScrubber
				? s_dragRatio
				: std::clamp((io.MousePos.x - contentX0) / contentW, 0.0f, 1.0f);
			const int32_t hoverFrame = static_cast<int32_t>(std::lround(hoverRatio * static_cast<float>(maxFrame)));
			const std::string tip = FormatClock60(hoverFrame);
			const float tipSz = std::clamp(13.0f * sc, 11.0f, 24.0f);
			const ImVec2 ts = smallFont->CalcTextSizeA(tipSz, FLT_MAX, 0.0f, tip.c_str());
			const float tx = std::clamp(contentX0 + contentW * hoverRatio - ts.x * 0.5f, contentX0, contentX0 + contentW - ts.x);
			const float ty = barY0 - ts.y - 8.0f * sc;
			dl->AddRectFilled(
				ImVec2(tx - 6.0f * sc, ty - 3.0f * sc),
				ImVec2(tx + ts.x + 6.0f * sc, ty + ts.y + 3.0f * sc),
				IM_COL32(14, 16, 22, 236),
				4.0f * sc);
			dl->AddRect(
				ImVec2(tx - 6.0f * sc, ty - 3.0f * sc),
				ImVec2(tx + ts.x + 6.0f * sc, ty + ts.y + 3.0f * sc),
				IM_COL32(255, 255, 255, 36),
				4.0f * sc,
				0,
				1.0f);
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

		auto drawTextButton = [&](const char* id, float x, float w, const char* text, ImU32 textCol, bool subtlePill) -> bool {
			ImGui::SetCursorPos(ImVec2(x - barX0, rowY - barY0));
			const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, btnH));
			const bool hovered = ImGui::IsItemHovered();
			if (hovered || subtlePill)
			{
				const ImU32 bg = subtlePill
					? (hovered ? IM_COL32(64, 70, 84, 242) : IM_COL32(42, 46, 56, 224))
					: IM_COL32(255, 255, 255, 40);
				dl->AddRectFilled(ImVec2(x, rowY), ImVec2(x + w, rowY + btnH), bg, btnRad);
				if (subtlePill)
				{
					const ImU32 bdr = hovered ? IM_COL32(255, 255, 255, 64) : IM_COL32(255, 255, 255, 36);
					dl->AddRect(ImVec2(x, rowY), ImVec2(x + w, rowY + btnH), bdr, btnRad, 0, 1.0f);
				}
			}
			const ImVec2 ts = smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, text);
			AddShadowText(dl, smallFont, labelSz,
				ImVec2(x + (w - ts.x) * 0.5f, rowY + (btnH - ts.y) * 0.5f),
				hovered ? txtPrimary : textCol,
				text);
			return clicked;
		};

		float cx = contentX0;

		// Play / Pause icon button
		{
			ImGui::SetCursorPos(ImVec2(cx - barX0, rowY - barY0));
			if (ImGui::InvisibleButton("##ReplayPlayPause", ImVec2(iconBtnW, btnH)))
				Rollback::ReplayControlTogglePause();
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

		// -10s / -1f / +1f / +10s plain-text transport buttons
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
		cx += jumpW + gap * 1.8f;

		// Time readout: MM:SS / MM:SS
		const int32_t displayFrame = s_draggingScrubber
			? static_cast<int32_t>(std::lround(s_dragRatio * static_cast<float>(maxFrame)))
			: clampedFrame;
		const std::string timeText = FormatClock60(displayFrame) + " / " + FormatClock60(maxFrame);
		const ImVec2 timeSz = smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, timeText.c_str());
		AddShadowText(dl, smallFont, labelSz,
			ImVec2(cx, rowY + (btnH - timeSz.y) * 0.5f),
			txtPrimary, timeText.c_str());

		// Right-aligned symmetric button pills: Speed, Hide (H), Exit.
		const float pillPadX = 10.0f * sc;
		const std::string speedLbl = FormatSpeedLabel(hud.speed);
		const float exitW = std::max(54.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Exit").x) + 2.0f * pillPadX);
		const float hideW = std::max(74.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, "Hide (H)").x) + 2.0f * pillPadX);
		const float speedW = std::max(54.0f * sc, std::ceil(smallFont->CalcTextSizeA(labelSz, FLT_MAX, 0.0f, speedLbl.c_str()).x) + 2.0f * pillPadX);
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
	ImGui::End();
	ImGui::PopStyleVar(2);
}

} // namespace Smash4ReplayOverlay
