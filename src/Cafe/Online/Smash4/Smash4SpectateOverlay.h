// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Whisper-quiet in-game Live Spectate peripheral pill (`LIVE` / `GO LIVE -Xs` / `BUFFERING`
// + viewer count + `Exit` button) styled in authentic Smash 4 Wii U 1080p chrome (Smash4Theme).
// Zero decorative colored side/top/bottom accent bars; anchored top-right inside 16:9 safe margin
// so it never overlaps fighter percent HUD (bottom) or Chat (T) (top-left).

#include "Cafe/Online/Smash4/Smash4Spectate.h"

#include <array>
#include <cstdint>
#include <string>

namespace Smash4SpectateOverlay
{
	struct PillTextPlan
	{
		bool showRedDot = false;
		bool showAmberDot = false;
		bool clickableGoLive = false;
		std::string badgeLabel;   // "LIVE", "CATCHING UP", "GO LIVE -8s", "BUFFERING", "NEXT GAME SOON", "ENDED"
		std::string viewersLabel; // e.g. "12" (empty when 0)
	};

	struct SafeRect
	{
		float x = 0.0f;
		float y = 0.0f;
		float w = 1280.0f;
		float h = 720.0f;
		float scale = 1.0f;
	};

	struct PillBounds
	{
		float x0 = 0.0f;
		float y0 = 0.0f;
		float x1 = 0.0f;
		float y1 = 0.0f;
	};

	struct CatchupClickInputs
	{
		bool catchupPillClicked = false;
		bool mouseLeftClicked = false;
		bool anyImGuiWindowHovered = false;
		bool anyPopupOpen = false;
		bool appFocused = true;
		bool appFocusedPrevFrame = true;
	};

	struct CatchupCancelTracker
	{
		bool armed = false;
		bool prevCancelButtonDown = false;
	};

	struct RoomWatchHoldBTracker
	{
		bool armed = false;
		bool holding = false;
		uint64_t holdStartMs = 0ull;
	};

	struct EndCountdownInputSnapshot
	{
		bool anyKeyboardKeyPressed = false;
		bool anyImGuiGamepadKeyPressed = false;
		uint32_t navButtonsMask = 0u;
		std::array<uint64_t, 8> emuControllerButtons{};
		std::array<uint16_t, 16> gcPortButtons{};
	};

	struct EndCountdownCancelTracker
	{
		bool armed = false;
		uint32_t prevNavButtonsMask = 0u;
		std::array<uint64_t, 8> prevEmuControllerButtons{};
		std::array<uint16_t, 16> prevGcPortButtons{};
	};

	// Pure layout, copy & input-gating helpers exposed for headless unit tests.
	PillTextPlan BuildPillTextPlan(const Smash4Spectate::OverlaySnapshot& snap);
	std::string FormatGoLiveButtonId(const std::string& badgeLabel);
	std::string BuildExitButtonText(bool isRoomWatch);
	std::string BuildEndCountdownText(const Smash4Spectate::OverlaySnapshot& snap);
	std::string BuildDlcStageStandbyText(const Smash4Spectate::OverlaySnapshot& snap);
	std::string BuildBetweenGamesText(const Smash4Spectate::OverlaySnapshot& snap);
	std::string BuildBusyWaitExplainerText(const Smash4Spectate::OverlaySnapshot& snap);
	std::string BuildCatchupText(const Smash4Spectate::OverlaySnapshot& snap);
	PillBounds ComputeTopRightPillBounds(const SafeRect& safe, float contentWidth, float pillHeight) noexcept;
	PillBounds ComputeTopCenterPillBounds(const SafeRect& safe, float contentWidth, float pillHeight) noexcept;
	bool ShouldCancelCatchupOnCanvasClick(const CatchupClickInputs& in) noexcept;
	bool DetectCatchupCancelEdge(CatchupCancelTracker& tracker,
	                             bool catchingUpActive,
	                             bool wantTextInput,
	                             bool cancelButtonDown) noexcept;
	bool DetectRoomWatchHoldBExit(RoomWatchHoldBTracker& tracker,
	                              bool roomWatchActive,
	                              bool appFocused,
	                              bool wantTextInput,
	                              bool catchingUpActive,
	                              bool bDown,
	                              uint64_t nowMs,
	                              uint64_t holdMs = 500ull) noexcept;
	bool DetectEndCountdownCancelEdge(EndCountdownCancelTracker& tracker,
	                                  bool countdownActive,
	                                  bool wantTextInput,
	                                  const EndCountdownInputSnapshot& in) noexcept;

	// Renders the live spectate peripheral pill for the current ImGui frame (no-op when inactive).
	void RenderSpectateOverlay(const SafeRect& safe);
} // namespace Smash4SpectateOverlay
