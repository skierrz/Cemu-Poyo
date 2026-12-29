#pragma once

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/spectate_stream.h"

#include <cstdint>
#include <string>

namespace ForGloryOnline::CoreBackend::Detail
{
	// Spectate uploader bridge symbols owned by CoreBackendFeatures / CoreBackendSpectate.
	extern smash4_online::SpectateUploader g_spectateUploader;
	extern uint8_t g_spectateNumPlayers;
	extern uint32_t g_spectateLastChunksEmitted;

	void StartSpectateUploaderLocked(const std::string& matchId,
	                                 uint32_t game,
	                                 bool listed,
	                                 const smash4_online::MatchSetupPacket* setupOpt,
	                                 const std::string& metaJson);
	void StopSpectateUploaderLocked(uint32_t finalFrame, bool completed);

	// Shared `.sm4rep` v3 metadata helpers (pure, unit-testable).
	struct ResolvedReplayModIdentity
	{
		std::string modKey;
		std::string modLabel;
	};

	ResolvedReplayModIdentity ResolveReplayModIdentity(const std::array<uint8_t, 32>& manifestSha256,
	                                                   std::string_view activeRulesetModKey,
	                                                   const char* envModKey = nullptr,
	                                                   const char* envModLabel = nullptr);

	uint64_t HashRulesetId64(std::string_view rulesetCode) noexcept;

	void ResolveReplayModes(std::string_view modeStr,
	                        bool isTeams,
	                        bool isRoom,
	                        bool isRanked,
	                        smash4_online::ReplayNetplayMode& outNetplayMode,
	                        uint8_t& outMatchSetupMode,
	                        uint32_t& inOutReplayFlags) noexcept;

	bool ParseReplayEndSummaryJson(const std::string& endgJson,
	                               uint32_t lastFrame,
	                               uint8_t numPlayers,
	                               smash4_online::ReplayEndSummary& outSummary,
	                               uint8_t activePortsMask = 0u) noexcept;
} // namespace ForGloryOnline::CoreBackend::Detail
