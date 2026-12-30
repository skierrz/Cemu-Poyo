// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// In-Process RoomWatch HTTP discovery & persistent SSE subscriber for ForGloryOnline::CoreBackend.
//
// Wire protocol matches server/crates/accounts/src/rooms.rs & live.rs:
//   - GET /v1/rooms/{code}                                          (PlayKey auth -> RoomDetailSnapshot)
//   - GET /v1/live/{streamId}/watch?game=G&chunk=C&code=RC&room_watch=1 (PlayKey auth -> SSE S4SP stream)
//
// Zero gameplay-thread blocking and zero active-fighter rollback overhead:
//   - Availability polling runs strictly on CoreBackend's async HTTP worker only when a local
//     sit-out room member observes an active room match.
//   - SSE reading runs on a dedicated cancellable background thread obeying G8.16 WinHTTP
//     streaming discipline (WinHttpQueryDataAvailable + clamped reads + redirect-disabled + 45s timeout).

#include "smash4_online/host.h"
#include "smash4_online/spectate_stream.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ForGloryOnline::CoreBackend
{
	struct RoomWatchAvailability
	{
		std::string roomCode;
		bool checked = false;
		bool inFlight = false;
		bool inGame = false;
		bool roomWatchEnabled = false;
		std::string streamId;
		std::string manifestSha256;
		uint32_t httpStatus = 0u;
		std::string deniedReason;
		uint64_t checkedAtMs = 0u;
	};

	struct RoomWatchStreamCallbacks
	{
		std::function<void(const smash4_online::SpectateSseEvent&)> onEvent;
		std::function<void(uint32_t httpStatus, const std::string& errorMsg, bool fatal)> onError;
		std::function<void()> onClosed;
	};

	// Async rate-limited (2s) GET /v1/rooms/{code} poller for sitting-out room members.
	// Clears cached availability immediately when `!eligibleToPoll` or roomCode changes.
	void PollRoomWatchAvailability(const std::string& roomCode,
	                               bool eligibleToPoll,
	                               bool forceNow = false);
	RoomWatchAvailability GetRoomWatchAvailability();
	void ClearRoomWatchAvailability();

	// Opens persistent authenticated SSE connection to GET /v1/live/{streamId}/watch?...&room_watch=1.
	bool StartRoomWatchStream(const std::string& roomCode,
	                          const std::string& streamId,
	                          RoomWatchStreamCallbacks callbacks);
	void StopRoomWatchStream();
	bool IsRoomWatchStreamRunning() noexcept;

	// Clean teardown called from CoreBackend::Shutdown().
	void ShutdownRoomWatch();

	// Pure helpers & test sinks exposed for headless unit tests.
	std::string BuildRoomWatchStreamUrl(std::string_view baseUrl,
	                                    std::string_view streamId,
	                                    std::string_view roomCode,
	                                    uint32_t fromGame,
	                                    uint32_t fromChunk);
	std::string MapRoomWatchHttpErrorToUserMessage(uint32_t httpStatus,
	                                               std::string_view bodyJson);

	using RoomWatchHttpGetSinkFn = std::function<void(
		const std::string& url,
		const std::vector<std::pair<std::string, std::string>>& headers,
		std::function<void(smash4_online::HttpPostResponse)> cb)>;
	void SetRoomWatchHttpGetSinkForTest(RoomWatchHttpGetSinkFn sink);

	using RoomWatchSseSinkFn = std::function<void(
		const std::string& url,
		const std::vector<std::pair<std::string, std::string>>& headers,
		std::function<bool(std::string_view chunk)> onBytes,
		std::function<void(uint32_t status, const std::string& err)> onStatus,
		const std::atomic<bool>& stopRequested)>;
	void SetRoomWatchSseSinkForTest(RoomWatchSseSinkFn sink);
} // namespace ForGloryOnline::CoreBackend
