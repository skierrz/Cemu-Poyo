// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/ForGloryInputDisplayUi.h"

#include "Cafe/Rollback/Rollback.h"
#include "smash4_online/kpad_codec.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

namespace ForGloryOnline::InputDisplayUi
{
	namespace
	{
		using namespace smash4_online::input_display;

		InputDisplayViewState& ViewStore() noexcept
		{
			static InputDisplayViewState s_view;
			return s_view;
		}

		std::mutex& StatusMutex() noexcept
		{
			static std::mutex s_mtx;
			return s_mtx;
		}

		std::string& StatusString() noexcept
		{
			static std::string s_status = R"({"enabled":false,"frames":0,"boxes":[]})";
			return s_status;
		}

		ImU32 ToImCol32(ColorRgba c, float opacity) noexcept
		{
			const ColorRgba sc = scale_color_alpha(c, opacity);
			return IM_COL32(sc.r, sc.g, sc.b, sc.a);
		}

		bool IsLightColor(ColorRgba c) noexcept
		{
			return c.r == kColorLight.r && c.g == kColorLight.g && c.b == kColorLight.b;
		}

		ColorRgba RimColor(const LayoutElement& e) noexcept
		{
			return (e.color.a != 0u && !IsLightColor(e.color)) ? e.color : kColorOutline;
		}

		void DrawCenteredLabel(ImDrawList* dl,
		                       ImFont* font,
		                       ImVec2 center,
		                       float sizePx,
		                       const char* text,
		                       ImU32 color)
		{
			if (!dl || !text || !text[0] || sizePx <= 1.0f)
				return;
			ImFont* useFont = font ? font : ImGui::GetFont();
			if (!useFont)
				return;
			const ImVec2 ts = useFont->CalcTextSizeA(sizePx, FLT_MAX, 0.0f, text);
			dl->AddText(useFont, sizePx,
			            ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
			            color, text);
		}

		void DrawPlacedBox(ImDrawList* dl,
		                   ImFont* font,
		                   const PlacedBox& box,
		                   float dpiScale,
		                   float opacity,
		                   bool labelPort)
		{
			const float k = box.w / kCanvasWidth;
			const auto at = [&](float x, float y) noexcept -> ImVec2 {
				return ImVec2(box.x + x * k, box.y + y * k);
			};
			const float line = std::max(1.5f, 2.0f * std::clamp(dpiScale, 0.5f, 4.0f));
			const PadSnapshot& p = box.pad;
			const auto pressed = [&](uint32_t mask) noexcept -> bool {
				return mask != 0u && (p.buttons & mask) == mask;
			};

			const ImU32 colOutline = ToImCol32(kColorOutline, opacity);
			const ImU32 colBody = ToImCol32(kColorBody, opacity);
			const ImU32 colIdle = ToImCol32(kColorIdleFill, opacity);
			const ImU32 colLabel = ToImCol32(kColorLabel, opacity);
			const ImU32 colLabelPressed = ToImCol32(kColorLabelPressed, opacity);
			const ImU32 colLight = ToImCol32(kColorLight, opacity);
			const ImU32 colAnalog = ToImCol32(kColorAnalogFill, opacity);

			if (labelPort && p.port >= 0 && p.port < 4)
			{
				char portBuf[8]{};
				std::snprintf(portBuf, sizeof(portBuf), "P%d", p.port + 1);
				DrawCenteredLabel(dl, font, at(14.0f, 92.0f), 11.0f * k, portBuf,
				                  ToImCol32(kPortColors[static_cast<size_t>(p.port)], opacity));
			}

			for (const LayoutElement& e : get_layout(p.type))
			{
				const ImU32 colElem = ToImCol32(e.color, opacity);
				const ImU32 colRim = ToImCol32(RimColor(e), opacity);

				switch (e.kind)
				{
					case ElementKind::Body:
					{
						dl->AddRect(at(e.a, e.b), at(e.c, e.d), colBody, 12.0f * k, 0, line);
						break;
					}
					case ElementKind::Circle:
					{
						const bool on = pressed(e.mask);
						const ImVec2 center = at(e.a, e.b);
						const float radius = e.c * k;
						dl->AddCircleFilled(center, radius, on ? colElem : colIdle);
						dl->AddCircle(center, radius, colRim, 0, line);
						DrawCenteredLabel(dl, font, center, std::max(e.c * 1.25f, 7.0f) * k,
						                  e.label, on ? colLabelPressed : colLabel);
						break;
					}
					case ElementKind::Pill:
					{
						const bool on = pressed(e.mask);
						const ImVec2 p0 = at(e.a, e.b);
						const ImVec2 p1 = at(e.c, e.d);
						const float rounding = std::min(e.c - e.a, e.d - e.b) * 0.5f * k;
						dl->AddRectFilled(p0, p1, on ? colElem : colIdle, rounding);
						dl->AddRect(p0, p1, colRim, rounding, 0, line);
						DrawCenteredLabel(dl, font, at((e.a + e.c) * 0.5f, (e.b + e.d) * 0.5f),
						                  7.5f * k, e.label, on ? colLabelPressed : colLabel);
						break;
					}
					case ElementKind::DPad:
					{
						const float arm = e.c;
						const float t = e.d * 0.5f;
						struct ArmSpec { uint32_t mask; float x0, y0, x1, y1; };
						const std::array<ArmSpec, 4> arms = {{
							{ kBtnDpadUp,    e.a - t,   e.b - arm, e.a + t,   e.b - t   },
							{ kBtnDpadDown,  e.a - t,   e.b + t,   e.a + t,   e.b + arm },
							{ kBtnDpadLeft,  e.a - arm, e.b - t,   e.a - t,   e.b + t   },
							{ kBtnDpadRight, e.a + t,   e.b - t,   e.a + arm, e.b + t   },
						}};
						dl->AddRectFilled(at(e.a - t, e.b - t), at(e.a + t, e.b + t), colIdle);
						for (const ArmSpec& a : arms)
						{
							dl->AddRectFilled(at(a.x0, a.y0), at(a.x1, a.y1),
							                  pressed(a.mask) ? colLight : colIdle, 1.5f * k);
						}
						const ImVec2 pts[12] = {
							at(e.a - t,   e.b - arm), at(e.a + t,   e.b - arm), at(e.a + t,   e.b - t),
							at(e.a + arm, e.b - t),   at(e.a + arm, e.b + t),   at(e.a + t,   e.b + t),
							at(e.a + t,   e.b + arm), at(e.a - t,   e.b + arm), at(e.a - t,   e.b + t),
							at(e.a - arm, e.b + t),   at(e.a - arm, e.b - t),   at(e.a - t,   e.b - t),
						};
						dl->AddPolyline(pts, 12, colOutline, ImDrawFlags_Closed, line);
						break;
					}
					case ElementKind::Stick:
					{
						const ImVec2 c = at(e.a, e.b);
						const float r = e.c * k;
						if (e.octagon)
						{
							dl->AddNgonFilled(c, r, colIdle, 8);
							dl->AddNgon(c, r, colRim, 8, line);
						}
						else
						{
							dl->AddCircleFilled(c, r, colIdle);
							dl->AddCircle(c, r, colRim, 0, line);
						}
						float sx = (e.which == 0) ? p.stick_x : p.sub_x;
						float sy = (e.which == 0) ? p.stick_y : p.sub_y;
						clamp_stick_to_gate(sx, sy);
						const float dotR = std::max(r * 0.3f, 2.0f);
						const float travel = std::max(0.0f, r - dotR * 0.6f);
						const ImVec2 dotPos(c.x + sx * travel, c.y - sy * travel);
						dl->AddLine(c, dotPos, colElem, line);
						dl->AddCircleFilled(dotPos, dotR, colElem);
						break;
					}
					case ElementKind::Trigger:
					{
						const float analog = (e.which == 0) ? p.trigger_l : p.trigger_r;
						const bool digital = pressed(e.mask);
						const float frac = digital ? 1.0f : normalize_float_trigger(analog);
						const ImVec2 p0 = at(e.a, e.b);
						const ImVec2 p1 = at(e.c, e.d);
						const float rounding = (p1.y - p0.y) * 0.5f;
						dl->AddRectFilled(p0, p1, colIdle, rounding);
						if (frac > 0.005f)
						{
							const float fillW = (p1.x - p0.x) * frac;
							const ImU32 fillCol = digital ? colElem : colAnalog;
							if (e.which == 0)
								dl->AddRectFilled(p0, ImVec2(p0.x + fillW, p1.y), fillCol, rounding);
							else
								dl->AddRectFilled(ImVec2(p1.x - fillW, p0.y), p1, fillCol, rounding);
						}
						dl->AddRect(p0, p1, colOutline, rounding, 0, line);
						DrawCenteredLabel(dl, font, ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f),
						                  7.5f * k, e.label, digital ? colLabelPressed : colLabel);
						break;
					}
				}
			}
		}

		bool ParseSimpleEnvBool(const char* name, bool& out) noexcept
		{
			const char* raw = std::getenv(name);
			if (!raw || !raw[0])
				return false;
			InputDisplayConfig tmp{};
			if (!parse_env_config(raw, tmp))
				return false;
			out = tmp.enabled;
			return true;
		}
	} // namespace

	void InitFromEnv() noexcept
	{
		InputDisplayConfig cfg{};
		const char* envVal = std::getenv("FORGLORY_INPUT_DISPLAY");
		if (!envVal || !envVal[0])
			envVal = std::getenv("SM4SHNET_INPUT_DISPLAY");
		if (envVal && envVal[0])
			(void)parse_env_config(envVal, cfg);

		bool replaysFlag = false;
		if (ParseSimpleEnvBool("FORGLORY_INPUT_DISPLAY_REPLAYS", replaysFlag))
		{
			cfg.show_in_replays = replaysFlag;
			cfg.has_explicit_replays = true;
		}
		bool everyoneFlag = false;
		if (ParseSimpleEnvBool("FORGLORY_INPUT_DISPLAY_EVERYONE", everyoneFlag))
		{
			cfg.show_everyone = everyoneFlag;
		}
		ViewStore().set_config(normalize_config(cfg));
	}

	void ApplyConfig(const InputDisplayConfig& cfg) noexcept
	{
		ViewStore().set_config(cfg);
	}

	InputDisplayConfig GetConfig() noexcept
	{
		return ViewStore().get_config();
	}

	bool ShouldRender(bool isReplayOrSpectate) noexcept
	{
		return ViewStore().should_render(isReplayOrSpectate);
	}

	void ObserveLocalGcPad(uint32_t globalPort, const GameCube::PadStatus& pad) noexcept
	{
		const PadSnapshot snap = decode_gc_pad(
			pad.buttons,
			pad.stickX,
			pad.stickY,
			pad.cStickX,
			pad.cStickY,
			pad.triggerL,
			pad.triggerR,
			pad.IsConnected(),
			-1);
		ViewStore().observe_local_gc_pad(globalPort, snap);
	}

	void ObserveLocalVpad(int channel, uint32_t buttons, float lx, float ly, float rx, float ry) noexcept
	{
		if (channel < 0)
			return;
		const PadSnapshot snap = decode_vpad_pad(buttons, lx, ly, rx, ry, -1.0f, -1.0f, true, -1);
		ViewStore().observe_local_vpad(static_cast<uint32_t>(channel), snap);
	}

	void ObserveLocalKpad(int channel, uint8_t devType, uint32_t buttons, float lx, float ly, float rx, float ry) noexcept
	{
		if (channel < 0)
			return;
		PadSnapshot snap{};
		if (smash4_online::is_kpad_sideways_wiimote_dev_type(devType) ||
		    smash4_online::is_kpad_nunchuk_dev_type(devType))
		{
			snap = decode_kpad_wiimote_pad(
				static_cast<uint16_t>(buttons & 0xFFFFu), devType, lx, ly, true, -1);
		}
		else
		{
			snap = decode_kpad_pro_pad(buttons, lx, ly, rx, ry, true, -1);
		}
		ViewStore().observe_local_kpad(static_cast<uint32_t>(channel), snap);
	}

	void ObserveSessionFrame(uint8_t activeSlotMask,
	                         uint8_t gcSlotMask,
	                         const Rollback::PadInput* inputs,
	                         const GameCube::PadStatus* gcInputs,
	                         bool isReplayOrSpectate) noexcept
	{
		std::array<PadSnapshot, kMaxShownPads> pads{};
		size_t count = 0u;
		for (int slot = 0; slot < 8 && count < kMaxShownPads; ++slot)
		{
			const uint8_t bit = static_cast<uint8_t>(1u << slot);
			if ((activeSlotMask & bit) == 0u)
				continue;

			PadSnapshot snap{};
			if ((gcSlotMask & bit) != 0u && gcInputs)
			{
				const GameCube::PadStatus& gc = gcInputs[slot];
				snap = decode_gc_pad(
					gc.buttons, gc.stickX, gc.stickY, gc.cStickX, gc.cStickY,
					gc.triggerL, gc.triggerR, true, slot);
			}
			else if (inputs)
			{
				const Rollback::PadInput& vp = inputs[slot];
				if (vp.hasRawGC && vp.rawGC.IsConnected())
				{
					snap = decode_gc_pad(
						vp.rawGC.buttons, vp.rawGC.stickX, vp.rawGC.stickY,
						vp.rawGC.cStickX, vp.rawGC.cStickY,
						vp.rawGC.triggerL, vp.rawGC.triggerR, true, slot);
				}
				else if (vp.hasRawKpad)
				{
					snap = decode_kpad_wiimote_pad(
						vp.kpadHold, vp.kpadDevType, vp.kpadFsStickX, vp.kpadFsStickY, true, slot);
				}
				else
				{
					const uint32_t btns = (vp.rawMappedVpadButtons != 0u) ? vp.rawMappedVpadButtons : vp.buttons;
					snap = decode_vpad_pad(
						btns, vp.lx, vp.ly, vp.rx, vp.ry, vp.triggerL, vp.triggerR, true, slot);
				}
			}
			else
			{
				continue;
			}
			pads[count++] = snap;
		}
		ViewStore().observe_session_pads(pads.data(), count, isReplayOrSpectate);
	}

	void ClearSessionPads() noexcept
	{
		ViewStore().clear_session_pads();
	}

	void Reset() noexcept
	{
		ViewStore().reset();
		std::lock_guard lk(StatusMutex());
		StatusString() = R"({"enabled":false,"frames":0,"boxes":[]})";
	}

	size_t RenderToDrawList(ImDrawList* dl,
	                        ImFont* font,
	                        float presentX,
	                        float presentY,
	                        float presentW,
	                        float presentH,
	                        float dpiScale,
	                        bool isReplayOrSpectate)
	{
		const RenderSnapshot snap = ViewStore().snapshot_for_render(isReplayOrSpectate);
		std::array<PlacedBox, kMaxShownPads> boxes{};
		size_t placed = 0u;
		if (dl && snap.should_draw && snap.count > 0u && presentW > 1.0f && presentH > 1.0f)
		{
			const PictureRect rect{ presentX, presentY, presentX + presentW, presentY + presentH };
			placed = compute_layout_boxes(rect, snap.config, snap.pads.data(), snap.count, boxes);
			const bool labelPort = placed > 1u;
			for (size_t i = 0u; i < placed; ++i)
			{
				DrawPlacedBox(dl, font, boxes[i], dpiScale, snap.config.opacity, labelPort);
			}
		}

		// Record compact diagnostic JSON for test assertions without fmt dependency.
		std::string json = "{\"enabled\":";
		json += snap.should_draw ? "true" : "false";
		json += ",\"frames\":" + std::to_string(snap.frames) + ",\"boxes\":[";
		for (size_t i = 0u; i < placed; ++i)
		{
			char buf[256]{};
			const PlacedBox& b = boxes[i];
			std::snprintf(
				buf, sizeof(buf),
				"%s{\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f,\"port\":%d,\"type\":\"%s\",\"buttons\":%u,"
				"\"stick\":[%.3f,%.3f],\"sub\":[%.3f,%.3f],\"triggers\":[%.3f,%.3f]}",
				i ? "," : "",
				b.x, b.y, b.w, b.h, b.pad.port, controller_type_name(b.pad.type),
				static_cast<unsigned>(b.pad.buttons),
				b.pad.stick_x, b.pad.stick_y, b.pad.sub_x, b.pad.sub_y,
				b.pad.trigger_l, b.pad.trigger_r);
			json += buf;
		}
		json += "]}";
		{
			std::lock_guard lk(StatusMutex());
			StatusString() = std::move(json);
		}
		return placed;
	}

	size_t Render(float presentX,
	              float presentY,
	              float presentW,
	              float presentH,
	              float dpiScale,
	              bool isReplayOrSpectate,
	              ImFont* font)
	{
		ImDrawList* dl = ImGui::GetBackgroundDrawList();
		return RenderToDrawList(dl, font, presentX, presentY, presentW, presentH, dpiScale, isReplayOrSpectate);
	}

	std::string GetStatusJson()
	{
		std::lock_guard lk(StatusMutex());
		return StatusString();
	}
} // namespace ForGloryOnline::InputDisplayUi
