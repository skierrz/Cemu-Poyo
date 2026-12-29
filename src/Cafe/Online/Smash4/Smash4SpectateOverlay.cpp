// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"

#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "imgui/imgui_extension.h"
#include <imgui.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace Smash4SpectateOverlay
{
	PillTextPlan BuildPillTextPlan(const Smash4Spectate::OverlaySnapshot& snap)
	{
		PillTextPlan plan{};
		if (snap.viewers > 0u)
			plan.viewersLabel = std::to_string(snap.viewers);

		switch (snap.phase)
		{
		case Smash4Spectate::UiPillPhase::kLive:
			plan.showRedDot = true;
			plan.badgeLabel = "LIVE";
			break;
		case Smash4Spectate::UiPillPhase::kBehindLive:
		{
			const int lagSec = std::max(1, static_cast<int>(std::lround(snap.liveLagSeconds)));
			plan.showRedDot = false;
			plan.clickableGoLive = !snap.catchingUp;
			char buf[32]{};
			std::snprintf(buf, sizeof(buf), "GO LIVE -%ds", lagSec);
			plan.badgeLabel = buf;
			break;
		}
		case Smash4Spectate::UiPillPhase::kBuffering:
		case Smash4Spectate::UiPillPhase::kLoading:
			plan.showAmberDot = true;
			plan.badgeLabel = "BUFFERING";
			break;
		case Smash4Spectate::UiPillPhase::kBetweenGames:
			plan.badgeLabel = snap.banner.empty() ? "NEXT GAME SOON" : snap.banner;
			break;
		case Smash4Spectate::UiPillPhase::kEnded:
			plan.badgeLabel = snap.banner.empty() ? "ENDED" : snap.banner;
			break;
		case Smash4Spectate::UiPillPhase::kError:
			plan.badgeLabel = "STREAM ERROR";
			break;
		case Smash4Spectate::UiPillPhase::kHidden:
		default:
			break;
		}
		return plan;
	}

	std::string BuildEndCountdownText(const Smash4Spectate::OverlaySnapshot& snap)
	{
		if (!snap.endCountdownActive)
			return {};
		const uint32_t sec = std::clamp<uint32_t>(snap.endCountdownSecondsLeft, 1u, 5u);
		char buf[96]{};
		if (snap.endCountdownAutoPlay)
			std::snprintf(buf, sizeof(buf), "Next game in %u s", sec);
		else
			std::snprintf(buf, sizeof(buf), "Closing in %u s - press any key to stay", sec);
		return std::string(buf);
	}

	std::string BuildBusyWaitExplainerText(const Smash4Spectate::OverlaySnapshot& snap)
	{
		if (!snap.showBusyConnectionExplainer)
			return {};
		return "Waiting for data... The stream pauses while the players' connection is busy.";
	}

	std::string BuildCatchupText(const Smash4Spectate::OverlaySnapshot& snap)
	{
		if (!snap.catchingUp)
			return {};
		if (snap.catchupSlow)
			return "Catching up slowly";
		const uint32_t pct = std::min<uint32_t>(snap.catchupPercent, 99u);
		char buf[96]{};
		if (snap.catchupEtaSeconds > 0u)
			std::snprintf(buf, sizeof(buf), "Catching up to live (%u%%) - about %u s", pct, snap.catchupEtaSeconds);
		else
			std::snprintf(buf, sizeof(buf), "Catching up to live (%u%%)", pct);
		return std::string(buf);
	}

	PillBounds ComputeTopRightPillBounds(const SafeRect& safe, float contentWidth, float pillHeight) noexcept
	{
		const float sc = (std::isfinite(safe.scale) && safe.scale > 0.0f) ? std::clamp(safe.scale, 0.55f, 3.0f) : 1.0f;
		const float marginX = std::round(12.0f * sc);
		// Sit cleanly beneath Smash 4's top-right match timer (~29..68 virtual px at 720p base).
		const float topOffset = std::round(78.0f * sc);
		const float maxW = std::max(80.0f, safe.w - 2.0f * marginX);
		const float w = std::min(std::ceil(std::max(40.0f, contentWidth)), maxW);
		const float h = std::ceil(std::max(22.0f, pillHeight));
		PillBounds b{};
		b.x1 = std::round(safe.x + safe.w - marginX);
		b.x0 = std::round(b.x1 - w);
		b.y0 = std::round(safe.y + topOffset);
		b.y1 = std::round(b.y0 + h);
		return b;
	}

	PillBounds ComputeBottomCenterPillBounds(const SafeRect& safe, float contentWidth, float pillHeight) noexcept
	{
		const float sc = (std::isfinite(safe.scale) && safe.scale > 0.0f) ? std::clamp(safe.scale, 0.55f, 3.0f) : 1.0f;
		const float marginX = std::round(16.0f * sc);
		const float bottomOffset = std::round(96.0f * sc);
		const float maxW = std::max(120.0f, safe.w - 2.0f * marginX);
		const float w = std::min(std::ceil(std::max(60.0f, contentWidth)), maxW);
		const float h = std::ceil(std::max(24.0f, pillHeight));
		PillBounds b{};
		b.x0 = std::round(safe.x + (safe.w - w) * 0.5f);
		b.x1 = std::round(b.x0 + w);
		b.y1 = std::round(safe.y + safe.h - bottomOffset);
		b.y0 = std::round(b.y1 - h);
		return b;
	}

	void RenderSpectateOverlay(const SafeRect& safe)
	{
#if defined(CEMU_SPECTATE_HEADLESS_TEST)
		(void)safe;
		return;
#else
		if (!Smash4Spectate::IsEnabled())
			return;
		const auto snap = Smash4Spectate::GetOverlaySnapshot();
		if (!snap.active || snap.phase == Smash4Spectate::UiPillPhase::kHidden)
			return;

		const PillTextPlan plan = BuildPillTextPlan(snap);
		if (plan.badgeLabel.empty())
			return;

		const auto& pal = Smash4Theme::GetPalette();
		const float sc = std::clamp(safe.scale, 0.55f, 3.0f);
		const float fontPx = ForGloryOnline::OnlineChatUi::ComputeSpectateHudFontPx(safe.h);
		ImFont* uiFont = ImGui_GetFont(std::round(fontPx));
		if (!uiFont)
		{
			const auto fonts = Smash4Theme::GetFonts();
			uiFont = fonts.small ? fonts.small : (fonts.body ? fonts.body : ImGui::GetFont());
		}
		if (!uiFont)
			return;

		const float savedFontScale = uiFont->Scale;
		const float baseSz = (uiFont->FontSize > 0.0f) ? uiFont->FontSize : 14.0f;
		const float desiredScale = (std::fabs(baseSz - fontPx) <= 0.6f)
			? 1.0f
			: std::clamp(fontPx / baseSz, 0.45f, 2.5f);
		uiFont->Scale = savedFontScale * desiredScale;
		ImGui::PushFont(uiFont);

		const float padX = std::round(10.0f * sc);
		const float padY = std::round(4.0f * sc);
		const float exitBtnPadX = std::round(9.0f * sc);
		const float exitBtnPadY = std::round(3.0f * sc);
		const float goLivePadX = std::round(6.0f * sc);
		const float gap = std::round(8.0f * sc);
		const float dotGap = std::round(6.0f * sc);
		const bool hasDot = plan.showRedDot || plan.showAmberDot;
		const float dotRadius = std::max(3.5f, std::round(4.0f * sc));
		const float dotSlotW = hasDot ? (dotRadius * 2.0f + dotGap) : 0.0f;

		const float badgeTextW = std::ceil(ImGui::CalcTextSize(plan.badgeLabel.c_str()).x);
		const float badgeSlotW = plan.clickableGoLive ? (badgeTextW + 2.0f * goLivePadX) : badgeTextW;
		const std::string viewerText = plan.viewersLabel.empty() ? std::string{} : (plan.viewersLabel + " watching");
		const float viewerSlotW = viewerText.empty() ? 0.0f : (gap + std::ceil(ImGui::CalcTextSize(viewerText.c_str()).x));
		const char* exitLabel = "Exit";
		const float exitBtnW = std::ceil(ImGui::CalcTextSize(exitLabel).x) + 2.0f * exitBtnPadX;
		const float totalW = 2.0f * padX + dotSlotW + badgeSlotW + viewerSlotW + gap + exitBtnW;
		const float rowH = std::max(1.0f, ImGui::GetFontSize()) + 2.0f * exitBtnPadY;
		const float pillH = rowH + 2.0f * padY;

		const PillBounds bounds = ComputeTopRightPillBounds(safe, totalW, pillH);

		ImGui::SetNextWindowPos(ImVec2(bounds.x0, bounds.y0), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(bounds.x1 - bounds.x0, bounds.y1 - bounds.y0), ImGuiCond_Always);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(14.0f / 255.0f, 16.0f / 255.0f, 22.0f / 255.0f, 0.90f));
		ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(242.0f / 255.0f, 244.0f / 255.0f, 248.0f / 255.0f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(42.0f / 255.0f, 46.0f / 255.0f, 56.0f / 255.0f, 0.92f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(64.0f / 255.0f, 70.0f / 255.0f, 84.0f / 255.0f, 0.98f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(78.0f / 255.0f, 84.0f / 255.0f, 100.0f / 255.0f, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, std::round(6.0f * sc));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, std::round(4.0f * sc));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(exitBtnPadX, exitBtnPadY));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, 0.0f));

		constexpr ImGuiWindowFlags kFlags =
			ImGuiWindowFlags_NoTitleBar |
			ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoScrollbar |
			ImGuiWindowFlags_NoScrollWithMouse |
			ImGuiWindowFlags_NoCollapse |
			ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoFocusOnAppearing |
			ImGuiWindowFlags_NoNav;

		if (ImGui::Begin("##4GloryLiveSpectatePill", nullptr, kFlags))
		{
			ImDrawList* dl = ImGui::GetWindowDrawList();
			const float frameH = ImGui::GetFrameHeight();
			if (hasDot)
			{
				const ImVec2 cur = ImGui::GetCursorScreenPos();
				const float cy = cur.y + frameH * 0.5f;
				const ImU32 dotCol = plan.showRedDot
					? IM_COL32(236, 72, 78, 255)
					: IM_COL32(245, 184, 65, 255);
				dl->AddCircleFilled(ImVec2(cur.x + dotRadius, cy), dotRadius, dotCol, 16);
				ImGui::Dummy(ImVec2(dotRadius * 2.0f, frameH));
				ImGui::SameLine(0.0f, dotGap);
			}

			if (plan.clickableGoLive)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.accentGold));
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(goLivePadX, exitBtnPadY));
				if (ImGui::Button(plan.badgeLabel.c_str(), ImVec2(badgeSlotW, frameH)))
					Smash4Spectate::RequestCatchUpToLive();
				ImGui::PopStyleVar();
				ImGui::PopStyleColor();
			}
			else
			{
				const ImU32 labelCol = (snap.phase == Smash4Spectate::UiPillPhase::kBuffering ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kLoading ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kBetweenGames)
					? IM_COL32(230, 234, 242, 255)
					: (snap.phase == Smash4Spectate::UiPillPhase::kError ? pal.accentCoral : IM_COL32(242, 244, 248, 255));
				ImGui::AlignTextToFramePadding();
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(labelCol));
				ImGui::TextUnformatted(plan.badgeLabel.c_str());
				ImGui::PopStyleColor();
			}

			if (!viewerText.empty())
			{
				ImGui::SameLine(0.0f, gap);
				ImGui::AlignTextToFramePadding();
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(198.0f / 255.0f, 204.0f / 255.0f, 218.0f / 255.0f, 1.0f));
				ImGui::TextUnformatted(viewerText.c_str());
				ImGui::PopStyleColor();
			}

			ImGui::SameLine(0.0f, gap);
			const float alignedExitX = ImGui::GetWindowWidth() - padX - exitBtnW;
			if (alignedExitX > ImGui::GetCursorPosX())
				ImGui::SetCursorPosX(alignedExitX);
			if (ImGui::Button(exitLabel, ImVec2(exitBtnW, frameH)))
				Smash4Spectate::RequestExitSpectate();
		}
		ImGui::End();

		// Secondary centered monochrome floating pill (5s cancellable end countdown, 15s busy explainer,
		// or catch-up %/ETA with click-canvas-to-watch-here). Zero colored accent bars.
		const std::string countdownText = BuildEndCountdownText(snap);
		const std::string busyText = countdownText.empty() ? BuildBusyWaitExplainerText(snap) : std::string{};
		const std::string catchupText = (countdownText.empty() && busyText.empty()) ? BuildCatchupText(snap) : std::string{};

		if (!countdownText.empty())
		{
			// Any keyboard key press (outside text inputs) cancels the 5-second end countdown.
			if (!ImGui::GetIO().WantTextInput)
			{
				for (int k = ImGuiKey_Tab; k <= ImGuiKey_KeypadEqual; ++k)
				{
					if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false))
					{
						Smash4Spectate::CancelEndCountdown();
						break;
					}
				}
			}
			const char* cancelX = "X";
			const float xBtnW = std::ceil(ImGui::CalcTextSize(cancelX).x) + 2.0f * exitBtnPadX;
			const float msgW = std::ceil(ImGui::CalcTextSize(countdownText.c_str()).x);
			const float centerW = 2.0f * padX + msgW + gap + xBtnW;
			const PillBounds cb = ComputeBottomCenterPillBounds(safe, centerW, pillH);
			ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);
			if (ImGui::Begin("##4GlorySpectateEndCountdownPill", nullptr, kFlags))
			{
				const float frameH = ImGui::GetFrameHeight();
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(countdownText.c_str());
				ImGui::SameLine(0.0f, gap);
				if (ImGui::Button(cancelX, ImVec2(xBtnW, frameH)))
					Smash4Spectate::CancelEndCountdown();
			}
			ImGui::End();
		}
		else if (!busyText.empty())
		{
			const float msgW = std::ceil(ImGui::CalcTextSize(busyText.c_str()).x);
			const float centerW = 2.0f * padX + msgW;
			const PillBounds cb = ComputeBottomCenterPillBounds(safe, centerW, pillH);
			ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);
			if (ImGui::Begin("##4GlorySpectateBusyExplainerPill", nullptr, kFlags))
			{
				ImGui::AlignTextToFramePadding();
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(218.0f / 255.0f, 222.0f / 255.0f, 232.0f / 255.0f, 1.0f));
				ImGui::TextUnformatted(busyText.c_str());
				ImGui::PopStyleColor();
			}
			ImGui::End();
		}
		else if (!catchupText.empty())
		{
			const char* clickHint = "Click to watch here";
			const float msgW = std::ceil(ImGui::CalcTextSize(catchupText.c_str()).x);
			const float hintW = std::ceil(ImGui::CalcTextSize(clickHint).x);
			const float centerW = 2.0f * padX + msgW + gap + hintW;
			const PillBounds cb = ComputeBottomCenterPillBounds(safe, centerW, pillH);
			ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);
			if (ImGui::Begin("##4GlorySpectateCatchupPill", nullptr, kFlags))
			{
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(catchupText.c_str());
				ImGui::SameLine(0.0f, gap);
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(180.0f / 255.0f, 188.0f / 255.0f, 204.0f / 255.0f, 1.0f));
				ImGui::TextUnformatted(clickHint);
				ImGui::PopStyleColor();
			}
			ImGui::End();

			// Clicking anywhere on the game canvas (outside overlay/chat windows) drops catch-up to 1x right here.
			if (!ImGui::GetIO().WantCaptureMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				Smash4Spectate::CancelCatchUpAndWatchHere();
		}

		ImGui::PopStyleVar(8);
		ImGui::PopStyleColor(6);
		ImGui::PopFont();
		uiFont->Scale = savedFontScale;
#endif
	}
} // namespace Smash4SpectateOverlay
