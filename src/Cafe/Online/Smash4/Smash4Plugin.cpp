#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Rollback/Rollback.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

#include <fmt/format.h>
#include <picojson.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Smash4Online
{
	namespace Detail
	{
		bool HasActiveChatFast() noexcept;
		bool WantsOverlayRenderFast() noexcept;
		void EmitPostMatchTelemetryOnce(bool preMatchTimedOut = false) noexcept;
	}

	namespace
	{
		bool HasExistingSdAlbumDatabase()
		{
			std::error_code ec;
			const auto appDir = ActiveSettings::GetUserDataPath("sdcard/") / "private" / "Nintendo Wii U" / "app";
			for (const char* regionDir : { "AXFE", "AXFJ", "AXFP" })
			{
				ec.clear();
				if (std::filesystem::is_regular_file(appDir / regionDir / "AXxx_Album.dat", ec) && !ec)
					return true;
			}
			return false;
		}

		bool IsTrackedSaveDataPath(std::string_view sv)
		{
			constexpr std::string_view kName = "system_data.bin";
			return sv.size() >= kName.size() && sv.substr(sv.size() - kName.size()) == kName &&
			       (sv.size() == kName.size() || sv[sv.size() - kName.size() - 1] == '/' || sv[sv.size() - kName.size() - 1] == '\\');
		}

		std::string GetStrArg(const picojson::object& o, const char* key, const std::string& def = {})
		{
			auto it = o.find(key);
			if (it != o.end() && it->second.is<std::string>())
				return it->second.get<std::string>();
			return def;
		}

		double GetNumArg(const picojson::object& o, const char* key, double def = 0.0)
		{
			auto it = o.find(key);
			if (it != o.end() && it->second.is<double>())
				return it->second.get<double>();
			return def;
		}

		bool GetBoolArg(const picojson::object& o, const char* key, bool def = false)
		{
			auto it = o.find(key);
			if (it != o.end() && it->second.is<bool>())
				return it->second.get<bool>();
			return def;
		}

		OnlinePlugin::HarnessResult DispatchHarnessCommand(
			const std::string& cmd, const picojson::object& args,
			picojson::object& res, std::string& errOut)
		{
			if (cmd == "smash4_status")
			{
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_launch_match")
			{
				MatchSetup s{};
				s.stageId = static_cast<uint8_t>(GetNumArg(args, "stage_id", 1.0));
				s.stageForm = static_cast<uint8_t>(GetNumArg(args, "stage_form", 0.0));
				s.stockCount = static_cast<uint8_t>(GetNumArg(args, "stock_count", 2.0));
				s.timeMinutes = static_cast<uint8_t>(GetNumArg(args, "time_minutes", 6.0));
				s.saltyRunback = GetBoolArg(args, "salty_runback", false);
				s.autoSkipResults = GetBoolArg(args, "auto_skip_results", true);
				s.teamBattle = GetBoolArg(args, "team_battle", false);
				s.rankedMode = GetBoolArg(args, "ranked", false);
				s.startNetSession = GetBoolArg(args, "net", false);
				const std::string seedStr = GetStrArg(args, "seed", "");
				if (!seedStr.empty())
					s.matchSeed = std::strtoull(seedStr.c_str(), nullptr, 0);

				bool anyPlayer = false;
				static constexpr std::array<uint8_t, 4> kDefaultHarnessFighters = { 4u, 12u, 5u, 11u }; // Mario, Luigi, Donkey Kong, Samus
				if (auto it = args.find("players"); it != args.end() && it->second.is<picojson::array>())
				{
					const auto& arr = it->second.get<picojson::array>();
					for (size_t i = 0; i < arr.size() && i < 8; ++i)
					{
						if (!arr[i].is<picojson::object>())
							continue;
						const auto& po = arr[i].get<picojson::object>();
						auto& dst = s.players[i];
						dst.active = true;
						dst.isCpu = GetBoolArg(po, "is_cpu", false);
						const double defFid = static_cast<double>(kDefaultHarnessFighters[i % kDefaultHarnessFighters.size()]);
						dst.fighterId = static_cast<uint8_t>(GetNumArg(po, "fighter_id", defFid));
						dst.costumeId = static_cast<uint8_t>(GetNumArg(po, "costume_id", 0.0));
						dst.teamId = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(po, "team_id", static_cast<double>(i & 1u))), 0, 3));
						dst.padSlot = static_cast<int8_t>(GetNumArg(po, "pad_slot", dst.isCpu ? -1.0 : static_cast<double>(i)));
						dst.nametag = GetStrArg(po, "nametag", "");
						dst.displayName = GetStrArg(po, "display_name", "");
						dst.connectCode = GetStrArg(po, "connect_code", "");
						anyPlayer = true;
					}
				}
				if (!anyPlayer)
				{
					s.players[0].active = true;
					s.players[0].fighterId = 4u;
					s.players[0].padSlot = 0;
					s.players[0].displayName = "P1";
					s.players[1].active = true;
					s.players[1].fighterId = 12u;
					s.players[1].padSlot = 1;
					s.players[1].displayName = "P2";
				}
				if (!RequestMatchLaunch(s))
				{
					errOut = "smash4_launch_match failed (gameplay rollback not eligible or BaseSnapshot not captured yet)";
					return OnlinePlugin::HarnessResult::Error;
				}
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_return_css")
			{
				RequestReturnToCss();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_trigger_lras")
			{
				TriggerLras();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_inject_match_handover")
			{
				BrawlOnlineCore::MatchHandover ho{};
				ho.matchId = GetStrArg(args, "match_id", "e2e-match");
				const std::string modeStr = GetStrArg(args, "mode", "ranked");
				if (modeStr == "ranked") ho.mode = BrawlOnlineCore::SearchMode::Ranked;
				else if (modeStr == "unranked") ho.mode = BrawlOnlineCore::SearchMode::Unranked;
				else if (modeStr == "room" || modeStr == "teams") ho.mode = BrawlOnlineCore::SearchMode::Teams;
				else ho.mode = BrawlOnlineCore::SearchMode::Direct;
				ho.localSlot = std::clamp(static_cast<int>(GetNumArg(args, "local_slot", 0.0)), 0, 3);
				ho.isHost = (ho.localSlot == 0);
				ho.localPort = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(args, "local_port", 29100.0)), 1, 65535));
				const bool skipStageStrike = GetBoolArg(args, "skip_stage_strike", false);
				const bool enableCharPick = GetBoolArg(args, "char_pick", false);
				const bool skipPingCheck = GetBoolArg(args, "skip_ping_check", false);

				if (auto it = args.find("starters"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) ho.starters.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				if (ho.starters.empty())
					ho.starters = { 1u, 2u, 20u, 29u, 30u };

				if (auto it = args.find("counterpicks"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) ho.stages.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				if (ho.stages.empty())
					ho.stages = ho.starters;

				if (auto it = args.find("players"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& pv : it->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						BrawlOnlineCore::MatchedPlayer mp{};
						mp.slot = std::clamp(static_cast<int>(GetNumArg(po, "slot", 0.0)), 0, 3);
						mp.isLocal = GetBoolArg(po, "is_local", mp.slot == ho.localSlot);
						mp.isBot = GetBoolArg(po, "is_bot", false);
						mp.endpointIp = GetStrArg(po, "host", "127.0.0.1");
						mp.endpointPort = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(po, "port", 0.0)), 0, 65535));
						mp.endpointIp6 = GetStrArg(po, "host6", "");
						mp.endpointPort6 = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(po, "port6", 0.0)), 0, 65535));
						mp.displayName = GetStrArg(po, "name", fmt::format("P{}", mp.slot + 1));
						mp.connectCode = GetStrArg(po, "code", fmt::format("E2E#{}", mp.slot + 1));
						ho.players.push_back(std::move(mp));
					}
				}
				if (ho.players.size() < 2)
				{
					errOut = "smash4_inject_match_handover requires at least 2 players";
					return OnlinePlugin::HarnessResult::Error;
				}
				InjectTestHandover(ho, skipStageStrike, enableCharPick, skipPingCheck);
				res["injected"] = picojson::value(true);
				res["match_id"] = picojson::value(ho.matchId);
				res["skip_stage_strike"] = picojson::value(skipStageStrike);
				res["char_pick"] = picojson::value(enableCharPick);
				res["skip_ping_check"] = picojson::value(skipPingCheck);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_mm_search")
			{
				const std::string modeStr = GetStrArg(args, "mode", "unranked");
				const std::string code = GetStrArg(args, "code", "");
				BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
				if (modeStr == "ranked") mode = BrawlOnlineCore::SearchMode::Ranked;
				else if (modeStr == "direct") mode = BrawlOnlineCore::SearchMode::Direct;
				else if (modeStr == "teams") mode = BrawlOnlineCore::SearchMode::Teams;
				else if (modeStr == "party") mode = BrawlOnlineCore::SearchMode::Party;
				else if (modeStr == "twos") mode = BrawlOnlineCore::SearchMode::Twos;
				if (!StartMatchmaking(mode, code))
				{
					errOut = "smash4_mm_search failed (not logged in or brawl_online_core unavailable)";
					return OnlinePlugin::HarnessResult::Error;
				}
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_mm_cancel")
			{
				CancelMatchmaking();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_mm_init")
			{
				EnsureOnlineCoreInit();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_create")
			{
				const bool isPublic = GetBoolArg(args, "public", true);
				const bool teams = GetBoolArg(args, "teams", false);
				res["ok_op"] = picojson::value(RoomCreate(isPublic, teams));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_join")
			{
				const std::string code = GetStrArg(args, "code", "");
				res["ok_op"] = picojson::value(RoomJoin(code));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_leave")
			{
				res["ok_op"] = picojson::value(RoomLeave());
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_ready")
			{
				RoomSetReady(GetBoolArg(args, "ready", true));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_set_rules")
			{
				// Preserve current room ruleset metadata & stage pools (e.g. rulesetCode, starters,
				// counterpicks, strikes) while overriding the fields passed in args so host poll
				// never sees an empty rulesetCode mismatch and reverts stageChoice to 0.
				RoomRulesConfig cfg = GetOverlayHudState().roomRules;
				cfg.style = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "style", static_cast<double>(cfg.style))), 0, 2));
				cfg.stocks = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "stocks", static_cast<double>(cfg.stocks))), 1, 99));
				cfg.timeMinutes = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "time_minutes", static_cast<double>(cfg.timeMinutes))), 0, 99));
				cfg.damageRatio = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "damage_ratio", static_cast<double>(cfg.damageRatio))), 5, 20));
				cfg.teamAttack = GetBoolArg(args, "team_attack", cfg.teamAttack);
				cfg.pauseNormal = GetBoolArg(args, "pause_normal", cfg.pauseNormal);
				cfg.scoreDisplay = GetBoolArg(args, "score_display", cfg.scoreDisplay);
				cfg.damageGauge = GetBoolArg(args, "damage_gauge", cfg.damageGauge);
				cfg.itemFrequency = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "item_frequency", static_cast<double>(cfg.itemFrequency))), 0, 3));
				cfg.hazards = GetBoolArg(args, "hazards", cfg.hazards);
				cfg.stockControl = GetBoolArg(args, "stock_control", cfg.stockControl);
				cfg.customFighters = GetBoolArg(args, "custom_fighters", cfg.customFighters);
				cfg.bestOf = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "best_of", static_cast<double>(cfg.bestOf))), 1, 7));
				cfg.stageChoice = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "stage_choice", static_cast<double>(cfg.stageChoice))), 0, 4));
				cfg.bans = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "bans", static_cast<double>(cfg.bans))), 0, 3));
				cfg.dsr = GetBoolArg(args, "dsr", cfg.dsr);
				cfg.alternateStages = GetBoolArg(args, "alternate_stages", cfg.alternateStages);
				SetRoomRules(cfg);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_bar_click")
			{
				const int idx = std::clamp(static_cast<int>(GetNumArg(args, "idx", 0.0)), 0, 3);
				TriggerRoomBarButton(idx);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_stage_toggle")
			{
				const uint16_t stageId = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(args, "stage_id", 1.0)), 0, 65535));
				ToggleStageSwitchEntry(stageId);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_stage_cursor")
			{
				const int idx = static_cast<int>(GetNumArg(args, "idx", 0.0));
				SetStageSwitchCursor(idx);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_ruleset_select")
			{
				const int idx = static_cast<int>(GetNumArg(args, "idx", 0.0));
				SelectRulesetByIndex(idx);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_set_action")
			{
				const bool resume = GetBoolArg(args, "resume", false);
				TriggerRoomSetAction(resume);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_keypad_accept_suggestion")
			{
				AcceptKeypadSuggestion();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_keypad_cycle_suggestion")
			{
				const int delta = static_cast<int>(GetNumArg(args, "delta", 1.0));
				CycleKeypadSuggestion(delta);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_rules_tab")
			{
				const int tab = static_cast<int>(GetNumArg(args, "tab", 0.0));
				SetRoomRulesTab(tab);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_rules_cycle")
			{
				const int row = static_cast<int>(GetNumArg(args, "row", 0.0));
				const int delta = static_cast<int>(GetNumArg(args, "delta", 1.0));
				CycleRoomRuleRow(row, delta);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_code_prompt_open")
			{
				const std::string kindStr = GetStrArg(args, "kind", "");
				CodePromptKind kind = CodePromptKind::None;
				if (kindStr == "with_friends") kind = CodePromptKind::WithFriendsMenu;
				else if (kindStr == "direct") kind = CodePromptKind::DirectConnectCode;
				else if (kindStr == "join_room") kind = CodePromptKind::JoinRoomCode;
				else if (kindStr == "rules") kind = CodePromptKind::RoomRulesModal;
				else if (kindStr == "ping") kind = CodePromptKind::RankedPingPopup;
				else if (kindStr == "ruleset_code") kind = CodePromptKind::RulesetCode;
				else
				{
					errOut = fmt::format("unknown code prompt kind '{}'", kindStr);
					return OnlinePlugin::HarnessResult::Error;
				}
				OpenCodePrompt(kind);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_slot")
			{
				const int slot = static_cast<int>(GetNumArg(args, "slot", 2));
				const bool open = GetBoolArg(args, "open", true);
				res["ok_op"] = picojson::value(RoomSetSlot(slot, open));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_visibility")
			{
				const int vis = static_cast<int>(GetNumArg(args, "visibility", 0));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetVisibility(
					static_cast<BrawlOnlineCore::RoomVisibility>(std::clamp(vis, 0, 3))));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_teams_mode")
			{
				const int mode = static_cast<int>(GetNumArg(args, "mode", 0));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetTeamsMode(
					static_cast<BrawlOnlineCore::RoomTeamsMode>(std::clamp(mode, 0, 4))));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_team_color")
			{
				const uint8_t team = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "team", 0)), 0, 2));
				res["ok_op"] = picojson::value(RoomSetTeamColor(team));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_sit_out")
			{
				const int slot = static_cast<int>(GetNumArg(args, "slot", 0));
				const bool sit = GetBoolArg(args, "sit_out", true);
				res["ok_op"] = picojson::value(RoomSetSitOut(slot, sit));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_watch_start")
			{
				res["ok_op"] = picojson::value(StartRoomWatch());
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_watch_stop")
			{
				StopRoomWatch();
				res["ok_op"] = picojson::value(true);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_with_friends_choose")
			{
				const int opt = static_cast<int>(GetNumArg(args, "option", 1));
				ChooseWithFriendsOption(opt);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_code_prompt_submit")
			{
				SubmitCodePrompt(GetStrArg(args, "code", ""));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_code_prompt_cancel")
			{
				CancelCodePrompt();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_stage_begin")
			{
				const int localPort = static_cast<int>(GetNumArg(args, "local_port", 0));
				const bool enterSss = GetBoolArg(args, "enter_sss", true);
				const bool ranked = GetBoolArg(args, "ranked", true);
				const bool anyonePicks = GetBoolArg(args, "anyone_picks", false);
				const bool teamBattle = GetBoolArg(args, "team_battle", false);
				std::vector<uint16_t> starters;
				std::vector<uint16_t> counterpicks;
				if (auto it = args.find("starters"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) starters.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				if (auto it = args.find("counterpicks"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) counterpicks.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				StageSetupBegin(localPort, starters, counterpicks, enterSss, ranked, anyonePicks, teamBattle);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_stage_act")
			{
				const uint8_t stageId = static_cast<uint8_t>(GetNumArg(args, "stage_id", 1));
				res["accepted"] = picojson::value(StageSetupAct(stageId));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_stage_end")
			{
				StageSetupEnd();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_quickchat_send")
			{
				const uint8_t group = static_cast<uint8_t>(GetNumArg(args, "group", 0));
				const uint8_t dir = static_cast<uint8_t>(GetNumArg(args, "dir", 0));
				std::string sentText;
				res["sent"] = picojson::value(SendQuickChat(group, dir, sentText));
				res["text"] = picojson::value(sentText);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_spectate_abort")
			{
				AbortSpectate();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_mock_room_state")
			{
				BrawlOnlineCore::RoomSnapshot snap{};
				snap.inRoom = GetBoolArg(args, "in_room", true);
				snap.joining = GetBoolArg(args, "joining", false);
				snap.isHost = GetBoolArg(args, "is_host", true);
				snap.code = GetStrArg(args, "code", "KFQB");
				snap.visibility = static_cast<BrawlOnlineCore::RoomVisibility>(std::clamp(static_cast<int>(GetNumArg(args, "visibility", 0)), 0, 3));
				snap.teamsMode = static_cast<BrawlOnlineCore::RoomTeamsMode>(std::clamp(static_cast<int>(GetNumArg(args, "teams_mode", 0)), 0, 4));
				snap.isPublic = (snap.visibility == BrawlOnlineCore::RoomVisibility::Public);
				snap.friendsOnly = (snap.visibility == BrawlOnlineCore::RoomVisibility::Friends);
				snap.inviteOnly = (snap.visibility == BrawlOnlineCore::RoomVisibility::Invite);
				snap.teams = (snap.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				snap.teamColors = (snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
				                   snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
				snap.randomTeams = (snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams ||
				                    snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::RainbowRandom);
				snap.localSlot = static_cast<int>(GetNumArg(args, "local_slot", 0));
				snap.hostSlot = static_cast<int>(GetNumArg(args, "host_slot", 0));
				snap.gameNumber = static_cast<uint32_t>(std::max(1.0, GetNumArg(args, "game_number", 1.0)));
				snap.roomStatus = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "room_status", 0)), 0, 3));
				snap.statusText = GetStrArg(args, "status_text", "");
				const bool hasExplicitMaxP = (args.find("max_players") != args.end());
				const uint8_t explicitMaxP = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "max_players", 4)), 2, 8));
				snap.maxPlayers = explicitMaxP;
				snap.slots.resize(4);
				if (auto it = args.find("slots"); it != args.end() && it->second.is<picojson::array>())
				{
					const auto& arr = it->second.get<picojson::array>();
					uint8_t openCnt = 0u;
					for (size_t i = 0; i < arr.size() && i < 4; ++i)
					{
						if (!arr[i].is<picojson::object>())
							continue;
						const auto& so = arr[i].get<picojson::object>();
						auto& dst = snap.slots[i];
						dst.open = GetBoolArg(so, "open", !hasExplicitMaxP || i < static_cast<size_t>(explicitMaxP));
						if (hasExplicitMaxP && i >= static_cast<size_t>(explicitMaxP))
							dst.open = false;
						if (dst.open) ++openCnt;
						dst.host = GetBoolArg(so, "host", i == static_cast<size_t>(snap.hostSlot));
						dst.occupied = GetBoolArg(so, "occupied", false);
						dst.ready = GetBoolArg(so, "ready", false);
						dst.sittingOut = GetBoolArg(so, "sitting_out", false);
						dst.watching = GetBoolArg(so, "watching", false);
						dst.inGame = GetBoolArg(so, "in_game", false);
						dst.team = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(so, "team", 0)), 0, 2));
						dst.fighterId = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(so, "fighter_id", 255)), 0, 255));
						dst.costumeId = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(so, "costume_id", 0)), 0, 254));
						dst.wins = static_cast<uint16_t>(std::max(0.0, GetNumArg(so, "wins", 0.0)));
						dst.name = GetStrArg(so, "name", "");
						dst.code = GetStrArg(so, "code", "");
					}
					if (!hasExplicitMaxP)
						snap.maxPlayers = std::clamp<uint8_t>(openCnt, 2u, 4u);
				}
				else
				{
					for (size_t i = 0; i < 4; ++i)
						snap.slots[i].open = (i < static_cast<size_t>(explicitMaxP));
				}
				SetMockRoomState(snap);
				res["mock_room_active"] = picojson::value(true);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_clear_mock_room")
			{
				ClearMockRoomState();
				res["mock_room_active"] = picojson::value(false);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_set_input_delay")
			{
				const int delay = std::clamp(static_cast<int>(GetNumArg(args, "delay", 2.0)), 0, 9);
				SetLocalInputDelay(delay);
				res["input_delay"] = picojson::value(static_cast<double>(Rollback::GetEffectiveInputDelay()));
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_set_test_keyconfig")
			{
				const bool enabled = GetBoolArg(args, "enabled", true);
				std::array<uint8_t, 60> kc{};
				if (auto it = args.find("bytes"); it != args.end() && it->second.is<picojson::array>())
				{
					const auto& arr = it->second.get<picojson::array>();
					for (size_t i = 0; i < arr.size() && i < kc.size(); ++i)
						if (arr[i].is<double>())
							kc[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(arr[i].get<double>()), 0, 255));
				}
				else
				{
					const uint32_t seed = static_cast<uint32_t>(std::max(1.0, GetNumArg(args, "seed", 1.0)));
					for (size_t i = 0; i < kc.size(); ++i)
						kc[i] = static_cast<uint8_t>((seed * 31u + static_cast<uint32_t>(i) * 17u) & 0xFFu);
				}
				SetTestKeyConfig(enabled, kc);
				res["enabled"] = picojson::value(enabled);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_set_ping_threshold_ms")
			{
				const uint32_t ms = static_cast<uint32_t>(std::max(0.0, GetNumArg(args, "ms", 180.0)));
				SetPingCheckThresholdMs(ms);
				res["threshold_ms"] = picojson::value(static_cast<double>(ms));
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_trigger_test_desync")
			{
				const bool enabled = GetBoolArg(args, "enabled", true);
				TriggerTestDesync(enabled);
				res["triggered"] = picojson::value(enabled);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_chat_send")
			{
				const std::string text = GetStrArg(args, "text", "");
				const bool ok = SendChatText(text);
				res["sent"] = picojson::value(ok);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_chat_open")
			{
				const bool open = GetBoolArg(args, "open", true);
				SetChatForceOpen(open);
				res["open"] = picojson::value(open);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_chat_inject_peer")
			{
				const std::string sender = GetStrArg(args, "sender", "Opponent");
				const std::string code = GetStrArg(args, "code", "");
				const std::string text = GetStrArg(args, "text", "");
				const int color = static_cast<int>(GetNumArg(args, "color", 1.0));
				const bool ok = InjectPeerChatMessage(sender, code, text, color);
				res["injected"] = picojson::value(ok);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_play_replay")
			{
				const std::string path = GetStrArg(args, "path", "");
				std::string err;
				if (!StartReplayPlayback(path, err))
				{
					errOut = err.empty() ? "smash4_play_replay failed" : err;
					return OnlinePlugin::HarnessResult::Error;
				}
				res["started"] = picojson::value(true);
				res["path"] = picojson::value(path);
				return OnlinePlugin::HarnessResult::Ok;
			}

			return OnlinePlugin::HarnessResult::Unhandled;
		}

		class Smash4PluginImpl final : public OnlinePlugin::IPlugin
		{
		public:
			void OnTitleLoaded() override { Smash4Online::OnTitleLoaded(); }
			void OnFrameBoundary(int32_t& coreIndex) override { Smash4Online::OnFrameBoundary(coreIndex); }
			void PrepareShutdownBeforeTitleStop() override { Smash4Online::PrepareShutdownBeforeTitleStop(); }
			void Shutdown() override { Smash4Online::Shutdown(); }

			bool IsGameplayRollbackEnabled() const override { return Smash4Online::IsGameplayRollbackEnabled(); }
			bool IsGameplayRollbackEligible() const override { return Smash4Online::IsGameplayRollbackEligible(); }
			bool IsMatchActiveForSlot(uint8_t slotBit) const override
			{
				const auto st = Smash4Online::GetState();
				return Smash4Online::IsGameplayRollbackEligible() &&
				       (st == State::LaunchingMatch || st == State::InMatchRollback) &&
				       (Smash4Online::GetActiveHumanSlotMask() & slotBit) != 0;
			}
			uint8_t GetGcSlotMask() const override { return Smash4Online::GetGcSlotMask(); }

			bool GetDeterministicCalendarTicks(uint64_t& ticksOut) const noexcept override
			{
				return Smash4Online::GetDeterministicCalendarTicks(ticksOut);
			}
			uint32_t ComputeGameplayChecksum(int32_t simFrame) override
			{
				return Smash4Online::ComputeGameplayChecksum(simFrame);
			}
			std::string DescribeGameplayState() const override { return Smash4Online::DescribeGameplayState(); }
			std::string LookupGameplayChecksumTrace(int32_t simFrame) const override
			{
				return Smash4Online::LookupGameplayChecksumTrace(simFrame);
			}
			void ReseedMatchPrngNow() override { Smash4Online::ReseedMatchPrngNow(); }
			void RequestReturnToCss() override { Smash4Online::RequestReturnToCss(); }

			void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
			                            const Rollback::PadInput inputs[8],
			                            const GameCube::PadStatus gcInputs[8],
			                            uint32_t checksum) override
			{
				Smash4Online::OnConfirmedReplayFrame(frame, activeSlotMask, gcSlotMask, inputs, gcInputs, checksum);
			}

			uint32_t GetSyntheticPrincipalId() const override { return Smash4Online::GetSyntheticPrincipalId(); }
			std::string GetSyntheticAccountId() const override { return Smash4Online::GetSyntheticAccountId(); }

			OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override
			{
				switch (Smash4Online::GetActiveLocalPadSource())
				{
				case Smash4Online::LocalPadSource::Kpad: return OnlinePlugin::LocalPadSource::Kpad;
				case Smash4Online::LocalPadSource::GameCube: return OnlinePlugin::LocalPadSource::GameCube;
				default: return OnlinePlugin::LocalPadSource::Vpad;
				}
			}
			uint32_t GetActiveLocalGcPort() const override { return Smash4Online::GetActiveLocalGcPort(); }
			void SetActiveLocalGcPort(uint32_t port) noexcept override { Smash4Online::SetActiveLocalGcPort(port); }
			uint32_t GetActiveLocalKpadChannel() const override { return Smash4Online::GetActiveLocalKpadChannel(); }
			bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				return Smash4Online::FilterVpadInput(channel, hold, trig, release, lx, ly, rx, ry);
			}
			bool FilterKpadInput(int channel, uint8_t devType,
			                     uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				return Smash4Online::FilterKpadInput(channel, devType, hold, trig, release, lx, ly, rx, ry);
			}
			void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) override
			{
				Smash4Online::FilterGCAdapterPorts(ports);
			}
			void FilterGCAdapterPortsForAdapter(uint32_t adapterIndex,
			                                    std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) override
			{
				Smash4Online::FilterGCAdapterPortsForAdapter(adapterIndex, ports);
			}
			void FilterSingleGcAdapterPort(uint32_t globalPort,
			                               GameCube::PadStatus& pad,
			                               uint8_t connectedPortMask) override
			{
				Smash4Online::FilterSingleGcAdapterPort(globalPort, pad, connectedPortMask);
			}
			bool ApplyOfflineGcSubframePacket(uint32_t port, GameCube::PadStatus* samples,
			                                  size_t& inOutCount, size_t capacity) override
			{
				return Smash4Online::ApplyOfflineGcSubframePacket(port, samples, inOutCount, capacity);
			}
			bool ShouldBlockSecondaryGcAdapter() const override
			{
				return Smash4Online::ShouldBlockSecondaryGcAdapter();
			}

			bool IsOverlayActive(bool padView) const override
			{
				if (padView)
					return false;
				return Smash4Online::IsGameplayRollbackEnabled();
			}

			bool HasActiveChat() const override
			{
				if (!Smash4Online::IsGameplayRollbackEnabled())
					return false;
				if (ForGloryOnline::OnlineChatUi::IsShown())
					return true;
				return Smash4Online::Detail::HasActiveChatFast();
			}

			void ActivateChat() override
			{
				ForGloryOnline::OnlineChatUi::Activate();
			}

			int GetChatHotkeyWxCode() const override
			{
				return ForGloryOnline::OnlineChatUi::GetChatKeyWxCode();
			}

			bool IsChatTyping() const override
			{
				return ForGloryOnline::OnlineChatUi::IsTyping();
			}

			bool WantsOverlayRender(bool padView) const override
			{
				if (padView)
					return false;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (ForGloryOnline::Extensions::IsRankedSssActive())
					return true;
#endif
				if (!Smash4Online::IsGameplayRollbackEnabled())
					return false;
				if (ForGloryOnline::OnlineChatUi::IsShown())
					return true;
				return Smash4Online::Detail::WantsOverlayRenderFast();
			}

			void PrepareOverlay(bool padView, float presentX, float presentY,
			                    float presentW, float presentH,
			                    float windowW, float windowH) override
			{
				if (padView)
					return;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (LaunchSettings::IsForGloryEnabled())
					ForGloryOnline::Extensions::PrepareOverlay(presentX, presentY, presentW, presentH, windowW, windowH);
#else
				(void)presentX; (void)presentY; (void)presentW; (void)presentH; (void)windowW; (void)windowH;
#endif
			}

			void RenderOverlay(float windowWidth, float windowHeight, float fontSize) override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (LaunchSettings::IsForGloryEnabled())
					ForGloryOnline::Extensions::RenderOverlay(windowWidth, windowHeight);
#endif
				const auto s4 = Smash4Online::GetOverlayHudState();
				Smash4OverlayUi::Render(s4, Vector2f{ windowWidth, windowHeight }, fontSize);
			}

			float GetBottomRightReservedHeightPx(bool padView) const override
			{
				if (padView)
					return 0.0f;
				return Smash4OverlayUi::GetBottomRightReservedHeightPx();
			}

			void ReleaseOverlayGpuResources() override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (LaunchSettings::IsForGloryEnabled())
					ForGloryOnline::Extensions::ReleaseOverlayGpuResources();
#endif
			}

			void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len) override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (LaunchSettings::IsForGloryEnabled())
					ForGloryOnline::Extensions::OnSaveDataRead(filePos, data, len);
#else
				(void)filePos; (void)data; (void)len;
#endif
			}

			void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len) override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (LaunchSettings::IsForGloryEnabled())
					ForGloryOnline::Extensions::OnSaveDataWriteBegin(token, filePos, data, len);
#else
				(void)token; (void)filePos; (void)data; (void)len;
#endif
			}

			void OnSaveDataWriteEnd(const void* token) override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (LaunchSettings::IsForGloryEnabled())
					ForGloryOnline::Extensions::OnSaveDataWriteEnd(token);
#else
				(void)token;
#endif
			}

			bool UseRetailHpadClamp() const override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				return LaunchSettings::IsForGloryEnabled();
#else
				return false;
#endif
			}

			bool ShouldStripOnlineStartButton() const override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				return LaunchSettings::IsForGloryEnabled() &&
				       Smash4Online::GetState() == State::InMatchRollback &&
				       !Smash4Online::IsActiveMatchPauseEnabled();
#else
				return false;
#endif
			}

			bool IsRumbleDisabled() const override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (!LaunchSettings::IsForGloryEnabled())
					return false;
				const char* env = std::getenv("FORGLORY_DISABLE_RUMBLE");
				if (!env || !env[0])
					env = std::getenv("FORGLORY_NO_RUMBLE");
				if (!env || !env[0])
					env = std::getenv("SM4SHNET_DISABLE_RUMBLE");
				if (env && env[0] && env[0] != '0')
					return true;
				return Smash4Online::IsActiveTagRumbleMutedForCurrentPad();
#else
				return false;
#endif
			}

			bool ShouldSuppressSdMountSource() const override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				// Suppress empty-SD "Create new album data?" prompt during boot phase only;
				// post-boot SD mounting and existing album databases remain untouched.
				return LaunchSettings::IsForGloryEnabled() &&
				       ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().ShouldSuppressEmptySdDuringBoot() &&
				       !HasExistingSdAlbumDatabase();
#else
				return false;
#endif
			}

			bool ShouldTrackSaveDataPath(std::string_view path) const override
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				return LaunchSettings::IsForGloryEnabled() && IsTrackedSaveDataPath(path);
#else
				(void)path;
				return false;
#endif
			}

			bool ShouldForceSyncPipelineCompile() const override
			{
				return Smash4Online::ShouldForceSyncPipelineCompile();
			}

			bool ShouldForceFullFrameMiiCaptureSync() const override
			{
				return Smash4Online::ShouldForceFullFrameMiiCaptureSync();
			}

			uint32_t GetOutputShaderStageFlags() const noexcept override
			{
				return Smash4Online::GetOutputShaderStageFlags();
			}

			bool IsOnlineSessionActive() const override
			{
				return Smash4Online::IsOnlineSessionActive();
			}

			bool IsRollbackFreeAudioActive() const override
			{
				return Smash4AudioRollback::IsActive();
			}

			void OnRollbackMatchBegin(bool isGameplayMode, bool isFullRamVerify, uint32_t axIstThreadVa) override
			{
				// Re-canonicalize GameFrameTimer (0x10470D14 / 0x10470D20 = 17) right before Frame-0 S0
				// snapshot capture inside EngageGameplayMatchRollback() so pre-Frame-0 Mii FFL bake /
				// shader stalls can never skew MatchFrameCounter across peers (#291/#284/#281).
				// Replay playback runs the same canonicalization so deterministic playback matches netplay.
				if (isGameplayMode && (!isFullRamVerify || Rollback::IsReplayPlaybackActive()))
					Smash4Online::CanonicalizePreFrame0MatchTimers();
				Smash4AudioRollback::OnMatchBegin(isGameplayMode, isFullRamVerify, axIstThreadVa);
			}

			void OnRollbackMatchEnd() override
			{
				Smash4AudioRollback::OnMatchEnd();
				Smash4Online::Detail::EmitPostMatchTelemetryOnce(/*preMatchTimedOut=*/false);
				if (Smash4Online::ShouldResetReplayMetadataOnRollbackMatchEnd(
				        Rollback::IsReplayPlaybackActive(),
				        Rollback::IsSpectatePlaybackActive()))
					Smash4Online::ResetActiveReplaySimVersion();
			}

			void OnRollbackBaseSnapshotRestored() override
			{
				Smash4AudioRollback::OnBaseSnapshotRestored();
			}

			void OnBeforeRollbackRestore(int32_t targetFrame) override
			{
				if (IsRollbackFreeAudioActive())
					Smash4AudioRollback::OnBeforeRestore(targetFrame);
				Smash4Online::OnRollbackBeforeRestore(targetFrame);
			}

			void OnRollbackFrameBegin(int32_t frame, bool isResim) override
			{
				Smash4AudioRollback::OnFrameBegin(frame, isResim);
			}

			void OnRollbackFrameEnd(int32_t frame, bool isResim) override
			{
				Smash4AudioRollback::OnFrameEnd(frame, isResim);
			}

			void OnRollbackConfirmedFrame(int32_t confirmedFrame) override
			{
				Smash4AudioRollback::OnConfirmedFrame(confirmedFrame);
				Smash4Online::OnRollbackConfirmedFrame(confirmedFrame);
			}

			void CollectRollbackExcludedAudioRam(std::vector<std::pair<uint32_t, uint32_t>>& pageExcludedOut,
			                                     std::vector<std::pair<uint32_t, uint32_t>>& subPagePreservedOut) const override
			{
				Smash4AudioRollback::CollectExcludedRam(pageExcludedOut, subPagePreservedOut);
			}

			void CollectRollbackExcludedAudioThreads(std::vector<uint32_t>& threadGuestVasOut) const override
			{
				Smash4AudioRollback::CollectExcludedThreads(threadGuestVasOut);
			}

			size_t CopyRollbackExcludedAudioRawSpans(std::pair<uint32_t, uint32_t>* outSpans, size_t maxSpans) const override
			{
				return Smash4AudioRollback::CopyExcludedRawSpans(outSpans, maxSpans);
			}

			OnlinePlugin::HarnessResult HandleHarnessCommand(
				const std::string& cmd, const picojson::object& args,
				picojson::object& res, std::string& errOut) override
			{
				return DispatchHarnessCommand(cmd, args, res, errOut);
			}
		};
	} // namespace

	OnlinePlugin::IPlugin* GetPlugin()
	{
		static Smash4PluginImpl s_plugin;
		return &s_plugin;
	}
} // namespace Smash4Online
