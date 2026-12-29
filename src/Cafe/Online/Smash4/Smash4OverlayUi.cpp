#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4ReplayOverlay.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

#include "gui/interface/WindowSystem.h"
#include "imgui/imgui_extension.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace Smash4OverlayUi
{
namespace
{
	// ---- Constants ----
	constexpr int kKeypadRows = 4;
	constexpr int kKeypadCols = 10;
	constexpr char kKeypadGrid[kKeypadRows][kKeypadCols] = {
		{ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P' },
		{ 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', '#' },
		{ 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '1', '2', '3' },
		{ '4', '5', '6', '7', '8', '9', '0', '<', '!', '+' },
	};

	// Active Smash 4 palette (extracted from mounted game files when available, with Smash 4 sampled defaults)
	const Smash4Theme::Palette& Pal() noexcept { return Smash4Theme::GetPalette(); }

	// Updated once per frame in Render() so LatteOverlay stacks bottom-right Cemu notifications
	// cleanly above any active BrawlOnline-style bottom-right peer-wait OSD with zero overlap.
	std::atomic<float> g_lastBottomRightReservedHeightPx{ 0.0f };

	bool IsConsonantCodeCharAllowed(char c) noexcept
	{
		switch (c)
		{
		case 'B': case 'C': case 'D': case 'F': case 'G':
		case 'H': case 'J': case 'K': case 'L': case 'M':
		case 'N': case 'P': case 'Q': case 'R': case 'S':
		case 'T': case 'V': case 'W': case 'X': case 'Z':
			return true;
		default:
			return false;
		}
	}

	ImU32 MixColor(ImU32 a, ImU32 b, float t) noexcept
	{
		const float k = std::clamp(t, 0.0f, 1.0f);
		const auto ch = [&](int shift) -> ImU32 {
			const float ca = static_cast<float>((a >> shift) & 0xFF);
			const float cb = static_cast<float>((b >> shift) & 0xFF);
			return static_cast<ImU32>(std::clamp(ca + (cb - ca) * k + 0.5f, 0.0f, 255.0f));
		};
		return (ch(IM_COL32_R_SHIFT) << IM_COL32_R_SHIFT) |
		       (ch(IM_COL32_G_SHIFT) << IM_COL32_G_SHIFT) |
		       (ch(IM_COL32_B_SHIFT) << IM_COL32_B_SHIFT) |
		       (ch(IM_COL32_A_SHIFT) << IM_COL32_A_SHIFT);
	}

	ImU32 FadeColor(ImU32 color, float alpha) noexcept
	{
		const float a = static_cast<float>((color >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(alpha, 0.0f, 1.0f);
		return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(a + 0.5f) << IM_COL32_A_SHIFT);
	}

	void AddSoftShadowRect(ImDrawList* dl, const ImVec2& p0, const ImVec2& p1, float radius, float sc, float alpha = 1.0f)
	{
		for (int i = 3; i >= 1; --i)
		{
			const float grow = static_cast<float>(i) * 2.0f * sc;
			dl->AddRectFilled(
				ImVec2(p0.x - grow, p0.y - grow + 2.0f * sc),
				ImVec2(p1.x + grow, p1.y + grow + 2.0f * sc),
				FadeColor(IM_COL32(0, 0, 0, 42), alpha),
				radius + grow);
		}
	}

	void AddTranslucentCard(ImDrawList* dl, const ImVec2& p0, const ImVec2& p1, float radius, float sc,
	                        ImU32 fillCol, ImU32 borderCol, float borderW = 1.0f, float shadowAlpha = 1.0f)
	{
		if (shadowAlpha > 0.0f)
			AddSoftShadowRect(dl, p0, p1, radius, sc, shadowAlpha);
		dl->AddRectFilled(p0, p1, fillCol, radius);
		// Subtle Smash 4 inner bevel sheen along upper edge
		if (p1.y - p0.y > 18.0f * sc)
		{
			const float sheenH = std::min(p1.y - p0.y - 2.0f, 18.0f * sc);
			dl->AddRectFilledMultiColor(
				ImVec2(p0.x + 1.0f, p0.y + 1.0f),
				ImVec2(p1.x - 1.0f, p0.y + sheenH),
				IM_COL32(255, 255, 255, 16), IM_COL32(255, 255, 255, 16),
				IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 0));
		}
		if (borderW > 0.0f && (borderCol & IM_COL32_A_MASK) != 0)
			dl->AddRect(p0, p1, borderCol, radius, 0, borderW);
	}

	void AddShadowText(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 col,
	                   const char* text, const char* end = nullptr, uint8_t shadowAlpha = 180)
	{
		if (!text || text == end || !*text)
			return;
		const float colAlpha = static_cast<float>((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
		const uint8_t sa = static_cast<uint8_t>(static_cast<float>(shadowAlpha) * colAlpha + 0.5f);
		const float off = std::max(1.0f, std::round(size * 0.075f));
		dl->AddText(font, size, ImVec2(std::round(pos.x + off), std::round(pos.y + off)),
			IM_COL32(0, 0, 0, sa), text, end);
		dl->AddText(font, size, ImVec2(std::round(pos.x), std::round(pos.y)),
			col, text, end);
	}

	float CalcStartCapFontSize(float badgeFontSize) noexcept
	{
		return std::max(9.5f, std::round(badgeFontSize * 0.78f));
	}

	bool ResolveIconBadgeMetrics(ImFont* iconFont, const char* label, float h,
	                             const ImFontGlyph*& outGlyph, float& outW, float& outGw, float& outGh,
	                             bool isGc = false)
	{
		outGlyph = nullptr;
		outW = 0.0f;
		outGw = 0.0f;
		outGh = 0.0f;
		if (!iconFont || !label || !*label)
			return false;
		const ImWchar iconCp = Smash4Theme::ButtonIconCodepoint(label, isGc);
		if (iconCp == 0)
			return false;
		const ImFontGlyph* g = iconFont->FindGlyphNoFallback(iconCp);
		if (!g)
			return false;
		const float rawW = std::max(1.0f, g->X1 - g->X0);
		const float rawH = std::max(1.0f, g->Y1 - g->Y0);
		const float iconSz = std::ceil(h * 1.08f);
		float scale = iconSz / std::max(1.0f, iconFont->FontSize);
		if (rawH * scale > iconSz)
			scale = iconSz / rawH;
		outGlyph = g;
		outGw = rawW * scale;
		outGh = rawH * scale;
		// Preserve native aspect ratio for non-square shoulder/trigger glyphs without horizontal overflow.
		outW = std::ceil(std::max(h * 1.04f, outGw + 2.0f));
		return true;
	}

	float CalcButtonBadgeWidth(ImFont* font, ImFont* iconFont, float badgeFontSize, const char* label,
	                           bool isGc = false)
	{
		if (!label || !*label)
			return 0.0f;
		const float h = std::ceil(badgeFontSize * 1.32f);
		const ImFontGlyph* iconGlyph = nullptr;
		float iconW = 0.0f, iconGw = 0.0f, iconGh = 0.0f;
		if (ResolveIconBadgeMetrics(iconFont, label, h, iconGlyph, iconW, iconGw, iconGh, isGc))
			return iconW;
		if (std::strcmp(label, "START") == 0)
		{
			const float capSz = CalcStartCapFontSize(badgeFontSize);
			const float tw = font->CalcTextSizeA(capSz, FLT_MAX, 0.0f, label).x;
			const float padH = std::max(h * 0.85f, badgeFontSize * 1.05f);
			return std::ceil(std::max(h * 1.85f, tw + padH));
		}
		if (std::strlen(label) == 1)
			return h;
		const float tw = font->CalcTextSizeA(badgeFontSize, FLT_MAX, 0.0f, label).x;
		return std::max(h, tw + badgeFontSize * 0.78f);
	}

	float DrawButtonBadge(ImDrawList* dl, ImFont* font, ImFont* iconFont, float size, const ImVec2& pos,
	                      const char* label, ImU32 bgCol, ImU32 textCol, bool isGc = false)
	{
		if (!label || !*label)
			return 0.0f;
		const float h = std::ceil(size * 1.32f);
		const ImFontGlyph* g = nullptr;
		float iconW = 0.0f, gw = 0.0f, gh = 0.0f;
		if (ResolveIconBadgeMetrics(iconFont, label, h, g, iconW, gw, gh, isGc))
		{
			const float ix = std::round(pos.x + (iconW - gw) * 0.5f);
			const float iy = std::round(pos.y + (h - gh) * 0.5f);
			// Give the purple GameCube Z glyph (0xE3A3) a subtle luminous lilac-white backdrop
			// & rim so it pops crisply against dark charcoal pills.
			if (isGc && std::strcmp(label, "Z") == 0)
			{
				const float pad = 1.5f;
				const float rad = std::max(3.0f, h * 0.42f);
				dl->AddRectFilled(
					ImVec2(ix - pad, iy - pad),
					ImVec2(ix + gw + pad, iy + gh + pad),
					IM_COL32(236, 232, 255, 42),
					rad);
				dl->AddRect(
					ImVec2(ix - pad, iy - pad),
					ImVec2(ix + gw + pad, iy + gh + pad),
					IM_COL32(216, 204, 255, 118),
					rad, 0, 1.0f);
			}
			ImU32 tint = IM_COL32(255, 255, 255, 255);
			if (std::strcmp(label, "A") == 0) tint = IM_COL32(180, 255, 200, 255);
			else if (std::strcmp(label, "B") == 0) tint = IM_COL32(255, 196, 196, 255);
			else if (std::strcmp(label, "+") == 0) tint = IM_COL32(255, 232, 186, 255);
			dl->AddImage(iconFont->ContainerAtlas->TexID,
				ImVec2(ix, iy), ImVec2(ix + gw, iy + gh),
				ImVec2(g->U0, g->V0), ImVec2(g->U1, g->V1), tint);
			return iconW;
		}

		// Molded GameCube START/PAUSE button cap (neutral brushed silver-grey by default when bgCol == 0,
		// or deep physically-depressed Smash Crimson when actively held/highlighted).
		if (std::strcmp(label, "START") == 0)
		{
			const float capSz = CalcStartCapFontSize(size);
			const ImVec2 tsz = font->CalcTextSizeA(capSz, FLT_MAX, 0.0f, label);
			const float w = CalcButtonBadgeWidth(font, nullptr, size, label);
			const float bx = std::round(pos.x);
			const float by = std::round(pos.y);
			const float rad = h * 0.5f;
			const float lipH = std::clamp(std::round(h * 0.11f), 1.5f, 2.5f);
			const float hlInset = std::min(w * 0.40f, rad * 0.78f);
			const float hlThick = std::clamp(h * 0.06f, 1.0f, 1.5f);
			const bool defaultGcSilver = (bgCol == 0u);
			const bool pressedCrimson = (!defaultGcSilver && bgCol == Pal().accentRed);

			// Recessed dark socket rim around physical GameCube START cap
			dl->AddRectFilled(ImVec2(bx - 1.5f, by - 1.0f), ImVec2(bx + w + 1.5f, by + h + 1.5f),
				IM_COL32(6, 8, 12, 238), rad + 1.5f);

			if (defaultGcSilver)
			{
				const ImU32 bodyShadow = IM_COL32(132, 141, 158, 255);
				const ImU32 bodyFace = IM_COL32(204, 211, 222, 255); // #CCD3DE brushed silver (>12.4:1 vs #0E1218)
				const ImU32 rimHighlight = IM_COL32(246, 250, 255, 200);
				const ImU32 rimCol = IM_COL32(68, 74, 86, 215);
				const ImU32 inkCol = IM_COL32(14, 18, 24, 255);

				dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + w, by + h), bodyShadow, rad);
				dl->AddRectFilled(ImVec2(bx + 0.5f, by + 0.5f),
					ImVec2(bx + w - 0.5f, by + std::max(3.0f, h - lipH)), bodyFace, std::max(1.0f, rad - 0.5f));
				// Thin crisp top-rim highlight strictly outside text cap-height (zero mid-letter seam).
				dl->AddLine(ImVec2(bx + hlInset, by + 1.0f), ImVec2(bx + w - hlInset, by + 1.0f),
					rimHighlight, hlThick);
				dl->AddRect(ImVec2(bx, by), ImVec2(bx + w, by + h), rimCol, rad, 0, 1.0f);

				const ImVec2 tp(std::round(bx + (w - tsz.x) * 0.5f),
					std::round(by + (h - lipH * 0.5f - tsz.y) * 0.5f));
				dl->AddText(font, capSz, tp, inkCol, label);
			}
			else if (pressedCrimson)
			{
				// Deep depressed crimson face (#8E121A, >9.3:1 WCAG AAA against pure #FFFFFF ink)
				// with darkened recessed top lip and grounded dark outer bezel (zero layout shift).
				const ImU32 recessTop = IM_COL32(78, 10, 14, 255);
				const ImU32 pressedFace = IM_COL32(142, 18, 26, 255);
				const ImU32 pressedRim = IM_COL32(64, 8, 12, 235);
				dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + w, by + h), recessTop, rad);
				dl->AddRectFilled(ImVec2(bx + 1.0f, by + 2.0f),
					ImVec2(bx + w - 1.0f, by + h - 0.5f), pressedFace, std::max(1.0f, rad - 1.0f));
				dl->AddRect(ImVec2(bx, by), ImVec2(bx + w, by + h), pressedRim, rad, 0, 1.0f);

				const ImVec2 tp(std::round(bx + (w - tsz.x) * 0.5f),
					std::round(by + (h - tsz.y) * 0.5f + 0.5f));
				dl->AddText(font, capSz, tp, IM_COL32(255, 255, 255, 255), label);
			}
			else
			{
				const ImU32 bodyShadow = MixColor(bgCol, IM_COL32(14, 18, 24, 255), 0.34f);
				const ImU32 bodyFace = MixColor(bgCol, IM_COL32(14, 18, 24, 255), 0.14f);
				const ImU32 rimHighlight = MixColor(bgCol, IM_COL32(255, 255, 255, 255), 0.45f);
				const ImU32 rimCol = MixColor(bgCol, IM_COL32(255, 255, 255, 255), 0.30f);
				dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + w, by + h), bodyShadow, rad);
				dl->AddRectFilled(ImVec2(bx + 0.5f, by + 0.5f),
					ImVec2(bx + w - 0.5f, by + std::max(3.0f, h - lipH)), bodyFace, std::max(1.0f, rad - 0.5f));
				dl->AddLine(ImVec2(bx + hlInset, by + 1.0f), ImVec2(bx + w - hlInset, by + 1.0f),
					FadeColor(rimHighlight, 0.72f), hlThick);
				dl->AddRect(ImVec2(bx, by), ImVec2(bx + w, by + h), rimCol, rad, 0, 1.0f);

				const ImVec2 tp(std::round(bx + (w - tsz.x) * 0.5f),
					std::round(by + (h - lipH * 0.5f - tsz.y) * 0.5f));
				dl->AddText(font, capSz, tp, textCol, label);
			}
			return w;
		}

		const ImVec2 tsz = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
		const float w = CalcButtonBadgeWidth(font, nullptr, size, label);
		const float rad = h * 0.5f;

		dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bgCol, rad);
		dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), IM_COL32(238, 238, 242, 72), rad, 0, 1.0f);

		const ImVec2 tp(std::round(pos.x + (w - tsz.x) * 0.5f), std::round(pos.y + (h - tsz.y) * 0.5f));
		dl->AddText(font, size, tp, textCol, label);
		return w;
	}

	struct ViewportCtx
	{
		ImDrawList* dl = nullptr;
		ImFont* tiny = nullptr;
		ImFont* small = nullptr;
		ImFont* med = nullptr;
		ImFont* bigSmall = nullptr;
		ImFont* big = nullptr;
		ImFont* title = nullptr;
		ImFont* icons = nullptr;
		float tinySz = 12.6f;
		float smallSz = 15.1f;
		float medSz = 18.4f;
		float bigSz = 24.5f;
		float titleSz = 31.7f;
		float gx = 0.0f, gy = 0.0f, gw = 1280.0f, gh = 720.0f;
		float winW = 1280.0f, winH = 720.0f;
		float sc = 1.0f;
		bool isGc = false;
		float px(float nx) const noexcept { return gx + nx * gw; }
		float py(float ny) const noexcept { return gy + ny * gh; }

		// Select the pre-baked Gothic or Folk mip closest to `px` so bitmap glyphs never suffer
		// <0.5x un-mipmapped minification aliasing across 720p/1080p/1440p/4K.
		ImFont* pickGothic(float px) const noexcept
		{
			if (tiny && px <= tiny->FontSize * 1.05f)
				return tiny;
			if (small && px <= small->FontSize * 1.05f)
				return small;
			return med ? med : (small ? small : tiny);
		}
		ImFont* pickFolk(float px) const noexcept
		{
			if (bigSmall && px <= bigSmall->FontSize * 1.05f)
				return bigSmall;
			return big ? big : (title ? title : med);
		}
	};

	float DrawHintToken(const ViewportCtx& v, float x, float y, const char* btnLabel,
	                    ImU32 btnBg, const char* desc, ImU32 descCol, float fontSz)
	{
		const float bSz = fontSz * 0.90f;
		const bool isStart = (btnLabel && std::strcmp(btnLabel, "START") == 0);
		ImFont* badgeFont = v.pickGothic(isStart ? CalcStartCapFontSize(bSz) : bSz);
		ImFont* descFont = v.pickGothic(fontSz);
		const float bw = DrawButtonBadge(v.dl, badgeFont, v.icons, bSz, ImVec2(x, y), btnLabel, btnBg, Pal().textPrimary, v.isGc);
		float cur = x + bw + 5.0f * v.sc;
		if (desc && *desc)
		{
			const float badgeH = std::ceil(bSz * 1.32f);
			const ImVec2 dsz = descFont->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, desc);
			v.dl->AddText(descFont, fontSz, ImVec2(std::round(cur), std::round(y + (badgeH - dsz.y) * 0.5f)), descCol, desc);
			cur += dsz.x + 14.0f * v.sc;
		}
		return cur;
	}

	// ---- Shared Nintendo Smash 4 Wii U Obsidian Modal Shell ----
	void RenderModalCardShell(const ViewportCtx& v, float cx, float cy, float w, float h,
	                          const std::string& title, const std::string& subtitle,
	                          ImU32 /*accentCol*/, ImU32 /*borderCol*/,
	                          float& contentX0, float& contentY0, float& innerW)
	{
		const float x0 = std::round(cx - w * 0.5f);
		const float y0 = std::round(cy - h * 0.5f);
		const float x1 = x0 + w;
		const float y1 = y0 + h;
		const float pad = 22.0f * v.sc;
		const float radius = std::round(8.0f * v.sc);

		// Subtle full-viewport dim backdrop
		v.dl->AddRectFilled(ImVec2(v.gx, v.gy), ImVec2(v.gx + v.gw, v.gy + v.gh), IM_COL32(6, 7, 11, 142));

		const auto& pal = Pal();
		const ImU32 obsidianFill = IM_COL32(18, 20, 27, 246);
		const ImU32 headerFill = IM_COL32(12, 14, 20, 248);
		const ImU32 frameBlack = IM_COL32(7, 8, 12, 255);
		const ImU32 metallicRim = IM_COL32(204, 214, 232, 112);

		// Soft outer elevation shadow + sleek dark obsidian body + Smash 4 black ink outer frame
		AddSoftShadowRect(v.dl, ImVec2(x0, y0), ImVec2(x1, y1), radius, v.sc, 1.0f);
		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), obsidianFill, radius);

		const float titleSz = v.bigSz * 0.88f;
		const float titleY = y0 + 18.0f * v.sc;
		float headerBottom = titleY + titleSz;
		if (!subtitle.empty())
		{
			const float subSz = v.tinySz * 0.96f;
			headerBottom += 4.0f * v.sc + subSz;
		}
		const float divY = std::round(headerBottom + 13.0f * v.sc);

		// Recessed obsidian header band with Smash 4's exact +20 deg metallic corner facet
		v.dl->PushClipRect(ImVec2(x0 + 1.0f, y0 + 1.0f), ImVec2(x1 - 1.0f, divY), true);
		v.dl->AddRectFilled(ImVec2(x0 + 1.0f, y0 + 1.0f), ImVec2(x1 - 1.0f, divY), headerFill, radius, ImDrawFlags_RoundCornersTop);
		const float hdrH = std::max(1.0f, divY - y0);
		const float slashDx = std::round(hdrH * 0.36397f); // Exact +20 deg Smash 4 parallel slash
		const float facetW = std::round(w * 0.24f);
		ImVec2 facet[4] = {
			ImVec2(x1 - facetW + slashDx, y0 + 1.0f),
			ImVec2(x1 - 1.0f, y0 + 1.0f),
			ImVec2(x1 - 1.0f, divY),
			ImVec2(x1 - facetW, divY),
		};
		v.dl->AddConvexPolyFilled(facet, 4, IM_COL32(255, 255, 255, 11));
		v.dl->AddRectFilledMultiColor(
			ImVec2(x0 + 1.0f, y0 + 1.0f),
			ImVec2(x1 - 1.0f, y0 + std::min(hdrH, 24.0f * v.sc)),
			IM_COL32(255, 255, 255, 14), IM_COL32(255, 255, 255, 14),
			IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 0));
		v.dl->PopClipRect();

		// Crisp Smash 4 double-line metallic bevel divider (silver highlight over black ink)
		v.dl->AddLine(ImVec2(x0 + 2.0f, divY), ImVec2(x1 - 2.0f, divY), IM_COL32(150, 162, 184, 72), 1.0f);
		v.dl->AddLine(ImVec2(x0 + 2.0f, divY + 1.0f), ImVec2(x1 - 2.0f, divY + 1.0f), frameBlack, 1.0f);

		// Metallic silver inner rim + crisp 2px Smash 4 black ink outer outline (zero colored top strip)
		v.dl->AddRect(ImVec2(x0 + 1.5f, y0 + 1.5f), ImVec2(x1 - 1.5f, y1 - 1.5f),
			metallicRim, std::max(0.0f, radius - 1.5f), 0, 1.0f);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1),
			frameBlack, radius, 0, std::max(2.0f, 2.2f * v.sc));

		AddShadowText(v.dl, v.pickFolk(titleSz), titleSz, ImVec2(x0 + pad, titleY), IM_COL32(246, 248, 252, 255), title.c_str());

		if (!subtitle.empty())
		{
			const float subSz = v.tinySz * 0.96f;
			const float subY = titleY + titleSz + 4.0f * v.sc;
			v.dl->AddText(v.pickGothic(subSz), subSz, ImVec2(std::round(x0 + pad), std::round(subY)), pal.textSecondary, subtitle.c_str());
		}

		contentX0 = x0 + pad;
		contentY0 = divY + 14.0f * v.sc;
		innerW = w - pad * 2.0f;
	}

	// ---- 1. Room Selection & Code Entry Modals ----
	void RenderWithFriendsModal(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const std::string title = s4.codePromptTitle.empty() ? "With Friends" : s4.codePromptTitle;
		const std::string subtitle = s4.codePromptHint.empty() ? "Choose how to play with friends" : s4.codePromptHint;

		const auto& pal = Pal();
		constexpr int kOptionCount = 3;
		// Keep indices aligned with Smash4Online.h: 0=Direct 1v1, 1=Create Room, 2=Join Room
		const char* titles[kOptionCount] = { "Direct 1v1", "Create Room (2-4P)", "Join Room" };
		const char* descs[kOptionCount] = {
			"Connect to a friend using their connect code",
			"Host a 2-4 player rollback room",
			"Enter a 6-character code to join a friend's room",
		};

		const float hiDpiScale = std::max(1.0f, v.sc / 1.5f);
		const float titleSz = v.bigSz * 0.88f;
		const float subSz = v.tinySz * 0.96f;
		const float rowTitleSz = v.medSz * 0.94f;
		const float rowDescSz = v.tinySz * 0.94f;
		ImFont* const titleFont = v.pickFolk(titleSz);
		ImFont* const subFont = v.pickGothic(subSz);
		ImFont* const rowTitleFont = v.pickFolk(rowTitleSz);
		ImFont* const rowDescFont = v.pickGothic(rowDescSz);
		const float shellPad = 22.0f * v.sc;
		float reqModalW = std::clamp(v.gw * 0.36f, 380.0f, 560.0f * hiDpiScale);
		reqModalW = std::max(reqModalW, 2.0f * shellPad + titleFont->CalcTextSizeA(titleSz, FLT_MAX, 0.0f, title.c_str()).x + 16.0f * v.sc);
		if (!subtitle.empty())
			reqModalW = std::max(reqModalW, 2.0f * shellPad + subFont->CalcTextSizeA(subSz, FLT_MAX, 0.0f, subtitle.c_str()).x + 16.0f * v.sc);
		for (int i = 0; i < kOptionCount; ++i)
		{
			const float tw = rowTitleFont->CalcTextSizeA(rowTitleSz, FLT_MAX, 0.0f, titles[i]).x;
			const float dw = rowDescFont->CalcTextSizeA(rowDescSz, FLT_MAX, 0.0f, descs[i]).x;
			reqModalW = std::max(reqModalW, 2.0f * shellPad + 54.0f * v.sc + std::max(tw, dw));
		}
		const float modalW = std::min(v.gw * 0.82f, std::ceil(reqModalW));
		const float hdrH = 18.0f * v.sc + titleSz + 4.0f * v.sc + subSz + 13.0f * v.sc + 14.0f * v.sc;
		const float rowH = std::clamp(v.gh * 0.088f, 52.0f, 76.0f * hiDpiScale);
		const float rowGap = 10.0f * v.sc;
		const float rowsH = static_cast<float>(kOptionCount) * rowH + static_cast<float>(kOptionCount - 1) * rowGap;
		const float footerTopGap = 14.0f * v.sc;
		const float footerH = 42.0f * v.sc;
		const float modalH = hdrH + rowsH + footerTopGap + footerH;

		float cx0 = 0.0f, cy0 = 0.0f, innerW = 0.0f;
		RenderModalCardShell(v, v.px(0.50f), v.py(0.50f), modalW, modalH,
			title, subtitle, 0u, 0u, cx0, cy0, innerW);

		// Global Escape or click outside the modal card cleanly dismisses With Friends.
		// Guard against dismissing on the exact first frame the modal opens (e.g. a mouse
		// click on the top-left With Friends tile outside the centered modal card bounds).
		static int s_wfLastRenderedFrame = -100;
		const int curImGuiFrame = ImGui::GetFrameCount();
		const bool wfJustOpened = (s_wfLastRenderedFrame + 1 < curImGuiFrame);
		s_wfLastRenderedFrame = curImGuiFrame;

		const float cardX0 = std::round(v.px(0.50f) - modalW * 0.5f);
		const float cardY0 = std::round(v.py(0.50f) - modalH * 0.5f);
		const float cardX1 = cardX0 + modalW;
		const float cardY1 = cardY0 + modalH;

		WindowSystem::ExtendEscapeHotkeySuppression(450u);
		bool dismissModal = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		if (!dismissModal && !wfJustOpened && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			const ImVec2 mp = ImGui::GetMousePos();
			if (mp.x < cardX0 || mp.x > cardX1 || mp.y < cardY0 || mp.y > cardY1)
				dismissModal = true;
		}
		if (dismissModal)
		{
			WindowSystem::ExtendEscapeHotkeySuppression(450u);
			Smash4Online::CancelCodePrompt();
		}

		int hovered = -1;
		ImGui::SetNextWindowPos(ImVec2(cx0, cy0), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(innerW, rowsH + 2.0f), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		constexpr ImGuiWindowFlags flags =
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
		if (ImGui::Begin("##Smash4WithFriendsModal", nullptr, flags))
		{
			for (int i = 0; i < kOptionCount; ++i)
			{
				ImGui::SetCursorPos(ImVec2(0.0f, static_cast<float>(i) * (rowH + rowGap)));
				ImGui::PushID(400 + i);
				if (ImGui::InvisibleButton("wf", ImVec2(innerW, rowH)))
					Smash4Online::ChooseWithFriendsOption(i);
				if (ImGui::IsItemHovered())
					hovered = i;
				ImGui::PopID();
			}
		}
		ImGui::End();
		ImGui::PopStyleVar();

		const float rowRad = std::round(6.0f * v.sc);
		const ImU32 frameBlack = IM_COL32(8, 9, 13, 255);
		const float rowSlashDx = std::round(rowH * 0.36397f); // Exact +20 deg Smash 4 parallel slash
		for (int i = 0; i < kOptionCount; ++i)
		{
			const bool sel = (s4.withFriendsCursor == i) || (hovered == i);
			const float y = std::round(cy0 + static_cast<float>(i) * (rowH + rowGap));
			const ImVec2 rp0(cx0, y);
			const ImVec2 rp1(cx0 + innerW, y + rowH);

			// Clean monochrome Smash-arcade option tile (ZERO colored vertical left accent bars!)
			v.dl->PushClipRect(rp0, rp1, true);
			if (sel)
			{
				v.dl->AddRectFilledMultiColor(
					rp0, rp1,
					IM_COL32(66, 73, 90, 248), IM_COL32(66, 73, 90, 248),
					IM_COL32(44, 50, 64, 248), IM_COL32(44, 50, 64, 248));
				// Subtle Smash 4 +20 deg diagonal metallic highlight slice on focused tile
				const float sliceW = std::round(innerW * 0.14f);
				ImVec2 slice[4] = {
					ImVec2(rp1.x - sliceW + rowSlashDx, rp0.y),
					ImVec2(rp1.x, rp0.y),
					ImVec2(rp1.x, rp1.y),
					ImVec2(rp1.x - sliceW, rp1.y),
				};
				v.dl->AddConvexPolyFilled(slice, 4, IM_COL32(255, 255, 255, 20));
			}
			else
			{
				v.dl->AddRectFilledMultiColor(
					rp0, rp1,
					IM_COL32(31, 35, 45, 238), IM_COL32(31, 35, 45, 238),
					IM_COL32(24, 27, 35, 238), IM_COL32(24, 27, 35, 238));
			}
			// Subtle top inner specular sheen
			v.dl->AddLine(ImVec2(rp0.x + 2.0f, rp0.y + 1.0f), ImVec2(rp1.x - 2.0f, rp0.y + 1.0f),
				sel ? IM_COL32(255, 255, 255, 68) : IM_COL32(255, 255, 255, 18), 1.0f);
			v.dl->PopClipRect();

			// Crisp Smash 4 outer ink border + pure white/silver focus border on selected row
			if (sel)
			{
				v.dl->AddRect(ImVec2(rp0.x - 1.0f, rp0.y - 1.0f), ImVec2(rp1.x + 1.0f, rp1.y + 1.0f),
					frameBlack, rowRad + 1.0f, 0, std::max(2.0f, 2.2f * v.sc));
				v.dl->AddRect(rp0, rp1, IM_COL32(242, 246, 255, 250), rowRad, 0, std::max(1.8f, 2.0f * v.sc));
			}
			else
			{
				v.dl->AddRect(rp0, rp1, frameBlack, rowRad, 0, std::max(1.4f, 1.5f * v.sc));
				v.dl->AddRect(ImVec2(rp0.x + 1.0f, rp0.y + 1.0f), ImVec2(rp1.x - 1.0f, rp1.y - 1.0f),
					IM_COL32(150, 160, 180, 38), std::max(0.0f, rowRad - 1.0f), 0, 1.0f);
			}

			const float textX = cx0 + 18.0f * v.sc;
			const float textBlockH = rowTitleSz + 4.0f * v.sc + rowDescSz;
			const float textTop = y + (rowH - textBlockH) * 0.5f;
			AddShadowText(v.dl, rowTitleFont, rowTitleSz, ImVec2(textX, textTop),
				sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(226, 232, 242, 255), titles[i]);
			v.dl->AddText(rowDescFont, rowDescSz, ImVec2(std::round(textX), std::round(textTop + rowTitleSz + 4.0f * v.sc)),
				sel ? IM_COL32(224, 230, 242, 255) : pal.textSecondary, descs[i]);

			// Clean white Nintendo right-pointing selection chevron on the focused row
			if (sel)
			{
				const float chevR = std::round(5.5f * v.sc);
				const float chevX = rp1.x - 18.0f * v.sc;
				const float chevY = y + rowH * 0.5f;
				v.dl->AddTriangleFilled(
					ImVec2(chevX - chevR * 0.7f, chevY - chevR),
					ImVec2(chevX + chevR * 0.8f, chevY),
					ImVec2(chevX - chevR * 0.7f, chevY + chevR),
					IM_COL32(246, 248, 255, 240));
			}
		}

		// Recessed Smash 4 controller hints footer with crisp runtime-extracted A/B/D-Pad glyphs
		const float divFootY = std::round(cy0 + rowsH + footerTopGap);
		v.dl->AddLine(ImVec2(cx0, divFootY), ImVec2(cx0 + innerW, divFootY), IM_COL32(150, 162, 184, 48), 1.0f);
		const float fy = divFootY + 11.0f * v.sc;
		const float fSz = v.tinySz * 0.92f;
		float fx = cx0;
		fx = DrawHintToken(v, fx, fy, "D-Pad", pal.cardRowSel, "Move", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "A", pal.accentUnranked, "Confirm", pal.textSecondary, fSz);
		DrawHintToken(v, fx, fy, "B", pal.accentRed, "Back", pal.textSecondary, fSz);
	}

	void RenderKeypadModal(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool isRoomJoin = (s4.codePrompt == Smash4Online::CodePromptKind::JoinRoomCode);
		const bool isRulesetCode = (s4.codePrompt == Smash4Online::CodePromptKind::RulesetCode);
		const bool isConsonantOnly = isRulesetCode;
		const bool isDirectConnect = !isRoomJoin && !isRulesetCode;

		const auto& pal = Pal();
		const float hiDpiScale = std::max(1.0f, v.sc / 1.5f);
		const float keySize = std::clamp(v.gw * 0.040f, 38.0f, 62.0f * hiDpiScale);
		const float keyGap = 6.0f * v.sc;
		const float gridW = static_cast<float>(kKeypadCols) * keySize + static_cast<float>(kKeypadCols - 1) * keyGap;
		const float gridH = static_cast<float>(kKeypadRows) * keySize + static_cast<float>(kKeypadRows - 1) * keyGap;
		const float dispH = std::clamp(v.gh * 0.074f, 44.0f, 68.0f * hiDpiScale);
		const bool showRecent = isDirectConnect && !s4.recentCodes.empty();
		const float recentH = showRecent ? (30.0f * v.sc) : 0.0f;
		const float errH = !s4.codePromptError.empty() ? (22.0f * v.sc) : 0.0f;
		const float titleSz = v.bigSz * 0.88f;
		const float subSz = v.tinySz * 0.96f;
		const float hdrH = 18.0f * v.sc + titleSz + (s4.codePromptHint.empty() ? 0.0f : (4.0f * v.sc + subSz)) + 12.0f * v.sc + 14.0f * v.sc;
		const float footerH = 42.0f * v.sc;
		const float modalW = gridW + 44.0f * v.sc;
		const float modalH = hdrH + dispH + 8.0f * v.sc + errH + recentH + gridH + footerH + 14.0f * v.sc;

		const ImU32 accentCol = isRoomJoin ? pal.accentAmber : (isRulesetCode ? pal.accentPurple : pal.accentUnranked);
		const std::string fallbackTitle = isRoomJoin ? "Join Room"
			: (isRulesetCode ? "Ruleset Code" : "Direct Connect");
		const ImU32 borderCol = !s4.codePromptError.empty() ? FadeColor(pal.accentRed, 0.78f) : pal.cardBorder;

		float cx0 = 0.0f, cy0 = 0.0f, innerW = 0.0f;
		RenderModalCardShell(v, v.px(0.50f), v.py(0.50f), modalW, modalH,
			s4.codePromptTitle.empty() ? fallbackTitle : s4.codePromptTitle,
			s4.codePromptHint, accentCol, borderCol, cx0, cy0, innerW);
		(void)innerW;

		// Display box with typed text, blinking cursor, and inline grey ghost autocomplete
		const float dispY0 = cy0;
		const float dispY1 = dispY0 + dispH;
		const float dispRad = std::round(8.0f * v.sc);
		v.dl->AddRectFilled(ImVec2(cx0, dispY0), ImVec2(cx0 + gridW, dispY1), pal.cardInnerFill, dispRad);
		v.dl->AddRect(ImVec2(cx0, dispY0), ImVec2(cx0 + gridW, dispY1),
			!s4.codePromptError.empty() ? FadeColor(pal.accentRed, 0.80f) : FadeColor(pal.cardBorder, 0.65f),
			dispRad, 0, 1.2f);

		const float dispSz = v.titleSz * 0.86f;
		const bool empty = s4.keypadText.empty();
		const bool blink = (static_cast<int>(ImGui::GetTime() * 2.0) % 2) == 0;
		if (empty)
		{
			const char* placeholder = isRulesetCode ? "NQRBTW" : (isRoomJoin ? "AQTDX7" : "ABCD#123");
			const ImVec2 psz = v.title->CalcTextSizeA(dispSz, FLT_MAX, 0.0f, placeholder);
			v.dl->AddText(v.title, dispSz,
				ImVec2(std::round(cx0 + (gridW - psz.x) * 0.5f), std::round(dispY0 + (dispH - psz.y) * 0.5f)),
				pal.textMuted, placeholder);
		}
		else
		{
			const ImVec2 msz = v.title->CalcTextSizeA(dispSz, FLT_MAX, 0.0f, s4.keypadText.c_str());
			const ImVec2 gsz = s4.keypadGhostSuffix.empty() ? ImVec2(0.0f, 0.0f)
				: v.title->CalcTextSizeA(dispSz, FLT_MAX, 0.0f, s4.keypadGhostSuffix.c_str());
			const float totalW = msz.x + gsz.x;
			const float tx = std::round(cx0 + (gridW - totalW) * 0.5f);
			const float ty = std::round(dispY0 + (dispH - msz.y) * 0.5f);
			AddShadowText(v.dl, v.title, dispSz, ImVec2(tx, ty), pal.textPrimary, s4.keypadText.c_str());
			if (!s4.keypadGhostSuffix.empty())
				v.dl->AddText(v.title, dispSz, ImVec2(tx + msz.x, ty), pal.textMuted, s4.keypadGhostSuffix.c_str());
			if (blink)
			{
				const float curX = tx + msz.x + 1.0f;
				v.dl->AddRectFilled(
					ImVec2(curX, ty + 4.0f * v.sc),
					ImVec2(curX + std::max(2.0f, 2.5f * v.sc), ty + msz.y - 4.0f * v.sc),
					FadeColor(accentCol, 0.90f), 1.0f);
			}
		}

		float nextY = dispY1 + 8.0f * v.sc;
		if (!s4.codePromptError.empty())
		{
			const float errSz = v.smallSz * 0.90f;
			v.dl->AddText(v.pickGothic(errSz), errSz,
				ImVec2(std::round(cx0 + 2.0f * v.sc), std::round(nextY)),
				pal.accentCoral, s4.codePromptError.c_str());
			nextY += errH;
		}

		// Interactive ImGui window covering recent code chips + keypad grid + physical keyboard input
		int hoveredKey = -1;
		const float recentY0 = nextY;
		if (showRecent)
			nextY += recentH;
		const float gridY0 = nextY;

		ImGui::SetNextWindowPos(ImVec2(cx0, recentY0), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(gridW + 4.0f, (gridY0 + gridH) - recentY0 + 4.0f), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		constexpr ImGuiWindowFlags flags =
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
		if (ImGui::Begin("##Smash4KeypadModal", nullptr, flags))
		{
			// Physical keyboard support
			ImGuiIO& io = ImGui::GetIO();
			const bool ctrlMod = io.KeyCtrl || io.KeySuper;
			if (!io.KeyCtrl && !io.KeyAlt && !io.KeySuper)
			{
				for (int n = 0; n < io.InputQueueCharacters.Size; ++n)
				{
					const unsigned int ch = io.InputQueueCharacters[n];
					if (ch >= 0x20u && ch < 0x7Fu)
						Smash4Online::KeypadAppendChar(static_cast<char>(ch));
				}
			}
			if (ctrlMod && ImGui::IsKeyPressed(ImGuiKey_V, false))
			{
				Smash4Online::KeypadPasteText(ImGui::GetClipboardText());
			}
			if (ctrlMod && ImGui::IsKeyPressed(ImGuiKey_C, false))
			{
				if (!s4.keypadText.empty())
					ImGui::SetClipboardText(s4.keypadText.c_str());
			}
			if (ImGui::IsKeyPressed(ImGuiKey_Backspace))
			{
				if (ctrlMod)
					Smash4Online::KeypadClear();
				else
					Smash4Online::KeypadBackspace();
			}
			if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))
				Smash4Online::SubmitCodePrompt(s4.keypadText);
			if (ImGui::IsKeyPressed(ImGuiKey_Tab))
				Smash4Online::AcceptKeypadSuggestion();
			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
				Smash4Online::CycleKeypadSuggestion(-1);
			if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
				Smash4Online::CycleKeypadSuggestion(1);
			WindowSystem::ExtendEscapeHotkeySuppression(450u);
			if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			{
				WindowSystem::ExtendEscapeHotkeySuppression(450u);
				if (s4.onOnlineCss || isRulesetCode)
					Smash4Online::CancelCodePrompt();
				else
					Smash4Online::OpenCodePrompt(Smash4Online::CodePromptKind::WithFriendsMenu);
			}

			// Direct mode recent codes chips
			if (showRecent)
			{
				const char* rLbl = "Recent [L/R cycle, Z accept]:";
				const float rSz = v.tinySz * 0.88f;
				ImFont* const rFont = v.pickGothic(rSz);
				const float chipH = 22.0f * v.sc;
				const float rLblH = rFont->CalcTextSizeA(rSz, FLT_MAX, 0.0f, rLbl).y;
				v.dl->AddText(rFont, rSz,
					ImVec2(std::round(cx0 + 2.0f * v.sc), std::round(recentY0 + (chipH - rLblH) * 0.5f)),
					pal.textSecondary, rLbl);
				float rx = cx0 + rFont->CalcTextSizeA(rSz, FLT_MAX, 0.0f, rLbl).x + 10.0f * v.sc;
				const int maxShow = std::min<int>(5, static_cast<int>(s4.recentCodes.size()));
				for (int ri = 0; ri < maxShow; ++ri)
				{
					const ImVec2 ctxtSz = rFont->CalcTextSizeA(rSz, FLT_MAX, 0.0f, s4.recentCodes[ri].c_str());
					const float cw = ctxtSz.x + 16.0f * v.sc;
					if (rx + cw > cx0 + gridW)
						break;
					const bool rsel = (ri == s4.recentCodeIdx);
					ImGui::SetCursorPos(ImVec2(rx - cx0, 0.0f));
					ImGui::PushID(500 + ri);
					const bool clicked = ImGui::InvisibleButton("rc", ImVec2(cw, chipH));
					const bool rhov = ImGui::IsItemHovered();
					ImGui::PopID();
					if (clicked)
						Smash4Online::SetKeypadText(s4.recentCodes[ri]);
					const float rad = std::round(6.0f * v.sc);
					v.dl->AddRectFilled(ImVec2(rx, recentY0), ImVec2(rx + cw, recentY0 + chipH),
						(rsel || rhov) ? IM_COL32(42, 62, 54, 245) : IM_COL32(28, 31, 40, 232), rad);
					v.dl->AddRect(ImVec2(rx, recentY0), ImVec2(rx + cw, recentY0 + chipH),
						rsel ? FadeColor(accentCol, 0.85f) : (rhov ? IM_COL32(255, 255, 255, 70) : IM_COL32(255, 255, 255, 26)),
						rad, 0, rsel ? 1.4f : 1.0f);
					v.dl->AddText(rFont, rSz,
						ImVec2(std::round(rx + (cw - ctxtSz.x) * 0.5f), std::round(recentY0 + (chipH - ctxtSz.y) * 0.5f)),
						pal.textPrimary, s4.recentCodes[ri].c_str());
					rx += cw + 6.0f * v.sc;
				}
			}

			// 4x10 Keycap hit targets
			const float gridOffY = gridY0 - recentY0;
			for (int r = 0; r < kKeypadRows; ++r)
			{
				for (int c = 0; c < kKeypadCols; ++c)
				{
					const char raw = kKeypadGrid[r][c];
					const bool isSpecial = (raw == '<' || raw == '!' || raw == '+');
					const bool enabled = isSpecial ||
						(isRoomJoin ? Smash4Online::IsJoinRoomCodeCharAllowed(raw)
							: (!isConsonantOnly || IsConsonantCodeCharAllowed(raw)));
					const float kx = static_cast<float>(c) * (keySize + keyGap);
					const float ky = gridOffY + static_cast<float>(r) * (keySize + keyGap);
					ImGui::SetCursorPos(ImVec2(kx, ky));
					ImGui::PushID(600 + r * kKeypadCols + c);
					if (ImGui::InvisibleButton("kp", ImVec2(keySize, keySize)) && enabled)
					{
						if (raw == '<') Smash4Online::KeypadBackspace();
						else if (raw == '!') Smash4Online::KeypadClear();
						else if (raw == '+') Smash4Online::SubmitCodePrompt(s4.keypadText);
						else Smash4Online::KeypadAppendChar(raw);
					}
					if (ImGui::IsItemHovered() && enabled)
						hoveredKey = r * kKeypadCols + c;
					ImGui::PopID();
				}
			}
		}
		ImGui::End();
		ImGui::PopStyleVar();

		// Draw clean rounded 4x10 keycaps
		const float kRad = std::round(7.0f * v.sc);
		const float kSz = v.medSz * 0.92f;
		const float kSmallSz = v.tinySz * 0.92f;
		for (int r = 0; r < kKeypadRows; ++r)
		{
			for (int c = 0; c < kKeypadCols; ++c)
			{
				const char raw = kKeypadGrid[r][c];
				const bool isSpecial = (raw == '<' || raw == '!' || raw == '+');
				const bool enabled = isSpecial ||
					(isRoomJoin ? Smash4Online::IsJoinRoomCodeCharAllowed(raw)
						: (!isConsonantOnly || IsConsonantCodeCharAllowed(raw)));
				const bool sel = (r == s4.keypadCursorRow && c == s4.keypadCursorCol) ||
				                 (hoveredKey == r * kKeypadCols + c);
				const float kx = cx0 + static_cast<float>(c) * (keySize + keyGap);
				const float ky = gridY0 + static_cast<float>(r) * (keySize + keyGap);

				ImU32 fill = pal.cardRowIdle;
				ImU32 brd = FadeColor(pal.cardBorder, 0.45f);
				ImU32 txtC = pal.textPrimary;
				if (!enabled)
				{
					fill = FadeColor(pal.cardInnerFill, 0.55f);
					brd = IM_COL32(255, 255, 255, 10);
					txtC = FadeColor(pal.textMuted, 0.55f);
				}
				else if (raw == '+')
				{
					fill = sel ? FadeColor(pal.accentUnranked, 0.95f) : FadeColor(pal.accentUnranked, 0.65f);
					brd = sel ? pal.textPrimary : FadeColor(pal.accentUnranked, 0.75f);
				}
				else if (raw == '<' || raw == '!')
				{
					fill = sel ? FadeColor(pal.accentRed, 0.85f) : FadeColor(pal.accentRed, 0.52f);
					brd = sel ? pal.accentCoral : FadeColor(pal.accentRed, 0.55f);
				}
				else if (sel)
				{
					fill = pal.cardRowSel;
					brd = FadeColor(accentCol, 0.92f);
				}

				v.dl->AddRectFilled(ImVec2(kx, ky), ImVec2(kx + keySize, ky + keySize), fill, kRad);
				v.dl->AddRect(ImVec2(kx, ky), ImVec2(kx + keySize, ky + keySize), brd, kRad, 0, (sel && enabled) ? 1.8f : 1.0f);

				char one[2] = { raw, '\0' };
				const char* lbl = (raw == '<') ? "DEL" : (raw == '!' ? "CLR" : (raw == '+' ? "OK" : one));
				const float useSz = isSpecial ? kSmallSz : kSz;
				ImFont* kf = v.pickGothic(useSz);
				const ImVec2 lsz = kf->CalcTextSizeA(useSz, FLT_MAX, 0.0f, lbl);
				v.dl->AddText(kf, useSz,
					ImVec2(std::round(kx + (keySize - lsz.x) * 0.5f), std::round(ky + (keySize - lsz.y) * 0.5f)),
					txtC, lbl);
			}
		}

		// Footer hint strip
		const float fy = gridY0 + gridH + 12.0f * v.sc;
		const float fSz = v.tinySz * 0.88f;
		float fx = cx0;
		fx = DrawHintToken(v, fx, fy, "D-Pad", pal.cardRowSel, "Move", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "A", pal.accentUnranked, "Type", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "B", pal.accentRed, "Del/Back", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "X", pal.cardRowSel, "Clear", pal.textSecondary, fSz);
		if (isDirectConnect && !s4.keypadGhostSuffix.empty())
			fx = DrawHintToken(v, fx, fy, "Z", pal.accentPurple, "Accept", pal.textSecondary, fSz);
		DrawHintToken(v, fx, fy, "START", pal.accentUnranked,
			isRoomJoin ? "Join" : (isRulesetCode ? "Apply" : "Search"), pal.textPrimary, fSz);
	}

	// Minimal fallback ping confirmation card (only when native PopupManager is not handling it)
	void RenderRankedPingPopup(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const auto& pal = Pal();
		char titleBuf[64]{};
		std::snprintf(titleBuf, sizeof(titleBuf), "High Ping: %u ms", static_cast<unsigned>(s4.pingCheckRttMs));

		const float modalW = std::clamp(v.gw * 0.34f, 340.0f, 490.0f);
		const float titleSz = v.bigSz * 0.88f;
		const float subSz = v.tinySz * 0.96f;
		const float hdrH = 18.0f * v.sc + titleSz + 4.0f * v.sc + subSz + 12.0f * v.sc + 14.0f * v.sc;
		const float askSz = v.medSz * 0.96f;
		const float btnH = 40.0f * v.sc;
		const float modalH = hdrH + askSz + 18.0f * v.sc + btnH + 22.0f * v.sc;

		float cx0 = 0.0f, cy0 = 0.0f, innerW = 0.0f;
		RenderModalCardShell(v, v.px(0.50f), v.py(0.50f), modalW, modalH,
			titleBuf, "Connection exceeds preferred ranked threshold",
			pal.accentRanked, FadeColor(pal.accentRanked, 0.60f), cx0, cy0, innerW);

		char askBuf[64]{};
		std::snprintf(askBuf, sizeof(askBuf), "Play anyway? (%ds)", std::max(0, s4.pingCheckSecondsLeft));
		ImFont* const askFont = v.pickGothic(askSz);
		const ImVec2 asz = askFont->CalcTextSizeA(askSz, FLT_MAX, 0.0f, askBuf);
		v.dl->AddText(askFont, askSz,
			ImVec2(std::round(cx0 + (innerW - asz.x) * 0.5f), std::round(cy0)),
			pal.accentGold, askBuf);

		const float rowY = cy0 + askSz + 18.0f * v.sc;
		const float rad = std::round(8.0f * v.sc);
		if (s4.pingCheckWaitingPeer)
		{
			const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime() * 6.0));
			const float gap = 10.0f * v.sc;
			const float cancelW = std::clamp(innerW * 0.28f, 96.0f * v.sc, 132.0f * v.sc);
			const float statusW = innerW - cancelW - gap;
			v.dl->AddRectFilled(ImVec2(cx0, rowY), ImVec2(cx0 + statusW, rowY + btnH), pal.cardRowIdle, rad);
			v.dl->AddRect(ImVec2(cx0, rowY), ImVec2(cx0 + statusW, rowY + btnH), FadeColor(pal.accentAmber, 0.65f * pulse), rad, 0, 1.2f);
			const char* wTxt = "Waiting for opponent...";
			const float wSz = v.smallSz * 0.90f;
			ImFont* const wFont = v.pickGothic(wSz);
			const ImVec2 wsz = wFont->CalcTextSizeA(wSz, FLT_MAX, 0.0f, wTxt);
			v.dl->AddCircleFilled(ImVec2(cx0 + (statusW - wsz.x) * 0.5f - 10.0f * v.sc, rowY + btnH * 0.5f),
				3.5f * v.sc, FadeColor(pal.accentAmber, pulse));
			v.dl->AddText(wFont, wSz,
				ImVec2(std::round(cx0 + (statusW - wsz.x) * 0.5f + 4.0f * v.sc), std::round(rowY + (btnH - wsz.y) * 0.5f)),
				pal.textPrimary, wTxt);

			const float bx = cx0 + statusW + gap;
			bool cancelHover = false;
			ImGui::SetNextWindowPos(ImVec2(bx, rowY), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(cancelW, btnH + 2.0f), ImGuiCond_Always);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
			constexpr ImGuiWindowFlags wFlags =
				ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
				ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
			if (ImGui::Begin("##Smash4PingWaitCancel", nullptr, wFlags))
			{
				if (ImGui::InvisibleButton("pg_wait_cancel", ImVec2(cancelW, btnH)))
					Smash4Online::RespondRankedPingCheck(false);
				cancelHover = ImGui::IsItemHovered();
			}
			ImGui::End();
			ImGui::PopStyleVar();
			const ImU32 fill = FadeColor(pal.accentRed, cancelHover ? 0.92f : 0.66f);
			const ImU32 brd = cancelHover ? pal.textPrimary : FadeColor(pal.accentRed, 0.65f);
			v.dl->AddRectFilled(ImVec2(bx, rowY), ImVec2(bx + cancelW, rowY + btnH), fill, rad);
			v.dl->AddRect(ImVec2(bx, rowY), ImVec2(bx + cancelW, rowY + btnH), brd, rad, 0, cancelHover ? 1.8f : 1.0f);
			const float bSz = v.smallSz * 0.94f;
			ImFont* const btnFont = v.pickFolk(bSz);
			const ImVec2 lsz = btnFont->CalcTextSizeA(bSz, FLT_MAX, 0.0f, "CANCEL");
			AddShadowText(v.dl, btnFont, bSz,
				ImVec2(bx + (cancelW - lsz.x) * 0.5f, rowY + (btnH - lsz.y) * 0.5f),
				pal.textPrimary, "CANCEL");
			return;
		}

		const float gap = 14.0f * v.sc;
		const float bw = (innerW - gap) * 0.5f;
		int hovered = -1;
		ImGui::SetNextWindowPos(ImVec2(cx0, rowY), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(innerW, btnH + 2.0f), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		constexpr ImGuiWindowFlags flags =
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
		if (ImGui::Begin("##Smash4PingPopup", nullptr, flags))
		{
			for (int i = 0; i < 2; ++i)
			{
				ImGui::SetCursorPos(ImVec2(static_cast<float>(i) * (bw + gap), 0.0f));
				ImGui::PushID(960 + i);
				if (ImGui::InvisibleButton("pg", ImVec2(bw, btnH)))
					Smash4Online::RespondRankedPingCheck(i == 0);
				if (ImGui::IsItemHovered())
					hovered = i;
				ImGui::PopID();
			}
		}
		ImGui::End();
		ImGui::PopStyleVar();

		const char* labels[2] = { "PLAY", "CANCEL" };
		for (int i = 0; i < 2; ++i)
		{
			const bool sel = (s4.pingPopupCursor == i) || (hovered == i);
			const float bx = cx0 + static_cast<float>(i) * (bw + gap);
			const ImU32 baseCol = (i == 0) ? pal.accentUnranked : pal.accentRed;
			const ImU32 fill = FadeColor(baseCol, sel ? 0.92f : 0.62f);
			const ImU32 brd = sel ? pal.textPrimary : FadeColor(baseCol, 0.60f);
			v.dl->AddRectFilled(ImVec2(bx, rowY), ImVec2(bx + bw, rowY + btnH), fill, rad);
			v.dl->AddRect(ImVec2(bx, rowY), ImVec2(bx + bw, rowY + btnH), brd, rad, 0, sel ? 1.8f : 1.0f);
			const float bSz = v.medSz * 0.92f;
			ImFont* const btnFont = v.pickFolk(bSz);
			const ImVec2 lsz = btnFont->CalcTextSizeA(bSz, FLT_MAX, 0.0f, labels[i]);
			AddShadowText(v.dl, btnFont, bSz,
				ImVec2(bx + (bw - lsz.x) * 0.5f, rowY + (btnH - lsz.y) * 0.5f),
				pal.textPrimary, labels[i]);
		}
	}

	// ---- 2. Social / Chat Overlay ----
	// Full 1:1 BrawlOnline interactive Chat (T) ImGui window + QuickChat 4-way D-pad compass.
	void RenderInteractiveChat(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4,
	                           float dpiScale, float topLeftPingRightPx)
	{
		static bool s_wasKeypadTyping = false;
		if (s4.codePrompt != Smash4Online::CodePromptKind::None)
		{
			const bool isKeypadPrompt =
				s4.codePrompt == Smash4Online::CodePromptKind::DirectConnectCode ||
				s4.codePrompt == Smash4Online::CodePromptKind::JoinRoomCode ||
				s4.codePrompt == Smash4Online::CodePromptKind::RulesetCode;
			s_wasKeypadTyping = isKeypadPrompt;
			WindowSystem::GetWindowInfo().chat_typing.store(isKeypadPrompt, std::memory_order_release);
			WindowSystem::ExtendEscapeHotkeySuppression(450u);
			return;
		}
		if (s_wasKeypadTyping)
		{
			s_wasKeypadTyping = false;
			if (!ForGloryOnline::OnlineChatUi::IsTyping())
				WindowSystem::GetWindowInfo().chat_typing.store(false, std::memory_order_release);
			WindowSystem::ExtendEscapeHotkeySuppression(450u);
		}

		// Skip entirely when chat and QuickChat are inactive and window is already hidden.
		if (!s4.chatActive && !s4.quickChatOpen &&
		    !ForGloryOnline::OnlineChatUi::IsShown() &&
		    !ForGloryOnline::OnlineChatUi::IsTyping())
		{
			return;
		}

		static ForGloryOnline::OnlineChatUi::FrameInput s_fi{};
		static bool s_callbacksInit = false;
		static bool s_linesValid = false;
		static uint64_t s_cachedSerial = UINT64_MAX;
		static bool s_cachedRankedBlind = false;
		static size_t s_cachedLinesCount = 0u;
		static uint64_t s_cachedLastLineId = 0u;
		static bool s_membersValid = false;
		static size_t s_cachedMembersCount = 0u;
		static uint64_t s_cachedMembersHash = 0u;

		if (!s_callbacksInit)
		{
			s_fi.sendFn = [](const std::string& text) { return Smash4Online::SendChatText(text); };
			s_fi.setHiddenFn = [](const std::string& uid, bool hidden) {
				Smash4Online::SetChatUserHidden(uid, hidden);
			};
			s_fi.isHiddenFn = [](const std::string& uid) {
				return Smash4Online::IsChatUserHidden(uid);
			};
			s_fi.reportFn = [](const std::string& uid) {
				return Smash4Online::ReportChatUser(uid);
			};
			s_fi.requestSpectatorsListFn = [](bool nextPage) {
				Smash4Spectate::QueueSpectatorsListRequest(nextPage);
			};
			s_fi.blockKeyboardFn = [](bool typing) {
				WindowSystem::GetWindowInfo().chat_typing.store(typing, std::memory_order_release);
				WindowSystem::ExtendEscapeHotkeySuppression(450u);
			};
			s_callbacksInit = true;
		}

		s_fi.active = s4.chatActive;
		s_fi.inMatch = (s4.state == Smash4Online::State::InMatchRollback);
		s_fi.matchEnding = s4.matchEnding;
		s_fi.onCss = s4.onOnlineCss || s4.cssSceneVisible;
#if defined(ENABLE_4GLORY_PLUGIN)
		const bool rankedSssActive = ForGloryOnline::Extensions::IsRankedSssActive();
		const bool rankedSssSceneReady = ForGloryOnline::Extensions::IsRankedSssSceneReadyForOverlay();
#else
		const bool rankedSssActive = false;
		const bool rankedSssSceneReady = false;
#endif
		s_fi.onStageSelect = Smash4Online::ResolveChatAnchorOnStageSelect(
			rankedSssActive, rankedSssSceneReady, s4.sssSceneLive, s4.cssSceneVisible, s4.state);
		s_fi.isRoom = s4.chatIsRoom;
		s_fi.isSpectate = s4.chatIsSpectate;
		s_fi.spectateViewerCount = s4.spectateViewerCount;
		s_fi.spectateChatOver = s4.spectateChatOver;
		s_fi.spectatorsListMore = s4.spectateViewersMore;
		s_fi.spectatorsList.clear();
		s_fi.spectatorsList.reserve(s4.spectateViewersList.size());
		for (const auto& sp : s4.spectateViewersList)
		{
			ForGloryOnline::OnlineChatUi::MemberInfo mi{};
			mi.uid = sp.uid;
			mi.name = sp.name;
			mi.code = sp.code;
			mi.isMe = sp.isMe;
			mi.hasKey = sp.hasKey;
			mi.hidden = sp.hidden;
			mi.color = sp.color;
			s_fi.spectatorsList.push_back(std::move(mi));
		}
		s_fi.groupNumber = s4.chatGroupNumber;
		s_fi.serial = s4.chatSerial;
		s_fi.lastMessageMs = s4.chatLastMessageMs;
		if (s_fi.code != s4.chatCode)
			s_fi.code = s4.chatCode;

		// Rebuild cached members ONLY when membership or display fields actually change.
		uint64_t membersHash = 14695981039346656037ULL;
		const auto mixU64 = [&](uint64_t val) noexcept {
			membersHash ^= val;
			membersHash *= 1099511628211ULL;
		};
		const auto mixStr = [&](const std::string& str) noexcept {
			for (unsigned char c : str)
				mixU64(static_cast<uint64_t>(c));
			mixU64(0xFFu);
		};
		for (const auto& m : s4.chatMembers)
		{
			mixStr(m.uid);
			mixStr(m.name);
			mixStr(m.code);
			mixU64((m.isMe ? 1u : 0u) | (m.hasKey ? 2u : 0u) | (m.hidden ? 4u : 0u) |
			       (static_cast<uint64_t>(static_cast<uint32_t>(m.color)) << 8));
		}
		if (!s_membersValid || s_cachedMembersCount != s4.chatMembers.size() || s_cachedMembersHash != membersHash)
		{
			s_fi.members.clear();
			s_fi.members.reserve(s4.chatMembers.size());
			for (const auto& m : s4.chatMembers)
			{
				ForGloryOnline::OnlineChatUi::MemberInfo dst{};
				dst.uid = m.uid;
				dst.name = m.name;
				dst.code = m.code;
				dst.isMe = m.isMe;
				dst.hasKey = m.hasKey;
				dst.hidden = m.hidden;
				dst.color = m.color;
				s_fi.members.push_back(std::move(dst));
			}
			s_cachedMembersCount = s4.chatMembers.size();
			s_cachedMembersHash = membersHash;
			s_membersValid = true;
		}

		// Rebuild cached lines ONLY when chatSerial (or blind/count/tail id) changes.
		const uint64_t lastLineId = s4.recentChatLines.empty() ? 0u : s4.recentChatLines.back().id;
		if (!s_linesValid || s_cachedSerial != s4.chatSerial || s_cachedRankedBlind != s4.rankedBlindActive ||
		    s_cachedLinesCount != s4.recentChatLines.size() || s_cachedLastLineId != lastLineId)
		{
			s_fi.lines.clear();
			s_fi.lines.reserve(s4.recentChatLines.size());
			for (const auto& ln : s4.recentChatLines)
			{
				ForGloryOnline::OnlineChatUi::LineInfo dst{};
				dst.id = ln.id;
				dst.kind = ln.kind;
				dst.uid = ln.uid;
				dst.name = ln.sender;
				dst.text = ln.text;
				dst.color = ln.color;
				s_fi.lines.push_back(std::move(dst));
			}
			s_cachedSerial = s4.chatSerial;
			s_cachedRankedBlind = s4.rankedBlindActive;
			s_cachedLinesCount = s4.recentChatLines.size();
			s_cachedLastLineId = lastLineId;
			s_linesValid = true;
		}

		s_fi.quickChat.open = s4.quickChatOpen;
		s_fi.quickChat.group = s4.quickChatGroup;
		s_fi.quickChat.sinceMs = s4.quickChatSinceMs;
		s_fi.quickChat.lastPressMs = s4.quickChatLastPressMs;
		s_fi.quickChat.nowMs = s4.quickChatNowMs;
		s_fi.quickChat.openMs = s4.quickChatOpenMs;
		s_fi.quickChat.portSlot = s4.quickChatPortSlot;
		if (s4.quickChatOpen)
		{
			for (size_t i = 0; i < s_fi.quickChat.groupPhrases.size(); ++i)
			{
				if (s_fi.quickChat.groupPhrases[i] != s4.quickChatGroupPhrases[i])
					s_fi.quickChat.groupPhrases[i] = s4.quickChatGroupPhrases[i];
			}
		}
		if (s_fi.quickChat.errorNotice != s4.quickChatErrorNotice)
			s_fi.quickChat.errorNotice = s4.quickChatErrorNotice;

		s_fi.safeX = v.gx;
		s_fi.safeY = v.gy;
		s_fi.safeW = v.gw;
		s_fi.safeH = v.gh;
		// Locked top-left vertical stack: minimal Ping ("o XX ms") sits at top-left in-match,
		// and Chat (T) sits cleanly underneath it. On Online CSS, clear the top-left circular
		// "B Go Back (Hold)" icon so collapsed "> Chat (T)" never overlaps it.
		const bool showInMatchPing = (topLeftPingRightPx > 0.0f);
		s_fi.topLeftBoxRightPx = 0.0f;
		s_fi.topOffsetPx = showInMatchPing
			? ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(v.gh, dpiScale)
			: ((s4.onOnlineCss || s4.cssSceneVisible || (rankedSssActive && !rankedSssSceneReady))
				? Smash4Online::ComputeCssChatTopOffsetPx(v.gh, s4.is4xmCompactCss) : 0.0f);
		// Pass true OS DPI scale (fontSize / 15.0f), NOT viewport height / 720, so Chat (T)
		// matches BrawlOnline's crisp 12-18px font proportions across 720p/1080p/1440p/4K!
		s_fi.scale = dpiScale;
		s_fi.fallbackFont = v.pickGothic(ForGloryOnline::OnlineChatUi::ComputeChatFontPx(v.gh, dpiScale, 100));

		const bool wasTypingBeforeDisplay = ForGloryOnline::OnlineChatUi::IsTyping();
		const bool wasShownBeforeDisplay = ForGloryOnline::OnlineChatUi::IsShown();
		ForGloryOnline::OnlineChatUi::Display(s_fi);
		if (wasTypingBeforeDisplay ||
		    ForGloryOnline::OnlineChatUi::IsTyping() ||
		    (wasShownBeforeDisplay && ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
		{
			WindowSystem::ExtendEscapeHotkeySuppression(450u);
		}
	}

	// ---- 3. Network / Ping Telemetry Overlays ----
	void RenderPracticeQueuePill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.inPracticeQueue)
			return;

		const auto& pal = Pal();
		const std::string modeLbl = s4.modeLabel.empty() ? "ONLINE" : s4.modeLabel;
		const std::string statusLbl = s4.statusLine.empty() ? "Searching for opponent" : s4.statusLine;
		const bool isUnranked = modeLbl.find("UNRANKED") != std::string::npos || modeLbl.find("Unranked") != std::string::npos;
		const bool isRanked = !isUnranked && (modeLbl.find("RANKED") != std::string::npos || modeLbl.find("Ranked") != std::string::npos);
		const ImU32 modeAccent = isRanked ? pal.accentRanked : (isUnranked ? pal.accentUnranked : pal.accentGold);
		// Pure Wii U red has lower perceived luminance on dark charcoal than emerald; lift text slightly while keeping the pill border pure For Glory red.
		const ImU32 modeTextCol = isRanked ? MixColor(pal.accentRanked, IM_COL32(255, 196, 196, 255), 0.34f) : modeAccent;
		// Default button hint uses GameCube START label/cap across controller types.
		// Keep label, width, height, and baselines rock-steady between rest and active hold
		// (zero horizontal or vertical layout jump when pressing START).
		const char* cancelBtn = "START";
		const float holdProg = std::clamp(s4.practiceCancelHoldProgress, 0.0f, 1.0f);
		const bool showingHoldBar = (holdProg > 0.02f);
		const char* cancelVerb = "Hold ";
		const float sz = v.smallSz * 0.90f;
		const float modeSz = v.smallSz * 0.92f;
		const float bSz = sz * 0.94f;
		ImFont* const modeFont = v.pickFolk(modeSz);
		ImFont* const statusFont = v.pickGothic(sz);
		ImFont* const cancelFont = v.pickGothic(sz);
		ImFont* const startCapFont = v.pickGothic(CalcStartCapFontSize(bSz));
		const float divGap = std::round(13.0f * v.sc);
		const float divThick = std::max(2.0f, std::round(1.5f * v.sc));
		const float sepW = divGap * 2.0f + divThick;
		// Optical right-bearing compensation on bold Folk uppercase digits ("1V1") so Divider 1 sits visually centered.
		const float wMode = std::max(1.0f, std::round(modeFont->CalcTextSizeA(modeSz, FLT_MAX, 0.0f, modeLbl.c_str()).x - 3.0f * v.sc));
		const float wStatus = std::round(statusFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, statusLbl.c_str()).x);
		const float wHold = std::round(cancelFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, cancelVerb).x);
		const float badgeGap = std::round(2.5f * v.sc);
		const float wBtn = CalcButtonBadgeWidth(startCapFont, v.icons, bSz, cancelBtn, v.isGc);
		const float wTail = std::round(cancelFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, " to cancel").x);
		const float padX = std::round(18.0f * v.sc);
		const float pillW = std::round(wMode + sepW + wStatus + sepW + wHold + badgeGap + wBtn + badgeGap + wTail + padX * 2.0f);
		const float badgeH = std::ceil(bSz * 1.32f);
		const float pillH = std::round(badgeH + 22.0f * v.sc);
		const float px0 = std::round(v.px(0.50f) - pillW * 0.5f);
		const float py0 = std::round(v.py(0.032f));

		const ImU32 pillBg = IM_COL32(12, 15, 22, 238);
		// Keep outer perimeter calm neutral silver during active hold so it never clashes with the
		// red progress bar (no double red stripe) or the mode label.
		const ImU32 pillRim = showingHoldBar
			? IM_COL32(196, 204, 218, 175)
			: FadeColor(modeAccent, 0.78f);
		AddTranslucentCard(v.dl, ImVec2(px0, py0), ImVec2(px0 + pillW, py0 + pillH), pillH * 0.5f, v.sc,
			pillBg, pillRim, 1.3f, 0.72f);

		const float rowCenterY = py0 + (pillH - 4.0f * v.sc) * 0.5f;
		float tx = px0 + padX;
		const float ty = std::round(rowCenterY - sz * 0.5f);
		const float mty = std::round(rowCenterY - modeSz * 0.5f);
		const float divH = std::round(sz * 0.96f);
		const float divY0 = std::round(rowCenterY - divH * 0.5f);
		const ImU32 sepCol = IM_COL32(168, 176, 192, 210);

		AddShadowText(v.dl, modeFont, modeSz, ImVec2(tx, mty), modeTextCol, modeLbl.c_str(), nullptr, 220);
		tx += wMode;
		const float div1X = std::round(tx + divGap);
		v.dl->AddRectFilled(ImVec2(div1X, divY0), ImVec2(div1X + divThick, divY0 + divH), sepCol);
		tx += sepW;
		AddShadowText(v.dl, statusFont, sz, ImVec2(tx, ty), pal.textPrimary, statusLbl.c_str());
		tx += wStatus;
		const float div2X = std::round(tx + divGap);
		v.dl->AddRectFilled(ImVec2(div2X, divY0), ImVec2(div2X + divThick, divY0 + divH), sepCol);
		tx += sepW;
		const ImU32 cancelTxtCol = showingHoldBar ? IM_COL32(242, 245, 250, 255) : IM_COL32(226, 232, 242, 255);
		AddShadowText(v.dl, cancelFont, sz, ImVec2(tx, ty), cancelTxtCol, cancelVerb, nullptr, 220);
		tx += wHold + badgeGap;
		const ImU32 startBg = showingHoldBar ? pal.accentRed : 0u;
		tx += DrawButtonBadge(v.dl, startCapFont, v.icons, bSz, ImVec2(std::round(tx), std::round(rowCenterY - badgeH * 0.5f)), cancelBtn, startBg, pal.textPrimary, v.isGc);
		tx += badgeGap;
		AddShadowText(v.dl, cancelFont, sz, ImVec2(tx, ty), cancelTxtCol, " to cancel", nullptr, 220);
		if (showingHoldBar)
		{
			// True semicircular rounded-capsule recessed progress meter with balanced bottom clearance
			auto addCapsule = [&](float x0, float y0, float x1, float y1, ImU32 col)
			{
				const float r = std::max(1.0f, (y1 - y0) * 0.5f);
				const float cy = (y0 + y1) * 0.5f;
				const float lx = x0 + r;
				const float rx = std::max(lx, x1 - r);
				v.dl->AddCircleFilled(ImVec2(lx, cy), r, col, 16);
				if (rx > lx)
				{
					v.dl->AddRectFilled(ImVec2(lx, y0), ImVec2(rx, y1), col);
					v.dl->AddCircleFilled(ImVec2(rx, cy), r, col, 16);
				}
			};
			const float progPad = std::round(pillH * 0.68f);
			const float progW = std::max(20.0f, pillW - progPad * 2.0f);
			const float barH = std::max(4.0f, std::round(4.0f * v.sc));
			const float barY0 = std::round(py0 + pillH - barH - 5.5f * v.sc);
			const float fillW = std::max(barH, std::round(progW * holdProg));
			// Recessed top inner-shadow groove + smooth capsule unfilled track
			addCapsule(px0 + progPad, barY0 - 0.8f, px0 + progPad + progW, barY0 + barH + 0.6f, IM_COL32(6, 8, 12, 220));
			addCapsule(px0 + progPad, barY0 + 0.5f, px0 + progPad + progW, barY0 + barH, IM_COL32(44, 50, 62, 255));
			// Two-tone rounded capsule fill (deep crimson base + subtle upper highlight sheen, >= 3.8:1 vs track)
			addCapsule(px0 + progPad, barY0, px0 + progPad + fillW, barY0 + barH, IM_COL32(204, 48, 56, 255));
			addCapsule(px0 + progPad + 0.5f, barY0, px0 + progPad + fillW - 0.5f, barY0 + std::max(2.0f, barH * 0.58f), IM_COL32(244, 88, 94, 255));
		}
	}

	// BrawlOnline-parity TOP-LEFT minimal Ping HUD (default: green/yellow/red dot + "XX ms" only,
	// flush on the same compact top-left line to the left of collapsed "> Chat (T)").
	// Returns the rendered right edge (px) when visible so collapsed Chat (T) docks cleanly beside it.
	float RenderInMatchNetPill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4, float dpiScale)
	{
		if (s4.state != Smash4Online::State::InMatchRollback || !s4.inMatchNet)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			ForGloryOnline::Extensions::ResetRecentRollbackDepth60f();
#endif
			return 0.0f;
		}

#if defined(ENABLE_4GLORY_PLUGIN)
		const int recentRb = ForGloryOnline::Extensions::ObserveLiveRollbackDepth60f();
#else
		const int recentRb = s4.rollbackDepth;
#endif

		const auto& pal = Pal();
		const std::string pingText = Smash4Online::FormatInMatchPingText(s4.opponentPingMs);
		const auto dotKind = Smash4Online::ResolveInMatchPingDotColor(s4.opponentPingMs);
		ImU32 dotCol = pal.textSecondary;
		ImU32 textCol = pal.textSecondary;
		switch (dotKind)
		{
		case Smash4Online::PingDotColor::Green:
			dotCol = IM_COL32(72, 232, 132, 255);
			textCol = IM_COL32(236, 248, 240, 255);
			break;
		case Smash4Online::PingDotColor::Yellow:
			dotCol = IM_COL32(250, 210, 68, 255);
			textCol = IM_COL32(255, 246, 214, 255);
			break;
		case Smash4Online::PingDotColor::Red:
			dotCol = IM_COL32(255, 92, 92, 255);
			textCol = IM_COL32(255, 210, 210, 255);
			break;
		case Smash4Online::PingDotColor::Unknown:
		default:
			dotCol = IM_COL32(168, 174, 188, 255);
			textCol = pal.textSecondary;
			break;
		}

		std::string advTail;
		if (s4.showAdvancedNetStats)
		{
			char advBuf[128]{};
			const int maxRb = std::max(recentRb, s4.rollbackDepth);
			const int jitRounded = static_cast<int>(std::lround(std::max(0.0f, s4.liveJitterMs)));
			const char* rt = s4.liveNetRoute.empty() ? "udp" : s4.liveNetRoute.c_str();
			std::snprintf(advBuf, sizeof(advBuf), "  |  RB %df (max %df)  |  Jit %dms  |  Dly %df  |  %s",
				recentRb, maxRb, jitRounded, s4.inputDelay, rt);
			advTail = advBuf;
		}

		const float sc = std::clamp(dpiScale, 0.75f, 3.0f);
		const float sz = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(v.gh, sc, 100);
		const float advSz = sz * 0.92f;
		ImFont* const pingFont = v.pickGothic(sz);
		ImFont* const advFont = v.pickGothic(advSz);
		const float dotRad = std::max(4.0f, std::round(sz * 0.27f));
		const float dotArea = dotRad * 2.0f + 7.0f * sc;
		const float wPing = pingFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, pingText.c_str()).x;
		const float wAdv = advTail.empty() ? 0.0f : advFont->CalcTextSizeA(advSz, FLT_MAX, 0.0f, advTail.c_str()).x;
		const float padX = std::round(8.0f * sc);
		const float pillW = dotArea + wPing + wAdv + padX * 2.0f;
		const float pillH = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(v.gh, sc);

		// Anchor strictly at TOP-LEFT, directly ABOVE collapsed Chat (T) on the left edge (Chat (T) reserves
		// ComputeTopLeftChatOffsetBelowPing(v.gh, sc) vertical clearance below this strip).
		const float padEdge = std::round(8.0f * sc);
		const float x0 = std::round(v.gx + padEdge);
		const float y0 = std::round(v.gy + padEdge);

		// Whisper-quiet BrawlOnline dark translucent strip (matching Chat (T) title bar alpha, zero accent bars).
		const float rad = std::round(4.0f * sc);
		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pillW, y0 + pillH), IM_COL32(18, 20, 26, 204), rad);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + pillW, y0 + pillH), IM_COL32(255, 255, 255, 34), rad, 0, 1.0f);

		float tx = x0 + padX;
		const float ty = y0 + (pillH - sz) * 0.5f;
		const ImVec2 dotCenter(tx + dotRad, y0 + pillH * 0.5f);
		v.dl->AddCircleFilled(dotCenter, dotRad + 1.0f, IM_COL32(8, 10, 14, 210), 16);
		v.dl->AddCircleFilled(dotCenter, dotRad, dotCol, 16);
		tx += dotArea;
		AddShadowText(v.dl, pingFont, sz, ImVec2(tx, ty), textCol, pingText.c_str());
		if (!advTail.empty())
		{
			tx += wPing;
			AddShadowText(v.dl, advFont, advSz, ImVec2(tx, y0 + (pillH - advSz) * 0.5f),
				pal.textSecondary, advTail.c_str());
		}
		return x0 + pillW;
	}

	// Native-styled frameless "Tap Z: Color | Hold Z: Disconnect" prompt placed directly above the
	// bottom-right native P2 chara_base opponent card when paired in Unranked / Direct 1v1 rematch
	// (zero colored accent bar; reveals smooth crimson hold progress bar once held past short-tap).
	void RenderPairedHoldZPrompt(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || s4.inRoomMode || !s4.pairedRematchActive ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None)
		{
			return;
		}

		const auto& pal = Pal();
		const float rawProg = std::clamp(s4.holdZDisconnectProgress, 0.0f, 1.0f);
		const bool requireShortTapDeadzone = s4.hasPortColorPatch || s4.cssLocked || s4.pairedLocalReady;
		const float holdBarFill = Smash4Online::ComputeCssHoldZBarFill(rawProg, requireShortTapDeadzone);
		const bool showingHoldBar = (holdBarFill > 0.005f);
		const float sz = std::clamp(v.smallSz * 0.88f, 11.5f, 36.0f);
		ImFont* const txtFont = v.pickGothic(sz);

		const bool showTapColor = s4.hasPortColorPatch;
		const char* tapLabel = Smash4Online::CssTapZColorHintText(s4.localPadIsGc);
		const char* holdLabel = showingHoldBar
			? (s4.localPadIsGc ? "Hold Z: Disconnecting..." : "Hold ZR: Disconnecting...")
			: Smash4Online::CssHoldZHintText(s4.localPadIsGc);
		const char* sepLabel = "  |  ";

		const float wTap = showTapColor ? txtFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, tapLabel).x : 0.0f;
		const float wSep = showTapColor ? txtFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, sepLabel).x : 0.0f;
		const float wHold = txtFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, holdLabel).x;
		const float padX = std::round(11.0f * v.sc);
		const float padY = std::round(5.0f * v.sc);
		const float barW = std::round(wTap + wSep + wHold + padX * 2.0f);
		const float baseH = std::round(sz + padY * 2.0f);
		const float barH = std::round(baseH + (showingHoldBar ? 4.0f * v.sc : 0.0f));

		// Centered cleanly in the open bottom-center gap between the P1 card (x<=0.265) and the
		// bottom-right P2 chara_base card (x>=0.735), matching RenderCssHoldZDisconnectHint so the
		// pill never straddles the P2 card border, overlaps portraits, or collides with START +.
		// Anchor y0 to baseH so the label stays rock-steady vertically while the crimson bar fills below.
		const float cx = std::round(v.px(0.50f));
		const float x0 = std::round(std::clamp(cx - barW * 0.5f, v.gx + 12.0f * v.sc, v.gx + v.gw - barW - 12.0f * v.sc));
		const float y0 = std::round(v.py(0.946f) - baseH * 0.5f);
		const float x1 = x0 + barW;
		const float y1 = y0 + barH;
		const float rad = std::round(4.0f * v.sc);

		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(14, 17, 24, 214), rad);
		const ImU32 borderCol = showingHoldBar
			? FadeColor(pal.accentRed, 0.90f)
			: IM_COL32(255, 255, 255, 44);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), borderCol, rad, 0, showingHoldBar ? 1.5f : 1.0f);

		float tx = x0 + padX;
		const float ty = std::round(y0 + padY);
		if (showTapColor)
		{
			AddShadowText(v.dl, txtFont, sz, ImVec2(tx, ty), pal.textSecondary, tapLabel, nullptr, 220);
			tx += wTap;
			v.dl->AddText(txtFont, sz, ImVec2(std::round(tx), ty), pal.textMuted, sepLabel);
			tx += wSep;
		}
		const ImU32 holdCol = showingHoldBar ? pal.accentCoral : pal.textPrimary;
		AddShadowText(v.dl, txtFont, sz, ImVec2(tx, ty), holdCol, holdLabel, nullptr, 235);

		if (showingHoldBar)
		{
			const float fillH = std::max(3.0f, std::round(3.5f * v.sc));
			const float fillX0 = x0 + 2.0f;
			const float fillMaxW = std::max(1.0f, barW - 4.0f);
			const float fillW = std::max(4.0f, fillMaxW * holdBarFill);
			const float fillY0 = y1 - fillH - 2.0f;
			v.dl->AddRectFilled(ImVec2(fillX0, fillY0), ImVec2(fillX0 + fillMaxW, y1 - 2.0f),
				IM_COL32(10, 12, 16, 190), fillH * 0.5f);
			v.dl->AddRectFilled(ImVec2(fillX0, fillY0), ImVec2(fillX0 + fillW, y1 - 2.0f),
				pal.accentRed, fillH * 0.5f);
		}
	}

	// Restrained BrawlOnline-style frameless bottom-right peer-wait OSD (text-only with subtle dark
	// shadow/outline - zero heavy rounded dark pill boxes or colored accent bars). Fires during
	// pre-match peer connect, Frame-0 barrier wait, and mid-match peer stalls, reporting its exact
	// vertical band so Cemu-native bottom-right shader/system notifications stack cleanly above it.
	float RenderPeerWaitOsd(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4, float dpiScale)
	{
		uint32_t waitSecs = 0u;
		const Smash4Online::PeerWaitKind kind = Smash4Online::ResolvePeerWaitState(
			s4.preMatchWaitingPeer,
			s4.preMatchWaitSeconds,
			s4.state == Smash4Online::State::InMatchRollback,
			s4.inMatchNet,
			s4.peerDisconnected,
			s4.desyncDetectedInGame,
			s4.liveSimFrame,
			s4.liveStallMs,
			waitSecs);
		if (kind == Smash4Online::PeerWaitKind::None)
			return 0.0f;

		const std::string msg = Smash4Online::FormatPeerWaitOsdText(
			kind, s4.opponentName, s4.rankedBlindActive, s4.opponentPingMs, waitSecs);
		if (msg.empty())
			return 0.0f;

		const float sz = std::clamp(v.smallSz * 0.94f, 12.0f, 38.0f);
		ImFont* const osdFont = v.pickGothic(sz);
		const ImVec2 tsz = osdFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, msg.c_str());
		const auto layout = Smash4Online::ComputeBottomRightOsdLayout(
			v.winW, v.winH, dpiScale, tsz.y, /*waitOsdActive=*/true);

		const float x = std::round(layout.waitAnchorX - tsz.x);
		const float y = std::round(layout.waitAnchorY - tsz.y);
		// Warm BrawlOnline OSD gold/yellow with crisp 4-way dark outline for bright stage legibility
		// (strictly frameless text-only: zero dark card, zero pill box, zero accent bar).
		const ImU32 textCol = IM_COL32(255, 224, 96, 255);
		const ImU32 outlineCol = IM_COL32(6, 8, 12, 235);
		const float off = std::max(1.0f, std::round(sz * 0.075f));
		v.dl->AddText(osdFont, sz, ImVec2(x - off, y), outlineCol, msg.c_str());
		v.dl->AddText(osdFont, sz, ImVec2(x + off, y), outlineCol, msg.c_str());
		v.dl->AddText(osdFont, sz, ImVec2(x, y - off), outlineCol, msg.c_str());
		v.dl->AddText(osdFont, sz, ImVec2(x, y + off), outlineCol, msg.c_str());
		v.dl->AddText(osdFont, sz, ImVec2(x + off, y + off), IM_COL32(0, 0, 0, 210), msg.c_str());
		v.dl->AddText(osdFont, sz, ImVec2(x, y), textCol, msg.c_str());

		return layout.reservedHeightPx;
	}

	// BrawlOnline-parity frameless yellow OSD notice for sustained slow PCs (<58 FPS, 10s, 1s fade).
	// Anchored top-left directly below the Ping strip (or cleanly below expanded top-left Chat so
	// notices never collide with Ping, expanded Chat, or bottom fighter percent HUDs), visible even
	// when Chat is hidden or disabled. Strictly frameless text-only (0 pill box, 0 colored accent bar).
	void RenderSlowPeerOsd(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4, float dpiScale)
	{
		if (s4.state != Smash4Online::State::InMatchRollback || !s4.inMatchNet || s4.slowPeerOsdNotices.empty())
			return;

		const float sc = std::clamp(dpiScale, 0.75f, 3.0f);
		const float padEdge = std::round(8.0f * sc);
		const float x = std::round(v.gx + padEdge);
		float y = std::round(v.gy + ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(v.gh, sc) + 6.0f * sc);

		bool chatVis = false;
		bool chatCollapsed = true;
		float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
		ForGloryOnline::OnlineChatUi::GetLastRenderedRect(chatVis, chatCollapsed, cx0, cy0, cx1, cy1);
		if (chatVis && !chatCollapsed && cx0 < (v.gx + v.gw * 0.45f) && cy1 > y)
			y = std::round(cy1 + 8.0f * sc);

		const float sz = std::clamp(v.smallSz * 0.94f, 12.0f, 38.0f);
		ImFont* const osdFont = v.pickGothic(sz);
		const float off = std::max(1.0f, std::round(sz * 0.075f));
		const float lineAdvance = std::round(sz * 1.32f);
		const float maxY = v.gy + v.gh * 0.58f;

		for (const auto& line : s4.slowPeerOsdNotices)
		{
			if (line.text.empty() || y + sz > maxY)
				continue;
			const float a = std::clamp(line.alpha, 0.0f, 1.0f);
			if (a <= 0.01f)
				continue;
			const uint32_t r = (line.colorArgb >> 16) & 0xFFu;
			const uint32_t g = (line.colorArgb >> 8) & 0xFFu;
			const uint32_t b = line.colorArgb & 0xFFu;
			const int alphaText = static_cast<int>(std::lround(255.0f * a));
			const int alphaOutline = static_cast<int>(std::lround(235.0f * a));
			const int alphaShadow = static_cast<int>(std::lround(210.0f * a));
			const ImU32 textCol = IM_COL32(r, g, b, alphaText);
			const ImU32 outlineCol = IM_COL32(6, 8, 12, alphaOutline);
			const ImU32 shadowCol = IM_COL32(0, 0, 0, alphaShadow);

			v.dl->AddText(osdFont, sz, ImVec2(x - off, y), outlineCol, line.text.c_str());
			v.dl->AddText(osdFont, sz, ImVec2(x + off, y), outlineCol, line.text.c_str());
			v.dl->AddText(osdFont, sz, ImVec2(x, y - off), outlineCol, line.text.c_str());
			v.dl->AddText(osdFont, sz, ImVec2(x, y + off), outlineCol, line.text.c_str());
			v.dl->AddText(osdFont, sz, ImVec2(x + off, y + off), shadowCol, line.text.c_str());
			v.dl->AddText(osdFont, sz, ImVec2(x, y), textCol, line.text.c_str());
			y += lineAdvance;
		}
	}

	// BrawlOnline-exact enlarged centered Display-Name-Only HUD directly beneath each fighter's
	// Smash 4 percent HUD card (match_hud.cpp L159-295 parity: zero connect code, full vertical
	// height with horizontal-only condensing when wider than maxCardW, crisp dark alpha-255 outline).
	void RenderMatchHudPlayerNames(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.state != Smash4Online::State::InMatchRollback || s4.matchHudPlayerCount == 0u)
			return;
		const uint8_t count = std::min<uint8_t>(s4.matchHudPlayerCount, 8u);
		bool anyLabel = false;
		for (uint8_t i = 0u; i < count; ++i)
		{
			if (s4.matchHudPlayers[i].active && !s4.matchHudPlayers[i].displayName.empty())
			{
				anyLabel = true;
				break;
			}
		}
		if (!anyLabel)
			return;

		// Measured Smash 4 Wii U 16:9 visual percent HUD card horizontal centers (normalized 0..1)
		// calibrated directly against live 1920x1080 2P and 4P captures (portrait + % + stock row).
		static constexpr float kCenter2P[2] = { 0.2950f, 0.6700f };
		static constexpr float kCenter3P[3] = { 0.2015f, 0.4828f, 0.7640f };
		static constexpr float kCenter4P[4] = { 0.1542f, 0.3729f, 0.5917f, 0.8104f };

		const bool compact8P = (count >= 5u);
		// Enlarged ~26.3px at 1080p / ~17.5px at 720p (v.smallSz = 22.68px -> 26.3px) for BrawlOnline bold clarity.
		const float nameSz = compact8P
			? std::clamp(v.smallSz * 0.94f, 12.0f, 38.0f)
			: std::clamp(v.smallSz * 1.16f, 15.0f, 52.0f);
		ImFont* const nameFont = v.pickGothic(nameSz);
		const float maxCardW = (count == 1u) ? (v.gw * 0.24f)
			: (count == 2u) ? (v.gw * 0.235f)
			: (count == 3u) ? (v.gw * 0.215f)
			: (count == 4u) ? (v.gw * 0.195f)
			: (v.gw * 0.108f);

		// Positioned cleanly below all 4 stock head icons (Falcon/Bowser chin bottoms at y=0.964)
		// with zero stock-icon outline overlap and clean margin above the bottom screen edge.
		const float yBase = std::round(v.py(0.969f));
		const float outOff = std::max(1.6f * v.sc, std::round(1.75f * v.sc));
		const ImU32 outlineCol = IM_COL32(4, 6, 10, 255);
		const ImU32 dropCol = IM_COL32(0, 0, 0, 215);
		const ImU32 nameCol = IM_COL32(252, 253, 255, 255);

		auto drawOutlinedCentered = [&](float cx, float y, const std::string& txt) {
			const ImVec2 rawSz = nameFont->CalcTextSizeA(nameSz, FLT_MAX, 0.0f, txt.c_str());
			const float scaleX = (rawSz.x > maxCardW && rawSz.x > 1.0f) ? (maxCardW / rawSz.x) : 1.0f;
			const float rx = std::round(cx - rawSz.x * 0.5f);
			const float ry = std::round(y);
			const int vtxStart = v.dl->VtxBuffer.Size;

			// Subtle downward drop shadow + strong 8-way alpha-255 dark outline for high contrast on bright stages.
			v.dl->AddText(nameFont, nameSz, ImVec2(rx, ry + outOff * 1.45f), dropCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx - outOff, ry), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx + outOff, ry), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx, ry - outOff), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx, ry + outOff), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx - outOff, ry - outOff), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx + outOff, ry - outOff), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx - outOff, ry + outOff), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx + outOff, ry + outOff), outlineCol, txt.c_str());
			v.dl->AddText(nameFont, nameSz, ImVec2(rx, ry), nameCol, txt.c_str());

			// Horizontal-only condense ONLY when wider than maxCardW, preserving full vertical height.
			if (scaleX < 0.999f)
			{
				const int vtxEnd = v.dl->VtxBuffer.Size;
				for (int vi = vtxStart; vi < vtxEnd; ++vi)
					v.dl->VtxBuffer[vi].pos.x = cx + (v.dl->VtxBuffer[vi].pos.x - cx) * scaleX;
			}
		};

		for (uint8_t i = 0u; i < count; ++i)
		{
			const auto& hp = s4.matchHudPlayers[i];
			if (!hp.active || hp.displayName.empty())
				continue;

			float nx = 0.50f;
			if (count == 2u) nx = kCenter2P[i];
			else if (count == 3u) nx = kCenter3P[i];
			else if (count == 4u) nx = kCenter4P[i];
			else if (count >= 5u) nx = 0.088f + static_cast<float>(i) * (0.824f / static_cast<float>(count - 1u));
			const float cx = std::round(v.px(nx));

			drawOutlinedCentered(cx, yBase, hp.displayName);
		}
	}

	void RenderNetworkNotices(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool isDesync = s4.desyncDetectedInGame;
		const bool isDisc = !isDesync && s4.state == Smash4Online::State::InMatchRollback && s4.inMatchNet && s4.peerDisconnected;
		if (!isDesync && !isDisc)
			return;

		v.dl->AddRectFilled(ImVec2(v.gx, v.gy), ImVec2(v.gx + v.gw, v.gy + v.gh), IM_COL32(6, 7, 11, 130));

		const auto& pal = Pal();
		const float bw = std::clamp(v.gw * 0.38f, 360.0f, 540.0f);
		const float bh = 104.0f * v.sc;
		const float bx0 = std::round(v.px(0.50f) - bw * 0.5f);
		const float by0 = std::round(v.py(0.50f) - bh * 0.5f);
		const float rad = std::round(12.0f * v.sc);
		const ImU32 accent = isDesync ? pal.accentAmber : pal.accentRed;

		AddTranslucentCard(v.dl, ImVec2(bx0, by0), ImVec2(bx0 + bw, by0 + bh), rad, v.sc,
			pal.cardFill, FadeColor(accent, 0.65f), std::max(1.0f, v.sc));

		const char* bTitle = isDesync ? "DESYNC DETECTED" : "OPPONENT DISCONNECTED";
		const float btSz = v.bigSz * 0.92f;
		ImFont* const btFont = v.pickFolk(btSz);
		const ImVec2 btsz = btFont->CalcTextSizeA(btSz, FLT_MAX, 0.0f, bTitle);
		AddShadowText(v.dl, btFont, btSz,
			ImVec2(bx0 + (bw - btsz.x) * 0.5f, by0 + 24.0f * v.sc),
			accent, bTitle);

		char subBuf[96]{};
		if (isDesync)
		{
			const float secsLeft = std::max(0.0f, static_cast<float>(s4.desyncCountdownFrames) / 60.0f);
			std::snprintf(subBuf, sizeof(subBuf),
				(s4.desyncRecoveryCount < 3u) ? "Replaying game in %.1fs..." : "Match cancelled - returning in %.1fs...",
				secsLeft);
		}
		else
		{
			const float secsLeft = std::max(0.0f, static_cast<float>(s4.disconnectCountdownFrames) / 60.0f);
			std::snprintf(subBuf, sizeof(subBuf), "Returning to CSS in %.1fs...", secsLeft);
		}
		const float subSz = v.smallSz * 0.94f;
		ImFont* const subFont = v.pickGothic(subSz);
		const ImVec2 ssz = subFont->CalcTextSizeA(subSz, FLT_MAX, 0.0f, subBuf);
		v.dl->AddText(subFont, subSz,
			ImVec2(std::round(bx0 + (bw - ssz.x) * 0.5f), std::round(by0 + 62.0f * v.sc)),
			pal.textSecondary, subBuf);
	}

	void RenderPauseQuitHint(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.pauseQuitHintFrames <= 0)
			return;

		const auto& pal = Pal();
		const float hSz = v.smallSz * 0.88f;
		const float bSz = hSz * 0.92f;
		const float badgeH = std::ceil(bSz * 1.32f);
		ImFont* const textFont = v.pickGothic(hSz);
		ImFont* const badgeFont = v.pickGothic(bSz);
		ImFont* const startCapFont = v.pickGothic(CalcStartCapFontSize(bSz));
		const char* lead = "Hold ";
		const char* lastBtn = s4.localPadIsGc ? "START" : "+";
		const char* tail = "to quit";
		const ImVec2 lsz = textFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, lead);
		const ImVec2 tsz = textFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, tail);
		const float wL = CalcButtonBadgeWidth(badgeFont, v.icons, bSz, "L", v.isGc);
		const float wR = CalcButtonBadgeWidth(badgeFont, v.icons, bSz, "R", v.isGc);
		const float wA = CalcButtonBadgeWidth(badgeFont, v.icons, bSz, "A", v.isGc);
		const float wLast = CalcButtonBadgeWidth(startCapFont, v.icons, bSz, lastBtn, v.isGc);
		const float bGap = 5.0f * v.sc;
		const float innerW = lsz.x + wL + bGap + wR + bGap + wA + bGap + wLast + bGap + tsz.x;
		const float pw = innerW + 28.0f * v.sc;
		const float ph = badgeH + 14.0f * v.sc;
		const float px0 = std::round(v.px(0.50f) - pw * 0.5f);
		const float py0 = std::round(v.py(0.895f) - ph);

		AddTranslucentCard(v.dl, ImVec2(px0, py0), ImVec2(px0 + pw, py0 + ph), ph * 0.5f, v.sc,
			pal.cardFillSoft, pal.cardBorder, 1.0f, 0.70f);

		float cx = px0 + (pw - innerW) * 0.5f;
		const float cy = py0 + (ph - badgeH) * 0.5f;
		v.dl->AddText(textFont, hSz, ImVec2(std::round(cx), std::round(py0 + (ph - lsz.y) * 0.5f)), pal.textPrimary, lead);
		cx += lsz.x;
		cx += DrawButtonBadge(v.dl, badgeFont, v.icons, bSz, ImVec2(cx, cy), "L", pal.cardRowSel, pal.textPrimary, v.isGc) + bGap;
		cx += DrawButtonBadge(v.dl, badgeFont, v.icons, bSz, ImVec2(cx, cy), "R", pal.cardRowSel, pal.textPrimary, v.isGc) + bGap;
		cx += DrawButtonBadge(v.dl, badgeFont, v.icons, bSz, ImVec2(cx, cy), "A", pal.accentUnranked, pal.textPrimary, v.isGc) + bGap;
		cx += DrawButtonBadge(v.dl, startCapFont, v.icons, bSz, ImVec2(cx, cy), lastBtn, 0u, pal.textPrimary, v.isGc) + bGap;
		v.dl->AddText(textFont, hSz, ImVec2(std::round(cx), std::round(py0 + (ph - tsz.y) * 0.5f)), pal.textSecondary, tail);
	}

	void RenderModSafeZoneHeader(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || s4.cssChromePlan.useNativeBtn08)
			return;
		if (s4.cssHeaderLine1.empty() && s4.cssHeaderLine2.empty())
			return;

		const auto& pal = Pal();
		const auto& plan = s4.cssChromePlan;
		const ImU32 frameBlack = IM_COL32(10, 11, 14, 255);

		if (plan.mode == Smash4Online::CssChromePlacementMode::TopRightSafeZone)
		{
			const float bx0 = std::round(v.px(plan.safeZoneX0));
			const float by0 = std::round(v.py(plan.safeZoneY0));
			const float bx1 = std::round(v.px(plan.safeZoneX1));
			const float by1 = std::round(v.py(plan.safeZoneY1));
			const float bh = std::max(36.0f * v.sc, by1 - by0);
			const float slashDx = std::round(bh * 0.36397f); // Exact +20 deg Smash 4 CSS ribbon slash

			ImVec2 poly[4] = {
				ImVec2(bx0 + slashDx, by0),
				ImVec2(bx1, by0),
				ImVec2(bx1, by0 + bh),
				ImVec2(bx0, by0 + bh),
			};
			v.dl->AddConvexPolyFilled(poly, 4, pal.cardFill);
			v.dl->AddLine(ImVec2(poly[0].x + 1.0f, poly[0].y + 1.0f), ImVec2(poly[1].x - 1.0f, poly[1].y + 1.0f), pal.cardBorder, 1.0f);
			v.dl->AddPolyline(poly, 4, frameBlack, ImDrawFlags_Closed, std::max(1.5f, 2.0f * v.sc));

			const float padL = slashDx + 10.0f * v.sc;
			const float padR = 10.0f * v.sc;
			const float badgeSz = v.tinySz * 0.88f;
			ImFont* const badgeFont = v.pickGothic(badgeSz);
			const float badgeW = s4.cssHeaderCanCycleVis
				? (CalcButtonBadgeWidth(badgeFont, v.icons, badgeSz, "L", v.isGc) + 6.0f * v.sc)
				: 0.0f;
			const float contentX0 = bx0 + padL;
			const float contentW = std::max(40.0f, (bx1 - padR - badgeW) - contentX0);

			v.dl->PushClipRect(ImVec2(contentX0, by0), ImVec2(bx1 - padR, by0 + bh), true);
			float l1Sz = std::clamp(bh * 0.28f, 12.0f, v.smallSz * 0.90f);
			ImFont* l1Font = v.pickGothic(l1Sz);
			const ImVec2 l1Raw = l1Font->CalcTextSizeA(l1Sz, FLT_MAX, 0.0f, s4.cssHeaderLine1.c_str());
			if (l1Raw.x > contentW && l1Raw.x > 1.0f)
			{
				l1Sz = std::max(10.0f, l1Sz * (contentW / l1Raw.x));
				l1Font = v.pickGothic(l1Sz);
			}
			float l2Sz = std::clamp(bh * 0.42f, 14.0f, v.medSz);
			ImFont* l2Font = v.pickFolk(l2Sz);
			const ImVec2 l2Raw = l2Font->CalcTextSizeA(l2Sz, FLT_MAX, 0.0f, s4.cssHeaderLine2.c_str());
			if (l2Raw.x > contentW && l2Raw.x > 1.0f)
			{
				l2Sz = std::max(11.0f, l2Sz * (contentW / l2Raw.x));
				l2Font = v.pickFolk(l2Sz);
			}

			const ImVec2 l1SzPx = l1Font->CalcTextSizeA(l1Sz, FLT_MAX, 0.0f, s4.cssHeaderLine1.c_str());
			const ImVec2 l2SzPx = l2Font->CalcTextSizeA(l2Sz, FLT_MAX, 0.0f, s4.cssHeaderLine2.c_str());
			const float totalH = l1SzPx.y + l2SzPx.y + 1.0f * v.sc;
			const float yStart = std::round(by0 + (bh - totalH) * 0.5f);

			if (!s4.cssHeaderLine1.empty())
			{
				const float x1 = std::round(contentX0 + std::max(0.0f, (contentW - l1SzPx.x) * 0.5f));
				AddShadowText(v.dl, l1Font, l1Sz, ImVec2(x1, yStart), IM_COL32(230, 236, 246, 255), s4.cssHeaderLine1.c_str());
			}
			if (!s4.cssHeaderLine2.empty())
			{
				const float x2 = std::round(contentX0 + std::max(0.0f, (contentW - l2SzPx.x) * 0.5f));
				AddShadowText(v.dl, l2Font, l2Sz, ImVec2(x2, yStart + l1SzPx.y + 1.0f * v.sc), IM_COL32(255, 255, 255, 255), s4.cssHeaderLine2.c_str());
			}
			v.dl->PopClipRect();

			if (s4.cssHeaderCanCycleVis)
			{
				const float badgeH = std::ceil(badgeSz * 1.32f);
				const float bxBadge = std::round(bx1 - padR - badgeW + 4.0f * v.sc);
				const float byBadge = std::round(by0 + (bh - badgeH) * 0.5f);
				DrawButtonBadge(v.dl, badgeFont, v.icons, badgeSz, ImVec2(bxBadge, byBadge), "L", pal.cardRowSel, pal.textPrimary, v.isGc);
			}
			return;
		}

		// Case C: Flush full-width Smash 4 bottom ticker strip (zero floating cards or rounded pills).
		const float ty0 = std::round(v.py(plan.safeZoneY0));
		const float ty1 = std::round(v.py(plan.safeZoneY1));
		const float th = std::max(24.0f * v.sc, ty1 - ty0);
		v.dl->AddRectFilled(ImVec2(v.gx, ty0), ImVec2(v.gx + v.gw, ty0 + th), pal.cardFill);
		v.dl->AddLine(ImVec2(v.gx, ty0), ImVec2(v.gx + v.gw, ty0), pal.cardBorder, 1.0f);

		std::string line = s4.cssHeaderLine1;
		if (!s4.cssHeaderLine2.empty())
		{
			if (!line.empty()) line += "   |   ";
			line += s4.cssHeaderLine2;
		}
		const float tSz = std::clamp(th * 0.52f, 12.0f, v.smallSz);
		ImFont* const tFont = v.pickGothic(tSz);
		const ImVec2 tPx = tFont->CalcTextSizeA(tSz, FLT_MAX, 0.0f, line.c_str());
		const float tx = std::round(v.gx + 18.0f * v.sc);
		const float ty = std::round(ty0 + (th - tPx.y) * 0.5f);
		AddShadowText(v.dl, tFont, tSz, ImVec2(tx, ty), pal.textPrimary, line.c_str());

		if (s4.cssHeaderCanCycleVis)
		{
			const float badgeSz = tSz * 0.85f;
			ImFont* const badgeFont = v.pickGothic(badgeSz);
			const float badgeH = std::ceil(badgeSz * 1.32f);
			const float cx = tx + tPx.x + 14.0f * v.sc;
			const float cy = std::round(ty0 + (th - badgeH) * 0.5f);
			const float bw = DrawButtonBadge(v.dl, badgeFont, v.icons, badgeSz, ImVec2(cx, cy), "L", pal.cardRowSel, pal.textPrimary, v.isGc);
			AddShadowText(v.dl, badgeFont, badgeSz, ImVec2(cx + bw + 5.0f * v.sc, std::round(ty0 + (th - badgeSz) * 0.5f)),
				pal.textSecondary, "Visibility");
		}
	}

	void RenderRoomRulesToast(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.roomRulesToast.empty())
			return;

		const auto& pal = Pal();
		const float toastSz = v.smallSz * 0.92f;
		ImFont* const toastFont = v.pickGothic(toastSz);
		const ImVec2 tsz = toastFont->CalcTextSizeA(toastSz, FLT_MAX, 0.0f, s4.roomRulesToast.c_str());
		const float padX = 16.0f * v.sc;
		const float tw = std::min(v.gw * 0.56f, tsz.x + padX * 2.0f + 4.0f * v.sc);
		const float th = toastSz + 14.0f * v.sc;
		const float tx0 = std::round(v.px(0.50f) - tw * 0.5f);
		// On CSS, anchor cleanly in the open horizontal band below "PRESS START TO READY" (~0.765)
		// and above player nameplates (~0.875) so wide toasts never collide with the native Stock
		// header bar, READY TO FIGHT! banner, or Slot 2/3 controller prompt icons.
		const float ty0 = s4.onOnlineCss ? std::round(v.py(0.805f)) : std::round(v.py(0.032f));
		const float rad = th * 0.5f;

		AddTranslucentCard(v.dl, ImVec2(tx0, ty0), ImVec2(tx0 + tw, ty0 + th), rad, v.sc,
			pal.cardFillSoft, FadeColor(pal.accentGold, 0.55f), 1.0f, 0.70f);
		v.dl->AddCircleFilled(ImVec2(tx0 + padX * 0.72f, ty0 + th * 0.5f), 3.0f * v.sc, pal.accentGold);

		v.dl->PushClipRect(ImVec2(tx0 + padX + 2.0f * v.sc, ty0), ImVec2(tx0 + tw - padX * 0.6f, ty0 + th), true);
		AddShadowText(v.dl, toastFont, toastSz,
			ImVec2(tx0 + padX + 2.0f * v.sc, ty0 + (th - tsz.y) * 0.5f),
			pal.textPrimary, s4.roomRulesToast.c_str());
		v.dl->PopClipRect();
	}

	void RenderRoomKickBar(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || !s4.inRoomMode)
			return;
		if (s4.roomKickHoldSlot < 0 || s4.roomKickHoldSlot >= 4 || s4.roomKickHoldProgress <= 0.01f)
			return;

		const int s = s4.roomKickHoldSlot;
		const float prog = std::clamp(s4.roomKickHoldProgress, 0.0f, 1.0f);
		const float cardX0 = v.px(0.022f + static_cast<float>(s) * 0.2405f);
		const float cardX1 = cardX0 + v.gw * 0.2345f;
		const float kx0 = std::round(cardX0 + 14.0f * v.sc);
		const float kx1 = std::round(cardX1 - 14.0f * v.sc);
		const float ky0 = std::round(v.py(0.908f));
		const float ky1 = ky0 + std::max(6.0f, std::round(8.0f * v.sc));
		const float kw = kx1 - kx0;
		const float rad = (ky1 - ky0) * 0.5f;

		const auto& pal = Pal();
		const char* kLbl = "Hold A to kick";
		const float kSz = v.tinySz * 0.82f;
		ImFont* const kFont = v.pickGothic(kSz);
		const ImVec2 ksz = kFont->CalcTextSizeA(kSz, FLT_MAX, 0.0f, kLbl);
		AddShadowText(v.dl, kFont, kSz,
			ImVec2(kx0 + (kw - ksz.x) * 0.5f, ky0 - ksz.y - 3.0f * v.sc),
			pal.accentCoral, kLbl);

		v.dl->AddRectFilled(ImVec2(kx0, ky0), ImVec2(kx1, ky1), pal.cardInnerFill, rad);
		v.dl->AddRectFilled(ImVec2(kx0, ky0), ImVec2(kx0 + kw * prog, ky1), pal.accentRed, rad);
		v.dl->AddRect(ImVec2(kx0, ky0), ImVec2(kx1, ky1), FadeColor(pal.cardBorder, 0.60f), rad, 0, 1.0f);
	}

	// Restrained BrawlOnline-style Ranked CharPick status strip rendered centered in the open
	// bottom-center CSS safe zone (between P1 and P2 cards) with zero colored accent bars.
	void RenderRankedCharPickStatusStrip(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || s4.inRoomMode || s4.pairedRematchActive || !s4.charPickActive ||
		    s4.charPickStatusStrip.empty() || s4.codePrompt != Smash4Online::CodePromptKind::None)
		{
			return;
		}

		const float maxStripW = std::max(240.0f, v.gw * 0.46f);
		float txtSz = std::clamp(v.smallSz * 0.88f, 12.0f, 34.0f);
		ImFont* txtFont = v.pickGothic(txtSz);
		ImVec2 tsz = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, s4.charPickStatusStrip.c_str());
		const float padX = std::round(14.0f * v.sc);
		const float padY = std::round(6.0f * v.sc);
		if (tsz.x + padX * 2.0f > maxStripW && tsz.x > 1.0f)
		{
			const float shrink = std::max(0.68f, (maxStripW - padX * 2.0f) / tsz.x);
			txtSz = std::max(10.5f, txtSz * shrink);
			txtFont = v.pickGothic(txtSz);
			tsz = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, s4.charPickStatusStrip.c_str());
		}
		const float pillW = std::round(std::min(maxStripW, tsz.x + padX * 2.0f));
		const float pillH = std::round(tsz.y + padY * 2.0f);
		const float x0 = std::round(std::clamp(v.px(0.50f) - pillW * 0.5f, v.gx + 12.0f * v.sc, v.gx + v.gw - pillW - 12.0f * v.sc));
		const float y0 = std::round(v.py(0.946f) - pillH * 0.5f);
		const float rad = std::round(4.0f * v.sc);

		v.dl->AddRectFilled(ImVec2(x0 + 1.0f, y0 + 2.0f * v.sc), ImVec2(x0 + pillW + 1.0f, y0 + pillH + 2.0f * v.sc),
			IM_COL32(0, 0, 0, 110), rad);
		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pillW, y0 + pillH), IM_COL32(14, 17, 24, 228), rad);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + pillW, y0 + pillH), IM_COL32(255, 255, 255, 68), rad, 0, 1.2f);
		v.dl->PushClipRect(ImVec2(x0 + padX * 0.5f, y0), ImVec2(x0 + pillW - padX * 0.5f, y0 + pillH), true);
		AddShadowText(v.dl, txtFont, txtSz,
			ImVec2(x0 + (pillW - tsz.x) * 0.5f, y0 + (pillH - tsz.y) * 0.5f),
			IM_COL32(248, 250, 255, 255), s4.charPickStatusStrip.c_str(), nullptr, 230);
		v.dl->PopClipRect();
	}

	// High-contrast Direct CSS empty-panel scrim pill ("DIRECT: <CODE> - START" / "PLAYING: <OPP> - START")
	// positioned cleanly in the P2 panel beneath the GamePad icon so it reads effortlessly over bright CSS skies.
	void RenderDirectCssStatusPill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || s4.inRoomMode || s4.pairedRematchActive || s4.cssDirectStatusPill.empty() ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None)
		{
			return;
		}

		const float txtSz = std::clamp(v.smallSz * 0.88f, 12.0f, 34.0f);
		ImFont* const txtFont = v.pickGothic(txtSz);
		const ImVec2 tsz = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, s4.cssDirectStatusPill.c_str());
		const float padX = std::round(13.0f * v.sc);
		const float padY = std::round(6.0f * v.sc);
		const float pillW = std::round(tsz.x + padX * 2.0f);
		const float pillH = std::round(tsz.y + padY * 2.0f);
		const float cx = std::round(v.px(0.848f));
		const float cy = std::round(v.py(0.730f));
		const float x0 = std::round(std::clamp(cx - pillW * 0.5f, v.px(0.56f), v.px(0.985f) - pillW));
		const float y0 = std::round(cy - pillH * 0.5f);
		const float rad = std::round(4.0f * v.sc);

		// Restrained BrawlOnline dark charcoal scrim with subtle drop shadow & crisp hairline border (zero accent bars).
		v.dl->AddRectFilled(ImVec2(x0 + 1.0f, y0 + 2.0f * v.sc), ImVec2(x0 + pillW + 1.0f, y0 + pillH + 2.0f * v.sc),
			IM_COL32(0, 0, 0, 110), rad);
		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pillW, y0 + pillH), IM_COL32(14, 17, 24, 228), rad);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + pillW, y0 + pillH), IM_COL32(255, 255, 255, 68), rad, 0, 1.2f);
		AddShadowText(v.dl, txtFont, txtSz,
			ImVec2(x0 + padX, y0 + (pillH - tsz.y) * 0.5f),
			IM_COL32(248, 250, 255, 255), s4.cssDirectStatusPill.c_str(), nullptr, 230);
	}

	void RenderCssHoldZDisconnectHint(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || !s4.cssDisconnectPillActive || s4.pairedRematchActive || s4.inRoomMode ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None || s4.quickChatOpen)
		{
			return;
		}

		const auto& pal = Pal();
		const float rawProg = std::clamp(s4.cssDisconnectHoldProgress, 0.0f, 1.0f);
		const bool requireShortTapDeadzone = s4.hasPortColorPatch || s4.cssLocked;
		const float holdBarFill = Smash4Online::ComputeCssHoldZBarFill(rawProg, requireShortTapDeadzone);
		const bool showingHoldBar = (holdBarFill > 0.005f);

		// Show "Tap Z: Color  |  Hold Z: Disconnect" strictly when 4xM Dev PortColors patch is loaded;
		// on Vanilla Smash 4 and 4xM 1.8.2 show ONLY "Hold Z: Disconnect" (or ZR on Pro/GamePad).
		const bool showTapColor = s4.hasPortColorPatch;
		const char* tapLabel = Smash4Online::CssTapZColorHintText(s4.localPadIsGc);
		const char* holdLabel = showingHoldBar
			? (s4.localPadIsGc ? "Hold Z: Disconnecting..." : "Hold ZR: Disconnecting...")
			: Smash4Online::CssHoldZHintText(s4.localPadIsGc);
		const char* sepLabel = "  |  ";

		const float txtSz = std::clamp(v.smallSz * 0.86f, 11.5f, 36.0f);
		ImFont* const txtFont = v.pickGothic(txtSz);
		const float wTap = showTapColor ? txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, tapLabel).x : 0.0f;
		const float wSep = showTapColor ? txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, sepLabel).x : 0.0f;
		const float wHold = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, holdLabel).x;
		const float padX = std::round(12.0f * v.sc);
		const float padY = std::round(5.0f * v.sc);
		const float barW = std::round(wTap + wSep + wHold + padX * 2.0f);
		const float baseH = std::round(txtSz + padY * 2.0f);
		const float barH = std::round(baseH + (showingHoldBar ? 4.0f * v.sc : 0.0f));
		const float x0 = std::round(v.px(0.50f) - barW * 0.5f);
		const float y0 = std::round(v.py(0.946f) - baseH * 0.5f);
		const float x1 = x0 + barW;
		const float y1 = y0 + barH;
		const float bevel = std::round(4.0f * v.sc);

		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(14, 17, 24, 224), bevel);
		const ImU32 borderCol = showingHoldBar
			? FadeColor(pal.accentRed, 0.92f)
			: IM_COL32(255, 255, 255, 56);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), borderCol, bevel, 0, showingHoldBar ? 1.5f : 1.0f);

		if (showingHoldBar)
		{
			const float fillH = std::max(3.0f, std::round(3.5f * v.sc));
			const float fillX0 = x0 + 2.0f;
			const float fillMaxW = std::max(1.0f, barW - 4.0f);
			const float fillW = std::max(4.0f, fillMaxW * holdBarFill);
			const float fillY0 = y1 - fillH - 2.0f;
			v.dl->AddRectFilled(
				ImVec2(fillX0, fillY0),
				ImVec2(fillX0 + fillMaxW, y1 - 2.0f),
				IM_COL32(10, 12, 16, 190),
				fillH * 0.5f);
			v.dl->AddRectFilled(
				ImVec2(fillX0, fillY0),
				ImVec2(fillX0 + fillW, y1 - 2.0f),
				pal.accentRed,
				fillH * 0.5f);
		}

		float cx = x0 + padX;
		const float ty = std::round(y0 + padY - (showingHoldBar ? 0.5f * v.sc : 0.0f));
		if (showTapColor)
		{
			AddShadowText(v.dl, txtFont, txtSz, ImVec2(cx, ty), pal.textSecondary, tapLabel, nullptr, 220);
			cx += wTap;
			v.dl->AddText(txtFont, txtSz, ImVec2(std::round(cx), ty), pal.textMuted, sepLabel);
			cx += wSep;
		}
		const ImU32 holdCol = showingHoldBar ? pal.accentCoral : pal.textPrimary;
		AddShadowText(v.dl, txtFont, txtSz, ImVec2(cx, ty), holdCol, holdLabel, nullptr, 230);
	}

	// Live CSS Mii Fighter Specials (1111..3333) native-chrome pill.
	// - In 1v1 / 2-panel CSS: anchored cleanly in the open sky beside the inner edge of the local
	//   player's card (below READY TO FIGHT!, completely clear of the Mii portrait & disconnect bar).
	// - In 3P/4P Room CSS: anchored over the lower torso strictly below the Mii face/chin and above
	//   the fighter nameplate / Buffer box.
	// Uses Smash 4's single +20 deg parallel slash grammar for both the pill and auto-hiding 1.5s
	// move caption, calm silver/white digits when idle, and #F5C518 gold focus highlight strictly
	// while actively navigating/editing.
	void RenderCssMiiSpecialsPill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.cssMiiSpecialsVisible || !s4.onOnlineCss || !s4.cssSceneVisible ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None || s4.bootJoinCurtainAlpha > 0.05f)
		{
			return;
		}

		const auto& pal = Pal();
		const auto bounds = Smash4Online::ComputeCssMiiSpecialsCardBounds(
			s4.inRoomMode, s4.cssMiiSpecialsPanelSlot, v.gx, v.gy, v.gw, v.gh, v.sc);

		const bool readOnly = s4.cssMiiSpecialsReadOnly;
		const float capAlpha = std::clamp(s4.cssMiiSpecialsCaptionAlpha, 0.0f, 1.0f);
		const bool activeEditing = Smash4Online::ShouldHighlightCssMiiSpecialsFocus(readOnly, capAlpha);
		const float pillH = std::round(bounds.pillH);
		const float skew = std::round(pillH * 0.364f); // +20 deg Smash 4 parallel slash angle (/)
		const float lblSz = std::clamp(11.2f * v.sc, 10.0f, 28.0f);
		const float digSz = std::clamp(15.2f * v.sc, 12.0f, 38.0f);
		ImFont* const lblFont = v.pickGothic(lblSz);
		ImFont* const digFont = v.pickFolk(digSz);

		const char* hdrText = "SPECIALS";
		const ImVec2 hdrSz = lblFont->CalcTextSizeA(lblSz, FLT_MAX, 0.0f, hdrText);
		const float padL = std::round(10.0f * v.sc);
		const float hdrGap = std::round(8.0f * v.sc);
		const float padR = std::round(6.0f * v.sc);
		const float cardW = bounds.cardX1 - bounds.cardX0;
		const float maxBodyW = std::max(120.0f * v.sc, cardW - 14.0f * v.sc - skew);
		const float availDigitsW = std::max(64.0f * v.sc, maxBodyW - (padL + hdrSz.x + hdrGap + padR));
		const float cellW = std::round(std::min(23.5f * v.sc, availDigitsW * 0.25f));
		const float digitsTotalW = cellW * 4.0f;
		const float bodyW = std::round(padL + hdrSz.x + hdrGap + digitsTotalW + padR);
		const float totalVisualW = bodyW + skew;

		float x0 = 0.0f;
		if (bounds.anchorMode == Smash4Online::CssMiiSpecialsAnchorMode::SideRightOfCard)
		{
			x0 = std::round(bounds.cardX1 + bounds.sideGap);
		}
		else if (bounds.anchorMode == Smash4Online::CssMiiSpecialsAnchorMode::SideLeftOfCard)
		{
			x0 = std::round(bounds.cardX0 - totalVisualW - bounds.sideGap);
		}
		else
		{
			const float cardCenterX = (bounds.cardX0 + bounds.cardX1) * 0.5f;
			x0 = std::round(std::clamp(
				cardCenterX - totalVisualW * 0.5f,
				bounds.cardX0 + 4.0f * v.sc,
				std::max(bounds.cardX0 + 4.0f * v.sc, bounds.cardX1 - totalVisualW - 4.0f * v.sc)));
		}
		const float y0 = std::round(bounds.pillY0);
		const float x1 = x0 + bodyW;
		const float y1 = y0 + pillH;

		auto drawSlantedPoly = [&](float px0, float py0, float px1, float py1, float sk,
		                           ImU32 fillCol, ImU32 borderCol, float borderW) {
			const ImVec2 pts[4] = {
				ImVec2(px0 + sk, py0),
				ImVec2(px1 + sk, py0),
				ImVec2(px1, py1),
				ImVec2(px0, py1),
			};
			if ((fillCol & IM_COL32_A_MASK) != 0)
				v.dl->AddConvexPolyFilled(pts, 4, fillCol);
			if (borderW > 0.0f && (borderCol & IM_COL32_A_MASK) != 0)
				v.dl->AddPolyline(pts, 4, borderCol, ImDrawFlags_Closed, borderW);
		};

		auto lerpColor = [](ImU32 a, ImU32 b, float t) noexcept -> ImU32 {
			const float u = std::clamp(t, 0.0f, 1.0f);
			const auto mixCh = [a, b, u](int shift) -> ImU32 {
				const float ca = static_cast<float>((a >> shift) & 0xFF);
				const float cb = static_cast<float>((b >> shift) & 0xFF);
				return static_cast<ImU32>(ca + (cb - ca) * u + 0.5f) << shift;
			};
			return mixCh(IM_COL32_R_SHIFT) | mixCh(IM_COL32_G_SHIFT) |
			       mixCh(IM_COL32_B_SHIFT) | mixCh(IM_COL32_A_SHIFT);
		};

		// 1. Subtle drop shadow + bold Smash 4 #0A0B0E outer ink border + charcoal bevel body.
		drawSlantedPoly(x0 + 1.0f, y0 + 2.0f * v.sc, x1 + 1.0f, y1 + 2.0f * v.sc, skew,
			IM_COL32(0, 0, 0, readOnly ? 86 : 128), 0, 0.0f);
		const ImU32 bodyFill = readOnly ? IM_COL32(20, 22, 27, 204) : IM_COL32(22, 24, 30, 238);
		const ImU32 outerInk = IM_COL32(10, 11, 14, readOnly ? 210 : 250);
		const ImU32 rimCol = readOnly ? IM_COL32(154, 160, 170, 74) : IM_COL32(223, 226, 234, 128);
		drawSlantedPoly(x0, y0, x1, y1, skew, bodyFill, outerInk, std::max(2.0f, 2.4f * v.sc));
		drawSlantedPoly(x0 + 1.0f, y0 + 1.0f, x1 - 1.0f, y1 - 1.0f, skew, 0, rimCol, std::max(1.0f, 1.1f * v.sc));
		// Subtle upper inner sheen matching Smash 4 com_hdr / btn_08 top bevel.
		v.dl->AddLine(
			ImVec2(x0 + skew + 2.0f * v.sc, y0 + 2.0f),
			ImVec2(x1 + skew - 2.0f * v.sc, y0 + 2.0f),
			IM_COL32(255, 255, 255, readOnly ? 16 : 36), 1.0f);

		// 2. "SPECIALS" label (Gothic) + slanted separator line.
		const float hdrX = std::round(x0 + skew * 0.52f + padL);
		const float hdrY = std::round(y0 + (pillH - hdrSz.y) * 0.5f);
		const ImU32 hdrCol = readOnly ? IM_COL32(156, 160, 168, 200) : IM_COL32(204, 208, 218, 240);
		AddShadowText(v.dl, lblFont, lblSz, ImVec2(hdrX, hdrY), hdrCol, hdrText, nullptr, 200);

		const float cellsBaseX = std::round(x0 + padL + hdrSz.x + hdrGap);
		const float divPadY = std::round(3.5f * v.sc);
		const float divInset = divPadY * 0.364f;
		v.dl->AddLine(
			ImVec2(cellsBaseX + skew - divInset, y0 + divPadY),
			ImVec2(cellsBaseX + divInset, y1 - divPadY),
			IM_COL32(255, 255, 255, readOnly ? 32 : 56), 1.0f);

		// 3. Four interactive slanted digit cells (1..3): calm silver/white when idle,
		//    bright #F5C518 Smash 4 gold highlight strictly on the focused slot while actively
		//    navigating/editing (1.5s window), plus direct left-click (+1) / right-click (-1).
		const bool allowMouse = !readOnly && !s4.quickChatOpen && !s4.roomBarFocused &&
			!ForGloryOnline::OnlineChatUi::IsTyping();
		const ImVec2 mp = ImGui::GetMousePos();
		const ImU32 kActiveGold = IM_COL32(0xF5, 0xC5, 0x18, 255);
		const ImU32 kActiveGoldFill = IM_COL32(0xF5, 0xC5, 0x18, 48);
		const ImU32 kActiveGoldBorder = IM_COL32(0xF5, 0xC5, 0x18, 232);

		for (int i = 0; i < 4; ++i)
		{
			const float cx0 = cellsBaseX + static_cast<float>(i) * cellW;
			const float cx1 = cx0 + cellW;
			if (i > 0)
			{
				v.dl->AddLine(
					ImVec2(cx0 + skew - divInset, y0 + divPadY),
					ImVec2(cx0 + divInset, y1 - divPadY),
					IM_COL32(255, 255, 255, readOnly ? 24 : 52), 1.0f);
			}

			// Exact slanted parallelogram hit-test for mouse click / hover.
			bool hovered = false;
			if (allowMouse && mp.y >= y0 && mp.y <= y1)
			{
				const float tY = (y1 > y0) ? ((y1 - mp.y) / (y1 - y0)) : 0.0f;
				const float shiftX = tY * skew;
				hovered = (mp.x >= cx0 + shiftX && mp.x < cx1 + shiftX);
			}
			if (hovered)
			{
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					(void)Smash4Online::HandleCssMiiSpecialsClick(static_cast<uint8_t>(i), +1);
				else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
					(void)Smash4Online::HandleCssMiiSpecialsClick(static_cast<uint8_t>(i), -1);
			}

			const bool isFocused = activeEditing && (static_cast<int>(s4.cssMiiSpecialsFocusedSlot) == i);
			const float cellInsetY = 2.0f;
			const float cellBotShift = cellInsetY * 0.364f;
			const float cellSkew = std::max(0.0f, (pillH - 2.0f * cellInsetY) * 0.364f);
			if (isFocused)
			{
				drawSlantedPoly(cx0 + cellBotShift + 1.0f, y0 + cellInsetY,
					cx1 + cellBotShift - 1.0f, y1 - cellInsetY, cellSkew,
					FadeColor(kActiveGoldFill, capAlpha),
					FadeColor(kActiveGoldBorder, capAlpha),
					std::max(1.3f, 1.5f * v.sc));
			}
			else if (hovered)
			{
				drawSlantedPoly(cx0 + cellBotShift + 1.0f, y0 + cellInsetY,
					cx1 + cellBotShift - 1.0f, y1 - cellInsetY, cellSkew,
					IM_COL32(255, 255, 255, 28), IM_COL32(255, 255, 255, 92), 1.0f);
			}

			const uint8_t digitVal = static_cast<uint8_t>(std::min<uint8_t>(s4.cssMiiSpecials[static_cast<size_t>(i)], 2u) + 1u);
			char digBuf[2] = { static_cast<char>('0' + digitVal), '\0' };
			const ImVec2 dsz = digFont->CalcTextSizeA(digSz, FLT_MAX, 0.0f, digBuf);
			const float dx = std::round(cx0 + skew * 0.50f + (cellW - dsz.x) * 0.5f);
			const float dy = std::round(y0 + (pillH - dsz.y) * 0.5f);
			const ImU32 dCol = readOnly
				? IM_COL32(182, 188, 198, 210)
				: (isFocused ? lerpColor(pal.textPrimary, kActiveGold, capAlpha) : pal.textPrimary);
			AddShadowText(v.dl, digFont, digSz, ImVec2(dx, dy), dCol, digBuf, nullptr, 225);
		}

		// 4. Auto-hiding (1.5s idle) 1-line official Smash 4 special move name styled as a matching
		//    +20 deg slanted dark parallelogram strip strictly while actively editing.
		if (activeEditing && !s4.cssMiiSpecialsMoveCaption.empty())
		{
			const float capSz = std::clamp(11.0f * v.sc, 10.0f, 26.0f);
			ImFont* const capFont = v.pickGothic(capSz);
			const ImVec2 csz = capFont->CalcTextSizeA(capSz, FLT_MAX, 0.0f, s4.cssMiiSpecialsMoveCaption.c_str());
			const float cPadX = std::round(11.0f * v.sc);
			const float cPadY = std::round(3.5f * v.sc);
			const float capH = std::round(csz.y + cPadY * 2.0f);
			const float capSkew = std::round(capH * 0.364f); // +20 deg matching the pill
			const float maxCapBodyW = (bounds.anchorMode == Smash4Online::CssMiiSpecialsAnchorMode::CardLowerTorso)
				? std::max(100.0f * v.sc, cardW - 10.0f * v.sc - capSkew)
				: std::max(140.0f * v.sc, 260.0f * v.sc);
			const float capBodyW = std::round(std::min(maxCapBodyW, csz.x + cPadX * 2.0f));
			const float capTotalVisualW = capBodyW + capSkew;
			const float pillVisualCenterX = x0 + totalVisualW * 0.5f;

			float capX0 = 0.0f;
			float capY0 = 0.0f;
			if (bounds.anchorMode == Smash4Online::CssMiiSpecialsAnchorMode::SideRightOfCard)
			{
				const float minX = bounds.cardX1 + bounds.sideGap;
				const float maxX = std::max(minX, v.gx + 0.738f * v.gw - capTotalVisualW - bounds.sideGap);
				capX0 = std::round(std::clamp(pillVisualCenterX - capTotalVisualW * 0.5f, minX, maxX));
				capY0 = y1 + std::round(4.0f * v.sc);
			}
			else if (bounds.anchorMode == Smash4Online::CssMiiSpecialsAnchorMode::SideLeftOfCard)
			{
				const float maxX = bounds.cardX0 - capTotalVisualW - bounds.sideGap;
				const float minX = std::min(maxX, v.gx + 0.262f * v.gw + bounds.sideGap);
				capX0 = std::round(std::clamp(pillVisualCenterX - capTotalVisualW * 0.5f, minX, maxX));
				capY0 = y1 + std::round(4.0f * v.sc);
			}
			else
			{
				const float minX = bounds.cardX0 + 4.0f * v.sc;
				const float maxX = std::max(minX, bounds.cardX1 - capTotalVisualW - 4.0f * v.sc);
				capX0 = std::round(std::clamp(pillVisualCenterX - capTotalVisualW * 0.5f, minX, maxX));
				capY0 = y0 - capH - std::round(3.0f * v.sc);
			}
			const float capX1 = capX0 + capBodyW;
			const float capY1 = capY0 + capH;

			drawSlantedPoly(capX0 + 1.0f, capY0 + 2.0f * v.sc, capX1 + 1.0f, capY1 + 2.0f * v.sc, capSkew,
				FadeColor(IM_COL32(0, 0, 0, 118), capAlpha), 0, 0.0f);
			drawSlantedPoly(capX0, capY0, capX1, capY1, capSkew,
				FadeColor(IM_COL32(20, 22, 28, 236), capAlpha),
				FadeColor(IM_COL32(10, 11, 14, 246), capAlpha),
				std::max(1.8f, 2.0f * v.sc));
			drawSlantedPoly(capX0 + 1.0f, capY0 + 1.0f, capX1 - 1.0f, capY1 - 1.0f, capSkew,
				0, FadeColor(IM_COL32(223, 226, 234, 116), capAlpha), std::max(0.9f, 1.0f * v.sc));
			v.dl->AddLine(
				ImVec2(capX0 + capSkew + 2.0f * v.sc, capY0 + 2.0f),
				ImVec2(capX1 + capSkew - 2.0f * v.sc, capY0 + 2.0f),
				FadeColor(IM_COL32(255, 255, 255, 28), capAlpha), 1.0f);

			const float clipLeft = capX0 + capSkew * 0.50f + 2.0f;
			const float clipRight = capX1 + capSkew * 0.50f - 2.0f;
			v.dl->PushClipRect(ImVec2(clipLeft, capY0), ImVec2(clipRight, capY1), true);
			const float textX = std::round(capX0 + capSkew * 0.50f + (capBodyW - csz.x) * 0.5f);
			const float textY = std::round(capY0 + (capH - csz.y) * 0.5f);
			AddShadowText(v.dl, capFont, capSz, ImVec2(textX, textY),
				FadeColor(IM_COL32(245, 247, 252, 255), capAlpha),
				s4.cssMiiSpecialsMoveCaption.c_str(), nullptr, 220);
			v.dl->PopClipRect();
		}
	}

	void RenderBootJoinCurtain(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const float alpha = std::clamp(s4.bootJoinCurtainAlpha, 0.0f, 1.0f);
		if (alpha <= 0.005f)
			return;

		// Muted dark transition curtain suppressing rapid menu-zoom visuals during join-room.json CSS boot.
		const ImU32 matteCol = FadeColor(IM_COL32(10, 12, 17, 255), alpha);
		v.dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(v.winW, v.winH), matteCol);

		const std::string& lbl = s4.bootJoinCurtainLabel;
		if (!lbl.empty())
		{
			const float fs = std::clamp(v.smallSz * 0.96f, 12.0f, 34.0f);
			ImFont* const lblFont = v.pickGothic(fs);
			const ImVec2 tsz = lblFont->CalcTextSizeA(fs, FLT_MAX, 0.0f, lbl.c_str());
			const float tx = std::round(v.gx + v.gw - tsz.x - 28.0f * v.sc);
			const float ty = std::round(v.gy + v.gh - tsz.y - 24.0f * v.sc);
			const ImU32 txtCol = FadeColor(IM_COL32(203, 213, 225, 225), alpha);
			AddShadowText(v.dl, lblFont, fs, ImVec2(tx, ty), txtCol, lbl.c_str());
		}
	}

	void RenderStageSelectCursors(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		static std::array<Smash4Online::SssRemoteCursorDisplayState, 4> s_remoteDisplay{};
		const auto& cs = s4.sssCursors;
		if (!cs.active)
		{
			for (auto& d : s_remoteDisplay)
				d.Reset();
			return;
		}

		// Canonical Smash 4 Wii U port/team colors: 0=Red, 1=Blue, 2=Yellow, 3=Green.
		static constexpr ImU32 kPortColors[4] = {
			IM_COL32(0xE6, 0x39, 0x39, 255), // P1 / Red Team   #E63939
			IM_COL32(0x2B, 0x7C, 0xFF, 255), // P2 / Blue Team  #2B7CFF
			IM_COL32(0xF0, 0xB4, 0x29, 255), // P3 / Yellow     #F0B429
			IM_COL32(0x27, 0xAE, 0x60, 255), // P4 / Green Team #27AE60
		};
		static constexpr const char* kPortLabels[4] = { "P1", "P2", "P3", "P4" };

		// Brawl Online / P+ style cursor reticle with centered P1-P4 marker directly ON TOP of each cursor:
		// normalized scale across P1..P4, crisp dark outer contrast ring, port-colored in 1v1/FFA,
		// team-colored in 2v2 Teams, and strictly clamped within viewport margins so no reticle clips off-edge.
		const float rOuter = std::round(19.5f * v.sc);
		const float rInner = std::round(14.5f * v.sc);
		const float tickIn = std::round(15.5f * v.sc);
		const float tickOut = std::round(25.5f * v.sc);
		const float edgePad = std::round(28.0f * v.sc);

		const auto drawCenteredCursor = [&](float rawX, float rawY, int portSlot, bool isLocal, float alpha, bool isActiveTurnCursor) {
			const int p = std::clamp(portSlot, 0, 3);
			const int colIdx = Smash4Online::ResolveSssCursorColorIndex(p, cs.teamBattle, cs.slotTeamIds[p]);
			const float cx = std::round(std::clamp(rawX, v.gx + edgePad, v.gx + v.gw - edgePad));
			const float cy = std::round(std::clamp(rawY, v.gy + edgePad, v.gy + v.gh - edgePad));

			const ImU32 accentCol = FadeColor(kPortColors[colIdx], alpha);
			const ImU32 inkCol = FadeColor(IM_COL32(8, 10, 14, 240), alpha);
			const ImU32 whiteCol = FadeColor(IM_COL32(255, 255, 255, 235), alpha);
			const ImU32 discFill = FadeColor(IM_COL32(10, 12, 18, 210), alpha);

			// Active-turn halo during Ranked / Stage Strike so the acting player's cursor is immediately obvious.
			if (isActiveTurnCursor)
			{
				const ImU32 haloCol = FadeColor(IM_COL32(255, 210, 72, 200), alpha);
				v.dl->AddCircle(ImVec2(cx, cy), rOuter + std::round(4.5f * v.sc), haloCol, 32, std::max(2.0f, 2.8f * v.sc));
			}

			// 1. Smash 4-proportion crosshair ring + 4 cardinal ticks (uniform scale for P1..P4).
			const float ringInkW = std::max(4.0f, 5.8f * v.sc);
			const float ringColW = std::max(2.4f, 3.4f * v.sc);
			v.dl->AddCircle(ImVec2(cx, cy), rOuter, inkCol, 32, ringInkW);
			v.dl->AddCircle(ImVec2(cx, cy), rOuter, accentCol, 32, ringColW);
			v.dl->AddCircle(ImVec2(cx, cy), rInner, whiteCol, 28, std::max(1.0f, 1.3f * v.sc));

			const float tkDark = std::max(3.4f, 4.8f * v.sc);
			const float tkCol = std::max(1.8f, 2.6f * v.sc);
			const ImVec2 dirs[4] = { ImVec2(0.0f, -1.0f), ImVec2(0.0f, 1.0f), ImVec2(-1.0f, 0.0f), ImVec2(1.0f, 0.0f) };
			for (const ImVec2& d : dirs)
			{
				const ImVec2 p0(cx + d.x * tickIn, cy + d.y * tickIn);
				const ImVec2 p1(cx + d.x * tickOut, cy + d.y * tickOut);
				v.dl->AddLine(p0, p1, inkCol, tkDark);
				v.dl->AddLine(p0, p1, accentCol, tkCol);
			}

			// 2. Centered Brawl Online / P+ style P1-P4 medallion directly ON TOP of the reticle center.
			const char* lbl = kPortLabels[p];
			const float fontSz = std::clamp((isLocal ? 15.0f : 14.5f) * v.sc, 11.0f, 36.0f);
			ImFont* const cursorFont = v.pickFolk(fontSz);
			const ImVec2 tsz = cursorFont->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, lbl);
			const float discR = std::max(rInner - 1.5f * v.sc, std::round(std::max(tsz.x, tsz.y) * 0.56f));
			v.dl->AddCircleFilled(ImVec2(cx, cy), discR, discFill, 24);
			v.dl->AddCircle(ImVec2(cx, cy), discR, accentCol, 24, std::max(1.4f, 1.8f * v.sc));

			const float tx = std::round(cx - tsz.x * 0.5f);
			const float ty = std::round(cy - tsz.y * 0.5f);
			const float outOff = std::max(1.0f, std::round(1.2f * v.sc));
			v.dl->AddText(cursorFont, fontSz, ImVec2(tx - outOff, ty), inkCol, lbl);
			v.dl->AddText(cursorFont, fontSz, ImVec2(tx + outOff, ty), inkCol, lbl);
			v.dl->AddText(cursorFont, fontSz, ImVec2(tx, ty - outOff), inkCol, lbl);
			v.dl->AddText(cursorFont, fontSz, ImVec2(tx, ty + outOff), inkCol, lbl);
			v.dl->AddText(cursorFont, fontSz, ImVec2(tx, ty), whiteCol, lbl);
		};

		// 1. Layer REMOTE cursors behind the local cursor so players never confuse cursors.
		for (int s = 0; s < 4; ++s)
		{
			if (s == cs.localSlot)
			{
				s_remoteDisplay[s].Reset();
				continue;
			}
			const auto& rc = cs.remotes[s];
			if (!Smash4Online::StepRemoteSssCursor(
				    s_remoteDisplay[s],
				    rc.valid, rc.normX, rc.normY,
				    rc.page, cs.localPage,
				    rc.lastSeenMs, cs.nowMs))
			{
				continue;
			}
			const bool remoteIsActiveTurn = cs.rankedModal && !cs.isLocalTurn &&
				(cs.activeTurnSlot == s || (cs.activeTurnSlot < 0 && !cs.teamBattle));
			if (Smash4Online::ShouldRenderSssCursorReticle(cs.drawerOpen, cs.rankedModal, /*isLocal=*/false, remoteIsActiveTurn))
			{
				const float remoteAlpha = cs.rankedModal ? 1.0f : 0.92f;
				drawCenteredCursor(v.px(s_remoteDisplay[s].curX), v.py(s_remoteDisplay[s].curY), s, /*isLocal=*/false, remoteAlpha, remoteIsActiveTurn);
			}
		}

		// 2. Layer LOCAL cursor reticle + centered P1-P4 marker directly ON TOP of Smash 4's cursor.
		const bool localPosOk = cs.localValid &&
			std::isfinite(cs.localNormX) && std::isfinite(cs.localNormY) &&
			cs.localNormX >= 0.0f && cs.localNormX <= 1.0f &&
			cs.localNormY >= 0.0f && cs.localNormY <= 1.0f &&
			!(cs.localNormX == 0.0f && cs.localNormY == 0.0f);
		const bool localIsActiveTurn = cs.rankedModal && cs.isLocalTurn;
		if (localPosOk && Smash4Online::ShouldRenderSssCursorReticle(cs.drawerOpen, cs.rankedModal, /*isLocal=*/true, localIsActiveTurn))
		{
			drawCenteredCursor(v.px(cs.localNormX), v.py(cs.localNormY), cs.localSlot, /*isLocal=*/true, 1.0f, localIsActiveTurn);
		}
	}
} // namespace

void Render(const Smash4Online::OverlayHudState& s4, const Vector2f& windowSize, float fontSize)
{
	ForGloryOnline::OnlineChatUi::EnsureClipboardInstalled();
	Smash4Theme::RequestLoad();
	ImFont* baseFont = ImGui_GetFont(fontSize);
	if (!baseFont)
		return;

	ViewportCtx v;
	v.dl = ImGui::GetForegroundDrawList();
	v.winW = windowSize.x;
	v.winH = windowSize.y;
	v.gw = v.winW;
	v.gh = v.winW * (9.0f / 16.0f);
	if (v.gh > v.winH)
	{
		v.gh = v.winH;
		v.gw = v.winH * (16.0f / 9.0f);
	}
	v.gx = (v.winW - v.gw) * 0.5f;
	v.gy = (v.winH - v.gh) * 0.5f;
	v.sc = std::clamp(v.gh / 720.0f, 0.55f, 3.0f);
	v.isGc = s4.localPadIsGc;

	v.tinySz  = std::clamp(v.gh * 0.0175f, 11.0f, 38.0f);
	v.smallSz = std::clamp(v.gh * 0.0210f, 12.0f, 46.0f);
	v.medSz   = std::clamp(v.gh * 0.0255f, 14.0f, 56.0f);
	v.bigSz   = std::clamp(v.gh * 0.0340f, 18.0f, 74.0f);
	v.titleSz = std::clamp(v.gh * 0.0440f, 22.0f, 96.0f);

	const auto s4f = Smash4Theme::GetFonts();
	v.tiny     = s4f.small        ? s4f.small        : ImGui_GetFont(v.tinySz);
	v.small    = (s4f.small && v.smallSz <= 18.5f) ? s4f.small : (s4f.body ? s4f.body : ImGui_GetFont(v.smallSz));
	v.med      = s4f.body         ? s4f.body         : ImGui_GetFont(v.medSz);
	v.bigSmall = s4f.displaySmall ? s4f.displaySmall : ImGui_GetFont(v.medSz);
	v.big      = s4f.display      ? s4f.display      : ImGui_GetFont(v.bigSz);
	v.title    = s4f.display      ? s4f.display      : ImGui_GetFont(v.titleSz);
	v.icons    = s4f.icons;
	if (!v.tiny)     v.tiny     = baseFont;
	if (!v.small)    v.small    = baseFont;
	if (!v.med)      v.med      = baseFont;
	if (!v.big)      v.big      = baseFont;
	if (!v.bigSmall) v.bigSmall = v.big;
	if (!v.title)    v.title    = v.big;

	const float dpiScale = std::clamp(fontSize / 15.0f, 0.5f, 4.0f);

	ImGui::PushFont(v.med);

	// 1. Render top-left minimal Ping telemetry first so collapsed "> Chat (T)" docks beside it on
	//    one compact top-left line (exact BrawlOnline taskbar-chip layout).
	const float topLeftPingRightPx = RenderInMatchNetPill(v, s4, dpiScale);

	ImGui::PopFont();

	RenderInteractiveChat(v, s4, dpiScale, topLeftPingRightPx);

	// Allow Ctrl+C on Online CSS (outside Keypad & Chat typing) to copy the active Room Code
	// or own Connect Code with a brief confirmation toast.
	if (s4.onOnlineCss &&
	    s4.codePrompt == Smash4Online::CodePromptKind::None &&
	    !ForGloryOnline::OnlineChatUi::IsTyping())
	{
		const ImGuiIO& io = ImGui::GetIO();
		if ((io.KeyCtrl || io.KeySuper) && ImGui::IsKeyPressed(ImGuiKey_C, false))
		{
			if (s4.inRoomMode && !s4.roomSnapshot.code.empty())
			{
				ImGui::SetClipboardText(s4.roomSnapshot.code.c_str());
				const bool hideCode = s4.roomSnapshot.inviteOnly ||
					s4.roomSnapshot.visibility == BrawlOnlineCore::RoomVisibility::Invite;
				Smash4Online::SetRoomRulesToast(
					hideCode ? "Copied room code (Invite)" : ("Copied room code " + s4.roomSnapshot.code),
					2);
			}
			else if (!s4.inRoomMode && !s4.connectCode.empty())
			{
				ImGui::SetClipboardText(s4.connectCode.c_str());
				Smash4Online::SetRoomRulesToast("Copied connect code " + s4.connectCode, 2);
			}
		}
	}

	ImGui::PushFont(v.med);

	// 2. Mod-agnostic CSS header fallback (no-op on Vanilla), Direct scrim pill, room feedback & Hold-Z chrome
	RenderModSafeZoneHeader(v, s4);
	RenderDirectCssStatusPill(v, s4);
	RenderCssMiiSpecialsPill(v, s4);
	RenderRankedCharPickStatusStrip(v, s4);
	RenderRoomRulesToast(v, s4);
	RenderRoomKickBar(v, s4);
	RenderPairedHoldZPrompt(v, s4);
	RenderCssHoldZDisconnectHint(v, s4);

	// 3. Practice queue pill, BrawlOnline-style in-match HUD player names & bottom-right peer wait OSD
	RenderPracticeQueuePill(v, s4);
	RenderMatchHudPlayerNames(v, s4);
	RenderStageSelectCursors(v, s4);
	RenderNetworkNotices(v, s4);
	RenderPauseQuitHint(v, s4);
	RenderSlowPeerOsd(v, s4, dpiScale);
	const float reservedBrPx = RenderPeerWaitOsd(v, s4, dpiScale);
	g_lastBottomRightReservedHeightPx.store(reservedBrPx, std::memory_order_release);

	// 3. Room selection, code entry & minimal Ranked high-ping fallback
	switch (s4.codePrompt)
	{
	case Smash4Online::CodePromptKind::WithFriendsMenu:
		RenderWithFriendsModal(v, s4);
		break;
	case Smash4Online::CodePromptKind::DirectConnectCode:
	case Smash4Online::CodePromptKind::JoinRoomCode:
	case Smash4Online::CodePromptKind::RulesetCode:
		RenderKeypadModal(v, s4);
		break;
	case Smash4Online::CodePromptKind::RankedPingPopup:
		RenderRankedPingPopup(v, s4);
		break;
	default:
		break;
	}

	ImGui::PopFont();

	// 4. Compact BrawlOnline-restraint Replay Playback bar (active only during replay playback)
	Smash4ReplayOverlay::Render(windowSize, fontSize);

	// 5. Muted dark transition curtain during launcher join-room.json CSS boot (above menus until CSS settles)
	RenderBootJoinCurtain(v, s4);
	Smash4SpectateOverlay::RenderSpectateOverlay({ v.gx, v.gy, v.gw, v.gh, v.sc });
}

float GetBottomRightReservedHeightPx() noexcept
{
	return g_lastBottomRightReservedHeightPx.load(std::memory_order_acquire);
}

} // namespace Smash4OverlayUi
