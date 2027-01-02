#include "Cafe/Online/ForGlory/CoreBackendReplay.h"
#include "smash4_online/platform_util.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "smash4_online/clip_hotkey_watcher.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/kpad_codec.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		smash4_online::ReplayRecorder g_replayRecorder;
		smash4_online::ClipHotkeyWatcher g_clipHotkeyWatcher;
		bool g_replayRecording = false;
		std::string g_lastReplayPath;
		uint32_t g_replayFramesRecorded = 0u;
		uint8_t g_replayActivePortsMask = 0u;
		uint8_t g_replayLocalDenseSlot = smash4_online::kReplayNoSlot;
		std::array<smash4_online::PadType, wiiunet::kMaxPlayers> g_replayDensePadTypes{};
		std::string g_replayMatchId;
		uint32_t g_replayGameNum = 1u;
		std::filesystem::path g_replayDirOverride;
		std::optional<bool> g_replayRecordingEnabledOverride;

		uint64_t InvertMatchSeedV1(uint64_t targetMatchSeed, uint32_t matchIndex) noexcept
		{
			constexpr uint64_t kGolden = 0x9E3779B97F4A7C15ull;
			constexpr uint64_t kInvMulB = 0x319642B2D24D8EC3ull;
			constexpr uint64_t kInvMulA = 0x96DE1B173F119089ull;
			uint64_t z = targetMatchSeed ^ (targetMatchSeed >> 31) ^ (targetMatchSeed >> 62);
			z *= kInvMulB;
			z = z ^ (z >> 27) ^ (z >> 54);
			z *= kInvMulA;
			z = z ^ (z >> 30) ^ (z >> 60);
			return (z - kGolden) ^ (static_cast<uint64_t>(matchIndex) * kGolden);
		}

		namespace
		{
			constexpr uint16_t kDefaultReplayS4sdStrideFrames = 300u; // 5s at 60 fps

			uint8_t BuildDenseSlotMap(uint8_t portsMask,
			                          uint8_t fallbackCount,
			                          std::array<uint8_t, wiiunet::kMaxPlayers>& denseToPhys,
			                          std::array<int8_t, wiiunet::kMaxPlayers>& physToDense) noexcept
			{
				denseToPhys.fill(0u);
				physToDense.fill(-1);
				uint8_t effectiveMask = portsMask;
				if (effectiveMask == 0u)
				{
					const uint8_t n = std::clamp<uint8_t>(fallbackCount, 1u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
					effectiveMask = (n >= 8u) ? 0xFFu : static_cast<uint8_t>((1u << n) - 1u);
				}
				uint8_t count = 0u;
				for (uint8_t phys = 0u; phys < static_cast<uint8_t>(wiiunet::kMaxPlayers); ++phys)
				{
					if ((effectiveMask & (1u << phys)) != 0u)
					{
						physToDense[phys] = static_cast<int8_t>(count);
						denseToPhys[count++] = phys;
					}
				}
				return count;
			}

			std::optional<bool> ReadLauncherSettingsEnableNetplayReplays(const std::filesystem::path& onlineDir)
			{
				if (onlineDir.empty())
					return std::nullopt;
				constexpr size_t kMaxSettingsFileBytes = 512u * 1024u;
				const std::filesystem::path parentDir = onlineDir.parent_path();
				if (parentDir.empty())
					return std::nullopt;
				const std::array<std::filesystem::path, 2> candidates = {
					parentDir / "Settings",
					parentDir / "settings.json",
				};
				for (const auto& settingsPath : candidates)
				{
					std::error_code ec;
					if (!std::filesystem::is_regular_file(settingsPath, ec))
						continue;
					const auto fileSize = std::filesystem::file_size(settingsPath, ec);
					if (ec || fileSize == 0u || fileSize > kMaxSettingsFileBytes)
						continue;
					std::ifstream sf(settingsPath, std::ios::in | std::ios::binary);
					if (!sf.is_open())
						continue;
					std::string text(static_cast<size_t>(fileSize), '\0');
					sf.read(text.data(), static_cast<std::streamsize>(text.size()));
					text.resize(static_cast<size_t>(sf.gcount()));
					picojson::value root;
					if (!Hygiene::ValidateJsonNestingDepth(text) ||
					    !picojson::parse(root, text).empty() || !root.is<picojson::object>())
					{
						continue;
					}
					const auto& obj = root.get<picojson::object>();
					if (auto itS = obj.find("settings"); itS != obj.end() && itS->second.is<picojson::object>())
					{
						const auto& sub = itS->second.get<picojson::object>();
						if (auto it = sub.find("enableNetplayReplays"); it != sub.end() && it->second.is<bool>())
							return it->second.get<bool>();
					}
					if (auto it = obj.find("enableNetplayReplays"); it != obj.end() && it->second.is<bool>())
						return it->second.get<bool>();
				}
				return std::nullopt;
			}

			bool ResolveReplayRecordingEnabledLocked() noexcept
			{
				if (Detail::g_trainingModpackLaunch ||
				    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				{
					return false;
				}
				if (g_replayRecordingEnabledOverride.has_value())
					return *g_replayRecordingEnabledOverride;
				if (const char* raw = Detail::LookupEnv4Glory("ENABLE_REPLAYS"); raw && raw[0])
				{
					const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(raw));
					if (!lower.empty())
					{
						if (lower == "0" || lower == "false" || lower == "no" || lower == "off")
							return false;
						return true;
					}
				}
				try
				{
					if (auto fromLauncher = ReadLauncherSettingsEnableNetplayReplays(Detail::g_onlineDir);
					    fromLauncher.has_value())
					{
						return *fromLauncher;
					}
				}
				catch (...)
				{
				}
				return true;
			}

			std::filesystem::path ResolveReplayRootDirLocked()
			{
				if (!g_replayDirOverride.empty())
					return g_replayDirOverride;
				if (const char* envDir = Detail::LookupEnv4Glory("REPLAY_DIR"); envDir && envDir[0])
				{
					const std::string trimmed = Detail::TrimAscii(envDir);
					if (!trimmed.empty())
						return std::filesystem::path(std::u8string_view(
							reinterpret_cast<const char8_t*>(trimmed.data()), trimmed.size()));
				}
				if (!Detail::g_onlineDir.empty())
					return Detail::g_onlineDir / "replays";
				return {};
			}

			int SafeJsonInt(double raw, int lo, int hi, int fallback) noexcept
			{
				if (!std::isfinite(raw))
					return fallback;
				if (raw < static_cast<double>(lo))
					return lo;
				if (raw > static_cast<double>(hi))
					return hi;
				return static_cast<int>(std::llround(raw));
			}

			void UnpackReplayPadToSmash4Pad(const std::array<uint8_t, 64>& raw,
			                                wiiunet::smash4::Smash4Pad& outPad) noexcept
			{
				outPad = {};
				if (raw[0] != static_cast<uint8_t>('S'))
					return;
				if (raw[1] == 2u || raw[1] == 3u)
				{
					const auto pt = (raw[1] == 3u) ? smash4_online::PadType::kNunchuk : smash4_online::PadType::kWiimote;
					smash4_online::Smash4Kpad kpad = smash4_online::unpack_smash4_kpad(raw.data() + 2);
					smash4_online::canonicalize_smash4_kpad(kpad, pt);
					outPad = smash4_online::smash4_kpad_to_replay_pad(kpad);
					return;
				}
				if (raw[1] == 1u)
				{
					uint16_t gcButtons = 0u;
					std::memcpy(&gcButtons, raw.data() + 2, sizeof(gcButtons));
					outPad.buttons = static_cast<uint16_t>(gcButtons & 0x0FFFu);
					outPad.sx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[4]) - 128, -127, 127));
					outPad.sy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[5]) - 128, -127, 127));
					outPad.cx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[6]) - 128, -127, 127));
					outPad.cy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[7]) - 128, -127, 127));
					outPad.tl = raw[8];
					outPad.tr = raw[9];
					return;
				}
				uint32_t vpButtons = 0u;
				float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
				std::memcpy(&vpButtons, raw.data() + 2, sizeof(vpButtons));
				std::memcpy(&lx, raw.data() + 6, sizeof(float));
				std::memcpy(&ly, raw.data() + 10, sizeof(float));
				std::memcpy(&rx, raw.data() + 14, sizeof(float));
				std::memcpy(&ry, raw.data() + 18, sizeof(float));
				std::memcpy(&tl, raw.data() + 22, sizeof(float));
				std::memcpy(&tr, raw.data() + 26, sizeof(float));
				auto finiteAxis = [](float v) noexcept -> float {
					return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
				};
				auto finiteTrig = [](float v) noexcept -> float {
					return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
				};
				outPad.buttons = Detail::MapVpadButtonsToSmash4Hpad(vpButtons);
				outPad.sx = static_cast<int8_t>(std::clamp<int>(
					static_cast<int>(std::lrint(finiteAxis(lx) * wiiunet::smash4::kStickMax)),
					-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
				outPad.sy = static_cast<int8_t>(std::clamp<int>(
					static_cast<int>(std::lrint(finiteAxis(ly) * wiiunet::smash4::kStickMax)),
					-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
				outPad.cx = static_cast<int8_t>(std::clamp<int>(
					static_cast<int>(std::lrint(finiteAxis(rx) * wiiunet::smash4::kSubstickMax)),
					-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
				outPad.cy = static_cast<int8_t>(std::clamp<int>(
					static_cast<int>(std::lrint(finiteAxis(ry) * wiiunet::smash4::kSubstickMax)),
					-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
				outPad.tl = static_cast<uint8_t>(std::clamp<int>(
					static_cast<int>(std::lrint(finiteTrig(tl) * wiiunet::smash4::kTriggerMax)),
					0, wiiunet::smash4::kTriggerMax));
				outPad.tr = static_cast<uint8_t>(std::clamp<int>(
					static_cast<int>(std::lrint(finiteTrig(tr) * wiiunet::smash4::kTriggerMax)),
					0, wiiunet::smash4::kTriggerMax));
			}

			uint32_t MapSmash4HpadToVpadButtons(uint16_t hpad) noexcept
			{
				return Rollback::MapGcButtonsToVpadDefault(hpad);
			}
		} // namespace

		ResolvedReplayModIdentity ResolveReplayModIdentity(const std::array<uint8_t, 32>& manifestSha256,
		                                                   std::string_view activeRulesetModKey,
		                                                   const char* envModKey,
		                                                   const char* envModLabel)
		{
			ResolvedReplayModIdentity id{};
			const char* rawKey = (envModKey && envModKey[0]) ? envModKey : Detail::LookupEnv4Glory("MOD_KEY");
			if (!rawKey || !rawKey[0])
				rawKey = Detail::LookupEnv4Glory("MOD_PROFILE");
			const char* rawLabel = (envModLabel && envModLabel[0]) ? envModLabel : Detail::LookupEnv4Glory("MOD_LABEL");
			if (!rawLabel || !rawLabel[0])
				rawLabel = Detail::LookupEnv4Glory("MOD_NAME");

			const bool nonZeroManifest = smash4_online::is_non_zero_manifest(manifestSha256);
			const bool isCanonVanilla = !nonZeroManifest || smash4_online::is_canonical_vanilla_manifest(manifestSha256);
			const bool isCanon4xm = nonZeroManifest &&
				smash4_online::plugins::mod_ruleset_v304::is_canonical_4xm_manifest(manifestSha256);

			if (isCanonVanilla)
			{
				id.modKey = "vanilla";
				id.modLabel = "Vanilla Smash 4";
				return id;
			}
			if (isCanon4xm)
			{
				id.modKey = "4xm";
				id.modLabel = "4xM 1.8.2";
				return id;
			}

			// Non-canonical mod (e.g. 4xM Dev or custom content/patch/ mod): NEVER mislabel as canonical 4xM 1.8.2.
			std::string cleanKey = rawKey
				? smash4_online::sanitize_replay_display_text(Detail::ToLowerAscii(Detail::TrimAscii(rawKey)), smash4_online::kSm4RepModKeyMaxBytes)
				: std::string();
			std::string cleanLabel = rawLabel
				? smash4_online::sanitize_replay_display_text(Detail::TrimAscii(rawLabel), smash4_online::kSm4RepModLabelMaxBytes)
				: std::string();

			if (cleanKey.empty() && !activeRulesetModKey.empty() && activeRulesetModKey != "smash4" && activeRulesetModKey != "vanilla")
				cleanKey = smash4_online::sanitize_replay_display_text(activeRulesetModKey, smash4_online::kSm4RepModKeyMaxBytes);
			if (cleanKey.empty())
				cleanKey = "custom";

			if (cleanLabel.empty())
			{
				if (cleanKey == "4xm" || cleanKey.rfind("4xm-", 0) == 0 || cleanKey.rfind("4xm_", 0) == 0)
					cleanLabel = "4xM Dev";
				else
					cleanLabel = "Custom Mod";
			}
			id.modKey = std::move(cleanKey);
			id.modLabel = std::move(cleanLabel);
			return id;
		}

		uint64_t HashRulesetId64(std::string_view rulesetCode) noexcept
		{
			if (rulesetCode.empty())
				return 0ull;
			uint64_t h = 0xCBF29CE484222325ull;
			for (unsigned char c : rulesetCode)
			{
				h ^= static_cast<uint64_t>(c);
				h *= 0x100000001B3ull;
			}
			return (h == 0ull) ? 1ull : h;
		}

		void ResolveReplayModes(std::string_view modeStr,
		                        bool isTeams,
		                        bool isRoom,
		                        bool isRanked,
		                        smash4_online::ReplayNetplayMode& outNetplayMode,
		                        uint8_t& outMatchSetupMode,
		                        uint32_t& inOutReplayFlags) noexcept
		{
			const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(modeStr));
			if (lower == "ranked" || lower == "ranked_1v1" || isRanked)
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kRanked;
				outMatchSetupMode = smash4_online::kMatchModeRanked;
				inOutReplayFlags |= smash4_online::kReplayFlagRanked;
			}
			else if (lower == "room" || lower == "with_friends" || lower == "rooms" || isRoom)
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kRoom;
				outMatchSetupMode = smash4_online::kMatchModeRoom;
			}
			else if (lower == "direct")
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kDirect;
				outMatchSetupMode = smash4_online::kMatchModeDirect;
			}
			else if (lower == "offline" || lower == "local")
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kOffline;
				outMatchSetupMode = smash4_online::kMatchModeDirect;
			}
			else if (lower == "for_glory_team" || lower == "twos" || lower == "doubles")
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kForGloryTeam;
				outMatchSetupMode = smash4_online::kMatchModeUnranked;
			}
			else if (lower == "for_glory_smash")
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kForGlorySmash;
				outMatchSetupMode = smash4_online::kMatchModeUnranked;
			}
			else if (lower == "for_fun_team")
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kForFunTeam;
				outMatchSetupMode = smash4_online::kMatchModeUnranked;
			}
			else if (lower == "for_fun_smash")
			{
				outNetplayMode = smash4_online::ReplayNetplayMode::kForFunSmash;
				outMatchSetupMode = smash4_online::kMatchModeUnranked;
			}
			else if (lower == "unranked" || lower == "for_glory_1v1")
			{
				outNetplayMode = isTeams
					? smash4_online::ReplayNetplayMode::kForGloryTeam
					: smash4_online::ReplayNetplayMode::kUnranked;
				outMatchSetupMode = smash4_online::kMatchModeUnranked;
			}
			else
			{
				outNetplayMode = isTeams
					? smash4_online::ReplayNetplayMode::kForGloryTeam
					: smash4_online::ReplayNetplayMode::kUnranked;
				outMatchSetupMode = smash4_online::kMatchModeUnranked;
			}
			if (isTeams)
				inOutReplayFlags |= smash4_online::kReplayFlagTeams;
		}

		std::string ResolveCanonicalReplayMatchId(std::string_view rawMatchId,
		                                          bool isRoom,
		                                          std::string_view roomCode,
		                                          bool hasStoredAssignment,
		                                          uint32_t storedMatchId,
		                                          uint64_t storedSessionSeed,
		                                          std::string_view storedCanonicalMatchId)
		{
			const std::string trimmed = Detail::TrimAscii(rawMatchId);
			const std::string cleanRoom = Detail::ToUpperAscii(Detail::TrimAscii(roomCode));
			std::string canonicalId;
			std::string streamId;
			uint32_t parsedNum = 0u;
			// Preserve an already-canonical `m-<num>-<seed16>` or `r-<CODE>-<num>-<seed16>` verbatim.
			if (!trimmed.empty() &&
			    DeriveCanonicalLiveOfferIds(trimmed, 0u, 0ull, {}, canonicalId, streamId, parsedNum))
			{
				return canonicalId.substr(0u, 36u);
			}

			// Check if rawMatchId is empty or a pure unsigned decimal matching storedMatchId.
			bool rawIsNumericMatch = trimmed.empty();
			if (!trimmed.empty() &&
			    std::all_of(trimmed.begin(), trimmed.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
			{
				char* endPtr = nullptr;
				const unsigned long parsed = std::strtoul(trimmed.c_str(), &endPtr, 10);
				if (endPtr && *endPtr == '\0' && parsed > 0ul && parsed <= UINT32_MAX &&
				    std::to_string(parsed) == trimmed &&
				    hasStoredAssignment && storedMatchId == static_cast<uint32_t>(parsed))
				{
					rawIsNumericMatch = true;
				}
			}

			if (hasStoredAssignment && rawIsNumericMatch && storedMatchId > 0u)
			{
				const std::string cleanStoredCanon = Detail::TrimAscii(storedCanonicalMatchId);
				if (!cleanStoredCanon.empty() &&
				    DeriveCanonicalLiveOfferIds(cleanStoredCanon, 0u, 0ull, {}, canonicalId, streamId, parsedNum))
				{
					const bool storedIsRoom = canonicalId.size() >= 2u && canonicalId[0] == 'r' && canonicalId[1] == '-';
					if (storedIsRoom == isRoom)
						return canonicalId.substr(0u, 36u);
				}
				if (storedSessionSeed != 0ull)
				{
					const std::string_view effectiveRoom = isRoom ? std::string_view(cleanRoom) : std::string_view{};
					if (!isRoom || !effectiveRoom.empty())
					{
						if (DeriveCanonicalLiveOfferIds(
						        {}, storedMatchId, storedSessionSeed, effectiveRoom, canonicalId, streamId, parsedNum))
						{
							return canonicalId.substr(0u, 36u);
						}
					}
				}
			}

			return trimmed.substr(0u, 36u);
		}

		bool ParseReplayEndSummaryJson(const std::string& endgJson,
		                               uint32_t lastFrame,
		                               uint8_t numPlayers,
		                               smash4_online::ReplayEndSummary& outSummary,
		                               uint8_t activePortsMask) noexcept
		{
			outSummary = {};
			outSummary.final_frame = lastFrame;
			outSummary.winner_slot = -1;
			outSummary.end_flags = smash4_online::kReplayEndFlagCompleted;
			outSummary.disconnect_slot = smash4_online::kReplayNoSlot;
			outSummary.end_method = smash4_online::ReplayEndMethod::kUnknown;
			outSummary.desync_frame = smash4_online::kReplayNoDesyncFrame;

			const uint8_t clampedPlayers = std::clamp<uint8_t>(numPlayers, 1u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			std::array<uint8_t, wiiunet::kMaxPlayers> denseToPhys{};
			std::array<int8_t, wiiunet::kMaxPlayers> physToDense{};
			const uint8_t mappedCount = BuildDenseSlotMap(activePortsMask, clampedPlayers, denseToPhys, physToDense);
			const uint8_t denseLimit = std::min<uint8_t>(clampedPlayers, mappedCount);
			if (endgJson.empty())
				return true;

			picojson::value ev;
			if (!Hygiene::ValidateJsonNestingDepth(endgJson) ||
			    !picojson::parse(ev, endgJson).empty() || !ev.is<picojson::object>())
				return false;

			const auto& eo = ev.get<picojson::object>();
			auto getNum = [&](const char* key, double def) -> double {
				auto it = eo.find(key);
				return (it != eo.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
					? it->second.get<double>()
					: def;
			};
			auto getBool = [&](const char* key, bool def) -> bool {
				auto it = eo.find(key);
				return (it != eo.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
			};

			const uint32_t jsonLastFrame = static_cast<uint32_t>(SafeJsonInt(getNum("lastFrame", static_cast<double>(lastFrame)), 0, INT32_MAX, static_cast<int>(lastFrame)));
			if (jsonLastFrame > 0u)
				outSummary.final_frame = jsonLastFrame;

			const bool aborted = getBool("aborted", false);
			const bool desynced = getBool("desynced", false);
			const bool peerDisconnected = getBool("peerDisconnected", false);

			const int rawWinnerPhys = SafeJsonInt(getNum("winnerSlot", -1.0), -1, static_cast<int>(wiiunet::kMaxPlayers) - 1, -1);
			if (rawWinnerPhys >= 0 && rawWinnerPhys < static_cast<int>(wiiunet::kMaxPlayers))
			{
				const int8_t denseWin = physToDense[static_cast<size_t>(rawWinnerPhys)];
				outSummary.winner_slot = (denseWin >= 0 && denseWin < static_cast<int8_t>(denseLimit)) ? denseWin : -1;
			}

			const int rawDiscPhys = SafeJsonInt(getNum("disconnectSlot", -1.0), -1, static_cast<int>(wiiunet::kMaxPlayers) - 1, -1);
			if (rawDiscPhys >= 0 && rawDiscPhys < static_cast<int>(wiiunet::kMaxPlayers))
			{
				const int8_t denseDisc = physToDense[static_cast<size_t>(rawDiscPhys)];
				outSummary.disconnect_slot = (denseDisc >= 0 && denseDisc < static_cast<int8_t>(denseLimit))
					? static_cast<uint8_t>(denseDisc)
					: smash4_online::kReplayNoSlot;
			}

			const int rawDesyncFrame = SafeJsonInt(getNum("desyncFrame", -1.0), -1, INT32_MAX, -1);
			outSummary.desync_frame = (rawDesyncFrame >= 0)
				? static_cast<uint32_t>(rawDesyncFrame)
				: smash4_online::kReplayNoDesyncFrame;

			const int rawMethod = SafeJsonInt(getNum("endMethod", 0.0), 0, 6, 0);
			outSummary.end_method = static_cast<smash4_online::ReplayEndMethod>(rawMethod);

			uint8_t flags = 0u;
			if (desynced || outSummary.end_method == smash4_online::ReplayEndMethod::kDesync ||
			    outSummary.desync_frame != smash4_online::kReplayNoDesyncFrame)
				flags |= smash4_online::kReplayEndFlagDesynced;
			if (peerDisconnected || outSummary.end_method == smash4_online::ReplayEndMethod::kDisconnect ||
			    outSummary.disconnect_slot != smash4_online::kReplayNoSlot)
				flags |= smash4_online::kReplayEndFlagDisconnected;
			if (aborted || outSummary.end_method == smash4_online::ReplayEndMethod::kNoContest)
				flags |= smash4_online::kReplayEndFlagAborted;
			if (outSummary.end_method == smash4_online::ReplayEndMethod::kGame ||
			    outSummary.end_method == smash4_online::ReplayEndMethod::kTime ||
			    outSummary.end_method == smash4_online::ReplayEndMethod::kDraw ||
			    (flags == 0u && outSummary.winner_slot >= 0))
				flags |= smash4_online::kReplayEndFlagCompleted;
			if (flags == 0u)
				flags = aborted ? smash4_online::kReplayEndFlagAborted : smash4_online::kReplayEndFlagCompleted;
			outSummary.end_flags = flags;

			if (outSummary.end_method == smash4_online::ReplayEndMethod::kUnknown)
				outSummary.end_method = outSummary.effective_end_method();

			if (auto it = eo.find("stocksRemaining"); it != eo.end() && it->second.is<picojson::array>())
			{
				const auto& arr = it->second.get<picojson::array>();
				for (uint8_t d = 0u; d < denseLimit; ++d)
				{
					const size_t phys = denseToPhys[d];
					if (phys >= arr.size() || !arr[phys].is<double>() || !std::isfinite(arr[phys].get<double>()))
						continue;
					const int v = SafeJsonInt(arr[phys].get<double>(), 0, 255, smash4_online::kReplayUnusedStock);
					outSummary.stocks_remaining[d] = (v <= 99)
						? static_cast<uint8_t>(v)
						: smash4_online::kReplayUnusedStock;
				}
			}

			if (auto it = eo.find("damagePercent"); it != eo.end() && it->second.is<picojson::array>())
			{
				const auto& arr = it->second.get<picojson::array>();
				for (uint8_t d = 0u; d < denseLimit; ++d)
				{
					const size_t phys = denseToPhys[d];
					if (phys >= arr.size() || !arr[phys].is<double>() || !std::isfinite(arr[phys].get<double>()))
						continue;
					const int v = SafeJsonInt(arr[phys].get<double>(), 0, 65535, smash4_online::kReplayUnknownDamage);
					outSummary.damage_percent[d] = (v <= 999)
						? static_cast<uint16_t>(v)
						: smash4_online::kReplayUnknownDamage;
				}
			}

			return true;
		}
	} // namespace Detail

	void SetReplayDirOverride(const std::filesystem::path& dir)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_replayDirOverride = dir;
	}

	void SetReplayRecordingEnabledOverride(std::optional<bool> enabled)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_replayRecordingEnabledOverride = enabled;
	}

	// ---- .sm4rep v3 Replay Recording & Playback ----
	bool ReplayBeginGame(const BrawlOnlineCore::ReplaySessionMeta& meta)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
		{
			Detail::g_replayRecorder.reset();
			Detail::g_replayRecording = false;
			return false;
		}

		const bool recordEnabled = Detail::ResolveReplayRecordingEnabledLocked();
		smash4_online::ReplayMatchMeta rm{};
		rm.format_version = smash4_online::kSm4RepVersionV3;
		rm.sim_version = smash4_online::kSm4RepSimVersion;
		rm.engine_version = smash4_online::kSm4RepEngineVersion;
		rm.mod_abi_version = smash4_online::kSm4RepModAbiVersion;
		rm.game_version = smash4_online::kSmash4GameVersionV304;
		rm.engine_kind = smash4_online::kReplayEngineCemuPoyo;
		rm.start_unix_ms = Detail::UnixNowMs();
		rm.manifest_sha256 = Detail::g_activeManifestSha256;
		rm.match_id_str = meta.matchId.substr(0u, 36u);
		rm.match_index = meta.gameNumber;
		rm.num_players = 2u;
		rm.local_slot = 0u;
		rm.netplay_mode = smash4_online::ReplayNetplayMode::kUnranked;
		rm.s4sd_stride_frames = Detail::kDefaultReplayS4sdStrideFrames;

		const auto modId = Detail::ResolveReplayModIdentity(
			Detail::g_activeManifestSha256,
			Detail::ActiveModRulesetKeyLocked());
		rm.mod_key = modId.modKey;
		rm.mod_label = modId.modLabel;

		std::string modeStr;
		bool infoIsRoom = false;
		bool infoIsRanked = false;
		std::string infoRoomCode;
		std::string rulesetCode;
		uint16_t handicapPct = 0u;
		if (!meta.infoJson.empty())
		{
			picojson::value iv;
			if (Hygiene::ValidateJsonNestingDepth(meta.infoJson) &&
			    picojson::parse(iv, meta.infoJson).empty() && iv.is<picojson::object>())
			{
				const auto& io = iv.get<picojson::object>();
				auto istr = [&](const char* k) -> std::string {
					auto it = io.find(k);
					return (it != io.end() && it->second.is<std::string>()) ? it->second.get<std::string>() : std::string();
				};
				auto inum = [&](const char* k, double d) -> double {
					auto it = io.find(k);
					return (it != io.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
						? it->second.get<double>()
						: d;
				};
				auto ibl = [&](const char* k, bool d) -> bool {
					auto it = io.find(k);
					return (it != io.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
				};
				modeStr = istr("mode");
				infoIsRoom = ibl("inRoom", false);
				infoIsRanked = ibl("ranked", false);
				infoRoomCode = istr("roomCode");
				rulesetCode = istr("rulesetCode");
				handicapPct = static_cast<uint16_t>(Detail::SafeJsonInt(inum("handicapPct", 0.0), 0, 300, 0));
				const int ls = Detail::SafeJsonInt(inum("localSlot", 0.0), 0, static_cast<int>(wiiunet::kMaxPlayers) - 1, 0);
				rm.local_slot = static_cast<uint8_t>(ls);
				rm.local_delay = static_cast<uint8_t>(Detail::SafeJsonInt(inum("localDelay", 0.0), 0, 8, 0));
				rm.remote_delay = static_cast<uint8_t>(Detail::SafeJsonInt(inum("remoteDelay", 0.0), 0, 8, 0));
				if (ibl("isRelay", false))
					rm.flags |= smash4_online::kReplayFlagRelay;
			}
		}
		if (infoRoomCode.empty() && infoIsRoom && Detail::g_room.inRoom && !Detail::g_room.code.empty())
			infoRoomCode = Detail::g_room.code;
		{
			const std::string modeLower = Detail::ToLowerAscii(Detail::TrimAscii(modeStr));
			const bool effectiveIsRoom =
				infoIsRoom || modeLower == "room" || modeLower == "rooms" || modeLower == "with_friends";
			const std::string canonicalReplayMatchId = Detail::ResolveCanonicalReplayMatchId(
				meta.matchId,
				effectiveIsRoom,
				infoRoomCode,
				Detail::g_hasStoredAssignment,
				Detail::g_hasStoredAssignment ? Detail::g_storedAssignment.match_id : 0u,
				Detail::g_hasStoredAssignment ? Detail::g_storedAssignment.effective_session_seed() : 0ull,
				Detail::g_hasStoredAssignment ? std::string_view(Detail::g_storedAssignment.canonical_match_id) : std::string_view{});
			if (!canonicalReplayMatchId.empty())
				rm.match_id_str = canonicalReplayMatchId;
		}
		if (rulesetCode.empty() && !Detail::g_room.ruleset.code.empty())
			rulesetCode = Detail::g_room.ruleset.code;
		rm.ruleset_id_hash = Detail::HashRulesetId64(rulesetCode);
		rm.handicap_pct = handicapPct;

		if (!meta.setupJson.empty())
		{
			picojson::value sv;
			if (Hygiene::ValidateJsonNestingDepth(meta.setupJson) &&
			    picojson::parse(sv, meta.setupJson).empty() && sv.is<picojson::object>())
			{
				const auto& o = sv.get<picojson::object>();
				auto num = [&](const char* k, double d) -> double {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
						? it->second.get<double>()
						: d;
				};
				auto bl = [&](const char* k, bool d) -> bool {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
				};

				const bool teamBattle = bl("teamBattle", false);
				const uint8_t gcMask = static_cast<uint8_t>(Detail::SafeJsonInt(num("gcSlotMask", 0.0), 0, 255, 0));
				if (rm.handicap_pct == 0u)
					rm.handicap_pct = static_cast<uint16_t>(Detail::SafeJsonInt(num("handicapPct", 0.0), 0, 300, 0));

				smash4_online::MatchSetupPacket ms{};
				Detail::ResolveReplayModes(
					modeStr,
					teamBattle,
					infoIsRoom,
					infoIsRanked || bl("rankedMode", false),
					rm.netplay_mode,
					ms.mode,
					rm.flags);

				ms.stage_id = static_cast<uint16_t>(std::clamp(num("stageId", 1.0), 0.0, 65535.0));
				ms.stage_form = static_cast<uint8_t>(std::clamp(num("stageForm", 0.0), 0.0, 3.0));
				const int style = Detail::SafeJsonInt(num("style", 1.0), 0, 2, 1);
				ms.stock_count = (style == 0)
					? 0u
					: static_cast<uint8_t>(std::clamp(num("stockCount", 2.0), 1.0, 99.0));
				ms.time_seconds = static_cast<uint16_t>(std::clamp(num("timeMinutes", 6.0), 0.0, 99.0) * 60.0);
				ms.launch_rate_x10 = static_cast<uint8_t>(Detail::SafeJsonInt(
					num("damageRatio", static_cast<double>(smash4_online::kDefaultRoomLaunchRateX10)),
					static_cast<int>(smash4_online::kMatchSetupMinLaunchRateX10),
					static_cast<int>(smash4_online::kMatchSetupMaxLaunchRateX10),
					static_cast<int>(smash4_online::kDefaultRoomLaunchRateX10)));
				const int itemFreq = Detail::SafeJsonInt(num("itemFrequency", 0.0), 0, 3, 0);
				ms.ruleset_bits = smash4_online::kRuleSkipResults;
				if (itemFreq > 0)
				{
					ms.ruleset_bits |= smash4_online::kRuleItemsOn;
					rm.flags |= smash4_online::kReplayFlagItemsOn;
				}
				if (teamBattle)
					ms.ruleset_bits |= smash4_online::kRuleTeamsOn;
				if (bl("teamAttack", true))
					ms.ruleset_bits |= smash4_online::kRuleTeamAttack;
				if (bl("allowCustomMiiSize", false))
					ms.ruleset_bits |= smash4_online::kRuleCustomMiiSize;
				if (bl("customSpecialsEnabled", false))
					ms.ruleset_bits |= smash4_online::kRuleCustomsOn;
				if (bl("sdPenalty2", false))
					ms.ruleset_bits |= smash4_online::kRuleSdPenalty2;
				const bool allowCustomMiiSize = (ms.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u;
				ms.match_index = meta.gameNumber;
				ms.set_game_number = static_cast<uint8_t>(
					std::clamp<uint32_t>(meta.gameNumber, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
				ms.mod_manifest_sha256 = Detail::g_activeManifestSha256;

				uint64_t parsedSeed = 0ull;
				if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
					parsedSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
				if (parsedSeed != 0ull)
				{
					const uint64_t invSession = Detail::InvertMatchSeedV1(parsedSeed, ms.match_index);
					if (invSession != 0ull && smash4_online::derive_match_seed_v1(invSession, ms.match_index) == parsedSeed)
					{
						ms.session_seed = invSession;
						ms.match_seed = parsedSeed;
					}
					else
					{
						ms.session_seed = (rm.start_unix_ms != 0ull) ? rm.start_unix_ms : 1ull;
						ms.match_seed = smash4_online::derive_match_seed_v1(ms.session_seed, ms.match_index);
					}
				}
				else
				{
					ms.session_seed = (rm.start_unix_ms != 0ull) ? rm.start_unix_ms : 1ull;
					ms.match_seed = smash4_online::derive_match_seed_v1(ms.session_seed, ms.match_index);
				}
				rm.stage_id = ms.stage_id;
				rm.session_seed = ms.session_seed;
				rm.match_seed = ms.match_seed;

				uint8_t activeMask = 0u;
				uint16_t maxSlotHandicapPct = 0u;
				if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
				{
					for (const auto& pv : it->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						auto pnum = [&](const char* k, double d) -> double {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<double>() && std::isfinite(pit->second.get<double>()))
								? pit->second.get<double>()
								: d;
						};
						auto pbl = [&](const char* k, bool d) -> bool {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
						};
						auto pstr = [&](const char* k) -> std::string {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<std::string>()) ? pit->second.get<std::string>() : std::string();
						};
						const int slot = Detail::SafeJsonInt(pnum("slot", -1.0), -1, static_cast<int>(wiiunet::kMaxPlayers) - 1, -1);
						if (slot < 0 || slot >= static_cast<int>(wiiunet::kMaxPlayers) || !pbl("active", false))
							continue;
						activeMask |= static_cast<uint8_t>(1u << slot);

						smash4_online::MatchPlayerSetup mp{};
						mp.slot = static_cast<uint8_t>(slot);
						const int rawPadType = Detail::SafeJsonInt(pnum("padType", 0.0), 0, 4, 0);
						if (rawPadType == static_cast<int>(smash4_online::PadType::kWiimote))
							mp.pad_type = smash4_online::PadType::kWiimote;
						else if (rawPadType == static_cast<int>(smash4_online::PadType::kNunchuk))
							mp.pad_type = smash4_online::PadType::kNunchuk;
						else
							mp.pad_type = ((gcMask & (1u << slot)) != 0u)
								? smash4_online::PadType::kGcc
								: smash4_online::PadType::kGamePad;
						mp.fighter_id = static_cast<uint16_t>(std::clamp(pnum("fighterId", 4.0), 0.0, 65535.0));
						mp.costume_id = static_cast<uint8_t>(std::clamp(pnum("costumeId", 0.0), 0.0, 255.0));
						mp.team_id = teamBattle
							? static_cast<uint8_t>(std::clamp(pnum("teamId", 0.0), 0.0, 3.0))
							: smash4_online::kMatchTeamNone;
						const std::string nametag = pstr("nametag");
						if (pbl("hasKeyConfig", false))
						{
							const std::string kcHex = pstr("keyConfig");
							if (!kcHex.empty())
							{
								mp.has_s4cp = true;
								if (!nametag.empty())
									(void)smash4_online::encode_nametag_utf16be(nametag, mp.nametag_utf16be, mp.name_len);
								Detail::HexToBytesLoose(kcHex, mp.key_config.data(), mp.key_config.size());
								smash4_online::ReplayControlProfile cp{};
								cp.name = nametag.empty() ? ("P" + std::to_string(slot + 1)) : nametag.substr(0u, 10u);
								cp.controls = mp.key_config;
								cp.profile_flags = mp.profile_flags;
								if (rm.control_profiles.size() < smash4_online::kS4cpMaxProfiles)
									rm.control_profiles.push_back(std::move(cp));
							}
						}
						ms.players.push_back(mp);

						smash4_online::ReplayPlayerMeta rpm{};
						rpm.port = static_cast<uint8_t>(slot + 1);
						rpm.fighter_id = mp.fighter_id;
						rpm.costume_id = mp.costume_id;
						rpm.team_id = mp.team_id;
						if (pbl("isCpu", false))
							rpm.player_flags |= smash4_online::kReplayPlayerFlagCpu;
						if (static_cast<uint8_t>(slot) == rm.local_slot)
							rpm.player_flags |= smash4_online::kReplayPlayerFlagLocal;
						const uint8_t slotHandicapIdx = static_cast<uint8_t>(Detail::SafeJsonInt(
							pnum("handicapIdx", 0.0),
							0,
							static_cast<int>(smash4_online::guest_layout::kMaxHandicapIdx),
							0));
						if (slotHandicapIdx > 0u)
						{
							rpm.player_flags = static_cast<uint8_t>(
								(rpm.player_flags & 0x0Fu) | ((slotHandicapIdx & 0x0Fu) << 4u));
							maxSlotHandicapPct = std::max<uint16_t>(
								maxSlotHandicapPct,
								smash4_online::guest_layout::handicap_damage_for_idx(slotHandicapIdx));
						}
						const std::string dispName = pstr("displayName");
						rpm.display_name = !dispName.empty() ? dispName : nametag;
						rpm.connect_code = pstr("connectCode");
						rm.players.push_back(std::move(rpm));

						if (auto mit = po.find("mii"); mit != po.end() && mit->second.is<picojson::object>())
						{
							const auto& mo = mit->second.get<picojson::object>();
							auto mnum = [&](const char* k, double d) -> double {
								auto it2 = mo.find(k);
								return (it2 != mo.end() && it2->second.is<double>() && std::isfinite(it2->second.get<double>()))
									? it2->second.get<double>()
									: d;
							};
							auto mbl = [&](const char* k, bool d) -> bool {
								auto it2 = mo.find(k);
								return (it2 != mo.end() && it2->second.is<bool>()) ? it2->second.get<bool>() : d;
							};
							if (auto hit = mo.find("storeDataHex"); hit != mo.end() && hit->second.is<std::string>())
							{
								smash4_online::SlotMiiEntry sme{};
								sme.slot = static_cast<uint8_t>(slot);
								if (smash4_online::hex_to_bytes_exact(
								        hit->second.get<std::string>(),
								        sme.record.ffl_store_data.data(),
								        sme.record.ffl_store_data.size()))
								{
									sme.record.mii_class = static_cast<uint8_t>(mnum(
										"miiClass",
										(mp.fighter_id >= 1u && mp.fighter_id <= 3u) ? static_cast<double>(mp.fighter_id - 1u) : 0.0));
									sme.record.voice = static_cast<uint8_t>(mnum("voice", 0.0));
									sme.record.hat_id = static_cast<uint16_t>(mnum("hatId", 0.0));
									sme.record.outfit_id = static_cast<uint16_t>(mnum("outfitId", 0.0));
									sme.record.fav_color = static_cast<uint8_t>(mnum("favColor", 0.0));
									sme.record.flags = mbl("customSize", false) ? smash4_online::kMiiSyncFlagCustomSize : 0u;
									if (auto sit = mo.find("specials"); sit != mo.end() && sit->second.is<picojson::array>())
									{
										const auto& sarr = sit->second.get<picojson::array>();
										for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
										{
											if (sarr[si].is<double>())
											{
												const int v = static_cast<int>(sarr[si].get<double>());
												sme.specials[si] = (v >= 0 && v <= 2) ? static_cast<uint8_t>(v) : 0u;
											}
										}
									}
									if (smash4_online::scrub_custom_mii_sync_record_name(sme.record) &&
									    smash4_online::sanitize_custom_mii_sync_record(sme.record, allowCustomMiiSize))
										rm.mii_entries.push_back(std::move(sme));
								}
							}
						}
					}
				}
				if (rm.handicap_pct == 0u && maxSlotHandicapPct > 0u)
					rm.handicap_pct = maxSlotHandicapPct;
				if (ms.players.size() >= 2u)
				{
					std::sort(ms.players.begin(), ms.players.end(), [](const auto& a, const auto& b) {
						return a.slot < b.slot;
					});
					std::sort(rm.players.begin(), rm.players.end(), [](const auto& a, const auto& b) {
						return a.port < b.port;
					});
					ms.active_player_mask = activeMask;
					rm.num_players = static_cast<uint8_t>(
						std::clamp<size_t>(ms.players.size(), 2u, static_cast<size_t>(wiiunet::kMaxPlayers)));
					// Remap physical local_slot (0..7) to dense player-table index (0..num_players-1)
					// so non-contiguous Room slots (e.g. portsMask 0b0101) validate cleanly.
					const uint8_t rawLocalPhys = rm.local_slot;
					std::array<uint8_t, wiiunet::kMaxPlayers> denseToPhys{};
					std::array<int8_t, wiiunet::kMaxPlayers> physToDense{};
					(void)Detail::BuildDenseSlotMap(activeMask, rm.num_players, denseToPhys, physToDense);
					const int8_t denseLocal = (rawLocalPhys < wiiunet::kMaxPlayers)
						? physToDense[rawLocalPhys]
						: -1;
					rm.local_slot = (denseLocal >= 0 && denseLocal < static_cast<int8_t>(rm.num_players))
						? static_cast<uint8_t>(denseLocal)
						: smash4_online::kReplayNoSlot;
					for (size_t d = 0u; d < rm.players.size(); ++d)
					{
						rm.players[d].player_flags &= static_cast<uint8_t>(~smash4_online::kReplayPlayerFlagLocal);
						if (static_cast<uint8_t>(d) == rm.local_slot)
							rm.players[d].player_flags |= smash4_online::kReplayPlayerFlagLocal;
					}
					rm.has_match_setup = true;
					rm.match_setup = std::move(ms);
				}
			}
		}

		Detail::g_replayActivePortsMask = rm.has_match_setup && rm.match_setup.active_player_mask != 0u
			? rm.match_setup.active_player_mask
			: static_cast<uint8_t>((rm.num_players >= 8u) ? 0xFFu : ((1u << rm.num_players) - 1u));

		rm.game_uid = smash4_online::derive_replay_game_uid_v3(
			rm.match_id_str,
			rm.match_index,
			rm.session_seed,
			rm.match_seed,
			rm.start_unix_ms,
			rm.manifest_sha256);

		Detail::g_replayMatchId = !rm.match_id_str.empty()
			? rm.match_id_str
			: (meta.matchId.empty() ? "smash4" : meta.matchId);
		Detail::g_replayGameNum = meta.gameNumber;
		Detail::g_replayFramesRecorded = 0u;
		Detail::g_replayLocalDenseSlot = rm.local_slot;
		Detail::g_replayDensePadTypes.fill(smash4_online::PadType::kGcc);
		if (rm.has_match_setup)
		{
			std::array<uint8_t, wiiunet::kMaxPlayers> denseToPhys{};
			std::array<int8_t, wiiunet::kMaxPlayers> physToDense{};
			(void)Detail::BuildDenseSlotMap(Detail::g_replayActivePortsMask, rm.num_players, denseToPhys, physToDense);
			for (const auto& mp : rm.match_setup.players)
			{
				if (mp.slot < wiiunet::kMaxPlayers)
				{
					const int8_t d = physToDense[mp.slot];
					if (d >= 0 && d < static_cast<int8_t>(wiiunet::kMaxPlayers))
						Detail::g_replayDensePadTypes[static_cast<size_t>(d)] = mp.pad_type;
				}
			}
		}

		if (recordEnabled)
		{
			Detail::g_replayRecorder.begin(rm);
			Detail::g_clipHotkeyWatcher.begin(Detail::g_clipHotkeyConfig, rm.local_slot, true);
			Detail::g_replayRecording = true;
		}
		else
		{
			Detail::g_replayRecorder.reset();
			Detail::g_clipHotkeyWatcher.reset();
			Detail::g_replayRecording = false;
		}

		// When Smash4Session drives SpectateBeginMatch() directly (with full 2P-8P players,
		// teamId, roomCode, mod metadata, and fail-closed LaunchSettings::IsStreamGamesEnabled()),
		// it passes meta.listed == false here so ReplayBeginGame never fires a duplicate or
		// spurious listed=false /v1/live/offer on Game 2+.
		if (meta.listed)
		{
			Detail::StartSpectateUploaderLocked(
				Detail::g_replayMatchId,
				meta.gameNumber,
				meta.listed,
				rm.has_match_setup ? &rm.match_setup : nullptr,
				meta.infoJson);
		}
		return true;
	}

	void ReplayRecordFrame(const BrawlOnlineCore::ReplayFrameRecord& rec)
	{
		ClipSavedToastFn toastCbToInvoke = nullptr;
		{
			std::lock_guard lk(Detail::g_mtx);
			const bool wantReplay = Detail::g_replayRecording && Detail::g_replayRecorder.active();
			const bool wantSpectate = Detail::IsSpectateUploaderActiveLocked();
			if (!wantReplay && !wantSpectate)
				return;

			const uint8_t effectiveMask = (Detail::g_replayActivePortsMask != 0u)
				? Detail::g_replayActivePortsMask
				: rec.portsMask;
			std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slotInputs{};
			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> spectatePads{};
			uint8_t spectateActiveCount = 0u;
			size_t denseIdx = 0u;
			for (size_t s = 0u; s < static_cast<size_t>(wiiunet::kMaxPlayers); ++s)
			{
				wiiunet::smash4::Smash4Pad unpacked{};
				const bool hasInput = (rec.portsMask & static_cast<uint8_t>(1u << s)) != 0u;
				if (hasInput)
				{
					Detail::UnpackReplayPadToSmash4Pad(rec.padSlots[s], unpacked);
					spectatePads[s] = unpacked;
					++spectateActiveCount;
				}
				if ((effectiveMask & static_cast<uint8_t>(1u << s)) != 0u &&
				    denseIdx < static_cast<size_t>(wiiunet::kMaxPlayers))
				{
					if (hasInput)
					{
						slotInputs[denseIdx].input_flags = smash4_online::kReplayInputFlagConnected;
						slotInputs[denseIdx].pad = unpacked;
					}
					++denseIdx;
				}
			}

			if (wantReplay)
			{
				if (Detail::g_replayRecorder.on_confirmed_replay_frame(
				        static_cast<int32_t>(rec.frame), slotInputs, 0ull, rec.checksum))
				{
					++Detail::g_replayFramesRecorded;
					const uint8_t localDense = Detail::g_replayLocalDenseSlot;
					if (localDense < Detail::g_replayRecorder.num_players() &&
					    (slotInputs[localDense].input_flags & smash4_online::kReplayInputFlagConnected) != 0u)
					{
						const uint16_t canonicalBtns = smash4_online::extract_canonical_clip_buttons(
							slotInputs[localDense].pad,
							Detail::g_replayDensePadTypes[localDense]);
						smash4_online::ReplayClipBookmark bm{};
						if (Detail::g_clipHotkeyWatcher.on_confirmed_frame(
						        static_cast<int32_t>(rec.frame), canonicalBtns, /*keyboard=*/false, &bm))
						{
							(void)Detail::g_replayRecorder.record_clip_bookmark(bm);
							toastCbToInvoke = Detail::g_clipSavedToastCb;
						}
					}
				}
			}
			if (wantSpectate)
			{
				const uint8_t spectateMask = (rec.portsMask != 0u) ? rec.portsMask : effectiveMask;
				uint8_t effCount = spectateActiveCount;
				if (rec.portsMask == 0u)
				{
					effCount = 0u;
					for (size_t s = 0u; s < static_cast<size_t>(wiiunet::kMaxPlayers); ++s)
					{
						if ((spectateMask & static_cast<uint8_t>(1u << s)) != 0u)
							++effCount;
					}
				}
				const uint8_t effPlayers = static_cast<uint8_t>(
					std::clamp<uint8_t>(effCount, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers)));
				(void)SpectatePushConfirmedFrame(
					static_cast<int32_t>(rec.frame),
					spectateMask,
					spectatePads,
					effPlayers,
					rec.checksum);
			}
		}
		if (toastCbToInvoke)
			toastCbToInvoke();
	}

	void ReplayRecordFighterTelemetry(const smash4_online::ReplayFighterTelemetryFrame& physTelemetry)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_replayRecording || !Detail::g_replayRecorder.active())
			return;
		std::array<uint8_t, wiiunet::kMaxPlayers> denseToPhys{};
		std::array<int8_t, wiiunet::kMaxPlayers> physToDense{};
		(void)Detail::BuildDenseSlotMap(
			Detail::g_replayActivePortsMask,
			Detail::g_replayRecorder.num_players(),
			denseToPhys,
			physToDense);

		smash4_online::ReplayFighterTelemetryFrame dense{};
		dense.frame_index = physTelemetry.frame_index;
		const uint8_t numPlayers = Detail::g_replayRecorder.num_players();
		for (uint8_t d = 0u; d < numPlayers; ++d)
		{
			const uint8_t phys = denseToPhys[d];
			if (phys >= wiiunet::kMaxPlayers)
				continue;
			auto sl = physTelemetry.slots[phys];
			if (sl.last_attacker_slot < wiiunet::kMaxPlayers)
			{
				const int8_t attDense = physToDense[sl.last_attacker_slot];
				sl.last_attacker_slot = (attDense >= 0 && attDense < static_cast<int8_t>(numPlayers))
					? static_cast<uint8_t>(attDense)
					: smash4_online::kReplayNoSlot;
			}
			else
			{
				sl.last_attacker_slot = smash4_online::kReplayNoSlot;
			}
			if (sl.fighter_kind == smash4_online::kReplayUnknownFighter &&
			    d < Detail::g_replayRecorder.meta().players.size())
			{
				sl.fighter_kind = Detail::g_replayRecorder.meta().players[d].fighter_id;
			}
			dense.slots[d] = sl;
		}
		(void)Detail::g_replayRecorder.on_confirmed_fighter_telemetry(dense);
	}

	void ReplayRecordAfterEndLocalButtons(uint32_t finalMatchFrame,
	                                      uint16_t canonicalButtons,
	                                      bool keyboardEdge)
	{
		ClipSavedToastFn toastCbToInvoke = nullptr;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_replayRecording || !Detail::g_replayRecorder.active())
				return;
			const uint8_t localDense = Detail::g_replayLocalDenseSlot;
			(void)Detail::g_replayRecorder.append_after_end_button(localDense, canonicalButtons);
			smash4_online::ReplayClipBookmark bm{};
			if (Detail::g_clipHotkeyWatcher.on_after_end_frame(
			        static_cast<int32_t>(finalMatchFrame), canonicalButtons, keyboardEdge, &bm))
			{
				(void)Detail::g_replayRecorder.record_clip_bookmark(bm);
				toastCbToInvoke = Detail::g_clipSavedToastCb;
			}
		}
		if (toastCbToInvoke)
			toastCbToInvoke();
	}

	void ReplayEndGame(const std::string& endgJson, uint32_t lastFrame)
	{
		try
		{
			std::vector<uint8_t> bytes;
			std::string finalPathUtf8;
			{
				std::lock_guard lk(Detail::g_mtx);
				// Flush S4SE without POST /stop so multi-game sets transition cleanly to Between for Game 2+.
				Detail::StopSpectateUploaderLocked(lastFrame, /*completed=*/true, /*sendStop=*/false);
				if (!Detail::g_replayRecording)
				{
					Detail::g_replayRecorder.reset();
					return;
				}
				Detail::g_replayRecording = false;

				if (!Detail::ResolveReplayRecordingEnabledLocked() || Detail::g_replayFramesRecorded == 0u)
				{
					Detail::g_replayRecorder.reset();
					return;
				}

				const std::filesystem::path replayRoot = Detail::ResolveReplayRootDirLocked();
				if (replayRoot.empty())
				{
					Detail::g_replayRecorder.reset();
					return;
				}

				smash4_online::ReplayEndSummary summary{};
				(void)Detail::ParseReplayEndSummaryJson(
					endgJson,
					lastFrame,
					Detail::g_replayRecorder.num_players(),
					summary,
					Detail::g_replayActivePortsMask);

				std::string err;
				if (!Detail::g_replayRecorder.serialize(summary, bytes, &err))
				{
					Detail::g_replayRecorder.reset();
					return;
				}
				Detail::g_replayRecorder.reset();
				Detail::g_clipHotkeyWatcher.reset();

				const std::time_t tt = std::time(nullptr);
				std::tm tmBuf{};
				(void)smash4_online::platform::local_time_safe(tt, tmBuf);
				char monthDir[16]{};
				std::snprintf(monthDir, sizeof(monthDir), "%04d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1);
				std::string safeMatch;
				for (char c : Detail::g_replayMatchId)
				{
					if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
						safeMatch.push_back(c);
					if (safeMatch.size() >= 24u)
						break;
				}
				if (safeMatch.empty())
					safeMatch = "smash4";

				const std::filesystem::path dir = replayRoot / monthDir;
				const std::string fileName = safeMatch + "_g" + std::to_string(Detail::g_replayGameNum) + "_" +
					std::to_string(static_cast<long long>(tt)) + ".sm4rep";
				const std::filesystem::path finalPath = dir / fileName;
				const auto u8Final = finalPath.u8string();
				finalPathUtf8.assign(reinterpret_cast<const char*>(u8Final.data()), u8Final.size());
			}

			// Perform atomic `.tmp` + flush + rename disk I/O strictly outside Detail::g_mtx.
			std::string writeErr;
			if (smash4_online::write_replay_file_atomic(finalPathUtf8, bytes, &writeErr))
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_lastReplayPath = finalPathUtf8;
			}
		}
		catch (...)
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_replayRecording = false;
			Detail::g_replayRecorder.reset();
		}
	}

	bool ReplayLoadParsed(const std::string& path, smash4_online::ParsedSm4Rep& out, std::string& errOut)
	{
		try
		{
			return smash4_online::read_replay_file(path, out, &errOut);
		}
		catch (const std::exception& e)
		{
			out = {};
			errOut = std::string("Replay load failed: ") + e.what();
			return false;
		}
		catch (...)
		{
			out = {};
			errOut = "Replay load failed (unknown exception)";
			return false;
		}
	}

	bool ReplayLoadForPlayback(const std::string& path, BrawlOnlineCore::LoadedReplay& out, std::string& errOut)
	{
		try
		{
			smash4_online::ParsedSm4Rep parsed{};
			if (!smash4_online::read_replay_file(path, parsed, &errOut))
				return false;

		out = {};
		out.path = path;
		const uint8_t numPlayers = std::clamp<uint8_t>(
			parsed.meta.num_players, 1u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
		out.portsMask = parsed.meta.has_match_setup && parsed.meta.match_setup.active_player_mask != 0u
			? static_cast<uint8_t>(parsed.meta.match_setup.active_player_mask)
			: static_cast<uint8_t>((1u << numPlayers) - 1u);

		uint8_t gcMask = 0u;
		std::array<smash4_online::PadType, wiiunet::kMaxPlayers> slotPadTypes{};
		slotPadTypes.fill(smash4_online::PadType::kGcc);
		if (parsed.meta.has_match_setup)
		{
			for (const auto& mp : parsed.meta.match_setup.players)
			{
				if (mp.slot < wiiunet::kMaxPlayers)
				{
					slotPadTypes[mp.slot] = mp.pad_type;
					if (mp.pad_type == smash4_online::PadType::kGcc)
						gcMask |= static_cast<uint8_t>(1u << mp.slot);
				}
			}
		}
		else
		{
			gcMask = out.portsMask;
		}

		{
			picojson::object o;
			const uint16_t stageId = parsed.meta.has_match_setup
				? parsed.meta.match_setup.stage_id
				: ((parsed.meta.stage_id != smash4_online::kReplayUnknownStage) ? parsed.meta.stage_id : 1u);
			const uint8_t stageForm = parsed.meta.has_match_setup ? parsed.meta.match_setup.stage_form : 0u;
			const uint8_t style = (parsed.meta.has_match_setup && parsed.meta.match_setup.stock_count == 0u) ? 0u : 1u;
			const uint8_t stockCount = (parsed.meta.has_match_setup && parsed.meta.match_setup.stock_count > 0u)
				? parsed.meta.match_setup.stock_count
				: 2u;
			const uint8_t damageRatio = (parsed.meta.has_match_setup &&
			                             parsed.meta.match_setup.launch_rate_x10 >= smash4_online::kMatchSetupMinLaunchRateX10 &&
			                             parsed.meta.match_setup.launch_rate_x10 <= smash4_online::kMatchSetupMaxLaunchRateX10)
				? parsed.meta.match_setup.launch_rate_x10
				: smash4_online::kDefaultRoomLaunchRateX10;
			const bool itemsOn =
				(parsed.meta.has_match_setup && ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleItemsOn) != 0u)) ||
				((parsed.meta.flags & smash4_online::kReplayFlagItemsOn) != 0u);
			const uint8_t itemFrequency = itemsOn ? 2u : 0u;
			const uint8_t timeMinutes = parsed.meta.has_match_setup
				? static_cast<uint8_t>(parsed.meta.match_setup.time_seconds / 60u)
				: 6u;
			const bool teamBattle = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamsOn) != 0u)
				: ((parsed.meta.flags & smash4_online::kReplayFlagTeams) != 0u);
			const bool teamAttack = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamAttack) != 0u)
				: true;
			const bool allowCustomMiiSize = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u)
				: false;
			const bool customSpecialsEnabled = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleCustomsOn) != 0u)
				: false;
			const uint64_t matchSeed = (parsed.meta.match_seed != 0ull)
				? parsed.meta.match_seed
				: (parsed.meta.has_match_setup ? parsed.meta.match_setup.match_seed : 0ull);

			o["stageId"] = picojson::value(static_cast<double>(stageId));
			o["stageForm"] = picojson::value(static_cast<double>(stageForm));
			o["style"] = picojson::value(static_cast<double>(style));
			o["damageRatio"] = picojson::value(static_cast<double>(damageRatio));
			o["itemFrequency"] = picojson::value(static_cast<double>(itemFrequency));
			o["scoreDisplay"] = picojson::value(style == 0u);
			o["damageGauge"] = picojson::value(true);
			o["stockCount"] = picojson::value(static_cast<double>(stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(timeMinutes));
			o["teamBattle"] = picojson::value(teamBattle);
			o["teamAttack"] = picojson::value(teamAttack);
			o["allowCustomMiiSize"] = picojson::value(allowCustomMiiSize);
			o["customSpecialsEnabled"] = picojson::value(customSpecialsEnabled);
			o["gcSlotMask"] = picojson::value(static_cast<double>(gcMask));
			o["matchSeed"] = picojson::value(std::to_string(matchSeed));
			o["handicapPct"] = picojson::value(static_cast<double>(parsed.meta.handicap_pct));

			picojson::array parr;
			uint8_t highestPhysSlot = 3u;
			for (uint8_t phys = 0u; phys < static_cast<uint8_t>(wiiunet::kMaxPlayers); ++phys)
			{
				if ((out.portsMask & (1u << phys)) != 0u && phys > highestPhysSlot)
					highestPhysSlot = phys;
			}
			const uint8_t slotLimit = static_cast<uint8_t>(std::min<uint8_t>(
				static_cast<uint8_t>(wiiunet::kMaxPlayers),
				static_cast<uint8_t>(highestPhysSlot + 1u)));
			for (uint8_t s = 0u; s < slotLimit; ++s)
			{
				const bool active = ((out.portsMask & (1u << s)) != 0u);
				uint16_t fighterId = active ? 4u : 0xFFu;
				uint8_t costumeId = 0u;
				uint8_t teamId = 0u;
				uint8_t handicapIdx = 0u;
				bool isCpu = false;
				std::string nametag;
				std::string displayName;
				std::string connectCode;
				bool hasKc = false;
				std::array<uint8_t, smash4_online::kProfileControlsBytes> kc{};

				if (parsed.meta.has_match_setup)
				{
					for (const auto& mp : parsed.meta.match_setup.players)
					{
						if (mp.slot == s)
						{
							fighterId = mp.fighter_id;
							costumeId = mp.costume_id;
							teamId = (mp.team_id == smash4_online::kMatchTeamNone) ? 0u : mp.team_id;
							hasKc = mp.has_s4cp;
							kc = mp.key_config;
							if (mp.name_len > 0u)
								nametag = smash4_online::decode_nametag_utf16be(mp.nametag_utf16be, mp.name_len);
							break;
						}
					}
				}
				const smash4_online::ReplayPlayerMeta* matchedRpm = nullptr;
				for (const auto& candidate : parsed.meta.players)
				{
					if (candidate.port == static_cast<uint8_t>(s + 1u))
					{
						matchedRpm = &candidate;
						break;
					}
				}
				if (!matchedRpm && s < parsed.meta.players.size() && parsed.meta.players[s].port == 0u)
					matchedRpm = &parsed.meta.players[s];
				if (matchedRpm)
				{
					const auto& rpm = *matchedRpm;
					if (fighterId == 4u && rpm.fighter_id != smash4_online::kReplayUnknownFighter)
						fighterId = rpm.fighter_id;
					if (costumeId == 0u && rpm.costume_id != smash4_online::kReplayUnknownCostume)
						costumeId = rpm.costume_id;
					if (rpm.team_id != smash4_online::kReplayNoTeam)
						teamId = rpm.team_id;
					isCpu = ((rpm.player_flags & smash4_online::kReplayPlayerFlagCpu) != 0u);
					const uint8_t rawHcIdx = static_cast<uint8_t>((rpm.player_flags >> 4u) & 0x0Fu);
					handicapIdx = (rawHcIdx <= smash4_online::guest_layout::kMaxHandicapIdx)
						? rawHcIdx
						: smash4_online::guest_layout::kMaxHandicapIdx;
					displayName = rpm.display_name;
					connectCode = rpm.connect_code;
					if (nametag.empty())
						nametag = rpm.display_name;
				}

				const bool isGcSlot = (gcMask & (1u << s)) != 0u;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["active"] = picojson::value(active);
				po["isCpu"] = picojson::value(isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(costumeId));
				po["teamId"] = picojson::value(static_cast<double>(teamId));
				po["handicapIdx"] = picojson::value(static_cast<double>(handicapIdx));
				po["cpuLevel"] = picojson::value(0.0);
				po["padSlot"] = picojson::value(active ? static_cast<double>(isGcSlot ? (9 + s) : s) : -1.0);
				if (smash4_online::is_native_kpad_pad_type(slotPadTypes[s]))
					po["padType"] = picojson::value(static_cast<double>(static_cast<uint8_t>(slotPadTypes[s])));
				po["nametag"] = picojson::value(nametag);
				if (!displayName.empty())
					po["displayName"] = picojson::value(displayName);
				if (!connectCode.empty())
					po["connectCode"] = picojson::value(connectCode);
				po["hasKeyConfig"] = picojson::value(hasKc);
				if (hasKc)
					po["keyConfig"] = picojson::value(Detail::BytesToHexLower(kc.data(), kc.size()));
				for (const auto& sme : parsed.meta.mii_entries)
				{
					if (sme.slot == s)
					{
						picojson::object mo;
						mo["miiClass"] = picojson::value(static_cast<double>(sme.record.mii_class));
						mo["voice"] = picojson::value(static_cast<double>(sme.record.voice));
						mo["hatId"] = picojson::value(static_cast<double>(sme.record.hat_id));
						mo["outfitId"] = picojson::value(static_cast<double>(sme.record.outfit_id));
						mo["favColor"] = picojson::value(static_cast<double>(sme.record.fav_color));
						mo["customSize"] = picojson::value(sme.record.has_custom_size());
						picojson::array spArr;
						for (uint8_t sp : sme.specials)
							spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
						mo["specials"] = picojson::value(std::move(spArr));
						mo["storeDataHex"] = picojson::value(
							smash4_online::bytes_to_lower_hex(sme.record.ffl_store_data.data(), sme.record.ffl_store_data.size()));
						po["mii"] = picojson::value(std::move(mo));
						break;
					}
				}
				parr.emplace_back(std::move(po));
			}
			o["players"] = picojson::value(std::move(parr));
			out.setupJson = picojson::value(o).serialize();
		}

		std::array<uint8_t, wiiunet::kMaxPlayers> denseToPhys{};
		std::array<int8_t, wiiunet::kMaxPlayers> physToDense{};
		const uint8_t denseCount = Detail::BuildDenseSlotMap(out.portsMask, numPlayers, denseToPhys, physToDense);

		out.frames.reserve(parsed.frames.size());
		for (const auto& fr : parsed.frames)
		{
			BrawlOnlineCore::ReplayFrameRecord dst{};
			dst.frame = static_cast<uint32_t>(std::max<int32_t>(0, fr.frame_index));
			dst.portsMask = out.portsMask;
			dst.checksum = fr.gameplay_crc32;
			for (uint8_t d = 0u; d < denseCount && d < numPlayers; ++d)
			{
				const uint8_t phys = denseToPhys[d];
				const auto& pad = fr.slots[d].pad;
				const bool isGc = (gcMask & (1u << phys)) != 0u;
				dst.padSlots[phys][0] = static_cast<uint8_t>('S');
				if (isGc)
				{
					dst.padSlots[phys][1] = 1u;
					const uint16_t btns = pad.buttons;
					std::memcpy(dst.padSlots[phys].data() + 2, &btns, sizeof(btns));
					dst.padSlots[phys][4] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sx), 0, 255));
					dst.padSlots[phys][5] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sy), 0, 255));
					dst.padSlots[phys][6] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cx), 0, 255));
					dst.padSlots[phys][7] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cy), 0, 255));
					dst.padSlots[phys][8] = pad.tl;
					dst.padSlots[phys][9] = pad.tr;
				}
				else if (smash4_online::is_native_kpad_pad_type(slotPadTypes[phys]))
				{
					const auto pt = slotPadTypes[phys];
					dst.padSlots[phys][1] = (pt == smash4_online::PadType::kNunchuk) ? 3u : 2u;
					smash4_online::Smash4Kpad kpad = smash4_online::replay_pad_to_smash4_kpad(pad);
					smash4_online::canonicalize_smash4_kpad(kpad, pt);
					smash4_online::pack_smash4_kpad(kpad, dst.padSlots[phys].data() + 2);
				}
				else
				{
					dst.padSlots[phys][1] = 0u;
					const uint32_t vpBtns = Detail::MapSmash4HpadToVpadButtons(pad.buttons);
					const float lx = std::clamp(static_cast<float>(pad.sx) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
					const float ly = std::clamp(static_cast<float>(pad.sy) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
					const float rx = std::clamp(static_cast<float>(pad.cx) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
					const float ry = std::clamp(static_cast<float>(pad.cy) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
					const float tl = std::clamp(static_cast<float>(pad.tl) / static_cast<float>(wiiunet::smash4::kTriggerMax), 0.0f, 1.0f);
					const float tr = std::clamp(static_cast<float>(pad.tr) / static_cast<float>(wiiunet::smash4::kTriggerMax), 0.0f, 1.0f);
					std::memcpy(dst.padSlots[phys].data() + 2, &vpBtns, sizeof(vpBtns));
					std::memcpy(dst.padSlots[phys].data() + 6, &lx, sizeof(float));
					std::memcpy(dst.padSlots[phys].data() + 10, &ly, sizeof(float));
					std::memcpy(dst.padSlots[phys].data() + 14, &rx, sizeof(float));
					std::memcpy(dst.padSlots[phys].data() + 18, &ry, sizeof(float));
					std::memcpy(dst.padSlots[phys].data() + 22, &tl, sizeof(float));
					std::memcpy(dst.padSlots[phys].data() + 26, &tr, sizeof(float));
				}
			}
			out.frames.push_back(std::move(dst));
		}
		return true;
		}
		catch (const std::exception& e)
		{
			out = {};
			errOut = std::string("Replay load failed: ") + e.what();
			return false;
		}
		catch (...)
		{
			out = {};
			errOut = "Replay load failed (unknown exception)";
			return false;
		}
	}

	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks)
	{
		std::lock_guard lk(Detail::g_mtx);
		recording = Detail::g_replayRecording;
		lastPath = Detail::g_lastReplayPath;
		framesRecorded = Detail::g_replayFramesRecorded;
		spectateChunks = Detail::GetSpectateChunksEmittedLocked();
	}
} // namespace ForGloryOnline::CoreBackend
