#include "Cafe/Online/ForGlory/CoreBackendInternal.h"

#include <picojson.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		uint64_t g_ipcPollCounter = 0u;
		uint64_t g_lastIpcPollMs = 0u;
		uint64_t g_lastStatusWriteMs = 0u;
		std::string g_lastStatusPayloadNoTs;
		std::string g_lastIpcReqId;
		std::string g_lastIpcStatus;
		std::string g_lastIpcMsg;

		void WriteGameStatusLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;
			const uint64_t now = MonotonicNowMs();
			if (!force && (now - g_lastStatusWriteMs) < 250u)
				return;

			const auto mmSt = g_mmClient.state();
			const bool inMatch = g_transport.IsConnected() || (g_roomScreen == 5u) || (g_currentScene == "MeleeScene");
			const bool searching = (mmSt == smash4_online::MatchmakingState::kQueuing) ||
			                       (g_roomScreen == 4u) ||
			                       g_directAutoCreatePending ||
			                       (mmSt == smash4_online::MatchmakingState::kInRoom &&
			                        g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
			const bool inRoom = (mmSt == smash4_online::MatchmakingState::kInRoom || g_room.inRoom || g_roomScreen == 3u) &&
			                    !(g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
			const bool onCss = (g_roomScreen == 2u || g_roomScreen == 3u ||
			                    g_currentScene == "CharacterSelectNormalScene" ||
			                    g_currentScene == "MeleeLocalSequenceScene");

			const char* stateStr = (inMatch || searching) ? "busy" : "idle";
			const char* screenStr = "menus";
			if (inMatch)
				screenStr = "match";
			else if (searching)
				screenStr = "searching";
			else if (inRoom)
				screenStr = "room";
			else if (onCss)
				screenStr = "online-css";

			std::string roomCode = g_mmClient.room_code();
			if (roomCode.empty() && g_room.inRoom)
				roomCode = g_room.code;

			const int pid =
#if defined(_WIN32)
				::_getpid();
#else
				static_cast<int>(::getpid());
#endif
			picojson::object root;
			root["version"] = picojson::value(1.0);
			root["state"] = picojson::value(std::string(stateStr));
			root["screen"] = picojson::value(std::string(screenStr));
			root["room"] = roomCode.empty() ? picojson::value() : picojson::value(roomCode);
			root["pid"] = picojson::value(static_cast<double>(pid));
			{
				picojson::object delayObj;
				delayObj["current"] = picojson::value(static_cast<double>(g_transport.InputDelay()));
				root["inputDelay"] = picojson::value(delayObj);
			}
			root["scene"] = picojson::value(g_currentScene);
			root["game"] = picojson::value(std::string("Smash4"));
			root["online"] = picojson::value(g_mmSock.IsOpen());
			root["mmHost"] = picojson::value(g_mmHost);
			root["mmPort"] = picojson::value(static_cast<double>(g_mmPort));
			root["mmPacketsSent"] = picojson::value(static_cast<double>(g_mmSock.TxCount()));
			root["mmPacketsReceived"] = picojson::value(static_cast<double>(g_mmSock.RxCount()));
			if (g_userIdentity.present)
			{
				picojson::object acc;
				acc["uid"] = picojson::value(g_userIdentity.uid_str);
				acc["displayName"] = picojson::value(g_userIdentity.display_name);
				acc["connectCode"] = picojson::value(g_userIdentity.connect_code);
				root["account"] = picojson::value(acc);
			}
			if (!g_lastIpcStatus.empty())
			{
				picojson::object lr;
				if (!g_lastIpcReqId.empty())
					lr["id"] = picojson::value(g_lastIpcReqId);
				lr["result"] = picojson::value(g_lastIpcStatus);
				lr["status"] = picojson::value(g_lastIpcStatus);
				if (!g_lastIpcMsg.empty())
					lr["message"] = picojson::value(g_lastIpcMsg);
				root["lastRequest"] = picojson::value(lr);
			}

			const std::string payloadNoTs = picojson::value(root).serialize();
			if (!force && payloadNoTs == g_lastStatusPayloadNoTs && (now - g_lastStatusWriteMs) < 2000u)
				return;
			g_lastStatusWriteMs = now;
			g_lastStatusPayloadNoTs = payloadNoTs;
			root["updatedAt"] = picojson::value(FormatUtcIso8601Now());

			std::error_code ec;
			std::filesystem::create_directories(g_onlineDir, ec);
			const std::filesystem::path finalPath = g_onlineDir / "game-status.json";
			const std::filesystem::path tmpPath = g_onlineDir / ("game-status.json.tmp." + std::to_string(pid));
			{
				std::ofstream out(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
				if (!out.is_open())
					return;
				const std::string serialized = picojson::value(root).serialize();
				out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
				out.flush();
				if (!out.good())
				{
					out.close();
					std::filesystem::remove(tmpPath, ec);
					return;
				}
			}
			std::filesystem::rename(tmpPath, finalPath, ec);
			if (ec)
			{
				std::filesystem::remove(finalPath, ec);
				ec.clear();
				std::filesystem::rename(tmpPath, finalPath, ec);
				if (ec)
					std::filesystem::remove(tmpPath, ec);
			}
		}

		void PollJoinRoomIpcLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;
			const uint64_t now = MonotonicNowMs();
			if (!force && (now - g_lastIpcPollMs) < 150u)
				return;
			g_lastIpcPollMs = now;

			std::error_code ec;
			std::filesystem::path ipcPath = g_onlineDir / "join-room.json";
			bool isLegacy = false;
			if (!std::filesystem::is_regular_file(ipcPath, ec))
			{
				ipcPath = g_onlineDir / "room-request.json";
				isLegacy = true;
				if (!std::filesystem::is_regular_file(ipcPath, ec))
					return;
			}

			++g_ipcPollCounter;
			const std::filesystem::path consumedPath =
				g_onlineDir / ((isLegacy ? "room-request.json.consumed." : "join-room.json.consumed.") + std::to_string(g_ipcPollCounter));
			std::filesystem::rename(ipcPath, consumedPath, ec);
			if (ec)
				return;

			std::string payload;
			{
				std::ifstream f(consumedPath, std::ios::in | std::ios::binary);
				if (f.is_open())
				{
					std::ostringstream ss;
					ss << f.rdbuf();
					payload = ss.str();
				}
			}
			std::filesystem::remove(consumedPath, ec);

			if (payload.empty() || payload.size() > 32768u)
				return;

			picojson::value root;
			if (!picojson::parse(root, payload).empty() || !root.is<picojson::object>())
			{
				g_lastIpcReqId.clear();
				g_lastIpcStatus = "failed";
				g_lastIpcMsg = "malformed json";
				WriteGameStatusLocked(true);
				return;
			}

			const auto& obj = root.get<picojson::object>();
			auto getStr = [&](const char* k) -> std::string {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
			};
			auto getBool = [&](const char* k, bool def) -> bool {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
			};
			auto getU8 = [&](const char* k, uint8_t def) -> uint8_t {
				auto it = obj.find(k);
				if (it != obj.end() && it->second.is<double>())
				{
					const double v = it->second.get<double>();
					if (v >= 0.0 && v <= 255.0)
						return static_cast<uint8_t>(v);
				}
				return def;
			};

			const std::string reqId = getStr("id");
			g_lastIpcReqId = reqId;

			// Reject stale join-room.json files (createdAt older than 120s) so an abandoned
			// launch attempt never replays an old room on a subsequent plain Play launch.
			auto parseCreatedAtEpochMs = [](const picojson::value& v, int64_t& outMs) -> bool {
				if (v.is<double>())
				{
					const double d = v.get<double>();
					if (d > 1.0e12 && d < 1.0e15)
					{
						outMs = static_cast<int64_t>(d);
						return true;
					}
					if (d > 1.0e9 && d < 1.0e12)
					{
						outMs = static_cast<int64_t>(d * 1000.0);
						return true;
					}
					return false;
				}
				if (!v.is<std::string>())
					return false;
				const std::string& s = v.get<std::string>();
				int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
				const int n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc);
				if (n < 6 || yr < 2020 || yr > 2200 || mo < 1 || mo > 12 || dy < 1 || dy > 31 ||
				    hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 60)
					return false;
				int ms = 0;
				if (const size_t dotPos = s.find('.'); dotPos != std::string::npos)
				{
					int scale = 100;
					for (size_t idx = dotPos + 1; idx < s.size() && scale >= 1; ++idx)
					{
						const unsigned char ch = static_cast<unsigned char>(s[idx]);
						if (ch < '0' || ch > '9')
							break;
						ms += static_cast<int>(ch - '0') * scale;
						scale /= 10;
					}
				}
				int y = yr - (mo <= 2 ? 1 : 0);
				const int era = (y >= 0 ? y : y - 399) / 400;
				const unsigned yoe = static_cast<unsigned>(y - era * 400);
				const unsigned doy = (153u * static_cast<unsigned>(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(dy) - 1u;
				const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
				const int64_t days = static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
				const int64_t secs = days * 86400LL + static_cast<int64_t>(hr) * 3600LL + static_cast<int64_t>(mn) * 60LL + static_cast<int64_t>(sc);
				outMs = secs * 1000LL + static_cast<int64_t>(std::clamp(ms, 0, 999));
				return true;
			};
			if (auto it = obj.find("createdAt"); it != obj.end())
			{
				int64_t createdAtMs = 0;
				if (parseCreatedAtEpochMs(it->second, createdAtMs))
				{
					constexpr int64_t kJoinRoomIpcTtlMs = 120'000;
					const int64_t nowEpochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::system_clock::now().time_since_epoch()).count();
					if (nowEpochMs > createdAtMs + kJoinRoomIpcTtlMs)
					{
						g_lastIpcStatus = "expired";
						g_lastIpcMsg = "stale join-room request expired";
						WriteGameStatusLocked(true);
						return;
					}
				}
			}

			std::string targetManifestHex = getStr("targetManifestSha256");
			if (targetManifestHex.empty())
				targetManifestHex = getStr("manifestSha256");
			if (!targetManifestHex.empty())
			{
				std::array<uint8_t, 32> wanted{};
				if (!ParseHexSha256(targetManifestHex, wanted) || wanted != g_activeManifestSha256)
				{
					g_lastIpcStatus = "refused";
					g_lastIpcMsg = "mod manifest mismatch";
					WriteGameStatusLocked(true);
					return;
				}
			}

			if (g_transport.IsConnected())
			{
				g_lastIpcStatus = "refused";
				g_lastIpcMsg = "match already in progress";
				WriteGameStatusLocked(true);
				return;
			}

			const std::string kind = ToLowerAscii(getStr("kind"));
			const std::string action = ToLowerAscii(getStr("action"));
			const std::string code = getStr("code");
			const std::string connectCode = getStr("connectCode");
			const std::string queueName = getStr("queue");
			const bool pairedFlag = getBool("paired", false);
			const std::string modeStr = ToLowerAscii(getStr("mode"));
			const bool teamsRequested = getBool("teams", false) || getBool("doubles", false) ||
			                            getBool("teamBattle", false) ||
			                            modeStr == "2v2" || modeStr == "teams" || modeStr == "doubles";
			const bool teamAttackRequested = getBool("teamAttack", true);
			const uint8_t defaultMaxPlayers = teamsRequested ? 4u : 4u;
			uint8_t maxPlayers = std::clamp<uint8_t>(
				getU8("maxPlayers", getU8("max_players", defaultMaxPlayers)), 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			if (teamsRequested && maxPlayers < 4u)
				maxPlayers = 4u;
			const uint8_t minPlayers = std::clamp<uint8_t>(
				getU8("minPlayers", getU8("min_players", teamsRequested ? 4u : 2u)), 2u, maxPlayers);
			const bool isPrivate = !getBool("public", true) || getBool("private", false);
			if (auto it = obj.find("relayOnly"); it != obj.end() && it->second.is<bool>())
				g_relayOnly = it->second.get<bool>();

			const JoinRoomIpcPlan plan = ClassifyJoinRoomIpcPayload(
				kind, action, code, connectCode, queueName, pairedFlag);

			(void)g_mmSock.EnsureOpen();
			ConfigureMmClientLocked();
			std::string err;
			bool ok = false;

			if (plan.dispatch == JoinRoomIpcDispatchKind::CreateRoom)
			{
				std::string roomCode = plan.code;
				if (roomCode.empty())
					roomCode = smash4_online::generate_room_code(MonotonicNowMs() ^ g_clientId);
				if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
					g_mmClient.reset();
				ConfigureMmClientLocked();
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				ok = g_mmClient.create_room(roomCode, maxPlayers, isPrivate, &err);
				if (ok)
				{
					g_room.isPublic = !isPrivate;
					g_room.visibility = isPrivate ? BrawlOnlineCore::RoomVisibility::Private : BrawlOnlineCore::RoomVisibility::Public;
					g_room.teams = teamsRequested;
					g_room.teamsMode = teamsRequested ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa;
					g_room.teamColors = teamsRequested;
					InitRoomSlotsLocked(maxPlayers, true, g_mmClient.room_code().empty() ? roomCode : g_mmClient.room_code());
					g_room.rules.teamAttack = teamAttackRequested;
					// Pre-staged custom ruleset from launcher (inline rulesetData/ruleset JSON object,
					// safe rulesetPath inside onlineDir, or ruleset/rulesetCode lookup in mod-separated store).
					bool appliedRuleset = false;
					if (auto rdit = obj.find("rulesetData"); rdit != obj.end() && rdit->second.is<picojson::object>())
					{
						appliedRuleset = ApplyRulesetJsonLocked(rdit->second.serialize());
					}
					if (!appliedRuleset)
					{
						if (auto rit = obj.find("ruleset"); rit != obj.end() && rit->second.is<picojson::object>())
						{
							appliedRuleset = ApplyRulesetJsonLocked(rit->second.serialize());
						}
					}
					if (!appliedRuleset)
					{
						const std::string rsPathStr = getStr("rulesetPath");
						if (!rsPathStr.empty() && rsPathStr.find("..") == std::string::npos &&
						    rsPathStr[0] != '/' && rsPathStr[0] != '\\' && rsPathStr.find(':') == std::string::npos)
						{
							const std::filesystem::path fullRs = g_onlineDir / rsPathStr;
							std::error_code rsEc;
							if (std::filesystem::is_regular_file(fullRs, rsEc))
							{
								std::ifstream rsf(fullRs, std::ios::in | std::ios::binary);
								if (rsf.is_open())
								{
									std::ostringstream rss;
									rss << rsf.rdbuf();
									appliedRuleset = ApplyRulesetJsonLocked(rss.str());
								}
							}
						}
					}
					if (!appliedRuleset)
					{
						std::string rsCode = getStr("rulesetCode");
						if (rsCode.empty())
							rsCode = getStr("ruleset_code");
						if (rsCode.empty())
							rsCode = getStr("ruleset");
						if (!rsCode.empty())
							appliedRuleset = ApplyRoomRulesetCodeLocked(rsCode);
					}
					g_ipcAutoStartRoomHost = true;
					g_ipcExpectedMinPlayers = minPlayers;
					g_roomMatchStartRequested = true;
					g_roomCreatedAtMs = MonotonicNowMs();
					g_lastRoomStartTryMs = 0u;
					++g_room.launcherCreateSeq;
					FlushAndPumpMmLocked();
					EmitLog("[ForGlory:IPC] create_room(code=" + g_room.code + ", maxP=" + std::to_string(maxPlayers) +
						", teams=" + std::to_string(teamsRequested ? 1 : 0) +
						", ruleset=" + (appliedRuleset ? g_room.ruleset.code : std::string("default")) +
						", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::JoinRoom)
			{
				std::string norm;
				if (!smash4_online::normalize_room_code(plan.code, norm))
					norm = plan.code;
				if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
					g_mmClient.reset();
				ConfigureMmClientLocked();
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				g_ipcAutoStartRoomHost = false;
				g_ipcExpectedMinPlayers = minPlayers;
				g_roomMatchStartRequested = false;
				ok = g_mmClient.join_room(norm, &err);
				if (ok)
				{
					g_room.teams = teamsRequested;
					g_room.teamsMode = teamsRequested ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa;
					g_room.teamColors = teamsRequested;
					InitRoomSlotsLocked(maxPlayers, false, norm);
					++g_room.launcherJoinSeq;
					FlushAndPumpMmLocked();
					EmitLog("[ForGlory:IPC] join_room(code=" + norm + ", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::Direct)
			{
				const std::string normCode = smash4_online::persistence::normalize_connect_code(plan.code);
				const uint8_t rawDirectMaxP = getU8("maxPlayers", getU8("max_players", teamsRequested ? 4u : 2u));
				const bool directTeams = teamsRequested || (rawDirectMaxP >= 4u);
				const uint8_t directMaxP = directTeams ? 4u : 2u;
				const uint8_t rawTeamId = getU8("teamId", getU8("team_id", smash4_online::kMatchNoTeam));
				const uint8_t directTeamId = (rawTeamId <= 1u) ? rawTeamId : smash4_online::kMatchNoTeam;
				g_directMaxPlayers = directMaxP;
				g_directTeams = directTeams;
				g_directTeamId = directTeamId;
				g_room.launcherDirectQueue = 0u;
				g_room.launcherDirectMaxPlayers = directMaxP;
				g_room.launcherDirectTeams = directTeams;
				g_room.launcherDirectTeamId = directTeamId;
				g_room.launcherDirectCode = normCode;
				++g_room.launcherDirectSeq;
				ok = true;
				EmitLog("[ForGlory:IPC] direct(code=" + normCode + ", maxP=" + std::to_string(directMaxP) +
					", teams=" + std::to_string(directTeams ? 1 : 0) +
					", teamId=" + std::to_string(directTeamId) + ")");
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::Queue)
			{
				smash4_online::MatchQueueMode qmode = smash4_online::MatchQueueMode::kForGlory1v1;
				uint8_t defMax = 2u;
				if (ParseQueueModeFromName(plan.queueToken, qmode, defMax))
				{
					const auto pol = smash4_online::resolve_wave1_queue_gate_policy(g_activeManifestSha256, nullptr);
					std::string gateNotice;
					if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
					{
						g_lastIpcStatus = "refused";
						g_lastIpcMsg = gateNotice;
						WriteGameStatusLocked(true);
						EmitLog("[ForGlory:IPC] Refused queue '" + plan.queueToken + "': " + gateNotice);
						return;
					}
					g_room.launcherDirectCode.clear();
					if (qmode == smash4_online::MatchQueueMode::kRanked1v1)
						g_room.launcherDirectQueue = 2u;
					else if (qmode == smash4_online::MatchQueueMode::kForGloryTeam ||
					         qmode == smash4_online::MatchQueueMode::kForFunTeam)
						g_room.launcherDirectQueue = 3u;
					else
						g_room.launcherDirectQueue = 1u;
					++g_room.launcherDirectSeq;
					ok = true;
					EmitLog("[ForGlory:IPC] queue(mode=" + std::string(smash4_online::queue_mode_name(qmode)) +
						", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
				else
				{
					err = "unknown queue mode";
				}
			}
			else
			{
				err = (kind == "queue") ? "unknown queue mode" : "unsupported join-room kind";
			}

			g_lastIpcStatus = ok ? "accepted" : "failed";
			g_lastIpcMsg = ok ? std::string{} : err;
			WriteGameStatusLocked(true);
		}
	} // namespace Detail

	void PollLauncherIpcNow()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized)
			return;
		Detail::PollJoinRoomIpcLocked(true);
		Detail::FlushAndPumpMmLocked();
	}

	void WriteGameStatusNow()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized)
			return;
		Detail::WriteGameStatusLocked(true);
	}

	void SetCurrentSceneName(const std::string& sceneName)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_currentScene != sceneName)
		{
			Detail::g_currentScene = sceneName;
			if (Detail::g_initialized)
				Detail::WriteGameStatusLocked(true);
		}
	}

	std::string GetLastIpcStatus()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_lastIpcStatus;
	}

	void GetActiveMmEndpoint(std::string& hostOut, uint16_t& portOut)
	{
		std::lock_guard lk(Detail::g_mtx);
		hostOut = Detail::g_mmHost;
		portOut = Detail::g_mmPort;
	}
} // namespace ForGloryOnline::CoreBackend
