// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"

#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "gui/interface/WindowSystem.h"
#include "imgui/imgui_extension.h"
#include "input/InputManager.h"
#include "input/emulated/EmulatedController.h"
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
#include "input/api/GameCube/GameCubeControllerProvider.h"
#endif
#include <imgui.h>
#endif

#include <algorithm>
#include <chrono>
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
			plan.showRedDot = false;
			if (snap.catchingUp)
			{
				plan.clickableGoLive = false;
				plan.badgeLabel = "CATCHING UP";
			}
			else
			{
				const int lagSec = std::max(1, static_cast<int>(std::lround(snap.liveLagSeconds)));
				plan.clickableGoLive = true;
				char buf[32]{};
				std::snprintf(buf, sizeof(buf), "GO LIVE -%ds", lagSec);
				plan.badgeLabel = buf;
			}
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
		case Smash4Spectate::UiPillPhase::kDlcStageStandby:
			plan.showAmberDot = true;
			plan.badgeLabel = "DLC STAGE";
			break;
		case Smash4Spectate::UiPillPhase::kHidden:
		default:
			break;
		}
		return plan;
	}

	std::string FormatGoLiveButtonId(const std::string& badgeLabel)
	{
		return badgeLabel + "###4GlorySpectateGoLiveBtn";
	}

	std::string BuildEndCountdownText(const Smash4Spectate::OverlaySnapshot& snap)
	{
		if (!snap.endCountdownActive || snap.isRoomWatch)
			return {};
		const uint32_t sec = std::clamp<uint32_t>(snap.endCountdownSecondsLeft, 1u, 5u);
		char buf[96]{};
		if (snap.endCountdownAutoPlay)
			std::snprintf(buf, sizeof(buf), "Next game in %us", sec);
		else
			std::snprintf(buf, sizeof(buf), "Stream ended - closing in %us", sec);
		return std::string(buf);
	}

	std::string BuildExitButtonText(bool isRoomWatch)
	{
		return isRoomWatch ? std::string("Hold (B) Return to Room") : std::string("Exit");
	}

	std::string BuildDlcStageStandbyText(const Smash4Spectate::OverlaySnapshot& snap)
	{
		if (snap.endCountdownActive || snap.phase != Smash4Spectate::UiPillPhase::kDlcStageStandby)
			return {};
		const uint32_t g = std::max<uint32_t>(1u, snap.gameNumber);
		if (snap.isRoomWatch)
		{
			return "Game " + std::to_string(g) +
			       " is on a DLC stage - waiting for the next base-stage game (or return to room)";
		}
		return "Game " + std::to_string(g) +
		       " is on a DLC stage - waiting for the next base-stage game (or close to return)";
	}

	std::string BuildBetweenGamesText(const Smash4Spectate::OverlaySnapshot& snap)
	{
		if (snap.endCountdownActive || snap.phase != Smash4Spectate::UiPillPhase::kBetweenGames)
			return {};
		return "Between games - waiting for next match...";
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
			std::snprintf(buf, sizeof(buf), "Catching up to live (%u%%) - about %us", pct, snap.catchupEtaSeconds);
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

	PillBounds ComputeTopCenterPillBounds(const SafeRect& safe, float contentWidth, float pillHeight) noexcept
	{
		const float sc = (std::isfinite(safe.scale) && safe.scale > 0.0f) ? std::clamp(safe.scale, 0.55f, 3.0f) : 1.0f;
		const float marginX = std::round(16.0f * sc);
		// Anchor in the upper-center safe band (y=18..48 at 720p): cleanly clear of Smash 4's
		// bottom 1P-4P fighter %/stock HUD (y>=560), above the top-right spectate pill (y=78),
		// and centered cleanly between top-left Chat (T) and Smash 4's top-right match timer.
		const float topOffset = std::round(18.0f * sc);
		const float maxW = std::max(120.0f, safe.w - 2.0f * marginX);
		const float w = std::min(std::ceil(std::max(60.0f, contentWidth)), maxW);
		const float h = std::ceil(std::max(24.0f, pillHeight));
		PillBounds b{};
		b.x0 = std::round(safe.x + (safe.w - w) * 0.5f);
		b.x1 = std::round(b.x0 + w);
		b.y0 = std::round(safe.y + topOffset);
		b.y1 = std::round(b.y0 + h);
		return b;
	}

	bool ShouldCancelCatchupOnCanvasClick(const CatchupClickInputs& in) noexcept
	{
		// Focus-click guard: clicking an unfocused window to bring it to foreground must NEVER
		// accidentally cancel catch-up.
		if (!in.appFocused || !in.appFocusedPrevFrame)
			return false;
		if (in.catchupPillClicked)
			return true;
		return in.mouseLeftClicked && !in.anyImGuiWindowHovered && !in.anyPopupOpen;
	}

	bool DetectCatchupCancelEdge(CatchupCancelTracker& tracker,
	                             bool catchingUpActive,
	                             bool wantTextInput,
	                             bool cancelButtonDown) noexcept
	{
		if (!catchingUpActive)
		{
			tracker = {};
			return false;
		}
		if (!tracker.armed)
		{
			tracker.armed = true;
			tracker.prevCancelButtonDown = cancelButtonDown;
			return false;
		}
		const bool rising = cancelButtonDown && !tracker.prevCancelButtonDown;
		tracker.prevCancelButtonDown = cancelButtonDown;
		return !wantTextInput && rising;
	}

	bool DetectRoomWatchHoldBExit(RoomWatchHoldBTracker& tracker,
	                              bool roomWatchActive,
	                              bool appFocused,
	                              bool wantTextInput,
	                              bool catchingUpActive,
	                              bool bDown,
	                              uint64_t nowMs,
	                              uint64_t holdMs) noexcept
	{
		if (!roomWatchActive || !appFocused || wantTextInput || catchingUpActive)
		{
			tracker = {};
			return false;
		}
		if (!tracker.armed)
		{
			// Require seeing B released at least once after entering RoomWatch or cancelling catch-up
			// so a held B button never triggers an unintended exit back to Room CSS.
			if (!bDown)
				tracker.armed = true;
			tracker.holding = false;
			tracker.holdStartMs = 0ull;
			return false;
		}
		if (!bDown)
		{
			tracker.holding = false;
			tracker.holdStartMs = 0ull;
			return false;
		}
		if (!tracker.holding)
		{
			tracker.holding = true;
			tracker.holdStartMs = nowMs;
			return false;
		}
		if (nowMs >= tracker.holdStartMs && (nowMs - tracker.holdStartMs) >= holdMs)
		{
			tracker = {};
			return true;
		}
		return false;
	}

	bool DetectEndCountdownCancelEdge(EndCountdownCancelTracker& tracker,
	                                  bool countdownActive,
	                                  bool wantTextInput,
	                                  const EndCountdownInputSnapshot& in) noexcept
	{
		if (!countdownActive)
		{
			tracker = {};
			return false;
		}
		if (!tracker.armed)
		{
			// Latch initial button state on the first countdown frame so a button already held
			// across match end does not immediately cancel before the player sees the countdown.
			tracker.armed = true;
			tracker.prevNavButtonsMask = in.navButtonsMask;
			tracker.prevEmuControllerButtons = in.emuControllerButtons;
			tracker.prevGcPortButtons = in.gcPortButtons;
			return false;
		}

		const bool navEdge = (in.navButtonsMask & ~tracker.prevNavButtonsMask) != 0u;
		bool emuEdge = false;
		for (size_t i = 0u; i < in.emuControllerButtons.size(); ++i)
		{
			if ((in.emuControllerButtons[i] & ~tracker.prevEmuControllerButtons[i]) != 0ull)
			{
				emuEdge = true;
				break;
			}
		}
		bool gcEdge = false;
		for (size_t p = 0u; p < in.gcPortButtons.size(); ++p)
		{
			if ((in.gcPortButtons[p] & ~tracker.prevGcPortButtons[p]) != 0u)
			{
				gcEdge = true;
				break;
			}
		}

		tracker.prevNavButtonsMask = in.navButtonsMask;
		tracker.prevEmuControllerButtons = in.emuControllerButtons;
		tracker.prevGcPortButtons = in.gcPortButtons;

		if (wantTextInput)
			return false;
		return in.anyKeyboardKeyPressed || in.anyImGuiGamepadKeyPressed || navEdge || emuEdge || gcEdge;
	}

#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
	namespace
	{
		bool PollHostCancelButtonDown(const ImGuiIO& io) noexcept
		{
			if ((io.NavInputs[ImGuiNavInput_Cancel] > 0.5f) ||
			    ImGui::IsKeyDown(ImGuiKey_GamepadFaceRight))
			{
				return true;
			}
			auto& im = InputManager::instance();
			const size_t emuCount = std::min<size_t>(InputManager::kMaxController, 8u);
			for (size_t i = 0u; i < emuCount; ++i)
			{
				const auto ec = im.get_controller(i);
				if (ec && ec->is_b_down())
					return true;
			}
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (auto provBase = im.get_api_provider(InputAPI::GameCube))
			{
				const auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				for (uint32 a = 0u; a < static_cast<uint32>(GameCubeControllerProvider::kMaxAdapters); ++a)
				{
					if (!prov->is_connected(a))
						continue;
					for (uint32 p = 0u; p < static_cast<uint32>(GameCube::kNumPorts); ++p)
					{
						if (!prov->device_connected(a, p))
							continue;
						const GameCube::PadStatus pad = prov->peek(a, p);
						if (pad.IsConnected() && (pad.buttons & GameCube::BTN_B) != 0u)
							return true;
					}
				}
			}
#endif
			return false;
		}
	} // namespace
#endif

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

		// Track window focus across frames so clicking an unfocused Cemu window to refocus it
		// never falsely cancels catch-up.
		const bool appFocused = WindowSystem::GetWindowInfo().app_active.load(std::memory_order_acquire);
		static bool s_prevAppFocused = false;
		const bool wasFocusedPrevFrame = s_prevAppFocused;
		s_prevAppFocused = appFocused;
		static EndCountdownCancelTracker s_countdownCancelTracker{};
		static CatchupCancelTracker s_catchupCancelTracker{};
		static RoomWatchHoldBTracker s_roomWatchHoldBTracker{};

		const ImGuiIO& rwIo = ImGui::GetIO();
		const bool hostBDown = PollHostCancelButtonDown(rwIo);
		const uint64_t steadyNowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		if (DetectRoomWatchHoldBExit(
			    s_roomWatchHoldBTracker,
			    snap.isRoomWatch,
			    appFocused,
			    rwIo.WantTextInput,
			    snap.catchingUp,
			    hostBDown,
			    steadyNowMs))
		{
			Smash4Spectate::RequestExitSpectate();
		}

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

		const float padX = std::round(11.0f * sc);
		const float padY = std::round(6.0f * sc);
		const float exitBtnPadX = std::round(9.0f * sc);
		const float exitBtnPadY = std::max(2.0f, std::round(2.5f * sc));
		const float goLivePadX = std::round(8.0f * sc);
		const float gap = std::round(8.0f * sc);
		const float dotGap = std::round(6.0f * sc);
		const bool hasDot = plan.showRedDot || plan.showAmberDot;
		const float dotRadius = std::max(3.5f, std::round(4.0f * sc));
		const float dotSlotW = hasDot ? (dotRadius * 2.0f + dotGap) : 0.0f;

		const float badgeTextW = std::ceil(ImGui::CalcTextSize(plan.badgeLabel.c_str()).x);
		const float badgeSlotW = plan.clickableGoLive ? (badgeTextW + 2.0f * goLivePadX) : badgeTextW;
		const std::string viewerText = (snap.isRoomWatch || plan.viewersLabel.empty())
			? std::string{}
			: (plan.viewersLabel + " watching");
		const float viewerSlotW = viewerText.empty() ? 0.0f : (gap + std::ceil(ImGui::CalcTextSize(viewerText.c_str()).x));
		const char* exitLabel = snap.isRoomWatch ? "Return to Room" : "Exit";
		const char* rwHoldPrefix = "Hold ";
		const float rwBadgeDia = std::round(std::max(14.0f, ImGui::GetFontSize() * 1.06f));
		const float rwBadgeGap = std::round(4.0f * sc);
		const float rwHoldW = snap.isRoomWatch ? std::ceil(ImGui::CalcTextSize(rwHoldPrefix).x) : 0.0f;
		const float rwTailW = std::ceil(ImGui::CalcTextSize(exitLabel).x);
		const float exitBtnW = snap.isRoomWatch
			? (2.0f * exitBtnPadX + rwHoldW + rwBadgeGap + rwBadgeDia + rwBadgeGap + rwTailW)
			: (rwTailW + 2.0f * exitBtnPadX);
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

		bool topRightPillHovered = false;
		if (ImGui::Begin("##4GloryLiveSpectatePill", nullptr, kFlags))
		{
			topRightPillHovered =
				ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
				                       ImGuiHoveredFlags_AllowWhenBlockedByPopup) ||
				ImGui::IsMouseHoveringRect(ImVec2(bounds.x0, bounds.y0), ImVec2(bounds.x1, bounds.y1), false);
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
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(54.0f / 255.0f, 48.0f / 255.0f, 34.0f / 255.0f, 0.92f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(78.0f / 255.0f, 68.0f / 255.0f, 44.0f / 255.0f, 0.98f));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(96.0f / 255.0f, 82.0f / 255.0f, 52.0f / 255.0f, 1.0f));
				ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(245.0f / 255.0f, 198.0f / 255.0f, 92.0f / 255.0f, 0.42f));
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(goLivePadX, exitBtnPadY));
				const std::string goLiveBtnId = FormatGoLiveButtonId(plan.badgeLabel);
				if (ImGui::Button(goLiveBtnId.c_str(), ImVec2(badgeSlotW, frameH)))
					Smash4Spectate::RequestCatchUpToLive();
				if (ImGui::IsItemHovered())
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				ImGui::PopStyleVar();
				ImGui::PopStyleColor(5);
			}
			else
			{
				const ImU32 labelCol = (snap.phase == Smash4Spectate::UiPillPhase::kBuffering ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kLoading ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kBetweenGames ||
				                        snap.phase == Smash4Spectate::UiPillPhase::kDlcStageStandby ||
				                        snap.catchingUp)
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
			if (snap.isRoomWatch)
			{
				const ImVec2 btnMin = ImGui::GetCursorScreenPos();
				if (ImGui::Button("##RoomWatchReturnBtn", ImVec2(exitBtnW, frameH)))
					Smash4Spectate::RequestExitSpectate();
				if (ImGui::IsItemHovered())
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				const float btnMidY = btnMin.y + frameH * 0.5f;
				const ImVec2 holdSz = ImGui::CalcTextSize(rwHoldPrefix);
				const ImVec2 tailSz = ImGui::CalcTextSize(exitLabel);
				const ImVec2 bGlyphSz = ImGui::CalcTextSize("B");
				float curX = btnMin.x + exitBtnPadX;
				dl->AddText(
					ImVec2(std::round(curX), std::round(btnMidY - holdSz.y * 0.5f)),
					IM_COL32(216, 222, 234, 255),
					rwHoldPrefix);
				curX += rwHoldW + rwBadgeGap;
				const float badgeR = rwBadgeDia * 0.5f;
				const ImVec2 badgeCenter(std::round(curX + badgeR), std::round(btnMidY));
				dl->AddCircleFilled(badgeCenter, badgeR, IM_COL32(214, 48, 56, 255), 18);
				dl->AddCircle(badgeCenter, badgeR, IM_COL32(255, 255, 255, 130), 18, 1.0f);
				dl->AddText(
					ImVec2(std::round(badgeCenter.x - bGlyphSz.x * 0.5f), std::round(badgeCenter.y - bGlyphSz.y * 0.5f)),
					IM_COL32(255, 255, 255, 255),
					"B");
				curX += rwBadgeDia + rwBadgeGap;
				dl->AddText(
					ImVec2(std::round(curX), std::round(btnMidY - tailSz.y * 0.5f)),
					IM_COL32(242, 244, 248, 255),
					exitLabel);
			}
			else
			{
				if (ImGui::Button(exitLabel, ImVec2(exitBtnW, frameH)))
					Smash4Spectate::RequestExitSpectate();
			}
		}
		ImGui::End();

		// Multiview 2x2 caster controls (top-left compact monochrome pill: Zoom/Restore + Close).
		// Keeps the top-right status pill unobstructed and sends multiviewRequest via status.json.
		if (snap.multiview && !snap.isRoomWatch)
		{
			const char* zoomLabel = snap.multiviewZoomed ? "Restore" : "Zoom";
			const char* closeLabel = "Close";
			const float zoomBtnW = std::ceil(ImGui::CalcTextSize(zoomLabel).x) + 2.0f * exitBtnPadX;
			const float closeBtnW = std::ceil(ImGui::CalcTextSize(closeLabel).x) + 2.0f * exitBtnPadX;
			const float mvPillW = 2.0f * padX + zoomBtnW + gap + closeBtnW;
			const float mvMarginX = std::round(14.0f * sc);
			const float mvMarginY = std::round(12.0f * sc);
			ImGui::SetNextWindowPos(ImVec2(safe.x + mvMarginX, safe.y + mvMarginY), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(mvPillW, pillH), ImGuiCond_Always);
			constexpr ImGuiWindowFlags kMvFlags =
				ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
				ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse |
				ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
			if (ImGui::Begin("##Smash4MultiviewControls", nullptr, kMvFlags))
			{
				const float btnH = std::max(1.0f, ImGui::GetContentRegionAvail().y);
				if (ImGui::Button(zoomLabel, ImVec2(zoomBtnW, btnH)))
					Smash4Spectate::RequestMultiviewAction(snap.multiviewZoomed ? "unzoom" : "zoom");
				if (ImGui::IsItemHovered())
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				ImGui::SameLine(0.0f, gap);
				if (ImGui::Button(closeLabel, ImVec2(closeBtnW, btnH)))
					Smash4Spectate::RequestMultiviewAction("close");
				if (ImGui::IsItemHovered())
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			}
			ImGui::End();
		}

		// Secondary upper-center monochrome floating pill (5s cancellable end countdown,
		// between-games hold, 15s busy explainer, or catch-up %/ETA with clickable/B-button watch-here).
		// Zero colored accent bars.
		const std::string countdownText = BuildEndCountdownText(snap);
		const std::string dlcStandbyText = countdownText.empty() ? BuildDlcStageStandbyText(snap) : std::string{};
		const std::string betweenText = (countdownText.empty() && dlcStandbyText.empty()) ? BuildBetweenGamesText(snap) : std::string{};
		const std::string busyText = (countdownText.empty() && dlcStandbyText.empty() && betweenText.empty()) ? BuildBusyWaitExplainerText(snap) : std::string{};
		const std::string catchupText = (countdownText.empty() && dlcStandbyText.empty() && betweenText.empty() && busyText.empty()) ? BuildCatchupText(snap) : std::string{};
		const char* sepGlyph = "|";
		const float sepW = std::ceil(ImGui::CalcTextSize(sepGlyph).x);

		if (!countdownText.empty())
		{
			s_catchupCancelTracker = {};
			const ImGuiIO& io = ImGui::GetIO();
			EndCountdownInputSnapshot inputSnap{};
			if (!io.WantTextInput)
			{
				for (int k = ImGuiKey_Tab; k <= ImGuiKey_KeypadEqual; ++k)
				{
					if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false))
					{
						inputSnap.anyKeyboardKeyPressed = true;
						break;
					}
				}
				for (int k = ImGuiKey_GamepadStart; k <= ImGuiKey_GamepadR3; ++k)
				{
					if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false))
					{
						inputSnap.anyImGuiGamepadKeyPressed = true;
						break;
					}
				}
			}

			// Poll ImGui NavInputs (populated by imgui_extension for mapped controllers) +
			// host InputManager emulated controllers (SDL/XInput/DirectInput/keyboard) +
			// native WUP-028 GameCube adapters so any controller button press cancels the countdown.
			constexpr ImGuiNavInput kNavInputs[] = {
				ImGuiNavInput_Activate,
				ImGuiNavInput_Cancel,
				ImGuiNavInput_Input,
				ImGuiNavInput_Menu,
				ImGuiNavInput_DpadLeft,
				ImGuiNavInput_DpadRight,
				ImGuiNavInput_DpadUp,
				ImGuiNavInput_DpadDown,
			};
			for (uint32_t bit = 0u; bit < std::size(kNavInputs); ++bit)
			{
				if (io.NavInputs[kNavInputs[bit]] > 0.5f)
					inputSnap.navButtonsMask |= (1u << bit);
			}

			auto& im = InputManager::instance();
			const size_t emuCount = std::min<size_t>(InputManager::kMaxController, inputSnap.emuControllerButtons.size());
			for (size_t i = 0u; i < emuCount; ++i)
			{
				const auto ec = im.get_controller(i);
				if (!ec)
					continue;
				uint64_t mask = 0ull;
				if (ec->is_start_down()) mask |= (1ull << 0);
				if (ec->is_a_down())     mask |= (1ull << 1);
				if (ec->is_b_down())     mask |= (1ull << 2);
				if (ec->is_left_down())  mask |= (1ull << 3);
				if (ec->is_right_down()) mask |= (1ull << 4);
				if (ec->is_up_down())    mask |= (1ull << 5);
				if (ec->is_down_down())  mask |= (1ull << 6);
				if (ec->is_home_down())  mask |= (1ull << 7);
				const size_t maxMap = std::min<size_t>(ec->get_highest_mapping_id(), 55u);
				for (size_t m = 0u; m <= maxMap; ++m)
				{
					if (!ec->is_axis_mapping(m) && ec->is_mapping_down(m))
						mask |= (1ull << (8u + (m % 56u)));
				}
				inputSnap.emuControllerButtons[i] = mask;
			}
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (auto provBase = im.get_api_provider(InputAPI::GameCube))
			{
				const auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				for (uint32 a = 0u; a < static_cast<uint32>(GameCubeControllerProvider::kMaxAdapters); ++a)
				{
					if (!prov->is_connected(a))
						continue;
					for (uint32 p = 0u; p < static_cast<uint32>(GameCube::kNumPorts); ++p)
					{
						if (!prov->device_connected(a, p))
							continue;
						const GameCube::PadStatus pad = prov->peek(a, p);
						const size_t idx = static_cast<size_t>(a) * static_cast<size_t>(GameCube::kNumPorts) + static_cast<size_t>(p);
						if (pad.IsConnected() && idx < inputSnap.gcPortButtons.size())
							inputSnap.gcPortButtons[idx] = pad.buttons;
					}
				}
			}
#endif
			if (DetectEndCountdownCancelEdge(s_countdownCancelTracker, /*countdownActive=*/true, io.WantTextInput, inputSnap))
				Smash4Spectate::CancelEndCountdown();

			const char* stayLabel = "Stay";
			const float stayBtnW = std::ceil(ImGui::CalcTextSize(stayLabel).x) + 2.0f * exitBtnPadX;
			const float msgW = std::ceil(ImGui::CalcTextSize(countdownText.c_str()).x);
			const float centerW = 2.0f * padX + msgW + gap + sepW + gap + stayBtnW;
			const PillBounds cb = ComputeTopCenterPillBounds(safe, centerW, pillH);
			ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);
			if (ImGui::Begin("##4GlorySpectateEndCountdownPill", nullptr, kFlags))
			{
				const float frameH = ImGui::GetFrameHeight();
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(countdownText.c_str());
				ImGui::SameLine(0.0f, gap);
				ImGui::AlignTextToFramePadding();
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 0.28f));
				ImGui::TextUnformatted(sepGlyph);
				ImGui::PopStyleColor();
				ImGui::SameLine(0.0f, gap);
				if (ImGui::Button(stayLabel, ImVec2(stayBtnW, frameH)))
					Smash4Spectate::CancelEndCountdown();
			}
			ImGui::End();
		}
		else
		{
			s_countdownCancelTracker = {};
			if (!dlcStandbyText.empty())
			{
				s_catchupCancelTracker = {};
				const float msgW = std::ceil(ImGui::CalcTextSize(dlcStandbyText.c_str()).x);
				const float centerW = 2.0f * padX + msgW;
				const PillBounds cb = ComputeTopCenterPillBounds(safe, centerW, pillH);
				ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);
				if (ImGui::Begin("##4GlorySpectateDlcStandbyPill", nullptr, kFlags))
				{
					ImGui::AlignTextToFramePadding();
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(236.0f / 255.0f, 238.0f / 255.0f, 244.0f / 255.0f, 1.0f));
					ImGui::TextUnformatted(dlcStandbyText.c_str());
					ImGui::PopStyleColor();
				}
				ImGui::End();
			}
			else if (!betweenText.empty())
			{
				s_catchupCancelTracker = {};
				const float msgW = std::ceil(ImGui::CalcTextSize(betweenText.c_str()).x);
				const float centerW = 2.0f * padX + msgW;
				const PillBounds cb = ComputeTopCenterPillBounds(safe, centerW, pillH);
				ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);
				if (ImGui::Begin("##4GlorySpectateBetweenGamesPill", nullptr, kFlags))
				{
					ImGui::AlignTextToFramePadding();
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(230.0f / 255.0f, 234.0f / 255.0f, 242.0f / 255.0f, 1.0f));
					ImGui::TextUnformatted(betweenText.c_str());
					ImGui::PopStyleColor();
				}
				ImGui::End();
			}
			else if (!busyText.empty())
			{
				s_catchupCancelTracker = {};
				const float msgW = std::ceil(ImGui::CalcTextSize(busyText.c_str()).x);
				const float centerW = 2.0f * padX + msgW;
				const PillBounds cb = ComputeTopCenterPillBounds(safe, centerW, pillH);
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
				const ImGuiIO& io = ImGui::GetIO();
				const bool cancelByController =
					DetectCatchupCancelEdge(s_catchupCancelTracker, /*catchingUpActive=*/true, io.WantTextInput, hostBDown);

				const char* clickHint = "Click or press B to watch here";
				const float msgW = std::ceil(ImGui::CalcTextSize(catchupText.c_str()).x);
				const float hintW = std::ceil(ImGui::CalcTextSize(clickHint).x);
				const float centerW = 2.0f * padX + msgW + gap + sepW + gap + hintW;
				const PillBounds cb = ComputeTopCenterPillBounds(safe, centerW, pillH);
				ImGui::SetNextWindowPos(ImVec2(cb.x0, cb.y0), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(cb.x1 - cb.x0, cb.y1 - cb.y0), ImGuiCond_Always);

				// Evaluate current-frame ImGui hover state BEFORE opening the catch-up pill so
				// Exit, GO LIVE, and Chat windows never get confused with an open canvas click.
				bool chatRectHovered = false;
				{
					bool chatVisible = false;
					bool chatCollapsed = true;
					float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
					ForGloryOnline::OnlineChatUi::GetLastRenderedRect(chatVisible, chatCollapsed, cx0, cy0, cx1, cy1);
					if (chatVisible && cx1 > cx0 && cy1 > cy0)
						chatRectHovered = ImGui::IsMouseHoveringRect(ImVec2(cx0, cy0), ImVec2(cx1, cy1), false);
				}
				const bool otherWindowHovered =
					topRightPillHovered ||
					chatRectHovered ||
					ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow |
					                       ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
					                       ImGuiHoveredFlags_AllowWhenBlockedByPopup) ||
					ImGui::IsAnyItemHovered() ||
					ImGui::IsAnyItemActive();
				const bool anyPopupOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);

				bool catchupPillClicked = false;
				if (ImGui::Begin("##4GlorySpectateCatchupPill", nullptr, kFlags))
				{
					const ImVec2 pillSize(cb.x1 - cb.x0, cb.y1 - cb.y0);
					ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
					const bool btnActivated = ImGui::InvisibleButton("##4GloryCatchupWatchHereBtn", pillSize);
					catchupPillClicked = btnActivated || ImGui::IsItemClicked(ImGuiMouseButton_Left);
					if (ImGui::IsItemHovered())
						ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

					ImGui::SetCursorPos(ImVec2(padX, padY));
					ImGui::AlignTextToFramePadding();
					ImGui::TextUnformatted(catchupText.c_str());
					ImGui::SameLine(0.0f, gap);
					ImGui::AlignTextToFramePadding();
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 0.28f));
					ImGui::TextUnformatted(sepGlyph);
					ImGui::PopStyleColor();
					ImGui::SameLine(0.0f, gap);
					ImGui::AlignTextToFramePadding();
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(184.0f / 255.0f, 192.0f / 255.0f, 208.0f / 255.0f, 1.0f));
					ImGui::TextUnformatted(clickHint);
					ImGui::PopStyleColor();
				}
				ImGui::End();

				// Clicking directly on the catch-up pill, clicking on the open game canvas (outside
				// Exit/Chat/popups, while already focused), or pressing B drops catch-up to 1x right here.
				CatchupClickInputs clickIn{};
				clickIn.catchupPillClicked = catchupPillClicked;
				clickIn.mouseLeftClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
				clickIn.anyImGuiWindowHovered = otherWindowHovered;
				clickIn.anyPopupOpen = anyPopupOpen;
				clickIn.appFocused = appFocused;
				clickIn.appFocusedPrevFrame = wasFocusedPrevFrame;
				if (cancelByController || ShouldCancelCatchupOnCanvasClick(clickIn))
					Smash4Spectate::CancelCatchUpAndWatchHere();
			}
			else
			{
				s_catchupCancelTracker = {};
			}
		}

		ImGui::PopStyleVar(8);
		ImGui::PopStyleColor(6);
		ImGui::PopFont();
		uiFont->Scale = savedFontScale;
#endif
	}
} // namespace Smash4SpectateOverlay
