// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// BrawlOnline-parity In-Game Live Controller Input Display overlay for Cemu-Poyo.
// Pure ImGui vector draw-list renderer backed by the shared twin-engine
// `smash4_online::input_display` state/layout/normalization library.
//
// Strict invariants:
//   - Zero external texture dependencies (pure vector geometric primitives)
//   - Zero backdrop box or decorative side-tab bars (whisper-quiet peripheral HUD)
//   - Strictly read-only observation (NEVER mutates guest memory or rollback state)
//   - Works cleanly across online matches, replays, live spectating, Training Mode,
//     and local offline play.

#include "input/api/GameCube/GCPadStatus.h"
#include "smash4_online/input_display.h"

#include <cstdint>
#include <string>

struct ImDrawList;
struct ImFont;

namespace Rollback
{
	struct PadInput;
}

namespace ForGloryOnline::InputDisplayUi
{
	// Loads initial configuration from FORGLORY_INPUT_DISPLAY (and optional
	// FORGLORY_INPUT_DISPLAY_REPLAYS / FORGLORY_INPUT_DISPLAY_EVERYONE).
	void InitFromEnv() noexcept;

	// Applies a live configuration update (e.g. from online/input-display.json IPC).
	void ApplyConfig(const smash4_online::input_display::InputDisplayConfig& cfg) noexcept;

	// Returns the current normalized configuration.
	smash4_online::input_display::InputDisplayConfig GetConfig() noexcept;

	// Fast check used by WantsOverlayRender / WantsOverlayRenderFast so the overlay
	// renders even during Training Mode or local offline play when enabled.
	bool ShouldRender(bool isReplayOrSpectate) noexcept;

	// Read-only local hardware pad observers (called from Smash4InputRouter outside resimulation).
	void ObserveLocalGcPad(uint32_t globalPort, const GameCube::PadStatus& pad) noexcept;
	void ObserveLocalVpad(int channel, uint32_t buttons, float lx, float ly, float rx, float ry) noexcept;
	void ObserveLocalKpad(int channel, uint8_t devType, uint32_t buttons, float lx, float ly, float rx, float ry) noexcept;

	// Read-only session/replay/spectate multi-slot observer (NEVER mutates rollback state).
	void ObserveSessionFrame(uint8_t activeSlotMask,
	                         uint8_t gcSlotMask,
	                         const Rollback::PadInput* inputs,
	                         const GameCube::PadStatus* gcInputs,
	                         bool isReplayOrSpectate) noexcept;

	void ClearSessionPads() noexcept;
	void Reset() noexcept;

	// Renders the active controller input display directly onto `dl` inside the 16:9
	// game picture rect [presentX, presentX+presentW] x [presentY, presentY+presentH].
	// `localPadIsGc` selects the P+TMM GameCube controller layout automatically in Auto
	// style when the active local controller is a GameCube pad (e.g. WUP-028 HPAD or GC profile).
	// Returns the number of controller boxes drawn (0..4).
	size_t RenderToDrawList(ImDrawList* dl,
	                        ImFont* font,
	                        float presentX,
	                        float presentY,
	                        float presentW,
	                        float presentH,
	                        float dpiScale,
	                        bool isReplayOrSpectate,
	                        bool localPadIsGc = false);

	// Convenience entry point for Smash4OverlayUi (draws on ImGui::GetBackgroundDrawList()).
	size_t Render(float presentX,
	              float presentY,
	              float presentW,
	              float presentH,
	              float dpiScale,
	              bool isReplayOrSpectate,
	              ImFont* font = nullptr,
	              bool localPadIsGc = false);

	// Diagnostic JSON snapshot of the last rendered frame (for tests & self-test harness).
	std::string GetStatusJson();
} // namespace ForGloryOnline::InputDisplayUi
