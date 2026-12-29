// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Extracted live Spectate HTTP JSON ingest, LEDBAT zero-impact upload guard,
// and Witness digest/takeover controller for ForGloryOnline::CoreBackend.
//
// Wire protocol matches server/crates/accounts/src/live.rs & mm/src/live.rs:
//   - POST /v1/live/offer          (LiveOfferProxyReq -> SpectateRoleReply)
//   - POST /v1/live/{id}/chunk     ({"slot", "dataB64"} -> IngestOutcome + optional takeover)
//   - POST /v1/live/{id}/pause     ({"slot", "reason"} -> TakeoverAssignment)
//   - POST /v1/live/{id}/resume    ({"slot", "reason"} -> SpectateRoleReply)
//   - POST /v1/live/{id}/stop      ({"slot", "reason"})

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "smash4_online/spectate_stream.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ForGloryOnline::CoreBackend
{
	struct SpectateOfferPlayerMeta
	{
		uint8_t slot = 0u;
		std::string uid;
		std::string displayName;
		std::string connectCode;
		uint16_t fighterId = 0u;
		uint8_t costumeId = 0u;
		uint8_t teamId = 0xFFu;
	};

	struct SpectateMatchMeta
	{
		std::string matchId;
		uint32_t gameNumber = 1u;
		uint8_t localSlot = 0u;
		bool listed = false; // Fail-closed default: caller must supply ComputeSpectatePrivacyFlags()
		bool roomWatchEnabled = false; // In-room member spectating opt-in (decoupled from public listed)
		std::string mode;    // "ranked", "unranked", "direct", "room", "doubles"
		std::string region;
		std::string modKey;
		std::string modLabel;
		std::string manifestSha256Hex;
		std::string roomCode;
		uint8_t bestOf = 0u;
		std::array<uint8_t, 2> score{ 0u, 0u };
		std::vector<SpectateOfferPlayerMeta> players;
		std::string metaJson;
		const smash4_online::MatchSetupPacket* setupOpt = nullptr;
	};

	struct SpectatePrivacyFlags
	{
		bool listed = false;
		bool roomWatchEnabled = false;
	};

	// Fail-closed room privacy classifier for live spectate offers.
	// Any non-public room (Private, Invite-only, Friends-only, or unconfirmed room snapshot)
	// is treated as private so its secret roomCode can NEVER be publicly listed on /v1/live.
	inline constexpr bool IsPrivateRoomForSpectate(
		bool inRoom,
		const BrawlOnlineCore::RoomSnapshot& rsnap) noexcept
	{
		if (!inRoom)
			return false;
		return !rsnap.inRoom || !rsnap.isPublic || rsnap.inviteOnly ||
		       rsnap.visibility != BrawlOnlineCore::RoomVisibility::Public;
	}

	// Computes fail-closed public listing vs in-room RoomWatch flags.
	// Private rooms force listed=false while preserving roomWatchEnabled=streamGamesEnabled
	// so room members can still watch without leaking the room onto public /v1/live.
	inline constexpr SpectatePrivacyFlags ComputeSpectatePrivacyFlags(
		bool streamGamesEnabled,
		bool inRoom,
		bool roomIsPrivate) noexcept
	{
		return SpectatePrivacyFlags{
			/*listed=*/streamGamesEnabled && !(inRoom && roomIsPrivate),
			/*roomWatchEnabled=*/inRoom && streamGamesEnabled,
		};
	}

	using SpectateHttpSinkFn = std::function<void(
		const std::string& method,
		const std::string& url,
		const std::string& bodyJson,
		const std::vector<std::pair<std::string, std::string>>& headers,
		std::function<void(smash4_online::HttpPostResponse)> cb)>;

	// Begins live spectate offer + upload lifecycle for an online match.
	void SpectateBeginMatch(const SpectateMatchMeta& meta);

	// Lock-free 60 Hz simulation-thread hot-path push into SpectateUploader SPSC ring (zero HTTP/base64).
	bool SpectatePushConfirmedFrame(int32_t frame,
	                                uint8_t portsMask,
	                                const std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers>& pads,
	                                uint8_t numPlayers,
	                                uint32_t gameplayCrc32) noexcept;

	// Cleanly invokes the registered MainWindow clean-close callback (used by --spectate closeOnEnd / Exit).
	bool RequestCleanClose();

	// Pure protocol helpers exposed for headless unit verification.
	std::string EncodeBase64Standard(const uint8_t* data, size_t len);
	bool DeriveCanonicalLiveOfferIds(std::string_view rawMatchId,
	                                 uint32_t fallbackNumericMatchId,
	                                 uint64_t fallbackSessionSeed,
	                                 std::string_view roomCode,
	                                 std::string& outCanonicalMatchId,
	                                 std::string& outStreamId,
	                                 uint32_t& outNumericMatchId);
	void SetSpectateHttpSinkForTest(SpectateHttpSinkFn sink);
	void SpectateObserveTransportMetricsForTest(uint64_t nowUs,
	                                            float peerRttMs,
	                                            uint64_t simFrame,
	                                            uint64_t rollbacksTriggered,
	                                            uint64_t rollbackFramesTotal,
	                                            uint64_t maxRollbackDepth,
	                                            uint64_t stallMs,
	                                            smash4_online::SpectateLinkTelemetry* outTelemetry = nullptr);
} // namespace ForGloryOnline::CoreBackend

namespace ForGloryOnline::CoreBackend::Detail
{
	void StartSpectateUploaderLocked(const std::string& matchId,
	                                 uint32_t game,
	                                 bool listed,
	                                 const smash4_online::MatchSetupPacket* setupOpt,
	                                 const std::string& metaJson);
	void StartSpectateMatchLocked(const SpectateMatchMeta& meta);
	void SpectateRecordLegacy4pFrameLocked(uint32_t frame,
	                                       const std::array<wiiunet::smash4::Smash4Pad, 4>& pads,
	                                       uint32_t checksum);
	void StopSpectateUploaderLocked(uint32_t finalFrame,
	                                bool completed,
	                                bool sendStop = false,
	                                bool forShutdown = false);
	void ResetSpectateStateLocked();
	bool IsSpectateUploaderActiveLocked() noexcept;
	uint32_t GetSpectateChunksEmittedLocked() noexcept;
	uint32_t GetLastSpectateStopTimeoutMsForTest() noexcept;
	void ResetLastSpectateStopTimeoutMsForTest() noexcept;
} // namespace ForGloryOnline::CoreBackend::Detail
