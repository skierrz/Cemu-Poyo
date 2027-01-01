// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/ForGloryInputDisplayUi.h"

#include "Cafe/Rollback/Rollback.h"
#include "smash4_online/kpad_codec.h"

#include <imgui.h>
#include <imgui_internal.h>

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
		                       ImU32 color,
		                       ImU32 shadowColor = 0u,
		                       float shadowOff = 0.0f)
		{
			if (!dl || !text || !text[0] || sizePx <= 1.0f)
				return;
			ImFont* useFont = font ? font : ImGui::GetFont();
			if (!useFont)
				return;
			const ImVec2 ts = useFont->CalcTextSizeA(sizePx, FLT_MAX, 0.0f, text);
			const ImVec2 pos(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f);
			if (shadowColor != 0u && shadowOff > 0.0f)
			{
				dl->AddText(useFont, sizePx, ImVec2(pos.x + shadowOff, pos.y + shadowOff),
				            shadowColor, text);
			}
			dl->AddText(useFont, sizePx, pos, color, text);
		}

		// ---- P+TMM GameCube vector primitives (zero-seam concave kidney-bean arcs,
		//      8-notch octagonal gates, mirrored two-stage analog triggers, halo wireframe) ----

		constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
		constexpr int kBeanArcSteps = 12;
		constexpr int kBeanCapSteps = 6;
		constexpr int kBeanPerimeterCount = (kBeanArcSteps + 1) * 2 + (kBeanCapSteps - 1) * 2; // 36

		void BuildBeanPerimeter(ImVec2 ac,
		                        float arcR,
		                        float halfT,
		                        float deg0,
		                        float deg1,
		                        std::array<ImVec2, kBeanPerimeterCount>& outPts) noexcept
		{
			size_t n = 0u;
			const float rOut = arcR + halfT;
			const float rIn = std::max(0.5f, arcR - halfT);
			for (int i = 0; i <= kBeanArcSteps; ++i)
			{
				const float deg = deg0 + (deg1 - deg0) * (static_cast<float>(i) / static_cast<float>(kBeanArcSteps));
				const float rad = deg * kDegToRad;
				outPts[n++] = ImVec2(ac.x + rOut * std::cos(rad), ac.y - rOut * std::sin(rad));
			}
			const float rad1 = deg1 * kDegToRad;
			const ImVec2 cap1(ac.x + arcR * std::cos(rad1), ac.y - arcR * std::sin(rad1));
			for (int k = 1; k < kBeanCapSteps; ++k)
			{
				const float rad = (deg1 + static_cast<float>(k) * (180.0f / static_cast<float>(kBeanCapSteps))) * kDegToRad;
				outPts[n++] = ImVec2(cap1.x + halfT * std::cos(rad), cap1.y - halfT * std::sin(rad));
			}
			for (int i = kBeanArcSteps; i >= 0; --i)
			{
				const float deg = deg0 + (deg1 - deg0) * (static_cast<float>(i) / static_cast<float>(kBeanArcSteps));
				const float rad = deg * kDegToRad;
				outPts[n++] = ImVec2(ac.x + rIn * std::cos(rad), ac.y - rIn * std::sin(rad));
			}
			const float rad0 = deg0 * kDegToRad;
			const ImVec2 cap0(ac.x + arcR * std::cos(rad0), ac.y - arcR * std::sin(rad0));
			for (int k = 1; k < kBeanCapSteps; ++k)
			{
				const float rad = (deg0 + 180.0f + static_cast<float>(k) * (180.0f / static_cast<float>(kBeanCapSteps))) * kDegToRad;
				outPts[n++] = ImVec2(cap0.x + halfT * std::cos(rad), cap0.y - halfT * std::sin(rad));
			}
		}

		void AddBeanRingGrad(ImDrawList* dl,
		                     ImVec2 ac,
		                     float arcR,
		                     float outT,
		                     float inT,
		                     float deg0,
		                     float deg1,
		                     ImU32 outCol,
		                     ImU32 inCol)
		{
			if (!dl || ((outCol | inCol) & IM_COL32_A_MASK) == 0u || outT <= inT + 0.05f)
				return;
			std::array<ImVec2, kBeanPerimeterCount> outPts{};
			std::array<ImVec2, kBeanPerimeterCount> inPts{};
			BuildBeanPerimeter(ac, arcR, outT, deg0, deg1, outPts);
			BuildBeanPerimeter(ac, arcR, std::max(0.25f, inT), deg0, deg1, inPts);

			const ImVec2 uv = dl->_Data ? dl->_Data->TexUvWhitePixel : ImVec2(0.0f, 0.0f);
			constexpr int N = kBeanPerimeterCount;
			dl->PrimReserve(N * 6, N * 2);
			const ImDrawIdx baseIdx = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
			for (int i = 0; i < N; ++i)
			{
				dl->PrimWriteVtx(outPts[static_cast<size_t>(i)], uv, outCol);
				dl->PrimWriteVtx(inPts[static_cast<size_t>(i)], uv, inCol);
			}
			for (int i = 0; i < N; ++i)
			{
				const int next = (i + 1) % N;
				const ImDrawIdx o0 = static_cast<ImDrawIdx>(baseIdx + i * 2);
				const ImDrawIdx i0 = static_cast<ImDrawIdx>(baseIdx + i * 2 + 1);
				const ImDrawIdx o1 = static_cast<ImDrawIdx>(baseIdx + next * 2);
				const ImDrawIdx i1 = static_cast<ImDrawIdx>(baseIdx + next * 2 + 1);
				dl->PrimWriteIdx(o0); dl->PrimWriteIdx(i0); dl->PrimWriteIdx(o1);
				dl->PrimWriteIdx(i0); dl->PrimWriteIdx(i1); dl->PrimWriteIdx(o1);
			}
		}

		void AddBeanFilledAA(ImDrawList* dl,
		                     ImVec2 ac,
		                     float arcR,
		                     float halfT,
		                     float deg0,
		                     float deg1,
		                     ImU32 col,
		                     float aaPx)
		{
			if (!dl || (col & IM_COL32_A_MASK) == 0u || halfT <= 0.25f)
				return;
			const ImVec2 uv = dl->_Data ? dl->_Data->TexUvWhitePixel : ImVec2(0.0f, 0.0f);
			const float rOut = arcR + halfT;
			const float rIn = std::max(0.5f, arcR - halfT);

			// 1. Disjoint curved annular triangle strip
			const int stripVerts = (kBeanArcSteps + 1) * 2;
			const int stripIdxs = kBeanArcSteps * 6;
			dl->PrimReserve(stripIdxs, stripVerts);
			const ImDrawIdx stripBase = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
			for (int i = 0; i <= kBeanArcSteps; ++i)
			{
				const float deg = deg0 + (deg1 - deg0) * (static_cast<float>(i) / static_cast<float>(kBeanArcSteps));
				const float rad = deg * kDegToRad;
				const float c = std::cos(rad);
				const float s = std::sin(rad);
				dl->PrimWriteVtx(ImVec2(ac.x + rOut * c, ac.y - rOut * s), uv, col);
				dl->PrimWriteVtx(ImVec2(ac.x + rIn * c, ac.y - rIn * s), uv, col);
			}
			for (int i = 0; i < kBeanArcSteps; ++i)
			{
				const ImDrawIdx o0 = static_cast<ImDrawIdx>(stripBase + i * 2);
				const ImDrawIdx i0 = static_cast<ImDrawIdx>(stripBase + i * 2 + 1);
				const ImDrawIdx o1 = static_cast<ImDrawIdx>(stripBase + (i + 1) * 2);
				const ImDrawIdx i1 = static_cast<ImDrawIdx>(stripBase + (i + 1) * 2 + 1);
				dl->PrimWriteIdx(o0); dl->PrimWriteIdx(i0); dl->PrimWriteIdx(o1);
				dl->PrimWriteIdx(i0); dl->PrimWriteIdx(i1); dl->PrimWriteIdx(o1);
			}

			// 2. Two disjoint semicircular end-cap fans (matching P+TMM fillBean)
			const auto emitCap = [&](float anchorDeg, float startDeg) {
				const float aRad = anchorDeg * kDegToRad;
				const ImVec2 capC(ac.x + arcR * std::cos(aRad), ac.y - arcR * std::sin(aRad));
				dl->PrimReserve(kBeanCapSteps * 3, kBeanCapSteps + 2);
				const ImDrawIdx capBase = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
				dl->PrimWriteVtx(capC, uv, col);
				for (int k = 0; k <= kBeanCapSteps; ++k)
				{
					const float rad = (startDeg + static_cast<float>(k) * (180.0f / static_cast<float>(kBeanCapSteps))) * kDegToRad;
					dl->PrimWriteVtx(ImVec2(capC.x + halfT * std::cos(rad), capC.y - halfT * std::sin(rad)), uv, col);
				}
				for (int k = 0; k < kBeanCapSteps; ++k)
				{
					dl->PrimWriteIdx(capBase);
					dl->PrimWriteIdx(static_cast<ImDrawIdx>(capBase + 1 + k));
					dl->PrimWriteIdx(static_cast<ImDrawIdx>(capBase + 2 + k));
				}
			};
			emitCap(deg1, deg1);
			emitCap(deg0, deg0 + 180.0f);

			// 3. Outer sub-pixel alpha-feathered AA fringe (zero interior overlap)
			if (aaPx > 0.05f)
			{
				AddBeanRingGrad(dl, ac, arcR, halfT + aaPx, halfT, deg0, deg1, col & ~IM_COL32_A_MASK, col);
			}
		}

		void AddBeanRingAA(ImDrawList* dl,
		                   ImVec2 ac,
		                   float arcR,
		                   float outT,
		                   float inT,
		                   float deg0,
		                   float deg1,
		                   ImU32 col,
		                   float aaPx,
		                   bool innerFeather)
		{
			if (!dl || (col & IM_COL32_A_MASK) == 0u)
				return;
			const ImU32 zero = col & ~IM_COL32_A_MASK;
			AddBeanRingGrad(dl, ac, arcR, outT, inT, deg0, deg1, col, col);
			if (aaPx > 0.05f)
			{
				AddBeanRingGrad(dl, ac, arcR, outT + aaPx, outT, deg0, deg1, zero, col);
				if (innerFeather && inT > aaPx + 0.35f)
				{
					AddBeanRingGrad(dl, ac, arcR, inT, inT - aaPx, deg0, deg1, col, zero);
				}
			}
		}

		void BuildOctagonPoints(ImVec2 c, float r, std::array<ImVec2, 8>& outPts) noexcept
		{
			// Cardinal + 45-degree GameCube gate notches (0, 45, 90, 135, 180, 225, 270, 315 deg)
			for (int i = 0; i < 8; ++i)
			{
				const float rad = static_cast<float>(i) * 45.0f * kDegToRad;
				outPts[static_cast<size_t>(i)] = ImVec2(c.x + std::cos(rad) * r, c.y - std::sin(rad) * r);
			}
		}

		void AddHalfRoundedTriggerBarFill(ImDrawList* dl,
		                                  float ix,
		                                  float iy,
		                                  float iw,
		                                  float ih,
		                                  float fw,
		                                  bool fillRightToLeft,
		                                  ImU32 col)
		{
			if (!dl || fw <= 0.35f || ih <= 0.5f || (col & IM_COL32_A_MASK) == 0u)
				return;
			const float ry = ih * 0.5f;
			const float cy = iy + ry;
			if (fw <= ry)
			{
				const float inset = ry * 0.22f;
				const float sw = std::max(1.0f, fw - inset * 0.5f);
				const float sx = fillRightToLeft ? (ix + iw - inset - sw) : (ix + inset);
				dl->AddRectFilled(ImVec2(sx, iy + ih * 0.18f), ImVec2(sx + sw, iy + ih * 0.82f), col, ry * 0.35f);
				return;
			}
			constexpr int kCapPts = 8;
			std::array<ImVec2, kCapPts + 3> poly{};
			size_t n = 0u;
			if (!fillRightToLeft)
			{
				const float lcx = ix + ry;
				const float edgeX = ix + fw;
				for (int k = 0; k <= kCapPts; ++k)
				{
					// 90 deg (top) -> 270 deg (bottom) around left semicircle
					const float rad = (90.0f + static_cast<float>(k) * (180.0f / static_cast<float>(kCapPts))) * kDegToRad;
					poly[n++] = ImVec2(lcx + std::cos(rad) * ry, cy - std::sin(rad) * ry);
				}
				poly[n++] = ImVec2(edgeX, iy + ih);
				poly[n++] = ImVec2(edgeX, iy);
			}
			else
			{
				const float rcx = ix + iw - ry;
				const float edgeX = ix + iw - fw;
				for (int k = 0; k <= kCapPts; ++k)
				{
					// -90 deg (bottom) -> +90 deg (top) around right semicircle
					const float rad = (-90.0f + static_cast<float>(k) * (180.0f / static_cast<float>(kCapPts))) * kDegToRad;
					poly[n++] = ImVec2(rcx + std::cos(rad) * ry, cy - std::sin(rad) * ry);
				}
				poly[n++] = ImVec2(edgeX, iy);
				poly[n++] = ImVec2(edgeX, iy + ih);
			}
			dl->AddConvexPolyFilled(poly.data(), static_cast<int>(n), col);
		}

		// Authentic P+TMM bare floating wireframe GameCube controller renderer.
		void DrawPplusGameCubeBox(ImDrawList* dl,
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
			const float scaleDpi = std::clamp(dpiScale, 0.5f, 4.0f);
			const float aaPx = std::clamp(0.75f * scaleDpi, 0.65f, 1.5f);
			const float shadowOff = std::max(1.0f, 1.1f * k);
			const PadSnapshot& p = box.pad;

			const auto pressed = [&](uint32_t mask) noexcept -> bool {
				if (mask == 0u)
					return false;
				if (mask == kBtnZ)
					return (p.buttons & (kBtnZ | kBtnZR)) != 0u;
				return (p.buttons & mask) == mask;
			};

			const ImU32 colHalo = ToImCol32(kPplusHalo, opacity);
			const ImU32 colInterior = ToImCol32(kPplusInterior, opacity);
			const ImU32 colCutout = ToImCol32(kPplusCutout, opacity);
			const ImU32 colWhite = ToImCol32(kPplusWhite, opacity);
			const ImU32 colWhiteDim = ToImCol32(kPplusWhiteDim, opacity);
			const ImU32 colDpadIdle = ToImCol32(kPplusDpadIdle, opacity);
			const ImU32 colTrigAnalog = ToImCol32(kPplusTrigAnalog, opacity);
			const ImU32 colStemWhite = ToImCol32(kPplusStemWhite, opacity);
			const ImU32 colStemYellow = ToImCol32(kPplusStemYellow, opacity);
			const ImU32 colCapOutline = ToImCol32(kPplusCapOutline, opacity);

			if (labelPort && p.port >= 0 && p.port < 4)
			{
				char portBuf[8]{};
				std::snprintf(portBuf, sizeof(portBuf), "P%d", p.port + 1);
				DrawCenteredLabel(dl, font, at(77.0f, 14.0f), std::max(10.5f * k, 8.0f), portBuf,
				                  ToImCol32(kPortColors[static_cast<size_t>(p.port)], opacity),
				                  colHalo, shadowOff);
			}

			for (const LayoutElement& e : get_layout(ControllerType::GameCube))
			{
				constexpr float kPplusIdleColoredAlphaScale = 0.68f;
				const bool isColoredBtn = (e.mask == kBtnA || e.mask == kBtnB || e.mask == kBtnZ);
				const ImU32 colElem = ToImCol32(e.color, opacity);
				const ImU32 colElemIdle = isColoredBtn
					? ToImCol32(e.color, opacity * kPplusIdleColoredAlphaScale)
					: colElem;

				switch (e.kind)
				{
					case ElementKind::Trigger:
					{
						const float analog = (e.which == 0) ? p.trigger_l : p.trigger_r;
						const bool digital = pressed(e.mask);
						const float aFrac = normalize_float_trigger(analog);
						const ImVec2 p0 = at(e.a, e.b);
						const ImVec2 p1 = at(e.c, e.d);
						const float w = p1.x - p0.x;
						const float h = p1.y - p0.y;
						const float rounding = h * 0.5f;
						const float rim = std::max(1.4f, 1.95f * k);
						const float halo = std::max(1.0f, 1.35f * k);

						// Outer dark halo ring
						dl->AddRect(ImVec2(p0.x - halo * 0.5f, p0.y - halo * 0.5f),
						            ImVec2(p1.x + halo * 0.5f, p1.y + halo * 0.5f),
						            colHalo, rounding + halo * 0.5f, 0, halo + rim);

						if (digital)
						{
							// Full solid bright white digital click flash (matching P+TMM drawTriggerBar)
							dl->AddRectFilled(p0, p1, colWhite, rounding);
						}
						else
						{
							const float inset = std::max(0.5f, rim * 0.45f);
							const float ix = p0.x + inset;
							const float iy = p0.y + inset;
							const float iw = std::max(1.0f, w - 2.0f * inset);
							const float ih = std::max(1.0f, h - 2.0f * inset);

							dl->AddRectFilled(ImVec2(ix, iy), ImVec2(ix + iw, iy + ih), colInterior, ih * 0.5f);
							if (aFrac > 0.01f)
							{
								const float analogW = iw * kPplusTriggerAnalogZone;
								AddHalfRoundedTriggerBarFill(dl, ix, iy, iw, ih, analogW * aFrac, e.which != 0, colTrigAnalog);
							}
							dl->AddRect(p0, p1, colWhiteDim, rounding, 0, rim);
						}
						break;
					}
					case ElementKind::Pill:
					{
						const bool on = pressed(e.mask);
						const ImVec2 p0 = at(e.a, e.b);
						const ImVec2 p1 = at(e.c, e.d);
						const float rounding = std::min(p1.x - p0.x, p1.y - p0.y) * 0.5f;
						const float rim = std::max(1.4f, 1.9f * k);
						const float halo = std::max(1.0f, 1.35f * k);

						dl->AddRect(ImVec2(p0.x - halo * 0.5f, p0.y - halo * 0.5f),
						            ImVec2(p1.x + halo * 0.5f, p1.y + halo * 0.5f),
						            colHalo, rounding + halo * 0.5f, 0, halo + rim);
						if (on)
						{
							dl->AddRectFilled(p0, p1, colElem, rounding);
							DrawCenteredLabel(dl, font, ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f),
							                  std::max(7.6f * k, 6.0f), e.label, colCutout);
						}
						else
						{
							const float inset = std::max(0.5f, rim * 0.45f);
							dl->AddRectFilled(ImVec2(p0.x + inset, p0.y + inset),
							                  ImVec2(p1.x - inset, p1.y - inset),
							                  colInterior, std::max(0.5f, rounding - inset));
							dl->AddRect(p0, p1, colElemIdle, rounding, 0, rim);
							DrawCenteredLabel(dl, font, ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f),
							                  std::max(7.6f * k, 6.0f), e.label, colElemIdle, colHalo, shadowOff);
						}
						break;
					}
					case ElementKind::Circle:
					{
						const bool on = pressed(e.mask);
						const ImVec2 center = at(e.a, e.b);
						const float r = e.c * k;
						const float rim = std::max(1.4f, ((e.c >= 12.0f) ? 2.15f : 1.85f) * k);
						const float halo = std::max(1.0f, 1.35f * k);
						const ImU32 fillOnCol = (e.mask == kBtnStart) ? colWhite : colElem;
						const float lblPx = std::max(e.c * 1.12f * k, 6.0f);

						dl->AddCircle(center, r + halo * 0.5f, colHalo, 32, halo + rim);
						if (on)
						{
							dl->AddCircleFilled(center, r, fillOnCol, 32);
							DrawCenteredLabel(dl, font, center, lblPx, e.label, colCutout);
						}
						else
						{
							dl->AddCircleFilled(center, std::max(1.0f, r - rim * 0.45f), colInterior, 32);
							dl->AddCircle(center, r, colElemIdle, 32, rim);
							DrawCenteredLabel(dl, font, center, lblPx, e.label, colElemIdle, colHalo, shadowOff);
						}
						break;
					}
					case ElementKind::Bean:
					{
						const bool on = pressed(e.mask);
						const ImVec2 ac = at(e.a, e.b);
						const float arcR = e.c * k;
						const float halfT = e.d * k;
						const float rim = std::max(1.35f, 1.75f * k);
						const float halo = std::max(1.0f, 1.35f * k);

						AddBeanRingAA(dl, ac, arcR, halfT + halo, std::max(0.5f, halfT - 0.4f * k),
						              e.deg0, e.deg1, colHalo, aaPx, false);
						if (on)
						{
							AddBeanFilledAA(dl, ac, arcR, halfT, e.deg0, e.deg1, colElem, aaPx);
						}
						else
						{
							AddBeanFilledAA(dl, ac, arcR, std::max(0.5f, halfT - rim * 0.85f),
							                e.deg0, e.deg1, colInterior, 0.0f);
							AddBeanRingAA(dl, ac, arcR, halfT, std::max(0.5f, halfT - rim),
							              e.deg0, e.deg1, colElem, aaPx, true);
						}
						if (e.label && e.label[0])
						{
							const float midRad = 0.5f * (e.deg0 + e.deg1) * kDegToRad;
							const ImVec2 lblPos(ac.x + arcR * std::cos(midRad), ac.y - arcR * std::sin(midRad));
							const float lblPx = std::max(8.2f * k, 6.0f);
							if (on)
								DrawCenteredLabel(dl, font, lblPos, lblPx, e.label, colCutout);
							else
								DrawCenteredLabel(dl, font, lblPos, lblPx, e.label, colElem, colHalo, shadowOff);
						}
						break;
					}
					case ElementKind::Stick:
					{
						const ImVec2 c = at(e.a, e.b);
						const float r = e.c * k;
						const float rim = std::max(1.6f, 2.45f * k);
						const float halo = std::max(1.1f, 1.45f * k);
						const bool isC = (e.which != 0);

						std::array<ImVec2, 8> haloOct{};
						std::array<ImVec2, 8> gateOct{};
						std::array<ImVec2, 8> innerOct{};
						BuildOctagonPoints(c, r + halo * 0.5f, haloOct);
						BuildOctagonPoints(c, r, gateOct);
						BuildOctagonPoints(c, std::max(1.0f, r - rim * 0.45f), innerOct);

						dl->AddPolyline(haloOct.data(), 8, colHalo, ImDrawFlags_Closed, halo + rim);
						dl->AddConvexPolyFilled(innerOct.data(), 8, colInterior);
						dl->AddPolyline(gateOct.data(), 8, colElem, ImDrawFlags_Closed, rim);

						float sx = isC ? p.sub_x : p.stick_x;
						float sy = isC ? p.sub_y : p.stick_y;
						clamp_stick_to_gate(sx, sy);

						const float dotR = std::max((isC ? 4.67f : 5.82f) * k, 2.2f);
						const float travel = std::max(0.0f, (r - rim) - dotR);
						const ImVec2 dotPos(c.x + sx * travel, c.y - sy * travel);
						if (std::fabs(sx) > 0.005f || std::fabs(sy) > 0.005f)
						{
							dl->AddLine(c, dotPos, isC ? colStemYellow : colStemWhite, std::max(1.5f, 2.0f * k));
						}
						// Dark-rimmed stick cap stays legible even when resting against the bright gate rim
						dl->AddCircleFilled(dotPos, dotR + std::max(1.0f, 1.45f * k), colCapOutline, 24);
						dl->AddCircleFilled(dotPos, dotR, colElem, 24);
						break;
					}
					case ElementKind::DPad:
					{
						const float arm = e.c;
						const float t = e.d * 0.5f;
						const float rim = std::max(1.4f, 1.85f * k);
						const float halo = std::max(1.0f, 1.4f * k);
						const bool up = pressed(kBtnDpadUp);
						const bool down = pressed(kBtnDpadDown);
						const bool left = pressed(kBtnDpadLeft);
						const bool right = pressed(kBtnDpadRight);
						const bool anyDir = up || down || left || right;

						const ImVec2 pts[12] = {
							at(e.a - t,   e.b - arm), at(e.a + t,   e.b - arm), at(e.a + t,   e.b - t),
							at(e.a + arm, e.b - t),   at(e.a + arm, e.b + t),   at(e.a + t,   e.b + t),
							at(e.a + t,   e.b + arm), at(e.a - t,   e.b + arm), at(e.a - t,   e.b + t),
							at(e.a - arm, e.b + t),   at(e.a - arm, e.b - t),   at(e.a - t,   e.b - t),
						};
						dl->AddPolyline(pts, 12, colHalo, ImDrawFlags_Closed, halo * 2.0f + rim);
						// Zero-overlap 5-part cross interior + lit directional arms
						dl->AddRectFilled(at(e.a - t,   e.b - t),   at(e.a + t,   e.b + t),   colInterior);
						dl->AddRectFilled(at(e.a - t,   e.b - arm), at(e.a + t,   e.b - t),   up ? colWhite : colInterior);
						dl->AddRectFilled(at(e.a - t,   e.b + t),   at(e.a + t,   e.b + arm), down ? colWhite : colInterior);
						dl->AddRectFilled(at(e.a - arm, e.b - t),   at(e.a - t,   e.b + t),   left ? colWhite : colInterior);
						dl->AddRectFilled(at(e.a + t,   e.b - t),   at(e.a + arm, e.b + t),   right ? colWhite : colInterior);
						dl->AddPolyline(pts, 12, anyDir ? colWhite : colDpadIdle, ImDrawFlags_Closed, rim);
						break;
					}
					case ElementKind::Body:
						break;
				}
			}
		}

		void DrawPlacedBox(ImDrawList* dl,
		                   ImFont* font,
		                   const PlacedBox& box,
		                   float dpiScale,
		                   float opacity,
		                   bool labelPort)
		{
			if (box.pad.type == ControllerType::GameCube)
			{
				DrawPplusGameCubeBox(dl, font, box, dpiScale, opacity, labelPort);
				return;
			}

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
					case ElementKind::Bean:
						break;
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
	                        bool isReplayOrSpectate,
	                        bool localPadIsGc)
	{
		const RenderSnapshot snap = ViewStore().snapshot_for_render(isReplayOrSpectate);
		std::array<PlacedBox, kMaxShownPads> boxes{};
		size_t placed = 0u;
		if (dl && snap.should_draw && snap.count > 0u && presentW > 1.0f && presentH > 1.0f)
		{
			const PictureRect rect{ presentX, presentY, presentX + presentW, presentY + presentH };
			placed = compute_layout_boxes(rect, snap.config, snap.pads.data(), snap.count, boxes);
			const bool isLocalSinglePad = !isReplayOrSpectate && !snap.config.show_everyone && placed == 1u;
			const bool labelPort = placed > 1u;
			for (size_t i = 0u; i < placed; ++i)
			{
				boxes[i].pad.type = resolve_display_controller_type(
					snap.config.style, boxes[i].pad.type, isLocalSinglePad, localPadIsGc);
				DrawPlacedBox(dl, font, boxes[i], dpiScale, snap.config.opacity, labelPort);
			}
		}

		// Record compact diagnostic JSON for test assertions without fmt dependency.
		std::string json = "{\"enabled\":";
		json += snap.should_draw ? "true" : "false";
		json += ",\"style\":\"";
		json += layout_style_name(snap.config.style);
		json += "\",\"frames\":" + std::to_string(snap.frames) + ",\"boxes\":[";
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
	              ImFont* font,
	              bool localPadIsGc)
	{
		ImDrawList* dl = ImGui::GetBackgroundDrawList();
		return RenderToDrawList(dl, font, presentX, presentY, presentW, presentH, dpiScale, isReplayOrSpectate, localPadIsGc);
	}

	std::string GetStatusJson()
	{
		std::lock_guard lk(StatusMutex());
		return StatusString();
	}
} // namespace ForGloryOnline::InputDisplayUi
