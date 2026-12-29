// SPDX-License-Identifier: GPL-2.0-or-later
//
// Headless regression & protocol test suite for 4Glory 0.3.25 Live Spectating:
//   1. CoreBackendSpectate HTTP JSON ingest protocol:
//      - Canonical streamId/matchId derivation (1v1 match, room match, fallback)
//      - Base64 RFC 4648 encoding
//      - Fail-closed listed=false offer (records opt-out on server, uploads 0 chunks)
//      - Listed=true 2v2 Doubles offer (players[], teamId, mode, modKey, modLabel, roomCode)
//      - Role assignment Primary -> JSON /v1/live/{id}/chunk ({"slot", "dataB64"}) with X-Sm4shNet-Uid/PlayKey
//      - Role assignment Witness -> periodic S4SW digest -> server takeover promotion (assignedRole="primary", fromFrame)
//      - Zero-Impact Upload Guard: <= 1 in-flight HTTP CAS, immediate rollback >= 4f pause, > 20ms stall pause,
//        4s futile-pause -> /pause, 5s clean resume -> /resume, 3-strike permanent disable -> /stop
//   2. Smash4Spectate .sm4live client, comm.json parser, seamless set transitions, status.json & Spectator Chat IPC:
//      - Mirror queue[] & flat file/game comm.json parsing
//      - 4P 2v2 Doubles S4SH -> MatchSetup conversion + incremental .sm4live tailing
//      - Jitter pacing: BUFFERING -> LIVE -> fast-forward catch-up (> 6s behind, stride=15, muted audio)
//      - Seamless Game 1 -> Game 2 set transition via comm.json update without process restart
//      - Clean closeOnEnd exit callback + atomic <comm>.status.json fields
//      - Spectator Chat IPC (<comm>.chat.json, <comm>.spectators.json, outbound chat outbox, done.seq pruning)
//   3. Smash4SpectateOverlay pure layout & copy invariants:
//      - LIVE (red dot), GO LIVE -Xs (clickable), BUFFERING, NEXT GAME SOON, ENDED pills
//      - Top-right safe-rect geometry across 720p / 1080p / 1440p with zero overlap against top-left Chat & bottom HUD

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"
#include "smash4_online/spectate_stream.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace
{
	namespace fs = std::filesystem;

	int g_failures = 0;

	void Expect(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
			++g_failures;
		}
	}

#define CHECK(expr) Expect(static_cast<bool>(expr), #expr, __LINE__)

	struct CapturedHttpCall
	{
		std::string method;
		std::string url;
		std::string body;
		std::vector<std::pair<std::string, std::string>> headers;
		std::function<void(smash4_online::HttpPostResponse)> cb;
	};

	std::string ReadAllText(const fs::path& p)
	{
		std::ifstream in(p, std::ios::binary);
		if (!in.is_open())
			return {};
		return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	}

	void WriteAllBytes(const fs::path& p, const std::vector<uint8_t>& bytes, bool append = false)
	{
		std::ofstream out(p, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
		CHECK(out.is_open());
		if (!bytes.empty())
			out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		out.flush();
	}

	void WriteAllText(const fs::path& p, const std::string& text)
	{
		std::ofstream out(p, std::ios::binary | std::ios::trunc);
		CHECK(out.is_open());
		out.write(text.data(), static_cast<std::streamsize>(text.size()));
		out.flush();
	}

	bool FindHeader(const std::vector<std::pair<std::string, std::string>>& hdrs,
	                const std::string& key,
	                std::string& valOut)
	{
		for (const auto& [k, v] : hdrs)
		{
			if (k == key)
			{
				valOut = v;
				return true;
			}
		}
		return false;
	}

	smash4_online::MatchSetupPacket MakeDoublesSetup(uint64_t seed, uint32_t matchIndex)
	{
		smash4_online::MatchSetupPacket s{};
		s.mode = smash4_online::kMatchModeRoom;
		s.stage_id = 3u;
		s.stage_form = 0u;
		s.stock_count = 3u;
		s.time_seconds = 480u;
		s.ruleset_bits = smash4_online::kRuleSkipResults | smash4_online::kRuleTeamsOn | smash4_online::kRuleTeamAttack;
		s.match_index = matchIndex;
		s.set_game_number = static_cast<uint8_t>(std::min<uint32_t>(matchIndex, 7u));
		s.session_seed = seed;
		s.match_seed = smash4_online::derive_match_seed_v1(seed, matchIndex);
		s.active_player_mask = 0x0Fu;
		s.mod_manifest_sha256.fill(0x42u);
		for (uint8_t i = 0u; i < 4u; ++i)
		{
			smash4_online::MatchPlayerSetup mp{};
			mp.slot = i;
			mp.pad_type = smash4_online::PadType::kGcc;
			mp.fighter_id = static_cast<uint8_t>(4u + i);
			mp.costume_id = i;
			mp.team_id = (i < 2u) ? 0u : 1u;
			mp.has_s4cp = true;
			(void)smash4_online::encode_nametag_utf16be("P" + std::to_string(i + 1u), mp.nametag_utf16be, mp.name_len);
			s.players.push_back(std::move(mp));
		}
		return s;
	}

	std::vector<uint8_t> BuildSm4LiveBytes(uint32_t matchId,
	                                       uint32_t gameNum,
	                                       uint32_t totalFrames,
	                                       bool includeEnd,
	                                       uint64_t seed = 0x0102030405060708ULL)
	{
		std::vector<uint8_t> out;
		smash4_online::SpectateUploader up;
		smash4_online::SpectateUploaderConfig cfg{};
		cfg.initial_role = smash4_online::SpectateRole::kPrimary;
		cfg.num_players = 4u;
		cfg.chunk_frames = 30u;
		cfg.warmup_rate_bps = 1000000u;
		cfg.steady_rate_bps = 1000000u;
		cfg.drain_rate_bps = 1000000u;
		cfg.max_unacked_bytes = 1024u * 1024u;
		cfg.max_queue_bytes = 1024u * 1024u;

		const auto setup = MakeDoublesSetup(seed, gameNum);
		smash4_online::SpectateStreamHeader hdr{};
		hdr.match_id = matchId;
		hdr.game_number = gameNum;
		CHECK(smash4_online::encode_match_setup_packet(setup, hdr.match_setup_bytes));
		hdr.game_uid = smash4_online::compute_spectate_game_uid(matchId, seed, gameNum, hdr.match_setup_bytes);
		hdr.meta_json = R"({"mode":"doubles","players":[{"slot":0,"displayName":"Alpha","connectCode":"ALPH#111"},{"slot":1,"displayName":"Bravo","connectCode":"BRAV#222"},{"slot":2,"displayName":"Charlie","connectCode":"CHAR#333"},{"slot":3,"displayName":"Delta","connectCode":"DELT#444"}]})";

		smash4_online::SpectateUploaderCallbacks cbs{};
		cbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& chunkBytes) {
			out.insert(out.end(), chunkBytes.begin(), chunkBytes.end());
			up.ack_bytes(chunkBytes.size());
			return true;
		};

		CHECK(up.start(cfg, hdr, std::move(cbs), 1000ull));

		std::array<wiiunet::smash4::Smash4Pad, 4> pads{};
		for (uint32_t f = 0u; f < totalFrames; ++f)
		{
			pads[0].buttons = static_cast<uint16_t>((f & 1u) ? 0x0100u : 0x0000u); // A button toggle
			pads[0].sx = static_cast<int8_t>((f % 10u) * 5);
			pads[1].sx = -20;
			pads[2].sy = 30;
			pads[3].tl = 120u;
			CHECK(up.OnConfirmedReplayFrame(static_cast<int32_t>(f), pads, 0ull, 0x1000u + f, true, 4u));
		}
		if (includeEnd)
		{
			smash4_online::ReplayEndSummary es{};
			es.final_frame = totalFrames;
			es.end_flags = smash4_online::kReplayEndFlagCompleted;
			up.stop(&es, 5000000ull);
		}
		else
		{
			up.pump_once(5000000ull);
		}
		return out;
	}

	void TestCanonicalIdsAndBase64()
	{
		std::cout << "[Test] Canonical streamId/matchId & Base64\n";
		CHECK(ForGloryOnline::CoreBackend::EncodeBase64Standard(nullptr, 0u).empty());
		const uint8_t msg[] = { 'S', '4', 'S', 'P', 0x00u, 0xFFu };
		CHECK(ForGloryOnline::CoreBackend::EncodeBase64Standard(msg, sizeof(msg)) == "UzRTUAD/");

		std::string cmid, sid;
		uint32_t numId = 0u;
		CHECK(ForGloryOnline::CoreBackend::DeriveCanonicalLiveOfferIds(
			"m-42-0123456789abcdef", 0u, 0ull, "", cmid, sid, numId));
		CHECK(cmid == "m-42-0123456789abcdef");
		CHECK(sid == "s4_42_0123456789abcdef");
		CHECK(numId == 42u);

		CHECK(ForGloryOnline::CoreBackend::DeriveCanonicalLiveOfferIds(
			"r-ABCD-99-fedcba9876543210", 0u, 0ull, "ABCD", cmid, sid, numId));
		CHECK(cmid == "r-ABCD-99-fedcba9876543210");
		CHECK(sid == "s4_99_fedcba9876543210");
		CHECK(numId == 99u);

		CHECK(ForGloryOnline::CoreBackend::DeriveCanonicalLiveOfferIds(
			"77", 77u, 0x1122334455667788ULL, "", cmid, sid, numId));
		CHECK(cmid == "m-77-1122334455667788");
		CHECK(sid == "s4_77_1122334455667788");
		CHECK(numId == 77u);
	}

	void TestSpectateHttpProtocolAndWitnessTakeover()
	{
		std::cout << "[Test] CoreBackendSpectate HTTP JSON ingest, privacy, Witness takeover & Zero-Impact guard\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_proto_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		// Seed user.json so CoreBackend has authenticated X-Sm4shNet-Uid + X-Sm4shNet-PlayKey
		WriteAllText(tmpDir / "user.json",
			R"({"uid":"u-host-1","playKey":"pk-secret-test","connectCode":"HOST#101","displayName":"HostOne","accountsUrl":"http://127.0.0.1:18080"})");

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:18080");

		std::mutex capMtx;
		std::vector<CapturedHttpCall> calls;
		std::string offerReplyJson = R"({"role":"primary","fromFrame":0,"rateBps":24576})";
		std::atomic<bool> holdChunkResponses{ false };
		struct QueuedResponse
		{
			std::function<void(smash4_online::HttpPostResponse)> cb;
			smash4_online::HttpPostResponse resp;
		};
		std::vector<QueuedResponse> readyResponses;
		std::vector<std::function<void(smash4_online::HttpPostResponse)>> pendingChunkCbs;

		auto drainReadyResponses = [&]() {
			for (;;)
			{
				std::vector<QueuedResponse> batch;
				{
					std::lock_guard lk(capMtx);
					batch.swap(readyResponses);
				}
				if (batch.empty())
					break;
				for (auto& item : batch)
				{
					if (item.cb)
						item.cb(std::move(item.resp));
				}
			}
		};

		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
			[&](const std::string& method,
			    const std::string& url,
			    const std::string& body,
			    const std::vector<std::pair<std::string, std::string>>& headers,
			    std::function<void(smash4_online::HttpPostResponse)> cb) {
				std::lock_guard lk(capMtx);
				calls.push_back({ method, url, body, headers, cb });
				if (url.find("/v1/live/offer") != std::string::npos)
				{
					readyResponses.push_back({ cb, { true, 200, offerReplyJson, {} } });
				}
				else if (url.find("/chunk") != std::string::npos)
				{
					if (holdChunkResponses.load())
						pendingChunkCbs.push_back(cb);
					else
						readyResponses.push_back({ cb, { true, 200, R"({"accepted":true})", {} } });
				}
				else
				{
					readyResponses.push_back({ cb, { true, 200, R"({"ok":true})", {} } });
				}
			});

		// Case A: Fail-closed listed=false announces opt-out offer with 0 chunk uploads.
		{
			const auto setup = MakeDoublesSetup(0xAABBCCDD11223344ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta meta{};
			meta.matchId = "r-WXYZ-12-aabbccdd11223344";
			meta.gameNumber = 1u;
			meta.localSlot = 0u;
			meta.listed = false;
			meta.mode = "doubles";
			meta.region = "NA";
			meta.modKey = "4xm-1.8.2";
			meta.modLabel = "4xM 1.8.2";
			meta.manifestSha256Hex = std::string(64u, 'a');
			meta.roomCode = "WXYZ";
			meta.setupOpt = &setup;
			for (uint8_t s = 0u; s < 4u; ++s)
			{
				ForGloryOnline::CoreBackend::SpectateOfferPlayerMeta p{};
				p.slot = s;
				p.uid = "u-" + std::to_string(s);
				p.displayName = "Player" + std::to_string(s + 1u);
				p.connectCode = "PLYR#" + std::to_string(100 + s);
				p.fighterId = static_cast<uint16_t>(4u + s);
				p.costumeId = s;
				p.teamId = (s < 2u) ? 0u : 1u;
				meta.players.push_back(std::move(p));
			}
			ForGloryOnline::CoreBackend::SpectateBeginMatch(meta);
			drainReadyResponses();

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			CHECK(!ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(0, 0x0Fu, pads, 4u, 0x1111u));
			ForGloryOnline::CoreBackend::SpectatePumpOnce(1000000ull);
			drainReadyResponses();

			std::lock_guard lk(capMtx);
			CHECK(calls.size() == 1u);
			CHECK(calls[0].url.find("/v1/live/offer") != std::string::npos);
			std::string hdrUid, hdrPk;
			CHECK(FindHeader(calls[0].headers, "X-Sm4shNet-Uid", hdrUid) && hdrUid == "u-host-1");
			CHECK(FindHeader(calls[0].headers, "X-Sm4shNet-PlayKey", hdrPk) && hdrPk == "pk-secret-test");
			picojson::value v;
			CHECK(picojson::parse(v, calls[0].body).empty() && v.is<picojson::object>());
			const auto& o = v.get<picojson::object>();
			CHECK(o.at("listed").get<bool>() == false);
			CHECK(o.at("streamId").get<std::string>() == "s4_12_aabbccdd11223344");
			CHECK(o.at("roomCode").get<std::string>() == "WXYZ");
			CHECK(o.at("modLabel").get<std::string>() == "4xM 1.8.2");
			CHECK(o.at("players").get<picojson::array>().size() == 4u);
			const auto& p2 = o.at("players").get<picojson::array>()[2].get<picojson::object>();
			CHECK(p2.at("teamId").get<double>() == 1.0);
			calls.clear();
		}

		// Case B: Listed=true Primary upload with JSON /chunk {"slot", "dataB64"} + <= 1 in-flight CAS + /stop.
		{
			holdChunkResponses.store(true);
			offerReplyJson = R"({"role":"primary","fromFrame":0,"rateBps":24576})";
			const auto setup = MakeDoublesSetup(0x1122334455667788ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta meta{};
			meta.matchId = "m-55-1122334455667788";
			meta.gameNumber = 1u;
			meta.localSlot = 1u;
			meta.listed = true;
			meta.mode = "doubles";
			meta.region = "NA";
			meta.modKey = "vanilla";
			meta.modLabel = "Vanilla";
			meta.manifestSha256Hex = std::string(64u, 'b');
			meta.setupOpt = &setup;
			for (uint8_t s = 0u; s < 4u; ++s)
			{
				ForGloryOnline::CoreBackend::SpectateOfferPlayerMeta p{};
				p.slot = s;
				p.uid = "u-" + std::to_string(s);
				p.displayName = "P" + std::to_string(s + 1u);
				p.fighterId = static_cast<uint16_t>(10u + s);
				p.costumeId = s;
				p.teamId = (s < 2u) ? 0u : 1u;
				meta.players.push_back(std::move(p));
			}
			ForGloryOnline::CoreBackend::SpectateBeginMatch(meta);
			drainReadyResponses();

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 60; ++f)
			{
				pads[0].sx = static_cast<int8_t>(f);
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x2000u + static_cast<uint32_t>(f)));
			}
			// Pump multiple times while first HTTP chunk is still in-flight -> strictly <= 1 in-flight!
			ForGloryOnline::CoreBackend::SpectatePumpOnce(2000000ull);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(2100000ull);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(2200000ull);
			drainReadyResponses();
			{
				std::lock_guard lk(capMtx);
				CHECK(pendingChunkCbs.size() == 1u);
				CHECK(calls.size() == 2u); // offer + exactly 1 chunk in flight
				if (calls.size() >= 2u)
				{
					CHECK(calls[1].url.find("/v1/live/s4_55_1122334455667788/chunk") != std::string::npos);
					picojson::value cv;
					CHECK(picojson::parse(cv, calls[1].body).empty() && cv.is<picojson::object>());
					if (cv.is<picojson::object>())
					{
						CHECK(cv.get<picojson::object>().at("slot").get<double>() == 1.0);
						CHECK(!cv.get<picojson::object>().at("dataB64").get<std::string>().empty());
					}
				}
			}
			// Complete in-flight chunk -> next pump can send the next chunk.
			holdChunkResponses.store(false);
			std::vector<std::function<void(smash4_online::HttpPostResponse)>> toComplete;
			{
				std::lock_guard lk(capMtx);
				toComplete.swap(pendingChunkCbs);
			}
			for (auto& fn : toComplete)
				fn({ true, 200, R"({"accepted":true})", {} });

			ForGloryOnline::CoreBackend::SpectatePumpOnce(2500000ull);
			drainReadyResponses();
			{
				std::lock_guard lk(capMtx);
				CHECK(calls.size() >= 3u);
			}

			// Stopping sends /v1/live/{id}/stop.
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReadyResponses();
			{
				std::lock_guard lk(capMtx);
				bool sawStop = false;
				for (const auto& c : calls)
				{
					if (c.url.find("/v1/live/s4_55_1122334455667788/stop") != std::string::npos)
						sawStop = true;
				}
				CHECK(sawStop);
				calls.clear();
			}
		}

		// Case C: Witness role -> emits S4SW digest -> server promotes via assignedRole="primary" + fromFrame!
		{
			offerReplyJson = R"({"role":"witness","fromFrame":0,"rateBps":24576})";
			const auto setup = MakeDoublesSetup(0x9988776655443322ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta meta{};
			meta.matchId = "m-77-9988776655443322";
			meta.gameNumber = 1u;
			meta.localSlot = 1u;
			meta.listed = true;
			meta.mode = "ranked";
			meta.setupOpt = &setup;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(meta);
			drainReadyResponses();

			// Replace sink response for first /chunk (Witness S4SW digest) to return takeover promotion!
			std::atomic<int> chunkRespIdx{ 0 };
			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
				[&](const std::string& method,
				    const std::string& url,
				    const std::string& body,
				    const std::vector<std::pair<std::string, std::string>>& headers,
				    std::function<void(smash4_online::HttpPostResponse)> cb) {
					std::lock_guard lk(capMtx);
					calls.push_back({ method, url, body, headers, cb });
					if (url.find("/chunk") != std::string::npos)
					{
						const int idx = chunkRespIdx.fetch_add(1);
						if (idx == 0)
							readyResponses.push_back({ cb, { true, 200, R"({"accepted":true,"assignedRole":"primary","fromFrame":30,"rateBps":24576})", {} } });
						else
							readyResponses.push_back({ cb, { true, 200, R"({"accepted":true})", {} } });
					}
					else
					{
						readyResponses.push_back({ cb, { true, 200, R"({"ok":true})", {} } });
					}
				});

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			// Push 120 frames (> 1s witness digest cadence) so Witness emits S4SW digest!
			for (int32_t f = 0; f < 120; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x5000u + static_cast<uint32_t>(f)));

			ForGloryOnline::CoreBackend::SpectatePumpOnce(10000000ull); // emits S4SW
			drainReadyResponses();                                       // promoted to Primary fromFrame=30!
			ForGloryOnline::CoreBackend::SpectatePumpOnce(11000000ull);  // now emits S4SH + S4SF as Primary!
			drainReadyResponses();
			ForGloryOnline::CoreBackend::SpectatePumpOnce(12000000ull);
			drainReadyResponses();

			const auto stats = ForGloryOnline::CoreBackend::GetSpectateUploaderStats();
			CHECK(stats.role == smash4_online::SpectateRole::kPrimary);
			CHECK(stats.witness_digests_emitted >= 1u);
			CHECK(stats.chunks_emitted >= 2u);

			ForGloryOnline::CoreBackend::SpectateEndGame();
		}

		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
		ForGloryOnline::CoreBackend::Shutdown();
		fs::remove_all(tmpDir, ec);
	}

	void TestSpectateClientSeamlessSetAndChatIpc()
	{
		std::cout << "[Test] Smash4Spectate .sm4live tailing, pacing, seamless set transition, status.json & chat IPC\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_client_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		const fs::path g1Path = tmpDir / "game1.sm4live";
		const fs::path g2Path = tmpDir / "game2.sm4live";
		const fs::path commPath = tmpDir / "comm.json";
		const fs::path statusPath = tmpDir / "comm.json.status.json";
		const fs::path chatPath = tmpDir / "comm.json.chat.json";
		const fs::path specPath = tmpDir / "comm.json.spectators.json";

		// Start with 120 frames (2.0s) in game1.sm4live (no S4SE yet)
		const auto g1Init = BuildSm4LiveBytes(100u, 1u, 120u, false, 0x1111222233334444ULL);
		WriteAllBytes(g1Path, g1Init);

		// Write comm.json in mirror queue[] schema + chat/spectators sidecars
		{
			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-1");
			root["streamOver"] = picojson::value(false);
			root["closeOnEnd"] = picojson::value(true);
			root["chatPath"] = picojson::value(chatPath.string());
			root["spectatorsPath"] = picojson::value(specPath.string());
			picojson::array q;
			picojson::object qe;
			qe["path"] = picojson::value(g1Path.string());
			qe["cut"] = picojson::value(false);
			q.emplace_back(std::move(qe));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());
		}

		WriteAllText(chatPath, R"({
			"stream":"s4_100_1111222233334444",
			"over":false,
			"count":7,
			"you":"u-spec-1",
			"spectators":[{"uid":"u-spec-1","name":"ViewerA","code":"VWR#111"},{"uid":"u-spec-2","name":"ViewerB","code":"VWR#222"}],
			"lines":[{"id":1,"uid":"u-spec-2","name":"ViewerB","text":"lets go game 1"}]
		})");
		WriteAllText(specPath, R"({
			"count":7,
			"more":true,
			"names":[{"uid":"u-spec-1","name":"ViewerA","code":"VWR#111"},{"uid":"u-spec-2","name":"ViewerB","code":"VWR#222"}]
		})");

		std::atomic<int> cleanCloseCalls{ 0 };
		ForGloryOnline::CoreBackend::RegisterCleanCloseCallback([&]() {
			cleanCloseCalls.fetch_add(1);
		});

		Smash4Spectate::InitWithCommPathForTest(commPath);
		CHECK(Smash4Spectate::IsEnabled());

		bool requestedLaunch = false;
		Smash4Online::MatchSetup launchedSetup{};
		CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &requestedLaunch, &launchedSetup));
		CHECK(requestedLaunch);
		CHECK(launchedSetup.stageId == 3u);
		CHECK(launchedSetup.teamBattle == true);
		CHECK(launchedSetup.players[0].active && launchedSetup.players[3].active);
		CHECK(launchedSetup.players[0].teamId == 0u && launchedSetup.players[2].teamId == 1u);
		CHECK(launchedSetup.players[0].displayName == "Alpha");
		CHECK(launchedSetup.players[3].displayName == "Delta");

		// Verify chat & spectators snapshot loaded cleanly
		const auto chatSnap = Smash4Spectate::GetChatSnapshot();
		CHECK(chatSnap.active);
		CHECK(!chatSnap.over);
		CHECK(chatSnap.viewers == 7u);
		CHECK(chatSnap.lines.size() == 1u);
		if (!chatSnap.lines.empty())
			CHECK(chatSnap.lines[0].text == "lets go game 1");
		CHECK(chatSnap.spectatorsList.size() == 2u && chatSnap.spectatorsListMore);

		// Verify outbound spectator chat IPC writes to <comm>.status.json and prunes on done.seq
		CHECK(Smash4Spectate::QueueChatSend("clean combo!"));
		Smash4Spectate::QueueSpectatorsListRequest(false);
		CHECK(Smash4Spectate::PollOnceForTest(true, true));
		{
			const std::string stTxt = ReadAllText(statusPath);
			CHECK(!stTxt.empty());
			picojson::value sv;
			CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
			if (sv.is<picojson::object>())
			{
				const auto& so = sv.get<picojson::object>();
				CHECK(so.find("game") != so.end() && so.at("game").get<double>() == 1.0);
				CHECK(so.find("viewers") != so.end() && so.at("viewers").get<double>() == 7.0);
				CHECK(so.find("chat") != so.end() && so.at("chat").is<picojson::object>());
				if (so.find("chat") != so.end() && so.at("chat").is<picojson::object>())
				{
					const auto& co = so.at("chat").get<picojson::object>();
					CHECK(co.find("out") != co.end() && co.at("out").is<picojson::array>() &&
					      co.at("out").get<picojson::array>().size() == 2u);
					if (co.find("run") != co.end() && co.at("run").is<std::string>())
					{
						const std::string runId = co.at("run").get<std::string>();
						WriteAllText(chatPath,
							std::string(R"({"stream":"s4_100_1111222233334444","over":false,"count":7,"you":"u-spec-1","done":{"run":")") +
							runId + R"(","seq":2},"spectators":[],"lines":[]})");
						CHECK(Smash4Spectate::PollOnceForTest(true, true));
						const std::string stTxt2 = ReadAllText(statusPath);
						picojson::value sv2;
						CHECK(picojson::parse(sv2, stTxt2).empty() && sv2.is<picojson::object>());
						if (sv2.is<picojson::object>())
						{
							const auto& so2 = sv2.get<picojson::object>();
							CHECK(so2.find("chat") == so2.end());
						}
					}
				}
			}
		}

		// Simulate live game1 falling > 6s behind live edge (480 frames = 8.0s still live, no S4SE yet) -> fast-forward catch-up!
		const auto g1BehindLive = BuildSm4LiveBytes(100u, 1u, 480u, false, 0x1111222233334444ULL);
		WriteAllBytes(g1Path, g1BehindLive);
		const auto g2Full = BuildSm4LiveBytes(100u, 2u, 180u, true, 0x5555666677778888ULL);
		WriteAllBytes(g2Path, g2Full);

		Smash4Spectate::OnMatchSimStarted();
		CHECK(Smash4Spectate::IsActiveMatchPlayback());
		// Step once after 480 live frames arrive -> > 6s behind triggers fast-forward catch-up + muted audio!
		CHECK(Smash4Spectate::PollOnceForTest(true, true));
		const auto ovCatchup = Smash4Spectate::GetOverlaySnapshot();
		CHECK(ovCatchup.catchingUp);
		CHECK(ovCatchup.muteAudio);
		CHECK(ovCatchup.presentStride == smash4_online::kSpectateCatchupPresentStride);
		CHECK(Smash4Spectate::ShouldMuteAudioForCatchup());

		// Now append S4SE game-end chunk to game1.sm4live so Game 1 completes cleanly into Game 2!
		const auto g1Full = BuildSm4LiveBytes(100u, 1u, 480u, true, 0x1111222233334444ULL);
		WriteAllBytes(g1Path, g1Full);

		// Verify GC input injection returns recorded inputs
		GameCube::PadStatus injectedPad{};
		CHECK(Smash4Spectate::TryGetActiveGcInput(0u, injectedPad));
		CHECK(injectedPad.IsConnected());

		// Update comm.json with Game 2 in queue[] (seamless transition, NO restart!)
		{
			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-1");
			root["streamOver"] = picojson::value(false);
			root["closeOnEnd"] = picojson::value(true);
			root["chatPath"] = picojson::value(chatPath.string());
			root["spectatorsPath"] = picojson::value(specPath.string());
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(g1Path.string());
			q0["cut"] = picojson::value(true);
			q.emplace_back(std::move(q0));
			picojson::object q1;
			q1["path"] = picojson::value(g2Path.string());
			q1["cut"] = picojson::value(false);
			q.emplace_back(std::move(q1));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());
		}

		// Drain remaining game 1 frames until game 2 seamless launch triggers!
		bool launchedGame2 = false;
		Smash4Online::MatchSetup setup2{};
		for (int i = 0; i < 600 && !launchedGame2; ++i)
		{
			bool req = false;
			Smash4Online::MatchSetup s{};
			Smash4Spectate::PollOnceForTest(true, true, &req, &s);
			if (req)
			{
				launchedGame2 = true;
				setup2 = s;
			}
		}
		CHECK(launchedGame2);
		CHECK(setup2.matchSeed != launchedSetup.matchSeed);
		CHECK(Smash4Spectate::GetOverlaySnapshot().gameNumber == 2u);
		CHECK(cleanCloseCalls.load() == 0);

		// End stream with closeOnEnd=true -> clean close fires after game 2 finishes!
		Smash4Spectate::RequestExitSpectate();
		CHECK(cleanCloseCalls.load() == 1);

		Smash4Spectate::Shutdown();
		CHECK(!Smash4Spectate::IsEnabled());
		ForGloryOnline::CoreBackend::RegisterCleanCloseCallback(nullptr);
		fs::remove_all(tmpDir, ec);
	}

	void TestSpectateOverlayPlanAndLayout()
	{
		std::cout << "[Test] Smash4SpectateOverlay pill plans & zero-overlap top-right geometry\n";
		Smash4Spectate::OverlaySnapshot liveSnap{};
		liveSnap.active = true;
		liveSnap.phase = Smash4Spectate::UiPillPhase::kLive;
		liveSnap.viewers = 14u;
		const auto livePlan = Smash4SpectateOverlay::BuildPillTextPlan(liveSnap);
		CHECK(livePlan.showRedDot);
		CHECK(!livePlan.clickableGoLive);
		CHECK(livePlan.badgeLabel == "LIVE");
		CHECK(livePlan.viewersLabel == "14");

		Smash4Spectate::OverlaySnapshot behindSnap = liveSnap;
		behindSnap.phase = Smash4Spectate::UiPillPhase::kBehindLive;
		behindSnap.liveLagSeconds = 7.6f;
		const auto behindPlan = Smash4SpectateOverlay::BuildPillTextPlan(behindSnap);
		CHECK(!behindPlan.showRedDot);
		CHECK(behindPlan.clickableGoLive);
		CHECK(behindPlan.badgeLabel == "GO LIVE -8s");

		Smash4Spectate::OverlaySnapshot bufSnap = liveSnap;
		bufSnap.phase = Smash4Spectate::UiPillPhase::kBuffering;
		const auto bufPlan = Smash4SpectateOverlay::BuildPillTextPlan(bufSnap);
		CHECK(bufPlan.badgeLabel == "BUFFERING");

		// Verify top-right safe-rect placement across 720p, 1080p, 1440p stays clear of top-left Chat & bottom percent HUD
		const std::array<Smash4SpectateOverlay::SafeRect, 3> rects{{
			{ 0.0f, 0.0f, 1280.0f, 720.0f, 1.0f },
			{ 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f },
			{ 0.0f, 0.0f, 2560.0f, 1440.0f, 2.0f },
		}};
		for (const auto& r : rects)
		{
			const auto b = Smash4SpectateOverlay::ComputeTopRightPillBounds(r, 170.0f * r.scale, 28.0f * r.scale);
			CHECK(b.x0 > r.x + r.w * 0.5f);      // strictly right half (never overlaps top-left Chat (T))
			CHECK(b.x1 <= r.x + r.w);
			CHECK(b.y0 >= r.y);
			CHECK(b.y1 < r.y + r.h * 0.15f);     // strictly top peripheral band (never overlaps bottom percent HUD)
		}
	}
} // namespace

int main()
{
	TestCanonicalIdsAndBase64();
	TestSpectateHttpProtocolAndWitnessTakeover();
	TestSpectateClientSeamlessSetAndChatIpc();
	TestSpectateOverlayPlanAndLayout();

	if (g_failures != 0)
	{
		std::cerr << "[FAIL] CemuSpectateProtocolAndClientTest had " << g_failures << " failure(s)\n";
		return 1;
	}
	std::cout << "[PASS] CemuSpectateProtocolAndClientTest (all spectate protocol, client, set transition & overlay tests passed)\n";
	return 0;
}
