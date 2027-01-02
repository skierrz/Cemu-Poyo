#pragma once

// Bounded, privacy-safe JSON desync sidecar writer for Cemu-Poyo 4Glory online play.
//
// Writes `<onlineDir>/desync-reports/desync-<match>-f<frame>.json` at most once per match
// (with optional atomic in-place enrichment of the same file when the peer's
// CrossplayDigestV2 sub-digest arrives), enforcing a hard <64 KiB cap and auto-pruning
// older reports to keep at most the 10 newest files.
//
// Privacy & mod-agnostic guarantees:
// - Never writes emails, IPs, tokens, playKeys, UIDs, display names, connect codes,
//   nametags, or local filesystem paths.
// - Works identically on Vanilla, 4xM 1.8.2, 4xM Dev, and custom mods.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "smash4_online/platform_util.h"

namespace ForGloryOnline::DesyncReport
{
	inline constexpr int kSchemaVersion = 1;
	inline constexpr size_t kMaxReportBytes = 60u * 1024u; // Strictly < 64 KiB (65536 B)
	inline constexpr size_t kMaxRetainedFiles = 10u;
	inline constexpr size_t kMaxRecentInputFrames = 60u;

	// Exact bitmask parity with Rollback::ComputeCrossplayDigestMismatchMask
	// in cemu-poyo/src/Cafe/Online/ForGlory/WiiuNetAdapter.h.
	inline constexpr uint32_t kDigestMismatchBitRng = (1u << 0u);
	inline constexpr uint32_t kDigestMismatchBitGlobal = (1u << 1u);
	inline constexpr uint32_t kDigestMismatchBitFighter0 = (1u << 2u);
	inline constexpr uint32_t kDigestMismatchBitFighter1 = (1u << 3u);

	struct DigestSidecarView
	{
		bool available = false;
		int32_t frame = -1;
		int32_t peerSlot = -1; // >= 0 for remote digest when known
		bool hasStateHash = false;
		uint64_t stateHash = 0u;
		bool hasGameplayCrc = false;
		uint32_t gameplayCrc = 0u;
		bool hasSubDigests = false;
		bool hasExtendedSlots = false;
		uint32_t rngCrc = 0u;
		uint32_t globalCrc = 0u;
		std::array<uint32_t, 8> fighterCrcs{};
		uint8_t slotCount = 0u;
		uint8_t activeFighterMask = 0u;
	};

	struct FighterSubFieldDiffView
	{
		int32_t slot = 0;
		uint8_t mask = 0u;
	};

	struct PlayerSidecarView
	{
		int32_t slot = 0;
		bool isLocal = false;
		bool isCpu = false;
		uint8_t fighterId = 0xFFu;
		uint8_t costumeId = 0u;
		uint8_t teamId = 0u;
		uint8_t handicapIdx = 0u;
		bool hasPadInfo = false;
		int8_t padSlot = -1;
		uint8_t padType = 0u;
		bool hasKeyConfig = false;
		uint32_t keyConfigCrc32 = 0u;
		bool hasStocks = false;
		int32_t stocks = 0;
		bool hasPercent = false;
		double percent = 0.0;
	};

	struct RulesSummarySidecarView
	{
		uint8_t style = 1u;
		uint8_t damageRatio = 10u;
		uint8_t itemFrequency = 0u;
		uint8_t handicapMode = 0u;
		bool teamAttack = true;
		bool pauseEnabled = false;
		bool customSpecialsEnabled = false;
	};

	struct RollbackStatsView
	{
		uint64_t rollbacks = 0u;
		uint64_t maxDepth = 0u;
		uint64_t avgDepthX100 = 0u;
		uint64_t stalls = 0u;
		int32_t delayFrames = 0;
		int32_t rttMs = 0;
		int32_t jitterMs = 0;
		std::string route;
		bool switchedToDirect = false;
		uint64_t framesPlayed = 0u;
	};

	struct RecentInputFrameView
	{
		int32_t frame = -1;
		bool hasInputCrc = false;
		uint32_t inputCrc = 0u;
		uint16_t localButtons = 0u;
		uint16_t remoteButtons = 0u;
		uint8_t slotCount = 0u;
		std::array<uint16_t, 8> slotButtons{};
	};

	struct PreFrame0PhasePrngView
	{
		bool recorded = false;
		uint32_t stageTicks = 0u;
		uint32_t matchFrame = 0u;
		uint32_t s0a = 0u;
		uint32_t s0b = 0u;
		uint32_t s2a = 0u;
		uint32_t s2b = 0u;
	};

	struct PreFrame0ForensicsView
	{
		bool available = false;
		uint32_t consoleLanguage = 0u;
		bool consoleLanguagePinned = false;
		uint64_t baseSnapshotBootFrame = 0u;
		bool visitedOffline3dBeforeBaseSnapshot = false;
		bool hasBattleInfoToD = false;
		std::array<uint8_t, 8> battleInfoToDBytes{};
		bool hasStageMgrReplayFlag = false;
		uint8_t stageMgrReplayFlag = 0u;
		bool hasBattleMode = false;
		uint32_t battleMode = 0u;
		PreFrame0PhasePrngView onSimStart{};
		PreFrame0PhasePrngView stageOnLoadComplete{};
		PreFrame0PhasePrngView acStageOnLoadComplete{};
		PreFrame0PhasePrngView battleLoaderState5{};
		PreFrame0PhasePrngView battleLoaderState7{};
		PreFrame0PhasePrngView stageInitVt74{};
		PreFrame0PhasePrngView stageTick1Pre{};
		PreFrame0PhasePrngView state6A{};
		PreFrame0PhasePrngView stageTick3Pre{};
		PreFrame0PhasePrngView unpausedArm{};
	};

	struct DesyncReportPayload
	{
		std::string cemuBuild;
		std::string timestampUtc;
		std::string matchId;
		std::string mode;
		std::string modHash;
		std::string activeModName;

		int32_t desyncFrame = 0;
		int32_t confirmedFrame = -1;
		uint16_t stageId = 0u;
		uint8_t stageForm = 0u;
		uint64_t seed = 0u;
		bool hasSetupKey = false;
		uint64_t setupKey = 0u;
		bool hasGcSlotMask = false;
		uint8_t gcSlotMask = 0u;
		bool hasRulesSummary = false;
		RulesSummarySidecarView rulesSummary{};

		bool hasDigestMismatchMask = false;
		uint32_t digestMismatchMask = 0u;
		DigestSidecarView localDigest{};
		DigestSidecarView remoteDigest{};
		std::vector<FighterSubFieldDiffView> fighterSubFieldDiffs;

		std::vector<PlayerSidecarView> players;
		RollbackStatsView rollbackStats{};
		PreFrame0ForensicsView preFrame0Forensics{};
		std::vector<RecentInputFrameView> recentInputs;
	};

	inline std::vector<std::string> DecodeDigestMismatchFlags(uint32_t mask)
	{
		std::vector<std::string> flags;
		if ((mask & kDigestMismatchBitRng) != 0u)
			flags.emplace_back("rng");
		if ((mask & kDigestMismatchBitGlobal) != 0u)
			flags.emplace_back("global");
		if ((mask & kDigestMismatchBitFighter0) != 0u)
			flags.emplace_back("fighter0");
		if ((mask & kDigestMismatchBitFighter1) != 0u)
			flags.emplace_back("fighter1");
		for (uint32_t slot = 2u; slot < 8u; ++slot)
		{
			if ((mask & (1u << (slot + 2u))) != 0u)
				flags.emplace_back("fighter" + std::to_string(slot));
		}
		return flags;
	}

	inline std::vector<std::string> DecodeFighterSubFieldMismatchFlags(uint8_t subMask)
	{
		static constexpr const char* kNames[8] = {
			"damage", "ctrl", "posture", "status", "kinetic", "ground", "motion", "cancel"
		};
		std::vector<std::string> flags;
		for (uint8_t k = 0u; k < 8u; ++k)
		{
			if ((subMask & static_cast<uint8_t>(1u << k)) != 0u)
				flags.emplace_back(kNames[k]);
		}
		return flags;
	}

	inline std::string SanitizeMatchIdForFilename(std::string_view raw)
	{
		std::string out;
		out.reserve(std::min<size_t>(raw.size(), 48u));
		for (char c : raw)
		{
			const unsigned char uc = static_cast<unsigned char>(c);
			const bool ok = (uc >= 'a' && uc <= 'z') ||
			                (uc >= 'A' && uc <= 'Z') ||
			                (uc >= '0' && uc <= '9') ||
			                c == '-' || c == '_';
			if (ok)
			{
				out.push_back(c);
				if (out.size() >= 48u)
					break;
			}
		}
		if (out.empty())
			return "unknown";
		return out;
	}

	inline std::string SanitizeScalarString(std::string_view raw, size_t maxLen)
	{
		std::string out;
		out.reserve(std::min(raw.size(), maxLen));
		for (char c : raw)
		{
			const unsigned char uc = static_cast<unsigned char>(c);
			if (uc < 0x20u || uc >= 0x7Fu)
				continue;
			// Reject local path separators in metadata fields to prevent path leaks.
			if (c == '\\' || c == '/')
				continue;
			out.push_back(c);
			if (out.size() >= maxLen)
				break;
		}
		return out;
	}

	inline std::string BuildReportFilename(std::string_view matchId, int32_t desyncFrame)
	{
		const std::string safeMatch = SanitizeMatchIdForFilename(matchId);
		const int32_t clampedFrame = std::clamp<int32_t>(desyncFrame, 0, 10000000);
		return "desync-" + safeMatch + "-f" + std::to_string(clampedFrame) + ".json";
	}

	inline std::string FormatUtcIso8601Now()
	{
		const auto now = std::chrono::system_clock::now();
		const std::time_t tt = std::chrono::system_clock::to_time_t(now);
		std::tm tmUtc{};
		(void)smash4_online::platform::gm_time_safe(tt, tmUtc);
		char buf[32]{};
		std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
			tmUtc.tm_year + 1900,
			tmUtc.tm_mon + 1,
			tmUtc.tm_mday,
			tmUtc.tm_hour,
			tmUtc.tm_min,
			tmUtc.tm_sec);
		return std::string(buf);
	}

	namespace Detail
	{
		inline void AppendJsonString(std::string& out, std::string_view s)
		{
			out.push_back('"');
			for (char c : s)
			{
				const unsigned char uc = static_cast<unsigned char>(c);
				switch (c)
				{
				case '"':  out.append("\\\""); break;
				case '\\': out.append("\\\\"); break;
				case '\b': out.append("\\b"); break;
				case '\f': out.append("\\f"); break;
				case '\n': out.append("\\n"); break;
				case '\r': out.append("\\r"); break;
				case '\t': out.append("\\t"); break;
				default:
					if (uc < 0x20u)
					{
						char esc[8]{};
						std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(uc));
						out.append(esc);
					}
					else
					{
						out.push_back(c);
					}
					break;
				}
			}
			out.push_back('"');
		}

		inline void FormatLocaleIndependentTenths(double value, char* out, size_t outSize) noexcept
		{
			if (!out || outSize == 0u)
				return;
			if (!std::isfinite(value))
			{
				std::snprintf(out, outSize, "0.0");
				return;
			}
			const double clamped = std::clamp(value, -9999.9, 9999.9);
			const long long tenths = std::llround(clamped * 10.0);
			const bool neg = (tenths < 0);
			const unsigned long long absTenths = neg
				? static_cast<unsigned long long>(-(tenths + 1)) + 1ull
				: static_cast<unsigned long long>(tenths);
			const unsigned long long whole = absTenths / 10ull;
			const unsigned long long frac = absTenths % 10ull;
			if (neg)
				std::snprintf(out, outSize, "-%llu.%llu", whole, frac);
			else
				std::snprintf(out, outSize, "%llu.%llu", whole, frac);
		}

		inline std::string HexU16(uint16_t v)
		{
			char buf[16]{};
			std::snprintf(buf, sizeof(buf), "0x%04x", static_cast<unsigned>(v));
			return std::string(buf);
		}

		inline std::string HexU32(uint32_t v)
		{
			char buf[16]{};
			std::snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(v));
			return std::string(buf);
		}

		inline std::string HexU64(uint64_t v)
		{
			char buf[24]{};
			std::snprintf(buf, sizeof(buf), "0x%016llx", static_cast<unsigned long long>(v));
			return std::string(buf);
		}

		inline void AppendDigestObject(std::string& out, const DigestSidecarView& d, bool isRemote)
		{
			out.push_back('{');
			out.append("\"available\":");
			out.append(d.available ? "true" : "false");
			out.append(",\"frame\":");
			out.append(d.frame >= 0 ? std::to_string(d.frame) : "null");
			if (isRemote)
			{
				out.append(",\"peerSlot\":");
				out.append(d.peerSlot >= 0 ? std::to_string(d.peerSlot) : "null");
			}
			out.append(",\"stateHash\":");
			if (d.hasStateHash)
				AppendJsonString(out, HexU64(d.stateHash));
			else
				out.append("null");
			out.append(",\"gameplayCrc\":");
			if (d.hasGameplayCrc)
				AppendJsonString(out, HexU32(d.gameplayCrc));
			else
				out.append("null");
			out.append(",\"rngCrc\":");
			if (d.hasSubDigests)
				AppendJsonString(out, HexU32(d.rngCrc));
			else
				out.append("null");
			out.append(",\"globalCrc\":");
			if (d.hasSubDigests)
				AppendJsonString(out, HexU32(d.globalCrc));
			else
				out.append("null");
			out.append(",\"fighter0Crc\":");
			if (d.hasSubDigests)
				AppendJsonString(out, HexU32(d.fighterCrcs[0]));
			else
				out.append("null");
			out.append(",\"fighter1Crc\":");
			if (d.hasSubDigests)
				AppendJsonString(out, HexU32(d.fighterCrcs[1]));
			else
				out.append("null");
			if (d.hasSubDigests && (!isRemote || d.hasExtendedSlots))
			{
				out.append(",\"fighter2Crc\":");
				AppendJsonString(out, HexU32(d.fighterCrcs[2]));
				out.append(",\"fighter3Crc\":");
				AppendJsonString(out, HexU32(d.fighterCrcs[3]));
				if (d.slotCount > 4u)
				{
					for (size_t s = 4u; s < 8u; ++s)
					{
						out.append(",\"fighter");
						out.append(std::to_string(s));
						out.append("Crc\":");
						AppendJsonString(out, HexU32(d.fighterCrcs[s]));
					}
				}
				if (!isRemote)
				{
					out.append(",\"slotCount\":");
					out.append(std::to_string(static_cast<unsigned>(d.slotCount)));
					out.append(",\"activeFighterMask\":");
					out.append(std::to_string(static_cast<unsigned>(d.activeFighterMask)));
				}
			}
			out.push_back('}');
		}

		inline std::string HexBytes8(const std::array<uint8_t, 8>& b)
		{
			char buf[24]{};
			std::snprintf(buf, sizeof(buf), "%02x%02x%02x%02x%02x%02x%02x%02x",
				static_cast<unsigned>(b[0]), static_cast<unsigned>(b[1]),
				static_cast<unsigned>(b[2]), static_cast<unsigned>(b[3]),
				static_cast<unsigned>(b[4]), static_cast<unsigned>(b[5]),
				static_cast<unsigned>(b[6]), static_cast<unsigned>(b[7]));
			return std::string(buf);
		}

		inline void AppendPreFrame0Phase(std::string& out, const char* key, const PreFrame0PhasePrngView& ph, bool& firstPhase)
		{
			if (!ph.recorded)
				return;
			if (!firstPhase)
				out.push_back(',');
			firstPhase = false;
			AppendJsonString(out, key);
			out.append(":{\"stageTicks\":");
			out.append(std::to_string(ph.stageTicks));
			out.append(",\"mf\":");
			out.append(std::to_string(ph.matchFrame));
			out.append(",\"s0\":");
			char sbuf[24]{};
			std::snprintf(sbuf, sizeof(sbuf), "%08x:%08x", ph.s0a, ph.s0b);
			AppendJsonString(out, sbuf);
			out.append(",\"s2\":");
			std::snprintf(sbuf, sizeof(sbuf), "%08x:%08x", ph.s2a, ph.s2b);
			AppendJsonString(out, sbuf);
			out.push_back('}');
		}

		inline void AppendPreFrame0Forensics(std::string& out, const PreFrame0ForensicsView& pf)
		{
			out.append(",\"preFrame0Forensics\":{");
			out.append("\"consoleLanguage\":");
			out.append(std::to_string(pf.consoleLanguage));
			out.append(",\"consoleLanguagePinned\":");
			out.append(pf.consoleLanguagePinned ? "true" : "false");
			out.append(",\"baseSnapshotBootFrame\":");
			out.append(std::to_string(pf.baseSnapshotBootFrame));
			out.append(",\"visitedOffline3dBeforeBaseSnapshot\":");
			out.append(pf.visitedOffline3dBeforeBaseSnapshot ? "true" : "false");
			out.append(",\"battleInfo18dc\":");
			if (pf.hasBattleInfoToD)
				AppendJsonString(out, HexBytes8(pf.battleInfoToDBytes));
			else
				out.append("null");
			out.append(",\"stageMgr100\":");
			if (pf.hasStageMgrReplayFlag)
				out.append(std::to_string(static_cast<unsigned>(pf.stageMgrReplayFlag)));
			else
				out.append("null");
			out.append(",\"battleMode\":");
			if (pf.hasBattleMode)
				AppendJsonString(out, HexU32(pf.battleMode));
			else
				out.append("null");
			out.append(",\"phases\":{");
			bool firstPhase = true;
			AppendPreFrame0Phase(out, "onSimStart", pf.onSimStart, firstPhase);
			AppendPreFrame0Phase(out, "stageOnLoadComplete", pf.stageOnLoadComplete, firstPhase);
			AppendPreFrame0Phase(out, "acStageOnLoadComplete", pf.acStageOnLoadComplete, firstPhase);
			AppendPreFrame0Phase(out, "battleLoaderState5", pf.battleLoaderState5, firstPhase);
			AppendPreFrame0Phase(out, "battleLoaderState7", pf.battleLoaderState7, firstPhase);
			AppendPreFrame0Phase(out, "stageInitVt74", pf.stageInitVt74, firstPhase);
			AppendPreFrame0Phase(out, "stageTick1Pre", pf.stageTick1Pre, firstPhase);
			AppendPreFrame0Phase(out, "state6A", pf.state6A, firstPhase);
			AppendPreFrame0Phase(out, "stageTick3Pre", pf.stageTick3Pre, firstPhase);
			AppendPreFrame0Phase(out, "unpausedArm", pf.unpausedArm, firstPhase);
			out.append("}}");
		}

		inline std::string SerializeWithInputLimit(const DesyncReportPayload& payload,
		                                           size_t maxRecentInputs,
		                                           size_t maxScalarLen)
		{
			const std::string cemuBuild = SanitizeScalarString(payload.cemuBuild, maxScalarLen);
			const std::string timestampUtc = payload.timestampUtc.empty()
				? FormatUtcIso8601Now()
				: SanitizeScalarString(payload.timestampUtc, 32u);
			const std::string matchId = SanitizeScalarString(payload.matchId, 96u);
			const std::string mode = SanitizeScalarString(payload.mode, 32u);
			const std::string modHash = SanitizeScalarString(payload.modHash, 64u);
			const std::string activeModName = SanitizeScalarString(payload.activeModName, maxScalarLen);
			const std::string route = SanitizeScalarString(payload.rollbackStats.route, 32u);

			std::string out;
			out.reserve(4096u);
			out.push_back('{');
			out.append("\"schemaVersion\":");
			out.append(std::to_string(kSchemaVersion));
			out.append(",\"engine\":\"cemu-poyo\"");
			out.append(",\"cemuBuild\":");
			AppendJsonString(out, cemuBuild.empty() ? std::string_view("unknown") : std::string_view(cemuBuild));
			out.append(",\"timestampUtc\":");
			AppendJsonString(out, timestampUtc);
			out.append(",\"matchId\":");
			AppendJsonString(out, matchId.empty() ? std::string_view("unknown") : std::string_view(matchId));
			out.append(",\"mode\":");
			AppendJsonString(out, mode.empty() ? std::string_view("unknown") : std::string_view(mode));
			out.append(",\"modHash\":");
			AppendJsonString(out, modHash.empty() ? std::string_view("vanilla") : std::string_view(modHash));
			out.append(",\"activeModName\":");
			if (!activeModName.empty())
				AppendJsonString(out, activeModName);
			else
				out.append("null");

			out.append(",\"desyncFrame\":");
			out.append(std::to_string(std::clamp<int32_t>(payload.desyncFrame, 0, 10000000)));
			out.append(",\"confirmedFrame\":");
			out.append(std::to_string(std::clamp<int32_t>(payload.confirmedFrame, -1, 10000000)));
			out.append(",\"stageId\":");
			out.append(std::to_string(static_cast<unsigned>(payload.stageId)));
			out.append(",\"stageForm\":");
			out.append(std::to_string(static_cast<unsigned>(std::min<uint8_t>(payload.stageForm, 1u))));
			out.append(",\"seed\":");
			AppendJsonString(out, HexU64(payload.seed));
			if (payload.hasSetupKey)
			{
				out.append(",\"setupKey\":");
				AppendJsonString(out, HexU64(payload.setupKey));
			}
			if (payload.hasGcSlotMask)
			{
				out.append(",\"gcSlotMask\":");
				out.append(std::to_string(static_cast<unsigned>(payload.gcSlotMask)));
			}
			if (payload.hasRulesSummary)
			{
				const auto& r = payload.rulesSummary;
				out.append(",\"rules\":{\"style\":");
				out.append(std::to_string(static_cast<unsigned>(r.style)));
				out.append(",\"damageRatio\":");
				out.append(std::to_string(static_cast<unsigned>(r.damageRatio)));
				out.append(",\"itemFrequency\":");
				out.append(std::to_string(static_cast<unsigned>(r.itemFrequency)));
				out.append(",\"handicapMode\":");
				out.append(std::to_string(static_cast<unsigned>(r.handicapMode)));
				out.append(",\"teamAttack\":");
				out.append(r.teamAttack ? "true" : "false");
				out.append(",\"pauseEnabled\":");
				out.append(r.pauseEnabled ? "true" : "false");
				out.append(",\"customSpecialsEnabled\":");
				out.append(r.customSpecialsEnabled ? "true" : "false");
				out.push_back('}');
			}

			out.append(",\"digestMismatchMask\":");
			if (payload.hasDigestMismatchMask)
			{
				const uint32_t clampedMask = payload.digestMismatchMask & 0xFFFFu;
				out.append(std::to_string(clampedMask));
				out.append(",\"digestMismatchFlags\":[");
				const auto flags = DecodeDigestMismatchFlags(clampedMask);
				for (size_t i = 0u; i < flags.size(); ++i)
				{
					if (i > 0u)
						out.push_back(',');
					AppendJsonString(out, flags[i]);
				}
				out.push_back(']');
			}
			else
			{
				out.append("null,\"digestMismatchFlags\":[]");
			}

			out.append(",\"localDigest\":");
			AppendDigestObject(out, payload.localDigest, /*isRemote=*/false);
			out.append(",\"remoteDigest\":");
			AppendDigestObject(out, payload.remoteDigest, /*isRemote=*/true);

			if (!payload.fighterSubFieldDiffs.empty())
			{
				out.append(",\"fighterSubFieldDiffs\":[");
				const size_t diffCount = std::min<size_t>(payload.fighterSubFieldDiffs.size(), 8u);
				for (size_t i = 0u; i < diffCount; ++i)
				{
					if (i > 0u)
						out.push_back(',');
					const auto& fd = payload.fighterSubFieldDiffs[i];
					out.push_back('{');
					out.append("\"slot\":");
					out.append(std::to_string(std::clamp<int32_t>(fd.slot, 0, 7)));
					out.append(",\"mask\":");
					out.append(std::to_string(static_cast<unsigned>(fd.mask)));
					out.append(",\"fields\":[");
					const auto fnames = DecodeFighterSubFieldMismatchFlags(fd.mask);
					for (size_t j = 0u; j < fnames.size(); ++j)
					{
						if (j > 0u)
							out.push_back(',');
						AppendJsonString(out, fnames[j]);
					}
					out.append("]}");
				}
				out.push_back(']');
			}

			out.append(",\"players\":[");
			const size_t playerCount = std::min<size_t>(payload.players.size(), 8u);
			for (size_t i = 0u; i < playerCount; ++i)
			{
				if (i > 0u)
					out.push_back(',');
				const auto& p = payload.players[i];
				out.push_back('{');
				out.append("\"slot\":");
				out.append(std::to_string(std::clamp<int32_t>(p.slot, 0, 7)));
				out.append(",\"isLocal\":");
				out.append(p.isLocal ? "true" : "false");
				out.append(",\"isCpu\":");
				out.append(p.isCpu ? "true" : "false");
				out.append(",\"fighterId\":");
				out.append(std::to_string(static_cast<unsigned>(p.fighterId)));
				out.append(",\"costumeId\":");
				out.append(std::to_string(static_cast<unsigned>(p.costumeId)));
				out.append(",\"teamId\":");
				out.append(std::to_string(static_cast<unsigned>(p.teamId)));
				out.append(",\"handicapIdx\":");
				out.append(std::to_string(static_cast<unsigned>(p.handicapIdx)));
				if (p.hasPadInfo)
				{
					out.append(",\"padSlot\":");
					out.append(std::to_string(static_cast<int>(p.padSlot)));
					out.append(",\"padType\":");
					out.append(std::to_string(static_cast<unsigned>(p.padType)));
					out.append(",\"hasKeyConfig\":");
					out.append(p.hasKeyConfig ? "true" : "false");
					if (p.hasKeyConfig)
					{
						out.append(",\"keyConfigCrc32\":");
						AppendJsonString(out, HexU32(p.keyConfigCrc32));
					}
				}
				out.append(",\"stocks\":");
				if (p.hasStocks && p.stocks >= 0 && p.stocks <= 99)
					out.append(std::to_string(p.stocks));
				else
					out.append("null");
				out.append(",\"percent\":");
				if (p.hasPercent && std::isfinite(p.percent) && p.percent >= 0.0 && p.percent <= 999.9)
				{
					char pbuf[24]{};
					FormatLocaleIndependentTenths(p.percent, pbuf, sizeof(pbuf));
					out.append(pbuf);
				}
				else
				{
					out.append("null");
				}
				out.push_back('}');
			}
			out.push_back(']');

			const auto& rs = payload.rollbackStats;
			out.append(",\"rollbackStats\":{");
			out.append("\"rollbacks\":");
			out.append(std::to_string(std::min<uint64_t>(rs.rollbacks, 10000000u)));
			out.append(",\"maxDepth\":");
			out.append(std::to_string(std::min<uint64_t>(rs.maxDepth, 60u)));
			out.append(",\"avgDepthX100\":");
			out.append(std::to_string(std::min<uint64_t>(rs.avgDepthX100, 6000u)));
			out.append(",\"stalls\":");
			out.append(std::to_string(std::min<uint64_t>(rs.stalls, 1000000u)));
			out.append(",\"delayFrames\":");
			out.append(std::to_string(std::clamp<int32_t>(rs.delayFrames, 0, 30)));
			out.append(",\"rttMs\":");
			out.append(std::to_string(std::clamp<int32_t>(rs.rttMs, 0, 60000)));
			out.append(",\"jitterMs\":");
			out.append(std::to_string(std::clamp<int32_t>(rs.jitterMs, 0, 60000)));
			out.append(",\"route\":");
			AppendJsonString(out, route.empty() ? std::string_view("unknown") : std::string_view(route));
			out.append(",\"switchedToDirect\":");
			out.append(rs.switchedToDirect ? "true" : "false");
			out.append(",\"framesPlayed\":");
			out.append(std::to_string(std::min<uint64_t>(rs.framesPlayed, 10000000u)));
			out.push_back('}');

			if (payload.preFrame0Forensics.available)
				AppendPreFrame0Forensics(out, payload.preFrame0Forensics);

			out.append(",\"recentInputs\":[");
			const size_t totalInputs = payload.recentInputs.size();
			const size_t keepCount = std::min(totalInputs, std::min(maxRecentInputs, kMaxRecentInputFrames));
			const size_t startIdx = totalInputs - keepCount;
			for (size_t i = startIdx; i < totalInputs; ++i)
			{
				if (i > startIdx)
					out.push_back(',');
				const auto& rf = payload.recentInputs[i];
				out.push_back('{');
				out.append("\"f\":");
				out.append(std::to_string(std::clamp<int32_t>(rf.frame, 0, 10000000)));
				out.append(",\"local\":");
				AppendJsonString(out, HexU16(rf.localButtons));
				out.append(",\"remote\":");
				AppendJsonString(out, HexU16(rf.remoteButtons));
				const uint8_t sc = std::min<uint8_t>(rf.slotCount, 8u);
				if (sc > 0u)
				{
					out.append(",\"slots\":[");
					for (uint8_t s = 0u; s < sc; ++s)
					{
						if (s > 0u)
							out.push_back(',');
						AppendJsonString(out, HexU16(rf.slotButtons[s]));
					}
					out.push_back(']');
				}
				if (rf.hasInputCrc)
				{
					out.append(",\"crc\":");
					AppendJsonString(out, HexU32(rf.inputCrc));
				}
				out.push_back('}');
			}
			out.append("]}\n");
			return out;
		}

		inline bool IsDesyncReportFilename(std::string_view name) noexcept
		{
			if (name.size() < 13u) // "desync-a.json"
				return false;
			auto lowerAscii = [](char c) noexcept -> char {
				return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
			};
			constexpr std::string_view kPrefix = "desync-";
			constexpr std::string_view kSuffix = ".json";
			for (size_t i = 0u; i < kPrefix.size(); ++i)
			{
				if (lowerAscii(name[i]) != kPrefix[i])
					return false;
			}
			const size_t suffixOff = name.size() - kSuffix.size();
			for (size_t i = 0u; i < kSuffix.size(); ++i)
			{
				if (lowerAscii(name[suffixOff + i]) != kSuffix[i])
					return false;
			}
			return true;
		}
	} // namespace Detail

	inline std::string SerializeDesyncReportJson(const DesyncReportPayload& payload,
	                                             size_t maxBytes = kMaxReportBytes)
	{
		const size_t cap = std::min<size_t>(std::max<size_t>(maxBytes, 1024u), 65535u);
		const std::array<size_t, 6> inputCaps{ kMaxRecentInputFrames, 30u, 15u, 5u, 1u, 0u };
		for (size_t inCap : inputCaps)
		{
			std::string json = Detail::SerializeWithInputLimit(payload, inCap, 64u);
			if (json.size() <= cap)
				return json;
		}
		std::string minimal = Detail::SerializeWithInputLimit(payload, 0u, 24u);
		if (minimal.size() <= cap)
			return minimal;
		return {};
	}

	inline size_t PruneDesyncReportDirectory(const std::filesystem::path& reportsDir,
	                                         size_t maxKeep = kMaxRetainedFiles) noexcept
	{
		std::error_code ec;
		if (!std::filesystem::exists(reportsDir, ec) || !std::filesystem::is_directory(reportsDir, ec))
			return 0u;

		struct EntryInfo
		{
			std::filesystem::path path;
			std::string name;
			std::filesystem::file_time_type mtime{};
		};
		std::vector<EntryInfo> entries;
		for (auto it = std::filesystem::directory_iterator(reportsDir, ec);
		     !ec && it != std::filesystem::directory_iterator();
		     it.increment(ec))
		{
			std::error_code stEc;
			const auto status = it->symlink_status(stEc);
			if (stEc || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
				continue;
			const std::string name = it->path().filename().string();
			if (!Detail::IsDesyncReportFilename(name))
				continue;
			const auto mtime = it->last_write_time(stEc);
			if (stEc)
				continue;
			entries.push_back(EntryInfo{ it->path(), name, mtime });
		}

		if (entries.size() <= maxKeep)
			return 0u;

		std::sort(entries.begin(), entries.end(), [](const EntryInfo& a, const EntryInfo& b) {
			if (a.mtime != b.mtime)
				return a.mtime > b.mtime;
			return a.name > b.name;
		});

		size_t removed = 0u;
		for (size_t i = maxKeep; i < entries.size(); ++i)
		{
			std::error_code rmEc;
			if (std::filesystem::remove(entries[i].path, rmEc) && !rmEc)
				++removed;
		}
		return removed;
	}

	inline bool WriteDesyncReportSidecar(const std::filesystem::path& onlineDir,
	                                     const DesyncReportPayload& payload,
	                                     std::filesystem::path* writtenPathOut = nullptr,
	                                     size_t maxBytes = kMaxReportBytes,
	                                     size_t maxKeep = kMaxRetainedFiles) noexcept
	{
		if (onlineDir.empty())
			return false;
		const std::string json = SerializeDesyncReportJson(payload, maxBytes);
		if (json.empty() || json.size() >= 65536u)
			return false;

		std::error_code ec;
		const std::filesystem::path reportsDir = onlineDir / "desync-reports";
		std::filesystem::create_directories(reportsDir, ec);
		if (ec)
			return false;

		const std::string fileName = BuildReportFilename(payload.matchId, payload.desyncFrame);
		const std::filesystem::path finalPath = reportsDir / fileName;
		const std::filesystem::path tmpPath = reportsDir / ("." + fileName + ".tmp");

		{
			std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open())
				return false;
			ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
			ofs.flush();
			if (!ofs.good())
			{
				ofs.close();
				std::error_code rmEc;
				std::filesystem::remove(tmpPath, rmEc);
				return false;
			}
		}

		std::filesystem::rename(tmpPath, finalPath, ec);
		if (ec)
		{
			std::error_code rmOldEc;
			std::filesystem::remove(finalPath, rmOldEc);
			ec.clear();
			std::filesystem::rename(tmpPath, finalPath, ec);
			if (ec)
			{
				std::error_code rmTmpEc;
				std::filesystem::remove(tmpPath, rmTmpEc);
				return false;
			}
		}

		(void)PruneDesyncReportDirectory(reportsDir, maxKeep);
		if (writtenPathOut)
			*writtenPathOut = finalPath;
		return true;
	}
} // namespace ForGloryOnline::DesyncReport
