#pragma once

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Smash4Online
{
	// True when Cemu-Poyo was launched in deterministic `--replay`, `--replay-comm`, or `--render` mode.
	bool IsCliReplayModeEnabled() noexcept;

	// Returns the recorded .sm4rep sim_version / format_version when replay playback is active, or 0 otherwise.
	uint32_t GetActiveReplaySimVersion() noexcept;
	uint32_t GetActiveReplayFormatVersion() noexcept;
	void ResetActiveReplaySimVersion() noexcept;

	// Overlay bridge snapshot read lock-safely by Smash4ReplayOverlay (never touches g_mtx).
	struct ReplayOverlayMark
	{
		int32_t startFrame = 0;
		int32_t endFrame = 0;
		std::string kind;   // "highlight" | "clip" | "manual"
		std::string label;
		std::string path;
	};

	struct ReplayOverlayToast
	{
		std::string id;
		std::string path;
		int32_t startFrame = 0;
		int32_t endFrame = 0;
		std::string label;
		std::string text;
		float progress = 0.0f;
		std::string state;  // "queued" | "rendering" | "done" | "error"
		bool toast = false;
		bool folder = false;
	};

	struct ReplayOverlaySnapshot
	{
		std::vector<ReplayOverlayMark> marks;
		std::vector<ReplayOverlayToast> toasts;
		std::string localToastText;
		bool localToastActive = false;
	};

	ReplayOverlaySnapshot GetReplayOverlaySnapshot();
	void NotifyReplayClipSaved(const std::string& replayPath, int32_t startFrame, int32_t endFrame);
	void NotifyReplayClipRenderRequested(const std::string& replayPath,
	                                     int32_t startFrame,
	                                     int32_t endFrame,
	                                     bool music,
	                                     bool isManualClip,
	                                     const std::string& label);
	void NotifyReplayShowRender(const std::string& jobId);

	// Builds full `.sm4rep` v3 session metadata JSON + setup JSON (requires g_mtx held).
	BrawlOnlineCore::ReplaySessionMeta BuildReplaySessionMetaLocked(const std::string& matchId,
	                                                                uint32_t gameNumber,
	                                                                uint8_t gcSlotMask,
	                                                                bool listed);

	// Builds full `S4EF` end-of-game JSON payload (winnerSlot, endMethod 1..6, stocksRemaining[0..7],
	// damagePercent[0..7], disconnectSlot, desyncFrame, aborted, desynced, peerDisconnected).
	// Requires g_mtx held.
	std::string BuildReplayEndGameJsonLocked(uint32_t lastFrame,
	                                         bool aborted,
	                                         bool peerDisconnected,
	                                         int32_t desyncFrame = -1);

	// Drives cold-boot bypass straight to BaseSnapshot -> BattleScene when `--replay`, `--replay-comm`,
	// or `--render` is set, polls comm/overlay JSON, manages headless ClipRecorder segments,
	// updates `<comm>.status.json` / `FORGLORY_PLAYBACK_STATUS_FILE`, and handles clean exit.
	void TickCliReplayLifecycle(uint64_t bootFrame, const std::string& curScene);

	// Loads and launches the CLI `--replay` file once BaseSnapshot is ready.
	bool StartReplayPlaybackFromLaunchSettings(std::string* errOut = nullptr);
} // namespace Smash4Online
