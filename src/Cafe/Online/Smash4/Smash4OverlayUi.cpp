#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4ClipboardSanitizer.h"
#include "Cafe/Online/Smash4/Smash4ReplayOverlay.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Rollback/Rollback.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryInputDisplayUi.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

#include "gui/interface/WindowSystem.h"
#include "imgui/imgui_extension.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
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

	// Transient visual feedback timer for "[Copied!]" state on Room Code controls.
	std::chrono::steady_clock::time_point g_roomCodeCopiedUntil{};

	bool IsRoomCodeCopiedFlashActive() noexcept
	{
		return std::chrono::steady_clock::now() < g_roomCodeCopiedUntil;
	}

	Smash4Online::RoomCodeVisibility ToRoomCodeVisibility(BrawlOnlineCore::RoomVisibility vis) noexcept
	{
		switch (vis)
		{
		case BrawlOnlineCore::RoomVisibility::Friends: return Smash4Online::RoomCodeVisibility::Friends;
		case BrawlOnlineCore::RoomVisibility::Invite:  return Smash4Online::RoomCodeVisibility::Invite;
		case BrawlOnlineCore::RoomVisibility::Private: return Smash4Online::RoomCodeVisibility::Private;
		case BrawlOnlineCore::RoomVisibility::Public:
		default:                                       return Smash4Online::RoomCodeVisibility::Public;
		}
	}

	void TriggerCopyRoomCode(const Smash4Online::RoomCodeDisplayState& disp,
	                         bool inlineCopiedButtonVisible)
	{
		const auto plan = Smash4Online::ResolveRoomCodeCopyFeedback(disp, inlineCopiedButtonVisible);
		if (plan.shouldCopyClipboard)
		{
			const std::string clean = Smash4Online::SanitizeClipboardForPrompt(
				Smash4Online::ClipboardPromptKind::JoinRoomCode, disp.sanitizedCode);
			if (clean.empty())
				return;
			ImGui::SetClipboardText(clean.c_str());
			if (plan.activateInlineCopiedFlash)
				g_roomCodeCopiedUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1800);
		}
		if (plan.emitToast && !plan.toastText.empty())
			Smash4Online::SetRoomRulesToast(plan.toastText, 2);
	}

	void TriggerToggleHideRoomCode()
	{
		const bool nowHidden = Smash4Online::ToggleRoomCodeHidden();
		Smash4Online::SetRoomRulesToast(nowHidden ? "Room code hidden" : "Room code visible", 2);
	}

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
			s_fi.typingSignalFn = [](bool typing) { Smash4Online::NotifyChatTyping(typing); };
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
		s_fi.isSpectate = s4.chatIsSpectate && Smash4Spectate::IsStandaloneCliMode();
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
			mixStr(m.staffBadge);
			mixU64((m.isMe ? 1u : 0u) | (m.hasKey ? 2u : 0u) | (m.hidden ? 4u : 0u) |
			       (m.typing ? 8u : 0u) |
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
				dst.typing = m.typing;
				dst.color = m.color;
				dst.staffBadge = m.staffBadge;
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
				dst.staffBadge = ln.staffBadge;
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
		const auto pillCopy = Smash4Online::ResolveWaitingRoomPillCopy(
			s4.inRoomMode,
			s4.modeLabel,
			s4.statusLine,
			s4.roomSnapshot.inRoom ? std::string_view(s4.roomSnapshot.code) : std::string_view{},
			static_cast<uint8_t>(ToRoomCodeVisibility(s4.roomSnapshot.visibility)),
			s4.roomSnapshot.inviteOnly,
			s4.hideRoomCode);
		const bool copiedFlash = IsRoomCodeCopiedFlashActive();
		const auto roomDisp = Smash4Online::ResolveRoomCodeDisplayState(
			Smash4Online::RoomCodeSurface::WaitingRoom,
			s4.inRoomMode,
			s4.roomSnapshot.inRoom,
			s4.inPracticeQueue,
			s4.state == Smash4Online::State::InMatchRollback || s4.roomWatchActive,
			false,
			s4.roomSnapshot.code,
			ToRoomCodeVisibility(s4.roomSnapshot.visibility),
			s4.roomSnapshot.inviteOnly,
			s4.hideRoomCode,
			copiedFlash);
		const std::string& modeLbl = pillCopy.modeLabel;
		const std::string& statusLbl = pillCopy.statusLine;
		const char* cancelTail = pillCopy.cancelTail;
		const bool isUnranked = !pillCopy.isRoomPill && (modeLbl.find("UNRANKED") != std::string::npos || modeLbl.find("Unranked") != std::string::npos);
		const bool isRanked = !pillCopy.isRoomPill && !isUnranked && (modeLbl.find("RANKED") != std::string::npos || modeLbl.find("Ranked") != std::string::npos);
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
		const float actionSz = std::max(11.0f, sz * 0.84f);
		ImFont* const modeFont = v.pickFolk(modeSz);
		ImFont* const statusFont = v.pickGothic(sz);
		ImFont* const cancelFont = v.pickGothic(sz);
		ImFont* const actionFont = v.pickGothic(actionSz);
		ImFont* const startCapFont = v.pickGothic(CalcStartCapFontSize(bSz));
		const float divGap = std::round(13.0f * v.sc);
		const float divThick = std::max(2.0f, std::round(1.5f * v.sc));
		const float sepW = divGap * 2.0f + divThick;
		// Optical right-bearing compensation on bold Folk uppercase digits ("1V1") so Divider 1 sits visually centered.
		const float wMode = std::max(1.0f, std::round(modeFont->CalcTextSizeA(modeSz, FLT_MAX, 0.0f, modeLbl.c_str()).x - (pillCopy.isRoomPill ? 0.0f : 3.0f * v.sc)));
		const bool showCodeSeg = pillCopy.hasRoomCodeSegment && !pillCopy.roomCodeSegment.empty();
		const float actionPadX = std::round(8.0f * v.sc);
		const float actionGap = std::round(5.0f * v.sc);
		const float codeToActionGap = std::round(8.0f * v.sc);
		const float copyFixedW = std::round(std::max(
			actionFont->CalcTextSizeA(actionSz, FLT_MAX, 0.0f, "Copy").x,
			actionFont->CalcTextSizeA(actionSz, FLT_MAX, 0.0f, "Copied!").x) + actionPadX * 2.0f);
		const float hideFixedW = std::round(std::max(
			actionFont->CalcTextSizeA(actionSz, FLT_MAX, 0.0f, "Hide").x,
			actionFont->CalcTextSizeA(actionSz, FLT_MAX, 0.0f, "Show").x) + actionPadX * 2.0f);
		const float wCodeText = showCodeSeg
			? std::round(modeFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, pillCopy.roomCodeSegment.c_str()).x)
			: 0.0f;
		const float wCodeActions = (showCodeSeg && pillCopy.canCopyRoomCode)
			? (codeToActionGap + copyFixedW + actionGap + hideFixedW)
			: 0.0f;
		const float wCodeBlock = showCodeSeg ? (sepW + wCodeText + wCodeActions) : 0.0f;
		const float wStatus = std::round(statusFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, statusLbl.c_str()).x);
		const float wHold = std::round(cancelFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, cancelVerb).x);
		const float badgeGap = std::round(2.5f * v.sc);
		const float wBtn = CalcButtonBadgeWidth(startCapFont, v.icons, bSz, cancelBtn, v.isGc);
		const float wTail = std::round(cancelFont->CalcTextSizeA(sz, FLT_MAX, 0.0f, cancelTail).x);
		const float padX = std::round(18.0f * v.sc);
		const float pillW = std::round(wMode + wCodeBlock + sepW + wStatus + sepW + wHold + badgeGap + wBtn + badgeGap + wTail + padX * 2.0f);
		const auto bannerBand = Smash4Online::ComputeWaitingRoomBannerVerticalBand(
			true, v.gy, v.gh, v.sc, v.smallSz);
		const float badgeH = std::ceil(bSz * 1.32f);
		const float pillH = bannerBand.height;
		const float px0 = std::round(v.px(0.50f) - pillW * 0.5f);
		const float py0 = bannerBand.topY;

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
		if (showCodeSeg)
		{
			const float divCodeX = std::round(tx + divGap);
			v.dl->AddRectFilled(ImVec2(divCodeX, divY0), ImVec2(divCodeX + divThick, divY0 + divH), sepCol);
			tx += sepW;

			const bool allowMouse = !ForGloryOnline::OnlineChatUi::IsTyping() &&
				!s4.quickChatOpen &&
				s4.codePrompt == Smash4Online::CodePromptKind::None;
			const ImVec2 mp = ImGui::GetMousePos();
			const float actH = std::round(std::min(pillH - 12.0f * v.sc, actionSz + 8.0f * v.sc));
			const float actY0 = std::round(rowCenterY - actH * 0.5f);
			const float actRad = actH * 0.5f;
			const Smash4Online::RoomCodeRect codeRect{ tx - 4.0f * v.sc, actY0, tx + wCodeText + 4.0f * v.sc, actY0 + actH };
			const bool codeHovered = allowMouse && pillCopy.canCopyRoomCode && codeRect.Contains(mp.x, mp.y, 1.5f * v.sc);

			const ImU32 codeCol = pillCopy.isInviteOnly
				? pal.textSecondary
				: (codeHovered ? pal.accentGold : IM_COL32(255, 255, 255, 255));
			AddShadowText(v.dl, modeFont, sz, ImVec2(tx, ty), codeCol, pillCopy.roomCodeSegment.c_str(), nullptr, 225);
			tx += wCodeText;

			if (pillCopy.canCopyRoomCode)
			{
				tx += codeToActionGap;
				const Smash4Online::RoomCodeRect copyRect{ tx, actY0, tx + copyFixedW, actY0 + actH };
				const bool copyHov = allowMouse && (copyRect.Contains(mp.x, mp.y, 1.5f * v.sc) || codeHovered);
				const ImU32 copyFill = copiedFlash
					? MixColor(pal.accentUnranked, pal.cardRowSel, 0.45f)
					: (copyHov ? pal.cardRowSel : pal.cardRowIdle);
				const ImU32 copyRim = copiedFlash
					? pal.accentUnranked
					: (copyHov ? pal.accentGold : IM_COL32(212, 218, 230, 110));
				v.dl->AddRectFilled(ImVec2(copyRect.x0, copyRect.y0), ImVec2(copyRect.x1, copyRect.y1), copyFill, actRad);
				v.dl->AddRect(ImVec2(copyRect.x0, copyRect.y0), ImVec2(copyRect.x1, copyRect.y1), copyRim, actRad, 0, 1.0f);
				const char* copyLbl = copiedFlash ? "Copied!" : "Copy";
				const ImVec2 csz = actionFont->CalcTextSizeA(actionSz, FLT_MAX, 0.0f, copyLbl);
				AddShadowText(v.dl, actionFont, actionSz,
					ImVec2(std::round(copyRect.x0 + (copyFixedW - csz.x) * 0.5f), std::round(actY0 + (actH - csz.y) * 0.5f)),
					IM_COL32(248, 250, 255, 255), copyLbl, nullptr, 210);
				if (allowMouse && (copyRect.Contains(mp.x, mp.y, 1.5f * v.sc) || codeHovered) &&
				    ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					TriggerCopyRoomCode(roomDisp, /*inlineCopiedButtonVisible=*/true);
				}

				tx += copyFixedW + actionGap;
				const Smash4Online::RoomCodeRect hideRect{ tx, actY0, tx + hideFixedW, actY0 + actH };
				const bool hideHov = allowMouse && hideRect.Contains(mp.x, mp.y, 1.5f * v.sc);
				const ImU32 hideFill = hideHov ? pal.cardRowSel : pal.cardRowIdle;
				const ImU32 hideRim = hideHov
					? pal.accentGold
					: (pillCopy.roomCodeHidden ? FadeColor(pal.accentGold, 0.72f) : IM_COL32(212, 218, 230, 110));
				v.dl->AddRectFilled(ImVec2(hideRect.x0, hideRect.y0), ImVec2(hideRect.x1, hideRect.y1), hideFill, actRad);
				v.dl->AddRect(ImVec2(hideRect.x0, hideRect.y0), ImVec2(hideRect.x1, hideRect.y1), hideRim, actRad, 0, 1.0f);
				const char* hideLbl = pillCopy.roomCodeHidden ? "Show" : "Hide";
				const ImVec2 hsz = actionFont->CalcTextSizeA(actionSz, FLT_MAX, 0.0f, hideLbl);
				AddShadowText(v.dl, actionFont, actionSz,
					ImVec2(std::round(hideRect.x0 + (hideFixedW - hsz.x) * 0.5f), std::round(actY0 + (actH - hsz.y) * 0.5f)),
					IM_COL32(240, 244, 252, 255), hideLbl, nullptr, 210);
				if (hideHov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					TriggerToggleHideRoomCode();
				}
				tx += hideFixedW;
			}
		}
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
		AddShadowText(v.dl, cancelFont, sz, ImVec2(tx, ty), cancelTxtCol, cancelTail, nullptr, 220);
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

	// Whisper-quiet BrawlOnline-parity top-left "Clip Saved" OSD toast (cyan text + soft shadow,
	// smooth fade-out, zero colored bars, zero bloated card boxes, zero GPU-thread mutexes).
	void RenderClipSavedOsd(const ViewportCtx& v, float dpiScale, float topLeftPingRightPx)
	{
		const int64_t remMs = Smash4Online::GetClipSavedToastRemainingMs();
		if (remMs <= 0)
			return;
		const float alpha = (remMs < 450) ? std::clamp(static_cast<float>(remMs) / 450.0f, 0.0f, 1.0f) : 1.0f;
		const uint8_t a = static_cast<uint8_t>(std::lround(alpha * 255.0f));
		if (a == 0u)
			return;
		const float sc = std::clamp(dpiScale, 0.75f, 3.0f);
		const float sz = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(v.gh, sc, 100);
		ImFont* const font = v.pickGothic(sz);
		const float padEdge = std::round(8.0f * sc);
		const float pillH = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(v.gh, sc);
		const float x = (topLeftPingRightPx > 0.0f)
			? std::round(topLeftPingRightPx + 12.0f * sc)
			: std::round(v.gx + padEdge);
		const float y = std::round(v.gy + padEdge + (pillH - sz) * 0.5f);
		AddShadowText(v.dl, font, sz, ImVec2(x, y), IM_COL32(104, 232, 255, a), "Clip Saved");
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

		const bool inMatchOrWatch = (s4.state == Smash4Online::State::InMatchRollback) || s4.roomWatchActive;
		const bool modalOrChatOpen = (s4.codePrompt != Smash4Online::CodePromptKind::None) ||
			s4.quickChatOpen || ForGloryOnline::OnlineChatUi::IsTyping();
		const auto roomDisp = Smash4Online::ResolveRoomCodeDisplayState(
			Smash4Online::RoomCodeSurface::CssHeader,
			s4.inRoomMode,
			s4.roomSnapshot.inRoom,
			s4.onOnlineCss,
			inMatchOrWatch,
			/*modalOrChatBlocking=*/false,
			s4.roomSnapshot.code,
			ToRoomCodeVisibility(s4.roomSnapshot.visibility),
			s4.roomSnapshot.inviteOnly,
			s4.hideRoomCode,
			IsRoomCodeCopiedFlashActive());
		const bool showIntegratedRoomActions = roomDisp.visible && !roomDisp.isInviteOnly && roomDisp.canCopy;
		const bool allowMouse = !modalOrChatOpen;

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
			const float contentX1 = bx1 - padR - badgeW;
			const float contentW = std::max(40.0f, contentX1 - contentX0);

			v.dl->PushClipRect(ImVec2(contentX0, by0), ImVec2(bx1 - padR, by0 + bh), true);
			float l1Sz = std::clamp(bh * 0.28f, 12.0f, v.smallSz * 0.90f);
			ImFont* l1Font = v.pickGothic(l1Sz);
			const ImVec2 l1Raw = l1Font->CalcTextSizeA(l1Sz, FLT_MAX, 0.0f, s4.cssHeaderLine1.c_str());

			float l2Sz = std::clamp(bh * 0.42f, 14.0f, v.medSz);
			ImFont* l2Font = v.pickFolk(l2Sz);
			const ImVec2 l2Raw = l2Font->CalcTextSizeA(l2Sz, FLT_MAX, 0.0f, s4.cssHeaderLine2.c_str());
			if (l2Raw.x > contentW && l2Raw.x > 1.0f)
			{
				l2Sz = std::max(11.0f, l2Sz * (contentW / l2Raw.x));
				l2Font = v.pickFolk(l2Sz);
			}
			const ImVec2 l2SzPx = l2Font->CalcTextSizeA(l2Sz, FLT_MAX, 0.0f, s4.cssHeaderLine2.c_str());

			if (showIntegratedRoomActions && !s4.cssHeaderLine1.empty())
			{
				const float estLine1H = std::max(l1Raw.y, std::round(15.0f * v.sc));
				const float rowGap = 2.0f * v.sc;
				const float totalH = estLine1H + l2SzPx.y + rowGap;
				const float yStart = std::round(by0 + (bh - totalH) * 0.5f);

				const Smash4Online::RoomCodeRect plateRect{ bx0, by0, bx1, by0 + bh };
				const auto btnLay = Smash4Online::ComputeTopRightSafeZoneRoomCodeLayout(
					true,
					roomDisp.isInviteOnly,
					l1Raw.x,
					plateRect,
					contentX0,
					contentX1,
					yStart,
					yStart + estLine1H,
					v.sc);

				if (btnLay.visible)
				{
					const float codeAvailW = std::max(28.0f, btnLay.codeHitRect.Width());
					if (l1Raw.x > codeAvailW && l1Raw.x > 1.0f)
					{
						l1Sz = std::max(10.0f, l1Sz * (codeAvailW / l1Raw.x));
						l1Font = v.pickGothic(l1Sz);
					}
					const ImVec2 l1SzPx = l1Font->CalcTextSizeA(l1Sz, FLT_MAX, 0.0f, s4.cssHeaderLine1.c_str());

					const ImVec2 mp = ImGui::GetMousePos();
					const bool codeHov = allowMouse && btnLay.codeHitRect.Contains(mp.x, mp.y, 1.5f * v.sc);
					const bool copyHov = allowMouse && btnLay.copyBtnRect.Contains(mp.x, mp.y, 1.5f * v.sc);
					const bool hideHov = allowMouse && btnLay.hideBtnRect.Contains(mp.x, mp.y, 1.5f * v.sc);
					const bool copyTriggerHov = codeHov || copyHov;

					const ImU32 l1Col = copyTriggerHov ? pal.accentGold : IM_COL32(236, 241, 250, 255);
					const float textY = std::round(btnLay.codeHitRect.y0 + (btnLay.codeHitRect.Height() - l1SzPx.y) * 0.5f);
					AddShadowText(v.dl, l1Font, l1Sz, ImVec2(std::round(btnLay.codeHitRect.x0), textY),
						l1Col, s4.cssHeaderLine1.c_str(), nullptr, 225);

					// Compact semicircular stadium [Copy]/[Copied!] and [Hide]/[Show] pills inside the plate.
					const float btnSz = std::clamp(btnLay.copyBtnRect.Height() * 0.60f, 10.0f, v.tinySz * 0.84f);
					ImFont* const btnFont = v.pickGothic(btnSz);
					{
						const auto& r = btnLay.copyBtnRect;
						const float rad = r.Height() * 0.5f;
						const ImU32 fill = roomDisp.copiedFlashActive
							? MixColor(pal.accentUnranked, pal.cardRowSel, 0.45f)
							: (copyTriggerHov ? pal.cardRowSel : pal.cardRowIdle);
						const ImU32 rim = roomDisp.copiedFlashActive
							? pal.accentUnranked
							: (copyTriggerHov ? pal.accentGold : IM_COL32(212, 218, 230, 118));
						v.dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), fill, rad);
						v.dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), rim, rad, 0, 1.0f);
						const ImVec2 tsz = btnFont->CalcTextSizeA(btnSz, FLT_MAX, 0.0f, roomDisp.copyButtonLabel.c_str());
						AddShadowText(v.dl, btnFont, btnSz,
							ImVec2(std::round(r.x0 + (r.Width() - tsz.x) * 0.5f), std::round(r.y0 + (r.Height() - tsz.y) * 0.5f)),
							IM_COL32(250, 252, 255, 255), roomDisp.copyButtonLabel.c_str(), nullptr, 210);
					}
					{
						const auto& r = btnLay.hideBtnRect;
						const float rad = r.Height() * 0.5f;
						const ImU32 fill = hideHov ? pal.cardRowSel : pal.cardRowIdle;
						const ImU32 rim = hideHov
							? pal.accentGold
							: (roomDisp.hidden ? FadeColor(pal.accentGold, 0.72f) : IM_COL32(212, 218, 230, 118));
						v.dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), fill, rad);
						v.dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), rim, rad, 0, 1.0f);
						const ImVec2 tsz = btnFont->CalcTextSizeA(btnSz, FLT_MAX, 0.0f, roomDisp.hideButtonLabel.c_str());
						AddShadowText(v.dl, btnFont, btnSz,
							ImVec2(std::round(r.x0 + (r.Width() - tsz.x) * 0.5f), std::round(r.y0 + (r.Height() - tsz.y) * 0.5f)),
							IM_COL32(240, 244, 252, 255), roomDisp.hideButtonLabel.c_str(), nullptr, 210);
					}

					if (!s4.cssHeaderLine2.empty())
					{
						const float x2 = std::round(contentX0 + std::max(0.0f, (contentW - l2SzPx.x) * 0.5f));
						const float y2 = std::round(btnLay.codeHitRect.y1 + rowGap);
						AddShadowText(v.dl, l2Font, l2Sz, ImVec2(x2, y2), IM_COL32(255, 255, 255, 255), s4.cssHeaderLine2.c_str());
					}

					if (allowMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					{
						if (hideHov)
							TriggerToggleHideRoomCode();
						else if (copyTriggerHov)
							TriggerCopyRoomCode(roomDisp, /*inlineCopiedButtonVisible=*/true);
					}
				}
				else
				{
					// Fallback centered 2-line layout if plate is unexpectedly narrow.
					if (l1Raw.x > contentW && l1Raw.x > 1.0f)
					{
						l1Sz = std::max(10.0f, l1Sz * (contentW / l1Raw.x));
						l1Font = v.pickGothic(l1Sz);
					}
					const ImVec2 l1SzPx = l1Font->CalcTextSizeA(l1Sz, FLT_MAX, 0.0f, s4.cssHeaderLine1.c_str());
					const float x1 = std::round(contentX0 + std::max(0.0f, (contentW - l1SzPx.x) * 0.5f));
					AddShadowText(v.dl, l1Font, l1Sz, ImVec2(x1, yStart), IM_COL32(230, 236, 246, 255), s4.cssHeaderLine1.c_str());
					if (!s4.cssHeaderLine2.empty())
					{
						const float x2 = std::round(contentX0 + std::max(0.0f, (contentW - l2SzPx.x) * 0.5f));
						AddShadowText(v.dl, l2Font, l2Sz, ImVec2(x2, yStart + l1SzPx.y + 1.0f * v.sc), IM_COL32(255, 255, 255, 255), s4.cssHeaderLine2.c_str());
					}
				}
			}
			else
			{
				if (l1Raw.x > contentW && l1Raw.x > 1.0f)
				{
					l1Sz = std::max(10.0f, l1Sz * (contentW / l1Raw.x));
					l1Font = v.pickGothic(l1Sz);
				}
				const ImVec2 l1SzPx = l1Font->CalcTextSizeA(l1Sz, FLT_MAX, 0.0f, s4.cssHeaderLine1.c_str());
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

		float cursorX = tx + tPx.x + 12.0f * v.sc;
		if (showIntegratedRoomActions)
		{
			const float actH = std::max(15.0f, std::round(th - 8.0f * v.sc));
			const float actY0 = std::round(ty0 + (th - actH) * 0.5f);
			const float copyW = std::round(48.0f * v.sc);
			const float hideW = std::round(38.0f * v.sc);
			const float actGap = std::round(5.0f * v.sc);
			const float btnSz = std::clamp(actH * 0.62f, 10.0f, v.tinySz * 0.86f);
			ImFont* const btnFont = v.pickGothic(btnSz);
			const ImVec2 mp = ImGui::GetMousePos();

			const Smash4Online::RoomCodeRect copyR{ cursorX, actY0, cursorX + copyW, actY0 + actH };
			const Smash4Online::RoomCodeRect hideR{ copyR.x1 + actGap, actY0, copyR.x1 + actGap + hideW, actY0 + actH };
			const bool copyHov = allowMouse && copyR.Contains(mp.x, mp.y, 1.5f * v.sc);
			const bool hideHov = allowMouse && hideR.Contains(mp.x, mp.y, 1.5f * v.sc);

			{
				const float rad = copyR.Height() * 0.5f;
				const ImU32 fill = roomDisp.copiedFlashActive
					? MixColor(pal.accentUnranked, pal.cardRowSel, 0.45f)
					: (copyHov ? pal.cardRowSel : pal.cardRowIdle);
				const ImU32 rim = roomDisp.copiedFlashActive
					? pal.accentUnranked
					: (copyHov ? pal.accentGold : IM_COL32(212, 218, 230, 118));
				v.dl->AddRectFilled(ImVec2(copyR.x0, copyR.y0), ImVec2(copyR.x1, copyR.y1), fill, rad);
				v.dl->AddRect(ImVec2(copyR.x0, copyR.y0), ImVec2(copyR.x1, copyR.y1), rim, rad, 0, 1.0f);
				const ImVec2 bsz = btnFont->CalcTextSizeA(btnSz, FLT_MAX, 0.0f, roomDisp.copyButtonLabel.c_str());
				AddShadowText(v.dl, btnFont, btnSz,
					ImVec2(std::round(copyR.x0 + (copyR.Width() - bsz.x) * 0.5f), std::round(copyR.y0 + (copyR.Height() - bsz.y) * 0.5f)),
					IM_COL32(250, 252, 255, 255), roomDisp.copyButtonLabel.c_str(), nullptr, 210);
			}
			{
				const float rad = hideR.Height() * 0.5f;
				const ImU32 fill = hideHov ? pal.cardRowSel : pal.cardRowIdle;
				const ImU32 rim = hideHov
					? pal.accentGold
					: (roomDisp.hidden ? FadeColor(pal.accentGold, 0.72f) : IM_COL32(212, 218, 230, 118));
				v.dl->AddRectFilled(ImVec2(hideR.x0, hideR.y0), ImVec2(hideR.x1, hideR.y1), fill, rad);
				v.dl->AddRect(ImVec2(hideR.x0, hideR.y0), ImVec2(hideR.x1, hideR.y1), rim, rad, 0, 1.0f);
				const ImVec2 bsz = btnFont->CalcTextSizeA(btnSz, FLT_MAX, 0.0f, roomDisp.hideButtonLabel.c_str());
				AddShadowText(v.dl, btnFont, btnSz,
					ImVec2(std::round(hideR.x0 + (hideR.Width() - bsz.x) * 0.5f), std::round(hideR.y0 + (hideR.Height() - bsz.y) * 0.5f)),
					IM_COL32(240, 244, 252, 255), roomDisp.hideButtonLabel.c_str(), nullptr, 210);
			}

			if (allowMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
			{
				if (hideHov)
					TriggerToggleHideRoomCode();
				else if (copyHov)
					TriggerCopyRoomCode(roomDisp, /*inlineCopiedButtonVisible=*/true);
			}
			cursorX = hideR.x1 + 14.0f * v.sc;
		}

		if (s4.cssHeaderCanCycleVis)
		{
			const float badgeSz = tSz * 0.85f;
			ImFont* const badgeFont = v.pickGothic(badgeSz);
			const float badgeH = std::ceil(badgeSz * 1.32f);
			const float cx = cursorX;
			const float cy = std::round(ty0 + (th - badgeH) * 0.5f);
			const float bw = DrawButtonBadge(v.dl, badgeFont, v.icons, badgeSz, ImVec2(cx, cy), "L", pal.cardRowSel, pal.textPrimary, v.isGc);
			AddShadowText(v.dl, badgeFont, badgeSz, ImVec2(cx + bw + 5.0f * v.sc, std::round(ty0 + (th - badgeSz) * 0.5f)),
				pal.textSecondary, "Visibility");
		}
	}

	// Screen-specific Smash 4 Wii U Room Code bar renderer:
	//   - Vanilla Room CSS: 45.0 deg parallel `/` ribbon docked flush to the top viewport edge.
	//   - Room Rules: 36.9 deg (3:4) `/` left slant extending flush past the right viewport edge
	//     with bold #0A0B0E Rules frame weight matching the native `Default` bar directly below.
	void RenderRoomCodeChip(const ViewportCtx& v,
	                        const Smash4Online::RoomCodeDisplayState& disp,
	                        const Smash4Online::RoomCodeChipLayout& lay,
	                        bool allowMouse,
	                        bool showHoverShortcutHintBelow)
	{
		if (!disp.visible || !lay.visible || lay.chipRect.Empty())
			return;

		const auto& pal = Pal();
		const ImU32 frameBlack = IM_COL32(10, 11, 14, 255);
		const ImU32 chipFill = lay.bleedRightEdge
			? IM_COL32(14, 16, 22, 248)
			: IM_COL32(18, 21, 30, 244);
		const float x0 = lay.chipRect.x0;
		const float y0 = lay.chipRect.y0;
		const float x1 = lay.chipRect.x1;
		const float y1 = lay.chipRect.y1;
		const float bh = lay.chipRect.Height();
		const float slashDx = lay.slashDx;
		const float rightSlashDx = lay.rightSlashDx;

		const bool clipToViewport = lay.bleedRightEdge || lay.dockTopEdge;
		if (clipToViewport)
			v.dl->PushClipRect(ImVec2(v.gx, v.gy), ImVec2(v.gx + v.gw, v.gy + v.gh), true);

		// When docking flush to the top viewport edge, lift the top segment just past v.gy
		// along the exact slant ratio so the clipped top stroke never floats below y=0.
		const float topLift = lay.dockTopEdge ? std::round(2.5f * v.sc) : 0.0f;
		const float topShiftL = topLift * lay.leftSlashRatio;
		const float topShiftR = (rightSlashDx > 0.0f) ? (topLift * lay.leftSlashRatio) : 0.0f;

		ImVec2 poly[4] = {
			ImVec2(x0 + slashDx + topShiftL, y0 - topLift),
			ImVec2(x1 + topShiftR,           y0 - topLift),
			ImVec2(x1 - rightSlashDx,        y1),
			ImVec2(x0,                       y1),
		};
		v.dl->AddConvexPolyFilled(poly, 4, chipFill);
		if (!lay.dockTopEdge)
		{
			v.dl->AddLine(ImVec2(poly[0].x + 1.0f, poly[0].y + 1.0f),
				ImVec2(poly[1].x - 1.0f, poly[1].y + 1.0f), pal.cardBorder, 1.0f);
		}
		const float borderThick = lay.bleedRightEdge
			? std::max(2.0f, 2.8f * v.sc)
			: std::max(1.5f, 2.0f * v.sc);
		v.dl->AddPolyline(poly, 4, frameBlack, ImDrawFlags_Closed, borderThick);

		if (disp.isInviteOnly)
		{
			const float invSz = std::clamp(bh * 0.52f, 11.0f, v.smallSz * 0.88f);
			ImFont* const invFont = v.pickGothic(invSz);
			const ImVec2 isz = invFont->CalcTextSizeA(invSz, FLT_MAX, 0.0f, disp.displayCode.c_str());
			const float visX0 = x0 + slashDx;
			const float visX1 = lay.bleedRightEdge
				? (std::min(x1, v.gx + v.gw) - 18.0f * v.sc)
				: (x1 - rightSlashDx);
			const float ix = std::round(visX0 + std::max(0.0f, (visX1 - visX0 - isz.x) * 0.5f));
			const float iy = std::round(y0 + (bh - isz.y) * 0.5f);
			AddShadowText(v.dl, invFont, invSz, ImVec2(ix, iy), pal.textSecondary, disp.displayCode.c_str(), nullptr, 220);
			if (clipToViewport)
				v.dl->PopClipRect();
			return;
		}

		const ImVec2 mp = ImGui::GetMousePos();
		const bool codeHov = allowMouse && lay.codeHitRect.Contains(mp.x, mp.y, 1.5f * v.sc);
		const bool copyHov = allowMouse && lay.copyBtnRect.Contains(mp.x, mp.y, 1.5f * v.sc);
		const bool hideHov = allowMouse && lay.hideBtnRect.Contains(mp.x, mp.y, 1.5f * v.sc);
		const bool copyTriggerHov = codeHov || copyHov;

		const bool compactTop = lay.dockTopEdge || (bh <= 28.0f * std::max(0.75f, v.sc / 1.5f));
		const float textCenterBiasY = lay.dockTopEdge ? -0.5f : 0.0f;

		// Left side: muted "CODE" label + bold room code ("KFQB7X" or "******").
		const float lblSz = compactTop
			? std::clamp(bh * 0.48f, 9.5f, v.tinySz * 0.84f)
			: std::clamp(bh * 0.44f, 10.0f, v.tinySz * 0.92f);
		const float codeSz = compactTop
			? std::clamp(bh * 0.64f, 11.0f, v.smallSz * 0.88f)
			: std::clamp(bh * 0.58f, 12.0f, v.smallSz * 0.98f);
		ImFont* const lblFont = v.pickGothic(lblSz);
		ImFont* const codeFont = v.pickFolk(codeSz);
		const ImVec2 lsz = lblFont->CalcTextSizeA(lblSz, FLT_MAX, 0.0f, "CODE");
		const float codeTextX = std::round(lay.codeHitRect.x0 + 2.0f * v.sc);
		const float lblY = std::round(y0 + (bh - lsz.y) * 0.5f + 0.5f + textCenterBiasY);
		AddShadowText(v.dl, lblFont, lblSz, ImVec2(codeTextX, lblY), pal.textSecondary, "CODE", nullptr, 210);

		const float valX = std::round(codeTextX + lsz.x + (compactTop ? 6.0f : 7.0f) * v.sc);
		const float valAvailW = std::max(24.0f, lay.codeHitRect.x1 - valX);
		float fittedCodeSz = codeSz;
		ImFont* fittedCodeFont = codeFont;
		ImVec2 csz = fittedCodeFont->CalcTextSizeA(fittedCodeSz, FLT_MAX, 0.0f, disp.displayCode.c_str());
		if (csz.x > valAvailW && csz.x > 1.0f)
		{
			fittedCodeSz = std::max(10.0f, fittedCodeSz * (valAvailW / csz.x));
			fittedCodeFont = v.pickFolk(fittedCodeSz);
			csz = fittedCodeFont->CalcTextSizeA(fittedCodeSz, FLT_MAX, 0.0f, disp.displayCode.c_str());
		}
		const float valY = std::round(y0 + (bh - csz.y) * 0.5f + textCenterBiasY);
		const ImU32 valCol = copyTriggerHov ? pal.accentGold : IM_COL32(255, 255, 255, 255);
		AddShadowText(v.dl, fittedCodeFont, fittedCodeSz, ImVec2(valX, valY), valCol, disp.displayCode.c_str(), nullptr, 230);

		// Semicircular stadium [Copy] / [Copied!] button.
		const float btnSz = compactTop
			? std::clamp(lay.copyBtnRect.Height() * 0.66f, 9.5f, v.tinySz * 0.84f)
			: std::clamp(lay.copyBtnRect.Height() * 0.62f, 10.0f, v.tinySz * 0.92f);
		ImFont* const btnFont = v.pickGothic(btnSz);
		{
			const auto& r = lay.copyBtnRect;
			const float rad = r.Height() * 0.5f;
			const ImU32 fill = disp.copiedFlashActive
				? MixColor(pal.accentUnranked, pal.cardRowSel, 0.45f)
				: (copyTriggerHov ? pal.cardRowSel : pal.cardRowIdle);
			const ImU32 rim = disp.copiedFlashActive
				? pal.accentUnranked
				: (copyTriggerHov ? pal.accentGold : IM_COL32(212, 218, 230, 118));
			v.dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), fill, rad);
			v.dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), rim, rad, 0, 1.0f);
			const ImVec2 tsz = btnFont->CalcTextSizeA(btnSz, FLT_MAX, 0.0f, disp.copyButtonLabel.c_str());
			AddShadowText(v.dl, btnFont, btnSz,
				ImVec2(std::round(r.x0 + (r.Width() - tsz.x) * 0.5f), std::round(r.y0 + (r.Height() - tsz.y) * 0.5f)),
				IM_COL32(250, 252, 255, 255), disp.copyButtonLabel.c_str(), nullptr, 210);
		}

		// Semicircular stadium [Hide] / [Show] button.
		{
			const auto& r = lay.hideBtnRect;
			const float rad = r.Height() * 0.5f;
			const ImU32 fill = hideHov ? pal.cardRowSel : pal.cardRowIdle;
			const ImU32 rim = hideHov
				? pal.accentGold
				: (disp.hidden ? FadeColor(pal.accentGold, 0.72f) : IM_COL32(212, 218, 230, 118));
			v.dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), fill, rad);
			v.dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), rim, rad, 0, 1.0f);
			const ImVec2 tsz = btnFont->CalcTextSizeA(btnSz, FLT_MAX, 0.0f, disp.hideButtonLabel.c_str());
			AddShadowText(v.dl, btnFont, btnSz,
				ImVec2(std::round(r.x0 + (r.Width() - tsz.x) * 0.5f), std::round(r.y0 + (r.Height() - tsz.y) * 0.5f)),
				IM_COL32(240, 244, 252, 255), disp.hideButtonLabel.c_str(), nullptr, 210);
		}

		if (clipToViewport)
			v.dl->PopClipRect();

		if (showHoverShortcutHintBelow && copyTriggerHov && !disp.copiedFlashActive)
		{
			const char* hintTxt = "Click or Ctrl+C to copy";
			const float hSz = std::max(10.0f, v.tinySz * 0.80f);
			ImFont* const hFont = v.pickGothic(hSz);
			const ImVec2 hsz = hFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, hintTxt);
			const float hintRightX = lay.bleedRightEdge ? lay.hideBtnRect.x1 : (x1 - rightSlashDx);
			AddShadowText(v.dl, hFont, hSz,
				ImVec2(std::round(hintRightX - hsz.x), std::round(y1 + 4.0f * v.sc)),
				pal.textSecondary, hintTxt, nullptr, 220);
		}

		if (allowMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			if (hideHov)
			{
				TriggerToggleHideRoomCode();
			}
			else if (copyTriggerHov)
			{
				TriggerCopyRoomCode(disp, /*inlineCopiedButtonVisible=*/true);
			}
		}
	}

	void RenderCssRoomCodeChip(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool inMatchOrWatch = (s4.state == Smash4Online::State::InMatchRollback) || s4.roomWatchActive;
		const bool modalOrChatOpen = (s4.codePrompt != Smash4Online::CodePromptKind::None) ||
			s4.quickChatOpen || ForGloryOnline::OnlineChatUi::IsTyping();
		const auto disp = Smash4Online::ResolveRoomCodeDisplayState(
			Smash4Online::RoomCodeSurface::CssHeader,
			s4.inRoomMode,
			s4.roomSnapshot.inRoom,
			s4.onOnlineCss,
			inMatchOrWatch,
			modalOrChatOpen,
			s4.roomSnapshot.code,
			ToRoomCodeVisibility(s4.roomSnapshot.visibility),
			s4.roomSnapshot.inviteOnly,
			s4.hideRoomCode,
			IsRoomCodeCopiedFlashActive());
		if (!disp.visible)
			return;
		const auto lay = Smash4Online::ComputeCssRoomCodeChipLayout(
			disp.visible,
			disp.isInviteOnly,
			disp.sanitizedCode.size(),
			s4.cssChromePlan.mode,
			v.gx, v.gy, v.gw, v.gh, v.sc);
		RenderRoomCodeChip(v, disp, lay, /*allowMouse=*/!modalOrChatOpen, /*showHoverShortcutHintBelow=*/false);
	}

	void RenderRoomRulesCodeChip(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool inRulesSurface = s4.inNativeRoomRules ||
			(s4.codePrompt == Smash4Online::CodePromptKind::RoomRulesModal);
		const bool inMatchOrWatch = (s4.state == Smash4Online::State::InMatchRollback) || s4.roomWatchActive;
		const bool chatTyping = s4.quickChatOpen || ForGloryOnline::OnlineChatUi::IsTyping();
		const auto disp = Smash4Online::ResolveRoomCodeDisplayState(
			Smash4Online::RoomCodeSurface::RoomRules,
			s4.inRoomMode,
			s4.roomSnapshot.inRoom,
			inRulesSurface,
			inMatchOrWatch,
			chatTyping,
			s4.roomSnapshot.code,
			ToRoomCodeVisibility(s4.roomSnapshot.visibility),
			s4.roomSnapshot.inviteOnly,
			s4.hideRoomCode,
			IsRoomCodeCopiedFlashActive());
		if (disp.visible)
		{
			const auto lay = Smash4Online::ComputeRoomRulesCodeChipLayout(
				disp.visible,
				disp.isInviteOnly,
				disp.sanitizedCode.size(),
				v.gx, v.gy, v.gw, v.gh, v.sc);
			RenderRoomCodeChip(v, disp, lay, /*allowMouse=*/!chatTyping, /*showHoverShortcutHintBelow=*/true);
		}

		// Screen-matched "Casual & Special (X)" trigger bar inside native RuleViewRuleScene.
		// Matches the exact 36.9 deg (3:4, dx/dy = 0.75) left slant and flush right-edge bleed
		// of the native Default button directly underneath, staying well clear of native rows.
		if (!s4.inRoomMode || !s4.inNativeRoomRules ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None ||
		    inMatchOrWatch)
		{
			Smash4Online::SetRoomRulesCasualButtonHovered(false);
			return;
		}
		const auto& pal = Pal();
		const ImU32 kInkBlack = IM_COL32(10, 11, 14, 255);
		const float bh = std::round(36.0f * v.sc);
		const float slantDx = std::round(bh * 0.75f); // 36.9 deg (3:4) matching native RuleViewRuleScene Default bar
		const float y0 = disp.visible
			? std::round(Smash4Online::ComputeRoomRulesCodeChipLayout(
				true, disp.isInviteOnly, disp.sanitizedCode.size(), v.gx, v.gy, v.gw, v.gh, v.sc).chipRect.y1 + 10.0f * v.sc)
			: std::round(v.py(0.115f));
		const float y1 = y0 + bh;
		const float x1 = std::round(v.gx + v.gw + 4.0f); // Flush bleed past right screen edge

		std::string summaryTag;
		const auto eqPreset = smash4_online::detect_host_equipment_preset(s4.roomRules.casual);
		if (eqPreset != smash4_online::HostEquipmentPresetKind::kNone)
			summaryTag = smash4_online::host_equipment_preset_short_badge(eqPreset);
		else if (s4.roomRules.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom))
			summaryTag = "Equip";
		else if (s4.roomRules.casual.special_smash.is_active())
			summaryTag = "Special";
		else if (s4.roomRules.casual.show_results)
			summaryTag = "Results";

		const float lblSz = std::clamp(bh * 0.48f, 11.5f, v.smallSz * 0.96f);
		ImFont* const lblFont = v.pickFolk(lblSz);
		const char* titleTxt = "More Rules & Special";
		const ImVec2 tsz = lblFont->CalcTextSizeA(lblSz, FLT_MAX, 0.0f, titleTxt);
		const float badgeW = CalcButtonBadgeWidth(v.small, v.icons, lblSz * 0.84f, "X", s4.localPadIsGc);
		const float tagSz = std::clamp(bh * 0.40f, 10.0f, v.tinySz * 0.88f);
		ImFont* const tagFont = v.pickGothic(tagSz);
		const float tagW = summaryTag.empty()
			? 0.0f
			: (tagFont->CalcTextSizeA(tagSz, FLT_MAX, 0.0f, summaryTag.c_str()).x + 18.0f * v.sc);
		const float rightPad = std::round(22.0f * v.sc);
		const float contentW = badgeW + 8.0f * v.sc + tsz.x + (summaryTag.empty() ? 0.0f : (10.0f * v.sc + tagW));
		const float x0 = std::round(x1 - (slantDx + 18.0f * v.sc + contentW + rightPad));

		const ImVec2 mp = ImGui::GetMousePos();
		const bool hov = !chatTyping && (mp.x >= x0 && mp.x <= x1 && mp.y >= y0 && mp.y <= y1);
		Smash4Online::SetRoomRulesCasualButtonHovered(hov);
		if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
			Smash4Online::RequestOpenRoomCasualRulesModal();

		ImVec2 poly[4] = {
			ImVec2(x0 + slantDx, y0),
			ImVec2(x1, y0),
			ImVec2(x1, y1),
			ImVec2(x0, y1),
		};
		const ImU32 fill = hov ? IM_COL32(48, 52, 66, 250) : IM_COL32(22, 24, 31, 244);
		const ImU32 rim = hov ? pal.accentGold : IM_COL32(224, 228, 238, 128);
		v.dl->AddConvexPolyFilled(poly, 4, fill);
		v.dl->AddPolyline(poly, 4, kInkBlack, ImDrawFlags_Closed, std::max(2.4f, 2.8f * v.sc));
		v.dl->AddLine(ImVec2(x0 + slantDx + 2.0f, y0 + 2.0f), ImVec2(x1, y0 + 2.0f), rim, std::max(1.2f, 1.5f * v.sc));
		v.dl->AddLine(ImVec2(x0 + slantDx + 1.0f, y0 + 1.0f), ImVec2(x0 + 2.0f, y1 - 1.0f), rim, std::max(1.2f, 1.5f * v.sc));

		float cx = std::round(x0 + slantDx + 14.0f * v.sc);
		const float cy = (y0 + y1) * 0.5f;
		const float bH = std::ceil(lblSz * 0.84f * 1.32f);
		cx += DrawButtonBadge(v.dl, v.small, v.icons, lblSz * 0.84f, ImVec2(cx, std::round(cy - bH * 0.5f)),
			"X", IM_COL32(58, 62, 74, 240), IM_COL32(255, 255, 255, 255), s4.localPadIsGc) + 8.0f * v.sc;
		AddShadowText(v.dl, lblFont, lblSz, ImVec2(cx, std::round(cy - tsz.y * 0.5f)),
			hov ? pal.accentGold : pal.textPrimary, titleTxt, nullptr, 225);
		cx += tsz.x;
		if (!summaryTag.empty())
		{
			cx += 10.0f * v.sc;
			const float pillH = std::round(bh * 0.58f);
			const float py0 = std::round(cy - pillH * 0.5f);
			const float rad = pillH * 0.5f;
			v.dl->AddRectFilled(ImVec2(cx, py0), ImVec2(cx + tagW, py0 + pillH), IM_COL32(255, 206, 57, 232), rad);
			v.dl->AddRect(ImVec2(cx, py0), ImVec2(cx + tagW, py0 + pillH), kInkBlack, rad, 0, 1.5f);
			const ImVec2 gsz = tagFont->CalcTextSizeA(tagSz, FLT_MAX, 0.0f, summaryTag.c_str());
			v.dl->AddText(tagFont, tagSz,
				ImVec2(std::round(cx + (tagW - gsz.x) * 0.5f), std::round(cy - gsz.y * 0.5f)),
				IM_COL32(18, 20, 26, 255), summaryTag.c_str());
		}
	}

	void RenderRoomRulesModal(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const auto& pal = Pal();
		const ImU32 kInkBlack = IM_COL32(10, 11, 14, 255);
		const ImU32 kSmashGold = pal.accentGold;
		const bool isHost = !s4.roomSnapshot.inRoom || s4.roomSnapshot.isHost;
		const bool allowMouse = !ForGloryOnline::OnlineChatUi::IsTyping();
		const ImVec2 mp = ImGui::GetMousePos();

		// Clean dimmed backdrop covering the 16:9 viewport.
		v.dl->AddRectFilled(ImVec2(v.gx, v.gy), ImVec2(v.gx + v.gw, v.gy + v.gh), IM_COL32(8, 10, 16, 178));

		const int activeTab = std::clamp(s4.roomRulesTab, 0, 2);

		// Build rows + plain Smash English descriptions for the active tab first so cardH hugs
		// the content cleanly with ONE consistent typography scale across all 3 tabs.
		struct RuleRowView
		{
			const char* label;
			std::string value;
			const char* desc;
			bool accent = false;
			bool dimmed = false;
			bool locked = false;
		};
		std::vector<RuleRowView> rows;
		const auto& rr = s4.roomRules;
		const auto& cas = rr.casual;
		const auto fmtStat = [](int16_t val) -> std::string {
			if (val > 0) return "+" + std::to_string(val);
			return std::to_string(val);
		};
		if (activeTab == 0)
		{
			rows.push_back({ "Show Results Screen", cas.show_results ? "On" : "Off",
				"Show the post-match Victory and Results screen after each room match.",
				cas.show_results, false });
			rows.push_back({ "SD Penalty", cas.sd_penalty_2 ? "-2" : "-1",
				"Points deducted for self-destructs in Time and Coin battles.",
				cas.sd_penalty_2, false });
			rows.push_back({ "Sudden Death", smash4_online::sudden_death_mode_label(cas.sudden_death_mode),
				"Tiebreaker on timeout: Lowest % Wins, On (300%), or Off (Draw).",
				cas.sudden_death_mode != 0u, false });
			rows.push_back({ "Custom Fighters", rr.customFighters ? "On" : "Off",
				"Allow players to choose custom special moves right on Character Select.",
				rr.customFighters, false });
			rows.push_back({ "Score Display", rr.scoreDisplay ? "On" : "Off",
				"Show scores during Time and Coin battles.",
				rr.scoreDisplay, false });
			rows.push_back({ "Damage Display", rr.damageGauge ? "On" : "Off",
				"Show damage percentages during the battle.",
				!rr.damageGauge, false });
		}
		else if (activeTab == 1)
		{
			const bool isCustomCap = (cas.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom));
			const bool isHostGlobal = (cas.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal));
			const bool allowStats = cas.allow_equip_stats;
			const bool canEditCap = isCustomCap && allowStats;
			const bool canEditGlobalStats = isHostGlobal && allowStats;
			const uint8_t effectiveCap = canEditCap ? cas.equip_stat_cap : 0u;
			const auto preset = smash4_online::detect_host_equipment_preset(cas);
			rows.push_back({ "Equipment", smash4_online::equipment_policy_mode_label(cas.equipment_mode),
				"Off: none. Each Player: pick on Character Select. Room-Wide: same setup for all.",
				cas.equipment_mode != 0u, false, false });
			rows.push_back({ "Preset", smash4_online::host_equipment_preset_label(preset),
				"One-click Room-Wide preset (including Smooth Lander + Anchor Jump).",
				preset != smash4_online::HostEquipmentPresetKind::kNone, false, false });
			rows.push_back({ "Allow Stat Changes", allowStats ? "On" : "Off",
				"Off uses retail Wii U preset values only. Turn on to edit Attack, Defense, and Speed.",
				allowStats, cas.equipment_mode == 0u, cas.equipment_mode == 0u });
			rows.push_back({ "Stat Limit", effectiveCap == 0u ? "0 (Bonuses Only)" : ("+/-" + std::to_string(effectiveCap)),
				canEditCap
					? "Max Attack, Defense, and Speed per fighter in Each Player mode."
					: "Turn on Allow Stat Changes above to edit per-fighter Stat Limit.",
				canEditCap, !canEditCap, !canEditCap });
			rows.push_back({ "Attack", fmtStat(cas.global_equipment.attack),
				canEditGlobalStats
					? "Attack stat applied to every fighter in Room-Wide mode."
					: "Turn on Allow Stat Changes above to edit Attack.",
				canEditGlobalStats && cas.global_equipment.attack != 0, !canEditGlobalStats, !canEditGlobalStats });
			rows.push_back({ "Defense", fmtStat(cas.global_equipment.defense),
				canEditGlobalStats
					? "Defense stat applied to every fighter in Room-Wide mode."
					: "Turn on Allow Stat Changes above to edit Defense.",
				canEditGlobalStats && cas.global_equipment.defense != 0, !canEditGlobalStats, !canEditGlobalStats });
			rows.push_back({ "Speed", fmtStat(cas.global_equipment.speed),
				canEditGlobalStats
					? "Speed stat applied to every fighter in Room-Wide mode."
					: "Prefilled from the active preset. Turn on Allow Stat Changes above to edit Speed.",
				canEditGlobalStats && cas.global_equipment.speed != 0, !canEditGlobalStats, !canEditGlobalStats });
			rows.push_back({ "Bonus Effect 1", smash4_online::equipment_bonus_name(cas.global_equipment.bonus_ids[0]),
				"First bonus effect applied to every fighter in Room-Wide mode.",
				isHostGlobal && cas.global_equipment.bonus_ids[0] != smash4_online::kEquipBonusNone, !isHostGlobal, false });
			rows.push_back({ "Bonus Effect 2", smash4_online::equipment_bonus_name(cas.global_equipment.bonus_ids[1]),
				"Second bonus effect applied to every fighter in Room-Wide mode.",
				isHostGlobal && cas.global_equipment.bonus_ids[1] != smash4_online::kEquipBonusNone, !isHostGlobal, false });
			rows.push_back({ "Bonus Effect 3", smash4_online::equipment_bonus_name(cas.global_equipment.bonus_ids[2]),
				"Third bonus effect applied to every fighter in Room-Wide mode.",
				isHostGlobal && cas.global_equipment.bonus_ids[2] != smash4_online::kEquipBonusNone, !isHostGlobal, false });
		}
		else
		{
			const auto& sp = cas.special_smash;
			const bool staminaOn = sp.enabled && sp.vital == static_cast<uint8_t>(smash4_online::SpecialVital::kStamina);
			rows.push_back({ "Special Smash", sp.enabled ? "On" : "Off",
				"Toggle Special Smash modifiers across every match played in this room.",
				sp.is_active(), false });
			rows.push_back({ "Stamina", smash4_online::special_vital_label(sp.vital),
				"Choose Normal damage, 300% damage, or Stamina HP battles.",
				sp.enabled && sp.vital != 0u, !sp.enabled });
			rows.push_back({ "Stamina HP", std::to_string(sp.stamina_hp) + " HP",
				"Starting health for every fighter in Stamina battles (10 to 990 HP).",
				staminaOn, !staminaOn });
			rows.push_back({ "Size", smash4_online::special_size_label(sp.size),
				"Scale fighters to Mega or Mini size for the entire match.",
				sp.enabled && sp.size != 0u, !sp.enabled });
			rows.push_back({ "Head", smash4_online::special_head_label(sp.head),
				"Equip every fighter with a Flower or Bunny Hood headgear modifier.",
				sp.enabled && sp.head != 0u, !sp.enabled });
			rows.push_back({ "Body", smash4_online::special_body_label(sp.body),
				"Apply Metal, Clear, Tail, Rocket Belt, Screw Attack, or Back Shield.",
				sp.enabled && sp.body != 0u, !sp.enabled });
			rows.push_back({ "Status", smash4_online::special_status_label(sp.status),
				"Grant permanent Superspicy Curry or Franklin Badge reflect status.",
				sp.enabled && sp.status != 0u, !sp.enabled });
			rows.push_back({ "Gravity", smash4_online::special_weight_label(sp.weight),
				"Switch match gravity between Normal, Light, and Heavy.",
				sp.enabled && sp.weight != 0u, !sp.enabled });
			rows.push_back({ "Speed", smash4_online::special_speed_label(sp.speed),
				"Adjust match speed between Normal, Slow, and Fast.",
				sp.enabled && sp.speed != 0u, !sp.enabled });
			rows.push_back({ "Camera", smash4_online::special_camera_label(sp.camera),
				"Choose Normal, Fixed full-stage, or Angled battle camera.",
				sp.enabled && sp.camera != 0u, !sp.enabled });
		}

		// Unified Smash 4 typography & compact content-hugging modal height across all 3 tabs.
		const float hdrH = std::round(50.0f * v.sc);
		const float tabTopPad = std::round(10.0f * v.sc);
		const float tabH = std::round(34.0f * v.sc);
		const float listTopPad = std::round(10.0f * v.sc);
		const float rowGap = std::round(5.0f * v.sc);
		const float rowH = std::round(39.0f * v.sc);
		const float listBotPad = std::round(10.0f * v.sc);
		const float descH = std::round(38.0f * v.sc);
		const float footerH = std::round(42.0f * v.sc);
		const int rowCount = static_cast<int>(rows.size());
		const float rowsBlockH = static_cast<float>(rowCount) * rowH +
			static_cast<float>(std::max(0, rowCount - 1)) * rowGap;

		const float cardW = std::round(std::min(v.gw * 0.58f, 980.0f * v.sc));
		const float maxCardH = std::round(v.gh * 0.88f);
		const float desiredCardH = hdrH + tabTopPad + tabH + listTopPad + rowsBlockH + listBotPad + descH + footerH;
		const float cardH = std::round(std::min(maxCardH, desiredCardH));
		const float cx0 = std::round(v.px(0.50f) - cardW * 0.5f);
		const float cy0 = std::round(v.py(0.50f) - cardH * 0.5f);
		const float cx1 = cx0 + cardW;
		const float cy1 = cy0 + cardH;
		const float cardRad = std::round(10.0f * v.sc);

		AddSoftShadowRect(v.dl, ImVec2(cx0, cy0), ImVec2(cx1, cy1), cardRad, v.sc, 1.0f);
		v.dl->AddRectFilled(ImVec2(cx0, cy0), ImVec2(cx1, cy1), IM_COL32(25, 27, 34, 252), cardRad);
		v.dl->AddRect(ImVec2(cx0 + 2.0f, cy0 + 2.0f), ImVec2(cx1 - 2.0f, cy1 - 2.0f),
			IM_COL32(224, 228, 238, 86), std::max(1.0f, cardRad - 2.0f), 0, 1.2f);
		v.dl->AddRect(ImVec2(cx0, cy0), ImVec2(cx1, cy1), kInkBlack, cardRad, 0, std::max(2.6f, 3.0f * v.sc));

		// Header strip
		v.dl->AddRectFilled(ImVec2(cx0 + 2.0f, cy0 + 2.0f), ImVec2(cx1 - 2.0f, cy0 + hdrH),
			IM_COL32(34, 37, 47, 255), cardRad, ImDrawFlags_RoundCornersTop);
		v.dl->AddLine(ImVec2(cx0, cy0 + hdrH), ImVec2(cx1, cy0 + hdrH), kInkBlack, std::max(2.0f, 2.2f * v.sc));
		const float titleSz = std::clamp(21.0f * v.sc, 14.5f, 42.0f);
		ImFont* const titleFont = v.pickFolk(titleSz);
		const char* hdrTxt = "MORE RULES & SPECIAL SMASH";
		const ImVec2 hsz = titleFont->CalcTextSizeA(titleSz, FLT_MAX, 0.0f, hdrTxt);
		AddShadowText(v.dl, titleFont, titleSz,
			ImVec2(std::round(cx0 + 22.0f * v.sc), std::round(cy0 + (hdrH - hsz.y) * 0.5f)),
			pal.textPrimary, hdrTxt, nullptr, 230);
		if (!isHost)
		{
			const float roSz = std::clamp(13.5f * v.sc, 10.5f, 26.0f);
			ImFont* const roFont = v.pickGothic(roSz);
			const char* roTxt = "Host Only (View)";
			const ImVec2 rsz = roFont->CalcTextSizeA(roSz, FLT_MAX, 0.0f, roTxt);
			AddShadowText(v.dl, roFont, roSz,
				ImVec2(std::round(cx1 - 22.0f * v.sc - rsz.x), std::round(cy0 + (hdrH - rsz.y) * 0.5f)),
				pal.textSecondary, roTxt, nullptr, 210);
		}

		// 3-Tab strip (MORE RULES | EQUIPMENT | SPECIAL SMASH) with native L/R circular discs
		const float tabY0 = cy0 + hdrH + tabTopPad;
		const float tabPadX = std::round(22.0f * v.sc);
		static constexpr const char* kTabLabels[3] = { "MORE RULES", "EQUIPMENT", "SPECIAL SMASH" };
		const float lrSz = std::clamp(13.5f * v.sc, 10.5f, 26.0f);
		const float lW = CalcButtonBadgeWidth(v.small, v.icons, lrSz, "L", s4.localPadIsGc);
		const float rW = CalcButtonBadgeWidth(v.small, v.icons, lrSz, "R", s4.localPadIsGc);
		const float lrH = std::ceil(lrSz * 1.32f);
		DrawButtonBadge(v.dl, v.small, v.icons, lrSz,
			ImVec2(cx0 + tabPadX, std::round(tabY0 + (tabH - lrH) * 0.5f)),
			"L", IM_COL32(52, 56, 68, 240), pal.textPrimary, s4.localPadIsGc);
		DrawButtonBadge(v.dl, v.small, v.icons, lrSz,
			ImVec2(cx1 - tabPadX - rW, std::round(tabY0 + (tabH - lrH) * 0.5f)),
			"R", IM_COL32(52, 56, 68, 240), pal.textPrimary, s4.localPadIsGc);
		const float tabsAreaX0 = cx0 + tabPadX + lW + std::round(12.0f * v.sc);
		const float tabsAreaX1 = cx1 - tabPadX - rW - std::round(12.0f * v.sc);
		const float tabGap = std::round(8.0f * v.sc);
		const float singleTabW = (tabsAreaX1 - tabsAreaX0 - tabGap * 2.0f) / 3.0f;
		const float tabFontSz = std::clamp(14.5f * v.sc, 11.0f, 28.0f);
		ImFont* const tabFont = v.pickFolk(tabFontSz);
		for (int t = 0; t < 3; ++t)
		{
			const float tx0 = std::round(tabsAreaX0 + static_cast<float>(t) * (singleTabW + tabGap));
			const float tx1 = std::round(tx0 + singleTabW);
			const bool sel = (t == activeTab);
			const bool hov = allowMouse && (mp.x >= tx0 && mp.x <= tx1 && mp.y >= tabY0 && mp.y <= tabY0 + tabH);
			if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				Smash4Online::SetRoomRulesTab(t);
			const float rad = std::round(6.0f * v.sc);
			v.dl->AddRectFilled(ImVec2(tx0, tabY0), ImVec2(tx1, tabY0 + tabH),
				sel ? IM_COL32(54, 59, 75, 255) : (hov ? IM_COL32(42, 46, 58, 244) : IM_COL32(31, 34, 43, 236)), rad);
			v.dl->AddRect(ImVec2(tx0, tabY0), ImVec2(tx1, tabY0 + tabH),
				sel ? kSmashGold : kInkBlack, rad, 0, sel ? std::max(2.0f, 2.2f * v.sc) : 1.4f);
			const ImVec2 lsz = tabFont->CalcTextSizeA(tabFontSz, FLT_MAX, 0.0f, kTabLabels[t]);
			AddShadowText(v.dl, tabFont, tabFontSz,
				ImVec2(std::round(tx0 + (singleTabW - lsz.x) * 0.5f), std::round(tabY0 + (tabH - lsz.y) * 0.5f)),
				sel ? kSmashGold : pal.textSecondary, kTabLabels[t], nullptr, 220);
		}

		// Render crisp Smash 4 rectangular rule rows + generous semicircular stadium value pills
		const float descY0 = cy1 - footerH - descH;
		const float listY0 = tabY0 + tabH + listTopPad;
		const float availH = std::max(80.0f, (descY0 - listBotPad) - listY0);
		const float effRowH = std::min(rowH, std::floor((availH - rowGap * static_cast<float>(std::max(0, rowCount - 1))) / static_cast<float>(std::max(1, rowCount))));
		const int curRow = std::clamp(s4.roomRulesCursor, 0, std::max(0, rowCount - 1));
		// Uniform typography across ALL 3 tabs (no shrinking/growing between CASUAL, EQUIPMENT, SPECIAL SMASH)
		const float rowFontSz = std::clamp(16.0f * v.sc, 12.0f, 30.0f);
		ImFont* const rowFont = v.pickGothic(rowFontSz);
		const float valFontSz = std::clamp(15.0f * v.sc, 11.5f, 28.0f);
		ImFont* const valFont = v.pickFolk(valFontSz);

		for (int i = 0; i < rowCount; ++i)
		{
			const float rx0 = cx0 + tabPadX;
			const float rx1 = cx1 - tabPadX;
			const float ry0 = std::round(listY0 + static_cast<float>(i) * (effRowH + rowGap));
			const float ry1 = ry0 + effRowH;
			const float rCy = (ry0 + ry1) * 0.5f;
			const bool sel = (i == curRow);
			const bool hov = allowMouse && (mp.x >= rx0 && mp.x <= rx1 && mp.y >= ry0 && mp.y <= ry1);
			if (hov && !sel)
				Smash4Online::SetRoomRulesModalCursor(i);

			const float pillW = std::round(std::min(430.0f * v.sc, (rx1 - rx0) * 0.49f));
			const float pillH = std::round(effRowH * 0.74f);
			const float pillX1 = rx1 - std::round(14.0f * v.sc);
			const float pillX0 = pillX1 - pillW;
			const float pillY0 = std::round(rCy - pillH * 0.5f);
			const float pillRad = pillH * 0.5f;

			if (hov && allowMouse && isHost && !rows[i].locked)
			{
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					const float pillMidX = (pillX0 + pillX1) * 0.5f;
					Smash4Online::CycleRoomRuleRow(i, (mp.x >= pillX0 && mp.x < pillMidX) ? -1 : +1);
				}
				else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
				{
					Smash4Online::CycleRoomRuleRow(i, -1);
				}
			}

			const bool dimmed = rows[i].dimmed;
			const bool locked = rows[i].locked;
			const ImU32 rowFill = sel
				? (locked ? IM_COL32(36, 39, 49, 240) : IM_COL32(52, 56, 70, 255))
				: (hov && !locked ? IM_COL32(41, 45, 56, 246) : (dimmed ? IM_COL32(28, 31, 39, 232) : IM_COL32(32, 35, 44, 244)));
			const float rRad = std::round(6.0f * v.sc);
			v.dl->AddRectFilled(ImVec2(rx0, ry0), ImVec2(rx1, ry1), rowFill, rRad);
			v.dl->AddRect(ImVec2(rx0, ry0), ImVec2(rx1, ry1), sel ? (locked ? IM_COL32(150, 156, 170, 165) : kSmashGold) : kInkBlack, rRad, 0, sel ? std::max(2.0f, 2.2f * v.sc) : 1.3f);

			const ImU32 kDimText = IM_COL32(148, 154, 168, 224);
			const ImU32 lblCol = dimmed ? kDimText : (sel ? IM_COL32(255, 255, 255, 255) : pal.textPrimary);
			const ImVec2 lsz = rowFont->CalcTextSizeA(rowFontSz, FLT_MAX, 0.0f, rows[i].label);
			AddShadowText(v.dl, rowFont, rowFontSz,
				ImVec2(std::round(rx0 + 16.0f * v.sc), std::round(rCy - lsz.y * 0.5f)),
				lblCol, rows[i].label, nullptr, 210);

			// Semicircular stadium value pill (r = h/2) flanked by < > arrows with wide text clearance
			const ImU32 pillFill = dimmed
				? IM_COL32(22, 24, 31, 212)
				: (rows[i].accent ? IM_COL32(54, 48, 28, 250) : IM_COL32(20, 22, 29, 248));
			const ImU32 pillRim = sel && !locked
				? kSmashGold
				: (dimmed ? IM_COL32(118, 124, 138, 72)
				          : (rows[i].accent ? FadeColor(kSmashGold, 0.65f) : IM_COL32(180, 188, 204, 96)));
			v.dl->AddRectFilled(ImVec2(pillX0, pillY0), ImVec2(pillX1, pillY0 + pillH), pillFill, pillRad);
			v.dl->AddRect(ImVec2(pillX0, pillY0), ImVec2(pillX1, pillY0 + pillH), pillRim, pillRad, 0, (sel && !locked) ? 1.8f : 1.2f);

			if (isHost && !locked)
			{
				const float triH = std::max(4.0f, pillH * 0.21f);
				const float triW = std::max(4.5f, pillH * 0.23f);
				const ImU32 arrCol = dimmed
					? IM_COL32(102, 108, 122, 150)
					: (sel ? kSmashGold : pal.textSecondary);
				const float lx = pillX0 + std::round(15.0f * v.sc);
				const float rx = pillX1 - std::round(15.0f * v.sc);
				v.dl->AddTriangleFilled(ImVec2(lx - triW * 0.5f, rCy), ImVec2(lx + triW * 0.5f, rCy - triH), ImVec2(lx + triW * 0.5f, rCy + triH), arrCol);
				v.dl->AddTriangleFilled(ImVec2(rx + triW * 0.5f, rCy), ImVec2(rx - triW * 0.5f, rCy + triH), ImVec2(rx - triW * 0.5f, rCy - triH), arrCol);
			}

			// Wide 32px*sc inset on each side so value text NEVER touches the < > triangles
			const float textAreaW = std::max(40.0f, pillW - 64.0f * v.sc);
			float fitSz = valFontSz;
			ImFont* fitFont = valFont;
			ImVec2 vsz = fitFont->CalcTextSizeA(fitSz, FLT_MAX, 0.0f, rows[i].value.c_str());
			if (vsz.x > textAreaW && vsz.x > 1.0f)
			{
				fitSz = std::max(10.5f, valFontSz * (textAreaW / vsz.x));
				fitFont = v.pickGothic(fitSz);
				vsz = fitFont->CalcTextSizeA(fitSz, FLT_MAX, 0.0f, rows[i].value.c_str());
			}
			const ImU32 valCol = dimmed
				? kDimText
				: (rows[i].accent ? kSmashGold : IM_COL32(246, 248, 252, 255));
			AddShadowText(v.dl, fitFont, fitSz,
				ImVec2(std::round((pillX0 + pillX1 - vsz.x) * 0.5f), std::round(rCy - vsz.y * 0.5f)),
				valCol, rows[i].value.c_str(), nullptr, 220);
		}

		// Smash-4-style focused-rule description bar right above the control legend
		v.dl->AddRectFilled(ImVec2(cx0 + 2.0f, descY0), ImVec2(cx1 - 2.0f, descY0 + descH), IM_COL32(20, 22, 29, 250));
		v.dl->AddLine(ImVec2(cx0, descY0), ImVec2(cx1, descY0), IM_COL32(72, 78, 94, 140), 1.0f);
		if (curRow >= 0 && curRow < rowCount && rows[curRow].desc && rows[curRow].desc[0])
		{
			const float dSz = std::clamp(13.8f * v.sc, 10.5f, 24.0f);
			ImFont* const dFont = v.pickGothic(dSz);
			const float dAvailW = std::max(100.0f, (cx1 - cx0) - tabPadX * 2.0f);
			float dFit = dSz;
			ImVec2 dsz = dFont->CalcTextSizeA(dFit, FLT_MAX, 0.0f, rows[curRow].desc);
			if (dsz.x > dAvailW && dsz.x > 1.0f)
			{
				dFit = std::max(10.0f, dSz * (dAvailW / dsz.x));
				dsz = dFont->CalcTextSizeA(dFit, FLT_MAX, 0.0f, rows[curRow].desc);
			}
			AddShadowText(v.dl, dFont, dFit,
				ImVec2(std::round(cx0 + tabPadX), std::round(descY0 + (descH - dsz.y) * 0.5f)),
				pal.textSecondary, rows[curRow].desc, nullptr, 195);
		}

		// Flush bottom control legend bar
		const float fy0 = cy1 - footerH;
		v.dl->AddRectFilled(ImVec2(cx0 + 2.0f, fy0), ImVec2(cx1 - 2.0f, cy1 - 2.0f),
			IM_COL32(18, 20, 27, 252), cardRad, ImDrawFlags_RoundCornersBottom);
		v.dl->AddLine(ImVec2(cx0, fy0), ImVec2(cx1, fy0), kInkBlack, std::max(2.0f, 2.2f * v.sc));

		const float fSz = std::clamp(13.5f * v.sc, 10.5f, 24.0f);
		ImFont* const fFont = v.pickGothic(fSz);
		const float fCy = fy0 + footerH * 0.5f;
		const float bH = std::ceil(fSz * 1.32f);
		float fx = cx0 + tabPadX;
		if (isHost)
		{
			fx += DrawButtonBadge(v.dl, v.small, v.icons, fSz, ImVec2(fx, std::round(fCy - bH * 0.5f)),
				"A", IM_COL32(44, 128, 72, 240), IM_COL32(255, 255, 255, 255), s4.localPadIsGc) + 6.0f * v.sc;
			// Clean geometric < > directional glyph badge matching (A), [L][R], and (B)
			const float lrPillW = std::round(bH * 1.55f);
			const float lrPillY0 = std::round(fCy - bH * 0.5f);
			const float lrPillRad = bH * 0.5f;
			v.dl->AddRectFilled(ImVec2(fx, lrPillY0), ImVec2(fx + lrPillW, lrPillY0 + bH), IM_COL32(52, 56, 68, 240), lrPillRad);
			v.dl->AddRect(ImVec2(fx, lrPillY0), ImVec2(fx + lrPillW, lrPillY0 + bH), kInkBlack, lrPillRad, 0, 1.3f);
			const float aH = std::max(3.5f, bH * 0.24f);
			const float aW = std::max(4.0f, bH * 0.26f);
			const float lCx = fx + lrPillW * 0.30f;
			const float rCx = fx + lrPillW * 0.70f;
			v.dl->AddTriangleFilled(ImVec2(lCx - aW * 0.5f, fCy), ImVec2(lCx + aW * 0.5f, fCy - aH), ImVec2(lCx + aW * 0.5f, fCy + aH), pal.textPrimary);
			v.dl->AddTriangleFilled(ImVec2(rCx + aW * 0.5f, fCy), ImVec2(rCx - aW * 0.5f, fCy + aH), ImVec2(rCx - aW * 0.5f, fCy - aH), pal.textPrimary);
			fx += lrPillW + 7.0f * v.sc;

			const char* chgTxt = "Change";
			const ImVec2 csz = fFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, chgTxt);
			AddShadowText(v.dl, fFont, fSz, ImVec2(fx, std::round(fCy - csz.y * 0.5f)), pal.textSecondary, chgTxt, nullptr, 200);
			fx += csz.x + 18.0f * v.sc;
		}
		fx += DrawButtonBadge(v.dl, v.small, v.icons, fSz, ImVec2(fx, std::round(fCy - bH * 0.5f)),
			"L", IM_COL32(52, 56, 68, 240), pal.textPrimary, s4.localPadIsGc) + 4.0f * v.sc;
		fx += DrawButtonBadge(v.dl, v.small, v.icons, fSz, ImVec2(fx, std::round(fCy - bH * 0.5f)),
			"R", IM_COL32(52, 56, 68, 240), pal.textPrimary, s4.localPadIsGc) + 6.0f * v.sc;
		const char* tabHint = "Switch Tab";
		const ImVec2 thsz = fFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, tabHint);
		AddShadowText(v.dl, fFont, fSz, ImVec2(fx, std::round(fCy - thsz.y * 0.5f)), pal.textSecondary, tabHint, nullptr, 200);

		const char* backTxt = "Back";
		const ImVec2 btsz = fFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, backTxt);
		const float backBtnW = CalcButtonBadgeWidth(v.small, v.icons, fSz, "B", s4.localPadIsGc) + 6.0f * v.sc + btsz.x + 14.0f * v.sc;
		const float backX0 = cx1 - tabPadX - backBtnW;
		const bool backHov = allowMouse && (mp.x >= backX0 && mp.x <= cx1 - tabPadX && mp.y >= fy0 + 4.0f && mp.y <= cy1 - 4.0f);
		if (backHov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
			Smash4Online::CancelCodePrompt();
		float bx = backX0 + 6.0f * v.sc;
		bx += DrawButtonBadge(v.dl, v.small, v.icons, fSz, ImVec2(bx, std::round(fCy - bH * 0.5f)),
			"B", IM_COL32(148, 44, 44, 240), IM_COL32(255, 255, 255, 255), s4.localPadIsGc) + 6.0f * v.sc;
		AddShadowText(v.dl, fFont, fSz, ImVec2(bx, std::round(fCy - btsz.y * 0.5f)),
			backHov ? kSmashGold : pal.textPrimary, backTxt, nullptr, 210);
	}

	void RenderViewingResultsCue(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.viewingResultsActive || s4.viewingResultsCountdownSec <= 0)
			return;
		// Whisper-quiet frameless bottom-right cue (zero dark box, zero accent bar).
		const std::string msg = "Next game in " + std::to_string(s4.viewingResultsCountdownSec) +
			"s - Press A to continue";
		const float sz = std::clamp(16.0f * v.sc, 12.0f, 34.0f);
		ImFont* const font = v.pickGothic(sz);
		const ImVec2 tsz = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, msg.c_str());
		const float tx = std::round(v.gx + v.gw - 32.0f * v.sc - tsz.x);
		const float ty = std::round(v.gy + v.gh - 36.0f * v.sc - tsz.y);
		AddShadowText(v.dl, font, sz, ImVec2(tx, ty), IM_COL32(246, 248, 252, 236), msg.c_str(), nullptr, 235);
	}

	void RenderRoomRulesToast(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.roomRulesToast.empty())
			return;

		const auto& pal = Pal();
		const auto lay = Smash4Online::ComputeTransientToastLayout(
			s4.onOnlineCss, s4.inPracticeQueue, v.gy, v.gw, v.gh, v.sc, v.smallSz);
		const float toastSz = lay.fontSize;
		ImFont* const toastFont = v.pickGothic(toastSz);
		const ImVec2 tsz = toastFont->CalcTextSizeA(toastSz, FLT_MAX, 0.0f, s4.roomRulesToast.c_str());
		const float padX = lay.padX;
		const float dotGap = lay.compactBelowWaitingBanner ? (3.0f * v.sc) : (4.0f * v.sc);
		const float tw = std::min(lay.maxWidth, tsz.x + padX * 2.0f + dotGap);
		const float th = lay.height;
		const float tx0 = std::round(v.px(0.50f) - tw * 0.5f);
		const float ty0 = lay.topY;
		const float rad = th * 0.5f;

		AddTranslucentCard(v.dl, ImVec2(tx0, ty0), ImVec2(tx0 + tw, ty0 + th), rad, v.sc,
			pal.cardFillSoft, FadeColor(pal.accentGold, 0.55f), 1.0f, 0.70f);
		v.dl->AddCircleFilled(ImVec2(tx0 + padX * 0.72f, ty0 + th * 0.5f), lay.dotRadius, pal.accentGold);

		const float textInsetX = padX + (lay.compactBelowWaitingBanner ? (1.5f * v.sc) : (2.0f * v.sc));
		v.dl->PushClipRect(ImVec2(tx0 + textInsetX, ty0), ImVec2(tx0 + tw - padX * 0.6f, ty0 + th), true);
		AddShadowText(v.dl, toastFont, toastSz,
			ImVec2(tx0 + textInsetX, ty0 + (th - tsz.y) * 0.5f),
			pal.textPrimary, s4.roomRulesToast.c_str());
		v.dl->PopClipRect();
	}

	// Unified Smash 4 Wii U full-width flush-bottom Room CSS Ticker Bar (y = 1040..1080 at 1080p).
	// Left side: rotation mode header (+20 deg single shared slash) + vertically centered ~26px
	// stadium bench chips (UP NEXT, #2.., SIT OUT).
	// Right side: RoomWatch offer ("Match in progress  [ Watch Match (Y) ]") when a match is live
	// and the local player is benched/sitting out, guaranteeing zero fighter portrait occlusion.
	// Hidden automatically in live gameplay, RoomWatch, modals, and plain 1v1/2v2/4P Manual rooms.
	void RenderRoomBenchStrip(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool inMatchOrWatch = (s4.state == Smash4Online::State::InMatchRollback) || s4.roomWatchActive;
		const bool modalOrChatOpen = (s4.codePrompt != Smash4Online::CodePromptKind::None) || s4.quickChatOpen;
		const bool showOffer = s4.roomWatchOfferVisible && !s4.roomWatchActive && s4.bootJoinCurtainAlpha <= 0.05f;
		const auto lay = Smash4Online::ComputeRoomBenchStripLayout(
			s4.onOnlineCss,
			s4.inRoomMode,
			s4.roomSnapshot.inRoom,
			inMatchOrWatch,
			modalOrChatOpen,
			s4.roomRotationPolicy,
			s4.roomBenchEntries.size(),
			s4.cssChromePlan.mode,
			v.gx, v.gy, v.gw, v.gh, v.sc,
			showOffer);
		if (!lay.visible)
			return;

		const auto& pal = Pal();
		const ImU32 frameBlack = IM_COL32(10, 11, 14, 255);
		const ImU32 barBg = IM_COL32(14, 17, 25, 246);
		const ImU32 topBevel = IM_COL32(255, 255, 255, 44);
		const float bx0 = std::round(lay.barX0);
		const float by0 = std::round(lay.barY0);
		const float bx1 = std::round(lay.barX1);
		const float by1 = std::round(lay.barY1);
		const float bh = std::max(24.0f, by1 - by0);
		const float borderW = std::max(1.5f, std::round(1.5f * v.sc));
		const float sideMargin = std::round(16.0f * v.sc); // 24px at 1080p

		// Full-width flush-bottom dark ticker bar with crisp top ink border and bevel (zero rounding/bleed).
		v.dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), barBg, 0.0f);
		v.dl->AddLine(ImVec2(bx0, by0), ImVec2(bx1, by0), frameBlack, borderW);
		v.dl->AddLine(ImVec2(bx0, by0 + borderW), ImVec2(bx1, by0 + borderW), topBevel, 1.0f);
		if (lay.liftedAboveBottomTicker)
			v.dl->AddLine(ImVec2(bx0, by1), ImVec2(bx1, by1), frameBlack, borderW);

		// Left-anchored mode header with Smash 4's +20 deg right slash.
		std::string modeTxt = Smash4Online::BuildRoomRotationModeShortLabel(s4.roomRotationPolicy);
		if (s4.roomRotationPolicy == 1u && s4.roomMaxWinStreak > 0u)
			modeTxt += " (" + std::to_string(s4.roomMaxWinStreak) + "W)";
		const float slashDx = std::round(bh * 0.36397f);
		const float modeSz = std::clamp(bh * 0.44f, 11.5f, v.tinySz * 0.96f);
		ImFont* const modeFont = v.pickFolk(modeSz);
		const ImVec2 modePx = modeFont->CalcTextSizeA(modeSz, FLT_MAX, 0.0f, modeTxt.c_str());
		const float tagW = std::clamp(modePx.x + slashDx + sideMargin + 16.0f * v.sc, lay.modeTagW * 0.78f, lay.modeTagW * 1.32f);
		ImVec2 tagPoly[4] = {
			ImVec2(bx0, by0 + borderW),
			ImVec2(bx0 + tagW, by0 + borderW),
			ImVec2(bx0 + tagW - slashDx, by1),
			ImVec2(bx0, by1),
		};
		v.dl->AddConvexPolyFilled(tagPoly, 4, IM_COL32(28, 35, 50, 250));
		v.dl->AddLine(tagPoly[1], tagPoly[2], frameBlack, borderW);
		AddShadowText(v.dl, modeFont, modeSz,
			ImVec2(std::round(bx0 + sideMargin), std::round(by0 + (bh - modePx.y) * 0.5f)),
			(s4.roomRotationPolicy != 0u) ? pal.accentGold : pal.textPrimary, modeTxt.c_str());

		float cursorX = bx0 + tagW + std::round(8.0f * v.sc);
		float rightLimit = bx1 - sideMargin;
		// Vertically centered ~26px inner pills inside 40px ticker (~7px top/bottom padding at 1080p).
		const float chipH = std::clamp(std::round(bh * 0.65f), 18.0f, bh - 8.0f);
		const float chipY0 = std::round(by0 + (bh - chipH) * 0.5f);
		const float chipRad = chipH * 0.5f;
		const float chipGap = std::round(7.0f * v.sc);
		const float txtSz = std::clamp(chipH * 0.62f, 11.0f, v.tinySz * 0.94f);
		ImFont* const chipFont = v.pickGothic(txtSz);

		// Right-aligned RoomWatch offer integrated cleanly inside the same bottom ticker bar.
		if (showOffer)
		{
			const std::string statusText = !s4.roomWatchOfferLabel.empty()
				? s4.roomWatchOfferLabel
				: (s4.roomWatchOfferDisabled
					? std::string("Match in progress (Spectating off)")
					: (s4.roomWatchOfferReady
						? std::string("Match in progress")
						: std::string("Match in progress - Connecting...")));
			const char* watchBtnLabel = "Watch Match (Y)";
			const ImVec2 statusPx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, statusText.c_str());
			const float offerGap = std::round(10.0f * v.sc);
			const float btnPadX = std::round(11.0f * v.sc);
			const ImVec2 btnTxtPx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, watchBtnLabel);
			const float btnW = s4.roomWatchOfferReady ? std::ceil(btnTxtPx.x + 2.0f * btnPadX) : 0.0f;
			const float btnX1 = bx1 - sideMargin;
			const float btnX0 = btnX1 - btnW;
			const float statusX0 = s4.roomWatchOfferReady
				? (btnX0 - offerGap - std::ceil(statusPx.x))
				: (btnX1 - std::ceil(statusPx.x));
			const ImU32 statusCol = s4.roomWatchOfferDisabled
				? IM_COL32(188, 194, 208, 255)
				: IM_COL32(236, 240, 248, 255);
			AddShadowText(v.dl, chipFont, txtSz,
				ImVec2(std::round(statusX0), std::round(by0 + (bh - statusPx.y) * 0.5f)),
				statusCol, statusText.c_str());

			if (s4.roomWatchOfferReady && btnW > 0.0f)
			{
				const float rBtnX0 = std::round(btnX0);
				const float rBtnY0 = chipY0;
				const float rBtnX1 = rBtnX0 + btnW;
				const float rBtnY1 = rBtnY0 + chipH;
				const float btnRound = std::round(4.0f * v.sc);

				// Transparent click-catcher window for pointer interaction, while rendering the
				// visible button directly on v.dl (foreground draw list) so it always layers cleanly
				// above the flush-bottom ticker background at 100% opacity and crisp typography.
				bool btnHovered = false;
				bool btnHeld = false;
				ImGui::SetNextWindowPos(ImVec2(rBtnX0, rBtnY0), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(btnW, chipH), ImGuiCond_Always);
				ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
				ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
				ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
				constexpr ImGuiWindowFlags kBtnFlags =
					ImGuiWindowFlags_NoTitleBar |
					ImGuiWindowFlags_NoResize |
					ImGuiWindowFlags_NoMove |
					ImGuiWindowFlags_NoScrollbar |
					ImGuiWindowFlags_NoScrollWithMouse |
					ImGuiWindowFlags_NoCollapse |
					ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoFocusOnAppearing |
					ImGuiWindowFlags_NoNav;
				if (ImGui::Begin("##4GloryRoomWatchTickerBtn", nullptr, kBtnFlags))
				{
					if (ImGui::InvisibleButton("##WatchMatchY", ImVec2(btnW, chipH)))
						(void)Smash4Online::StartRoomWatch();
					btnHovered = ImGui::IsItemHovered();
					btnHeld = ImGui::IsItemActive();
					if (btnHovered)
						ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				}
				ImGui::End();
				ImGui::PopStyleVar(3);
				ImGui::PopStyleColor(1);

				const ImU32 btnFill = btnHeld
					? IM_COL32(78, 84, 102, 255)
					: (btnHovered ? IM_COL32(62, 68, 84, 250) : IM_COL32(42, 46, 58, 246));
				const ImU32 btnBorder = btnHovered
					? IM_COL32(252, 212, 112, 230)
					: IM_COL32(245, 198, 92, 165);
				v.dl->AddRectFilled(ImVec2(rBtnX0, rBtnY0), ImVec2(rBtnX1, rBtnY1), btnFill, btnRound);
				v.dl->AddRect(ImVec2(rBtnX0, rBtnY0), ImVec2(rBtnX1, rBtnY1), btnBorder, btnRound, 0, 1.2f);
				AddShadowText(v.dl, chipFont, txtSz,
					ImVec2(std::round(rBtnX0 + (btnW - btnTxtPx.x) * 0.5f), std::round(rBtnY0 + (chipH - btnTxtPx.y) * 0.5f)),
					pal.accentGold, watchBtnLabel);
			}
			rightLimit = std::min(rightLimit, statusX0 - std::round(14.0f * v.sc));
		}

		// Optional active champion streak callout when Winner Stays has an active >= 2W streak.
		if (s4.roomRotationPolicy == 1u && s4.roomWinStreakCount >= 2u && !s4.roomWinStreakHolderName.empty())
		{
			std::string streakLabel = s4.roomWinStreakHolderName + " " + std::to_string(s4.roomWinStreakCount) + "W";
			const ImVec2 spx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, streakLabel.c_str());
			const float sw = std::round(spx.x + 16.0f * v.sc);
			if (cursorX + sw < rightLimit - 40.0f * v.sc)
			{
				v.dl->AddRectFilled(ImVec2(cursorX, chipY0), ImVec2(cursorX + sw, chipY0 + chipH), IM_COL32(42, 34, 18, 232), chipRad);
				v.dl->AddRect(ImVec2(cursorX, chipY0), ImVec2(cursorX + sw, chipY0 + chipH), pal.accentGold, chipRad, 0, 1.2f);
				AddShadowText(v.dl, chipFont, txtSz,
					ImVec2(std::round(cursorX + 8.0f * v.sc), std::round(chipY0 + (chipH - spx.y) * 0.5f)),
					pal.accentGold, streakLabel.c_str());
				cursorX += sw + chipGap;
			}
		}

		if (s4.roomBenchEntries.empty())
		{
			if (!showOffer)
			{
				const char* emptyHint = "No players waiting on bench";
				const ImVec2 epx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, emptyHint);
				v.dl->AddText(chipFont, txtSz,
					ImVec2(std::round(cursorX + 4.0f * v.sc), std::round(by0 + (bh - epx.y) * 0.5f)),
					pal.textSecondary, emptyHint);
			}
			return;
		}

		size_t drawn = 0u;
		for (size_t i = 0; i < s4.roomBenchEntries.size() && drawn < lay.maxVisibleChips; ++i)
		{
			const auto& e = s4.roomBenchEntries[i];
			std::string badge;
			ImU32 badgeCol = pal.textSecondary;
			ImU32 chipBorder = IM_COL32(255, 255, 255, 58);
			ImU32 chipFill = IM_COL32(24, 29, 41, 224);
			if (e.isUpNext)
			{
				badge = "UP NEXT";
				badgeCol = pal.accentGold;
				chipBorder = pal.accentGold;
				chipFill = IM_COL32(36, 33, 24, 236);
			}
			else if (e.queuePosition > 1u)
			{
				badge = "#" + std::to_string(e.queuePosition);
				badgeCol = IM_COL32(204, 214, 232, 255);
			}
			else if (e.watching)
			{
				badge = "WATCHING";
				badgeCol = IM_COL32(150, 206, 255, 255);
			}
			else
			{
				badge = "SIT OUT";
				badgeCol = pal.textSecondary;
			}
			if (e.isLocal)
				chipBorder = IM_COL32(255, 255, 255, 225);

			std::string namePart = e.displayName;
			if (e.watching && e.queuePosition > 0u)
				namePart += " (WATCH)";
			const std::string fullPrefix = badge + " ";
			const ImVec2 bpx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, fullPrefix.c_str());
			const ImVec2 npx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, namePart.c_str());
			const float maxChipW = std::clamp(196.0f * v.sc, 120.0f, 340.0f);
			const float chipW = std::min(maxChipW, std::round(bpx.x + npx.x + 18.0f * v.sc));
			const bool needOverflowReserve = (i + 1u < s4.roomBenchEntries.size());
			const float reserveW = needOverflowReserve ? (48.0f * v.sc) : 0.0f;
			if (cursorX + chipW + reserveW > rightLimit && drawn > 0u)
				break;

			v.dl->AddRectFilled(ImVec2(cursorX, chipY0), ImVec2(cursorX + chipW, chipY0 + chipH), chipFill, chipRad);
			v.dl->AddRect(ImVec2(cursorX, chipY0), ImVec2(cursorX + chipW, chipY0 + chipH), chipBorder, chipRad, 0, e.isLocal ? 1.6f : 1.1f);
			v.dl->PushClipRect(ImVec2(cursorX + 6.0f * v.sc, chipY0), ImVec2(cursorX + chipW - 6.0f * v.sc, chipY0 + chipH), true);
			const float ty = std::round(chipY0 + (chipH - bpx.y) * 0.5f);
			const float tx = std::round(cursorX + 9.0f * v.sc);
			AddShadowText(v.dl, chipFont, txtSz, ImVec2(tx, ty), badgeCol, fullPrefix.c_str());
			AddShadowText(v.dl, chipFont, txtSz, ImVec2(tx + bpx.x, ty), pal.textPrimary, namePart.c_str());
			v.dl->PopClipRect();

			cursorX += chipW + chipGap;
			++drawn;
		}

		const size_t remaining = (s4.roomBenchEntries.size() > drawn) ? (s4.roomBenchEntries.size() - drawn) : 0u;
		if (remaining > 0u && cursorX + 36.0f * v.sc <= rightLimit)
		{
			const std::string moreTxt = "+" + std::to_string(remaining);
			const ImVec2 mpx = chipFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, moreTxt.c_str());
			const float mw = std::round(mpx.x + 14.0f * v.sc);
			v.dl->AddRectFilled(ImVec2(cursorX, chipY0), ImVec2(cursorX + mw, chipY0 + chipH), IM_COL32(28, 34, 48, 228), chipRad);
			v.dl->AddRect(ImVec2(cursorX, chipY0), ImVec2(cursorX + mw, chipY0 + chipH), IM_COL32(255, 255, 255, 76), chipRad, 0, 1.0f);
			AddShadowText(v.dl, chipFont, txtSz,
				ImVec2(std::round(cursorX + 7.0f * v.sc), std::round(chipY0 + (chipH - mpx.y) * 0.5f)),
				pal.textPrimary, moreTxt.c_str());
		}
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

	// Crisp geometric Smash 4 Wii U wrench glyph (45 deg diagonal mechanic's wrench with open C-jaw
	// at upper-left and rounded butt at lower-right) rendered cleanly at any scale via ImDrawList.
	void DrawSmash4WrenchGlyph(ImDrawList* dl, float cx, float cy, float sz, ImU32 inkCol, ImU32 cutoutCol)
	{
		const float r = sz * 0.5f;
		// Diagonal handle shaft (from head center toward lower-right)
		const float xA = cx - r * 0.28f;
		const float yA = cy - r * 0.28f;
		const float xB = cx + r * 0.66f;
		const float yB = cy + r * 0.66f;
		const float hw = r * 0.25f; // perpendicular half-width along (-0.707, +0.707)
		const float px = -hw * 0.7071f;
		const float py = hw * 0.7071f;
		const ImVec2 shaft[4] = {
			ImVec2(xA + px, yA + py),
			ImVec2(xA - px, yA - py),
			ImVec2(xB - px, yB - py),
			ImVec2(xB + px, yB + py),
		};
		dl->AddConvexPolyFilled(shaft, 4, inkCol);
		dl->AddCircleFilled(ImVec2(xB, yB), hw * 1.12f, inkCol, 12);
		dl->AddCircleFilled(ImVec2(xB, yB), std::max(1.0f, hw * 0.36f), cutoutCol, 8);

		// Open-end C-jaw head at upper-left
		const float hx = cx - r * 0.36f;
		const float hy = cy - r * 0.36f;
		const float hr = r * 0.52f;
		dl->AddCircleFilled(ImVec2(hx, hy), hr, inkCol, 16);

		// Diagonal jaw mouth cutout carved in pill face color
		const float mx0 = hx - hr * 0.24f;
		const float my0 = hy - hr * 0.24f;
		const float mx1 = hx - hr * 1.08f;
		const float my1 = hy - hr * 1.08f;
		const float jw = hr * 0.44f;
		const float jpx = -jw * 0.7071f;
		const float jpy = jw * 0.7071f;
		const ImVec2 jawCut[4] = {
			ImVec2(mx0 + jpx, my0 + jpy),
			ImVec2(mx0 - jpx, my0 - jpy),
			ImVec2(mx1 - jpx, my1 - jpy),
			ImVec2(mx1 + jpx, my1 + jpy),
		};
		dl->AddConvexPolyFilled(jawCut, 4, cutoutCol);
	}

	// Native Smash 4 directional B vector symbol:
	//   row 0 = Neutral B (dot + B disc)
	//   row 1 = Side B    (left/right opposed arrows + B disc)
	//   row 2 = Up B      (up arrow + B disc)
	//   row 3 = Down B    (down arrow + B disc)
	void DrawDirectionalBSymbol(ImDrawList* dl, ImFont* folkFont, float sc,
	                            float x0, float cy, uint8_t specialSlot, bool activeRow)
	{
		const ImU32 inkCol = IM_COL32(10, 11, 14, 255);
		const ImU32 pipCol = activeRow ? IM_COL32(255, 206, 57, 255) : IM_COL32(230, 234, 242, 235);
		const float dirCx = std::round(x0 + 6.8f * sc);
		const float rowCy = std::round(cy);

		auto drawOutlinedTri = [&](ImVec2 a, ImVec2 b, ImVec2 c) {
			// ImGui AddTriangleFilled requires clockwise winding in screen space (y-down) so
			// anti-aliased fringes extrude cleanly outward rather than inverting into edge bars.
			const float cross = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
			if (cross < 0.0f)
				std::swap(b, c);
			dl->AddTriangle(a, b, c, inkCol, std::max(1.8f, 2.2f * sc));
			dl->AddTriangleFilled(a, b, c, pipCol);
		};

		if (specialSlot == 0u)
		{
			// Neutral dot pip
			const float dotR = std::max(2.6f, 3.3f * sc);
			dl->AddCircleFilled(ImVec2(dirCx, rowCy), dotR + std::max(1.0f, 1.2f * sc), inkCol, 14);
			dl->AddCircleFilled(ImVec2(dirCx, rowCy), dotR, pipCol, 14);
		}
		else if (specialSlot == 1u)
		{
			// Side opposed left + right arrows
			const float tipOut = 5.8f * sc;
			const float baseIn = 1.0f * sc;
			const float halfH = 3.6f * sc;
			drawOutlinedTri(
				ImVec2(dirCx - tipOut, rowCy),
				ImVec2(dirCx - baseIn, rowCy - halfH),
				ImVec2(dirCx - baseIn, rowCy + halfH));
			drawOutlinedTri(
				ImVec2(dirCx + tipOut, rowCy),
				ImVec2(dirCx + baseIn, rowCy - halfH),
				ImVec2(dirCx + baseIn, rowCy + halfH));
		}
		else if (specialSlot == 2u)
		{
			// Up arrow
			const float halfW = 4.4f * sc;
			drawOutlinedTri(
				ImVec2(dirCx, rowCy - 4.6f * sc),
				ImVec2(dirCx - halfW, rowCy + 3.4f * sc),
				ImVec2(dirCx + halfW, rowCy + 3.4f * sc));
		}
		else
		{
			// Down arrow
			const float halfW = 4.4f * sc;
			drawOutlinedTri(
				ImVec2(dirCx, rowCy + 4.6f * sc),
				ImVec2(dirCx - halfW, rowCy - 3.4f * sc),
				ImVec2(dirCx + halfW, rowCy - 3.4f * sc));
		}

		// Circular Smash 4 crimson B button disc
		const float bCx = std::round(x0 + 21.5f * sc);
		const float bR = std::max(6.4f, 7.6f * sc);
		const ImU32 discCol = activeRow ? IM_COL32(218, 34, 42, 255) : IM_COL32(166, 36, 44, 240);
		dl->AddCircleFilled(ImVec2(bCx, rowCy), bR + std::max(1.3f, 1.6f * sc), inkCol, 20);
		dl->AddCircleFilled(ImVec2(bCx, rowCy), bR, discCol, 20);
		// Subtle glossy upper cap highlight matching Smash 4 circular button discs
		dl->AddCircleFilled(ImVec2(bCx, rowCy - bR * 0.28f), bR * 0.54f, IM_COL32(255, 210, 210, 52), 14);

		const float bSz = std::clamp(11.0f * sc, 9.5f, 26.0f);
		const ImVec2 bTsz = folkFont->CalcTextSizeA(bSz, FLT_MAX, 0.0f, "B");
		const float bx = std::round(bCx - bTsz.x * 0.5f);
		const float by = std::round(rowCy - bTsz.y * 0.5f);
		AddShadowText(dl, folkFont, bSz, ImVec2(bx, by), IM_COL32(255, 255, 255, 255), "B", nullptr, 220);
	}

	// Fixed tabular cell width and ink-centered drawing for 4-digit Mii specials codes
	// (e.g. "3133", "2122", "1111") so narrow glyphs like '1' keep visually even spacing.
	float CalcTabularSpecialsCodeCellWidth(ImFont* font, float fontSz)
	{
		const float w1 = font->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, "1").x;
		const float w2 = font->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, "2").x;
		const float w3 = font->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, "3").x;
		return std::round(std::max({ w1, w2, w3 }));
	}

	float CalcGlyphInkCenterOffset(ImFont* font, float fontSz, char ch)
	{
		char buf[2] = { ch, '\0' };
		const float scale = fontSz / std::max(1.0f, font->FontSize);
		if (const ImFontGlyph* g = font->FindGlyphNoFallback(static_cast<ImWchar>(static_cast<unsigned char>(ch))))
		{
			if (g->X1 > g->X0)
				return 0.5f * (g->X0 + g->X1) * scale;
		}
		return font->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, buf).x * 0.5f;
	}

	void DrawTabularSpecialsCode(ImDrawList* dl, ImFont* font, float fontSz,
	                             float x0, float y0, float cellW, ImU32 col, const char code[5])
	{
		for (int i = 0; i < 4; ++i)
		{
			char buf[2] = { code[i], '\0' };
			const float cellCenterX = x0 + (static_cast<float>(i) + 0.5f) * cellW;
			const float drawX = std::round(cellCenterX - CalcGlyphInkCenterOffset(font, fontSz, code[i]));
			dl->AddText(font, fontSz, ImVec2(drawX, y0), col, buf, buf + 1);
		}
	}

	// Live CSS Mii Fighter Specials (1111..3333) native card-bound UI:
	// - Idle (Closed): ONE compact native-styled Smash 4 [Wrench 2122] badge tucked cleanly into
	//   the top-left corner of the player's CSS card (100% clear of face/chest/arm cannon, P1 +
	//   costume ring, and bottom fighter nameplate; zero "SPECIALS" clutter; locked/Ready state
	//   hides the wrench edit cue and shows a calm dimmed 2122 readout only).
	// - Open: Card-bound 4-row Smash 4 picker strictly inside the portrait frame (keeping top P1
	//   badge and bottom Tag bar anchored), showing directional B symbols, bold Folk 1/2/3 digits,
	//   and all 36 retail Smash 4 Wii U English move names with gold selection frame + < > arrows.
	void RenderCssMiiSpecialsCard(const ViewportCtx& v,
	                              const Smash4Online::CssMiiSpecialsLayout& layout,
	                              bool readOnly,
	                              bool pickerOpen,
	                              bool handHoveredBadge,
	                              bool allowMouse,
	                              bool allowOutsideClickClose,
	                              uint8_t miiClass,
	                              const std::array<uint8_t, 4>& specials,
	                              uint8_t focusedRowIn,
	                              int offlineSlotIdx,
	                              bool& prevMouseHoveredBadge)
	{
		auto enqueueEvent = [offlineSlotIdx](Smash4Online::CssMiiSpecialsUiEventKind kind,
		                                     uint8_t rowIdx = 0u,
		                                     int delta = 0) noexcept {
			if (offlineSlotIdx >= 0)
				(void)Smash4Online::EnqueueOfflineCssMiiSpecialsUiEvent(offlineSlotIdx, kind, rowIdx, delta);
			else
				(void)Smash4Online::EnqueueCssMiiSpecialsUiEvent(kind, rowIdx, delta);
		};

		const ImVec2 mp = ImGui::GetMousePos();
		const ImU32 kInkBlack = IM_COL32(10, 11, 14, 255);
		const ImU32 kSmashGold = IM_COL32(255, 206, 57, 255);

		// Format 4-digit Smasher shorthand ("2122") with zero heap allocations.
		char codeStr[5] = {};
		for (int i = 0; i < 4; ++i)
		{
			const uint8_t d = static_cast<uint8_t>(std::min<uint8_t>(specials[static_cast<size_t>(i)], 2u) + 1u);
			codeStr[i] = static_cast<char>('0' + d);
		}
		codeStr[4] = '\0';

		// 1. Native Smash 4 [Wrench 2122] Badge (Idle or Open Live Header; Locked Readout when Ready).
		//    In Teams/2v2 CSS, idle, locked, and open states share ONE fixed top-center slot between
		//    the native Team ribbon and top-right P1..P4 emblem above pickerRect (zero jump on toggle).
		const auto& baseBadge = readOnly
			? layout.badgeLockedRect
			: (pickerOpen ? layout.openBadgeRect : layout.badgeRect);
		const bool badgeHoveredByMouse = allowMouse && baseBadge.Contains(mp.x, mp.y, 2.0f * v.sc);
		if (!pickerOpen && allowMouse && badgeHoveredByMouse && !prevMouseHoveredBadge)
		{
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::HoverTick);
		}
		prevMouseHoveredBadge = (!pickerOpen && allowMouse && badgeHoveredByMouse);

		if (allowMouse && badgeHoveredByMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::ToggleOpen);
		}

		const bool badgeHovered = !readOnly && (handHoveredBadge || badgeHoveredByMouse);
		const bool badgeActive = !readOnly && (badgeHovered || pickerOpen);
		const float badgeScale = (badgeHovered && !pickerOpen) ? 1.06f : 1.0f;
		const float bcx = (baseBadge.x0 + baseBadge.x1) * 0.5f;
		const float bcy = (baseBadge.y0 + baseBadge.y1) * 0.5f;
		const float halfBW = baseBadge.Width() * 0.5f * badgeScale;
		const float halfBH = baseBadge.Height() * 0.5f * badgeScale;
		const float bx0 = std::round(bcx - halfBW);
		const float by0 = std::round(bcy - halfBH);
		const float bx1 = std::round(bcx + halfBW);
		const float by1 = std::round(bcy + halfBH);
		const float bw = bx1 - bx0;
		const float bh = by1 - by0;
		const float bRad = bh * 0.5f;

		// Subtle grounded drop shadow + native gold hover halo when hovered/active.
		v.dl->AddRectFilled(
			ImVec2(bx0 + 1.0f, by0 + 2.0f * v.sc),
			ImVec2(bx1 + 1.0f, by1 + 2.0f * v.sc),
			IM_COL32(0, 0, 0, readOnly ? 84 : 132), bRad);
		if (badgeActive)
		{
			const float glowPad = std::max(2.0f, 2.5f * v.sc);
			v.dl->AddRect(
				ImVec2(bx0 - glowPad, by0 - glowPad),
				ImVec2(bx1 + glowPad, by1 + glowPad),
				IM_COL32(255, 206, 57, 170), bRad + glowPad, 0, std::max(2.2f, 2.6f * v.sc));
		}

		const ImU32 badgeFill = readOnly
			? IM_COL32(194, 198, 208, 222)
			: (badgeActive ? IM_COL32(255, 248, 212, 255) : IM_COL32(246, 245, 241, 252));
		const ImU32 badgeInk = readOnly ? IM_COL32(38, 42, 52, 228) : IM_COL32(18, 20, 26, 255);
		const float outerInkW = std::max(2.0f, (readOnly ? 2.1f : 2.6f) * v.sc);

		v.dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), badgeFill, bRad);
		// Subtle glossy upper bevel sheen matching retail Smash 4 Tag/card pills.
		if (!readOnly)
		{
			const float sheenInset = std::max(bRad * 0.65f, 8.0f * v.sc);
			v.dl->AddLine(
				ImVec2(bx0 + sheenInset, by0 + 2.0f * v.sc),
				ImVec2(bx1 - sheenInset, by0 + 2.0f * v.sc),
				IM_COL32(255, 255, 255, badgeActive ? 235 : 210), std::max(1.0f, 1.2f * v.sc));
		}
		if (badgeActive)
		{
			const float inOff = std::max(1.5f, 1.8f * v.sc);
			v.dl->AddRect(
				ImVec2(bx0 + inOff, by0 + inOff),
				ImVec2(bx1 - inOff, by1 - inOff),
				kSmashGold, std::max(1.0f, bRad - inOff), 0, std::max(1.5f, 1.8f * v.sc));
		}
		v.dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1),
			readOnly ? IM_COL32(10, 11, 14, 215) : kInkBlack, bRad, 0, outerInkW);

		const float codeSz = std::clamp(15.2f * v.sc * badgeScale, 11.5f, 38.0f);
		ImFont* const folkFont = v.pickFolk(codeSz);
		const float digitCellW = CalcTabularSpecialsCodeCellWidth(folkFont, codeSz);
		const float codeW = digitCellW * 4.0f;
		const float codeH = folkFont->CalcTextSizeA(codeSz, FLT_MAX, 0.0f, "3").y;
		if (readOnly)
		{
			// Locked / Ready: hide wrench edit cue cleanly, show centered locked 2122 readout only.
			const float tx = std::round(bx0 + (bw - codeW) * 0.5f);
			const float ty = std::round(by0 + (bh - codeH) * 0.5f);
			DrawTabularSpecialsCode(v.dl, folkFont, codeSz, tx, ty, digitCellW, badgeInk, codeStr);
		}
		else
		{
			const float wrenchSz = std::clamp(13.0f * v.sc * badgeScale, 10.0f, 32.0f);
			const float gap = std::round(4.5f * v.sc * badgeScale);
			const float contentW = wrenchSz + gap + codeW;
			const float startX = std::round(bx0 + (bw - contentW) * 0.5f);
			DrawSmash4WrenchGlyph(
				v.dl,
				startX + wrenchSz * 0.5f,
				by0 + bh * 0.5f,
				wrenchSz,
				badgeInk,
				badgeFill);
			const float tx = std::round(startX + wrenchSz + gap);
			const float ty = std::round(by0 + (bh - codeH) * 0.5f);
			DrawTabularSpecialsCode(v.dl, folkFont, codeSz, tx, ty, digitCellW, badgeInk, codeStr);
		}

		// 2. Open State: Card-Bound 4-Row Smash 4 Picker Inside Portrait Frame (below P1, above Tag bar).
		if (!pickerOpen)
			return;

		const auto& pr = layout.pickerRect;
		const float px0 = std::round(pr.x0);
		const float py0 = std::round(pr.y0);
		const float px1 = std::round(pr.x1);
		const float py1 = std::round(pr.y1);
		const float pRad = std::round(7.0f * v.sc);

		// Close cleanly when clicking outside both the picker frame and the header badge.
		if (allowMouse && allowOutsideClickClose &&
		    (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) &&
		    !pr.Contains(mp.x, mp.y) && !baseBadge.Contains(mp.x, mp.y, 2.0f * v.sc))
		{
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::Close);
		}

		// Solid opaque Smash 4 card-flip container with bold #0A0B0E outline & subtle inner silver rim.
		v.dl->AddRectFilled(
			ImVec2(px0 + 1.5f * v.sc, py0 + 2.5f * v.sc),
			ImVec2(px1 + 1.5f * v.sc, py1 + 2.5f * v.sc),
			IM_COL32(0, 0, 0, 152), pRad);
		v.dl->AddRectFilled(ImVec2(px0, py0), ImVec2(px1, py1), IM_COL32(22, 24, 31, 250), pRad);
		v.dl->AddRect(
			ImVec2(px0 + 1.5f, py0 + 1.5f),
			ImVec2(px1 - 1.5f, py1 - 1.5f),
			IM_COL32(224, 228, 238, 84), std::max(1.0f, pRad - 1.5f), 0, 1.0f);
		v.dl->AddRect(ImVec2(px0, py0), ImVec2(px1, py1), kInkBlack, pRad, 0, std::max(2.4f, 2.8f * v.sc));

		const uint8_t focusedRow = static_cast<uint8_t>(focusedRowIn & 3u);
		const float rowDigSz = std::clamp(16.0f * v.sc, 12.0f, 38.0f);
		const float baseNameSz = std::clamp(13.0f * v.sc, 10.5f, 32.0f);
		ImFont* const rowDigFont = v.pickFolk(rowDigSz);
		ImFont* const rowBFont = v.pickFolk(std::clamp(11.0f * v.sc, 9.5f, 26.0f));

		for (uint8_t r = 0u; r < 4u; ++r)
		{
			const auto& rl = layout.rows[r];
			const float rx0 = std::round(rl.rowRect.x0);
			const float ry0 = std::round(rl.rowRect.y0);
			const float rx1 = std::round(rl.rowRect.x1);
			const float ry1 = std::round(rl.rowRect.y1);
			const float rCy = (ry0 + ry1) * 0.5f;
			const float rRad = std::round(5.0f * v.sc);

			const bool isFocused = (r == focusedRow);
			const bool rowHovered = allowMouse && rl.rowRect.Contains(mp.x, mp.y);
			const bool leftHovered = allowMouse && rl.leftArrowRect.Contains(mp.x, mp.y);
			const bool rightHovered = allowMouse && rl.rightArrowRect.Contains(mp.x, mp.y);

			if (rowHovered)
			{
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					if (leftHovered)
						enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleRow, r, -1);
					else
						enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleRow, r, +1);
				}
				else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
				{
					enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleRow, r, -1);
				}
			}

			// Row tile background + Smash 4 gold selection frame on active row.
			const ImU32 rowFill = isFocused
				? IM_COL32(48, 52, 66, 255)
				: (rowHovered ? IM_COL32(38, 41, 52, 248) : IM_COL32(30, 33, 42, 246));
			v.dl->AddRectFilled(ImVec2(rx0, ry0), ImVec2(rx1, ry1), rowFill, rRad);
			if (isFocused)
			{
				// Subtle top warm highlight inside selected row + bold Smash 4 gold selection border.
				v.dl->AddLine(
					ImVec2(rx0 + rRad, ry0 + 2.0f),
					ImVec2(rx1 - rRad, ry0 + 2.0f),
					IM_COL32(255, 226, 128, 86), 1.0f);
				v.dl->AddRect(
					ImVec2(rx0, ry0), ImVec2(rx1, ry1),
					kSmashGold, rRad, 0, std::max(2.0f, 2.2f * v.sc));
			}
			else if (rowHovered)
			{
				v.dl->AddRect(
					ImVec2(rx0, ry0), ImVec2(rx1, ry1),
					IM_COL32(236, 240, 248, 108), rRad, 0, 1.1f);
			}
			else
			{
				v.dl->AddRect(
					ImVec2(rx0, ry0), ImVec2(rx1, ry1),
					IM_COL32(10, 11, 14, 210), rRad, 0, 1.2f);
			}

			// 2a. Native Smash 4 directional B visual symbol (zero "Neutral Special" text wall).
			DrawDirectionalBSymbol(v.dl, rowBFont, v.sc, rx0 + 2.5f * v.sc, rCy, r, isFocused);

			// 2b. Left & Right < > cycling arrows (bright Smash 4 gold on active row).
			const float triHalfH = std::max(3.6f, 4.4f * v.sc);
			const float triW = std::max(4.4f, 5.4f * v.sc);
			const ImU32 leftArrowCol = leftHovered
				? IM_COL32(255, 255, 255, 255)
				: (isFocused ? kSmashGold : IM_COL32(138, 144, 160, rowHovered ? 225 : 155));
			const ImU32 rightArrowCol = rightHovered
				? IM_COL32(255, 255, 255, 255)
				: (isFocused ? kSmashGold : IM_COL32(138, 144, 160, rowHovered ? 225 : 155));
			{
				const float lcx = std::round((rl.leftArrowRect.x0 + rl.leftArrowRect.x1) * 0.5f);
				const ImVec2 a(lcx - triW * 0.5f, rCy);
				const ImVec2 b(lcx + triW * 0.5f, rCy - triHalfH);
				const ImVec2 c(lcx + triW * 0.5f, rCy + triHalfH);
				v.dl->AddTriangle(a, b, c, kInkBlack, 1.8f);
				v.dl->AddTriangleFilled(a, b, c, leftArrowCol);
			}
			{
				const float rcx = std::round((rl.rightArrowRect.x0 + rl.rightArrowRect.x1) * 0.5f);
				// Clockwise winding in screen space (y-down): tip -> bottom-left -> top-left.
				const ImVec2 a(rcx + triW * 0.5f, rCy);
				const ImVec2 b(rcx - triW * 0.5f, rCy + triHalfH);
				const ImVec2 c(rcx - triW * 0.5f, rCy - triHalfH);
				v.dl->AddTriangle(a, b, c, kInkBlack, 1.8f);
				v.dl->AddTriangleFilled(a, b, c, rightArrowCol);
			}

			// 2c. Bold Folk digit (1 / 2 / 3), optically ink-centered in a fixed column.
			const uint8_t moveIdx = std::min<uint8_t>(specials[r], 2u);
			const char digCh = static_cast<char>('1' + moveIdx);
			char digBuf[2] = { digCh, '\0' };
			const ImVec2 dsz = rowDigFont->CalcTextSizeA(rowDigSz, FLT_MAX, 0.0f, digBuf);
			const float digColX0 = std::round(rl.leftArrowRect.x1 + 1.0f * v.sc);
			const float digColW = std::round(15.0f * v.sc);
			const float dx = std::round(digColX0 + digColW * 0.5f - CalcGlyphInkCenterOffset(rowDigFont, rowDigSz, digCh));
			const float dy = std::round(rCy - dsz.y * 0.5f);
			const ImU32 digCol = isFocused ? kSmashGold : IM_COL32(236, 239, 245, 248);
			AddShadowText(v.dl, rowDigFont, rowDigSz, ImVec2(dx, dy), digCol, digBuf, nullptr, 230);

			// 2d. Authentic retail Smash 4 Wii U move name in clean Gothic (auto-fit width, zero clipping).
			const char* moveName = Smash4Online::CssMiiSpecialMoveName(miiClass, r, moveIdx);
			const float nameX0 = std::round(digColX0 + digColW + 4.0f * v.sc);
			const float nameX1 = std::round(rl.rightArrowRect.x0 - 2.0f * v.sc);
			const float availNameW = std::max(40.0f * v.sc, nameX1 - nameX0);
			float nameSz = baseNameSz;
			ImFont* nameFont = v.pickGothic(nameSz);
			ImVec2 nsz = nameFont->CalcTextSizeA(nameSz, FLT_MAX, 0.0f, moveName);
			if (nsz.x > availNameW && nsz.x > 1.0f)
			{
				const float shrink = std::max(0.76f, availNameW / nsz.x);
				nameSz = std::max(9.5f, baseNameSz * shrink);
				nameFont = v.pickGothic(nameSz);
				nsz = nameFont->CalcTextSizeA(nameSz, FLT_MAX, 0.0f, moveName);
			}
			const ImU32 nameCol = isFocused ? IM_COL32(255, 255, 255, 255) : IM_COL32(206, 212, 224, 244);
			v.dl->PushClipRect(ImVec2(nameX0, ry0), ImVec2(nameX1, ry1), true);
			AddShadowText(
				v.dl, nameFont, nameSz,
				ImVec2(nameX0, std::round(rCy - nsz.y * 0.5f)),
				nameCol, moveName, nullptr, 225);
			v.dl->PopClipRect();
		}
	}

	// Generalized card-bound All-Fighter Loadout Editor (Room Custom Fighters + Equipment + Saved Presets).
	// Reuses the exact approved Mii Specials card-bound Smash 4 visual grammar inside layout.pickerRect.
	void RenderCssAllFighterLoadoutCard(const ViewportCtx& v,
	                                    const Smash4Online::CssMiiSpecialsLayout& layout,
	                                    const Smash4Online::OverlayHudState& s4,
	                                    bool allowMouse,
	                                    bool& prevMouseHoveredBadge)
	{
		auto enqueueEvent = [](Smash4Online::CssMiiSpecialsUiEventKind kind,
		                       uint8_t rowIdx = 0u,
		                       int delta = 0) noexcept {
			(void)Smash4Online::EnqueueCssMiiSpecialsUiEvent(kind, rowIdx, delta);
		};

		const ImVec2 mp = ImGui::GetMousePos();
		const ImU32 kInkBlack = IM_COL32(10, 11, 14, 255);
		const ImU32 kSmashGold = IM_COL32(255, 206, 57, 255);
		const bool readOnly = s4.cssMiiSpecialsReadOnly;
		const bool pickerOpen = !readOnly && s4.cssMiiSpecialsPickerOpen;

		char codeStr[5] = {};
		bool specialsCustomized = false;
		for (int i = 0; i < 4; ++i)
		{
			const uint8_t mv = std::min<uint8_t>(s4.cssMiiSpecials[static_cast<size_t>(i)], 2u);
			if (mv != 0u)
				specialsCustomized = true;
			codeStr[i] = static_cast<char>('1' + mv);
		}
		codeStr[4] = '\0';

		const bool hasNonDefaultEqSuffix =
			!s4.cssLoadoutBadgeSuffix.empty() && s4.cssLoadoutBadgeSuffix != "Custom";
		std::string badgeTxt;
		if (s4.cssLoadoutSpecialsAllowed && specialsCustomized && hasNonDefaultEqSuffix)
			badgeTxt = std::string(codeStr) + " | " + s4.cssLoadoutBadgeSuffix;
		else if (s4.cssLoadoutSpecialsAllowed && specialsCustomized)
			badgeTxt = codeStr;
		else if (hasNonDefaultEqSuffix)
			badgeTxt = s4.cssLoadoutBadgeSuffix;
		else
			badgeTxt = "Custom";

		const auto& baseBadge = readOnly
			? layout.badgeLockedRect
			: (pickerOpen ? layout.openBadgeRect : layout.badgeRect);
		const float codeSz = std::clamp(13.2f * v.sc, 10.5f, 30.0f);
		ImFont* const badgeFont = v.pickFolk(codeSz);
		const ImVec2 txtSz = badgeFont->CalcTextSizeA(codeSz, FLT_MAX, 0.0f, badgeTxt.c_str());
		const char* openBtnLbl = s4.localPadIsGc ? "Z" : "ZR";
		const float btnSz = std::clamp(11.8f * v.sc, 9.5f, 24.0f);
		const float btnW = readOnly ? 0.0f : CalcButtonBadgeWidth(v.small, v.icons, btnSz, openBtnLbl, s4.localPadIsGc);
		const float btnH = std::ceil(btnSz * 1.32f);
		const float gap = readOnly ? 0.0f : std::round(6.0f * v.sc);
		const float cardLeftSafe = layout.cardRect.x0 + std::round(10.0f * v.sc);
		const float cardRightSafe = layout.cardRect.x1 - std::round(10.0f * v.sc);
		const float maxCardBadgeW = std::max(72.0f * v.sc, cardRightSafe - cardLeftSafe);
		const float desiredW = std::clamp(btnW + gap + txtSz.x + 20.0f * v.sc, 78.0f * v.sc, maxCardBadgeW);
		const float desiredH = std::max(baseBadge.Height(), btnH + 8.0f * v.sc);
		auto adjBadge = baseBadge;
		adjBadge.y0 = std::round(layout.portraitRect.y0 + 8.0f * v.sc);
		adjBadge.y1 = adjBadge.y0 + std::round(desiredH);
		if (s4.cssMiiSpecialsHasTeamFlag)
		{
			const float bcx = (baseBadge.x0 + baseBadge.x1) * 0.5f;
			adjBadge.x0 = std::clamp(bcx - desiredW * 0.5f, cardLeftSafe, std::max(cardLeftSafe, cardRightSafe - desiredW));
		}
		else
		{
			adjBadge.x0 = cardLeftSafe;
		}
		adjBadge.x1 = std::min(cardRightSafe, adjBadge.x0 + desiredW);

		const bool badgeHoveredByMouse = allowMouse && adjBadge.Contains(mp.x, mp.y, 4.0f * v.sc);
		if (!pickerOpen && allowMouse && badgeHoveredByMouse && !prevMouseHoveredBadge)
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::HoverTick);
		prevMouseHoveredBadge = (!pickerOpen && allowMouse && badgeHoveredByMouse);
		if (allowMouse && badgeHoveredByMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::ToggleOpen);

		const bool badgeHovered = !readOnly && (s4.cssMiiSpecialsBadgeHovered || badgeHoveredByMouse);
		const bool badgeActive = !readOnly && (badgeHovered || pickerOpen);
		const float bx0 = std::round(adjBadge.x0);
		const float by0 = std::round(adjBadge.y0);
		const float bx1 = std::round(adjBadge.x1);
		const float by1 = std::round(adjBadge.y1);
		const float bw = bx1 - bx0;
		const float bh = by1 - by0;
		const float bcy = (by0 + by1) * 0.5f;
		const float bRad = bh * 0.5f;

		v.dl->AddRectFilled(ImVec2(bx0 + 1.0f, by0 + 2.0f * v.sc), ImVec2(bx1 + 1.0f, by1 + 2.0f * v.sc),
			IM_COL32(0, 0, 0, readOnly ? 84 : 140), bRad);
		const ImU32 badgeFill = readOnly
			? IM_COL32(36, 40, 50, 224)
			: (badgeActive ? IM_COL32(46, 51, 66, 252) : IM_COL32(22, 25, 34, 244));
		const ImU32 badgeRim = badgeActive ? kSmashGold : IM_COL32(220, 226, 238, 128);
		const ImU32 badgeTxtCol = readOnly
			? IM_COL32(178, 184, 198, 228)
			: (badgeActive ? kSmashGold : IM_COL32(246, 248, 252, 255));
		v.dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), badgeFill, bRad);
		v.dl->AddRect(ImVec2(bx0 + 1.4f, by0 + 1.4f), ImVec2(bx1 - 1.4f, by1 - 1.4f),
			badgeRim, std::max(1.0f, bRad - 1.4f), 0, badgeActive ? 1.8f : 1.1f);
		v.dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), kInkBlack, bRad, 0, std::max(2.0f, 2.4f * v.sc));

		const float contentW = btnW + gap + txtSz.x;
		float tx = std::round(bx0 + (bw - contentW) * 0.5f);
		if (!readOnly)
		{
			const ImU32 btnBg = s4.localPadIsGc ? IM_COL32(78, 66, 178, 248) : IM_COL32(58, 64, 80, 248);
			tx += DrawButtonBadge(v.dl, v.small, v.icons, btnSz,
				ImVec2(tx, std::round(bcy - btnH * 0.5f)),
				openBtnLbl, btnBg, IM_COL32(255, 255, 255, 255), s4.localPadIsGc) + gap;
		}
		v.dl->PushClipRect(ImVec2(bx0 + 4.0f, by0), ImVec2(bx1 - 4.0f, by1), true);
		AddShadowText(v.dl, badgeFont, codeSz, ImVec2(tx, std::round(bcy - txtSz.y * 0.5f)), badgeTxtCol, badgeTxt.c_str(), nullptr, 220);
		v.dl->PopClipRect();

		if (!pickerOpen)
			return;

		const auto& pr = layout.pickerRect;
		const float px0 = std::round(pr.x0);
		const float py0 = std::round(std::max(pr.y0, by1 + 4.0f * v.sc));
		const float px1 = std::round(pr.x1);
		const float py1 = std::round(pr.y1);
		const float pRad = std::round(7.0f * v.sc);

		if (allowMouse &&
		    (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) &&
		    !(mp.x >= px0 && mp.x <= px1 && mp.y >= py0 && mp.y <= py1) &&
		    !adjBadge.Contains(mp.x, mp.y, 4.0f * v.sc))
		{
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::Close);
		}

		v.dl->AddRectFilled(ImVec2(px0 + 1.5f * v.sc, py0 + 2.5f * v.sc), ImVec2(px1 + 1.5f * v.sc, py1 + 2.5f * v.sc),
			IM_COL32(0, 0, 0, 152), pRad);
		v.dl->AddRectFilled(ImVec2(px0, py0), ImVec2(px1, py1), IM_COL32(22, 24, 31, 252), pRad);
		v.dl->AddRect(ImVec2(px0 + 1.5f, py0 + 1.5f), ImVec2(px1 - 1.5f, py1 - 1.5f),
			IM_COL32(224, 228, 238, 84), std::max(1.0f, pRad - 1.5f), 0, 1.0f);
		v.dl->AddRect(ImVec2(px0, py0), ImVec2(px1, py1), kInkBlack, pRad, 0, std::max(2.4f, 2.8f * v.sc));

		// Compact sub-tabs inside pickerRect (SPECIALS | EQUIPMENT | PRESETS)
		struct SubTab { uint8_t id; const char* lbl; };
		std::vector<SubTab> tabs;
		if (s4.cssLoadoutSpecialsAllowed) tabs.push_back({ 0u, "SPECIALS" });
		if (s4.cssLoadoutEquipTabVisible) tabs.push_back({ 1u, "EQUIPMENT" });
		tabs.push_back({ 2u, "PRESETS" });

		const float pad = std::round(5.0f * v.sc);
		const float tabBarH = std::round(21.0f * v.sc);
		float bodyY0 = py0 + pad;
		if (tabs.size() > 1u)
		{
			const float lrSz = std::clamp(10.0f * v.sc, 8.5f, 18.0f);
			const float lW = CalcButtonBadgeWidth(v.small, v.icons, lrSz, "L", s4.localPadIsGc);
			const float rW = CalcButtonBadgeWidth(v.small, v.icons, lrSz, "R", s4.localPadIsGc);
			const float lrH = std::ceil(lrSz * 1.32f);
			const float lrY = std::round(bodyY0 + (tabBarH - lrH) * 0.5f);
			DrawButtonBadge(v.dl, v.small, v.icons, lrSz, ImVec2(px0 + pad, lrY),
				"L", IM_COL32(52, 56, 68, 240), IM_COL32(242, 246, 252, 255), s4.localPadIsGc);
			DrawButtonBadge(v.dl, v.small, v.icons, lrSz, ImVec2(px1 - pad - rW, lrY),
				"R", IM_COL32(52, 56, 68, 240), IM_COL32(242, 246, 252, 255), s4.localPadIsGc);

			const float tGap = std::round(3.5f * v.sc);
			const float tabsX0 = px0 + pad + lW + std::round(4.0f * v.sc);
			const float tabsX1 = px1 - pad - rW - std::round(4.0f * v.sc);
			const float tw = std::max(36.0f, (tabsX1 - tabsX0 - tGap * static_cast<float>(tabs.size() - 1u)) / static_cast<float>(tabs.size()));
			const float tSz = std::clamp(10.0f * v.sc, 8.5f, 19.0f);
			ImFont* const tFont = v.pickFolk(tSz);
			for (size_t i = 0u; i < tabs.size(); ++i)
			{
				const float tx0 = std::round(tabsX0 + static_cast<float>(i) * (tw + tGap));
				const float tx1 = std::round(tx0 + tw);
				const bool sel = (s4.cssLoadoutActiveTab == tabs[i].id);
				const bool hov = allowMouse && (mp.x >= tx0 && mp.x <= tx1 && mp.y >= bodyY0 && mp.y <= bodyY0 + tabBarH);
				if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::SelectTab, tabs[i].id, 0);
				v.dl->AddRectFilled(ImVec2(tx0, bodyY0), ImVec2(tx1, bodyY0 + tabBarH),
					sel ? IM_COL32(54, 59, 75, 255) : (hov ? IM_COL32(42, 46, 58, 240) : IM_COL32(30, 33, 42, 232)), std::round(4.0f * v.sc));
				v.dl->AddRect(ImVec2(tx0, bodyY0), ImVec2(tx1, bodyY0 + tabBarH),
					sel ? kSmashGold : kInkBlack, std::round(4.0f * v.sc), 0, sel ? 1.6f : 1.0f);
				const ImVec2 lsz = tFont->CalcTextSizeA(tSz, FLT_MAX, 0.0f, tabs[i].lbl);
				AddShadowText(v.dl, tFont, tSz,
					ImVec2(std::round(tx0 + (tw - lsz.x) * 0.5f), std::round(bodyY0 + (tabBarH - lsz.y) * 0.5f)),
					sel ? kSmashGold : IM_COL32(198, 204, 218, 242), tabs[i].lbl, nullptr, 200);
			}
			bodyY0 += tabBarH + std::round(3.5f * v.sc);
		}

		const float hintBarH = std::round(19.0f * v.sc);
		const float hintY0 = py1 - hintBarH;
		const float bodyY1 = hintY0 - std::round(3.0f * v.sc);
		const float bodyH = std::max(40.0f, bodyY1 - bodyY0);
		const float innerX0 = px0 + pad;
		const float innerX1 = px1 - pad;
		const float innerW = std::max(60.0f, innerX1 - innerX0);
		const bool isMii = (s4.cssLoadoutFighterId >= 1u && s4.cssLoadoutFighterId <= 3u);

		if (s4.cssLoadoutActiveTab == 0u) // SPECIALS
		{
			const float gapY = std::round(3.0f * v.sc);
			const float rowH = std::floor((bodyH - gapY * 3.0f) / 4.0f);
			const float digSz = std::clamp(rowH * 0.52f, 10.5f, 22.0f);
			const float nmSz = std::clamp(rowH * 0.46f, 9.5f, 19.0f);
			ImFont* const digFont = v.pickFolk(digSz);
			ImFont* const bFont = v.pickFolk(std::clamp(rowH * 0.40f, 9.0f, 17.0f));
			ImFont* const nmFont = v.pickGothic(nmSz);
			for (uint8_t r = 0u; r < 4u; ++r)
			{
				const float ry0 = std::round(bodyY0 + static_cast<float>(r) * (rowH + gapY));
				const float ry1 = ry0 + rowH;
				const float rCy = (ry0 + ry1) * 0.5f;
				const bool isFoc = (s4.cssLoadoutFocusedRow == r);
				const bool hov = allowMouse && (mp.x >= innerX0 && mp.x <= innerX1 && mp.y >= ry0 && mp.y <= ry1);
				if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleRow, r, (mp.x < innerX0 + innerW * 0.56f) ? -1 : +1);
				else if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
					enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleRow, r, -1);

				v.dl->AddRectFilled(ImVec2(innerX0, ry0), ImVec2(innerX1, ry1),
					isFoc ? IM_COL32(48, 52, 66, 255) : (hov ? IM_COL32(38, 41, 52, 248) : IM_COL32(30, 33, 42, 244)), std::round(4.0f * v.sc));
				v.dl->AddRect(ImVec2(innerX0, ry0), ImVec2(innerX1, ry1),
					isFoc ? kSmashGold : kInkBlack, std::round(4.0f * v.sc), 0, isFoc ? 1.8f : 1.1f);
				DrawDirectionalBSymbol(v.dl, bFont, v.sc, innerX0 + 3.0f * v.sc, rCy, r, isFoc);

				const uint8_t moveIdx = std::min<uint8_t>(s4.cssMiiSpecials[r], 2u);
				const float triH = std::max(3.5f, rowH * 0.20f);
				const float triW = std::max(4.0f, rowH * 0.22f);
				const ImU32 arrCol = isFoc ? kSmashGold : (hov ? IM_COL32(215, 222, 236, 220) : IM_COL32(142, 148, 164, 160));
				const float leftArrX = std::round(innerX0 + 48.0f * v.sc);
				const float rightArrX = std::round(innerX1 - 12.0f * v.sc);
				v.dl->AddTriangleFilled(ImVec2(leftArrX - triW * 0.5f, rCy), ImVec2(leftArrX + triW * 0.5f, rCy - triH), ImVec2(leftArrX + triW * 0.5f, rCy + triH), arrCol);
				v.dl->AddTriangleFilled(ImVec2(rightArrX + triW * 0.5f, rCy), ImVec2(rightArrX - triW * 0.5f, rCy + triH), ImVec2(rightArrX - triW * 0.5f, rCy - triH), arrCol);

				const float valX0 = leftArrX + triW * 0.5f + 6.0f * v.sc;
				const float valX1 = rightArrX - triW * 0.5f - 6.0f * v.sc;
				if (isMii)
				{
					char digBuf[2] = { static_cast<char>('1' + moveIdx), '\0' };
					const ImVec2 dsz = digFont->CalcTextSizeA(digSz, FLT_MAX, 0.0f, digBuf);
					AddShadowText(v.dl, digFont, digSz, ImVec2(std::round(valX0), std::round(rCy - dsz.y * 0.5f)),
						isFoc ? kSmashGold : IM_COL32(236, 239, 245, 248), digBuf, nullptr, 220);
					const std::string moveTxt = Smash4Online::CssMiiSpecialMoveName(s4.cssMiiSpecialsClass, r, moveIdx);
					const ImVec2 nsz = nmFont->CalcTextSizeA(nmSz, FLT_MAX, 0.0f, moveTxt.c_str());
					v.dl->PushClipRect(ImVec2(valX0 + dsz.x + 6.0f * v.sc, ry0), ImVec2(valX1, ry1), true);
					AddShadowText(v.dl, nmFont, nmSz, ImVec2(std::round(valX0 + dsz.x + 7.0f * v.sc), std::round(rCy - nsz.y * 0.5f)),
						isFoc ? IM_COL32(255, 255, 255, 255) : IM_COL32(206, 212, 224, 244), moveTxt.c_str(), nullptr, 215);
					v.dl->PopClipRect();
				}
				else
				{
					const std::string moveTxt = "Custom " + std::to_string(static_cast<unsigned>(moveIdx) + 1u);
					const ImVec2 nsz = nmFont->CalcTextSizeA(nmSz, FLT_MAX, 0.0f, moveTxt.c_str());
					const float cxTxt = std::round((valX0 + valX1 - nsz.x) * 0.5f);
					v.dl->PushClipRect(ImVec2(valX0, ry0), ImVec2(valX1, ry1), true);
					AddShadowText(v.dl, nmFont, nmSz, ImVec2(std::max(valX0, cxTxt), std::round(rCy - nsz.y * 0.5f)),
						isFoc ? kSmashGold : IM_COL32(234, 238, 246, 248), moveTxt.c_str(), nullptr, 215);
					v.dl->PopClipRect();
				}
			}
		}
		else if (s4.cssLoadoutActiveTab == 1u) // EQUIPMENT
		{
			const auto& eq = s4.cssLoadoutEquipment;
			const auto fmtStat = [](int16_t val) -> std::string {
				return (val > 0 ? "+" : "") + std::to_string(val);
			};
			const char* labels[6] = { "Attack", "Defense", "Speed", "Bonus 1", "Bonus 2", "Bonus 3" };
			std::string vals[6] = {
				fmtStat(eq.attack),
				fmtStat(eq.defense),
				fmtStat(eq.speed),
				smash4_online::equipment_bonus_name(eq.bonus_ids[0]),
				smash4_online::equipment_bonus_name(eq.bonus_ids[1]),
				smash4_online::equipment_bonus_name(eq.bonus_ids[2]),
			};
			const float gapY = std::round(2.5f * v.sc);
			const float rowH = std::floor((bodyH - gapY * 5.0f) / 6.0f);
			const float fSz = std::clamp(rowH * 0.56f, 9.0f, 17.0f);
			ImFont* const lFont = v.pickFolk(fSz);
			ImFont* const vFont = v.pickGothic(fSz);
			const bool statsLocked = !s4.cssLoadoutEquipReadOnly && (s4.cssLoadoutEquipStatCap == 0u);
			for (uint8_t r = 0u; r < 6u; ++r)
			{
				const float ry0 = std::round(bodyY0 + static_cast<float>(r) * (rowH + gapY));
				const float ry1 = ry0 + rowH;
				const float rCy = (ry0 + ry1) * 0.5f;
				const bool rowLocked = s4.cssLoadoutEquipReadOnly || (r < 3u && statsLocked);
				const bool rowDimmed = (r < 3u && statsLocked);
				const bool isFoc = (!rowLocked && s4.cssLoadoutFocusedRow == r);
				const bool hov = !rowLocked && allowMouse &&
					(mp.x >= innerX0 && mp.x <= innerX1 && mp.y >= ry0 && mp.y <= ry1);
				if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					const int d = (mp.x < innerX0 + innerW * 0.62f) ? -1 : +1;
					if (r < 3u) enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::AdjustStat, r, d);
					else enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleBonus, static_cast<uint8_t>(r - 3u), d);
				}
				else if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
				{
					if (r < 3u) enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::AdjustStat, r, -1);
					else enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::CycleBonus, static_cast<uint8_t>(r - 3u), -1);
				}
				const ImU32 rFill = rowDimmed
					? IM_COL32(22, 24, 31, 220)
					: (isFoc ? IM_COL32(48, 52, 66, 255) : IM_COL32(30, 33, 42, 244));
				v.dl->AddRectFilled(ImVec2(innerX0, ry0), ImVec2(innerX1, ry1), rFill, std::round(3.5f * v.sc));
				v.dl->AddRect(ImVec2(innerX0, ry0), ImVec2(innerX1, ry1),
					isFoc ? kSmashGold : (rowDimmed ? IM_COL32(58, 62, 74, 150) : kInkBlack),
					std::round(3.5f * v.sc), 0, isFoc ? 1.6f : 1.0f);
				const ImVec2 lsz = lFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, labels[r]);
				AddShadowText(v.dl, lFont, fSz, ImVec2(innerX0 + 6.0f * v.sc, std::round(rCy - lsz.y * 0.5f)),
					rowDimmed ? IM_COL32(124, 130, 144, 195) : (isFoc ? kSmashGold : IM_COL32(180, 186, 200, 238)),
					labels[r], nullptr, 200);

				float vx0 = innerX0 + 68.0f * v.sc;
				float vx1 = innerX1 - 8.0f * v.sc;
				if (!rowLocked && (isFoc || hov))
				{
					const float triH = std::max(3.0f, rowH * 0.22f);
					const float triW = std::max(3.5f, rowH * 0.24f);
					const ImU32 arrCol = isFoc ? kSmashGold : IM_COL32(215, 222, 236, 220);
					const float laX = vx0 + triW * 0.5f;
					const float raX = innerX1 - 8.0f * v.sc;
					v.dl->AddTriangleFilled(ImVec2(laX - triW * 0.5f, rCy), ImVec2(laX + triW * 0.5f, rCy - triH), ImVec2(laX + triW * 0.5f, rCy + triH), arrCol);
					v.dl->AddTriangleFilled(ImVec2(raX + triW * 0.5f, rCy), ImVec2(raX - triW * 0.5f, rCy + triH), ImVec2(raX - triW * 0.5f, rCy - triH), arrCol);
					vx0 = laX + triW * 0.5f + 4.0f * v.sc;
					vx1 = raX - triW * 0.5f - 4.0f * v.sc;
				}
				const ImVec2 vsz = vFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, vals[r].c_str());
				v.dl->PushClipRect(ImVec2(vx0, ry0), ImVec2(vx1, ry1), true);
				AddShadowText(v.dl, vFont, fSz,
					ImVec2(std::max(vx0, std::round(vx1 - vsz.x)), std::round(rCy - vsz.y * 0.5f)),
					rowDimmed
						? IM_COL32(130, 136, 150, 195)
						: (s4.cssLoadoutEquipReadOnly ? IM_COL32(255, 220, 118, 245) : (isFoc ? kSmashGold : IM_COL32(246, 248, 252, 255))),
					vals[r].c_str(), nullptr, 210);
				v.dl->PopClipRect();
			}
		}
		else // PRESETS
		{
			static size_t s_presetsScrollStart = 0u;
			static uint8_t s_prevPresetsFighterId = 0xFFu;
			static uint8_t s_prevPresetsFocusedRow = 0u;
			if (s_prevPresetsFighterId != s4.cssLoadoutFighterId)
			{
				s_prevPresetsFighterId = s4.cssLoadoutFighterId;
				s_presetsScrollStart = 0u;
				s_prevPresetsFocusedRow = s4.cssLoadoutFocusedRow;
			}
			constexpr size_t kMaxVisiblePresetRows = 6u;
			const size_t clampedPresets = std::min<size_t>(
				s4.cssLoadoutPresets.size(), smash4_online::kMaxFighterLoadoutPresetsPerFighter);
			const size_t totalRows = 2u + clampedPresets;
			const size_t maxScroll = (totalRows > kMaxVisiblePresetRows)
				? (totalRows - kMaxVisiblePresetRows)
				: 0u;
			if (allowMouse && maxScroll > 0u &&
			    mp.x >= innerX0 && mp.x <= innerX1 && mp.y >= bodyY0 && mp.y <= bodyY1)
			{
				const float wheel = ImGui::GetIO().MouseWheel;
				if (wheel > 0.0f && s_presetsScrollStart > 0u)
					--s_presetsScrollStart;
				else if (wheel < 0.0f && s_presetsScrollStart < maxScroll)
					++s_presetsScrollStart;
			}
			const bool focusChanged = (s4.cssLoadoutFocusedRow != s_prevPresetsFocusedRow);
			s_prevPresetsFocusedRow = s4.cssLoadoutFocusedRow;
			const auto vp = focusChanged
				? Smash4Online::ComputeLoadoutPresetsViewport(
					clampedPresets, s4.cssLoadoutFocusedRow, s_presetsScrollStart, kMaxVisiblePresetRows)
				: Smash4Online::LoadoutPresetsViewport{
					totalRows,
					std::min(s_presetsScrollStart, maxScroll),
					std::min(totalRows, kMaxVisiblePresetRows),
					std::min(s_presetsScrollStart, maxScroll) > 0u,
					(std::min(s_presetsScrollStart, maxScroll) + std::min(totalRows, kMaxVisiblePresetRows)) < totalRows
				};
			s_presetsScrollStart = vp.startRow;

			const bool showScrollTrack = (vp.totalRows > vp.visibleRows);
			const float scrollTrackW = showScrollTrack ? std::round(4.0f * v.sc) : 0.0f;
			const float rowX1 = showScrollTrack ? (innerX1 - scrollTrackW - std::round(3.0f * v.sc)) : innerX1;
			const float gapY = std::round(3.0f * v.sc);
			const float rowH = std::min(std::round(24.0f * v.sc),
				std::floor((bodyH - gapY * static_cast<float>(vp.visibleRows - 1u)) / static_cast<float>(vp.visibleRows)));
			const float fSz = std::clamp(rowH * 0.52f, 9.5f, 18.0f);
			ImFont* const pFont = v.pickGothic(fSz);
			for (size_t visIdx = 0u; visIdx < vp.visibleRows; ++visIdx)
			{
				const size_t r = vp.startRow + visIdx;
				const float ry0 = std::round(bodyY0 + static_cast<float>(visIdx) * (rowH + gapY));
				const float ry1 = ry0 + rowH;
				const float rCy = (ry0 + ry1) * 0.5f;
				const bool isFoc = (s4.cssLoadoutFocusedRow == r);
				const bool hov = allowMouse && (mp.x >= innerX0 && mp.x <= rowX1 && mp.y >= ry0 && mp.y <= ry1);
				std::string label = (r == 0u) ? "+ Save Current Set"
					: ((r == 1u) ? "Reset to Default" : s4.cssLoadoutPresets[r - 2u].name);
				const float delW = (r >= 2u) ? std::round(22.0f * v.sc) : 0.0f;
				if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					if (r == 0u) enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::SavePreset);
					else if (r == 1u) enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::ResetDefault);
					else if (mp.x >= rowX1 - delW) enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::DeletePreset, static_cast<uint8_t>(r - 2u));
					else enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::LoadPreset, static_cast<uint8_t>(r - 2u));
				}
				v.dl->AddRectFilled(ImVec2(innerX0, ry0), ImVec2(rowX1, ry1),
					isFoc ? IM_COL32(48, 52, 66, 255) : (hov ? IM_COL32(38, 41, 52, 246) : IM_COL32(30, 33, 42, 242)), std::round(4.0f * v.sc));
				v.dl->AddRect(ImVec2(innerX0, ry0), ImVec2(rowX1, ry1),
					isFoc ? kSmashGold : kInkBlack, std::round(4.0f * v.sc), 0, isFoc ? 1.6f : 1.0f);
				const ImVec2 lsz = pFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, label.c_str());
				const float txtClipX1 = (r >= 2u) ? (rowX1 - delW - 2.0f * v.sc) : (rowX1 - 6.0f * v.sc);
				v.dl->PushClipRect(ImVec2(innerX0 + 4.0f * v.sc, ry0), ImVec2(std::max(innerX0 + 8.0f * v.sc, txtClipX1), ry1), true);
				AddShadowText(v.dl, pFont, fSz, ImVec2(innerX0 + 8.0f * v.sc, std::round(rCy - lsz.y * 0.5f)),
					(r == 0u) ? kSmashGold : IM_COL32(240, 244, 252, 255), label.c_str(), nullptr, 210);
				v.dl->PopClipRect();
				if (r >= 2u)
				{
					const ImVec2 xsz = pFont->CalcTextSizeA(fSz, FLT_MAX, 0.0f, "x");
					AddShadowText(v.dl, pFont, fSz,
						ImVec2(std::round(rowX1 - delW * 0.5f - xsz.x * 0.5f), std::round(rCy - xsz.y * 0.5f)),
						IM_COL32(255, 130, 130, 235), "x", nullptr, 200);
				}
			}
			if (showScrollTrack)
			{
				const float trackX0 = innerX1 - scrollTrackW;
				const float trackH = static_cast<float>(vp.visibleRows) * rowH + static_cast<float>(vp.visibleRows - 1u) * gapY;
				const float thumbH = std::max(14.0f * v.sc, trackH * (static_cast<float>(vp.visibleRows) / static_cast<float>(vp.totalRows)));
				const float thumbT = (maxScroll > 0u) ? (static_cast<float>(vp.startRow) / static_cast<float>(maxScroll)) : 0.0f;
				const float thumbY0 = std::round(bodyY0 + thumbT * (trackH - thumbH));
				v.dl->AddRectFilled(ImVec2(trackX0, bodyY0), ImVec2(innerX1, bodyY0 + trackH),
					IM_COL32(20, 22, 29, 200), scrollTrackW * 0.5f);
				v.dl->AddRectFilled(ImVec2(trackX0, thumbY0), ImVec2(innerX1, thumbY0 + thumbH),
					IM_COL32(236, 198, 72, 210), scrollTrackW * 0.5f);
			}
		}

		// Compact bottom legend inside card-bound drawer: < > Change   (B) Close
		v.dl->AddRectFilled(ImVec2(px0 + 1.5f, hintY0), ImVec2(px1 - 1.5f, py1 - 1.5f),
			IM_COL32(16, 18, 25, 250), pRad, ImDrawFlags_RoundCornersBottom);
		v.dl->AddLine(ImVec2(px0 + 1.5f, hintY0), ImVec2(px1 - 1.5f, hintY0), IM_COL32(72, 78, 94, 128), 1.0f);
		const float hSz = std::clamp(9.8f * v.sc, 8.5f, 17.0f);
		ImFont* const hFont = v.pickGothic(hSz);
		const float hCy = (hintY0 + py1) * 0.5f;
		const float hbH = std::ceil(hSz * 1.32f);
		float hx = innerX0 + 2.0f * v.sc;
		if (s4.cssLoadoutActiveTab == 2u)
		{
			hx += DrawButtonBadge(v.dl, v.small, v.icons, hSz, ImVec2(hx, std::round(hCy - hbH * 0.5f)),
				"A", IM_COL32(44, 128, 72, 240), IM_COL32(255, 255, 255, 255), s4.localPadIsGc) + 4.0f * v.sc;
			const char* selTxt = "Select";
			const ImVec2 ssz = hFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, selTxt);
			AddShadowText(v.dl, hFont, hSz, ImVec2(hx, std::round(hCy - ssz.y * 0.5f)),
				IM_COL32(198, 204, 218, 238), selTxt, nullptr, 190);
		}
		else if (s4.cssLoadoutActiveTab == 1u && s4.cssLoadoutEquipReadOnly)
		{
			const char* roTxt = "Room-Wide Equipment (Locked)";
			const ImVec2 rsz = hFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, roTxt);
			AddShadowText(v.dl, hFont, hSz, ImVec2(hx, std::round(hCy - rsz.y * 0.5f)),
				IM_COL32(255, 220, 118, 240), roTxt, nullptr, 190);
		}
		else
		{
			const float lrPillW = std::round(hbH * 1.50f);
			const float lrPillY0 = std::round(hCy - hbH * 0.5f);
			const float lrPillRad = hbH * 0.5f;
			v.dl->AddRectFilled(ImVec2(hx, lrPillY0), ImVec2(hx + lrPillW, lrPillY0 + hbH), IM_COL32(52, 56, 68, 240), lrPillRad);
			v.dl->AddRect(ImVec2(hx, lrPillY0), ImVec2(hx + lrPillW, lrPillY0 + hbH), kInkBlack, lrPillRad, 0, 1.1f);
			const float aH = std::max(2.6f, hbH * 0.24f);
			const float aW = std::max(3.0f, hbH * 0.26f);
			const float lCx = hx + lrPillW * 0.30f;
			const float rCx = hx + lrPillW * 0.70f;
			v.dl->AddTriangleFilled(ImVec2(lCx - aW * 0.5f, hCy), ImVec2(lCx + aW * 0.5f, hCy - aH), ImVec2(lCx + aW * 0.5f, hCy + aH), IM_COL32(242, 246, 252, 255));
			v.dl->AddTriangleFilled(ImVec2(rCx + aW * 0.5f, hCy), ImVec2(rCx - aW * 0.5f, hCy + aH), ImVec2(rCx - aW * 0.5f, hCy - aH), IM_COL32(242, 246, 252, 255));
			hx += lrPillW + 4.5f * v.sc;
			const char* chgTxt = "Change";
			const ImVec2 csz = hFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, chgTxt);
			AddShadowText(v.dl, hFont, hSz, ImVec2(hx, std::round(hCy - csz.y * 0.5f)),
				IM_COL32(198, 204, 218, 238), chgTxt, nullptr, 190);
		}
		const char* closeTxt = "Close";
		const ImVec2 clSz = hFont->CalcTextSizeA(hSz, FLT_MAX, 0.0f, closeTxt);
		const float bDiscW = CalcButtonBadgeWidth(v.small, v.icons, hSz, "B", s4.localPadIsGc);
		const float closeX0 = innerX1 - 2.0f * v.sc - bDiscW - 4.0f * v.sc - clSz.x;
		const bool closeHov = allowMouse && (mp.x >= closeX0 - 4.0f && mp.x <= innerX1 && mp.y >= hintY0 && mp.y <= py1);
		if (closeHov && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
			enqueueEvent(Smash4Online::CssMiiSpecialsUiEventKind::Close);
		float cxB = closeX0;
		cxB += DrawButtonBadge(v.dl, v.small, v.icons, hSz, ImVec2(cxB, std::round(hCy - hbH * 0.5f)),
			"B", IM_COL32(148, 44, 44, 240), IM_COL32(255, 255, 255, 255), s4.localPadIsGc) + 4.0f * v.sc;
		AddShadowText(v.dl, hFont, hSz, ImVec2(cxB, std::round(hCy - clSz.y * 0.5f)),
			closeHov ? kSmashGold : IM_COL32(226, 232, 244, 245), closeTxt, nullptr, 190);
	}

	void RenderCssMiiSpecialsPill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		static bool s_prevMouseHoveredBadge = false;
		static std::array<bool, 4> s_prevOfflineMouseHovered{};

		if (s4.onOnlineCss)
		{
			s_prevOfflineMouseHovered.fill(false);
			if (!s4.cssMiiSpecialsVisible || !s4.cssSceneVisible ||
			    s4.codePrompt != Smash4Online::CodePromptKind::None || s4.bootJoinCurtainAlpha > 0.05f)
			{
				s_prevMouseHoveredBadge = false;
				return;
			}
			const auto layout = Smash4Online::ComputeCssMiiSpecialsLayout(
				s4.inRoomMode,
				s4.cssMiiSpecialsPanelSlot,
				v.gx,
				v.gy,
				v.gw,
				v.gh,
				v.sc,
				s4.cssMiiSpecialsHasTeamFlag);
			const bool readOnly = s4.cssMiiSpecialsReadOnly;
			const bool pickerOpen = !readOnly && s4.cssMiiSpecialsPickerOpen;
			const bool allowMouse = !readOnly && !s4.quickChatOpen && !s4.roomBarFocused &&
				!ForGloryOnline::OnlineChatUi::IsTyping();
			if (s4.cssLoadoutIsAllFighter)
			{
				RenderCssAllFighterLoadoutCard(v, layout, s4, allowMouse, s_prevMouseHoveredBadge);
				return;
			}
			RenderCssMiiSpecialsCard(
				v, layout, readOnly, pickerOpen, s4.cssMiiSpecialsBadgeHovered, allowMouse,
				/*allowOutsideClickClose=*/true, s4.cssMiiSpecialsClass, s4.cssMiiSpecials,
				s4.cssMiiSpecialsFocusedSlot, /*offlineSlotIdx=*/-1, s_prevMouseHoveredBadge);
			return;
		}

		s_prevMouseHoveredBadge = false;
		if (s4.offlineCssSceneKind == Smash4Online::OfflineCssSceneKind::None ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None ||
		    s4.bootJoinCurtainAlpha > 0.05f)
		{
			s_prevOfflineMouseHovered.fill(false);
			return;
		}

		const int maxSlots = Smash4Online::MaxOfflineMiiSpecialsSlots(s4.offlineCssSceneKind);
		std::array<Smash4Online::CssMiiSpecialsLayout, 4> layouts{};
		const ImVec2 mp = ImGui::GetMousePos();
		bool mouseInsideAnyOfflineUi = false;
		for (int s = 0; s < maxSlots; ++s)
		{
			const auto& slot = s4.offlineCssMiiSpecials[static_cast<size_t>(s)];
			if (!slot.visible)
			{
				s_prevOfflineMouseHovered[static_cast<size_t>(s)] = false;
				continue;
			}
			layouts[static_cast<size_t>(s)] = Smash4Online::ComputeOfflineCssMiiSpecialsLayout(
				s4.offlineCssSceneKind,
				slot.panelSlot,
				v.gx, v.gy, v.gw, v.gh, v.sc,
				s4.offlineCssMiiSpecialsHasTeamFlag,
				slot.panelCenterNormX);
			const auto& L = layouts[static_cast<size_t>(s)];
			if (L.badgeRect.Contains(mp.x, mp.y, 2.0f * v.sc) ||
			    (slot.pickerOpen && L.pickerRect.Contains(mp.x, mp.y)))
			{
				mouseInsideAnyOfflineUi = true;
			}
		}

		const bool allowMouse = !ForGloryOnline::OnlineChatUi::IsTyping();
		for (int s = 0; s < maxSlots; ++s)
		{
			const auto& slot = s4.offlineCssMiiSpecials[static_cast<size_t>(s)];
			if (!slot.visible)
				continue;
			RenderCssMiiSpecialsCard(
				v, layouts[static_cast<size_t>(s)],
				/*readOnly=*/false,
				slot.pickerOpen,
				slot.badgeHovered,
				allowMouse,
				/*allowOutsideClickClose=*/!mouseInsideAnyOfflineUi,
				slot.miiClass,
				slot.specials,
				slot.focusedSlot,
				s,
				s_prevOfflineMouseHovered[static_cast<size_t>(s)]);
		}
	}

	void RenderCssMultiModToggle(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || s4.inRoomMode || s4.pairedRematchActive || !s4.cssMultiModAvailable ||
		    s4.codePrompt != Smash4Online::CodePromptKind::None ||
		    s4.quickChatOpen ||
		    s4.bootJoinCurtainAlpha > 0.05f ||
		    s4.playInSwitchCurtainActive)
		{
			return;
		}

		const bool isSearching = (s4.state == Smash4Online::State::Searching) || s4.cssLocked;
		const bool onlyThis = s4.cssMultiModOnlyThis;
		const std::string scopeText = (!onlyThis && !s4.cssMultiModSummary.empty())
			? ("Searching: " + s4.cssMultiModSummary)
			: std::string("This mod only");
		const char* toggleLabel = "Only this mod";
		const char* sepLabel = "  |  ";

		const float txtSz = std::clamp(v.smallSz * 0.84f, 11.5f, 34.0f);
		ImFont* const txtFont = v.pickGothic(txtSz);
		const float boxSz = std::round(txtSz * 0.92f);
		const float boxGap = std::round(7.0f * v.sc);
		const float wToggle = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, toggleLabel).x;
		const float wSep = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, sepLabel).x;
		const float wScope = txtFont->CalcTextSizeA(txtSz, FLT_MAX, 0.0f, scopeText.c_str()).x;
		const float padX = std::round(12.0f * v.sc);
		const float padY = std::round(5.0f * v.sc);
		const float barW = std::round(boxSz + boxGap + wToggle + wSep + wScope + padX * 2.0f);
		const float barH = std::round(txtSz + padY * 2.0f);
		const float x0 = std::round(v.px(0.50f) - barW * 0.5f);
		// Sit cleanly on the bottom safe row (or just above Hold-Z bar if 4xM PortColors bar is active).
		const float yCenter = s4.cssDisconnectPillActive ? v.py(0.898f) : v.py(0.946f);
		const float y0 = std::round(yCenter - barH * 0.5f);
		const float x1 = x0 + barW;
		const float y1 = y0 + barH;
		const float bevel = std::round(4.0f * v.sc);

		const ImGuiIO& io = ImGui::GetIO();
		const bool hovered = !isSearching &&
			io.MousePos.x >= x0 && io.MousePos.x <= x1 &&
			io.MousePos.y >= y0 && io.MousePos.y <= y1;
		if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			Smash4Online::ToggleCssMultiModOnlyThis();
		}

		const ImU32 bgCol = hovered ? IM_COL32(22, 27, 38, 236) : IM_COL32(14, 17, 24, 224);
		const ImU32 borderCol = hovered
			? IM_COL32(255, 255, 255, 118)
			: IM_COL32(255, 255, 255, isSearching ? 38 : 62);
		v.dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), bgCol, bevel);
		v.dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), borderCol, bevel, 0, hovered ? 1.4f : 1.0f);

		float tx = x0 + padX;
		const float boxX0 = std::round(tx);
		const float boxY0 = std::round(y0 + (barH - boxSz) * 0.5f);
		const float boxX1 = boxX0 + boxSz;
		const float boxY1 = boxY0 + boxSz;
		const float boxRad = std::round(2.5f * v.sc);
		const ImU32 boxFill = onlyThis
			? IM_COL32(236, 242, 250, isSearching ? 150 : 240)
			: IM_COL32(10, 12, 18, 210);
		const ImU32 boxBorder = IM_COL32(215, 224, 238, isSearching ? 110 : 210);
		v.dl->AddRectFilled(ImVec2(boxX0, boxY0), ImVec2(boxX1, boxY1), boxFill, boxRad);
		v.dl->AddRect(ImVec2(boxX0, boxY0), ImVec2(boxX1, boxY1), boxBorder, boxRad, 0, 1.2f);
		if (onlyThis)
		{
			const ImU32 chkCol = IM_COL32(14, 17, 24, 255);
			const float thick = std::max(1.6f, 2.0f * v.sc);
			v.dl->AddLine(
				ImVec2(boxX0 + boxSz * 0.22f, boxY0 + boxSz * 0.52f),
				ImVec2(boxX0 + boxSz * 0.44f, boxY0 + boxSz * 0.74f),
				chkCol, thick);
			v.dl->AddLine(
				ImVec2(boxX0 + boxSz * 0.44f, boxY0 + boxSz * 0.74f),
				ImVec2(boxX0 + boxSz * 0.80f, boxY0 + boxSz * 0.28f),
				chkCol, thick);
		}
		tx = boxX1 + boxGap;

		const float ty = std::round(y0 + (barH - txtSz) * 0.5f);
		const ImU32 primaryCol = isSearching ? IM_COL32(170, 178, 192, 210) : IM_COL32(242, 246, 252, 255);
		const ImU32 mutedCol = isSearching ? IM_COL32(142, 150, 166, 200) : IM_COL32(196, 206, 220, 240);
		AddShadowText(v.dl, txtFont, txtSz, ImVec2(tx, ty), primaryCol, toggleLabel, nullptr, 200);
		tx += wToggle;
		AddShadowText(v.dl, txtFont, txtSz, ImVec2(tx, ty), IM_COL32(145, 155, 172, 190), sepLabel, nullptr, 180);
		tx += wSep;
		AddShadowText(v.dl, txtFont, txtSz, ImVec2(tx, ty), mutedCol, scopeText.c_str(), nullptr, 200);
	}

	void RenderPlayInSwitchCurtain(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.playInSwitchCurtainActive)
			return;

		// Full-screen Nintendo-native Smash 4 dark bezel transition curtain (zero decorative side bars).
		v.dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(v.winW, v.winH), IM_COL32(10, 12, 17, 248));

		const std::string modName = !s4.playInSwitchModName.empty()
			? s4.playInSwitchModName
			: std::string("matched mod");
		const std::string headline = "Match found on " + modName + " - Switching...";
		std::string subline;
		if (!s4.playInSwitchModeLabel.empty())
			subline = s4.playInSwitchModeLabel;
		if (!s4.playInSwitchOpponentTag.empty())
		{
			if (!subline.empty())
				subline += "  |  ";
			subline += "Opponent: " + s4.playInSwitchOpponentTag;
		}

		const float headSz = std::clamp(v.bigSz * 0.88f, 18.0f, 52.0f);
		const float subSz = std::clamp(v.smallSz * 0.96f, 13.0f, 34.0f);
		const float hintSz = std::clamp(v.smallSz * 0.82f, 12.0f, 26.0f);
		const char* const cancelHint = "Press B or START to cancel";
		ImFont* const headFont = v.pickFolk(headSz);
		ImFont* const subFont = v.pickGothic(subSz);
		ImFont* const hintFont = v.pickGothic(hintSz);
		const ImVec2 hSz = headFont->CalcTextSizeA(headSz, FLT_MAX, 0.0f, headline.c_str());
		const ImVec2 sSz = subline.empty()
			? ImVec2(0.0f, 0.0f)
			: subFont->CalcTextSizeA(subSz, FLT_MAX, 0.0f, subline.c_str());
		const ImVec2 cSz = hintFont->CalcTextSizeA(hintSz, FLT_MAX, 0.0f, cancelHint);

		const float padX = std::round(36.0f * v.sc);
		const float padY = std::round(24.0f * v.sc);
		const float gapY = subline.empty() ? 0.0f : std::round(10.0f * v.sc);
		const float hintGapY = std::round(14.0f * v.sc);
		const float maxW = std::min(v.gw * 0.86f, std::max({ hSz.x, sSz.x, cSz.x }) + padX * 2.0f);
		const float boxW = std::round(std::max(380.0f * v.sc, maxW));
		const float boxH = std::round(hSz.y + gapY + sSz.y + hintGapY + cSz.y + padY * 2.0f);
		const float bx0 = std::round(v.px(0.50f) - boxW * 0.5f);
		const float by0 = std::round(v.py(0.50f) - boxH * 0.5f);
		const float bx1 = bx0 + boxW;
		const float by1 = by0 + boxH;
		const float rad = std::round(6.0f * v.sc);

		v.dl->AddRectFilled(
			ImVec2(bx0 + 2.0f * v.sc, by0 + 4.0f * v.sc),
			ImVec2(bx1 + 2.0f * v.sc, by1 + 4.0f * v.sc),
			IM_COL32(0, 0, 0, 140), rad);
		v.dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(16, 19, 27, 246), rad);
		v.dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(8, 10, 14, 255), rad, 0, std::max(2.0f, 2.5f * v.sc));
		v.dl->AddRect(
			ImVec2(bx0 + 1.5f, by0 + 1.5f),
			ImVec2(bx1 - 1.5f, by1 - 1.5f),
			IM_COL32(255, 255, 255, 44), rad, 0, 1.0f);

		const float hx = std::round(bx0 + (boxW - hSz.x) * 0.5f);
		const float hy = std::round(by0 + padY);
		AddShadowText(v.dl, headFont, headSz, ImVec2(hx, hy), IM_COL32(248, 250, 255, 255), headline.c_str(), nullptr, 240);
		float nextY = hy + hSz.y;
		if (!subline.empty())
		{
			const float sx = std::round(bx0 + (boxW - sSz.x) * 0.5f);
			const float sy = std::round(nextY + gapY);
			AddShadowText(v.dl, subFont, subSz, ImVec2(sx, sy), IM_COL32(198, 208, 224, 245), subline.c_str(), nullptr, 210);
			nextY = sy + sSz.y;
		}
		const float cx = std::round(bx0 + (boxW - cSz.x) * 0.5f);
		const float cy = std::round(nextY + hintGapY);
		AddShadowText(v.dl, hintFont, hintSz, ImVec2(cx, cy), IM_COL32(154, 166, 184, 220), cancelHint, nullptr, 190);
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
	ForGloryOnline::OnlineChatUi::SetClipboardHandlers(&WindowSystem::GetClipboardText, &WindowSystem::SetClipboardText);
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
	RenderClipSavedOsd(v, dpiScale, topLeftPingRightPx);

	ImGui::PopFont();

	RenderInteractiveChat(v, s4, dpiScale, topLeftPingRightPx);

	// Allow Ctrl+C on Online CSS, Room Rules, and Room Waiting Room (outside Keypad & Chat typing)
	// to copy the active Room Code (blocked on Invite-only rooms) or own Connect Code cleanly.
	const bool allowCodeCopyShortcut =
		(s4.state != Smash4Online::State::InMatchRollback && !s4.roomWatchActive) &&
		(s4.onOnlineCss ||
		 (s4.inRoomMode && (s4.inNativeRoomRules || s4.inPracticeQueue))) &&
		(s4.codePrompt == Smash4Online::CodePromptKind::None ||
		 s4.codePrompt == Smash4Online::CodePromptKind::RoomRulesModal) &&
		!ForGloryOnline::OnlineChatUi::IsTyping();
	if (allowCodeCopyShortcut)
	{
		const ImGuiIO& io = ImGui::GetIO();
		if ((io.KeyCtrl || io.KeySuper) && ImGui::IsKeyPressed(ImGuiKey_C, false))
		{
			if (s4.inRoomMode && s4.roomSnapshot.inRoom)
			{
				const bool inRulesSurface = s4.inNativeRoomRules ||
					(s4.codePrompt == Smash4Online::CodePromptKind::RoomRulesModal);
				const auto surface = s4.inPracticeQueue
					? Smash4Online::RoomCodeSurface::WaitingRoom
					: (inRulesSurface ? Smash4Online::RoomCodeSurface::RoomRules
					                  : Smash4Online::RoomCodeSurface::CssHeader);
				const auto disp = Smash4Online::ResolveRoomCodeDisplayState(
					surface,
					true,
					true,
					true,
					false,
					false,
					s4.roomSnapshot.code,
					ToRoomCodeVisibility(s4.roomSnapshot.visibility),
					s4.roomSnapshot.inviteOnly,
					s4.hideRoomCode,
					false);
				const bool modalOrChatOpen = (s4.codePrompt != Smash4Online::CodePromptKind::None) ||
					s4.quickChatOpen || ForGloryOnline::OnlineChatUi::IsTyping();
				const bool inlineBtnVisible = Smash4Online::IsInlineRoomCodeCopyButtonVisible(
					surface,
					disp.visible,
					disp.isInviteOnly,
					disp.canCopy,
					modalOrChatOpen,
					s4.quickChatOpen,
					s4.cssChromePlan.mode,
					!s4.cssHeaderLine1.empty());
				TriggerCopyRoomCode(disp, inlineBtnVisible);
			}
			else if (!s4.inRoomMode && s4.onOnlineCss && !s4.connectCode.empty())
			{
				ImGui::SetClipboardText(s4.connectCode.c_str());
				Smash4Online::SetRoomRulesToast("Copied connect code " + s4.connectCode, 2);
			}
		}
	}

	ImGui::PushFont(v.med);

	// 2. Mod-agnostic CSS header fallback (no-op on Vanilla), Room Code chip, Direct scrim pill & room feedback
	RenderModSafeZoneHeader(v, s4);
	RenderCssRoomCodeChip(v, s4);
	RenderRoomRulesCodeChip(v, s4);
	RenderDirectCssStatusPill(v, s4);
	RenderCssMiiSpecialsPill(v, s4);
	RenderRankedCharPickStatusStrip(v, s4);
	RenderRoomKickBar(v, s4);
	RenderRoomBenchStrip(v, s4);
	RenderPairedHoldZPrompt(v, s4);
	RenderCssHoldZDisconnectHint(v, s4);
	RenderCssMultiModToggle(v, s4);

	// 3. Practice queue pill, transient toasts (strictly after/below the banner), in-match HUD & bottom-right peer wait OSD
#if defined(ENABLE_4GLORY_PLUGIN)
	{
		const bool inputDispReplayOrSpectate =
			Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled() || s4.roomWatchActive;
		ForGloryOnline::InputDisplayUi::Render(
			v.gx, v.gy, v.gw, v.gh, dpiScale, inputDispReplayOrSpectate, v.small, s4.localPadIsGc);
	}
#endif
	RenderPracticeQueuePill(v, s4);
	RenderRoomRulesToast(v, s4);
	RenderMatchHudPlayerNames(v, s4);
	RenderStageSelectCursors(v, s4);
	RenderNetworkNotices(v, s4);
	RenderViewingResultsCue(v, s4);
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
	case Smash4Online::CodePromptKind::RoomRulesModal:
		RenderRoomRulesModal(v, s4);
		break;
	default:
		break;
	}

	ImGui::PopFont();

	// 4. Compact BrawlOnline-restraint Replay Playback bar (active only during replay playback)
	Smash4ReplayOverlay::Render(windowSize, fontSize);

	// 5. Muted dark transition curtains (launcher join-room CSS boot & SM4M PlayIn cross-mod switch)
	RenderBootJoinCurtain(v, s4);
	RenderPlayInSwitchCurtain(v, s4);
	Smash4SpectateOverlay::RenderSpectateOverlay({ v.gx, v.gy, v.gw, v.gh, v.sc });
}

float GetBottomRightReservedHeightPx() noexcept
{
	return g_lastBottomRightReservedHeightPx.load(std::memory_order_acquire);
}

} // namespace Smash4OverlayUi
