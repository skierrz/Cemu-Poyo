#pragma once

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"

#include <cstdint>
#include <string>

namespace Smash4Online
{
	// True when Cemu-Poyo was launched directly in deterministic `--replay` / FORGLORY_REPLAY_FILE mode.
	bool IsCliReplayModeEnabled() noexcept;

	// Returns the recorded .sm4rep sim_version / format_version when replay playback is active, or 0 otherwise.
	uint32_t GetActiveReplaySimVersion() noexcept;
	uint32_t GetActiveReplayFormatVersion() noexcept;
	void ResetActiveReplaySimVersion() noexcept;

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

	// Drives cold-boot bypass straight to BaseSnapshot -> BattleScene when `--replay` is set,
	// updates `<comm>.status.json` / `FORGLORY_PLAYBACK_STATUS_FILE`, and handles clean exit.
	void TickCliReplayLifecycle(uint64_t bootFrame, const std::string& curScene);

	// Loads and launches the CLI `--replay` file once BaseSnapshot is ready.
	bool StartReplayPlaybackFromLaunchSettings(std::string* errOut = nullptr);
} // namespace Smash4Online
