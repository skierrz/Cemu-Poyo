#pragma once

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/spectate_stream.h"

#include <cstdint>
#include <string>

namespace ForGloryOnline::CoreBackend::Detail
{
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

	// Exact algebraic inverse of smash4_online::derive_match_seed_v1(sessionSeed, matchIndex)
	// so live MatchSetupPacket preserves an exact gameplay match_seed while passing S4MS validation.
	uint64_t InvertMatchSeedV1(uint64_t targetMatchSeed, uint32_t matchIndex) noexcept;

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
