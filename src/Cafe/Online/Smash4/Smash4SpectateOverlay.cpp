// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"

#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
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
		const auto fonts = Smash4Theme::GetFonts();
		const float sc = std::clamp(safe.scale, 0.55f, 3.0f);
		const float fontPx = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(safe.h, sc, 100);
		ImFont* uiFont = fonts.small ? fonts.small : (fonts.body ? fonts.body : ImGui::GetFont());
		if (!uiFont)
			return;

		const float savedFontScale = uiFont->Scale;
		const float baseSz = (uiFont->FontSize > 0.0f) ? uiFont->FontSize : 14.0f;
		uiFont->Scale = savedFontScale * std::clamp(fontPx / baseSz, 0.45f, 2.5f);
		ImGui::PushFont(uiFont);

		const float padX = std::round(10.0f * sc);
		const float padY = std::round(5.0f * sc);
		const float gap = std::round(8.0f * sc);
		const float dotRadius = std::max(3.5f, std::round(4.0f * sc));
		const float dotSlotW = plan.showRedDot ? (dotRadius * 2.0f + std::round(6.0f * sc)) : 0.0f;

		const float badgeW = ImGui::CalcTextSize(plan.badgeLabel.c_str()).x;
		const std::string viewerText = plan.viewersLabel.empty() ? std::string{} : (plan.viewersLabel + " watching");
		const float viewerW = viewerText.empty() ? 0.0f : (gap + ImGui::CalcTextSize(viewerText.c_str()).x);
		const char* exitLabel = "Exit";
		const float exitBtnPadX = std::round(8.0f * sc);
		const float exitW = gap + ImGui::CalcTextSize(exitLabel).x + 2.0f * exitBtnPadX;
		const float totalW = 2.0f * padX + dotSlotW + badgeW + viewerW + exitW + std::round(4.0f * sc);
		const float pillH = fontPx + 2.0f * padY + std::round(2.0f * sc);

		const PillBounds bounds = ComputeTopRightPillBounds(safe, totalW, pillH);

		ImGui::SetNextWindowPos(ImVec2(bounds.x0, bounds.y0), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(bounds.x1 - bounds.x0, bounds.y1 - bounds.y0), ImGuiCond_Always);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(pal.cardFillSoft));
		ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(pal.cardBorder));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.textPrimary));
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.19f, 0.22f, 0.90f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.29f, 0.34f, 0.96f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.34f, 0.35f, 0.40f, 1.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, std::round(5.0f * sc));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, std::round(3.0f * sc));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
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
			if (plan.showRedDot)
			{
				const ImVec2 cur = ImGui::GetCursorScreenPos();
				const float cy = cur.y + fontPx * 0.5f;
				dl->AddCircleFilled(ImVec2(cur.x + dotRadius, cy), dotRadius, pal.accentRanked, 16);
				ImGui::Dummy(ImVec2(dotRadius * 2.0f, fontPx));
				ImGui::SameLine(0.0f, std::round(6.0f * sc));
			}

			if (plan.clickableGoLive)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.accentGold));
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(std::round(4.0f * sc), 0.0f));
				if (ImGui::Button(plan.badgeLabel.c_str()))
					Smash4Spectate::RequestCatchUpToLive();
				ImGui::PopStyleVar();
				ImGui::PopStyleColor();
			}
			else
			{
				const ImU32 labelCol = (snap.phase == Smash4Spectate::UiPillPhase::kBuffering ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kLoading ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kBetweenGames)
					? pal.textSecondary
					: (snap.phase == Smash4Spectate::UiPillPhase::kError ? pal.accentCoral : pal.textPrimary);
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(labelCol));
				ImGui::TextUnformatted(plan.badgeLabel.c_str());
				ImGui::PopStyleColor();
			}

			if (!viewerText.empty())
			{
				ImGui::SameLine(0.0f, gap);
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(pal.textSecondary));
				ImGui::TextUnformatted(viewerText.c_str());
				ImGui::PopStyleColor();
			}

			ImGui::SameLine(0.0f, gap);
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(exitBtnPadX, 0.0f));
			if (ImGui::Button(exitLabel))
				Smash4Spectate::RequestExitSpectate();
			ImGui::PopStyleVar();
		}
		ImGui::End();

		ImGui::PopStyleVar(5);
		ImGui::PopStyleColor(6);
		ImGui::PopFont();
		uiFont->Scale = savedFontScale;
#endif
	}
} // namespace Smash4SpectateOverlay
