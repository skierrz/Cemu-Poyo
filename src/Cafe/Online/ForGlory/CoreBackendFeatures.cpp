#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "smash4_online/mii_sync.h"

#include <picojson.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		LocalStageSetupState g_stage{};

		uint64_t g_chatSerial = 0u;
		uint64_t g_nextChatMsgId = 1u;
		std::vector<BrawlOnlineCore::ChatMessageView> g_chatLines;
		bool g_qcOnCss = false;
		std::vector<std::string> g_qcPhrases;

		bool g_rankedSetOver = false;
		std::string g_rankedEndNotice;

		smash4_online::ReplayRecorder g_replayRecorder;
		bool g_replayRecording = false;
		std::string g_lastReplayPath;
		uint32_t g_replayFramesRecorded = 0u;
		std::string g_replayMatchId;
		uint32_t g_replayGameNum = 1u;

		void RebuildStageStepLocked()
		{
			if (!g_stage.active)
				return;
			const auto& pool = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
			if (pool.empty())
			{
				g_stage.decidedStage = 1u;
				return;
			}
			if (g_stage.game == 1u)
			{
				if (g_stage.stepIdx < g_stage.strikePattern.size())
				{
					g_stage.stepRemaining = g_stage.strikePattern[g_stage.stepIdx];
					g_stage.currentActor = (g_stage.stepIdx % 2u == 0u) ? 0 : 1;
				}
				else
				{
					g_stage.stepRemaining = 0u;
				}
			}
			else
			{
				if (g_stage.stepIdx == 0u && g_stage.bans > 0u)
				{
					g_stage.stepRemaining = g_stage.bans;
					g_stage.currentActor = (g_stage.winnerPrev <= 1u) ? static_cast<int>(g_stage.winnerPrev) : 0;
				}
				else
				{
					g_stage.stepRemaining = 1u;
					g_stage.currentActor = (g_stage.winnerPrev <= 1u) ? (1 - static_cast<int>(g_stage.winnerPrev)) : 1;
				}
			}
		}

		BrawlOnlineCore::StageSetupView BuildStageViewLocked()
		{
			BrawlOnlineCore::StageSetupView v{};
			v.active = g_stage.active;
			if (!v.active)
				return v;
			v.game = g_stage.game;
			v.anyonePicks = g_stage.anyonePicks;
			v.alternateStages = g_stage.alternateStages;
			v.struck = g_stage.struck;
			v.decidedStage = g_stage.decidedStage;
			v.page = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
			if (g_stage.dsr && g_stage.game > 1u && g_stage.currentActor >= 0 && g_stage.currentActor < 2)
			{
				if (g_stage.stepIdx > 0u || g_stage.bans == 0u)
					v.dsrLocked = g_stage.wonStages[g_stage.currentActor];
			}
			for (uint8_t s : v.page)
			{
				const bool isStruck = std::find(v.struck.begin(), v.struck.end(), s) != v.struck.end();
				const bool isDsr = std::find(v.dsrLocked.begin(), v.dsrLocked.end(), s) != v.dsrLocked.end();
				if (!isStruck && !isDsr)
					v.selectable.push_back(s);
			}
			if (v.decidedStage != 0xFFFFu)
			{
				v.type = BrawlOnlineCore::StageStepType::None;
				return v;
			}
			v.actorSlot = g_stage.currentActor;
			v.myTurn = g_stage.anyonePicks || (g_stage.currentActor == g_stage.localPort);
			v.count = g_stage.stepRemaining;
			if (g_stage.game == 1u && !g_stage.anyonePicks && !g_stage.strikePattern.empty())
			{
				v.type = BrawlOnlineCore::StageStepType::Strike;
				v.isStriking = true;
			}
			else if (g_stage.game > 1u && g_stage.stepIdx == 0u && g_stage.bans > 0u)
			{
				v.type = BrawlOnlineCore::StageStepType::Ban;
				v.isStriking = true;
			}
			else
			{
				v.type = BrawlOnlineCore::StageStepType::Pick;
				v.isStriking = false;
			}
			return v;
		}

		void StageSetupOnGameResultLocked(uint8_t winnerPort, uint16_t stageId)
		{
			if (!g_stage.active)
				return;
			if (winnerPort < 2u)
				g_stage.wonStages[winnerPort].push_back(static_cast<uint8_t>(stageId & 0xFFu));
			g_stage.winnerPrev = winnerPort;
			++g_stage.game;
			g_stage.stepIdx = 0u;
			g_stage.struck.clear();
			g_stage.actions.clear();
			g_stage.decidedStage = 0xFFFFu;
			if (g_stage.bestOf > 0u)
			{
				const size_t need = static_cast<size_t>(g_stage.bestOf / 2u + 1u);
				if (g_stage.wonStages[0].size() >= need || g_stage.wonStages[1].size() >= need)
					g_stage.setDone = true;
			}
			RebuildStageStepLocked();
		}

		void ResetFeatureStateLocked()
		{
			g_replayRecorder.reset();
			g_replayRecording = false;
			g_stage = {};
			g_rankedSetOver = false;
			g_rankedEndNotice.clear();
		}
	} // namespace Detail

	// ---- Stage Setup ----
	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks)
	{
		StageSetupBeginCustom(localPort, 3u, starters, counterpicks, { 1u, 2u, 1u }, 2u, true, false, false);
	}

	void StageSetupBeginCustom(int localPort, uint8_t bestOf,
	                           const std::vector<uint16_t>& starters,
	                           const std::vector<uint16_t>& counterpicks,
	                           const std::vector<uint8_t>& strikes,
	                           uint8_t bans, bool dsr, bool anyonePicks, bool alternateStages)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage = {};
		Detail::g_stage.active = true;
		Detail::g_stage.localPort = std::clamp(localPort, 0, 3);
		Detail::g_stage.bestOf = bestOf;
		Detail::g_stage.bans = bans;
		Detail::g_stage.dsr = dsr;
		Detail::g_stage.anyonePicks = anyonePicks;
		Detail::g_stage.alternateStages = alternateStages;
		if (!starters.empty())
		{
			Detail::g_stage.starters.clear();
			for (uint16_t s : starters)
				Detail::g_stage.starters.push_back(static_cast<uint8_t>(s & 0xFFu));
		}
		if (!counterpicks.empty())
		{
			Detail::g_stage.counterpicks.clear();
			for (uint16_t s : counterpicks)
				Detail::g_stage.counterpicks.push_back(static_cast<uint8_t>(s & 0xFFu));
		}
		if (anyonePicks)
			Detail::g_stage.strikePattern.clear();
		else
			Detail::g_stage.strikePattern = strikes;
		Detail::RebuildStageStepLocked();
	}

	void StageSetupEnd()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage = {};
	}

	bool StageSetupIsActive()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.active;
	}

	bool StageSetupSetDone()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.setDone;
	}

	bool StageSetupAct(uint8_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
			return false;
		const auto view = Detail::BuildStageViewLocked();
		if (!view.myTurn)
			return false;
		if (std::find(view.selectable.begin(), view.selectable.end(), stageId) == view.selectable.end())
			return false;
		Detail::g_stage.actions.push_back({ static_cast<uint8_t>(Detail::g_stage.currentActor), stageId });
		if (view.type == BrawlOnlineCore::StageStepType::Pick)
		{
			Detail::g_stage.decidedStage = stageId;
			return true;
		}
		Detail::g_stage.struck.push_back(stageId);
		if (Detail::g_stage.stepRemaining > 0u)
			--Detail::g_stage.stepRemaining;
		if (Detail::g_stage.stepRemaining == 0u)
		{
			++Detail::g_stage.stepIdx;
			Detail::RebuildStageStepLocked();
		}
		const auto after = Detail::BuildStageViewLocked();
		if (after.selectable.size() == 1u && Detail::g_stage.game == 1u)
			Detail::g_stage.decidedStage = after.selectable[0];
		return true;
	}

	bool StageSetupSyncRemoteAction(int actorSlot, uint8_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
			return false;
		if (!Detail::g_stage.anyonePicks && actorSlot != Detail::g_stage.currentActor)
			return false;
		const auto view = Detail::BuildStageViewLocked();
		if (std::find(view.selectable.begin(), view.selectable.end(), stageId) == view.selectable.end())
			return false;
		Detail::g_stage.actions.push_back({ static_cast<uint8_t>(actorSlot), stageId });
		if (view.type == BrawlOnlineCore::StageStepType::Pick)
		{
			Detail::g_stage.decidedStage = stageId;
			return true;
		}
		Detail::g_stage.struck.push_back(stageId);
		if (Detail::g_stage.stepRemaining > 0u)
			--Detail::g_stage.stepRemaining;
		if (Detail::g_stage.stepRemaining == 0u)
		{
			++Detail::g_stage.stepIdx;
			Detail::RebuildStageStepLocked();
		}
		const auto after = Detail::BuildStageViewLocked();
		if (after.selectable.size() == 1u && Detail::g_stage.game == 1u)
			Detail::g_stage.decidedStage = after.selectable[0];
		return true;
	}

	std::vector<uint8_t> StageSetupGetStruckStages()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.struck;
	}

	std::vector<BrawlOnlineCore::StageSetupAction> StageSetupGetActions()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.actions;
	}

	void StageSetupOnGameResult(uint8_t winnerPort, uint16_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StageSetupOnGameResultLocked(winnerPort, stageId);
	}

	void StageSetupOnGameNotCounted()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage.decidedStage = 0xFFFFu;
	}

	void StageSetupOnGameDesyncRestart(uint16_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage.decidedStage = stageId;
	}

	BrawlOnlineCore::StageSetupView StageSetupCurrent()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::BuildStageViewLocked();
	}

	// ---- Ranked ----
	void RankedOnSessionStart(const BrawlOnlineCore::MatchHandover&)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_rankedSetOver = false;
		Detail::g_rankedEndNotice.clear();
	}
	void RankedOnStageSelect() {}
	void RankedOnGameResult(const BrawlOnlineCore::ReportedGameResult&) {}
	void RankedOnPeerGone(bool) {}
	void RankedOnPingDeclined() {}
	void RankedOnSearch() {}
	void RankedOnCleanup()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_rankedSetOver = false;
		Detail::g_rankedEndNotice.clear();
	}
	bool RankedIsSetOver()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_rankedSetOver;
	}
	std::string RankedTakeEndNotice()
	{
		std::lock_guard lk(Detail::g_mtx);
		std::string s = std::move(Detail::g_rankedEndNotice);
		Detail::g_rankedEndNotice.clear();
		return s;
	}
	BrawlOnlineCore::RankedRankInfo GetRankedRankInfo() { return {}; }

	// ---- Chat & QuickChat ----
	bool ChatSend(const std::string& text)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (text.empty())
			return false;
		BrawlOnlineCore::ChatMessageView m{};
		m.id = Detail::g_nextChatMsgId++;
		m.kind = 1u;
		m.sender = Detail::g_userIdentity.effective_player_tag();
		m.text = text;
		Detail::g_chatLines.push_back(std::move(m));
		if (Detail::g_chatLines.size() > 32u)
			Detail::g_chatLines.erase(Detail::g_chatLines.begin());
		++Detail::g_chatSerial;
		return true;
	}

	BrawlOnlineCore::ChatViewSnapshot ChatGetView(uint64_t knownSerial, bool& changedOut)
	{
		std::lock_guard lk(Detail::g_mtx);
		changedOut = (Detail::g_chatSerial != knownSerial);
		BrawlOnlineCore::ChatViewSnapshot snap{};
		snap.active = Detail::g_room.inRoom;
		snap.isRoom = Detail::g_room.inRoom;
		snap.serial = Detail::g_chatSerial;
		snap.title = Detail::g_room.inRoom ? ("Room " + Detail::g_room.code) : "4Glory Chat";
		snap.recentLines = Detail::g_chatLines;
		return snap;
	}

	void ChatAddNotice(const std::string& text)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (text.empty())
			return;
		BrawlOnlineCore::ChatMessageView m{};
		m.id = Detail::g_nextChatMsgId++;
		m.kind = 2u;
		m.text = text;
		Detail::g_chatLines.push_back(std::move(m));
		if (Detail::g_chatLines.size() > 32u)
			Detail::g_chatLines.erase(Detail::g_chatLines.begin());
		++Detail::g_chatSerial;
	}

	void ChatLeaveMatchGroup()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_chatLines.clear();
		++Detail::g_chatSerial;
	}

	void QuickChatSetOnCss(bool onCss)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_qcOnCss = onCss;
	}

	void QuickChatSetDefaultPhrasesIfEmpty()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_qcPhrases.empty())
			return;
		Detail::g_qcPhrases = {
			"ggs", "one more", "brb", "good luck",
			"well played", "my b", "wait a sec", "last game",
			"nice!", "lol", "whoa", "oof",
			"ready!", "switch chars", "run it back", "thanks!"
		};
	}

	void QuickChatFilterPad(int, uint16_t*) {}

	BrawlOnlineCore::QuickChatView QuickChatTick(std::string& sentTextOut)
	{
		std::lock_guard lk(Detail::g_mtx);
		sentTextOut.clear();
		BrawlOnlineCore::QuickChatView v{};
		v.messages = Detail::g_qcPhrases;
		return v;
	}

	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		QuickChatSetDefaultPhrasesIfEmpty();
		std::string phrase;
		{
			std::lock_guard lk(Detail::g_mtx);
			const size_t idx = static_cast<size_t>(group) * 4u + static_cast<size_t>(dir);
			if (idx >= Detail::g_qcPhrases.size())
				return false;
			phrase = Detail::g_qcPhrases[idx];
		}
		sentTextOut = phrase;
		return ChatSend(phrase);
	}

	// ---- Persistent RecentCodes (direct-codes.json) ----
	void RecentCodesAdd(const std::string& uid, const std::string& code)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_onlineDir.empty())
			return;
		const std::string norm = smash4_online::persistence::normalize_connect_code(code);
		if (norm.empty())
			return;
		const std::string effUid = uid.empty() ? Detail::g_userIdentity.uid_str : uid;
		auto list = smash4_online::persistence::load_direct_codes(Detail::g_onlineDir, effUid);
		list.erase(std::remove(list.begin(), list.end(), norm), list.end());
		list.insert(list.begin(), norm);
		if (list.size() > 32u)
			list.resize(32u);
		(void)smash4_online::persistence::save_direct_codes(Detail::g_onlineDir, effUid, list);
	}

	std::vector<std::string> RecentCodesList(const std::string& uid)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_onlineDir.empty())
			return {};
		const std::string effUid = uid.empty() ? Detail::g_userIdentity.uid_str : uid;
		return smash4_online::persistence::load_direct_codes(Detail::g_onlineDir, effUid);
	}

	BrawlOnlineCore::RecentCodeSuggestion RecentCodesSuggest(const std::string& uid, const std::string& prefix,
	                                                         uint32_t index, uint8_t scroll)
	{
		BrawlOnlineCore::RecentCodeSuggestion out{};
		const auto all = RecentCodesList(uid);
		if (all.empty())
			return out;
		const std::string normPrefix = smash4_online::persistence::normalize_connect_code(prefix);
		std::vector<std::string> matches;
		for (const auto& c : all)
		{
			if (normPrefix.empty() || c.rfind(normPrefix, 0) == 0)
				matches.push_back(c);
		}
		if (matches.empty())
			return out;
		uint32_t idx = index % static_cast<uint32_t>(matches.size());
		if (scroll == 1u)
			idx = (idx + 1u) % static_cast<uint32_t>(matches.size());
		else if (scroll == 2u)
			idx = (idx == 0u) ? static_cast<uint32_t>(matches.size() - 1u) : (idx - 1u);
		else if (scroll == 3u)
			idx = 0u;
		out.found = true;
		out.index = idx;
		out.code = matches[idx];
		return out;
	}

	// ---- Spectate ----
	void SpectateBeginGame(const std::string&, uint32_t, bool) {}
	void SpectateEndGame() {}
	void SpectateAbortWatch() {}
	BrawlOnlineCore::SpectateStatus GetSpectateStatus() { return {}; }

	// ---- .sm4rep v2 Replay Recording & Playback ----
	bool ReplayBeginGame(const BrawlOnlineCore::ReplaySessionMeta& meta)
	{
		std::lock_guard lk(Detail::g_mtx);
		smash4_online::ReplayMatchMeta rm{};
		rm.format_version = smash4_online::kSm4RepVersionV2;
		rm.sim_version = smash4_online::kSm4RepSimVersion;
		rm.engine_version = smash4_online::kSm4RepEngineVersion;
		rm.mod_abi_version = smash4_online::kSm4RepModAbiVersion;
		rm.game_version = smash4_online::kSmash4GameVersionV304;
		rm.start_unix_ms = Detail::UnixNowMs();
		rm.manifest_sha256 = Detail::g_activeManifestSha256;
		rm.match_id_str = meta.matchId.substr(0u, 36u);
		rm.match_index = meta.gameNumber;
		rm.num_players = 2u;
		rm.local_slot = 0u;
		rm.netplay_mode = smash4_online::ReplayNetplayMode::kUnranked;

		if (!meta.setupJson.empty())
		{
			picojson::value sv;
			if (picojson::parse(sv, meta.setupJson).empty() && sv.is<picojson::object>())
			{
				const auto& o = sv.get<picojson::object>();
				auto num = [&](const char* k, double d) -> double {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<double>()) ? it->second.get<double>() : d;
				};
				auto bl = [&](const char* k, bool d) -> bool {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
				};
				smash4_online::MatchSetupPacket ms{};
				ms.mode = smash4_online::kMatchModeDirect;
				ms.stage_id = static_cast<uint16_t>(num("stageId", 1.0));
				ms.stage_form = static_cast<uint8_t>(num("stageForm", 0.0));
				ms.stock_count = static_cast<uint8_t>(std::clamp(num("stockCount", 2.0), 1.0, 99.0));
				ms.time_seconds = static_cast<uint16_t>(std::clamp(num("timeMinutes", 6.0), 0.0, 99.0) * 60.0);
				ms.ruleset_bits = smash4_online::kRuleSkipResults;
				if (bl("teamBattle", false))
				{
					ms.ruleset_bits |= smash4_online::kRuleTeamsOn;
					rm.flags |= smash4_online::kReplayFlagTeams;
				}
				if (bl("teamAttack", true))
					ms.ruleset_bits |= smash4_online::kRuleTeamAttack;
				if (bl("allowCustomMiiSize", false))
					ms.ruleset_bits |= smash4_online::kRuleCustomMiiSize;
				if (bl("customSpecialsEnabled", false))
					ms.ruleset_bits |= smash4_online::kRuleCustomsOn;
				const bool allowCustomMiiSize = (ms.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u;
				ms.match_index = meta.gameNumber;
				ms.set_game_number = static_cast<uint8_t>(std::clamp<uint32_t>(meta.gameNumber, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
				ms.mod_manifest_sha256 = Detail::g_activeManifestSha256;
				uint64_t parsedSeed = 0ull;
				if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
					parsedSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
				ms.session_seed = (parsedSeed != 0ull) ? parsedSeed : (rm.start_unix_ms != 0ull ? rm.start_unix_ms : 1ull);
				ms.match_seed = smash4_online::derive_match_seed_v1(ms.session_seed, ms.match_index);
				rm.stage_id = ms.stage_id;
				rm.session_seed = ms.session_seed;
				rm.match_seed = (parsedSeed != 0ull) ? parsedSeed : ms.match_seed;

				uint8_t activeMask = 0u;
				if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
				{
					for (const auto& pv : it->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						auto pnum = [&](const char* k, double d) -> double {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<double>()) ? pit->second.get<double>() : d;
						};
						auto pbl = [&](const char* k, bool d) -> bool {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
						};
						const int slot = static_cast<int>(pnum("slot", -1.0));
						if (slot < 0 || slot >= 4 || !pbl("active", false))
							continue;
						activeMask |= static_cast<uint8_t>(1u << slot);
						smash4_online::MatchPlayerSetup mp{};
						mp.slot = static_cast<uint8_t>(slot);
						mp.pad_type = smash4_online::PadType::kGcc;
						mp.fighter_id = static_cast<uint16_t>(pnum("fighterId", 4.0));
						mp.costume_id = static_cast<uint8_t>(pnum("costumeId", 0.0));
						mp.team_id = bl("teamBattle", false)
							? static_cast<uint8_t>(pnum("teamId", 0.0))
							: smash4_online::kMatchTeamNone;
						if (pbl("hasKeyConfig", false))
						{
							if (auto pit = po.find("keyConfig"); pit != po.end() && pit->second.is<std::string>())
							{
								mp.has_s4cp = true;
								Detail::HexToBytesLoose(pit->second.get<std::string>(), mp.key_config.data(), mp.key_config.size());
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
						if (auto pit = po.find("nametag"); pit != po.end() && pit->second.is<std::string>())
							rpm.display_name = pit->second.get<std::string>();
						rm.players.push_back(std::move(rpm));

						if (auto mit = po.find("mii"); mit != po.end() && mit->second.is<picojson::object>())
						{
							const auto& mo = mit->second.get<picojson::object>();
							auto mnum = [&](const char* k, double d) -> double {
								auto it2 = mo.find(k);
								return (it2 != mo.end() && it2->second.is<double>()) ? it2->second.get<double>() : d;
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
									if (smash4_online::sanitize_custom_mii_sync_record(sme.record, allowCustomMiiSize))
										rm.mii_entries.push_back(std::move(sme));
								}
							}
						}
					}
				}
				if (ms.players.size() >= 2u)
				{
					std::sort(ms.players.begin(), ms.players.end(), [](const auto& a, const auto& b) {
						return a.slot < b.slot;
					});
					ms.active_player_mask = activeMask;
					rm.num_players = static_cast<uint8_t>(std::clamp<size_t>(ms.players.size(), 2u, static_cast<size_t>(wiiunet::kMaxPlayers)));
					rm.has_match_setup = true;
					rm.match_setup = std::move(ms);
				}
			}
		}

		Detail::g_replayRecorder.begin(rm);
		Detail::g_replayRecording = true;
		Detail::g_replayFramesRecorded = 0u;
		Detail::g_replayMatchId = meta.matchId.empty() ? "smash4" : meta.matchId;
		Detail::g_replayGameNum = meta.gameNumber;
		return true;
	}

	void ReplayRecordFrame(const BrawlOnlineCore::ReplayFrameRecord& rec)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_replayRecording || !Detail::g_replayRecorder.active())
			return;
		std::array<wiiunet::smash4::Smash4Pad, 4> pads{};
		for (size_t s = 0; s < 4u; ++s)
		{
			if ((rec.portsMask & (1u << s)) == 0u)
				continue;
			const auto& raw = rec.padSlots[s];
			if (raw[0] == 'S')
			{
				if (raw[1] != 0u)
				{
					uint16_t gcButtons = 0u;
					std::memcpy(&gcButtons, raw.data() + 2, sizeof(gcButtons));
					pads[s].buttons = static_cast<uint16_t>(gcButtons & 0x0FFFu);
					pads[s].sx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[4]) - 128, -127, 127));
					pads[s].sy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[5]) - 128, -127, 127));
					pads[s].cx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[6]) - 128, -127, 127));
					pads[s].cy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[7]) - 128, -127, 127));
					pads[s].tl = raw[8];
					pads[s].tr = raw[9];
				}
				else
				{
					uint32_t vpButtons = 0u;
					float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
					std::memcpy(&vpButtons, raw.data() + 2, sizeof(vpButtons));
					std::memcpy(&lx, raw.data() + 6, sizeof(float));
					std::memcpy(&ly, raw.data() + 10, sizeof(float));
					std::memcpy(&rx, raw.data() + 14, sizeof(float));
					std::memcpy(&ry, raw.data() + 18, sizeof(float));
					std::memcpy(&tl, raw.data() + 22, sizeof(float));
					std::memcpy(&tr, raw.data() + 26, sizeof(float));
					pads[s].buttons = Detail::MapVpadButtonsToSmash4Hpad(vpButtons);
					pads[s].sx = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(lx, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
						-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
					pads[s].sy = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(ly, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
						-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
					pads[s].cx = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(rx, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
						-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
					pads[s].cy = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(ry, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
						-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
					pads[s].tl = static_cast<uint8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(tl, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
						0, wiiunet::smash4::kTriggerMax));
					pads[s].tr = static_cast<uint8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(tr, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
						0, wiiunet::smash4::kTriggerMax));
				}
			}
		}
		if (Detail::g_replayRecorder.on_confirmed_replay_frame(static_cast<int32_t>(rec.frame), pads, 0ull, rec.checksum))
			++Detail::g_replayFramesRecorded;
	}

	void ReplayEndGame(const std::string& /*endgJson*/, uint32_t lastFrame)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_replayRecording)
			return;
		Detail::g_replayRecording = false;
		if (Detail::g_onlineDir.empty() || Detail::g_replayFramesRecorded == 0u)
		{
			Detail::g_replayRecorder.reset();
			return;
		}
		smash4_online::ReplayEndSummary summary{};
		summary.final_frame = lastFrame;
		summary.end_flags = smash4_online::kReplayEndFlagCompleted;

		std::vector<uint8_t> bytes;
		std::string err;
		if (!Detail::g_replayRecorder.serialize(summary, bytes, &err))
		{
			Detail::g_replayRecorder.reset();
			return;
		}
		Detail::g_replayRecorder.reset();

		const std::time_t tt = std::time(nullptr);
		std::tm tmBuf{};
#if defined(_WIN32)
		localtime_s(&tmBuf, &tt);
#else
		localtime_r(&tt, &tmBuf);
#endif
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

		const std::filesystem::path dir = Detail::g_onlineDir / "replays" / monthDir;
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		const std::string fileName = safeMatch + "_g" + std::to_string(Detail::g_replayGameNum) + "_" +
			std::to_string(static_cast<long long>(tt)) + ".sm4rep";
		const std::filesystem::path finalPath = dir / fileName;
		std::ofstream out(finalPath, std::ios::out | std::ios::binary | std::ios::trunc);
		if (out.is_open())
		{
			out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
			out.flush();
			if (out.good())
				Detail::g_lastReplayPath = finalPath.string();
		}
	}

	bool ReplayLoadForPlayback(const std::string& path, BrawlOnlineCore::LoadedReplay& out, std::string& errOut)
	{
		std::ifstream f(path, std::ios::in | std::ios::binary);
		if (!f.is_open())
		{
			errOut = "failed to open replay file";
			return false;
		}
		std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		smash4_online::ParsedSm4Rep parsed{};
		if (!smash4_online::parse_sm4rep_bytes(bytes.data(), bytes.size(), parsed, &errOut))
			return false;
		out = {};
		out.path = path;
		const uint8_t numPlayers = std::clamp<uint8_t>(parsed.meta.num_players, 1u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
		out.portsMask = parsed.meta.has_match_setup && parsed.meta.match_setup.active_player_mask != 0u
			? static_cast<uint8_t>(parsed.meta.match_setup.active_player_mask)
			: static_cast<uint8_t>((1u << numPlayers) - 1u);

		{
			picojson::object o;
			const uint16_t stageId = parsed.meta.has_match_setup
				? parsed.meta.match_setup.stage_id
				: ((parsed.meta.stage_id != smash4_online::kReplayUnknownStage) ? parsed.meta.stage_id : 1u);
			const uint8_t stageForm = parsed.meta.has_match_setup ? parsed.meta.match_setup.stage_form : 0u;
			const uint8_t stockCount = parsed.meta.has_match_setup ? parsed.meta.match_setup.stock_count : 2u;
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
			o["stockCount"] = picojson::value(static_cast<double>(stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(timeMinutes));
			o["teamBattle"] = picojson::value(teamBattle);
			o["teamAttack"] = picojson::value(teamAttack);
			o["allowCustomMiiSize"] = picojson::value(allowCustomMiiSize);
			o["customSpecialsEnabled"] = picojson::value(customSpecialsEnabled);
			o["gcSlotMask"] = picojson::value(static_cast<double>(out.portsMask));
			o["matchSeed"] = picojson::value(std::to_string(matchSeed));

			picojson::array parr;
			const uint8_t slotLimit = (numPlayers > 4u) ? static_cast<uint8_t>(wiiunet::kMaxPlayers) : 4u;
			for (uint8_t s = 0; s < slotLimit; ++s)
			{
				const bool active = ((out.portsMask & (1u << s)) != 0u);
				uint16_t fighterId = active ? 4u : 0xFFu;
				uint8_t costumeId = 0u;
				uint8_t teamId = 0u;
				bool isCpu = false;
				std::string nametag;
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
							break;
						}
					}
				}
				if (s < parsed.meta.players.size())
				{
					const auto& rpm = parsed.meta.players[s];
					if (fighterId == 4u && rpm.fighter_id != smash4_online::kReplayUnknownFighter)
						fighterId = rpm.fighter_id;
					if (costumeId == 0u && rpm.costume_id != smash4_online::kReplayUnknownCostume)
						costumeId = rpm.costume_id;
					if (rpm.team_id != smash4_online::kReplayNoTeam)
						teamId = rpm.team_id;
					isCpu = ((rpm.player_flags & smash4_online::kReplayPlayerFlagCpu) != 0u);
					nametag = rpm.display_name;
				}

				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["active"] = picojson::value(active);
				po["isCpu"] = picojson::value(isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(costumeId));
				po["teamId"] = picojson::value(static_cast<double>(teamId));
				po["cpuLevel"] = picojson::value(0.0);
				po["padSlot"] = picojson::value(active ? static_cast<double>(9 + s) : -1.0);
				po["nametag"] = picojson::value(nametag);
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

		out.frames.reserve(parsed.frames.size());
		for (const auto& fr : parsed.frames)
		{
			BrawlOnlineCore::ReplayFrameRecord dst{};
			dst.frame = static_cast<uint32_t>(std::max<int32_t>(0, fr.frame_index));
			dst.portsMask = out.portsMask;
			dst.checksum = fr.gameplay_crc32;
			for (size_t s = 0; s < 4u && s < parsed.meta.num_players; ++s)
			{
				const auto& pad = fr.slots[s].pad;
				dst.padSlots[s][0] = static_cast<uint8_t>('S');
				dst.padSlots[s][1] = 1u;
				const uint16_t btns = pad.buttons;
				std::memcpy(dst.padSlots[s].data() + 2, &btns, sizeof(btns));
				dst.padSlots[s][4] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sx), 0, 255));
				dst.padSlots[s][5] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sy), 0, 255));
				dst.padSlots[s][6] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cx), 0, 255));
				dst.padSlots[s][7] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cy), 0, 255));
				dst.padSlots[s][8] = pad.tl;
				dst.padSlots[s][9] = pad.tr;
			}
			out.frames.push_back(std::move(dst));
		}
		return true;
	}

	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks)
	{
		std::lock_guard lk(Detail::g_mtx);
		recording = Detail::g_replayRecording;
		lastPath = Detail::g_lastReplayPath;
		framesRecorded = Detail::g_replayFramesRecorded;
		spectateChunks = 0u;
	}
} // namespace ForGloryOnline::CoreBackend
