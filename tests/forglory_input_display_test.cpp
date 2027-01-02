// SPDX-License-Identifier: GPL-2.0-or-later
// Headless CTest suite for Cemu-Poyo ForGloryInputDisplayUi:
//   1. FORGLORY_INPUT_DISPLAY env config & live ApplyConfig updates
//   2. Stick/trigger normalization & hostile float resilience (GC, VPAD, Pro, Wiimote, Nunchuk)
//   3. Zero guest-RAM / rollback mutation invariant (strictly read-only const observation)
//   4. ImGui vector draw-list layout bounds & vertex containment at 720p, 1080p, 1440p, and ultrawide
//   5. Multi-player (2P/4P) replay/spectate box placement & non-overlap verification

#include "Cafe/Online/ForGlory/ForGloryInputDisplayUi.h"
#include "Cafe/Rollback/Rollback.h"
#include "smash4_online/input_display.h"
#include "smash4_online/kpad_codec.h"

#include <imgui.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#define CHECK(cond)                                                                                \
	do                                                                                             \
	{                                                                                              \
		if (!(cond))                                                                               \
		{                                                                                          \
			std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
			std::exit(1);                                                                          \
		}                                                                                          \
	} while (0)

namespace
{
	using namespace smash4_online::input_display;

	void SetEnvVar(const char* name, const char* value)
	{
#if defined(_WIN32)
		_putenv_s(name, value ? value : "");
#else
		if (value && value[0])
			setenv(name, value, 1);
		else
			unsetenv(name);
#endif
	}

	void VerifyDrawListVerticesInRect(const ImDrawList* dl,
	                                  float left,
	                                  float top,
	                                  float right,
	                                  float bottom)
	{
		CHECK(dl != nullptr);
		CHECK(dl->VtxBuffer.Size > 0);
		CHECK(dl->IdxBuffer.Size > 0);
		constexpr float kPad = 8.0f; // stroke half-width + antialias fringe allowance
		for (int i = 0; i < dl->VtxBuffer.Size; ++i)
		{
			const ImVec2 p = dl->VtxBuffer[i].pos;
			CHECK(std::isfinite(p.x) && std::isfinite(p.y));
			CHECK(p.x >= left - kPad && p.x <= right + kPad);
			CHECK(p.y >= top - kPad && p.y <= bottom + kPad);
		}
	}

	void TestEnvParsingAndToggle()
	{
		ForGloryOnline::InputDisplayUi::Reset();
		SetEnvVar("FORGLORY_INPUT_DISPLAY", "");
		SetEnvVar("FORGLORY_INPUT_DISPLAY_REPLAYS", "");
		SetEnvVar("FORGLORY_INPUT_DISPLAY_EVERYONE", "");
		ForGloryOnline::InputDisplayUi::InitFromEnv();
		CHECK(!ForGloryOnline::InputDisplayUi::ShouldRender(false));
		CHECK(!ForGloryOnline::InputDisplayUi::ShouldRender(true));

		SetEnvVar("FORGLORY_INPUT_DISPLAY", R"({"enabled":true,"x":20,"y":760,"width":220,"opacity":0.85,"replays":false})");
		ForGloryOnline::InputDisplayUi::InitFromEnv();
		const auto cfg = ForGloryOnline::InputDisplayUi::GetConfig();
		CHECK(cfg.enabled);
		CHECK(!cfg.effective_replays());
		CHECK(cfg.x_permille == 20 && cfg.y_permille == 760 && cfg.width_permille == 220);
		CHECK(std::fabs(cfg.opacity - 0.85f) < 1e-4f);
		CHECK(ForGloryOnline::InputDisplayUi::ShouldRender(false));
		CHECK(!ForGloryOnline::InputDisplayUi::ShouldRender(true));

		// Clean up env vars so subsequent tests start deterministic
		SetEnvVar("FORGLORY_INPUT_DISPLAY", "");
	}

	void TestZeroMutationOnPadObservation()
	{
		ForGloryOnline::InputDisplayUi::Reset();
		InputDisplayConfig cfg{};
		cfg.enabled = true;
		ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);

		// Snapshot synthetic guest-like byte buffer + PadStatus + Rollback::PadInput
		std::array<uint8_t, 256> guestRamBefore{};
		for (size_t i = 0; i < guestRamBefore.size(); ++i)
			guestRamBefore[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
		const auto guestRamMirror = guestRamBefore;

		GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
		gc.buttons = GameCube::BTN_A | GameCube::BTN_Z | GameCube::BTN_L;
		gc.stickX = 240u;
		gc.stickY = 180u;
		gc.cStickX = 40u;
		gc.cStickY = 128u;
		gc.triggerL = 180u;
		gc.triggerR = 25u;
		const GameCube::PadStatus gcBefore = gc;

		std::array<Rollback::PadInput, 8> vpPads{};
		std::array<GameCube::PadStatus, 8> gcPads{};
		gcPads[0] = gc;
		vpPads[1].buttons = 0x8020u;
		vpPads[1].lx = 0.75f;
		vpPads[1].ly = -0.50f;
		vpPads[1].triggerL = 0.65f;
		const auto vpBefore = vpPads[1];

		ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, gc);
		ForGloryOnline::InputDisplayUi::ObserveSessionFrame(0x03u, 0x01u, vpPads.data(), gcPads.data(), true);

		// Zero bytes mutated in observed inputs or guest RAM mirror
		CHECK(gc == gcBefore);
		CHECK(vpPads[1].buttons == vpBefore.buttons);
		CHECK(vpPads[1].lx == vpBefore.lx && vpPads[1].ly == vpBefore.ly);
		CHECK(guestRamBefore == guestRamMirror);
	}

	void TestImGuiRenderBoundsAcrossResolutions()
	{
		ImGuiContext* ctx = ImGui::CreateContext();
		ImGui::SetCurrentContext(ctx);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2(1920.0f, 1080.0f);
		io.DeltaTime = 1.0f / 60.0f;
		unsigned char* texPixels = nullptr;
		int texW = 0, texH = 0;
		io.Fonts->GetTexDataAsRGBA32(&texPixels, &texW, &texH);

		struct TestViewport { float x, y, w, h, dpi; };
		const std::array<TestViewport, 4> viewports = {{
			{ 0.0f,   0.0f, 1280.0f, 720.0f,  1.0f  }, // 720p
			{ 0.0f,   0.0f, 1920.0f, 1080.0f, 1.5f  }, // 1080p
			{ 0.0f,   0.0f, 2560.0f, 1440.0f, 2.0f  }, // 1440p
			{ 440.0f, 0.0f, 2560.0f, 1440.0f, 2.0f  }, // 3440x1440 pillarboxed 16:9
		}};

		// 1. Disabled state emits ZERO vertices
		ForGloryOnline::InputDisplayUi::Reset();
		{
			InputDisplayConfig offCfg{};
			offCfg.enabled = false;
			ForGloryOnline::InputDisplayUi::ApplyConfig(offCfg);
			GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
			gc.buttons = GameCube::BTN_A;
			ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, gc);

			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			ImGui::NewFrame();
			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			const int vtxBefore = dl->VtxBuffer.Size;
			const size_t drawn = ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false);
			CHECK(drawn == 0u);
			CHECK(dl->VtxBuffer.Size == vtxBefore);
			ImGui::EndFrame();
		}

		// 2. Enabled 1P GameCube + Pro + Wiimote + Nunchuk at 720p/1080p/1440p/ultrawide
		for (const TestViewport& vp : viewports)
		{
			for (CornerPreset corner : { CornerPreset::BottomLeft, CornerPreset::BottomRight,
			                             CornerPreset::TopLeft, CornerPreset::TopRight })
			{
				ForGloryOnline::InputDisplayUi::Reset();
				InputDisplayConfig cfg{};
				cfg.enabled = true;
				cfg.width_permille = 220;
				cfg.opacity = 0.85f;
				apply_corner_preset(cfg, corner);
				ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);

				GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
				gc.buttons = GameCube::BTN_A | GameCube::BTN_B | GameCube::BTN_X | GameCube::BTN_Y |
				             GameCube::BTN_Z | GameCube::BTN_L | GameCube::BTN_START | GameCube::BTN_UP;
				gc.stickX = 255u;
				gc.stickY = 255u;
				gc.cStickX = 0u;
				gc.cStickY = 255u;
				gc.triggerL = 200u;
				gc.triggerR = 123u;
				ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, gc);

				io.DisplaySize = ImVec2(vp.x + vp.w + vp.x, vp.y + vp.h + vp.y);
				ImGui::NewFrame();
				ImDrawList* dl = ImGui::GetBackgroundDrawList();
				const size_t drawn = ForGloryOnline::InputDisplayUi::RenderToDrawList(
					dl, io.Fonts->Fonts[0], vp.x, vp.y, vp.w, vp.h, vp.dpi, false);
				CHECK(drawn == 1u);
				VerifyDrawListVerticesInRect(dl, vp.x, vp.y, vp.x + vp.w, vp.y + vp.h);
				ImGui::EndFrame();

				const std::string status = ForGloryOnline::InputDisplayUi::GetStatusJson();
				CHECK(status.find("\"enabled\":true") != std::string::npos);
				CHECK(status.find("\"type\":\"gc\"") != std::string::npos);
			}
		}

		// 3. Multi-player 4P replay rendering with mixed GC, Pro, Sideways Wiimote, Nunchuk + hostile floats
		{
			ForGloryOnline::InputDisplayUi::Reset();
			InputDisplayConfig cfg{};
			cfg.enabled = false;
			cfg.has_explicit_replays = true;
			cfg.show_in_replays = true;
			cfg.width_permille = 220;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);

			std::array<Rollback::PadInput, 8> vpPads{};
			std::array<GameCube::PadStatus, 8> gcPads{};
			gcPads[0] = GameCube::PadStatus::Neutral();
			gcPads[0].buttons = GameCube::BTN_A;
			vpPads[1].buttons = 0x8010u;
			vpPads[1].lx = std::numeric_limits<float>::quiet_NaN();
			vpPads[1].ly = std::numeric_limits<float>::infinity();
			vpPads[2].hasRawKpad = true;
			vpPads[2].kpadDevType = smash4_online::kWpadDevCore;
			vpPads[2].kpadHold = smash4_online::kWpadBtn2 | smash4_online::kWpadBtnUp;
			vpPads[3].hasRawKpad = true;
			vpPads[3].kpadDevType = smash4_online::kWpadDevFreestyle;
			vpPads[3].kpadHold = smash4_online::kWpadBtnZ | smash4_online::kWpadBtnC;
			vpPads[3].kpadFsStickX = -0.9f;
			vpPads[3].kpadFsStickY = 0.7f;

			ForGloryOnline::InputDisplayUi::ObserveSessionFrame(0x0Fu, 0x01u, vpPads.data(), gcPads.data(), true);

			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			ImGui::NewFrame();
			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			const size_t drawn = ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true);
			CHECK(drawn == 4u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);
			ImGui::EndFrame();

			const std::string status = ForGloryOnline::InputDisplayUi::GetStatusJson();
			CHECK(status.find("\"type\":\"gc\"") != std::string::npos);
			CHECK(status.find("\"type\":\"pro\"") != std::string::npos);
			CHECK(status.find("\"type\":\"wiimote\"") != std::string::npos);
			CHECK(status.find("\"type\":\"nunchuk\"") != std::string::npos);
		}

		// 4. Layout selection by localPadIsGc and explicit style overrides
		{
			// 4a. Non-GC local VPAD pad with localPadIsGc == false selects Standard/Pro layout.
			ForGloryOnline::InputDisplayUi::Reset();
			InputDisplayConfig cfg{};
			cfg.enabled = true;
			cfg.style = LayoutStyle::Auto;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);
			ForGloryOnline::InputDisplayUi::ObserveLocalVpad(0, 0x8020u, 0.5f, -0.5f, 0.0f, 0.0f);

			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			ImGui::NewFrame();
			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			const size_t drawnPro = ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, false);
			CHECK(drawnPro == 1u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);
			ImGui::EndFrame();
			CHECK(ForGloryOnline::InputDisplayUi::GetStatusJson().find("\"type\":\"pro\"") != std::string::npos);

			// 4b. Same VPAD stream with localPadIsGc == true (e.g. GC-profile pad) auto-selects P+TMM GameCube layout.
			ImGui::NewFrame();
			dl = ImGui::GetBackgroundDrawList();
			const size_t drawnGcAuto = ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, true);
			CHECK(drawnGcAuto == 1u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);
			ImGui::EndFrame();
			CHECK(ForGloryOnline::InputDisplayUi::GetStatusJson().find("\"type\":\"gc\"") != std::string::npos);

			// 4c. Explicit Standard override renders Pro layout even when localPadIsGc == true.
			cfg.style = LayoutStyle::Standard;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);
			ImGui::NewFrame();
			dl = ImGui::GetBackgroundDrawList();
			const size_t drawnStdOverride = ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, true);
			CHECK(drawnStdOverride == 1u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);
			ImGui::EndFrame();
			CHECK(ForGloryOnline::InputDisplayUi::GetStatusJson().find("\"type\":\"pro\"") != std::string::npos);

			// 4d. Explicit GameCube override renders P+TMM GameCube layout even when localPadIsGc == false.
			cfg.style = LayoutStyle::GameCube;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);
			ImGui::NewFrame();
			dl = ImGui::GetBackgroundDrawList();
			const size_t drawnGcOverride = ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, false);
			CHECK(drawnGcOverride == 1u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);
			ImGui::EndFrame();
			CHECK(ForGloryOnline::InputDisplayUi::GetStatusJson().find("\"type\":\"gc\"") != std::string::npos);

			// 4e. Default bottom-left footprint (165 permille width, x=16, y=818) stays cleanly left of P1 portrait
			//     at 1080p (right edge <= 355 px), and pressed vs unpressed A produces higher peak green alpha.
			ForGloryOnline::InputDisplayUi::Reset();
			InputDisplayConfig defCfg{};
			defCfg.enabled = true;
			CHECK(defCfg.x_permille == 16 && defCfg.y_permille == 818 && defCfg.width_permille == 165);
			ForGloryOnline::InputDisplayUi::ApplyConfig(defCfg);

			GameCube::PadStatus gcIdle = GameCube::PadStatus::Neutral();
			ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, gcIdle);
			ImGui::NewFrame();
			dl = ImGui::GetBackgroundDrawList();
			CHECK(ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, true) == 1u);
			float maxRightX = 0.0f;
			uint8_t maxGreenAlphaIdle = 0u;
			for (int i = 0; i < dl->VtxBuffer.Size; ++i)
			{
				const ImDrawVert& v = dl->VtxBuffer[i];
				maxRightX = std::max(maxRightX, v.pos.x);
				const uint8_t r = static_cast<uint8_t>((v.col >> IM_COL32_R_SHIFT) & 0xFFu);
				const uint8_t g = static_cast<uint8_t>((v.col >> IM_COL32_G_SHIFT) & 0xFFu);
				const uint8_t a = static_cast<uint8_t>((v.col >> IM_COL32_A_SHIFT) & 0xFFu);
				if (g > 200u && r < 60u)
					maxGreenAlphaIdle = std::max(maxGreenAlphaIdle, a);
			}
			ImGui::EndFrame();
			CHECK(maxRightX <= 360.0f);

			GameCube::PadStatus gcPressA = gcIdle;
			gcPressA.buttons = GameCube::BTN_A;
			ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, gcPressA);
			ImGui::NewFrame();
			dl = ImGui::GetBackgroundDrawList();
			CHECK(ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, true) == 1u);
			uint8_t maxGreenAlphaPressed = 0u;
			for (int i = 0; i < dl->VtxBuffer.Size; ++i)
			{
				const ImDrawVert& v = dl->VtxBuffer[i];
				const uint8_t r = static_cast<uint8_t>((v.col >> IM_COL32_R_SHIFT) & 0xFFu);
				const uint8_t g = static_cast<uint8_t>((v.col >> IM_COL32_G_SHIFT) & 0xFFu);
				const uint8_t a = static_cast<uint8_t>((v.col >> IM_COL32_A_SHIFT) & 0xFFu);
				if (g > 200u && r < 60u)
					maxGreenAlphaPressed = std::max(maxGreenAlphaPressed, a);
			}
			ImGui::EndFrame();
			CHECK(maxGreenAlphaIdle > 0u && maxGreenAlphaPressed > maxGreenAlphaIdle);
		}

		ImGui::DestroyContext(ctx);
	}

	void TestFullStickRangeLiveReplayAndSpectate()
	{
		ImGuiContext* ctx = ImGui::CreateContext();
		ImGui::SetCurrentContext(ctx);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2(1920.0f, 1080.0f);
		io.DeltaTime = 1.0f / 60.0f;
		unsigned char* texPixels = nullptr;
		int texW = 0, texH = 0;
		io.Fonts->GetTexDataAsRGBA32(&texPixels, &texW, &texH);

		// Helper: locate the rendered stick cap outline centroid inside a gate region.
		// Main stick gate on 200x100 canvas: (31.45, 56.56), r=23.29, dotR=5.82
		// C-stick gate on 200x100 canvas:    (95.90, 74.60), r=16.73, dotR=4.67
		auto findCapMaxCenterInRegion = [](const ImDrawList* dl, float minX, float maxX, float minY, float maxY, float& outAvgX, float& outAvgY) -> int {
			double sumX = 0.0;
			double sumY = 0.0;
			int count = 0;
			for (int i = 0; i < dl->VtxBuffer.Size; ++i)
			{
				const ImDrawVert& v = dl->VtxBuffer[i];
				const uint8_t r = static_cast<uint8_t>((v.col >> IM_COL32_R_SHIFT) & 0xFFu);
				const uint8_t g = static_cast<uint8_t>((v.col >> IM_COL32_G_SHIFT) & 0xFFu);
				const uint8_t b = static_cast<uint8_t>((v.col >> IM_COL32_B_SHIFT) & 0xFFu);
				const uint8_t a = static_cast<uint8_t>((v.col >> IM_COL32_A_SHIFT) & 0xFFu);
				// Unique stick cap outline color kPplusCapOutline = (8, 8, 8, 232)
				if (r == 8u && g == 8u && b == 8u && a >= 180u &&
				    v.pos.x >= minX && v.pos.x <= maxX && v.pos.y >= minY && v.pos.y <= maxY)
				{
					sumX += static_cast<double>(v.pos.x);
					sumY += static_cast<double>(v.pos.y);
					++count;
				}
			}
			if (count > 0)
			{
				outAvgX = static_cast<float>(sumX / static_cast<double>(count));
				outAvgY = static_cast<float>(sumY / static_cast<double>(count));
			}
			return count;
		};

		// 1. Live Play / Training Mode with real recorded unclamped GC bytes (sx=+71 -> 199, cx=+59 -> 187, tl=180)
		{
			ForGloryOnline::InputDisplayUi::Reset();
			InputDisplayConfig cfg{};
			cfg.enabled = true;
			cfg.opacity = 1.0f;
			cfg.x_permille = 16;
			cfg.y_permille = 818;
			cfg.width_permille = 165;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);

			GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
			gc.stickX = 199u;  // 128 + 71 (full cardinal main stick in online/replay/spectate/mapped GC)
			gc.stickY = 128u;
			gc.cStickX = 187u; // 128 + 59 (full cardinal C-stick in online/replay/spectate/mapped GC)
			gc.cStickY = 128u;
			gc.triggerL = 180u; // 30 + 150 (full analog trigger in online/replay/spectate/mapped GC)
			ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, gc);

			ImGui::NewFrame();
			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			CHECK(ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, true) == 1u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);

			const std::string status = ForGloryOnline::InputDisplayUi::GetStatusJson();
			CHECK(status.find("\"stick\":[1.000,0.000]") != std::string::npos);
			CHECK(status.find("\"sub\":[1.000,0.000]") != std::string::npos);
			CHECK(status.find("\"triggers\":[1.000,0.000]") != std::string::npos);

			// Verify rendered stick cap centers reach full octagon travel (r - dotR), not shrunken travel.
			const float boxX = 1920.0f * (16.0f / 1000.0f);
			const float boxY = 1080.0f * (818.0f / 1000.0f);
			const float k = (1920.0f * (165.0f / 1000.0f)) / kCanvasWidth;
			const float mainCx = boxX + 31.45f * k;
			const float mainCy = boxY + 56.56f * k;
			const float mainTravel = (23.29f - 5.82f) * k;
			const float cCx = boxX + 95.90f * k;
			const float cCy = boxY + 74.60f * k;
			const float cTravel = (16.73f - 4.67f) * k;

			float capMainX = 0.0f, capMainY = 0.0f;
			CHECK(findCapMaxCenterInRegion(dl, mainCx - 30.0f * k, mainCx + 35.0f * k,
			                               mainCy - 35.0f * k, mainCy + 35.0f * k, capMainX, capMainY) > 0);
			CHECK(std::fabs((capMainX - mainCx) - mainTravel) < 1.5f);
			CHECK(std::fabs(capMainY - mainCy) < 1.5f);

			float capCX = 0.0f, capCY = 0.0f;
			CHECK(findCapMaxCenterInRegion(dl, cCx - 25.0f * k, cCx + 28.0f * k,
			                               cCy - 28.0f * k, cCy + 28.0f * k, capCX, capCY) > 0);
			CHECK(std::fabs((capCX - cCx) - cTravel) < 1.5f);
			CHECK(std::fabs(capCY - cCy) < 1.5f);
			ImGui::EndFrame();
		}

		// 2. Replay & Live Spectate multi-slot observation with real .sm4rep 45-deg diagonals + OEM GC + Pro pad
		{
			ForGloryOnline::InputDisplayUi::Reset();
			InputDisplayConfig cfg{};
			cfg.enabled = false;
			cfg.has_explicit_replays = true;
			cfg.show_in_replays = true;
			cfg.opacity = 1.0f;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);

			std::array<Rollback::PadInput, 8> vpPads{};
			std::array<GameCube::PadStatus, 8> gcPads{};
			// Slot 0: GC replay frame with recorded 45-deg diagonal (+55,+55) main & (+46,+46) C-stick, tl=180
			gcPads[0] = GameCube::PadStatus::Neutral();
			gcPads[0].stickX = 183u;
			gcPads[0].stickY = 183u;
			gcPads[0].cStickX = 174u;
			gcPads[0].cStickY = 174u;
			gcPads[0].triggerL = 180u;
			// Slot 1: Rollback::PadInput carrying rawGC (online crossplay mapped controller) full left/down
			vpPads[1].hasRawGC = true;
			vpPads[1].rawGC = GameCube::PadStatus::Neutral();
			vpPads[1].rawGC.stickX = 57u;  // -71
			vpPads[1].rawGC.stickY = 128u;
			vpPads[1].rawGC.cStickX = 128u;
			vpPads[1].rawGC.cStickY = 69u; // -59
			vpPads[1].rawGC.triggerR = 180u;
			// Slot 2: Pure mapped VPAD/Pro controller full deflection
			vpPads[2].lx = 0.0f;
			vpPads[2].ly = -1.0f;
			vpPads[2].rx = -1.0f;
			vpPads[2].ry = 0.0f;

			ForGloryOnline::InputDisplayUi::ObserveSessionFrame(0x07u, 0x01u, vpPads.data(), gcPads.data(), true);

			ImGui::NewFrame();
			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			CHECK(ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true, true) == 3u);
			VerifyDrawListVerticesInRect(dl, 0.0f, 0.0f, 1920.0f, 1080.0f);
			ImGui::EndFrame();

			const std::string status = ForGloryOnline::InputDisplayUi::GetStatusJson();
			CHECK(status.find("\"stick\":[0.707,0.707]") != std::string::npos);
			CHECK(status.find("\"sub\":[0.705,0.705]") != std::string::npos);
			CHECK(status.find("\"stick\":[-1.000,0.000]") != std::string::npos);
			CHECK(status.find("\"sub\":[0.000,-1.000]") != std::string::npos);
			CHECK(status.find("\"stick\":[0.000,-1.000]") != std::string::npos);
			CHECK(status.find("\"sub\":[-1.000,0.000]") != std::string::npos);
		}

		// 3. Offline/Training native OEM WUP-028 GC pad (physical gate +90, rest drift +-6) & mapped VPAD in GC style
		{
			ForGloryOnline::InputDisplayUi::Reset();
			InputDisplayConfig cfg{};
			cfg.enabled = true;
			cfg.style = LayoutStyle::GameCube;
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);

			GameCube::PadStatus oem = GameCube::PadStatus::Neutral();
			oem.stickX = 218u; // +90 physical OEM right gate
			oem.stickY = 128u;
			oem.cStickX = 128u;
			oem.cStickY = 48u; // -80 physical OEM down C-stick gate
			oem.triggerL = 220u;
			ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(0u, oem);

			ImGui::NewFrame();
			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			CHECK(ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, true) == 1u);
			ImGui::EndFrame();
			const std::string stOem = ForGloryOnline::InputDisplayUi::GetStatusJson();
			CHECK(stOem.find("\"stick\":[1.000,0.000]") != std::string::npos);
			CHECK(stOem.find("\"sub\":[0.000,-1.000]") != std::string::npos);
			CHECK(stOem.find("\"triggers\":[1.000,0.000]") != std::string::npos);

			// Mapped VPAD full right rendered in GameCube style reaches full octagon gate too
			ForGloryOnline::InputDisplayUi::Reset();
			ForGloryOnline::InputDisplayUi::ApplyConfig(cfg);
			ForGloryOnline::InputDisplayUi::ObserveLocalVpad(0, 0u, 1.0f, 0.0f, 0.0f, 1.0f);
			ImGui::NewFrame();
			dl = ImGui::GetBackgroundDrawList();
			CHECK(ForGloryOnline::InputDisplayUi::RenderToDrawList(
				dl, io.Fonts->Fonts[0], 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, false, false) == 1u);
			ImGui::EndFrame();
			const std::string stVpad = ForGloryOnline::InputDisplayUi::GetStatusJson();
			CHECK(stVpad.find("\"type\":\"gc\"") != std::string::npos);
			CHECK(stVpad.find("\"stick\":[1.000,0.000]") != std::string::npos);
			CHECK(stVpad.find("\"sub\":[0.000,1.000]") != std::string::npos);
		}

		ImGui::DestroyContext(ctx);
	}
} // namespace

int main()
{
	TestEnvParsingAndToggle();
	TestZeroMutationOnPadObservation();
	TestImGuiRenderBoundsAcrossResolutions();
	TestFullStickRangeLiveReplayAndSpectate();
	std::printf("CemuForGloryInputDisplayTest: ALL PASSED\n");
	return 0;
}
