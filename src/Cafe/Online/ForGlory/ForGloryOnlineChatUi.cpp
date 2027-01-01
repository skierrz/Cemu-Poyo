// SPDX-License-Identifier: GPL-2.0-or-later
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/ForGlory/ForGloryChatText.h"

#include "imgui/imgui_extension.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ForGloryOnline::OnlineChatUi
{
namespace
{
	constexpr float kFadedAlpha = 0.35f;
	constexpr uint64_t kFadeAfterMs = 8000;
	constexpr uint64_t kNoticeMs = 3000;
	// Saved geometry format:
	//   v4: "4 x y w h collapsed customPos" (1/10000 display fractions; customPos=1 only on explicit user drag)
	//   v3 (0.3.18 legacy): "3 x y w h collapsed" (migrated; drops buggy CSS bottom-right auto-anchor)
	//   v2 (pre-0.3.18 legacy): "2 x y w h collapsed" (migrated; preserves user open/collapsed pref)
	constexpr int kGeometryVersion = 4;
	constexpr int kGeometryUnit = 10000;
	constexpr int kRefocusFrames = 4;
	constexpr const char* kWindowId = "###OnlineChat";

	// BrawlOnline port colors (P1 red, P2 blue, P3 yellow, P4 green).
	constexpr std::array<ImU32, 4> kNameColors = {
		IM_COL32(255, 110, 110, 255),
		IM_COL32(110, 160, 255, 255),
		IM_COL32(245, 215, 90, 255),
		IM_COL32(110, 215, 120, 255),
	};
	constexpr ImU32 kSystemColor = IM_COL32(170, 170, 180, 255);
	constexpr ImU32 kSpectateSystemColor = IM_COL32(206, 212, 226, 255);
	constexpr ImU32 kSpectateViewersPrefixColor = IM_COL32(182, 190, 206, 255);
	constexpr ImU32 kSpectateViewersNamesColor = IM_COL32(236, 240, 248, 255);
	constexpr ImU32 kSpoilerColor = IM_COL32(58, 60, 68, 255);
	constexpr ImU32 kSpoilerHoverColor = IM_COL32(78, 80, 90, 255);

	// Match ComputeChatFontPx() crisp BrawlOnline proportions (14px at 720p, ~16.8px at 1080p,
	// capped at 22px at 4K, scaled cleanly by OS DPI).
	constexpr std::array<int, 9> kTextSizeSteps = { 70, 80, 90, 100, 110, 125, 150, 175, 200 };

#ifdef __APPLE__
	constexpr const char* kShortcutPrefix = "Cmd+";
#else
	constexpr const char* kShortcutPrefix = "Ctrl+";
#endif

	uint64_t NowSteadyMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	ImU32 ColorOf(int color) noexcept
	{
		return kNameColors[static_cast<size_t>(color < 0 ? 0 : color) % kNameColors.size()];
	}

	ImU32 FadeColor(ImU32 col, float alpha) noexcept
	{
		const float a = static_cast<float>((col >> IM_COL32_A_SHIFT) & 0xFFu) * std::clamp(alpha, 0.0f, 1.0f);
		return (col & ~IM_COL32_A_MASK) | (static_cast<ImU32>(a + 0.5f) << IM_COL32_A_SHIFT);
	}

	// ---- Lightweight INI config persistence (<onlineDir>/chat-ui.ini) ----
	std::mutex g_cfgMtx;
	std::filesystem::path g_cfgPath;
	int g_cfgTextSize = 100;
	std::string g_cfgWindow;
	bool g_cfgDisableChat = false;
	std::atomic<bool> g_cfgAutoCloseOnScreenChange{ false };
	std::string g_cfgChatKey = "T";

	std::string TrimAscii(std::string s)
	{
		while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
			s.erase(s.begin());
		while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
			s.pop_back();
		return s;
	}

	void SaveConfigLocked()
	{
		if (g_cfgPath.empty())
			return;
		std::error_code ec;
		const auto parent = g_cfgPath.parent_path();
		if (!parent.empty())
			std::filesystem::create_directories(parent, ec);

		const std::string payload = fmt::format(
			"[Online]\n"
			"ChatTextSize = {}\n"
			"ChatWindow = {}\n"
			"DisableChat = {}\n"
			"ChatKey = {}\n",
			g_cfgTextSize,
			g_cfgWindow,
			g_cfgDisableChat ? "true" : "false",
			g_cfgChatKey);

		std::filesystem::path tmpPath = g_cfgPath;
		tmpPath += ".tmp";
		{
			std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
			if (!f)
				return;
			f.write(payload.data(), static_cast<std::streamsize>(payload.size()));
			f.flush();
			if (!f.good())
			{
				f.close();
				std::filesystem::remove(tmpPath, ec);
				return;
			}
		}
#if defined(_WIN32)
		if (!::MoveFileExW(tmpPath.c_str(), g_cfgPath.c_str(),
		                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			std::filesystem::rename(tmpPath, g_cfgPath, ec);
			if (ec)
			{
				std::ofstream direct(g_cfgPath, std::ios::binary | std::ios::trunc);
				if (direct)
				{
					direct.write(payload.data(), static_cast<std::streamsize>(payload.size()));
					direct.flush();
				}
				std::filesystem::remove(tmpPath, ec);
			}
		}
#else
		std::filesystem::rename(tmpPath, g_cfgPath, ec);
		if (ec)
			std::filesystem::remove(tmpPath, ec);
#endif
	}

	void LoadConfigLocked()
	{
		if (g_cfgPath.empty())
			return;
		std::ifstream f(g_cfgPath);
		if (!f)
			return;
		std::string line;
		while (std::getline(f, line))
		{
			const std::string t = TrimAscii(line);
			if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[')
				continue;
			const size_t eq = t.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string k = TrimAscii(t.substr(0, eq));
			const std::string v = TrimAscii(t.substr(eq + 1));
			if (k == "ChatTextSize")
				g_cfgTextSize = std::clamp(std::atoi(v.c_str()), kTextSizeSteps.front(), kTextSizeSteps.back());
			else if (k == "ChatWindow")
				g_cfgWindow = v;
			else if (k == "DisableChat")
				g_cfgDisableChat = (v == "1" || v == "true" || v == "True" || v == "TRUE");
			else if (k == "ChatKey" && !v.empty())
				g_cfgChatKey = v;
		}
	}

	int TextSizePercent()
	{
		std::lock_guard lk(g_cfgMtx);
		return std::clamp(g_cfgTextSize, kTextSizeSteps.front(), kTextSizeSteps.back());
	}

	int NextTextSize(int percent, bool up)
	{
		if (up)
		{
			const auto it = std::upper_bound(kTextSizeSteps.begin(), kTextSizeSteps.end(), percent);
			return it == kTextSizeSteps.end() ? kTextSizeSteps.back() : *it;
		}
		const auto it = std::lower_bound(kTextSizeSteps.begin(), kTextSizeSteps.end(), percent);
		return it == kTextSizeSteps.begin() ? kTextSizeSteps.front() : *std::prev(it);
	}

	void SetTextSize(int percent)
	{
		std::lock_guard lk(g_cfgMtx);
		g_cfgTextSize = std::clamp(percent, kTextSizeSteps.front(), kTextSizeSteps.back());
		SaveConfigLocked();
	}

	// ---- Win32 Clipboard integration for ImGui 1.89.5 ----
	std::string g_clipCache;

	const char* Win32GetClipboardText(void*)
	{
		g_clipCache.clear();
#if defined(_WIN32)
		if (!::OpenClipboard(nullptr))
			return g_clipCache.c_str();
		HANDLE h = ::GetClipboardData(CF_UNICODETEXT);
		if (h)
		{
			const wchar_t* ws = static_cast<const wchar_t*>(::GlobalLock(h));
			if (ws)
			{
				const int len = ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
				if (len > 1)
				{
					g_clipCache.resize(static_cast<size_t>(len - 1));
					::WideCharToMultiByte(CP_UTF8, 0, ws, -1, g_clipCache.data(), len, nullptr, nullptr);
				}
				::GlobalUnlock(h);
			}
		}
		::CloseClipboard();
#endif
		return g_clipCache.c_str();
	}

	void Win32SetClipboardText(void*, const char* text)
	{
#if defined(_WIN32)
		if (!text)
			text = "";
		const int wlen = ::MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
		if (wlen <= 0)
			return;
		HGLOBAL h = ::GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(wlen) * sizeof(wchar_t));
		if (!h)
			return;
		wchar_t* dst = static_cast<wchar_t*>(::GlobalLock(h));
		if (!dst)
		{
			::GlobalFree(h);
			return;
		}
		::MultiByteToWideChar(CP_UTF8, 0, text, -1, dst, wlen);
		::GlobalUnlock(h);
		if (::OpenClipboard(nullptr))
		{
			::EmptyClipboard();
			if (!::SetClipboardData(CF_UNICODETEXT, h))
				::GlobalFree(h);
			::CloseClipboard();
		}
		else
		{
			::GlobalFree(h);
		}
#else
		(void)text;
#endif
	}

	// ---- Hotkey state ----
	std::mutex g_keyMtx;
	std::string g_keyLabel = "T";
	std::atomic<int> g_chatKeyWxCode{ 'T' };
	std::atomic<bool> g_activate{ false };
	std::atomic<int> g_forceOpenReq{ 0 }; // 0=none, 1=force open, -1=force collapse
	std::atomic<bool> g_typing{ false };
	std::atomic<bool> g_linesShown{ false };
	std::atomic<bool> g_shown{ false };

	struct LastRectState
	{
		bool visible = false;
		bool collapsed = true;
		float x0 = 0.0f;
		float y0 = 0.0f;
		float x1 = 0.0f;
		float y1 = 0.0f;
		float alpha = 1.0f;
	};
	LastRectState g_lastRect{};

	struct Geometry
	{
		ImVec2 pos{};
		ImVec2 size{};
		bool collapsed = true;
	};

	enum class Edit : uint8_t
	{
		None = 0,
		Cut,
		Paste,
		SelectAll,
		Restore,
		End,
	};

	struct SelPoint
	{
		uint64_t id = 0;
		size_t offset = 0;
	};

	struct Run
	{
		size_t line = 0;
		size_t offset = 0;
		std::string text;
		ImVec2 pos{};
		float width = 0.0f;
	};

	struct UiState
	{
		std::set<uint64_t> revealed;
		std::set<std::string> localHiddenUids;
		std::array<char, ChatText::kMaxMessageBytes + 1> input{};
		bool focusInput = false;
		int refocusFrames = 0;
		bool wasTyping = false;
		bool hovered = false;
		bool atBottom = true;
		bool scrollToBottom = false;
		uint64_t newestLine = 0;

		bool deleteWord = false;
		Edit edit = Edit::None;
		int selStart = 0;
		int selEnd = 0;
		bool menuWasTyping = false;

		bool placed = false;
		bool configLoaded = false;
		bool needsPlace = false;
		bool customPos = false;
		bool customSize = false;
		ImVec2 display{};
		float lastSafeX = 0.0f;
		float lastSafeY = 0.0f;
		float lastSafeW = 0.0f;
		float lastSafeH = 0.0f;
		float lastTopClr = 0.0f;
		float lastScale = 1.0f;
		float lastFontPx = 0.0f;
		bool lastInMatch = false;
		bool lastOnCss = false;
		int spectateToggleReq = 0; // +1 expand from collapsed pill click, -1 collapse from Hide button
		bool spectateViewersRequested = false;
		uint64_t spectateViewersReqGroup = 0;
		Geometry applied{};
		// Single authoritative collapse state machine (see CollapseState / StepCollapseState).
		CollapseState collapseState{};
		bool interacting = false;

		bool drawnCollapsed = false;
		uint64_t readUpTo = 0;

		bool openMenu = false;
		std::string menuUid;
		bool confirmReport = false;
		ImGuiID namePressId = 0;
		int namePressButton = -1;

		std::optional<SelPoint> selAnchor;
		SelPoint selHead{};
		bool selecting = false;
		bool selectingChars = false;
		uint64_t menuLine = 0;
		std::vector<Run> runs;

		std::string notice;
		uint64_t noticeUntil = 0;
	};

	UiState s;

	void SetNotice(std::string text)
	{
		s.notice = std::move(text);
		s.noticeUntil = NowSteadyMs() + kNoticeMs;
	}

	float FontPx(float safeH, float scale) noexcept
	{
		return ComputeChatFontPx(safeH, scale, 100);
	}

	Geometry ClampToSafeRect(Geometry g, const FrameInput& f, float fontPx) noexcept
	{
		const float availH = std::max(1.0f, f.safeH);
		const float minW = std::min(10.0f * fontPx, std::max(1.0f, f.safeW));
		const float minH = std::min(6.0f * fontPx, availH);
		const float maxW = std::max(minW, f.safeW);
		const float maxH = std::max(minH, availH);
		g.size.x = std::clamp(g.size.x, minW, maxW);
		g.size.y = std::clamp(g.size.y, minH, maxH);
		const float maxX = std::max(f.safeX, f.safeX + f.safeW - g.size.x);
		const float maxY = std::max(f.safeY, f.safeY + f.safeH - g.size.y);
		g.pos.x = std::clamp(g.pos.x, f.safeX, maxX);
		g.pos.y = std::clamp(g.pos.y, f.safeY, maxY);
		return g;
	}

	Geometry ClampGeometry(Geometry g, const FrameInput& f, float fontPx) noexcept
	{
		const float topClr = f.onStageSelect ? 0.0f : std::max(0.0f, f.topOffsetPx);
		const float topPad = (topClr > 0.0f) ? std::round(8.0f * f.scale) : 0.0f;
		const float minY = f.safeY + topPad + topClr;
		const float availH = std::max(1.0f, f.safeH - (topPad + topClr));
		const float minW = std::min(10.0f * fontPx, std::max(1.0f, f.safeW));
		const float minH = std::min(6.0f * fontPx, availH);
		const float maxW = std::max(minW, f.safeW);
		const float maxH = std::max(minH, availH);
		g.size.x = std::clamp(g.size.x, minW, maxW);
		g.size.y = std::clamp(g.size.y, minH, maxH);
		const float maxX = std::max(f.safeX, f.safeX + f.safeW - g.size.x);
		const float maxY = std::max(minY, f.safeY + f.safeH - g.size.y);
		g.pos.x = std::clamp(g.pos.x, f.safeX, maxX);
		g.pos.y = std::clamp(g.pos.y, minY, maxY);
		return g;
	}

	// Clamp window geometry respecting explicit user drags (customPos):
	// - Auto-anchored (!customPos): always clears topOffsetPx (CSS Back icon / in-match Ping HUD).
	// - User-dragged (customPos): stays at the user's explicit position inside the safe rect,
	//   temporarily shifting below topOffsetPx when the window horizontally overlaps the top-left
	//   in-match Ping HUD strip or the CSS "B Go Back (Hold)" icon (~11% width).
	Geometry ClampGeometryForState(Geometry g, bool customPos, const FrameInput& f, float fontPx) noexcept
	{
		if (!customPos)
			return ClampGeometry(g, f, fontPx);

		g = ClampToSafeRect(g, f, fontPx);
		const float topClr = f.onStageSelect ? 0.0f : std::max(0.0f, f.topOffsetPx);
		if ((f.inMatch || f.onCss) && topClr > 0.0f)
		{
			const float protectRightX = f.inMatch
				? ((f.topLeftBoxRightPx > 0.0f)
					? (f.topLeftBoxRightPx + std::round(8.0f * f.scale))
					: (f.safeX + std::max(f.safeW * 0.25f, 240.0f * f.scale)))
				: (f.safeX + std::max(f.safeW * 0.11f, 120.0f * f.scale));
			if (g.pos.x < protectRightX)
			{
				const float minY = f.safeY + std::round(8.0f * f.scale) + topClr;
				if (g.pos.y < minY)
				{
					const float maxY = std::max(minY, f.safeY + f.safeH - g.size.y);
					g.pos.y = std::clamp(minY, minY, maxY);
				}
			}
		}
		return g;
	}

	// Default layout: anchored TOP-LEFT (directly under top-left Ping when topOffsetPx > 0),
	// starting collapsed as compact "> Chat (T)" pill on fresh profiles so CSS/gameplay stay
	// unobstructed; once a player opens chat, their open preference persists across sessions.
	Geometry DefaultGeometry(const FrameInput& f, float fontPx) noexcept
	{
		const float spectateSc = std::clamp(std::max(1.0f, f.safeH) / 720.0f, 0.55f, 3.0f);
		const float pad = f.isSpectate ? std::round(12.0f * spectateSc) : std::round(8.0f * f.scale);
		const float topClr = f.onStageSelect ? 0.0f : std::max(0.0f, f.topOffsetPx);
		Geometry g{};
		g.size = {
			std::min(22.0f * fontPx, f.safeW * (f.isSpectate ? 0.34f : 0.32f)),
			std::min((f.isSpectate ? 12.5f : 12.0f) * fontPx, f.safeH * (f.isSpectate ? 0.36f : 0.35f))
		};
		g.pos = { std::round(f.safeX + pad), std::round(f.safeY + pad + topClr) };
		g.collapsed = true;
		return ClampGeometry(g, f, fontPx);
	}

	bool IsLegacyV3BottomRightAutoAnchor(const Geometry& g, const FrameInput& f) noexcept
	{
		const float rightTol = std::max(f.safeW * 0.08f, 32.0f * f.scale);
		const float bottomTol = std::max(f.safeH * 0.05f, 24.0f * f.scale);
		const float safeRight = f.safeX + f.safeW;
		const float safeBottom = f.safeY + f.safeH;
		const float gRight = g.pos.x + g.size.x;
		const float gBottom = g.pos.y + g.size.y;
		return g.pos.x >= (f.safeX + f.safeW * 0.45f) &&
		       g.pos.y >= (f.safeY + f.safeH * 0.45f) &&
		       gRight >= (safeRight - rightTol) &&
		       gRight <= (safeRight + 8.0f * f.scale) &&
		       gBottom >= (safeBottom - bottomTol) &&
		       gBottom <= (safeBottom + 8.0f * f.scale);
	}

	bool IsLegacyTopLeftDefault(const Geometry& g, const FrameInput& f) noexcept
	{
		const float maxDefaultX = f.safeX + std::max(28.0f * f.scale, f.safeW * 0.025f);
		const float topClr = f.onStageSelect ? 0.0f : std::max(0.0f, f.topOffsetPx);
		const float pingClearance = ComputeTopLeftChatOffsetBelowPing(std::max(1.0f, f.safeH), f.scale);
		const float maxDefaultY = f.safeY + std::max(28.0f * f.scale, f.safeH * 0.04f) +
		                          std::max(topClr, pingClearance);
		return g.pos.x <= maxDefaultX && g.pos.y <= maxDefaultY;
	}

	struct LoadedGeometry
	{
		Geometry geom{};
		bool customPos = false;
		bool needsMigrationSave = false;
	};

	std::optional<LoadedGeometry> LoadGeometry(ImVec2 display, const FrameInput& f, float fontPx)
	{
		if (display.x <= 0.0f || display.y <= 0.0f)
			return std::nullopt;
		std::string text;
		{
			std::lock_guard lk(g_cfgMtx);
			text = g_cfgWindow;
		}
		if (text.empty() || text.size() > 80)
			return std::nullopt;

		int version = 0, x = 0, y = 0, w = 0, h = 0, c = 0, custom = 0;
		const int parsed = std::sscanf(text.c_str(), "%d %d %d %d %d %d %d",
		                               &version, &x, &y, &w, &h, &c, &custom);
		auto inRange = [](int v) { return v >= 0 && v <= kGeometryUnit; };
		auto frac = [](int v, float total) {
			return static_cast<float>(v) * total / static_cast<float>(kGeometryUnit);
		};

		if (version == kGeometryVersion && parsed == 7)
		{
			if (!inRange(x) || !inRange(y) || !inRange(w) || !inRange(h) ||
			    w < kGeometryUnit / 50 || h < kGeometryUnit / 50 ||
			    (c != 0 && c != 1) || (custom != 0 && custom != 1))
				return std::nullopt;
			const bool isCustom = (custom != 0);
			if (!isCustom)
			{
				Geometry def = DefaultGeometry(f, fontPx);
				def.collapsed = (c != 0);
				return LoadedGeometry{ def, false, false };
			}
			Geometry g{ { frac(x, display.x), frac(y, display.y) },
			            { frac(w, display.x), frac(h, display.y) },
			            c != 0 };
			return LoadedGeometry{ ClampToSafeRect(g, f, fontPx), true, false };
		}

		// Migrate legacy v2 ("2 x y w h c") and v3 ("3 x y w h c", 0.3.18):
		// - Always preserve the player's saved open/collapsed preference (`c != 0`).
		// - For v3, invalidate buggy 0.3.18 CSS bottom-right auto-anchored positions so
		//   existing users immediately return to top-left without being stuck bottom-right.
		// - For v2/v3 top-left default positions, upgrade cleanly to dynamic top-left
		//   DefaultGeometry (`customPos = false`) while keeping explicit user drags (`customPos = true`).
		if ((version == 2 || version == 3) && parsed == 6)
		{
			if (!inRange(x) || !inRange(y) || !inRange(w) || !inRange(h) ||
			    w < kGeometryUnit / 50 || h < kGeometryUnit / 50)
				return std::nullopt;
			Geometry g{ { frac(x, display.x), frac(y, display.y) },
			            { frac(w, display.x), frac(h, display.y) },
			            c != 0 };
			const bool normBottomRight =
				(x >= 4500 && y >= 4500 && (x + w) >= 9200 && (y + h) >= 9500);
			const bool buggyV3BottomRight =
				(version == 3) && (normBottomRight || IsLegacyV3BottomRightAutoAnchor(g, f));
			if (buggyV3BottomRight || IsLegacyTopLeftDefault(g, f))
			{
				Geometry def = DefaultGeometry(f, fontPx);
				def.collapsed = (c != 0);
				return LoadedGeometry{ def, false, true };
			}
			return LoadedGeometry{ ClampToSafeRect(g, f, fontPx), true, true };
		}

		return std::nullopt;
	}

	void SaveGeometry(const Geometry& g, bool customPos, ImVec2 display)
	{
		if (display.x <= 0.0f || display.y <= 0.0f)
			return;
		auto unit = [](float v, float total) {
			return std::clamp(static_cast<int>(v / total * static_cast<float>(kGeometryUnit) + 0.5f), 0, kGeometryUnit);
		};
		std::lock_guard lk(g_cfgMtx);
		g_cfgWindow = fmt::format("{} {} {} {} {} {} {}", kGeometryVersion,
			unit(g.pos.x, display.x), unit(g.pos.y, display.y),
			unit(g.size.x, display.x), unit(g.size.y, display.y),
			g.collapsed ? 1 : 0, customPos ? 1 : 0);
		SaveConfigLocked();
	}

	bool Differs(const Geometry& a, const Geometry& b) noexcept
	{
		auto apart = [](float x, float y) { return std::abs(x - y) > 1.0f; };
		return apart(a.pos.x, b.pos.x) || apart(a.pos.y, b.pos.y) ||
		       apart(a.size.x, b.size.x) || apart(a.size.y, b.size.y) ||
		       a.collapsed != b.collapsed;
	}

	const MemberInfo* FindMember(const FrameInput& f, std::string_view uid) noexcept
	{
		for (const auto& m : f.members)
		{
			if (m.uid == uid)
				return &m;
		}
		return nullptr;
	}

	bool IsUidHidden(const FrameInput& f, const std::string& uid)
	{
		if (const auto* m = FindMember(f, uid))
		{
			if (m->hidden)
				return true;
		}
		if (f.isHiddenFn && f.isHiddenFn(uid))
			return true;
		return s.localHiddenUids.contains(uid);
	}

	bool AllOthersIgnored(const FrameInput& f)
	{
		bool anyone = false;
		for (const auto& m : f.members)
		{
			if (m.isMe)
				continue;
			if (!IsUidHidden(f, m.uid))
				return false;
			anyone = true;
		}
		return anyone;
	}

	int UnreadCount(const FrameInput& f)
	{
		int unread = 0;
		for (auto it = f.lines.rbegin(); it != f.lines.rend() && it->id > s.readUpTo; ++it)
		{
			if (it->kind != 0u)
				continue;
			if (!IsUidHidden(f, it->uid))
				++unread;
		}
		return unread;
	}

	std::string MakeTitle(int unread)
	{
		std::string key;
		{
			std::lock_guard lk(g_keyMtx);
			key = g_keyLabel;
		}
		std::string title = key.empty() ? "Chat" : fmt::format("Chat ({})", key);
		if (unread > 0)
			title += fmt::format(" - {} unread", unread);
		return title;
	}

	bool ControlKeyDown() noexcept
	{
		const ImGuiIO& io = ImGui::GetIO();
		return io.ConfigMacOSXBehaviors ? io.KeySuper : io.KeyCtrl;
	}

	// ---- Exact BrawlOnline Quick-Chat 4-Way D-Pad Compass ----
	struct WrappedQc
	{
		std::vector<std::pair<const char*, const char*>> lines;
		float w = 0.0f;
		float h = 0.0f;
	};

	WrappedQc WrapQc(ImFont* font, float size, const std::string& text, float maxW, float lineH)
	{
		WrappedQc out;
		if (!font || text.empty())
			return out;
		const float fontScale = (font->FontSize > 0.0f) ? (size / font->FontSize) : 1.0f;
		const char* p = text.data();
		const char* const end = p + text.size();
		while (p < end)
		{
			const char* e = font->CalcWordWrapPositionA(fontScale, p, end, std::max(8.0f, maxW));
			if (e <= p)
			{
				size_t step = 1;
				const unsigned char b = static_cast<unsigned char>(*p);
				if ((b & 0xE0u) == 0xC0u) step = 2;
				else if ((b & 0xF0u) == 0xE0u) step = 3;
				else if ((b & 0xF8u) == 0xF0u) step = 4;
				e = p + std::min(step, static_cast<size_t>(end - p));
			}
			const char* lineEnd = e;
			while (lineEnd > p && lineEnd[-1] == ' ')
				--lineEnd;
			out.w = std::max(out.w, font->CalcTextSizeA(size, FLT_MAX, 0.0f, p, lineEnd).x);
			out.lines.emplace_back(p, lineEnd);
			p = e;
			while (p < end && *p == ' ')
				++p;
		}
		out.h = static_cast<float>(out.lines.size()) * lineH;
		return out;
	}

	void DrawQuickChatCompass(const FrameInput& f, ImFont* font, float fontPx)
	{
		const auto& qc = f.quickChat;
		if (!qc.open || !font)
			return;
		constexpr float kTextScale = 1.35f;
		constexpr float kArm = 1.05f;
		constexpr float kPad = 1.0f;
		constexpr float kGap = 0.8f;
		constexpr float kSideMax = 10.5f;
		constexpr float kUpDownMin = 20.0f;
		constexpr float kMaxWidth = 40.0f;
		constexpr uint64_t kAppearMs = 120;

		const uint64_t nowMs = qc.nowMs ? qc.nowMs : NowSteadyMs();
		const uint64_t elapsed = (nowMs >= qc.sinceMs) ? (nowMs - qc.sinceMs) : 0u;
		const float alpha = std::min(1.0f, static_cast<float>(elapsed) / static_cast<float>(kAppearMs));

		ImDrawList* dl = ImGui::GetForegroundDrawList();
		const float cx = f.safeX + f.safeW * 0.5f;
		const float cy = f.safeY + f.safeH * 0.5f;
		const float t = std::round(fontPx * kTextScale);
		const float lineH = std::ceil(font->CalcTextSizeA(t, FLT_MAX, 0.0f, "Ag").y);
		const float arm = std::round(kArm * t);
		const float dpad = 3.0f * arm;
		const float pad = kPad * t;
		const float gap = kGap * t;
		const float maxW = std::min(f.safeW * 0.78f, kMaxWidth * t);
		const float sideMax = std::max(4.0f * t, std::min(kSideMax * t, (maxW - 2.0f * pad - dpad - 2.0f * gap) * 0.5f));

		// Directions: 0=Up, 1=Right, 2=Down, 3=Left
		std::array<WrappedQc, 4> w;
		w[3] = WrapQc(font, t, qc.groupPhrases[3], sideMax, lineH);
		w[1] = WrapQc(font, t, qc.groupPhrases[1], sideMax, lineH);
		const float dash = 1.2f * t;
		const float sideW = std::max({ w[3].w, w[1].w, dash });
		const float middleW = 2.0f * sideW + 2.0f * gap + dpad;
		const float upDownMax = std::max(middleW, std::min(maxW - 2.0f * pad, kUpDownMin * t));
		w[0] = WrapQc(font, t, qc.groupPhrases[0], upDownMax, lineH);
		w[2] = WrapQc(font, t, qc.groupPhrases[2], upDownMax, lineH);

		const float noticeT = std::round(t * 0.85f);
		const float noticeLineH = std::ceil(font->CalcTextSizeA(noticeT, FLT_MAX, 0.0f, "Ag").y);
		const float innerW = std::max({ middleW, w[0].w, w[2].w });
		const WrappedQc noticeW = WrapQc(font, noticeT, qc.errorNotice, innerW, noticeLineH);

		const float upH = std::max(w[0].h, lineH);
		const float downH = std::max(w[2].h, lineH);
		const float middleH = std::max({ dpad, w[3].h, w[1].h });
		const float timerH = std::max(2.0f * f.scale, std::round(0.12f * t));
		float innerH = upH + gap + middleH + gap + downH;
		if (!qc.errorNotice.empty())
			innerH += gap * 0.8f + noticeW.h;

		const float panelW = std::ceil(innerW + 2.0f * pad);
		const float panelH = std::ceil(innerH + 2.0f * pad);
		const float x0 = std::clamp(std::round(cx - panelW * 0.5f), f.safeX, std::max(f.safeX, f.safeX + f.safeW - panelW));
		const float y0 = std::clamp(std::round(cy - panelH * 0.5f), f.safeY, std::max(f.safeY, f.safeY + f.safeH - panelH));
		const float x1 = x0 + panelW;
		const float y1 = y0 + panelH;
		const float radius = std::round(0.55f * t);

		for (int i = 3; i >= 1; --i)
		{
			const float grow = static_cast<float>(i) * 2.0f * f.scale;
			dl->AddRectFilled(ImVec2(x0 - grow, y0 - grow + 2.0f * f.scale),
				ImVec2(x1 + grow, y1 + grow + 2.0f * f.scale),
				FadeColor(IM_COL32(0, 0, 0, 40), alpha), radius + grow);
		}
		dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), FadeColor(IM_COL32(17, 18, 23, 238), alpha), radius);
		dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), FadeColor(IM_COL32(255, 255, 255, 26), alpha), radius, 0, std::max(1.0f, f.scale));

		const float gx = std::round(x0 + pad + innerW * 0.5f);
		const float gy = std::round(y0 + pad + upH + gap + middleH * 0.5f);
		const float h = arm * 0.5f;
		const float big = arm * 1.5f;
		const float rnd = std::round(0.22f * arm);
		const ImU32 armCol = FadeColor(IM_COL32(64, 68, 80, 255), alpha);
		const ImU32 accent = ColorOf(qc.portSlot);
		dl->AddRectFilled(ImVec2(gx - h, gy - big), ImVec2(gx + h, gy + big), armCol, rnd);
		dl->AddRectFilled(ImVec2(gx - big, gy - h), ImVec2(gx + big, gy + h), armCol, rnd);

		struct ArmDesc { ImVec2 a, b; ImDrawFlags corners; ImVec2 dir; };
		const std::array<ArmDesc, 4> arms = {{
			{ { gx - h, gy - big }, { gx + h, gy - h }, ImDrawFlags_RoundCornersTop, { 0, -1 } },
			{ { gx + h, gy - h }, { gx + big, gy + h }, ImDrawFlags_RoundCornersRight, { 1, 0 } },
			{ { gx - h, gy + h }, { gx + h, gy + big }, ImDrawFlags_RoundCornersBottom, { 0, 1 } },
			{ { gx - big, gy - h }, { gx - h, gy + h }, ImDrawFlags_RoundCornersLeft, { -1, 0 } },
		}};
		const float notch = 0.3f * arm;
		for (int d = 0; d < 4; ++d)
		{
			const auto& a = arms[static_cast<size_t>(d)];
			const bool lit = (d == qc.group);
			if (lit)
				dl->AddRectFilled(a.a, a.b, FadeColor(accent, alpha), rnd, a.corners);
			const ImVec2 c((a.a.x + a.b.x) * 0.5f + a.dir.x * 0.08f * arm,
				(a.a.y + a.b.y) * 0.5f + a.dir.y * 0.08f * arm);
			const ImVec2 tip(c.x + a.dir.x * notch * 0.6f, c.y + a.dir.y * notch * 0.6f);
			const ImVec2 side(-a.dir.y * notch * 0.7f, a.dir.x * notch * 0.7f);
			const ImVec2 base(c.x - a.dir.x * notch * 0.4f, c.y - a.dir.y * notch * 0.4f);
			dl->AddTriangleFilled(tip,
				ImVec2(base.x + side.x, base.y + side.y),
				ImVec2(base.x - side.x, base.y - side.y),
				FadeColor(lit ? IM_COL32(17, 18, 23, 220) : IM_COL32(150, 155, 172, 255), alpha));
		}
		dl->AddCircleFilled(ImVec2(gx, gy), 0.2f * arm, FadeColor(IM_COL32(44, 47, 56, 255), alpha));

		auto drawLines = [&](const WrappedQc& wt, float x, float top, float lh, int align, float sz, ImU32 col) {
			float y = top;
			for (const auto& [b, e] : wt.lines)
			{
				const float lw = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, b, e).x;
				const float lx = (align == 0) ? x : (align == 1 ? x - lw * 0.5f : x - lw);
				dl->AddText(font, sz, ImVec2(std::round(lx), std::round(y)), col, b, e);
				y += lh;
			}
		};

		struct Place { float x, top; int align; }; // 0=left, 1=center, 2=right
		const std::array<Place, 4> places = {{
			{ gx, y0 + pad + upH - std::max(w[0].h, lineH), 1 },
			{ gx + big + gap, gy - std::max(w[1].h, lineH) * 0.5f, 0 },
			{ gx, y0 + pad + upH + gap + middleH + gap, 1 },
			{ gx - big - gap, gy - std::max(w[3].h, lineH) * 0.5f, 2 },
		}};
		const ImU32 textCol = FadeColor(IM_COL32(236, 238, 244, 255), alpha);
		const ImU32 dashCol = FadeColor(IM_COL32(86, 90, 104, 255), alpha);
		for (int d = 0; d < 4; ++d)
		{
			const auto& pl = places[static_cast<size_t>(d)];
			const auto& m = w[static_cast<size_t>(d)];
			if (m.lines.empty())
			{
				const float dx = (pl.align == 0) ? pl.x : (pl.align == 1 ? pl.x - dash * 0.5f : pl.x - dash);
				const float dy = std::round(pl.top + lineH * 0.5f);
				const float thick = std::max(2.0f * f.scale, std::round(0.1f * t));
				dl->AddRectFilled(ImVec2(dx, dy - thick * 0.5f), ImVec2(dx + dash, dy + thick * 0.5f), dashCol, thick * 0.5f);
				continue;
			}
			drawLines(m, pl.x, pl.top, lineH, pl.align, t, textCol);
		}
		if (!qc.errorNotice.empty())
		{
			const float top = y0 + pad + upH + gap + middleH + gap + downH + gap * 0.8f;
			drawLines(noticeW, gx, top, noticeLineH, 1, noticeT, FadeColor(IM_COL32(255, 176, 128, 255), alpha));
		}

		// Remaining-time progress bar at bottom of panel
		const uint64_t openMs = qc.openMs ? qc.openMs : 3000u;
		const uint64_t sinceLast = (nowMs >= qc.lastPressMs) ? (nowMs - qc.lastPressMs) : 0u;
		const float fill = std::clamp(1.0f - static_cast<float>(sinceLast) / static_cast<float>(openMs), 0.0f, 1.0f);
		const float left = x0 + radius;
		const float right = x1 - radius;
		const float ty = y1 - timerH * 1.5f;
		const float mid = (left + right) * 0.5f;
		const float half = (right - left) * 0.5f * fill;
		dl->AddRectFilled(ImVec2(mid - half, ty - timerH * 0.5f), ImVec2(mid + half, ty + timerH * 0.5f),
			FadeColor(accent, alpha * 0.85f), timerH * 0.5f);
	}

	// ---- Chat window drawing helpers ----
	void DrawTextSizeItems()
	{
		const int percent = TextSizePercent();
		ImGui::PushItemFlag(ImGuiItemFlags_SelectableDontClosePopup, true);
		if (ImGui::MenuItem("Increase font size", nullptr, false, percent < kTextSizeSteps.back()))
			SetTextSize(NextTextSize(percent, true));
		if (ImGui::MenuItem("Decrease font size", nullptr, false, percent > kTextSizeSteps.front()))
			SetTextSize(NextTextSize(percent, false));
		if (ImGui::MenuItem(fmt::format("Reset font size ({}%)", percent).c_str(), nullptr, false, percent != 100))
			SetTextSize(100);
		ImGui::PopItemFlag();
	}

	void NameButton(std::string_view text, ImU32 color, const std::string& uid, bool clickable,
	                float yOffset = 0.0f, std::optional<size_t> line = std::nullopt)
	{
		const ImVec2 size = ImGui::CalcTextSize(text.data(), text.data() + text.size());
		ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::InvisibleButton("##name", ImVec2(std::max(size.x, 1.0f), size.y + yOffset),
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
		const ImGuiID id = ImGui::GetItemID();
		const bool hovered = clickable && !s.selecting &&
		                     ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
		                                          ImGuiHoveredFlags_AllowWhenBlockedByPopup);
		bool clicked = false;
		for (const ImGuiMouseButton button : { ImGuiMouseButton_Left, ImGuiMouseButton_Right })
		{
			if (hovered && ImGui::IsMouseClicked(button))
			{
				s.namePressId = id;
				s.namePressButton = button;
			}
			if (s.namePressId == id && s.namePressButton == button && ImGui::IsMouseReleased(button))
			{
				s.namePressId = 0;
				clicked = hovered;
			}
		}
		pos.y += yOffset;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImU32 col = ImGui::GetColorU32(color);
		draw->AddText(pos, col, text.data(), text.data() + text.size());
		if (line)
		{
			const float width = ImGui::GetFont()
				->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x;
			s.runs.push_back({ *line, 0, std::string(text), pos, width });
		}
		if (hovered)
			draw->AddLine({ pos.x, pos.y + size.y }, { pos.x + size.x, pos.y + size.y }, col);
		if (clicked && clickable)
		{
			s.openMenu = true;
			s.menuUid = uid;
			s.confirmReport = false;
		}
	}

	std::string CopyText(const FrameInput& f, const LineInfo& line)
	{
		if (line.kind == 2u)
			return line.text;
		const bool hidden = (line.kind == 0u) && !s.revealed.contains(line.id) && IsUidHidden(f, line.uid);
		return hidden ? (line.name + ":") : (line.name + ": " + line.text);
	}

	size_t TextOffset(const LineInfo& line) noexcept
	{
		return (line.kind == 2u) ? 0u : (line.name.size() + 2u);
	}

	void DrawWrappedChatText(const std::string& text, ImU32 color, size_t line, size_t offset)
	{
		ImGuiWindow* const window = ImGui::GetCurrentWindow();
		ImFont* const font = ImGui::GetFont();
		const float size = ImGui::GetFontSize();
		const float fontScale = (font->FontSize > 0.0f) ? (size / font->FontSize) : 1.0f;
		const ImVec2 at(window->DC.CursorPos.x, window->DC.CursorPos.y + window->DC.CurrLineTextBaseOffset);
		const float wrap = std::max(16.0f, ImGui::CalcWrapWidthForPos(window->DC.CursorPos, 0.0f));
		const size_t firstRun = s.runs.size();
		const char* const begin = text.data();
		const char* const end = begin + text.size();
		float y = at.y;
		float widest = 0.0f;
		const char* p = begin;
		do
		{
			const char* const newline = std::find(p, end, '\n');
			const char* row = p;
			do
			{
				const char* eol = font->CalcWordWrapPositionA(fontScale, row, newline, wrap);
				if (eol <= row && row < newline)
				{
					size_t step = 1;
					const unsigned char b = static_cast<unsigned char>(*row);
					if ((b & 0xE0u) == 0xC0u) step = 2;
					else if ((b & 0xF0u) == 0xE0u) step = 3;
					else if ((b & 0xF8u) == 0xF0u) step = 4;
					eol = row + std::min(step, static_cast<size_t>(newline - row));
				}
				const float w = font->CalcTextSizeA(size, FLT_MAX, 0.0f, row, eol).x;
				widest = std::max(widest, w);
				s.runs.push_back({ line, offset + static_cast<size_t>(row - begin), std::string(row, eol), ImVec2(at.x, y), w });
				y += size;
				row = eol;
				while (row < newline && (*row == ' ' || *row == '\t'))
					++row;
			} while (row < newline);
			p = (newline < end) ? (newline + 1) : end;
		} while (p < end);

		const ImVec2 textSize(std::trunc(widest + 0.99999f), y - at.y);
		const ImRect bb(at, ImVec2(at.x + textSize.x, at.y + textSize.y));
		ImGui::ItemSize(textSize, 0.0f);
		if (!ImGui::ItemAdd(bb, 0))
			return;
		const ImU32 col = ImGui::GetColorU32(color);
		ImDrawList* const draw = ImGui::GetWindowDrawList();
		for (size_t i = firstRun; i < s.runs.size(); ++i)
		{
			const Run& r = s.runs[i];
			draw->AddText(font, size, r.pos, col, r.text.data(), r.text.data() + r.text.size());
		}
	}

	void DrawStaffBadgeTag(std::string_view tier, float scale, float yOffset = 0.0f)
	{
		const char* label = nullptr;
		ImU32 fg = 0;
		ImU32 bg = 0;
		ImU32 border = 0;
		if (tier == "owner")
		{
			label = "Owner";
			fg = IM_COL32(250, 206, 98, 255);
			bg = IM_COL32(246, 192, 64, 42);
			border = IM_COL32(246, 192, 64, 150);
		}
		else if (tier == "dev")
		{
			label = "Dev";
			fg = IM_COL32(126, 214, 255, 255);
			bg = IM_COL32(72, 168, 255, 42);
			border = IM_COL32(104, 196, 255, 150);
		}
		else if (tier == "gm")
		{
			label = "GM";
			fg = IM_COL32(118, 226, 170, 255);
			bg = IM_COL32(64, 196, 132, 42);
			border = IM_COL32(96, 216, 158, 150);
		}
		else
		{
			return;
		}
		const float fontPx = ImGui::GetFontSize();
		const float badgeFontPx = std::max(10.0f, fontPx * 0.78f);
		ImFont* const font = ImGui::GetFont();
		const ImVec2 txtSize = font->CalcTextSizeA(badgeFontPx, FLT_MAX, 0.0f, label);
		const float padX = std::round(4.0f * scale);
		const float padY = std::round(1.0f * scale);
		const float pillW = std::ceil(txtSize.x + padX * 2.0f);
		const float pillH = std::ceil(txtSize.y + padY * 2.0f);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float pillY = pos.y + yOffset + std::floor(std::max(0.0f, (fontPx - pillH) * 0.5f));
		const float alpha = ImGui::GetStyle().Alpha;
		ImGui::Dummy(ImVec2(pillW, fontPx + yOffset));
		ImDrawList* const dl = ImGui::GetWindowDrawList();
		const float rounding = std::round(3.0f * scale);
		dl->AddRectFilled(
			ImVec2(pos.x, pillY),
			ImVec2(pos.x + pillW, pillY + pillH),
			FadeColor(bg, alpha),
			rounding);
		dl->AddRect(
			ImVec2(pos.x, pillY),
			ImVec2(pos.x + pillW, pillY + pillH),
			FadeColor(border, alpha),
			rounding,
			0,
			std::max(1.0f, scale));
		dl->AddText(
			font,
			badgeFontPx,
			ImVec2(pos.x + padX, pillY + padY),
			FadeColor(fg, alpha),
			label);
		ImGui::SameLine(0.0f, std::round(4.0f * scale));
	}

	void DrawLine(const FrameInput& f, const LineInfo& line, size_t index)
	{
		if (line.kind == 2u)
		{
			DrawWrappedChatText(line.text, f.isSpectate ? kSpectateSystemColor : kSystemColor, index, 0);
			return;
		}
		ImGui::PushID(static_cast<int>(line.id));
		const bool own = (line.kind == 1u);
		if (!line.staffBadge.empty())
			DrawStaffBadgeTag(line.staffBadge, f.scale, 0.0f);
		const std::string prefix = line.name.empty() ? (own ? "You:" : "Peer:") : (line.name + ":");
		NameButton(prefix, ColorOf(line.color), line.uid, !own && !line.uid.empty(), 0.0f, index);
		ImGui::SameLine(0.0f, ImGui::CalcTextSize(" ").x);

		const bool ignored = !own && !line.uid.empty() && IsUidHidden(f, line.uid) && !s.revealed.contains(line.id);
		if (ignored)
		{
			const float avail = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
			ImVec2 size = ImGui::CalcTextSize(line.text.data(), line.text.data() + line.text.size(), false, avail);
			size.x = std::max(size.x, 8.0f * f.scale);
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			if (ImGui::InvisibleButton("##spoiler", size))
				s.revealed.insert(line.id);
			ImGui::GetWindowDrawList()->AddRectFilled(pos, { pos.x + size.x, pos.y + size.y },
				ImGui::GetColorU32(ImGui::IsItemHovered() ? kSpoilerHoverColor : kSpoilerColor),
				4.0f * f.scale);
		}
		else
		{
			DrawWrappedChatText(line.text, ImGui::GetColorU32(ImGuiCol_Text), index, TextOffset(line));
		}
		ImGui::PopID();
	}

	const LineInfo* FindLine(const FrameInput& f, uint64_t id) noexcept
	{
		for (const auto& l : f.lines)
		{
			if (l.id == id)
				return &l;
		}
		return nullptr;
	}

	float RunWidth(const Run& r, size_t bytes)
	{
		return ImGui::GetFont()
			->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f, r.text.data(),
				r.text.data() + std::min(bytes, r.text.size())).x;
	}

	size_t RunByteAt(const Run& r, float x)
	{
		float left = 0.0f;
		size_t pos = 0;
		while (pos < r.text.size())
		{
			size_t next = pos + 1;
			while (next < r.text.size() && (static_cast<uint8_t>(r.text[next]) & 0xC0u) == 0x80u)
				++next;
			const float right = RunWidth(r, next);
			if (x < (left + right) * 0.5f)
				return pos;
			left = right;
			pos = next;
		}
		return r.text.size();
	}

	std::optional<SelPoint> HitTest(const FrameInput& f, ImVec2 m)
	{
		if (s.runs.empty())
			return std::nullopt;
		auto point = [&](const Run& r, size_t at) {
			return SelPoint{ f.lines[r.line].id, r.offset + at };
		};
		const Run& last = s.runs.back();
		if (m.y < s.runs.front().pos.y)
			return point(s.runs.front(), 0);
		if (m.y >= last.pos.y + ImGui::GetFontSize())
			return point(last, last.text.size());
		size_t i = s.runs.size() - 1;
		while (i > 0 && s.runs[i].pos.y > m.y)
			--i;
		size_t first = i;
		while (first > 0 && s.runs[first - 1].pos.y == s.runs[i].pos.y)
			--first;
		for (size_t k = first; k <= i; ++k)
		{
			const Run& r = s.runs[k];
			if (m.x < r.pos.x)
			{
				if (k == first)
					return point(r, 0);
				const Run& prev = s.runs[k - 1];
				return (m.x - (prev.pos.x + prev.width) < r.pos.x - m.x)
					? point(prev, prev.text.size())
					: point(r, 0);
			}
			if (m.x < r.pos.x + r.width)
				return point(r, RunByteAt(r, m.x - r.pos.x));
		}
		return point(s.runs[i], s.runs[i].text.size());
	}

	struct Selected
	{
		size_t fromLine = 0, from = 0, toLine = 0, to = 0;
	};

	std::optional<Selected> GetSelection(const FrameInput& f)
	{
		if (!s.selAnchor)
			return std::nullopt;
		auto indexOf = [&](uint64_t id) -> std::optional<size_t> {
			for (size_t i = 0; i < f.lines.size(); ++i)
			{
				if (f.lines[i].id == id)
					return i;
			}
			return std::nullopt;
		};
		const auto a = indexOf(s.selAnchor->id);
		const auto b = indexOf(s.selHead.id);
		if (!a || !b)
		{
			s.selAnchor.reset();
			return std::nullopt;
		}
		Selected sel{ *a, s.selAnchor->offset, *b, s.selHead.offset };
		if (std::pair(sel.toLine, sel.to) < std::pair(sel.fromLine, sel.from))
			sel = { sel.toLine, sel.to, sel.fromLine, sel.from };
		if (sel.fromLine == sel.toLine && sel.from == sel.to)
			return std::nullopt;
		return sel;
	}

	std::string SelectedText(const FrameInput& f, const Selected& sel)
	{
		std::string out;
		for (size_t i = sel.fromLine; i <= sel.toLine; ++i)
		{
			const std::string text = CopyText(f, f.lines[i]);
			const size_t from = std::min(i == sel.fromLine ? sel.from : size_t{ 0 }, text.size());
			const size_t to = std::min(i == sel.toLine ? sel.to : text.size(), text.size());
			if (from < to)
				out.append(text, from, to - from);
			if (i < sel.toLine)
				out += '\n';
		}
		return out;
	}

	void DrawSelection(const Selected& sel)
	{
		ImDrawList* const draw = ImGui::GetWindowDrawList();
		const ImU32 col = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
		const float h = ImGui::GetFontSize();
		const float space = ImGui::GetFont()->CalcTextSizeA(h, FLT_MAX, 0.0f, " ").x;
		for (size_t k = 0; k < s.runs.size(); ++k)
		{
			const Run& r = s.runs[k];
			if (r.line < sel.fromLine || r.line > sel.toLine)
				continue;
			const size_t from = (r.line == sel.fromLine) ? sel.from : 0u;
			const size_t to = (r.line == sel.toLine) ? sel.to : SIZE_MAX;
			const size_t end = r.offset + r.text.size();
			const size_t a = std::max(from, r.offset);
			const size_t b = std::min(to, end);
			const bool through = to > end;
			if (a > end || (a >= b && !through))
				continue;
			const float x0 = r.pos.x + RunWidth(r, a - r.offset);
			float x1 = r.pos.x + RunWidth(r, b - r.offset);
			if (through)
			{
				const bool nextOnRow = (k + 1 < s.runs.size() && s.runs[k + 1].pos.y == r.pos.y);
				x1 = nextOnRow ? s.runs[k + 1].pos.x : (x1 + space);
			}
			draw->AddRectFilled({ x0, r.pos.y }, { x1, r.pos.y + h }, col);
		}
	}

	void SelectText(const FrameInput& f)
	{
		ImGuiWindow* const window = ImGui::GetCurrentWindow();
		const ImGuiIO& io = ImGui::GetIO();
		bool pressed = false;
		if (!s.runs.empty())
		{
			const ImGuiID id = window->GetID("##select");
			const ImRect rows(window->InnerRect.Min.x, s.runs.front().pos.y,
				window->InnerRect.Max.x, s.runs.back().pos.y + ImGui::GetFontSize());
			if (ImGui::ItemAdd(rows, id, nullptr, ImGuiItemFlags_NoNav))
			{
				bool hovered = false;
				bool held = false;
				pressed = ImGui::ButtonBehavior(rows, id, &hovered, &held,
					ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
					ImGuiButtonFlags_PressedOnClick);
			}
		}
		const auto at = pressed ? HitTest(f, io.MousePos) : std::nullopt;
		if (at && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			const int clicks = ImGui::GetMouseClickedCount(ImGuiMouseButton_Left);
			s.selAnchor = *at;
			s.selHead = *at;
			s.selecting = true;
			s.selectingChars = (clicks < 2);
			if (clicks >= 2)
			{
				if (const LineInfo* ln = FindLine(f, at->id))
				{
					const std::string text = CopyText(f, *ln);
					size_t a = std::min(at->offset, text.size());
					size_t b = a;
					if (clicks == 2)
					{
						while (a > 0 && text[a - 1] != ' ') --a;
						while (b < text.size() && text[b] != ' ') ++b;
					}
					else
					{
						a = 0;
						b = text.size();
					}
					s.selAnchor->offset = a;
					s.selHead.offset = b;
				}
			}
		}
		else if (at && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
		{
			s.menuLine = at->id;
			ImGui::OpenPopup("##linesmenu");
		}
		else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsPopupOpen("##linesmenu"))
		{
			s.selAnchor.reset();
		}

		if (s.selecting && ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			if (s.selectingChars)
			{
				if (const auto p = HitTest(f, io.MousePos))
					s.selHead = *p;
			}
			const ImRect inner = window->InnerRect;
			const float out = (io.MousePos.y < inner.Min.y) ? (io.MousePos.y - inner.Min.y)
				: (io.MousePos.y > inner.Max.y ? (io.MousePos.y - inner.Max.y) : 0.0f);
			if (out != 0.0f)
			{
				const float speed = (std::abs(out) + ImGui::GetFontSize()) * 8.0f * io.DeltaTime;
				ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + std::copysign(speed, out), 0.0f, ImGui::GetScrollMaxY()));
			}
		}
		else
		{
			s.selecting = false;
		}

		if (!s.wasTyping && ControlKeyDown() && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_C, false))
		{
			if (const auto sel = GetSelection(f))
				ImGui::SetClipboardText(SelectedText(f, *sel).c_str());
		}
	}

	void DrawLinesMenu(const FrameInput& f)
	{
		if (!ImGui::BeginPopup("##linesmenu", ImGuiWindowFlags_NoNav))
			return;
		if (ImGui::MenuItem("Copy", fmt::format("{}C", kShortcutPrefix).c_str()))
		{
			if (const auto sel = GetSelection(f))
				ImGui::SetClipboardText(SelectedText(f, *sel).c_str());
			else if (const LineInfo* line = FindLine(f, s.menuLine))
				ImGui::SetClipboardText(CopyText(f, *line).c_str());
		}
		if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}

	void DrawDPadGlyph(ImDrawList* draw, ImVec2 p, float h, ImU32 col, ImU32 hole)
	{
		const float arm = std::round(h / 3.0f);
		const float x = std::round(p.x);
		const float y = std::round(p.y + (h - 3.0f * arm) * 0.5f);
		const float rnd = 0.3f * arm;
		draw->AddRectFilled({ x + arm, y }, { x + 2.0f * arm, y + 3.0f * arm }, col, rnd);
		draw->AddRectFilled({ x, y + arm }, { x + 3.0f * arm, y + 2.0f * arm }, col, rnd);
		draw->AddCircleFilled({ x + 1.5f * arm, y + 1.5f * arm }, 0.28f * arm, hole);
	}

	float DPadWidth()
	{
		return 3.0f * std::round(0.8f * ImGui::GetTextLineHeight() / 3.0f);
	}

	void QuickChatIcon()
	{
		const float h = ImGui::GetTextLineHeight();
		const float w = DPadWidth();
		const ImVec2 item = ImGui::GetCursorScreenPos();
		ImGui::InvisibleButton("##quickchat", ImVec2(w, h));
		if (ImGui::IsItemHovered())
		{
			ImGui::BeginTooltip();
			ImGui::TextUnformatted("Quick Chat (D-Pad)");
			ImGui::EndTooltip();
		}
		DrawDPadGlyph(ImGui::GetWindowDrawList(),
			{ item.x, item.y + ImGui::GetStyle().FramePadding.y + 0.1f * h },
			0.8f * h, ImGui::GetColorU32(kSystemColor), ImGui::GetColorU32(ImGuiCol_MenuBarBg));
	}

	std::string FitSingleLineText(ImFont* font, float fontPx, const std::string& text, float maxWidth)
	{
		if (text.empty() || maxWidth <= 1.0f)
			return {};
		auto measure = [&](std::string_view sv) -> float {
			if (sv.empty())
				return 0.0f;
			return font
				? font->CalcTextSizeA(fontPx, FLT_MAX, 0.0f, sv.data(), sv.data() + sv.size()).x
				: ImGui::CalcTextSize(sv.data(), sv.data() + sv.size()).x;
		};
		if (measure(text) <= maxWidth)
			return text;
		constexpr std::string_view kEllipsis = "...";
		const float ellW = measure(kEllipsis);
		if (ellW >= maxWidth)
			return {};
		size_t cut = text.size();
		while (cut > 0u)
		{
			--cut;
			while (cut > 0u && (static_cast<uint8_t>(text[cut]) & 0xC0u) == 0x80u)
				--cut;
			if (measure(std::string_view(text.data(), cut)) + ellW <= maxWidth)
				break;
		}
		while (cut > 0u && (text[cut - 1u] == ' ' || text[cut - 1u] == ','))
			--cut;
		if (cut == 0u)
			return {};
		return text.substr(0u, cut) + "...";
	}

	void DrawMenuBarPlayers(const FrameInput& f)
	{
		if (f.isSpectate)
			return;

		bool anyone = false;
		for (const auto& m : f.members)
		{
			if (m.isMe)
				continue;
			anyone = true;
			ImGui::PushID(m.uid.c_str());
			const bool hidden = IsUidHidden(f, m.uid);
			if (!m.staffBadge.empty())
				DrawStaffBadgeTag(m.staffBadge, f.scale, ImGui::GetStyle().FramePadding.y);
			NameButton(m.name, ColorOf(m.color), m.uid, !m.uid.empty(), ImGui::GetStyle().FramePadding.y);
			if (hidden)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, kSystemColor);
				ImGui::TextUnformatted("(ignored)");
				ImGui::PopStyleColor();
			}
			ImGui::PopID();
		}
		if (!anyone)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, kSystemColor);
			ImGui::TextUnformatted("Nobody else here yet");
			ImGui::PopStyleColor();
		}

		const bool canShowCode = ShouldDisplayMenuBarCode(f);
		const float gap = 6.0f * f.scale;
		const float codeW = !canShowCode
			? 0.0f
			: ImGui::CalcTextSize(f.code.data(), f.code.data() + f.code.size()).x;
		const bool quick = f.onCss && !f.isSpectate;
		const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
		const float minStart = ImGui::GetCursorPosX() + 8.0f * f.scale;
		bool showCode = canShowCode;
		auto calcStart = [&] {
			const float afterQuick = showCode ? codeW : 0.0f;
			const float quickW = quick ? (DPadWidth() + (afterQuick > 0.0f ? 2.0f * gap : 0.0f)) : 0.0f;
			return right - quickW - afterQuick;
		};
		if (calcStart() <= minStart)
			showCode = false;
		if (calcStart() <= minStart)
			return;
		ImGui::SetCursorPosX(calcStart());
		if (quick)
		{
			QuickChatIcon();
			if (showCode)
				ImGui::SameLine(0.0f, 2.0f * gap);
		}
		if (showCode)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, kSystemColor);
			ImGui::TextUnformatted(f.code.data(), f.code.data() + f.code.size());
			ImGui::PopStyleColor();
		}
	}

	void DrawMemberMenu(const FrameInput& f)
	{
		if (s.openMenu)
		{
			ImGui::OpenPopup("##member");
			s.openMenu = false;
		}
		if (!ImGui::BeginPopup("##member", ImGuiWindowFlags_NoNav))
			return;
		const MemberInfo* m = FindMember(f, s.menuUid);
		if (!m || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		{
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			return;
		}
		const std::string who = m->code.empty() ? m->name : fmt::format("{} ({})", m->name, m->code);
		ImGui::PushStyleColor(ImGuiCol_Text, ColorOf(m->color));
		ImGui::TextUnformatted(who.data(), who.data() + who.size());
		ImGui::PopStyleColor();
		ImGui::Separator();
		const bool hidden = IsUidHidden(f, m->uid);
		if (!s.confirmReport)
		{
			if (ImGui::MenuItem(hidden ? "Unignore user" : "Ignore user"))
			{
				const bool nextHidden = !hidden;
				if (nextHidden)
				{
					s.revealed.clear();
					s.localHiddenUids.insert(m->uid);
				}
				else
				{
					s.localHiddenUids.erase(m->uid);
				}
				if (f.setHiddenFn)
					f.setHiddenFn(m->uid, nextHidden);
				ImGui::CloseCurrentPopup();
			}
			ImGui::PushItemFlag(ImGuiItemFlags_SelectableDontClosePopup, true);
			if (ImGui::MenuItem("Report..."))
				s.confirmReport = true;
			ImGui::PopItemFlag();
		}
		else
		{
			ImGui::TextUnformatted("Send their recent messages to the moderators?");
			if (ImGui::Button("Report"))
			{
				if (!f.reportFn || !f.reportFn(m->uid))
					SetNotice("Nothing to report.");
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (ImGui::Button("Cancel"))
				ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	std::string ForTheBox(std::string_view clip, size_t maxCodePoints, size_t maxBytes)
	{
		std::string out;
		size_t codePoints = 0;
		size_t pos = 0;
		while (pos < clip.size() && codePoints < maxCodePoints)
		{
			const size_t start = pos;
			const auto c = ChatText::DecodeUtf8(clip, &pos);
			if (!c)
			{
				++pos;
				continue;
			}
			std::string_view bytes = clip.substr(start, pos - start);
			if (*c == '\n' || *c == '\r' || *c == '\t')
				bytes = " ";
			else if (*c < 0x20 || *c == 0x7F)
				continue;
			if (out.size() + bytes.size() > maxBytes)
				break;
			out.append(bytes);
			++codePoints;
		}
		return out;
	}

	int BoxCallback(ImGuiInputTextCallbackData* data)
	{
		const auto text = [data] {
			return std::string_view(data->Buf, static_cast<size_t>(data->BufTextLen));
		};
		if (s.edit != Edit::None)
		{
			const int a = std::clamp(std::min(s.selStart, s.selEnd), 0, data->BufTextLen);
			const int b = std::clamp(std::max(s.selStart, s.selEnd), 0, data->BufTextLen);
			switch (s.edit)
			{
			case Edit::Cut:
				data->DeleteChars(a, b - a);
				break;
			case Edit::Paste:
			{
				const char* clip = ImGui::GetClipboardText();
				data->DeleteChars(a, b - a);
				data->CursorPos = a;
				const size_t usedBytes = text().size();
				const size_t usedCp = ChatText::CountCodePoints(text());
				const std::string paste = ForTheBox(clip ? clip : "",
					ChatText::kMaxMessageCodePoints - std::min(usedCp, ChatText::kMaxMessageCodePoints),
					ChatText::kMaxMessageBytes - std::min(usedBytes, ChatText::kMaxMessageBytes));
				data->InsertChars(a, paste.data(), paste.data() + paste.size());
				break;
			}
			case Edit::SelectAll:
				data->SelectAll();
				data->CursorPos = data->BufTextLen;
				break;
			case Edit::Restore:
				data->SelectionStart = a;
				data->SelectionEnd = b;
				data->CursorPos = b;
				break;
			case Edit::End:
				data->CursorPos = data->BufTextLen;
				data->SelectionStart = data->SelectionEnd = data->CursorPos;
				break;
			case Edit::None:
				break;
			}
			s.edit = Edit::None;
		}
		if (s.deleteWord)
		{
			s.deleteWord = false;
			if (data->HasSelection())
			{
				const int a = std::min(data->SelectionStart, data->SelectionEnd);
				data->DeleteChars(a, std::abs(data->SelectionEnd - data->SelectionStart));
			}
			else
			{
				const int cursor = std::clamp(data->CursorPos, 0, data->BufTextLen);
				const int start = static_cast<int>(ChatText::WordRuboutStart(text(), static_cast<size_t>(cursor)));
				data->DeleteChars(start, cursor - start);
			}
		}
		const std::string_view kept = ChatText::Truncate(text(), ChatText::kMaxMessageCodePoints, ChatText::kMaxMessageBytes);
		if (kept.size() < text().size())
			data->DeleteChars(static_cast<int>(kept.size()), static_cast<int>(text().size() - kept.size()));
		s.selStart = data->SelectionStart;
		s.selEnd = data->SelectionEnd;
		return 0;
	}

	bool DrawBoxMenu()
	{
		if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
			s.menuWasTyping = s.wasTyping;
		if (!ImGui::BeginPopupContextItem("##boxmenu"))
			return false;
		const std::string_view text(s.input.data());
		const int len = static_cast<int>(text.size());
		const int a = std::clamp(std::min(s.selStart, s.selEnd), 0, len);
		const int b = std::clamp(std::max(s.selStart, s.selEnd), 0, len);
		const bool selection = s.menuWasTyping && a < b;
		const std::string selected(text.substr(static_cast<size_t>(a), static_cast<size_t>(b - a)));
		const char* clip = ImGui::GetClipboardText();
		const bool canPaste = clip && clip[0] != '\0' && len < static_cast<int>(ChatText::kMaxMessageBytes);
		auto item = [](const char* label, char key, bool enabled) {
			return ImGui::MenuItem(label, fmt::format("{}{}", kShortcutPrefix, key).c_str(), false, enabled);
		};
		Edit edit = Edit::None;
		bool chosen = false;
		if (item("Cut", 'X', selection))
		{
			ImGui::SetClipboardText(selected.c_str());
			edit = Edit::Cut;
			chosen = true;
		}
		if (item("Copy", 'C', selection))
		{
			ImGui::SetClipboardText(selected.c_str());
			edit = Edit::Restore;
			chosen = true;
		}
		if (item("Paste", 'V', canPaste))
		{
			if (!s.menuWasTyping)
				s.selStart = s.selEnd = len;
			edit = Edit::Paste;
			chosen = true;
		}
		ImGui::Separator();
		if (item("Select all", 'A', len > 0))
		{
			edit = Edit::SelectAll;
			chosen = true;
		}
		if (chosen)
		{
			s.edit = edit;
			s.focusInput = true;
			s.refocusFrames = kRefocusFrames;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return true;
	}

	void StopTyping(const FrameInput& f)
	{
		s.wasTyping = false;
		s.refocusFrames = 0;
		s.edit = Edit::None;
		g_typing.store(false, std::memory_order_release);
		if (f.typingSignalFn)
			f.typingSignalFn(false);
		if (f.blockKeyboardFn)
			f.blockKeyboardFn(false);
	}

	int ParseWxKeyCodeFromLabel(std::string_view label) noexcept
	{
		if (label.empty())
			return 'T';
		if (label.size() == 1)
		{
			const unsigned char c = static_cast<unsigned char>(label[0]);
			if (c >= 'a' && c <= 'z')
				return static_cast<int>(c - 'a' + 'A');
			return static_cast<int>(c);
		}
		if (label == "Enter") return 13; // WXK_RETURN
		if (label == "Tab") return 9;    // WXK_TAB
		if (label == "Space") return 32; // WXK_SPACE
		if (label.size() >= 2 && label.size() <= 3 && (label[0] == 'F' || label[0] == 'f'))
		{
			int fnNum = 0;
			bool valid = true;
			for (size_t i = 1; i < label.size(); ++i)
			{
				if (label[i] < '0' || label[i] > '9')
				{
					valid = false;
					break;
				}
				fnNum = fnNum * 10 + (label[i] - '0');
			}
			if (valid && fnNum >= 1 && fnNum <= 12)
				return 340 + (fnNum - 1); // WXK_F1 (340) .. WXK_F12 (351)
		}
		return 'T';
	}
} // namespace

void Configure(const std::filesystem::path& onlineDir)
{
	std::string keyExpr = "T";
	{
		std::lock_guard lk(g_cfgMtx);
		g_cfgTextSize = 100;
		g_cfgWindow.clear();
		g_cfgDisableChat = false;
		g_cfgChatKey = "T";
		g_cfgPath.clear();
		if (!onlineDir.empty())
		{
			g_cfgPath = onlineDir / "chat-ui.ini";
			LoadConfigLocked();
		}
		keyExpr = g_cfgChatKey;
		if (const char* envKey = std::getenv("FORGLORY_CHAT_KEY"); envKey && envKey[0])
			keyExpr = envKey;
		else if (const char* envKey2 = std::getenv("SM4SHNET_CHAT_KEY"); envKey2 && envKey2[0])
			keyExpr = envKey2;
		if (const char* envDis = std::getenv("FORGLORY_DISABLE_CHAT"); envDis && envDis[0])
			g_cfgDisableChat = (std::strcmp(envDis, "1") == 0 || std::strcmp(envDis, "true") == 0 || std::strcmp(envDis, "yes") == 0);
		else if (const char* envDis2 = std::getenv("SM4SHNET_DISABLE_CHAT"); envDis2 && envDis2[0])
			g_cfgDisableChat = (std::strcmp(envDis2, "1") == 0 || std::strcmp(envDis2, "true") == 0 || std::strcmp(envDis2, "yes") == 0);
		bool autoClose = false;
		if (const char* envAuto = std::getenv("FORGLORY_CHAT_AUTO_CLOSE"); envAuto && envAuto[0])
			autoClose = (std::strcmp(envAuto, "1") == 0 || std::strcmp(envAuto, "true") == 0 || std::strcmp(envAuto, "yes") == 0);
		else if (const char* envAuto2 = std::getenv("SM4SHNET_CHAT_AUTO_CLOSE"); envAuto2 && envAuto2[0])
			autoClose = (std::strcmp(envAuto2, "1") == 0 || std::strcmp(envAuto2, "true") == 0 || std::strcmp(envAuto2, "yes") == 0);
		g_cfgAutoCloseOnScreenChange.store(autoClose, std::memory_order_release);
	}
	SetChatKey(keyExpr);
}

void SetAutoCloseOnScreenChange(bool enabled) noexcept
{
	g_cfgAutoCloseOnScreenChange.store(enabled, std::memory_order_release);
}

bool IsAutoCloseOnScreenChangeEnabled() noexcept
{
	return g_cfgAutoCloseOnScreenChange.load(std::memory_order_acquire);
}

bool HasNonWhitespaceInput(std::string_view text) noexcept
{
	for (unsigned char c : text)
	{
		if (c > 0x20u && c != 0x7Fu)
			return true;
	}
	return false;
}

std::string FormatTypingIndicator(const std::vector<MemberInfo>& members, int dotPhase, size_t maxNameChars)
{
	std::vector<std::string> names;
	std::set<std::string> seenUids;
	for (const auto& m : members)
	{
		if (m.isMe || m.hidden || !m.typing)
			continue;
		if (!m.uid.empty() && !seenUids.insert(m.uid).second)
			continue;
		std::string clean = m.name;
		if (auto sanitized = ChatText::Clean(clean))
			clean = std::move(*sanitized);
		if (clean.empty())
			clean = "Player";
		names.push_back(std::move(clean));
	}
	if (names.empty())
		return {};

	const int phase = ((dotPhase % 3) + 3) % 3;
	const char* dots = (phase == 0) ? "." : ((phase == 1) ? ".." : "...");

	if (names.size() == 1u)
	{
		const size_t cap = std::max<size_t>(1u, maxNameChars);
		const std::string& rawName = names[0];
		std::string truncated;
		size_t cpCount = 0u;
		size_t i = 0u;
		while (i < rawName.size() && cpCount < cap)
		{
			const unsigned char b = static_cast<unsigned char>(rawName[i]);
			size_t step = 1u;
			if ((b & 0xE0u) == 0xC0u) step = 2u;
			else if ((b & 0xF0u) == 0xE0u) step = 3u;
			else if ((b & 0xF8u) == 0xF0u) step = 4u;
			if (i + step > rawName.size())
				step = rawName.size() - i;
			truncated.append(rawName.data() + i, step);
			i += step;
			++cpCount;
		}
		return fmt::format("{} is typing{}", truncated, dots);
	}
	return fmt::format("{} players are typing{}", names.size(), dots);
}

bool IsDisabled() noexcept
{
	std::lock_guard lk(g_cfgMtx);
	return g_cfgDisableChat;
}

void SetDisabledForTest(bool disabled) noexcept
{
	std::lock_guard lk(g_cfgMtx);
	g_cfgDisableChat = disabled;
}

std::string KeyLabel(std::string_view expression)
{
	constexpr std::string_view kSpaces = " \t\r\n";
	const size_t first = expression.find_first_not_of(kSpaces);
	if (first == std::string_view::npos)
		return "";
	expression = expression.substr(first, expression.find_last_not_of(kSpaces) - first + 1);
	std::string_view name;
	if (expression.size() >= 2 && expression.front() == '`' && expression.back() == '`' &&
	    expression.substr(1, expression.size() - 2).find('`') == std::string_view::npos)
	{
		name = expression.substr(1, expression.size() - 2);
	}
	else if (std::all_of(expression.begin(), expression.end(), [](char c) {
		return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
	}))
	{
		name = expression;
	}
	else
	{
		return std::string(expression);
	}
	const size_t colon = name.rfind(':');
	if (colon != std::string_view::npos)
		name = name.substr(colon + 1);
	if (name.size() == 1 && std::isalnum(static_cast<unsigned char>(name[0])))
		return std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0]))));
	using Pair = std::pair<std::string_view, std::string_view>;
	static constexpr Pair kNames[] = {
		{ "RETURN", "Enter" }, { "Return", "Enter" }, { "TAB", "Tab" },
		{ "SPACE", "Space" }, { "space", "Space" }, { "GRAVE", "`" },
		{ "Tilde", "`" }, { "grave", "`" }, { "MINUS", "-" }, { "EQUALS", "=" },
		{ "LBRACKET", "[" }, { "RBRACKET", "]" }, { "BACKSLASH", "\\" },
		{ "SEMICOLON", ";" }, { "APOSTROPHE", "'" }, { "COMMA", "," },
		{ "PERIOD", "." }, { "SLASH", "/" },
	};
	for (const auto& [k, v] : kNames)
	{
		if (name == k)
			return std::string(v);
	}
	return std::string(name);
}

void SetChatKey(std::string_view expression)
{
	std::string label = KeyLabel(expression);
	if (label.find("##") != std::string::npos)
		label.clear();
	g_chatKeyWxCode.store(ParseWxKeyCodeFromLabel(label), std::memory_order_release);
	std::lock_guard lk(g_keyMtx);
	g_keyLabel = std::move(label);
}

int GetChatKeyWxCode() noexcept
{
	return g_chatKeyWxCode.load(std::memory_order_acquire);
}

void Activate() noexcept
{
	g_activate.store(true, std::memory_order_release);
}

void SetForceOpen(bool open) noexcept
{
	if (!open && !g_shown.load(std::memory_order_acquire))
	{
		// Never pre-arm a collapse request while chat is not shown (e.g. RoomLeave() while
		// Smash4OverlayUi skips Display() on !chatActive && !IsShown()), or it would leak into
		// the next room/match and force chat minimized.
		g_forceOpenReq.store(0, std::memory_order_release);
		return;
	}
	g_forceOpenReq.store(open ? 1 : -1, std::memory_order_release);
}

bool IsTyping() noexcept
{
	return g_typing.load(std::memory_order_acquire);
}

bool ShowsLines() noexcept
{
	return g_linesShown.load(std::memory_order_acquire);
}

bool IsShown() noexcept
{
	return g_shown.load(std::memory_order_acquire);
}

void Reset() noexcept
{
	s = UiState{};
	g_activate.store(false, std::memory_order_release);
	g_forceOpenReq.store(0, std::memory_order_release);
	g_typing.store(false, std::memory_order_release);
	g_linesShown.store(false, std::memory_order_release);
	g_shown.store(false, std::memory_order_release);
	g_lastRect = {};
}

void GetLastRenderedRect(bool& outVisible, bool& outCollapsed,
                         float& outX0, float& outY0, float& outX1, float& outY1) noexcept
{
	outVisible = g_lastRect.visible;
	outCollapsed = g_lastRect.collapsed;
	outX0 = g_lastRect.x0;
	outY0 = g_lastRect.y0;
	outX1 = g_lastRect.x1;
	outY1 = g_lastRect.y1;
}

bool ShouldDisplayMenuBarCode(const FrameInput& frame) noexcept
{
	auto trimAscii = [](std::string_view sv) noexcept {
		while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
			sv.remove_prefix(1u);
		while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t'))
			sv.remove_suffix(1u);
		return sv;
	};
	auto eqAsciiNoCase = [](std::string_view a, std::string_view b) noexcept {
		if (a.size() != b.size())
			return false;
		for (size_t i = 0; i < a.size(); ++i)
		{
			const unsigned char ca = static_cast<unsigned char>(a[i]);
			const unsigned char cb = static_cast<unsigned char>(b[i]);
			const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + ('a' - 'A')) : ca;
			const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + ('a' - 'A')) : cb;
			if (la != lb)
				return false;
		}
		return true;
	};
	const std::string_view code = trimAscii(frame.code);
	if (code.empty())
		return false;
	for (const auto& m : frame.members)
	{
		if (m.isMe)
			continue;
		if (eqAsciiNoCase(trimAscii(m.name), code))
			return false;
	}
	return true;
}

float GetLastRenderedAlpha() noexcept
{
	return g_lastRect.alpha;
}

void EnsureClipboardInstalled() noexcept
{
	if (!ImGui::GetCurrentContext())
		return;
	ImGuiIO& io = ImGui::GetIO();
	if (io.GetClipboardTextFn != &Win32GetClipboardText)
	{
		io.GetClipboardTextFn = &Win32GetClipboardText;
		io.SetClipboardTextFn = &Win32SetClipboardText;
	}
}

std::string FormatSpectatorViewersLine(
	const std::vector<MemberInfo>& spectators,
	const std::vector<MemberInfo>& members,
	uint32_t totalViewerCount,
	bool hasMore,
	size_t maxNames)
{
	const auto& source = !spectators.empty() ? spectators : members;
	std::vector<std::string> names;
	std::set<std::string> seen;
	names.reserve(source.size());
	for (const auto& m : source)
	{
		const std::string clean = TrimAscii(m.name);
		if (clean.empty())
			continue;
		if (seen.insert(clean).second)
			names.push_back(clean);
	}
	if (names.empty())
		return {};

	const size_t cap = std::max<size_t>(1u, maxNames);
	const size_t shown = std::min(names.size(), cap);
	std::string out = "Viewers: ";
	for (size_t i = 0u; i < shown; ++i)
	{
		if (i > 0u)
			out += ", ";
		out += names[i];
	}
	const uint32_t totalKnown = static_cast<uint32_t>(names.size());
	const uint32_t effectiveTotal = std::max(totalViewerCount, totalKnown);
	if (effectiveTotal > static_cast<uint32_t>(shown))
		out += fmt::format(" +{}", effectiveTotal - static_cast<uint32_t>(shown));
	else if (hasMore)
		out += " ...";
	return out;
}

CollapseStepResult StepCollapseState(CollapseState& st, const CollapseStepInput& in) noexcept
{
	CollapseStepResult res{};
	if (!in.active)
	{
		st.hasForceOverride = false;
		st.forceCollapsed = false;
		st.peek = false;
		st.stageSelectAutoCollapsed = false;
		st.screenChangeAutoCollapsed = false;
		st.deferredAutoClose = false;
		st.prevActive = false;
		st.prevOnCss = false;
		st.prevOnStageSelect = false;
		st.prevInMatch = false;
		st.prevIsSpectate = false;
		st.lastEffectiveCollapsed = EffectiveCollapsed(st);
		res.collapsed = st.lastEffectiveCollapsed;
		return res;
	}

	const bool firstActive = !st.initialized || !st.prevActive;
	const bool groupChanged = !st.initialized || (in.groupNumber != st.prevGroupNumber);
	const bool spectateChanged = st.initialized && st.prevActive && (in.isSpectate != st.prevIsSpectate);
	const bool stageSelectChanged = st.initialized && st.prevActive && (in.onStageSelect != st.prevOnStageSelect);
	const bool matchStarted = st.initialized && st.prevActive && (!st.prevInMatch && in.inMatch);
	const bool matchEnded = st.initialized && st.prevActive && (st.prevInMatch && !in.inMatch);
	const bool cssChanged = st.initialized && st.prevActive && (in.onCss != st.prevOnCss);
	const bool screenChanged = matchStarted || matchEnded || stageSelectChanged || cssChanged;

	// 1. Group transitions clear transient overrides & peek, and recompute all-ignored.
	if (groupChanged)
	{
		st.hasForceOverride = false;
		st.forceCollapsed = false;
		st.screenChangeAutoCollapsed = false;
		st.deferredAutoClose = false;
		if (st.peek)
		{
			st.peek = false;
			res.clearTypingForSceneChange = true;
		}
		st.ignoredAutoCollapsed = in.allIgnored;
	}
	else if (in.allIgnored && !st.prevAllIgnored)
	{
		st.ignoredAutoCollapsed = true;
		st.deferredAutoClose = false;
		if (st.peek)
		{
			st.peek = false;
			res.clearTypingForSceneChange = true;
		}
	}
	else if (!in.allIgnored && st.prevAllIgnored)
	{
		st.ignoredAutoCollapsed = false;
	}

	// 2. Live disabling of Auto-Close clears any screen-change auto-collapse override immediately.
	if (!in.autoCloseOnScreenChange)
	{
		st.screenChangeAutoCollapsed = false;
		if (!st.peek)
			st.deferredAutoClose = false;
	}

	// 3. Scene / match / spectate transitions fold back temporary peek or auto-close open chat
	//    without mutating userCollapsed and without abruptly cutting off active typing.
	if (spectateChanged)
	{
		st.screenChangeAutoCollapsed = false;
		st.deferredAutoClose = false;
		if (st.peek)
		{
			st.peek = false;
			res.clearTypingForSceneChange = true;
		}
	}
	else if (!in.isSpectate && screenChanged)
	{
		const bool effectivelyTyping = in.wasTyping && !res.clearTypingForSceneChange;
		if (st.peek)
		{
			if (effectivelyTyping)
				st.deferredAutoClose = true;
			else
				st.peek = false;
		}
		if (in.autoCloseOnScreenChange)
		{
			if (effectivelyTyping)
				st.deferredAutoClose = true;
			else if (!EffectiveCollapsed(st))
				st.screenChangeAutoCollapsed = true;
		}
	}

	// 4. Finish deferred auto-close as soon as the player finishes typing (send / Esc / blur).
	if (st.deferredAutoClose && !in.wasTyping)
	{
		st.deferredAutoClose = false;
		st.peek = false;
		if (in.autoCloseOnScreenChange && !in.isSpectate)
			st.screenChangeAutoCollapsed = true;
		else if (!in.isSpectate && in.onStageSelect && !st.userCollapsed)
			st.stageSelectAutoCollapsed = true;
	}

	// 5. Stage Select temporary auto-collapse (never mutates userCollapsed; leaving SSS
	//    naturally restores userCollapsed unless screenChangeAutoCollapsed holds it closed).
	if (in.isSpectate)
	{
		st.stageSelectAutoCollapsed = false;
		st.screenChangeAutoCollapsed = false;
	}
	else if (in.onStageSelect && (!st.prevOnStageSelect || firstActive))
	{
		const bool effectivelyTyping = in.wasTyping && !res.clearTypingForSceneChange;
		if (!effectivelyTyping && !st.peek)
			st.stageSelectAutoCollapsed = true;
		else if (effectivelyTyping && in.autoCloseOnScreenChange)
			st.deferredAutoClose = true;
	}
	else if (!in.onStageSelect)
	{
		st.stageSelectAutoCollapsed = false;
	}

	// 6. Explicit pre-Begin user toggle (chevron click / spectate pill / Hide button).
	if (in.userToggled)
	{
		ApplyExplicitUserToggle(st, in.userToggleTargetCollapsed);
		res.userPreferenceChanged = true;
	}

	// 7. Transient programmatic SetForceOpen (never mutates userCollapsed or chat-ui.ini).
	if (in.forceOpenReq != 0)
	{
		st.hasForceOverride = true;
		st.forceCollapsed = (in.forceOpenReq < 0);
		st.peek = false;
		st.stageSelectAutoCollapsed = false;
		st.screenChangeAutoCollapsed = false;
		st.deferredAutoClose = false;
		st.ignoredAutoCollapsed = false;
		res.forceApplied = true;
	}

	// 8. Hotkey Activate (T): if currently collapsed, open as temporary peek without
	//    mutating userCollapsed or chat-ui.ini.
	if (in.activateReq)
	{
		if (EffectiveCollapsed(st))
		{
			st.peek = true;
			st.deferredAutoClose = false;
		}
	}

	st.initialized = true;
	st.prevActive = true;
	st.prevOnCss = in.onCss;
	st.prevOnStageSelect = in.onStageSelect;
	st.prevInMatch = in.inMatch;
	st.prevIsSpectate = in.isSpectate;
	st.prevAllIgnored = in.allIgnored;
	st.prevGroupNumber = in.groupNumber;
	st.lastEffectiveCollapsed = EffectiveCollapsed(st);
	res.collapsed = st.lastEffectiveCollapsed;
	return res;
}

void Display(const FrameInput& f)
{
	EnsureClipboardInstalled();
	if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
		s.selecting = false;

	bool disabled = false;
	{
		std::lock_guard lk(g_cfgMtx);
		disabled = g_cfgDisableChat;
	}

	const uint64_t now = NowSteadyMs();
	const float spectateSc = std::clamp(std::max(1.0f, f.safeH) / 720.0f, 0.55f, 3.0f);
	const float uiScale = f.isSpectate ? spectateSc : f.scale;
	const float fontPx = f.isSpectate
		? ComputeSpectateHudFontPx(std::max(1.0f, f.safeH))
		: ComputeChatFontPx(std::max(1.0f, f.safeH), f.scale, TextSizePercent());

	// Suppress both text chat and Quick-Chat compass cleanly when Disable In-Game Chat is active.
	if (disabled)
	{
		g_linesShown.store(false, std::memory_order_release);
		g_shown.store(false, std::memory_order_release);
		g_lastRect = {};
		g_activate.store(false, std::memory_order_release);
		g_forceOpenReq.store(0, std::memory_order_release);
		s.spectateToggleReq = 0;
		CollapseStepInput inactiveIn{};
		inactiveIn.active = false;
		(void)StepCollapseState(s.collapseState, inactiveIn);
		s.applied.collapsed = s.collapseState.userCollapsed;
		s.interacting = false;
		StopTyping(f);
		return;
	}

	// Quick-Chat compass draws even when chat text window is collapsed or inactive on CSS.
	if (f.quickChat.open)
	{
		ImFont* qcFont = f.fallbackFont ? f.fallbackFont : ImGui::GetFont();
		DrawQuickChatCompass(f, qcFont, fontPx);
	}

	if (!f.active)
	{
		g_linesShown.store(false, std::memory_order_release);
		g_shown.store(false, std::memory_order_release);
		g_lastRect = {};
		g_activate.store(false, std::memory_order_release);
		// Discard any session-teardown SetForceOpen(false) queued when leaving a match/room
		// so it never leaks into the next active session and forces chat minimized.
		g_forceOpenReq.store(0, std::memory_order_release);
		s.spectateToggleReq = 0;
		CollapseStepInput inactiveIn{};
		inactiveIn.active = false;
		(void)StepCollapseState(s.collapseState, inactiveIn);
		s.applied.collapsed = s.collapseState.userCollapsed;
		s.interacting = false;
		StopTyping(f);
		return;
	}

	// Track newest line for auto-scroll & unread badge
	const uint64_t newest = f.lines.empty() ? 0u : f.lines.back().id;
	if (newest != s.newestLine)
	{
		s.newestLine = newest;
		if (s.atBottom)
			s.scrollToBottom = true;
	}
	const bool ignoredAll = AllOthersIgnored(f);

	// Pick crisp ImGui font sized to fontPx (precaches native TTF font at exact pixel height).
	// Scale chatFont->Scale BEFORE PushFont() and Begin() so the collapsed title bar ("> Chat (T)"),
	// CalcTextSize(), and open window content all use exact target fontPx from Frame 1 onward,
	// without ever leaving a stale per-window FontWindowScale behind when fonts swap!
	ImFont* chatFont = ImGui_GetFont(std::round(fontPx));
	if (!chatFont)
		chatFont = f.fallbackFont ? f.fallbackFont : ImGui::GetFont();
	const float baseFontSize = (chatFont && chatFont->FontSize > 0.0f) ? chatFont->FontSize : 13.0f;
	const float savedFontScale = chatFont ? chatFont->Scale : 1.0f;
	const float desiredFontScale = (std::abs(baseFontSize - fontPx) <= 0.6f)
		? 1.0f
		: std::clamp(fontPx / baseFontSize, 0.40f, 3.0f);
	struct ScopedFontScaleRestore
	{
		ImFont* font = nullptr;
		float saved = 1.0f;
		~ScopedFontScaleRestore()
		{
			if (font)
				font->Scale = saved;
		}
	};
	ScopedFontScaleRestore fontScaleRestore{ chatFont, savedFontScale };
	if (chatFont)
		chatFont->Scale = savedFontScale * desiredFontScale;
	ImGui::PushFont(chatFont);
	const float effFontPx = (chatFont && chatFont->FontSize > 0.0f)
		? std::max(1.0f, ImGui::GetIO().FontGlobalScale * chatFont->FontSize * chatFont->Scale)
		: fontPx;

	const ImGuiIO& io = ImGui::GetIO();
	ImGuiWindow* const existingWin = ImGui::FindWindowByName(kWindowId);

	const bool wasPlaced = s.placed;
	const bool wasActive = s.collapseState.prevActive;
	const bool isSpectateChanged = s.collapseState.initialized && (f.isSpectate != s.collapseState.prevIsSpectate);
	const float topClrNow = f.onStageSelect ? 0.0f : std::max(0.0f, f.topOffsetPx);
	const bool fontPxChanged = (s.lastFontPx > 0.0f) && (std::abs(fontPx - s.lastFontPx) > 0.25f);
	const bool layoutMetricsChanged =
		std::abs(f.safeX - s.lastSafeX) > 0.5f || std::abs(f.safeY - s.lastSafeY) > 0.5f ||
		std::abs(f.safeW - s.lastSafeW) > 0.5f || std::abs(f.safeH - s.lastSafeH) > 0.5f ||
		std::abs(topClrNow - s.lastTopClr) > 0.5f || std::abs(f.scale - s.lastScale) > 0.01f ||
		fontPxChanged || isSpectateChanged;
	const bool inMatchChanged = (f.inMatch != s.lastInMatch);
	const bool onCssChanged = (f.onCss != s.lastOnCss);
	if (isSpectateChanged)
		s.spectateViewersRequested = false;

	bool place = std::exchange(s.needsPlace, false);
	if (existingWin == nullptr)
		place = true;
	const bool displayChanged = (io.DisplaySize.x != s.display.x || io.DisplaySize.y != s.display.y);
	if (!s.placed || displayChanged)
	{
		s.display = io.DisplaySize;
		const bool validDisplay = (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f);
		const auto loaded = validDisplay ? LoadGeometry(io.DisplaySize, f, fontPx) : std::nullopt;
		if (loaded.has_value())
		{
			s.customPos = loaded->customPos;
			s.customSize = loaded->customPos;
			s.applied = loaded->geom;
			if (!s.configLoaded)
			{
				s.collapseState.userCollapsed = loaded->geom.collapsed;
				s.configLoaded = true;
			}
			s.applied.collapsed = s.collapseState.userCollapsed;
			if (loaded->needsMigrationSave)
				SaveGeometry(s.applied, s.customPos, io.DisplaySize);
		}
		else
		{
			Geometry def = DefaultGeometry(f, fontPx);
			if (!s.configLoaded && validDisplay)
			{
				s.collapseState.userCollapsed = def.collapsed;
				s.configLoaded = true;
			}
			def.collapsed = s.collapseState.userCollapsed;
			s.customPos = false;
			s.customSize = false;
			s.applied = def;
		}
		s.placed = true;
		place = true;
	}
	else if (!s.customPos && layoutMetricsChanged)
	{
		Geometry def = DefaultGeometry(f, fontPx);
		def.collapsed = s.collapseState.userCollapsed;
		if (s.customSize && !fontPxChanged && !isSpectateChanged)
		{
			def.size = s.applied.size;
			def = ClampGeometry(def, f, fontPx);
		}
		else if (fontPxChanged)
		{
			s.customSize = false;
		}
		s.applied = def;
		place = true;
	}
	else if (s.customPos && !s.interacting && (layoutMetricsChanged || inMatchChanged || onCssChanged))
	{
		// Re-apply clamped user-dragged geometry across Match / CSS / Waiting Room / viewport transitions
		// so exiting a guarded screen cleanly restores the user's real saved pos after temporary clamping.
		place = true;
	}
	s.lastSafeX = f.safeX;
	s.lastSafeY = f.safeY;
	s.lastSafeW = f.safeW;
	s.lastSafeH = f.safeH;
	s.lastTopClr = topClrNow;
	s.lastScale = f.scale;
	s.lastFontPx = fontPx;
	s.lastInMatch = f.inMatch;
	s.lastOnCss = f.onCss;

	// Never derive collapse state from existingWin->Collapsed (spectate forces it false and
	// context recreation sets existingWin == nullptr). Consume only explicit user toggle signals.
	const bool canProcessPreToggle = wasPlaced && wasActive && !isSpectateChanged;
	if ((!canProcessPreToggle || f.isSpectate) && existingWin != nullptr)
		existingWin->WantCollapseToggle = false;
	const int spectateToggle = (canProcessPreToggle && f.isSpectate)
		? std::exchange(s.spectateToggleReq, 0) : 0;
	if (!f.isSpectate || !canProcessPreToggle)
		s.spectateToggleReq = 0;

	bool preUserToggle = false;
	bool preUserToggleTarget = s.collapseState.userCollapsed;
	if (canProcessPreToggle)
	{
		if (f.isSpectate && spectateToggle != 0)
		{
			preUserToggle = true;
			preUserToggleTarget = (spectateToggle < 0);
		}
		else if (!f.isSpectate && existingWin != nullptr && existingWin->WantCollapseToggle)
		{
			// ImGui 1.89.5 applies SetNextWindowCollapsed BEFORE processing WantCollapseToggle
			// inside Begin(), without clearing WantCollapseToggle in SetWindowCollapsed().
			// Consume WantCollapseToggle here so Begin() does not double-toggle it back.
			existingWin->WantCollapseToggle = false;
			preUserToggle = true;
			preUserToggleTarget = !s.collapseState.lastEffectiveCollapsed;
		}
	}

	const int forceReq = g_forceOpenReq.exchange(0, std::memory_order_acq_rel);
	const bool activateReq = g_activate.exchange(false, std::memory_order_acq_rel);

	CollapseStepInput stepIn{};
	stepIn.active = true;
	stepIn.onCss = f.onCss;
	stepIn.onStageSelect = f.onStageSelect;
	stepIn.inMatch = f.inMatch;
	stepIn.isSpectate = f.isSpectate;
	stepIn.allIgnored = ignoredAll;
	stepIn.wasTyping = s.wasTyping;
	stepIn.autoCloseOnScreenChange = g_cfgAutoCloseOnScreenChange.load(std::memory_order_acquire);
	stepIn.groupNumber = f.groupNumber;
	stepIn.userToggled = preUserToggle;
	stepIn.userToggleTargetCollapsed = preUserToggleTarget;
	stepIn.forceOpenReq = forceReq;
	stepIn.activateReq = activateReq;

	const CollapseStepResult stepRes = StepCollapseState(s.collapseState, stepIn);
	bool userToggled = stepRes.userPreferenceChanged;
	if (stepRes.userPreferenceChanged)
	{
		s.configLoaded = true;
		s.applied.collapsed = s.collapseState.userCollapsed;
		SaveGeometry(s.applied, s.customPos, io.DisplaySize);
	}
	if (stepRes.forceApplied)
		place = true;
	if (stepRes.clearTypingForSceneChange)
	{
		s.focusInput = false;
		StopTyping(f);
		if (ImGui::GetActiveID() != 0)
			ImGui::ClearActiveID();
	}
	if (activateReq)
	{
		// Prevent any stray character from the chat hotkey frame from landing in ##input.
		ImGui::GetIO().ClearInputCharacters();
		s.focusInput = true;
		s.refocusFrames = kRefocusFrames;
	}

	const bool collapsed = stepRes.collapsed;

	const int unread = collapsed ? UnreadCount(f) : 0;
	const std::string title = MakeTitle(unread);
	const int typingDotPhase = static_cast<int>((now / 400u) % 3u);
	const std::string typingIndicator = f.isSpectate ? std::string{} : FormatTypingIndicator(f.members, typingDotPhase);
	const std::string typingIndicatorMax = f.isSpectate ? std::string{} : FormatTypingIndicator(f.members, 2);
	if (existingWin != nullptr)
		existingWin->FontWindowScale = 1.0f;

	const float pillFontPx = effFontPx;
	const float pillFramePadX = f.isSpectate ? std::round(9.0f * spectateSc) : std::round(6.0f * f.scale);
	const float pillFramePadY = f.isSpectate ? std::round(3.0f * spectateSc) : std::round(4.0f * f.scale);
	const float spPadX = std::round(10.0f * spectateSc);
	const float spPadY = std::round(4.0f * spectateSc);
	const float spChevSize = std::max(6.0f, std::round(pillFontPx * 0.42f));
	const float spChevGap = std::round(7.0f * spectateSc);

	// Never pass SetNextWindowCollapsed(true) onto a frameless NoTitleBar spectate window;
	// spectate renders its collapsed pill explicitly inside the window body.
	ImGui::SetNextWindowCollapsed(f.isSpectate ? false : collapsed, ImGuiCond_Always);
	bool programmaticPlace = false;
	if (collapsed)
	{
		if (f.isSpectate)
		{
			const float spMargin = std::round(12.0f * spectateSc);
			const float titleTextW = std::ceil(chatFont
				? chatFont->CalcTextSizeA(pillFontPx, FLT_MAX, 0.0f, title.c_str()).x
				: ImGui::CalcTextSize(title.c_str()).x);
			const float rawW = 2.0f * spPadX + spChevSize + spChevGap + titleTextW;
			const float maxPillW = std::max(40.0f, f.safeW - 2.0f * spMargin);
			const float fitW = std::min(std::ceil(rawW), maxPillW);
			const float spPillH = pillFontPx + 2.0f * pillFramePadY + 2.0f * spPadY;
			const float pillX = std::round(f.safeX + spMargin);
			const float pillY = std::round(f.safeY + spMargin + topClrNow);
			ImGui::SetNextWindowPos(ImVec2(pillX, pillY), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(fitW, spPillH), ImGuiCond_Always);
			programmaticPlace = true;
		}
		else
		{
			const ImGuiStyle& style = ImGui::GetStyle();
			const float pad = std::round(8.0f * f.scale);
			const float titleTextW = chatFont
				? chatFont->CalcTextSizeA(pillFontPx, FLT_MAX, 0.0f, title.c_str()).x
				: ImGui::CalcTextSize(title.c_str()).x;
			const float rawW = 2.0f * pillFramePadX + pillFontPx + style.ItemInnerSpacing.x +
			                   titleTextW + 2.0f * f.scale;
			const float maxPillW = std::max(40.0f, f.safeW - 2.0f * pad);
			const float w = std::min(std::ceil(rawW), maxPillW);
			const float pillH = pillFontPx + 2.0f * pillFramePadY;
			const bool sitBesidePing = (!f.onStageSelect && f.topLeftBoxRightPx > 0.0f);
			const float pillX = f.onStageSelect
				? std::round(std::max(f.safeX, f.safeX + f.safeW - pad - w))
				: (sitBesidePing ? std::round(f.topLeftBoxRightPx + pad) : std::round(f.safeX + pad));
			const float pillY = sitBesidePing
				? std::round(f.safeY + pad)
				: std::round(f.safeY + pad + topClrNow);
			const float fitW = sitBesidePing
				? std::min(w, std::max(40.0f, (f.safeX + f.safeW - pad) - pillX))
				: w;
			ImGui::SetNextWindowPos(ImVec2(pillX, pillY), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(fitW, pillH), ImGuiCond_Always);
			programmaticPlace = true;
		}
	}
	else
	{
		const Geometry clamped = ClampGeometryForState(s.applied, s.customPos, f, fontPx);
		const bool needsStateClamp = (!s.interacting && existingWin != nullptr &&
			(existingWin->Pos.y < clamped.pos.y - 0.5f &&
			 ((!s.customPos && topClrNow > 0.0f) || (s.customPos && (f.inMatch || f.onCss) && topClrNow > 0.0f))));
		if (place || s.drawnCollapsed || needsStateClamp)
		{
			ImGui::SetNextWindowPos(clamped.pos, ImGuiCond_Always);
			ImGui::SetNextWindowSize(clamped.size, ImGuiCond_Always);
			programmaticPlace = true;
		}
		ImGui::SetNextWindowSizeConstraints(
			ImVec2(10.0f * fontPx, 6.0f * fontPx),
			ImVec2(std::max(10.0f * fontPx, f.safeW), std::max(6.0f * fontPx, f.safeH)));
	}

	// Exact BrawlOnline in-match idle fade (OnlineChatUI.cpp): dim an open idle chat window to
	// kFadedAlpha (0.35f) after kFadeAfterMs (8s) without new messages, keeping it hoverable and
	// interactive. Never idle-fade Spectator Chat: spectators actively watch chat over bright stages.
	const bool inMatchIdle = (f.lastMessageMs == 0u) ||
	                         (now >= f.lastMessageMs && (now - f.lastMessageMs) >= kFadeAfterMs);
	const bool faded = !f.isSpectate && f.inMatch && !collapsed && !s.wasTyping && !s.focusInput &&
	                   !s.hovered && !s.interacting && !s.collapseState.peek &&
	                   !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
	                   inMatchIdle;
	g_lastRect.alpha = faded ? kFadedAlpha : 1.0f;
	if (faded)
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, kFadedAlpha);
	ImGui::SetNextWindowBgAlpha(f.isSpectate ? 0.90f : (f.inMatch ? 0.55f : 0.85f));

	// Crisp dark monochrome styling scoped strictly to the Chat window.
	ImGui::PushStyleColor(ImGuiCol_WindowBg, f.isSpectate
		? ImVec4(14.0f / 255.0f, 16.0f / 255.0f, 22.0f / 255.0f, 1.0f)
		: ImVec4(0.067f, 0.071f, 0.090f, 1.0f));
	ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.082f, 0.090f, 0.118f, 0.94f));
	ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.106f, 0.118f, 0.157f, 0.96f));
	ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed, ImVec4(0.071f, 0.078f, 0.102f, 0.92f));
	ImGui::PushStyleColor(ImGuiCol_MenuBarBg, ImVec4(0.102f, 0.110f, 0.141f, 0.95f));
	ImGui::PushStyleColor(ImGuiCol_FrameBg, f.isSpectate
		? ImVec4(26.0f / 255.0f, 30.0f / 255.0f, 40.0f / 255.0f, 0.96f)
		: ImVec4(0.125f, 0.133f, 0.165f, 0.92f));
	ImGui::PushStyleColor(ImGuiCol_Border, f.isSpectate
		? ImVec4(1.0f, 1.0f, 1.0f, 0.14f)
		: (collapsed ? ImVec4(1.0f, 1.0f, 1.0f, 0.28f) : ImVec4(1.0f, 1.0f, 1.0f, 0.14f)));
	ImGui::PushStyleColor(ImGuiCol_Text, f.isSpectate
		? ImVec4(242.0f / 255.0f, 244.0f / 255.0f, 248.0f / 255.0f, 1.0f)
		: (collapsed ? ImVec4(0.96f, 0.97f, 1.0f, 1.0f) : ImVec4(0.92f, 0.93f, 0.96f, 1.0f)));
	// High-contrast placeholder text (>= 4.5:1 AA on dark charcoal FrameBg).
	ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.78f, 0.82f, 0.88f, 1.0f));
	const bool pushedSpectatePillMinSize = (f.isSpectate && collapsed);
	if (pushedSpectatePillMinSize)
		ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, f.isSpectate
		? std::round(6.0f * spectateSc)
		: std::round((collapsed ? 4.0f : 6.0f) * f.scale));
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, std::round(4.0f * uiScale));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, (f.isSpectate && collapsed)
		? ImVec2(0.0f, 0.0f)
		: ImVec2(std::round((f.isSpectate ? 10.0f : 8.0f) * uiScale),
		         std::round((f.isSpectate ? 8.0f : 6.0f) * uiScale)));
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pillFramePadX, pillFramePadY));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(std::round(8.0f * uiScale), std::round(4.0f * uiScale)));

	const ImGuiWindowFlags flags = f.isSpectate
		? (ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
		   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
		   ImGuiWindowFlags_NoNav |
		   (collapsed
		       ? (ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)
		       : ImGuiWindowFlags_None))
		: (ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
		   ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoNav |
		   (collapsed ? ImGuiWindowFlags_NoMove : ImGuiWindowFlags_None));

	bool typing = false;
	const bool open = ImGui::Begin(fmt::format("{}{}", title, kWindowId).c_str(), nullptr, flags);
	ImGui::SetWindowFontScale(1.0f);

	const bool nowCollapsed = f.isSpectate ? collapsed : ImGui::IsWindowCollapsed();
	if (!f.isSpectate && nowCollapsed != collapsed)
	{
		// Title-bar double-click handled synchronously inside ImGui::Begin() is an explicit
		// user toggle; persist immediately and preserve any custom drag position on expand.
		userToggled = true;
		ApplyExplicitUserToggle(s.collapseState, nowCollapsed);
		s.configLoaded = true;
		s.applied.collapsed = nowCollapsed;
		SaveGeometry(s.applied, s.customPos, io.DisplaySize);
		if (!nowCollapsed)
		{
			const Geometry clamped = ClampGeometryForState(s.applied, s.customPos, f, fontPx);
			ImGui::SetWindowPos(clamped.pos, ImGuiCond_Always);
			ImGui::SetWindowSize(clamped.size, ImGuiCond_Always);
			s.needsPlace = true;
		}
	}
	if (nowCollapsed && !s.drawnCollapsed && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
		ImGui::SetWindowFocus(nullptr);

	if (!f.isSpectate && !nowCollapsed && !typingIndicator.empty())
	{
		if (ImGuiWindow* const curWin = ImGui::GetCurrentWindow(); curWin != nullptr)
		{
			const ImRect tbRect = curWin->TitleBarRect();
			const float titleTextW = chatFont
				? chatFont->CalcTextSizeA(effFontPx, FLT_MAX, 0.0f, title.c_str()).x
				: ImGui::CalcTextSize(title.c_str()).x;
			const float gapX = std::round(10.0f * uiScale);
			const float padRight = ImGui::GetStyle().FramePadding.x;
			const float startX = std::round(
				tbRect.Min.x + ImGui::GetStyle().FramePadding.x + ImGui::GetFrameHeight() +
				ImGui::GetStyle().ItemInnerSpacing.x + titleTextW + gapX);
			const float availW = (tbRect.Max.x - padRight) - startX;
			if (availW >= effFontPx * 3.0f)
			{
				const std::string fitted = FitSingleLineText(chatFont, effFontPx, typingIndicator, availW);
				if (!fitted.empty())
				{
					const ImVec2 ts = chatFont
						? chatFont->CalcTextSizeA(effFontPx, FLT_MAX, 0.0f, fitted.c_str())
						: ImGui::CalcTextSize(fitted.c_str());
					const float ty = tbRect.Min.y + (tbRect.GetHeight() - ts.y) * 0.5f;
					const ImU32 typingCol = FadeColor(IM_COL32(204, 212, 228, 225), faded ? kFadedAlpha : 1.0f);
					curWin->DrawList->PushClipRect(tbRect.Min, tbRect.Max, true);
					curWin->DrawList->AddText(chatFont, effFontPx, ImVec2(startX, ty), typingCol, fitted.c_str());
					curWin->DrawList->PopClipRect();
				}
			}
		}
	}

	if (f.isSpectate && nowCollapsed)
	{
		if (open)
		{
			const ImVec2 pillPos = ImGui::GetWindowPos();
			const ImVec2 pillSz = ImGui::GetWindowSize();
			ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
			if (ImGui::InvisibleButton("##spectate_chat_expand", pillSz))
				s.spectateToggleReq = +1;
			const bool hoveredPill = ImGui::IsItemHovered();
			ImDrawList* const dl = ImGui::GetWindowDrawList();
			if (hoveredPill)
			{
				dl->AddRectFilled(
					pillPos,
					ImVec2(pillPos.x + pillSz.x, pillPos.y + pillSz.y),
					IM_COL32(255, 255, 255, 18),
					std::round(6.0f * spectateSc));
			}
			const float cy = pillPos.y + pillSz.y * 0.5f;
			const float chevX = pillPos.x + spPadX;
			const float chevHalfH = spChevSize * 0.52f;
			dl->AddTriangleFilled(
				ImVec2(chevX, cy - chevHalfH),
				ImVec2(chevX, cy + chevHalfH),
				ImVec2(chevX + spChevSize * 0.85f, cy),
				hoveredPill ? IM_COL32(242, 244, 248, 255) : IM_COL32(204, 210, 224, 255));
			const ImVec2 ts = chatFont
				? chatFont->CalcTextSizeA(pillFontPx, FLT_MAX, 0.0f, title.c_str())
				: ImGui::CalcTextSize(title.c_str());
			const float tx = chevX + spChevSize + spChevGap;
			const float ty = cy - ts.y * 0.5f;
			dl->AddText(chatFont, pillFontPx, ImVec2(tx, ty), IM_COL32(242, 244, 248, 255), title.c_str());
		}
	}
	else if (open)
	{
		s.readUpTo = s.newestLine;

		if (f.isSpectate)
		{
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(42.0f / 255.0f, 46.0f / 255.0f, 56.0f / 255.0f, 0.92f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(64.0f / 255.0f, 70.0f / 255.0f, 84.0f / 255.0f, 0.98f));
			ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(78.0f / 255.0f, 84.0f / 255.0f, 100.0f / 255.0f, 1.0f));
			ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
			ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);

			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted("Spectator Chat");
			const char* hideLabel = "Hide";
			const float hideW = std::ceil(ImGui::CalcTextSize(hideLabel).x) + 2.0f * ImGui::GetStyle().FramePadding.x;
			const float availRight = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
			ImGui::SameLine();
			if (availRight - hideW > ImGui::GetCursorPosX())
				ImGui::SetCursorPosX(availRight - hideW);
			if (ImGui::Button("Hide##spectate_chat_hide", ImVec2(hideW, ImGui::GetFrameHeight())))
			{
				s.spectateToggleReq = -1;
				s.focusInput = false;
				s.refocusFrames = 0;
				s.edit = Edit::None;
			}

			if (f.spectatorsList.empty() && f.requestSpectatorsListFn &&
			    (!s.spectateViewersRequested || s.spectateViewersReqGroup != f.groupNumber))
			{
				f.requestSpectatorsListFn(false);
				s.spectateViewersRequested = true;
				s.spectateViewersReqGroup = f.groupNumber;
			}
			const std::string rawViewers = FormatSpectatorViewersLine(
				f.spectatorsList, f.members, f.spectateViewerCount, f.spectatorsListMore, 4u);
			if (!rawViewers.empty())
			{
				const float availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
				const std::string fitted = FitSingleLineText(chatFont, effFontPx, rawViewers, availW);
				if (!fitted.empty())
				{
					constexpr std::string_view kPrefix = "Viewers: ";
					if (fitted.size() > kPrefix.size() && std::string_view(fitted).substr(0u, kPrefix.size()) == kPrefix)
					{
						ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kSpectateViewersPrefixColor));
						ImGui::TextUnformatted(fitted.data(), fitted.data() + kPrefix.size());
						ImGui::PopStyleColor();
						ImGui::SameLine(0.0f, 0.0f);
						ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kSpectateViewersNamesColor));
						ImGui::TextUnformatted(fitted.data() + kPrefix.size(), fitted.data() + fitted.size());
						ImGui::PopStyleColor();
					}
					else
					{
						ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kSpectateViewersNamesColor));
						ImGui::TextUnformatted(fitted.data(), fitted.data() + fitted.size());
						ImGui::PopStyleColor();
					}
				}
			}
			ImGui::Separator();
			ImGui::PopStyleVar(1);
			ImGui::PopStyleColor(4);
		}
		else if (ImGui::BeginMenuBar())
		{
			if (ImGui::BeginMenu("Options"))
			{
				DrawTextSizeItems();
				ImGui::Separator();
				if (ImGui::MenuItem("Reset position", nullptr, false, s.customPos))
				{
					s.customPos = false;
					s.customSize = false;
					Geometry def = DefaultGeometry(f, fontPx);
					def.collapsed = s.collapseState.userCollapsed;
					s.applied = def;
					s.needsPlace = true;
					s.interacting = false;
					programmaticPlace = true;
					SaveGeometry(s.applied, false, io.DisplaySize);
				}
				ImGui::EndMenu();
			}
			DrawMenuBarPlayers(f);
			ImGui::EndMenuBar();
		}

		const bool hasNotice = (now < s.noticeUntil);
		const float inputH = ImGui::GetFrameHeightWithSpacing() +
		                     (hasNotice ? ImGui::GetTextLineHeightWithSpacing() : 0.0f);
		if (ImGui::BeginChild("##lines", ImVec2(0.0f, -inputH), false, ImGuiWindowFlags_NoNav))
		{
			s.runs.clear();
			ImDrawList* const draw = ImGui::GetWindowDrawList();
			draw->ChannelsSplit(2);
			draw->ChannelsSetCurrent(1);
			for (size_t i = 0; i < f.lines.size(); ++i)
				DrawLine(f, f.lines[i], i);
			SelectText(f);
			draw->ChannelsSetCurrent(0);
			if (const auto sel = GetSelection(f))
				DrawSelection(*sel);
			draw->ChannelsMerge();
			DrawLinesMenu(f);
			if (s.scrollToBottom)
			{
				ImGui::SetScrollHereY(1.0f);
				s.scrollToBottom = false;
			}
			s.atBottom = (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f);
		}
		ImGui::EndChild();

		if (hasNotice)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, f.isSpectate ? kSpectateSystemColor : kSystemColor);
			ImGui::TextUnformatted(s.notice.data(), s.notice.data() + s.notice.size());
			ImGui::PopStyleColor();
		}

		ImGui::SetNextItemWidth(-FLT_MIN);
		const bool inputReadOnly = f.isSpectate && f.spectateChatOver;
		if (inputReadOnly)
		{
			s.focusInput = false;
			s.refocusFrames = 0;
			s.edit = Edit::None;
		}
		else if (s.focusInput)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			{
				s.focusInput = false;
				s.refocusFrames = 0;
				s.edit = Edit::None;
			}
			else
			{
				ImGui::SetKeyboardFocusHere();
				s.focusInput = false;
			}
		}
		s.deleteWord = !inputReadOnly && ControlKeyDown() && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_W, true);
		if (f.isSpectate)
			ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
		if (inputReadOnly)
			ImGui::BeginDisabled(true);
		const bool enter = ImGui::InputTextWithHint(
			"##input", inputReadOnly ? "Stream ended" : "Message", s.input.data(), s.input.size(),
			ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit |
			ImGuiInputTextFlags_CallbackAlways | (inputReadOnly ? ImGuiInputTextFlags_ReadOnly : 0),
			BoxCallback);
		if (inputReadOnly)
			ImGui::EndDisabled();
		if (f.isSpectate)
			ImGui::PopStyleVar(1);
		s.deleteWord = false;
		bool active = !inputReadOnly && ImGui::IsItemActive();
		if (active && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		{
			// ImGui 1.89.5 InputTextEx routes Esc via Shortcut() which takes 2 frames after
			// activation to warm up RoutingCurr; clear focus directly so Esc always exits typing.
			ImGui::ClearActiveID();
			ImGui::SetWindowFocus(nullptr);
			active = false;
			s.refocusFrames = 0;
			s.edit = Edit::None;
		}
		if (active)
			s.refocusFrames = 0;
		else if (s.refocusFrames > 0)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			{
				s.refocusFrames = 0;
				s.edit = Edit::None;
			}
			else if (--s.refocusFrames == 0)
			{
				s.edit = Edit::None;
			}
		}
		typing = active || (s.refocusFrames > 0);
		if (DrawBoxMenu() && s.menuWasTyping)
			typing = true;

		if (enter)
		{
			const auto cleaned = ChatText::Clean(s.input.data());
			if (!cleaned)
			{
				s.input.fill(0);
				ImGui::SetWindowFocus(nullptr);
				s.refocusFrames = 0;
				s.edit = Edit::None;
				typing = false;
			}
			else
			{
				const bool sentOk = (f.sendFn && f.sendFn(*cleaned));
				if (sentOk)
					s.input.fill(0);
				else
					SetNotice("Message could not be sent.");
				if (sentOk && s.collapseState.deferredAutoClose)
				{
					// Screen transition occurred while typing; finish sending cleanly and release focus
					// so deferred auto-close collapses chat without trapping gameplay input.
					ImGui::ClearActiveID();
					ImGui::SetWindowFocus(nullptr);
					s.focusInput = false;
					s.refocusFrames = 0;
					s.edit = Edit::None;
					typing = false;
				}
				else
				{
					s.focusInput = true;
					s.refocusFrames = kRefocusFrames;
					s.edit = Edit::End;
					typing = true;
				}
			}
		}
		DrawMemberMenu(f);
	}

	Geometry nowGeom = s.applied;
	const ImVec2 winPosNow = ImGui::GetWindowPos();
	const ImVec2 winSizeNow = ImGui::GetWindowSize();
	if (!nowCollapsed)
	{
		nowGeom.pos = winPosNow;
		nowGeom.size = winSizeNow;
	}
	g_lastRect.visible = true;
	g_lastRect.collapsed = nowCollapsed;
	g_lastRect.x0 = winPosNow.x;
	g_lastRect.y0 = winPosNow.y;
	g_lastRect.x1 = winPosNow.x + winSizeNow.x;
	g_lastRect.y1 = winPosNow.y + ((nowCollapsed && !f.isSpectate) ? ImGui::GetFrameHeight() : winSizeNow.y);
	s.collapseState.lastEffectiveCollapsed = nowCollapsed;
	nowGeom.collapsed = s.collapseState.userCollapsed;
	s.drawnCollapsed = nowCollapsed;
	g_linesShown.store(!nowCollapsed, std::memory_order_release);
	g_shown.store(true, std::memory_order_release);

	s.hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows |
		ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
		ImGuiHoveredFlags_AllowWhenBlockedByPopup);
	if (nowCollapsed || userToggled || programmaticPlace)
	{
		// Programmatic repositioning, collapse toggles, or collapsed-pill clicks must never
		// falsely latch an explicit custom drag position across scene transitions.
		s.interacting = false;
	}
	else if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && (s.hovered || s.interacting))
	{
		s.interacting = true;
	}
	else if (s.interacting)
	{
		s.interacting = false;
		const Geometry displayedRef = ClampGeometryForState(s.applied, s.customPos, f, fontPx);
		const bool movedPos = std::abs(nowGeom.pos.x - displayedRef.pos.x) > 1.0f ||
		                      std::abs(nowGeom.pos.y - displayedRef.pos.y) > 1.0f;
		const bool resized = std::abs(nowGeom.size.x - displayedRef.size.x) > 1.0f ||
		                     std::abs(nowGeom.size.y - displayedRef.size.y) > 1.0f;
		if (movedPos || resized)
		{
			if (movedPos)
			{
				s.customPos = true;
				s.applied.pos = nowGeom.pos;
			}
			if (resized)
			{
				s.customSize = true;
				s.applied.size = nowGeom.size;
			}
			Geometry toSave = s.applied;
			toSave.collapsed = s.collapseState.userCollapsed;
			SaveGeometry(toSave, s.customPos, io.DisplaySize);
		}
	}

	ImGui::End();
	if (!f.isSpectate && nowCollapsed && !typingIndicator.empty())
	{
		const float edgePad = std::round(8.0f * f.scale);
		const float gapX = std::round(8.0f * f.scale);
		const float padX = std::round(8.0f * f.scale);
		const float maxTextW = chatFont
			? chatFont->CalcTextSizeA(pillFontPx, FLT_MAX, 0.0f, typingIndicatorMax.c_str()).x
			: ImGui::CalcTextSize(typingIndicatorMax.c_str()).x;
		const float desiredW = std::ceil(maxTextW) + 2.0f * padX;
		const float pillH = std::max(pillFontPx + 2.0f * pillFramePadY, g_lastRect.y1 - g_lastRect.y0);
		const float safeLeft = f.safeX + edgePad;
		const float safeRight = f.safeX + f.safeW - edgePad;
		const bool placeRight = !f.onStageSelect && (safeRight - (g_lastRect.x1 + gapX) >= effFontPx * 5.0f);
		float bx0 = 0.0f;
		float bx1 = 0.0f;
		if (placeRight)
		{
			bx0 = std::round(g_lastRect.x1 + gapX);
			bx1 = std::min(safeRight, bx0 + desiredW);
		}
		else
		{
			bx1 = std::round(g_lastRect.x0 - gapX);
			bx0 = std::max(safeLeft, bx1 - desiredW);
		}
		const float innerW = (bx1 - bx0) - 2.0f * padX;
		if (innerW >= effFontPx * 3.0f)
		{
			const std::string fitted = FitSingleLineText(chatFont, pillFontPx, typingIndicator, innerW);
			if (!fitted.empty())
			{
				const ImVec2 ts = chatFont
					? chatFont->CalcTextSizeA(pillFontPx, FLT_MAX, 0.0f, fitted.c_str())
					: ImGui::CalcTextSize(fitted.c_str());
				const float by0 = g_lastRect.y0;
				const float by1 = by0 + pillH;
				const float rounding = std::round(4.0f * f.scale);
				ImDrawList* const fg = ImGui::GetForegroundDrawList();
				fg->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(18, 20, 26, 208), rounding);
				fg->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(255, 255, 255, 42), rounding, 0, 1.0f);
				fg->AddText(
					chatFont,
					pillFontPx,
					ImVec2(bx0 + padX, by0 + (pillH - ts.y) * 0.5f),
					IM_COL32(214, 220, 234, 235),
					fitted.c_str());
			}
		}
	}
	ImGui::PopStyleVar(6);
	if (pushedSpectatePillMinSize)
		ImGui::PopStyleVar();
	ImGui::PopStyleColor(9);
	if (faded)
		ImGui::PopStyleVar();
	ImGui::PopFont();
	if (fontScaleRestore.font)
	{
		fontScaleRestore.font->Scale = fontScaleRestore.saved;
		fontScaleRestore.font = nullptr;
	}

	if (!typing)
		s.refocusFrames = 0;
	const bool guard = s.wasTyping && !typing &&
		(ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_KeypadEnter) ||
		 ImGui::IsKeyDown(ImGuiKey_Escape));
	const bool wasTyping = s.wasTyping;
	s.wasTyping = typing || guard;
	g_typing.store(s.wasTyping, std::memory_order_release);
	const bool anyPopupOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
	if (s.collapseState.peek)
	{
		const bool clickInsideChat =
			s.hovered && (ImGui::IsMouseDown(ImGuiMouseButton_Left) ||
			              ImGui::IsMouseReleased(ImGuiMouseButton_Left) ||
			              ImGui::IsMouseDown(ImGuiMouseButton_Right) ||
			              ImGui::IsMouseReleased(ImGuiMouseButton_Right));
		const bool clickedOutside =
			!s.hovered && !anyPopupOpen &&
			(ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
			 ImGui::IsMouseClicked(ImGuiMouseButton_Right));
		const bool escWhileNotTyping =
			!s.wasTyping && !anyPopupOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		const bool finishedTypingOutsideOrKey =
			wasTyping && !s.wasTyping && (!clickInsideChat && !anyPopupOpen);
		if (finishedTypingOutsideOrKey || clickedOutside || escWhileNotTyping)
		{
			s.collapseState.peek = false;
			if (clickedOutside && s.wasTyping)
			{
				s.focusInput = false;
				StopTyping(f);
			}
		}
	}
	if (f.typingSignalFn)
	{
		const bool localActivelyTyping = !f.isSpectate && !nowCollapsed && s.wasTyping &&
			HasNonWhitespaceInput(s.input.data());
		f.typingSignalFn(localActivelyTyping);
	}
	if (f.blockKeyboardFn)
		f.blockKeyboardFn(s.wasTyping);
}

} // namespace ForGloryOnline::OnlineChatUi
