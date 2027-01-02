// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// BrawlOnline 1:1 interactive in-game Chat (T) window + Quick-Chat 4-way D-pad compass
// ported cleanly into Cemu-Poyo (ImGui 1.89.5 + ForGlory / Smash4Online).
//
// Features:
//   - Press T (or configured FORGLORY_CHAT_KEY / ChatKey) to open & focus input box
//   - Draggable, resizable, collapsible Chat (T) ImGui window with unread badge
//   - Idle 8s fade to 0.35 opacity during active matches
//   - Port-colored sender names, clickable opponent Display Names + Connect Code display
//   - Mouse text selection (drag/double-click/triple-click) + right-click Copy
//   - Input box Ctrl/Cmd+C / V / X / A / Ctrl+W word-rubout + unified wxTheClipboard bridge
//   - Options -> Increase / Decrease / Reset font size (70%..200% stepped, persisted)
//   - Blocks game keyboard input while typing (via typing callback / WindowSystem::chat_typing)
//   - Exact BrawlOnline Quick-Chat 4-way D-pad compass overlay

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

struct ImFont;

namespace ForGloryOnline::OnlineChatUi
{
	struct MemberInfo
	{
		std::string uid;
		std::string name;
		std::string code;
		bool isMe = false;
		bool hasKey = true;
		bool hidden = false;
		bool typing = false;
		int color = 0; // 0=P1 red, 1=P2 blue, 2=P3 yellow, 3=P4 green
		std::string staffBadge; // "", "owner", "dev", or "gm" (server-authoritative, opt-in)
	};

	struct LineInfo
	{
		uint64_t id = 0;
		uint8_t kind = 0; // 0=Peer Message, 1=Own Message, 2=System
		std::string uid;
		std::string name;
		std::string text;
		int color = 0;
		std::string staffBadge; // "", "owner", "dev", or "gm"
	};

	struct QuickChatFrame
	{
		bool open = false;
		int group = 0;
		std::array<std::string, 4> groupPhrases{};
		uint64_t sinceMs = 0;
		uint64_t lastPressMs = 0;
		uint64_t nowMs = 0;
		uint64_t openMs = 3000;
		uint8_t portSlot = 0;
		std::string errorNotice;
	};

	struct FrameInput
	{
		bool active = false;
		bool inMatch = false;
		bool matchEnding = false;
		bool onCss = false;
		bool onStageSelect = false;
		bool isRoom = false;
		bool isSpectate = false;
		uint32_t spectateViewerCount = 0u;
		bool spectateChatOver = false;
		std::vector<MemberInfo> spectatorsList;
		bool spectatorsListMore = false;
		uint64_t groupNumber = 0;
		uint64_t serial = 0;
		uint64_t lastMessageMs = 0;
		std::string code; // Opponent connect code in 1v1, or room code in Rooms
		std::vector<MemberInfo> members;
		std::vector<LineInfo> lines;
		QuickChatFrame quickChat{};

		// 16:9 gameplay safe rect in window pixels
		float safeX = 0.0f;
		float safeY = 0.0f;
		float safeW = 1280.0f;
		float safeH = 720.0f;
		// Optional right edge (px) of a top-left telemetry box (e.g. Ping pill) so collapsed
		// "> Chat (T)" sits cleanly beside it on ONE compact top-left line (exact BrawlOnline layout).
		float topLeftBoxRightPx = 0.0f;
		// Optional vertical clearance reserved above expanded Chat (T) so expanded chat never covers Ping.
		float topOffsetPx = 0.0f;
		float scale = 1.0f;
		ImFont* fallbackFont = nullptr;

		std::function<bool(const std::string&)> sendFn;
		std::function<void(bool)> typingSignalFn;
		std::function<void(const std::string&, bool)> setHiddenFn;
		std::function<bool(const std::string&)> isHiddenFn;
		std::function<bool(const std::string&)> reportFn;
		std::function<void(bool)> requestSpectatorsListFn;
		std::function<void(bool)> blockKeyboardFn;
	};

	// Configure persistence path (<onlineDir>/chat-ui.ini) and optional env chat key.
	void Configure(const std::filesystem::path& onlineDir);

	// Convert raw chat hotkey expression ("T", "`T`", "RETURN", "GRAVE") to short UI label.
	std::string KeyLabel(std::string_view expression);

	// Configure chat key expression (e.g. "T", "RETURN", "`T`"). Thread-safe.
	void SetChatKey(std::string_view expression);

	// Returns wxWidgets key code matching the configured chat key (default 'T'). Thread-safe.
	int GetChatKeyWxCode() noexcept;

	// Activate/open the chat input box (triggered by T hotkey or harness). Thread-safe.
	void Activate() noexcept;

	// Explicitly expand or collapse the chat window (e.g. harness). Thread-safe.
	void SetForceOpen(bool open) noexcept;

	// Live hot-reloadable preference: auto-collapse open chat on screen transitions
	// without interrupting active typing. Thread-safe.
	void SetAutoCloseOnScreenChange(bool enabled) noexcept;
	bool IsAutoCloseOnScreenChangeEnabled() noexcept;

	// True when `text` contains at least one non-whitespace character (drives typing indicator).
	bool HasNonWhitespaceInput(std::string_view text) noexcept;

	// Formats active non-hidden remote peers typing for the chat header / collapsed pill, e.g.:
	//   0 peers -> ""
	//   1 peer  -> "Alice is typing." / "Alice is typing.." / "Alice is typing..."
	//   2+ peers -> "2 players are typing." / "2 players are typing.." / "2 players are typing..."
	std::string FormatTypingIndicator(const std::vector<MemberInfo>& members, int dotPhase, size_t maxNameChars = 20u);

	// Authoritative collapse preference and transient override state machine.
	// `userCollapsed` is the single source of truth for minimized vs expanded and is
	// mutated ONLY by initial config load (chat-ui.ini) or an explicit user toggle
	// (collapse chevron click, title-bar double-click, or spectate pill / Hide button).
	// Transient overrides (`peek`, `hasForceOverride`, `stageSelectAutoCollapsed`,
	// `ignoredAutoCollapsed`) never mutate `userCollapsed` or chat-ui.ini.
	struct CollapseState
	{
		bool userCollapsed = true;
		bool hasForceOverride = false;
		bool forceCollapsed = false;
		bool stageSelectAutoCollapsed = false;
		bool screenChangeAutoCollapsed = false;
		bool deferredAutoClose = false;
		bool ignoredAutoCollapsed = false;
		bool peek = false;

		bool initialized = false;
		bool prevActive = false;
		bool prevOnCss = false;
		bool prevOnStageSelect = false;
		bool prevInMatch = false;
		bool prevIsSpectate = false;
		bool prevAllIgnored = false;
		uint64_t prevGroupNumber = 0;
		bool lastEffectiveCollapsed = true;
	};

	struct CollapseStepInput
	{
		bool active = false;
		bool onCss = false;
		bool onStageSelect = false;
		bool inMatch = false;
		bool isSpectate = false;
		bool allIgnored = false;
		bool wasTyping = false;
		bool autoCloseOnScreenChange = false;
		uint64_t groupNumber = 0;

		bool userToggled = false;
		bool userToggleTargetCollapsed = false;
		int forceOpenReq = 0; // 0=none, >0=force open, <0=force collapse
		bool activateReq = false;
	};

	struct CollapseStepResult
	{
		bool collapsed = true;
		bool userPreferenceChanged = false;
		bool forceApplied = false;
		bool clearTypingForSceneChange = false;
	};

	inline constexpr bool EffectiveCollapsed(const CollapseState& st) noexcept
	{
		if (st.peek)
			return false;
		if (st.hasForceOverride)
			return st.forceCollapsed;
		if (st.stageSelectAutoCollapsed || st.screenChangeAutoCollapsed || st.ignoredAutoCollapsed)
			return true;
		return st.userCollapsed;
	}

	inline constexpr void ApplyExplicitUserToggle(CollapseState& st, bool targetCollapsed) noexcept
	{
		st.userCollapsed = targetCollapsed;
		st.hasForceOverride = false;
		st.forceCollapsed = false;
		st.stageSelectAutoCollapsed = false;
		st.screenChangeAutoCollapsed = false;
		st.deferredAutoClose = false;
		st.ignoredAutoCollapsed = false;
		st.peek = false;
		st.lastEffectiveCollapsed = targetCollapsed;
	}

	CollapseStepResult StepCollapseState(CollapseState& st, const CollapseStepInput& in) noexcept;

	// Crisp BrawlOnline-parity chat & top-left Ping font pixel height calculator (exact BrawlOnline
	// OnlineChatUI.cpp formula: clamp(13 * (logicalH / 720)^0.30, 12, 18) * effDpi * pct / 100).
	// Produces 13.0px at 720p, ~14.7px at 1080p, ~16.0px at 1440p; above 1440p (e.g. 4K where Cemu
	// may report dpiScale = 1.0), scales effective DPI with max(dpi, safeH / 1080) for ~29.4px at 4K.
	inline float ComputeChatFontPx(float safeH, float dpiScale, int textSizePercent = 100) noexcept
	{
		constexpr float kFontBasePx = 13.0f;
		constexpr float kFontBaseHeight = 720.0f;
		constexpr float kFontGrowth = 0.30f;
		constexpr float kMinFontPx = 12.0f;
		constexpr float kMaxFontPx = 18.0f;
		const float dpi = (std::isfinite(dpiScale) && dpiScale > 0.0f) ? std::clamp(dpiScale, 0.5f, 4.0f) : 1.0f;
		const float h = (std::isfinite(safeH) && safeH > 1.0f) ? std::clamp(safeH, 1.0f, 16384.0f) : kFontBaseHeight;
		const float effDpi = (h > 1440.0f) ? std::clamp(std::max(dpi, h / 1080.0f), 0.5f, 4.0f) : dpi;
		const float logicalH = std::max(h / effDpi, 1.0f);
		const float basePx = effDpi * std::clamp(
			kFontBasePx * std::pow(logicalH / kFontBaseHeight, kFontGrowth),
			kMinFontPx, kMaxFontPx);
		const int pct = std::clamp(textSizePercent, 70, 200);
		return basePx * static_cast<float>(pct) / 100.0f;
	}

	// Shared Spectate HUD font pixel size so top-left Spectator Chat and top-right LIVE/BUFFERING
	// pill render at identical typographic scale across 720p/1080p/1440p/4K (13px@720p, 19px@1080p).
	inline float ComputeSpectateHudFontPx(float safeH) noexcept
	{
		const float h = (std::isfinite(safeH) && safeH > 1.0f) ? std::clamp(safeH, 1.0f, 16384.0f) : 720.0f;
		const float sc = std::clamp(h / 720.0f, 0.55f, 3.0f);
		return std::clamp(std::round(12.5f * sc), 12.0f, 30.0f);
	}

	// Compact single-line spectator viewer list for frameless Spectator Chat
	// (e.g. "Viewers: Kenji, MarthMain, SpectatorOne" or "Viewers: A, B, C, D +2").
	std::string FormatSpectatorViewersLine(
		const std::vector<MemberInfo>& spectators,
		const std::vector<MemberInfo>& members,
		uint32_t totalViewerCount,
		bool hasMore = false,
		size_t maxNames = 4u);

	// Minimal top-left in-match Ping pill height (matches collapsed "> Chat (T)" frame height so both
	// sit flush on one compact top-left row) & vertical clearance below it for expanded Chat (T).
	inline float ComputeTopLeftPingPillHeight(float safeH, float dpiScale) noexcept
	{
		const float sc = (std::isfinite(dpiScale) && dpiScale > 0.0f) ? std::clamp(dpiScale, 0.75f, 3.0f) : 1.0f;
		const float sz = ComputeChatFontPx(safeH, sc, 100);
		const float padY = std::floor(4.0f * sc + 0.5f);
		return sz + padY * 2.0f;
	}

	inline float ComputeTopLeftChatOffsetBelowPing(float safeH, float dpiScale) noexcept
	{
		const float sc = (std::isfinite(dpiScale) && dpiScale > 0.0f) ? std::clamp(dpiScale, 0.75f, 3.0f) : 1.0f;
		return std::floor(ComputeTopLeftPingPillHeight(safeH, sc) + 8.0f * sc + 0.5f);
	}

	// True when local in-game chat is disabled via FORGLORY_DISABLE_CHAT=1 / DisableChat config.
	bool IsDisabled() noexcept;
	void SetDisabledForTest(bool disabled) noexcept;

	// Register host clipboard callbacks (wxTheClipboard bridge) for all platforms.
	using GetClipboardTextFn = std::string (*)();
	using SetClipboardTextFn = void (*)(std::string_view);
	void SetClipboardHandlers(GetClipboardTextFn getFn, SetClipboardTextFn setFn) noexcept;

	// Install unified clipboard callbacks onto the current ImGuiIO context if not yet wired.
	void EnsureClipboardInstalled() noexcept;

	// Render interactive Chat (T) window and Quick-Chat compass for this ImGui frame.
	void Display(const FrameInput& frame);

	// True when the chat input box currently owns keyboard focus (block game keyboard input!).
	bool IsTyping() noexcept;

	// True when the chat window is currently drawn open (not collapsed).
	bool ShowsLines() noexcept;

	// Last rendered bounding box of the Chat (T) window/pill in ImGui screen pixels so the
	// top-left Ping indicator can sit cleanly alongside Chat (T) without overlap.
	void GetLastRenderedRect(bool& outVisible, bool& outCollapsed,
	                         float& outX0, float& outY0, float& outX1, float& outY1) noexcept;

	// True when the right-hand sub-header code label should be shown (omitted when empty
	// or already identical to a displayed opponent label, avoiding "LOC#2  LOC#2" duplicates).
	bool ShouldDisplayMenuBarCode(const FrameInput& frame) noexcept;

	// Last rendered window opacity (0.35f when idle-faded in-match, 1.0f active - matches BrawlOnline).
	float GetLastRenderedAlpha() noexcept;

	// True when chat has been rendered active on the last frame (or explicitly activated).
	bool IsShown() noexcept;

	// Reset state on title unload / shutdown.
	void Reset() noexcept;
} // namespace ForGloryOnline::OnlineChatUi
