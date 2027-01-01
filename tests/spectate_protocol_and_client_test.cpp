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
#include "Cafe/Online/ForGlory/CoreBackendRoomWatch.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"
#include "Cafe/Rollback/Rollback.h"
#include "smash4_online/spectate_stream.h"

#include <picojson.h>

#include "TestEnv.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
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

			// Game 1 end flushes S4SE without sending /stop (multi-game sets stay Between on mm);
			// set teardown (NotifyMatchSessionEnded) sends /v1/live/{id}/stop once.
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
				CHECK(!sawStop);
			}
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			drainReadyResponses();
			{
				std::lock_guard lk(capMtx);
				size_t stopCount = 0u;
				for (const auto& c : calls)
				{
					if (c.url.find("/v1/live/s4_55_1122334455667788/stop") != std::string::npos)
						++stopCount;
				}
				CHECK(stopCount == 1u);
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

		// Case D (Fix #1 & #2): Synchronous offer reply arms uploader immediately (uploader.start() before offer),
		// and Game 1 -> Game 2 ReplayBeginGame(listed=false) NEVER fires a spurious listed=false offer!
		{
			calls.clear();
			std::atomic<int> syncListedFalseOffers{ 0 };
			const auto steadyNowUs = []() -> uint64_t {
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			};
			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
				[&](const std::string& method,
				    const std::string& url,
				    const std::string& body,
				    const std::vector<std::pair<std::string, std::string>>& headers,
				    std::function<void(smash4_online::HttpPostResponse)> cb) {
					bool isOffer = (url.find("/v1/live/offer") != std::string::npos);
					{
						std::lock_guard lk(capMtx);
						calls.push_back({ method, url, body, headers, cb });
						if (!isOffer)
						{
							if (url.find("/chunk") != std::string::npos)
								readyResponses.push_back({ cb, { true, 200, R"({"accepted":true})", {} } });
							else
								readyResponses.push_back({ cb, { true, 200, R"({"ok":true})", {} } });
						}
					}
					if (isOffer)
					{
						picojson::value ov;
						if (picojson::parse(ov, body).empty() && ov.is<picojson::object>() &&
						    ov.get<picojson::object>().find("listed") != ov.get<picojson::object>().end() &&
						    !ov.get<picojson::object>().at("listed").get<bool>())
						{
							syncListedFalseOffers.fetch_add(1);
						}
						// Synchronous immediate reply (proves Fix #2: uploader.start() ran BEFORE offer dispatch!)
						cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
					}
				});

			const auto setup1 = MakeDoublesSetup(0xCAFEBABE11112222ULL, 1u);
			BrawlOnlineCore::ReplaySessionMeta rm1{};
			rm1.matchId = "m-88-cafebabe11112222";
			rm1.gameNumber = 1u;
			rm1.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm1));

			ForGloryOnline::CoreBackend::SpectateMatchMeta sm1{};
			sm1.matchId = "m-88-cafebabe11112222";
			sm1.gameNumber = 1u;
			sm1.listed = true;
			sm1.mode = "ranked";
			sm1.setupOpt = &setup1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm1);
			// Synchronous offer reply armed kPrimary immediately!
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 40; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x7000u + static_cast<uint32_t>(f)));
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 2'000'000ull);
			drainReadyResponses();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().chunks_emitted >= 1u);
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 40u);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReadyResponses();

			// Game 2: ReplayBeginGame(listed=false) MUST NOT fire a listed=false offer even though Game 1 emitted chunks!
			BrawlOnlineCore::ReplaySessionMeta rm2{};
			rm2.matchId = "m-88-cafebabe11112222";
			rm2.gameNumber = 2u;
			rm2.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm2));
			CHECK(syncListedFalseOffers.load() == 0);

			ForGloryOnline::CoreBackend::SpectateMatchMeta sm2 = sm1;
			sm2.gameNumber = 2u;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm2);
			CHECK(syncListedFalseOffers.load() == 0);
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 10u);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReadyResponses();
		}

		// Case E (Fix #6): Stale Game 1 chunk response arriving after Game 2 starts MUST NOT corrupt Game 2!
		{
			const auto steadyNowUs = []() -> uint64_t {
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			};
			std::function<void(smash4_online::HttpPostResponse)> staleG1Cb;
			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
				[&](const std::string& method,
				    const std::string& url,
				    const std::string& body,
				    const std::vector<std::pair<std::string, std::string>>& headers,
				    std::function<void(smash4_online::HttpPostResponse)> cb) {
					(void)method; (void)body; (void)headers;
					if (url.find("/v1/live/offer") != std::string::npos)
					{
						cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
					}
					else if (url.find("/chunk") != std::string::npos && !staleG1Cb)
					{
						staleG1Cb = cb;
					}
					else
					{
						std::lock_guard lk(capMtx);
						readyResponses.push_back({ cb, { true, 200, R"({"ok":true})", {} } });
					}
				});

			const auto setup1 = MakeDoublesSetup(0xDEADBEEF12345678ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm1{};
			sm1.matchId = "m-91-deadbeef12345678";
			sm1.gameNumber = 1u;
			sm1.listed = true;
			sm1.mode = "ranked";
			sm1.setupOpt = &setup1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm1);
			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 35; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x8000u + static_cast<uint32_t>(f)));
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 2'000'000ull);
			CHECK(static_cast<bool>(staleG1Cb));

			// Start a new stream before the previous stream's chunk reply returns
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm2 = sm1;
			sm2.matchId = "m-92-deadbeef12345678";
			sm2.gameNumber = 1u;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm2);
			const auto beforeStale = ForGloryOnline::CoreBackend::GetSpectateUploaderStats();
			CHECK(beforeStale.role == smash4_online::SpectateRole::kPrimary);
			// Deliver stale Game 1 reply trying to demote/corrupt role & ack bytes
			if (staleG1Cb)
				staleG1Cb({ true, 200, R"({"accepted":true,"assignedRole":"standby","fromFrame":999})", {} });
			const auto afterStale = ForGloryOnline::CoreBackend::GetSpectateUploaderStats();
			CHECK(afterStale.role == smash4_online::SpectateRole::kPrimary);
			CHECK(afterStale.unacked_bytes == beforeStale.unacked_bytes);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReadyResponses();
		}

		// Case F (Integration Seam 2): 8P Room ReplayRecordFrame unpacks all 8 slots into SpectatePushConfirmedFrame.
		{
			const auto steadyNowUs = []() -> uint64_t {
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			};
			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
				[&](const std::string& method,
				    const std::string& url,
				    const std::string& body,
				    const std::vector<std::pair<std::string, std::string>>& headers,
				    std::function<void(smash4_online::HttpPostResponse)> cb) {
					(void)method; (void)body; (void)headers;
					if (url.find("/v1/live/offer") != std::string::npos)
						cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
					else
						cb({ true, 200, R"({"ok":true})", {} });
				});

			std::vector<uint8_t> capturedStream;
			ForGloryOnline::CoreBackend::SetSpectateChunkSink(
				[&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& chunk) -> bool {
					capturedStream.insert(capturedStream.end(), chunk.begin(), chunk.end());
					return true;
				});

			smash4_online::MatchSetupPacket setup8{};
			setup8.mode = smash4_online::kMatchModeRoom;
			setup8.stage_id = 1u;
			setup8.stock_count = 3u;
			setup8.time_seconds = 480u;
			setup8.ruleset_bits = smash4_online::kRuleSkipResults;
			setup8.match_index = 1u;
			setup8.set_game_number = 1u;
			setup8.session_seed = 0x8877665544332211ULL;
			setup8.match_seed = 0x8877665544332211ULL;
			setup8.active_player_mask = 0xFFu;
			setup8.mod_manifest_sha256.fill(0x22u);
			for (uint8_t s = 0u; s < 8u; ++s)
			{
				smash4_online::MatchPlayerSetup mp{};
				mp.slot = s;
				mp.pad_type = smash4_online::PadType::kGcc;
				mp.fighter_id = static_cast<uint16_t>(3u + s);
				mp.costume_id = s;
				mp.team_id = 0xFFu;
				setup8.players.push_back(std::move(mp));
			}

			BrawlOnlineCore::ReplaySessionMeta rm8{};
			rm8.matchId = "r-8PRM-77-8877665544332211";
			rm8.gameNumber = 1u;
			rm8.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm8));

			ForGloryOnline::CoreBackend::SpectateMatchMeta sm8{};
			sm8.matchId = rm8.matchId;
			sm8.gameNumber = 1u;
			sm8.listed = true;
			sm8.mode = "room";
			sm8.roomCode = "8PRM";
			sm8.setupOpt = &setup8;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm8);

			for (uint32_t f = 0u; f < 35u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0xFFu;
				fr.checksum = 0x9000u + f;
				for (uint8_t s = 0u; s < 8u; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u; // GC pad
					const uint16_t btns = static_cast<uint16_t>(1u << s);
					std::memcpy(fr.padSlots[s].data() + 2, &btns, sizeof(btns));
					fr.padSlots[s][4] = static_cast<uint8_t>(128 + static_cast<int>((s + 1u) * 10u));
					fr.padSlots[s][5] = 128u;
					fr.padSlots[s][6] = 128u;
					fr.padSlots[s][7] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 2'000'000ull);

			bool recFlag = false;
			std::string lastPath;
			uint32_t framesRec = 0u;
			uint32_t specChunks = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(recFlag, lastPath, framesRec, specChunks);
			CHECK(specChunks >= 2u);

			smash4_online::SpectateClient sc8;
			sc8.configure(smash4_online::SpectateJitterConfig::from_target_buffer(1u));
			sc8.start();
			std::string err8;
			CHECK(sc8.feed_bytes(capturedStream.data(), capturedStream.size(), &err8) >= 2u);
			CHECK(err8.empty());
			CHECK(sc8.is_header_armed());
			CHECK(sc8.match_setup().match_seed == 0x8877665544332211ULL);
			smash4_online::ReplayCursorStep step0{};
			CHECK(sc8.step_playback_frame(step0));
			CHECK(step0.has_frame);
			CHECK(step0.frame_index == 0);
			CHECK(step0.num_players == 8u);
			// Verify slots 4..7 (not just 0..3) survived ReplayRecordFrame -> SpectatePushConfirmedFrame!
			for (uint8_t s = 0u; s < 8u; ++s)
			{
				CHECK(step0.slots[s].pad.buttons == static_cast<uint16_t>(1u << s));
				CHECK(step0.slots[s].pad.sx == static_cast<int8_t>((s + 1u) * 10u));
			}

			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 35u);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			ForGloryOnline::CoreBackend::SetSpectateChunkSink(nullptr);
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

	void TestFix3Fix4Fix7Regressions()
	{
		std::cout << "[Test] Fix #3 (shutdown wakeup + repaint), Fix #4 (Pro/mod/sparse slots), Fix #7 (comm path containment)\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_fix347_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		// Fix #7: ValidateSpectateContainedPath & ParseCommJson reject traversal and outside paths
		{
			const fs::path commPath = tmpDir / "comm.json";
			fs::path outP;
			CHECK(!Smash4Spectate::ValidateSpectateContainedPath("../escape.sm4live", tmpDir, outP));
			CHECK(!Smash4Spectate::ValidateSpectateContainedPath("sub/../../escape.json", tmpDir, outP));
			CHECK(!Smash4Spectate::ValidateSpectateContainedPath("C:\\Windows\\System32\\drivers\\etc\\hosts", tmpDir, outP));
			CHECK(!Smash4Spectate::ValidateSpectateContainedPath("/etc/passwd", tmpDir, outP));
			CHECK(Smash4Spectate::ValidateSpectateContainedPath("Spectate/s4_1/1.sm4live", tmpDir, outP));

			Smash4Spectate::CommConfig cfg{};
			const std::string hostileComm = R"({
				"mode":"mirror",
				"commandId":"cmd-hostile",
				"queue":[{"path":"../escape.sm4live","cut":false},{"path":"Spectate/ok/1.sm4live","cut":false}],
				"statusPath":"../pwned.status.json",
				"chatPath":"C:\\Windows\\win.ini",
				"spectatorsPath":"../../etc.json"
			})";
			CHECK(Smash4Spectate::ParseCommJson(hostileComm, commPath, cfg));
			CHECK(cfg.queue.size() == 1u); // traversal entry dropped; contained entry kept
			CHECK(cfg.statusPath.empty()); // hostile explicit sidecars fail closed
			CHECK(cfg.chatPath.empty());
			CHECK(cfg.spectatorsPath.empty());
		}

		// Fix #4: Mixed GC (slot 0) + Pro/KPAD (slot 2 sparse!) + 4xM mod keyConfig sanitization
		{
			smash4_online::MatchSetupPacket s4ms{};
			s4ms.mode = smash4_online::kMatchModeRoom;
			s4ms.stage_id = 1u;
			s4ms.stock_count = 2u;
			s4ms.time_seconds = 360u;
			s4ms.ruleset_bits = smash4_online::kRuleSkipResults;
			s4ms.match_index = 1u;
			s4ms.set_game_number = 1u;
			s4ms.session_seed = 0x1122334455667788ULL;
			s4ms.match_seed = smash4_online::derive_match_seed_v1(s4ms.session_seed, 1u);
			s4ms.active_player_mask = 0x05u; // Sparse Room slots 0 and 2!

			smash4_online::MatchPlayerSetup p0{};
			p0.slot = 0u;
			p0.pad_type = smash4_online::PadType::kGcc;
			p0.fighter_id = 4u;
			p0.has_s4cp = true;
			p0.key_config[0] = 0x81u; // 4xM mod substick action ID (0x80..0x8F)

			smash4_online::MatchPlayerSetup p2{};
			p2.slot = 2u;
			p2.pad_type = smash4_online::PadType::kPro;
			p2.fighter_id = 10u;
			p2.has_s4cp = true;
			p2.key_config[0] = 0x81u;

			s4ms.players.push_back(p0);
			s4ms.players.push_back(p2);

			smash4_online::SpectateStreamHeader hdr4xm{};
			hdr4xm.match_id = 301u;
			hdr4xm.game_number = 1u;
			CHECK(smash4_online::encode_match_setup_packet(s4ms, hdr4xm.match_setup_bytes));
			hdr4xm.meta_json = R"({"modKey":"4xm-1.8.2","isMod":true})";

			Smash4Online::MatchSetup setup4xm{};
			uint8_t gcMask4xm = 0u;
			CHECK(Smash4Spectate::BuildMatchSetupFromSpectateHeader(hdr4xm, s4ms, setup4xm, gcMask4xm));
			CHECK(gcMask4xm == 0x01u); // ONLY slot 0 is GC; slot 2 is Pro/KPAD!
			CHECK(setup4xm.players[0].padSlot == 9);
			CHECK(setup4xm.players[2].padSlot == 3); // slot 2 -> KPAD ch 1 (padSlot = slot + 1 = 3)
			CHECK(setup4xm.players[0].keyConfig[0] == 0x81u); // 4xM mod keyConfig preserved!
			CHECK(setup4xm.players[2].keyConfig[0] == 0x81u);

			// On Vanilla, mod substick byte 0x81 MUST be clamped to 0.
			smash4_online::SpectateStreamHeader hdrVan = hdr4xm;
			hdrVan.meta_json = R"({"modKey":"vanilla","isMod":false,"competitiveTimeoutTiebreak":true})";
			Smash4Online::MatchSetup setupVan{};
			uint8_t gcMaskVan = 0u;
			CHECK(Smash4Spectate::BuildMatchSetupFromSpectateHeader(hdrVan, s4ms, setupVan, gcMaskVan));
			CHECK(setupVan.players[0].keyConfig[0] == 0u);
			CHECK(!setupVan.rankedMode);
			CHECK(setupVan.competitiveTimeoutTiebreak);

			// Casual Free-Play room spectate with explicit competitiveTimeoutTiebreak=false stays false.
			smash4_online::SpectateStreamHeader hdrRoom = hdrVan;
			hdrRoom.meta_json = R"({"modKey":"vanilla","isMod":false,"competitiveTimeoutTiebreak":false})";
			smash4_online::MatchSetupPacket s4msRoom = s4ms;
			s4msRoom.mode = smash4_online::kMatchModeRoom;
			Smash4Online::MatchSetup setupRoom{};
			uint8_t gcMaskRoom = 0u;
			CHECK(Smash4Spectate::BuildMatchSetupFromSpectateHeader(hdrRoom, s4msRoom, setupRoom, gcMaskRoom));
			CHECK(!setupRoom.rankedMode);
			CHECK(!setupRoom.competitiveTimeoutTiebreak);

			// Dense-to-guest playback check for sparse slots 0 (GC) & 2 (Pro/KPAD ch 1)
			std::vector<uint8_t> sparseLive;
			{
				smash4_online::SpectateUploader up;
				smash4_online::SpectateUploaderConfig ucfg{};
				ucfg.initial_role = smash4_online::SpectateRole::kPrimary;
				ucfg.num_players = 2u;
				ucfg.chunk_frames = 30u;
				ucfg.warmup_rate_bps = 1000000u;
				ucfg.steady_rate_bps = 1000000u;
				ucfg.drain_rate_bps = 1000000u;
				ucfg.max_unacked_bytes = 1024u * 1024u;
				ucfg.max_queue_bytes = 1024u * 1024u;
				smash4_online::SpectateUploaderCallbacks cbs{};
				cbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& b) {
					sparseLive.insert(sparseLive.end(), b.begin(), b.end());
					up.ack_bytes(b.size());
					return true;
				};
				CHECK(up.start(ucfg, hdr4xm, std::move(cbs), 1000ull));
				std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> denseIn{};
				// Push 240 frames (4.0s > initial live buffer) so playback steps immediately!
				for (int32_t f = 0; f < 240; ++f)
				{
					denseIn[0].pad.buttons = 0x0100u; // slot 0 GC A
					denseIn[0].pad.sx = 40;
					denseIn[0].input_flags = smash4_online::kReplayInputFlagConnected;
					denseIn[1].pad.buttons = (f == 0) ? 0x0200u : 0x0000u; // slot 2 Pro B on f==0, release on f==1
					denseIn[1].pad.sx = -50;
					denseIn[1].input_flags = smash4_online::kReplayInputFlagConnected;
					CHECK(up.push_confirmed_frame(f, denseIn, 2u, 0ull, 0x9000u + static_cast<uint32_t>(f), true));
				}
				up.pump_once(5000000ull);
			}

			const fs::path sparseFile = tmpDir / "sparse.sm4live";
			const fs::path commPath = tmpDir / "comm.json";
			WriteAllBytes(sparseFile, sparseLive);
			WriteAllText(commPath, R"({"mode":"mirror","commandId":"cmd-sparse","queue":[{"path":"sparse.sm4live","cut":false}]})");

			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool reqLaunch = false;
			Smash4Online::MatchSetup sOut{};
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqLaunch, &sOut));
			CHECK(reqLaunch);
			// OnMatchSimStarted() latches Frame 0 immediately so guest Frame 0 receives recorded Frame 0!
			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 0);

			GameCube::PadStatus gc0{}, gc2{};
			CHECK(Smash4Spectate::TryGetActiveGcInput(0u, gc0) && (gc0.buttons & 0x0100u) != 0u);
			CHECK(!Smash4Spectate::TryGetActiveGcInput(2u, gc2)); // slot 2 is Pro, NOT GC!
			uint32_t kh = 0u, kt = 0u, kr = 0u;
			float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
			// Guest slot 2 maps to KPAD channel 1 (slot = channel + 1)
			CHECK(!Smash4Spectate::TryGetActiveKpadCanonicalInput(0, kh, kt, kr, lx, ly, rx, ry));
			CHECK(Smash4Spectate::TryGetActiveKpadCanonicalInput(1, kh, kt, kr, lx, ly, rx, ry));
			CHECK(kh != 0u && kt == kh && kr == 0u);
			CHECK(lx < -0.3f);

			// Frame 1 (first post-start frame boundary): B released -> kr != 0, kh == 0!
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 1);
			CHECK(Smash4Spectate::TryGetActiveKpadCanonicalInput(1, kh, kt, kr, lx, ly, rx, ry));
			CHECK(kh == 0u && kr != 0u);

			// Fix #3: CancelWaitsForShutdown wakes buffering wait immediately & invokes repaint callback!
			static std::atomic<int> s_repaints{ 0 };
			s_repaints.store(0);
			Smash4Spectate::RegisterBufferingRepaintCallback([]() noexcept { s_repaints.fetch_add(1); });
			auto t0 = std::chrono::steady_clock::now();
			std::atomic<bool> woke{ false };
			std::thread waiter([&]() {
				woke.store(Smash4Spectate::WaitWhileBufferingForTest(5000u));
			});
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			Smash4Spectate::CancelWaitsForShutdown();
			waiter.join();
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count();
			CHECK(woke.load());
			CHECK(elapsedMs < 1000);
			CHECK(s_repaints.load() >= 1);
			CHECK(!Smash4Spectate::ShouldSkipPresentForCatchup());
			Smash4Spectate::RegisterBufferingRepaintCallback(nullptr);
			Smash4Spectate::Shutdown();
		}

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
		CHECK(!livePlan.showAmberDot);
		CHECK(!livePlan.clickableGoLive);
		CHECK(livePlan.badgeLabel == "LIVE");
		CHECK(livePlan.viewersLabel == "14");

		Smash4Spectate::OverlaySnapshot behindSnap = liveSnap;
		behindSnap.phase = Smash4Spectate::UiPillPhase::kBehindLive;
		behindSnap.liveLagSeconds = 7.6f;
		const auto behindPlan = Smash4SpectateOverlay::BuildPillTextPlan(behindSnap);
		CHECK(!behindPlan.showRedDot);
		CHECK(!behindPlan.showAmberDot);
		CHECK(behindPlan.clickableGoLive);
		CHECK(behindPlan.badgeLabel == "GO LIVE -8s");

		Smash4Spectate::OverlaySnapshot bufSnap = liveSnap;
		bufSnap.phase = Smash4Spectate::UiPillPhase::kBuffering;
		const auto bufPlan = Smash4SpectateOverlay::BuildPillTextPlan(bufSnap);
		CHECK(!bufPlan.showRedDot);
		CHECK(bufPlan.showAmberDot);
		CHECK(bufPlan.badgeLabel == "BUFFERING");

		Smash4Spectate::OverlaySnapshot loadSnap = liveSnap;
		loadSnap.phase = Smash4Spectate::UiPillPhase::kLoading;
		const auto loadPlan = Smash4SpectateOverlay::BuildPillTextPlan(loadSnap);
		CHECK(!loadPlan.showRedDot);
		CHECK(loadPlan.showAmberDot);
		CHECK(loadPlan.badgeLabel == "BUFFERING");

		// Verify top-right safe-rect placement across 720p, 1080p, 1440p stays clear of top-left Chat & bottom percent HUD
		const std::array<Smash4SpectateOverlay::SafeRect, 3> rects{{
			{ 0.0f, 0.0f, 1280.0f, 720.0f, 1.0f },
			{ 0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f },
			{ 0.0f, 0.0f, 2560.0f, 1440.0f, 2.0f },
		}};
		for (const auto& r : rects)
		{
			const auto b = Smash4SpectateOverlay::ComputeTopRightPillBounds(r, 170.0f * r.scale, 28.0f * r.scale);
			CHECK(b.x0 > r.x + r.w * 0.5f);                         // strictly right half (never overlaps top-left Chat (T))
			CHECK(b.x1 <= r.x + r.w);
			CHECK(b.y0 >= r.y + std::round(74.0f * r.scale));       // strictly below Smash 4 top-right match timer (~29..68*sc)
			CHECK(b.y1 < r.y + r.h * 0.16f);                        // strictly top peripheral band (never overlaps fighters/HUD)
		}
	}
	void TestBug345RegressionsA1B1C1C5()
	{
		std::cout << "[Test] Bug #345 regressions: A1 mid-boot cut/streamOver, B1 Frame-0 alignment, C1 stale-RTT decay, C2 rolling 60f rollback, C5 Game-1 no /stop\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_bug345_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		// A1 (pure helper checks): curCut && ahead == 0 MUST NEVER trigger gameFinished or "close"
		// before matchLaunchedForCurrentFile == true!
		{
			CHECK(!Smash4Spectate::IsCurrentSpectateGameFinished(
				/*matchLaunchedForCurrentFile=*/false,
				smash4_online::SpectatePlaybackPhase::kWaitingForStream,
				/*curCut=*/true,
				/*bufferedAheadFrames=*/0u));
			CHECK(!Smash4Spectate::IsCurrentSpectateGameFinished(
				/*matchLaunchedForCurrentFile=*/false,
				smash4_online::SpectatePlaybackPhase::kGameEnded,
				/*curCut=*/true,
				/*bufferedAheadFrames=*/0u));
			CHECK(Smash4Spectate::IsCurrentSpectateGameFinished(
				/*matchLaunchedForCurrentFile=*/true,
				smash4_online::SpectatePlaybackPhase::kLive,
				/*curCut=*/true,
				/*bufferedAheadFrames=*/0u));
			CHECK(!Smash4Spectate::IsCurrentSpectateGameFinished(
				/*matchLaunchedForCurrentFile=*/true,
				smash4_online::SpectatePlaybackPhase::kLive,
				/*curCut=*/true,
				/*bufferedAheadFrames=*/12u));

			Smash4Spectate::SpectateStatusInputs in{};
			in.matchLaunchedForCurrentFile = false;
			in.curCut = true;
			in.streamOver = true;
			in.closeOnEnd = true;
			in.clientPhase = smash4_online::SpectatePlaybackPhase::kWaitingForStream;
			in.bufferedAheadFrames = 0u;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "loading");

			in.matchLaunchedForCurrentFile = true;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "close");

			in.closeOnEnd = false;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "ended");

			in.autoPlay = true;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "next");

			in.hasNextQueued = true;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "between");

			in.exitRequested = true;
			in.matchLaunchedForCurrentFile = false;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "close");
		}

		// A1 (end-to-end headless): comm.json arrives mid-boot (!BaseSnapshot / !matchLaunchedForCurrentFile)
		// with cut=true, streamOver=true, closeOnEnd=true before .sm4live is launched/tailed.
		// Cemu MUST emit "loading" (NEVER premature "close"), and MUST play all 210 frames before "close".
		{
			const fs::path commPath = tmpDir / "a1_comm.json";
			const fs::path statusPath = tmpDir / "a1_comm.json.status.json";
			const fs::path g1Path = tmpDir / "a1_game1.sm4live";

			{
				picojson::object root;
				root["mode"] = picojson::value("mirror");
				root["commandId"] = picojson::value("cmd-a1");
				root["streamOver"] = picojson::value(true);
				root["closeOnEnd"] = picojson::value(true);
				picojson::array q;
				picojson::object q0;
				q0["path"] = picojson::value(g1Path.string());
				q0["cut"] = picojson::value(true);
				q.emplace_back(std::move(q0));
				root["queue"] = picojson::value(std::move(q));
				WriteAllText(commPath, picojson::value(root).serialize());
			}

			Smash4Spectate::InitWithCommPathForTest(commPath);

			// Mid-boot poll BEFORE file is on disk / BEFORE BaseSnapshot launchReady:
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/false, /*inMatch=*/false));
			{
				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
				{
					const std::string stateStr = sv.get<picojson::object>().at("state").get<std::string>();
					CHECK(stateStr == "loading");
					CHECK(stateStr != "close");
				}
				CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kLoading);
			}

			// File finishes writing (210 frames, NO S4SE - exact s4_4196250773 case).
			// Still mid-boot (launchReady=false): MUST stay "loading"!
			const auto g1Bytes = BuildSm4LiveBytes(4196250773u, 1u, 210u, /*includeEnd=*/false, 0x8175db60cac02a29ULL);
			WriteAllBytes(g1Path, g1Bytes);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/false, /*inMatch=*/false));
			{
				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "loading");
			}

			// BaseSnapshot ready -> launches match and plays all 210 frames before emitting "close"!
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();
			{
				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				if (picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() != "close");
			}
			Smash4Spectate::SetTestClockMsForTest(10000u);
			for (int i = 0; i < 220; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				// Holds final frame during 5-second end countdown before emitting "close".
				const auto ovEnd = Smash4Spectate::GetOverlaySnapshot();
				CHECK(ovEnd.phase == Smash4Spectate::UiPillPhase::kEnded);
				CHECK(ovEnd.endCountdownActive);
				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "ended");
			}
			Smash4Spectate::SetTestClockMsForTest(15000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
				CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded);
			}
			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
		}

		// A1 short-cut edge case: a 60-frame cut=true file (shorter than 180f initial buffer, no S4SE)
		// MUST still play all 60 frames to completion and then emit "close" instead of hanging in BUFFERING!
		{
			const fs::path commPath = tmpDir / "a1_short_comm.json";
			const fs::path statusPath = tmpDir / "a1_short_comm.json.status.json";
			const fs::path g1Path = tmpDir / "a1_short_game1.sm4live";
			WriteAllBytes(g1Path, BuildSm4LiveBytes(4196250774u, 1u, 60u, /*includeEnd=*/false, 0x123456789abcdef0ULL));
			{
				picojson::object root;
				root["mode"] = picojson::value("mirror");
				root["commandId"] = picojson::value("cmd-a1-short");
				root["streamOver"] = picojson::value(true);
				root["closeOnEnd"] = picojson::value(true);
				picojson::array q;
				picojson::object q0;
				q0["path"] = picojson::value(g1Path.string());
				q0["cut"] = picojson::value(true);
				q.emplace_back(std::move(q0));
				root["queue"] = picojson::value(std::move(q));
				WriteAllText(commPath, picojson::value(root).serialize());
			}
			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 0);
			Smash4Spectate::SetTestClockMsForTest(20000u);
			for (int i = 0; i < 65; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 59);
			CHECK(Smash4Spectate::GetOverlaySnapshot().endCountdownActive);
			Smash4Spectate::SetTestClockMsForTest(25000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			const std::string stTxt = ReadAllText(statusPath);
			picojson::value sv;
			CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
			if (sv.is<picojson::object>())
				CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
		}

		// B1: Frame 0 MUST be latched immediately upon OnMatchSimStarted() so guest Frame 0
		// receives recorded Frame 0 (not Neutral()), double-call is idempotent, and boundaries
		// advance exact Frame 0 -> Frame 1 -> Frame 2!
		{
			const fs::path commPath = tmpDir / "b1_comm.json";
			const fs::path g1Path = tmpDir / "b1_game1.sm4live";
			const auto setup = MakeDoublesSetup(0xCAFE000100020003ULL, 1u);
			smash4_online::SpectateStreamHeader hdr{};
			hdr.match_id = 777u;
			hdr.game_number = 1u;
			CHECK(smash4_online::encode_match_setup_packet(setup, hdr.match_setup_bytes));
			hdr.game_uid = smash4_online::compute_spectate_game_uid(hdr.match_id, setup.session_seed, 1u, hdr.match_setup_bytes);

			std::vector<uint8_t> liveBytes;
			{
				smash4_online::SpectateUploader up;
				smash4_online::SpectateUploaderConfig ucfg{};
				ucfg.initial_role = smash4_online::SpectateRole::kPrimary;
				ucfg.num_players = 4u;
				ucfg.chunk_frames = 30u;
				ucfg.warmup_rate_bps = 1000000u;
				ucfg.steady_rate_bps = 1000000u;
				ucfg.drain_rate_bps = 1000000u;
				ucfg.max_unacked_bytes = 1024u * 1024u;
				ucfg.max_queue_bytes = 1024u * 1024u;
				smash4_online::SpectateUploaderCallbacks cbs{};
				cbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& b) {
					liveBytes.insert(liveBytes.end(), b.begin(), b.end());
					up.ack_bytes(b.size());
					return true;
				};
				CHECK(up.start(ucfg, hdr, std::move(cbs), 1000ull));
				for (int32_t f = 0; f < 210; ++f)
				{
					std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
					for (uint8_t s = 0u; s < 4u; ++s)
						slots[s].input_flags = smash4_online::kReplayInputFlagConnected;
					if (f == 0)
					{
						slots[0].pad.buttons = 0x0100u; // A
						slots[0].pad.sx = 10;
					}
					else if (f == 1)
					{
						slots[0].pad.buttons = 0x0200u; // B
						slots[0].pad.sx = 20;
					}
					else if (f == 2)
					{
						slots[0].pad.buttons = 0x0400u; // X
						slots[0].pad.sx = 30;
					}
					CHECK(up.push_confirmed_frame(f, slots, 4u, 0ull, 0x3000u + static_cast<uint32_t>(f), true));
				}
				up.pump_once(5000000ull);
			}
			WriteAllBytes(g1Path, liveBytes);
			WriteAllText(commPath, R"({"mode":"mirror","commandId":"cmd-b1","queue":[{"path":"b1_game1.sm4live","cut":false}]})");

			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool reqLaunch = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &reqLaunch));
			CHECK(reqLaunch);

			// Before OnMatchSimStarted -> not stepped yet.
			GameCube::PadStatus pad{};
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == -1);
			CHECK(!Smash4Spectate::TryGetActiveGcInput(0u, pad));

			// BattleScene::OnSimStart calls OnMatchSimStarted() -> Frame 0 MUST be active immediately!
			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 0);
			CHECK(Smash4Spectate::TryGetActiveGcInput(0u, pad));
			CHECK(pad.buttons == 0x0100u);
			CHECK(pad.stickX == static_cast<uint8_t>(128 + 10));

			// Idempotent second call before Frame 0 completes MUST NOT double-advance to Frame 1!
			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 0);
			CHECK(Smash4Spectate::TryGetActiveGcInput(0u, pad));
			CHECK(pad.buttons == 0x0100u);

			// Boundary T1 (after Guest Frame 0 finishes) -> advances to Frame 1!
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 1);
			CHECK(Smash4Spectate::TryGetActiveGcInput(0u, pad));
			CHECK(pad.buttons == 0x0200u);
			CHECK(pad.stickX == static_cast<uint8_t>(128 + 20));

			// Boundary T2 (after Guest Frame 1 finishes) -> advances to Frame 2!
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 2);
			CHECK(Smash4Spectate::TryGetActiveGcInput(0u, pad));
			CHECK(pad.buttons == 0x0400u);
			CHECK(pad.stickX == static_cast<uint8_t>(128 + 30));

			Smash4Spectate::Shutdown();
		}

		// C1 (stale-RTT decay), C2 (rolling 60f rollback decay), and C5 (Game 1 end flushes S4SE
		// WITHOUT /stop; set end / stream switch / abort sends /stop cleanly).
		{
			const fs::path authDir = tmpDir / "auth";
			fs::create_directories(authDir, ec);
			WriteAllText(authDir / "user.json",
				R"({"uid":"u-host-345","playKey":"pk-345-test","connectCode":"HST#345","displayName":"Host345","accountsUrl":"http://127.0.0.1:18080"})");

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(authDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:18080");

			struct QueuedResp
			{
				std::function<void(smash4_online::HttpPostResponse)> cb;
				smash4_online::HttpPostResponse resp;
			};
			std::mutex capMtx;
			std::vector<std::string> urls;
			std::vector<std::string> chunkBodies;
			std::vector<QueuedResp> readyResponses;
			std::vector<std::function<void(smash4_online::HttpPostResponse)>> pendingChunkCbs;
			std::atomic<bool> holdChunks{ false };

			auto drainReady = [&]() {
				for (;;)
				{
					std::vector<QueuedResp> batch;
					{
						std::lock_guard lk(capMtx);
						batch.swap(readyResponses);
					}
					if (batch.empty())
						break;
					for (auto& item : batch)
						item.cb(std::move(item.resp));
				}
			};

			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
				[&](const std::string&,
				    const std::string& url,
				    const std::string& body,
				    const std::vector<std::pair<std::string, std::string>>&,
				    std::function<void(smash4_online::HttpPostResponse)> cb) {
					std::lock_guard lk(capMtx);
					urls.push_back(url);
					if (url.find("/v1/live/offer") != std::string::npos ||
					    url.find("/resume") != std::string::npos)
					{
						readyResponses.push_back({ std::move(cb), { true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} } });
					}
					else if (url.find("/chunk") != std::string::npos)
					{
						chunkBodies.push_back(body);
						if (holdChunks.load(std::memory_order_acquire))
							pendingChunkCbs.push_back(std::move(cb));
						else
							readyResponses.push_back({ std::move(cb), { true, 200, R"({"accepted":true})", {} } });
					}
					else
					{
						readyResponses.push_back({ std::move(cb), { true, 200, R"({"ok":true})", {} } });
					}
				});

			auto countUrl = [&](const char* needle) -> size_t {
				std::lock_guard lk(capMtx);
				size_t n = 0u;
				for (const auto& u : urls)
					if (u.find(needle) != std::string::npos)
						++n;
				return n;
			};

			const auto steadyNowUs = []() -> uint64_t {
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			};

			// C5: Multi-game set (Game 1 with active in-flight chunk -> S4SE still delivered, 0 /stop!
			//     Game 2 on same stream -> 0 /stop! NotifyMatchSessionEnded -> exactly 1 /stop!).
			const auto setup1 = MakeDoublesSetup(0xABCD1234567890EFULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm1{};
			sm1.matchId = "m-345-abcd1234567890ef";
			sm1.gameNumber = 1u;
			sm1.localSlot = 0u;
			sm1.listed = true;
			sm1.mode = "ranked";
			sm1.setupOpt = &setup1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm1);
			drainReady();

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 45; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x4000u + static_cast<uint32_t>(f)));

			// Hold one chunk in flight right when Game 1 ends -> post-game drain MUST STILL enqueue
			// trailing S4SF + S4SE onto the FIFO queue without dropping S4SE or sending /stop!
			holdChunks.store(true, std::memory_order_release);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
			const size_t chunksBeforeEnd = countUrl("/chunk");
			CHECK(chunksBeforeEnd >= 1u);

			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 45u);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			holdChunks.store(false, std::memory_order_release);
			{
				std::vector<std::function<void(smash4_online::HttpPostResponse)>> cbs;
				{
					std::lock_guard lk(capMtx);
					cbs.swap(pendingChunkCbs);
				}
				for (auto& fn : cbs)
					fn({ true, 200, R"({"accepted":true})", {} });
			}
			drainReady();
			// Trailing frames + S4SE were emitted even with an in-flight chunk, and ZERO /stop was sent!
			CHECK(countUrl("/chunk") > chunksBeforeEnd);
			CHECK(countUrl("/stop") == 0u);
			// Verify the wire chunks actually decoded an S4SE kEnd chunk!
			{
				auto decodeB64 = [](const std::string& b64) -> std::vector<uint8_t> {
					static constexpr int8_t kDec[128] = {
						-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
						-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
						-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
						52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
						-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
						15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
						-1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
						41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1
					};
					std::vector<uint8_t> out;
					uint32_t acc = 0u;
					int bits = 0;
					for (unsigned char c : b64)
					{
						if (c == '=' || c >= 128u || kDec[c] < 0)
							continue;
						acc = (acc << 6) | static_cast<uint32_t>(kDec[c]);
						bits += 6;
						if (bits >= 8)
						{
							bits -= 8;
							out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
						}
					}
					return out;
				};
				bool sawEndChunk = false;
				std::lock_guard lk(capMtx);
				for (const auto& cbBody : chunkBodies)
				{
					picojson::value cv;
					if (picojson::parse(cv, cbBody).empty() && cv.is<picojson::object>())
					{
						const auto& co = cv.get<picojson::object>();
						if (auto it = co.find("dataB64"); it != co.end() && it->second.is<std::string>())
						{
							const auto wire = decodeB64(it->second.get<std::string>());
							smash4_online::SpectateChunk decoded{};
							size_t consumed = 0u;
							if (smash4_online::decode_spectate_chunk(wire.data(), wire.size(), decoded, &consumed) ==
							        smash4_online::SpectateDecodeStatus::kOk &&
							    decoded.header.kind == smash4_online::SpectateChunkKind::kEnd)
							{
								sawEndChunk = true;
							}
						}
					}
				}
				CHECK(sawEndChunk);
			}

			// Game 2 on same stream starts cleanly and ends -> still 0 /stop!
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm2 = sm1;
			sm2.gameNumber = 2u;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm2);
			drainReady();
			CHECK(countUrl("/stop") == 0u);
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 20u);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReady();
			CHECK(countUrl("/stop") == 0u);

			// Set end via NotifyMatchSessionEnded() -> sends EXACTLY ONE /stop!
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			drainReady();
			CHECK(countUrl("/v1/live/s4_345_abcd1234567890ef/stop") == 1u);
			// Calling NotifyMatchSessionEnded() again MUST NOT duplicate /stop!
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			drainReady();
			CHECK(countUrl("/v1/live/s4_345_abcd1234567890ef/stop") == 1u);

			// Stream switch without NotifyMatchSessionEnded MUST send /stop for the previous stream!
			{
				std::lock_guard lk(capMtx);
				urls.clear();
				chunkBodies.clear();
			}
			ForGloryOnline::CoreBackend::SpectateMatchMeta smOld = sm1;
			smOld.matchId = "m-346-1111222233334444";
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smOld);
			drainReady();
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReady();
			CHECK(countUrl("/stop") == 0u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta smNew = sm1;
			smNew.matchId = "m-347-5555666677778888";
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smNew);
			drainReady();
			CHECK(countUrl("/v1/live/s4_346_1111222233334444/stop") == 1u);
			CHECK(countUrl("/v1/live/s4_347_5555666677778888/stop") == 0u);
			ForGloryOnline::CoreBackend::SpectateAbortWatch();
			drainReady();
			CHECK(countUrl("/v1/live/s4_347_5555666677778888/stop") == 1u);

			// C2: Monotonic cumulative maxRollbackDepth=5 MUST NOT stick permanently!
			// A transient 5f rollback at simFrame=100 pauses with kRollback, then decays back to 0
			// after 60 clean frames (simFrame=160) even while cumulative maxRollbackDepth remains 5,
			// allowing clean /resume without an infinite 4s futile-pause loop!
			{
				std::lock_guard lk(capMtx);
				urls.clear();
				pendingChunkCbs.clear();
				holdChunks.store(false, std::memory_order_release);
			}
			ForGloryOnline::CoreBackend::SpectateMatchMeta smC2 = sm1;
			smC2.matchId = "m-348-abcd1234567890ef";
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smC2);
			drainReady();

			const uint64_t tC2 = steadyNowUs();
			smash4_online::SpectateLinkTelemetry telC2{};
			// Clean start at simFrame=10
			ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
				tC2, 20.0f, /*simFrame=*/10u, /*rbTrig=*/0u, /*rbFrames=*/0u, /*maxRb=*/0u, /*stallMs=*/0u, &telC2);
			CHECK(telC2.recent_rollback_depth == 0u);

			// Single 5f rollback spike at simFrame=100 -> recent_rollback_depth == 5 -> pauses with kRollback!
			ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
				tC2 + 100'000ull, 20.0f, /*simFrame=*/100u, /*rbTrig=*/1u, /*rbFrames=*/5u, /*maxRb=*/5u, /*stallMs=*/0u, &telC2);
			CHECK(telC2.recent_rollback_depth == 5u);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(tC2 + 200'000ull);
			drainReady();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion);
			CHECK(countUrl("/pause") == 1u);

			// 60 clean frames later (simFrame=160): cumulative maxRollbackDepth is STILL 5,
			// but rolling 60f recent_rollback_depth MUST decay back to 0!
			ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
				tC2 + 1'200'000ull, 20.0f, /*simFrame=*/160u, /*rbTrig=*/1u, /*rbFrames=*/5u, /*maxRb=*/5u, /*stallMs=*/0u, &telC2);
			CHECK(telC2.recent_rollback_depth == 0u);

			// Pump across clean_resume_ms (5s): uploader MUST resume cleanly and stay unpaused!
			ForGloryOnline::CoreBackend::SpectatePumpOnce(tC2 + 1'300'000ull);
			drainReady();
			ForGloryOnline::CoreBackend::SpectatePumpOnce(tC2 + 7'000'000ull);
			drainReady();
			CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion);
			CHECK(countUrl("/resume") >= 1u);
			CHECK(countUrl("/pause") == 1u); // No re-pause loop!

			ForGloryOnline::CoreBackend::SpectateAbortWatch();
			drainReady();

			// C1: Stale HTTPS ingest RTT spike MUST expire when no HTTP requests complete while paused,
			// allowing clean /resume instead of permanent kLedbatDelay deadlock!
			{
				std::lock_guard lk(capMtx);
				urls.clear();
				pendingChunkCbs.clear();
				holdChunks.store(true, std::memory_order_release);
			}
			ForGloryOnline::CoreBackend::SpectateMatchMeta smC1 = sm1;
			smC1.matchId = "m-349-abcd1234567890ef";
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smC1);
			drainReady();

			for (int32_t f = 0; f < 90; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x5000u + static_cast<uint32_t>(f)));

			const uint64_t t0 = steadyNowUs();
			// Chunk 1 completes immediately (~1ms baseline RTT)
			ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 500'000ull);
			{
				std::vector<std::function<void(smash4_online::HttpPostResponse)>> cbs;
				{
					std::lock_guard lk(capMtx);
					cbs.swap(pendingChunkCbs);
				}
				CHECK(cbs.size() == 1u);
				for (auto& fn : cbs)
					fn({ true, 200, R"({"accepted":true})", {} });
			}
			// Chunk 2 takes ~60ms (> 25ms LEDBAT delay) -> triggers kLedbatDelay pause + /pause!
			ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'000'000ull);
			std::this_thread::sleep_for(std::chrono::milliseconds(60));
			{
				std::vector<std::function<void(smash4_online::HttpPostResponse)>> cbs;
				{
					std::lock_guard lk(capMtx);
					cbs.swap(pendingChunkCbs);
				}
				CHECK(cbs.size() == 1u);
				for (auto& fn : cbs)
					fn({ true, 200, R"({"accepted":true})", {} });
			}
			const uint64_t tAfterSpike = steadyNowUs();
			smash4_online::SpectateLinkTelemetry telBeforeDecay{};
			ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
				tAfterSpike + 100'000ull, 20.0f, 10u, 0u, 0u, 0u, 0u, &telBeforeDecay);
			CHECK(telBeforeDecay.ingest_rtt_ms >= 30.0f);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(tAfterSpike + 100'000ull);
			drainReady();
			const bool pausedOnSpike = ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion;

			// With ZERO further HTTP completions across idle/paused ticks, stale ingest RTT MUST expire
			// to 0.0f after kIngestRttStaleUs (2s), clearing LEDBAT delay and resuming cleanly if paused!
			smash4_online::SpectateLinkTelemetry telAfterDecay{};
			ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
				tAfterSpike + 2'500'000ull, 20.0f, 160u, 0u, 0u, 0u, 0u, &telAfterDecay);
			CHECK(telAfterDecay.ingest_rtt_ms == 0.0f);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(tAfterSpike + 2'500'000ull);
			drainReady();
			ForGloryOnline::CoreBackend::SpectatePumpOnce(tAfterSpike + 5'500'000ull);
			drainReady();
			const auto statsAfterDecay = ForGloryOnline::CoreBackend::GetSpectateUploaderStats();
			CHECK(!statsAfterDecay.paused_for_congestion);
			CHECK(statsAfterDecay.ledbat_queuing_delay_ms == 0.0f);
			if (pausedOnSpike)
				CHECK(countUrl("/resume") >= 1u);

			ForGloryOnline::CoreBackend::SpectateAbortWatch();
			drainReady();
			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
			ForGloryOnline::CoreBackend::Shutdown();
		}

		fs::remove_all(tmpDir, ec);
	}

	// P1 #3: postGameDrain MUST pump queued chunks asynchronously (<= 1-2 in flight)
	// instead of flooding the 32-item g_httpQueue synchronously, preserving 0 evictions,
	// unrelated non-spectate POSTs, and 100% FIFO delivery of all 50+ chunks + S4SE!
	void TestP1PostGameDrainAsyncFifo50ChunksNoOverflow()
	{
		std::cout << "[Test] P1 #3: Async postGameDrain (50+ chunks) never overflows 32-item g_httpQueue and preserves FIFO + non-spectate POSTs\n";
		TestNet::Socket ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK(ls != TestNet::kInvalidSocket);
		if (ls == TestNet::kInvalidSocket)
			return;
		int reuse = 1;
		::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(0);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
		CHECK(::listen(ls, 16) == 0);
		sockaddr_in bound{};
		TestNet::SockLen blen = sizeof(bound);
		CHECK(::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t port = ntohs(bound.sin_port);

		std::mutex srvMtx;
		std::condition_variable srvCv;
		bool releaseFirstChunk = false;
		bool firstChunkHeld = false;
		bool sawOffer = false;
		bool sawRankedReport = false;
		std::vector<std::string> chunkBodies;
		std::atomic<bool> stopSrv{ false };

		auto readHttpReq = [](TestNet::Socket conn) -> std::string {
			TestNet::SetRecvTimeoutMs(conn, 1500);
			std::string raw;
			char buf[4096]{};
			size_t headerEnd = std::string::npos;
			size_t contentLen = 0u;
			for (;;)
			{
				const int n = ::recv(conn, buf, sizeof(buf), 0);
				if (n <= 0)
					break;
				raw.append(buf, static_cast<size_t>(n));
				if (headerEnd == std::string::npos)
				{
					headerEnd = raw.find("\r\n\r\n");
					if (headerEnd != std::string::npos)
					{
						const std::string hdrs = raw.substr(0u, headerEnd);
						size_t p = hdrs.find("Content-Length:");
						if (p == std::string::npos)
							p = hdrs.find("content-length:");
						if (p != std::string::npos)
						{
							const size_t vStart = hdrs.find_first_not_of(" \t", p + 15u);
							if (vStart != std::string::npos)
								contentLen = static_cast<size_t>(std::strtoull(hdrs.c_str() + vStart, nullptr, 10));
						}
					}
				}
				if (headerEnd != std::string::npos && raw.size() >= headerEnd + 4u + contentLen)
					break;
			}
			return raw;
		};

		std::thread srv([&] {
			while (!stopSrv.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 15'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) > 0)
				{
					TestNet::Socket conn = ::accept(ls, nullptr, nullptr);
					if (conn != TestNet::kInvalidSocket)
					{
						const std::string req = readHttpReq(conn);
						const size_t bodyPos = req.find("\r\n\r\n");
						const std::string body = (bodyPos != std::string::npos) ? req.substr(bodyPos + 4u) : std::string{};
						std::string replyBody = R"({"ok":true})";
						if (req.find("/v1/live/offer") != std::string::npos)
						{
							replyBody = R"({"role":"primary","fromFrame":0,"rateBps":24576})";
							{
								std::lock_guard lk(srvMtx);
								sawOffer = true;
							}
							srvCv.notify_all();
						}
						else if (req.find("/v1/ranked/report-game") != std::string::npos)
						{
							{
								std::lock_guard lk(srvMtx);
								sawRankedReport = true;
							}
							srvCv.notify_all();
						}
						else if (req.find("/chunk") != std::string::npos)
						{
							replyBody = R"({"accepted":true})";
							std::unique_lock lk(srvMtx);
							chunkBodies.push_back(body);
							if (!firstChunkHeld)
							{
								firstChunkHeld = true;
								srvCv.notify_all();
								srvCv.wait_for(lk, std::chrono::seconds(5), [&] {
									return releaseFirstChunk || stopSrv.load(std::memory_order_acquire);
								});
							}
							else
							{
								srvCv.notify_all();
							}
						}
						const std::string resp =
							"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
							std::to_string(replyBody.size()) + "\r\nConnection: close\r\n\r\n" + replyBody;
						(void)::send(conn, resp.c_str(), static_cast<int>(resp.size()), 0);
						TestNet::CloseSocket(conn);
					}
				}
			}
			TestNet::CloseSocket(ls);
		});

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_drain50_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
		WriteAllText(tmpDir / "user.json",
			std::string(R"({"uid":"u-drain50","playKey":"pk-drain50","connectCode":"DRN#050","displayName":"Drain50","accountsUrl":")") +
			baseUrl + R"("})");

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, baseUrl);

		const auto setup = MakeDoublesSetup(0x5050505012345678ULL, 1u);
		ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
		sm.matchId = "m-550-5050505012345678";
		sm.gameNumber = 1u;
		sm.localSlot = 0u;
		sm.listed = true;
		sm.mode = "ranked";
		sm.setupOpt = &setup;
		ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);

		{
			std::unique_lock lk(srvMtx);
			CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] { return sawOffer; }));
		}
		// Give the HTTP worker callback a brief moment to apply role=primary.
		const auto tRole = std::chrono::steady_clock::now();
		while (ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role != smash4_online::SpectateRole::kPrimary &&
		       std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tRole).count() < 2000)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

		// Push 55 chunks worth of neutral frames (1650 frames; XOR-RLE keeps each chunk ~45 B so
		// all 55 S4SF chunks fit inside the 8 KiB send_queue_ without drop-oldest eviction!).
		std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
		for (int32_t f = 0; f < 1650; ++f)
			CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x6000u + static_cast<uint32_t>(f)));

		const auto steadyNowUs = []() -> uint64_t {
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		};
		// Pump once: sends chunk 0 (S4SH), which the server holds in flight while 55 S4SF chunks
		// remain queued in SpectateUploader::send_queue_.
		ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
		{
			std::unique_lock lk(srvMtx);
			CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] { return firstChunkHeld; }));
		}

		// Enqueue a non-spectate ranked POST right before postGameDrain; MUST NOT be evicted!
		ForGloryOnline::CoreBackend::Detail::ResetHttpQueueEvictedCountForTest();
		ForGloryOnline::CoreBackend::Detail::EnqueueHttpRequestAsync(
			"POST",
			baseUrl + "/v1/ranked/report-game",
			R"({"matchId":"m-550-5050505012345678","game":1})",
			{ { "Content-Type", "application/json" } },
			{},
			4000u);

		// End game -> triggers postGameDrain for 55 queued S4SF chunks + S4SE (56 items > 32 cap)!
		ForGloryOnline::CoreBackend::SpectateEndGame();
		const uint64_t evictedImmediately = ForGloryOnline::CoreBackend::Detail::GetHttpQueueEvictedCountForTest();
		const size_t queueDepthImmediately = ForGloryOnline::CoreBackend::Detail::GetHttpQueueSizeForTest();
		CHECK(evictedImmediately == 0u);
		CHECK(queueDepthImmediately <= 4u);

		// Release the held first chunk and wait for all 57 chunks (1 S4SH + 55 S4SF + 1 S4SE)
		// AND the non-spectate /v1/ranked/report-game POST to finish!
		{
			std::lock_guard lk(srvMtx);
			releaseFirstChunk = true;
		}
		srvCv.notify_all();

		{
			std::unique_lock lk(srvMtx);
			CHECK(srvCv.wait_for(lk, std::chrono::seconds(15), [&] {
				return sawRankedReport && chunkBodies.size() >= 57u;
			}));
		}
		CHECK(ForGloryOnline::CoreBackend::Detail::GetHttpQueueEvictedCountForTest() == 0u);

		// Decode every delivered chunk and verify 100% FIFO order: S4SH -> 55 contiguous S4SF -> S4SE!
		auto decodeB64 = [](const std::string& b64) -> std::vector<uint8_t> {
			static constexpr int8_t kDec[128] = {
				-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
				-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
				-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
				52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
				-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
				15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
				-1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
				41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1
			};
			std::vector<uint8_t> out;
			uint32_t acc = 0u;
			int bits = 0;
			for (unsigned char c : b64)
			{
				if (c == '=' || c >= 128u || kDec[c] < 0)
					continue;
				acc = (acc << 6) | static_cast<uint32_t>(kDec[c]);
				bits += 6;
				if (bits >= 8)
				{
					bits -= 8;
					out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
				}
			}
			return out;
		};

		std::vector<std::string> bodiesCopy;
		bool rankedOk = false;
		{
			std::lock_guard lk(srvMtx);
			bodiesCopy = chunkBodies;
			rankedOk = sawRankedReport;
		}
		CHECK(rankedOk);
		CHECK(bodiesCopy.size() == 57u);
		uint32_t expectedSeq = 0u;
		int32_t expectedFrame = 0;
		bool sawHeader = false;
		uint32_t frameChunks = 0u;
		bool sawEnd = false;
		for (size_t idx = 0u; idx < bodiesCopy.size(); ++idx)
		{
			picojson::value cv;
			CHECK(picojson::parse(cv, bodiesCopy[idx]).empty() && cv.is<picojson::object>());
			if (!cv.is<picojson::object>())
				continue;
			const auto& co = cv.get<picojson::object>();
			const auto it = co.find("dataB64");
			CHECK(it != co.end() && it->second.is<std::string>());
			if (it == co.end() || !it->second.is<std::string>())
				continue;
			const auto wire = decodeB64(it->second.get<std::string>());
			smash4_online::SpectateChunk decoded{};
			size_t consumed = 0u;
			CHECK(smash4_online::decode_spectate_chunk(wire.data(), wire.size(), decoded, &consumed) ==
			      smash4_online::SpectateDecodeStatus::kOk);
			CHECK(decoded.header.chunk_seq == expectedSeq);
			++expectedSeq;
			if (idx == 0u)
			{
				CHECK(decoded.header.kind == smash4_online::SpectateChunkKind::kHeader);
				sawHeader = (decoded.header.kind == smash4_online::SpectateChunkKind::kHeader);
			}
			else if (idx + 1u == bodiesCopy.size())
			{
				CHECK(decoded.header.kind == smash4_online::SpectateChunkKind::kEnd);
				sawEnd = (decoded.header.kind == smash4_online::SpectateChunkKind::kEnd);
			}
			else
			{
				CHECK(decoded.header.kind == smash4_online::SpectateChunkKind::kFrames);
				CHECK(decoded.frame_chunk.first_frame == expectedFrame);
				expectedFrame += static_cast<int32_t>(decoded.frame_chunk.frame_count);
				++frameChunks;
			}
		}
		CHECK(sawHeader);
		CHECK(frameChunks == 55u);
		CHECK(expectedFrame == 1650);
		CHECK(sawEnd);

		ForGloryOnline::CoreBackend::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		TestEnv::Set("FORGLORY_DISABLE_CHAT", "");
		stopSrv.store(true, std::memory_order_release);
		srv.join();
		fs::remove_all(tmpDir, ec);
	}

	// P1 #4 (empty/missing 1.sm4live with cut=true, streamOver=true, closeOnEnd=true after
	// BaseSnapshot must NOT hang in "loading") + P2 #7 (short <60f cut=true drain must report
	// LIVE / "playing" instead of BUFFERING / "waiting" while draining!).
	void TestP1EmptyCutPostBaseSnapshotAndP2ShortCutPill()
	{
		std::cout << "[Test] P1 #4 (empty/missing cut post-BaseSnapshot close/advance) + P2 #7 (short <60f cut drain LIVE/playing)\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_p1_4_p2_7_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		// P1 #4a: Missing/empty 1.sm4live with cut=true, streamOver=true, closeOnEnd=true.
		// Before BaseSnapshot (launchReady=false) -> "loading".
		// After BaseSnapshot (launchReady=true) -> MUST transition cleanly to "close" / kEnded!
		{
			const fs::path commPath = tmpDir / "p14a_comm.json";
			const fs::path statusPath = tmpDir / "p14a_comm.json.status.json";
			const fs::path missingG1 = tmpDir / "missing_1.sm4live";

			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-p14a");
			root["streamOver"] = picojson::value(true);
			root["closeOnEnd"] = picojson::value(true);
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(missingG1.string());
			q0["cut"] = picojson::value(true);
			q.emplace_back(std::move(q0));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());

			Smash4Spectate::InitWithCommPathForTest(commPath);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/false, /*inMatch=*/false));
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "loading");
				CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kLoading);
			}

			// BaseSnapshot is now ready and missing_1.sm4live was tailed (!is_header_armed, ahead==0):
			// Enters 5s end countdown ("ended") and emits "close" cleanly once 5s elapses!
			Smash4Spectate::SetTestClockMsForTest(30000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false));
			CHECK(Smash4Spectate::GetOverlaySnapshot().endCountdownActive);
			Smash4Spectate::SetTestClockMsForTest(35000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false));
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
				CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded);
			}
			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
		}

		// P1 #4b: Empty 1.sm4live (cut=true) followed by valid queued 2.sm4live after BaseSnapshot
		// MUST advance cleanly to Game 2 and launch it instead of sticking in "loading"!
		{
			const fs::path commPath = tmpDir / "p14b_comm.json";
			const fs::path emptyG1 = tmpDir / "empty_1.sm4live";
			const fs::path validG2 = tmpDir / "valid_2.sm4live";
			WriteAllBytes(emptyG1, {});
			WriteAllBytes(validG2, BuildSm4LiveBytes(4196250780u, 2u, 120u, /*includeEnd=*/false, 0x2222333344445555ULL));

			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-p14b");
			root["streamOver"] = picojson::value(true);
			root["closeOnEnd"] = picojson::value(true);
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(emptyG1.string());
			q0["cut"] = picojson::value(true);
			q.emplace_back(std::move(q0));
			picojson::object q1;
			q1["path"] = picojson::value(validG2.string());
			q1["cut"] = picojson::value(false);
			q.emplace_back(std::move(q1));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());

			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool launched = false;
			Smash4Online::MatchSetup setupOut{};
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched, &setupOut));
			CHECK(launched);
			CHECK(Smash4Spectate::GetOverlaySnapshot().gameNumber == 2u);
			Smash4Spectate::Shutdown();
		}

		// P2 #7: Short cut=true file (<60f, no S4SE) MUST report LIVE / "playing" while draining
		// (NOT BUFFERING / "waiting") until ahead == 0!
		{
			Smash4Spectate::SpectateStatusInputs in{};
			in.matchLaunchedForCurrentFile = true;
			in.curCut = true;
			in.bufferedAheadFrames = 30u;
			in.clientPhase = smash4_online::SpectatePlaybackPhase::kBufferingInitial;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "playing");
			in.curCut = false;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(in)) == "waiting");

			const fs::path commPath = tmpDir / "p27_comm.json";
			const fs::path statusPath = tmpDir / "p27_comm.json.status.json";
			const fs::path shortG1 = tmpDir / "short_30f.sm4live";
			WriteAllBytes(shortG1, BuildSm4LiveBytes(4196250781u, 1u, 30u, /*includeEnd=*/false, 0x3333444455556666ULL));
			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-p27");
			root["streamOver"] = picojson::value(true);
			root["closeOnEnd"] = picojson::value(true);
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(shortG1.string());
			q0["cut"] = picojson::value(true);
			q.emplace_back(std::move(q0));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());

			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();

			// Mid-drain (frame 10 of 30, ahead > 0): pill MUST be kLive and status MUST be "playing"!
			for (int i = 0; i < 10; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kLive);
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "playing");
			}

			// Drain remaining frames -> holds final frame for 5s countdown, then emits "close" and kEnded!
			Smash4Spectate::SetTestClockMsForTest(40000u);
			for (int i = 0; i < 25; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 29);
			CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded);
			CHECK(Smash4Spectate::GetOverlaySnapshot().endCountdownActive);
			Smash4Spectate::SetTestClockMsForTest(45000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
			}
			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
		}

		fs::remove_all(tmpDir, ec);
	}

	// P1 #1: Queued POST /v1/live/{id}/stop sitting in g_spectateDrainQueue behind draining
	// S4SF/S4SE chunks MUST still be delivered when Shutdown() (post-set close) or a stream
	// switch (switchingStreams == true) clears the drain queue, while keeping g_httpWorker
	// cleanly stopped after Shutdown().
	void TestP1PostSetCloseAndSwitchPreserveQueuedStop()
	{
		std::cout << "[Test] P1 #1: Queued /stop in g_spectateDrainQueue survives post-set Shutdown() and stream switch\n";
		TestNet::Socket ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK(ls != TestNet::kInvalidSocket);
		if (ls == TestNet::kInvalidSocket)
			return;
		int reuse = 1;
		::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(0);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
		CHECK(::listen(ls, 16) == 0);
		sockaddr_in bound{};
		TestNet::SockLen blen = sizeof(bound);
		CHECK(::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t port = ntohs(bound.sin_port);

		std::mutex srvMtx;
		std::condition_variable srvCv;
		bool holdNextChunk = false;
		bool chunkHeld = false;
		bool releaseHeldChunk = false;
		std::vector<std::string> requestPaths;
		std::atomic<bool> stopSrv{ false };

		auto readHttpReq = [](TestNet::Socket conn) -> std::string {
			TestNet::SetRecvTimeoutMs(conn, 1500);
			std::string raw;
			char buf[4096]{};
			size_t headerEnd = std::string::npos;
			size_t contentLen = 0u;
			for (;;)
			{
				const int n = ::recv(conn, buf, sizeof(buf), 0);
				if (n <= 0)
					break;
				raw.append(buf, static_cast<size_t>(n));
				if (headerEnd == std::string::npos)
				{
					headerEnd = raw.find("\r\n\r\n");
					if (headerEnd != std::string::npos)
					{
						const std::string hdrs = raw.substr(0u, headerEnd);
						size_t p = hdrs.find("Content-Length:");
						if (p == std::string::npos)
							p = hdrs.find("content-length:");
						if (p != std::string::npos)
						{
							const size_t vStart = hdrs.find_first_not_of(" \t", p + 15u);
							if (vStart != std::string::npos)
								contentLen = static_cast<size_t>(std::strtoull(hdrs.c_str() + vStart, nullptr, 10));
						}
					}
				}
				if (headerEnd != std::string::npos && raw.size() >= headerEnd + 4u + contentLen)
					break;
			}
			return raw;
		};

		auto extractPath = [](const std::string& raw) -> std::string {
			const size_t sp1 = raw.find(' ');
			if (sp1 == std::string::npos)
				return {};
			const size_t sp2 = raw.find(' ', sp1 + 1u);
			if (sp2 == std::string::npos)
				return {};
			return raw.substr(sp1 + 1u, sp2 - sp1 - 1u);
		};

		std::thread srv([&] {
			std::vector<std::thread> connThreads;
			while (!stopSrv.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 15'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) > 0)
				{
					TestNet::Socket conn = ::accept(ls, nullptr, nullptr);
					if (conn != TestNet::kInvalidSocket)
					{
						connThreads.emplace_back([&, conn]() {
							const std::string req = readHttpReq(conn);
							const std::string path = extractPath(req);
							std::string replyBody = R"({"ok":true})";
							if (path.find("/v1/live/offer") != std::string::npos)
							{
								replyBody = R"({"role":"primary","fromFrame":0,"rateBps":24576})";
								{
									std::lock_guard lk(srvMtx);
									requestPaths.push_back(path);
								}
								srvCv.notify_all();
							}
							else if (path.find("/chunk") != std::string::npos)
							{
								replyBody = R"({"accepted":true})";
								std::unique_lock lk(srvMtx);
								requestPaths.push_back(path);
								if (holdNextChunk)
								{
									holdNextChunk = false;
									chunkHeld = true;
									srvCv.notify_all();
									srvCv.wait_for(lk, std::chrono::seconds(5), [&] {
										return releaseHeldChunk || stopSrv.load(std::memory_order_acquire);
									});
								}
								else
								{
									srvCv.notify_all();
								}
							}
							else if (!path.empty())
							{
								{
									std::lock_guard lk(srvMtx);
									requestPaths.push_back(path);
								}
								srvCv.notify_all();
							}
							const std::string resp =
								"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
								std::to_string(replyBody.size()) + "\r\nConnection: close\r\n\r\n" + replyBody;
							(void)::send(conn, resp.c_str(), static_cast<int>(resp.size()), 0);
							TestNet::CloseSocket(conn);
						});
					}
				}
			}
			for (auto& t : connThreads)
			{
				if (t.joinable())
					t.join();
			}
			TestNet::CloseSocket(ls);
		});

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_queued_stop_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
		WriteAllText(tmpDir / "user.json",
			std::string(R"({"uid":"u-qstop","playKey":"pk-qstop","connectCode":"STP#601","displayName":"QueuedStop","accountsUrl":")") +
			baseUrl + R"("})");

		const auto steadyNowUs = []() -> uint64_t {
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		};

		auto waitForPrimary = [&]() {
			const auto t0 = std::chrono::steady_clock::now();
			while (ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role != smash4_online::SpectateRole::kPrimary &&
			       std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 3000)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		};

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);

		// Subtest A: Post-set Shutdown() while /stop is queued behind S4SF + S4SE in g_spectateDrainQueue.
		{
			{
				std::lock_guard lk(srvMtx);
				requestPaths.clear();
				holdNextChunk = true;
				chunkHeld = false;
				releaseHeldChunk = false;
			}
			ForGloryOnline::CoreBackend::Detail::ResetLastSpectateStopTimeoutMsForTest();
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43114u, baseUrl);

			const auto setup1 = MakeDoublesSetup(0x1111222233334444ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm1{};
			sm1.matchId = "m-601-1111222233334444";
			sm1.gameNumber = 1u;
			sm1.localSlot = 0u;
			sm1.listed = true;
			sm1.mode = "ranked";
			sm1.setupOpt = &setup1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm1);
			waitForPrimary();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 60; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x6100u + static_cast<uint32_t>(f)));

			// Hold S4SH in flight so NotifyMatchSessionEnded() queues S4SF + S4SE + /stop in g_spectateDrainQueue.
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
			{
				std::unique_lock lk(srvMtx);
				CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] { return chunkHeld; }));
			}

			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			// Close immediately BEFORE the drain queue finishes: /stop MUST still be delivered,
			// and Shutdown() must leave g_httpWorker cleanly joined (not respawned).
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);

			{
				std::lock_guard lk(srvMtx);
				releaseHeldChunk = true;
			}
			srvCv.notify_all();

			bool sawStop1 = false;
			{
				std::lock_guard lk(srvMtx);
				for (const auto& p : requestPaths)
				{
					if (p == "/v1/live/s4_601_1111222233334444/stop")
						sawStop1 = true;
				}
			}
			CHECK(sawStop1);
			CHECK(ForGloryOnline::CoreBackend::Detail::GetLastSpectateStopTimeoutMsForTest() == 2000u);
			CHECK(!ForGloryOnline::CoreBackend::Detail::IsHttpWorkerJoinableForTest());
		}

		// Subtest B: Immediate stream switch while previous set's /stop is still queued in g_spectateDrainQueue.
		{
			{
				std::lock_guard lk(srvMtx);
				requestPaths.clear();
				holdNextChunk = true;
				chunkHeld = false;
				releaseHeldChunk = false;
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43115u, baseUrl);

			const auto setup2 = MakeDoublesSetup(0x2222333344445555ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm2{};
			sm2.matchId = "m-602-2222333344445555";
			sm2.gameNumber = 1u;
			sm2.localSlot = 0u;
			sm2.listed = true;
			sm2.mode = "ranked";
			sm2.setupOpt = &setup2;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm2);
			waitForPrimary();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 60; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x6200u + static_cast<uint32_t>(f)));

			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
			{
				std::unique_lock lk(srvMtx);
				CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] { return chunkHeld; }));
			}

			// End set 2 -> queues S4SF + S4SE + stopItem for stream 602.
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();

			// Immediately start a brand-new stream 603 before stream 602's drain finishes!
			const auto setup3 = MakeDoublesSetup(0x3333444455556666ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm3{};
			sm3.matchId = "m-603-3333444455556666";
			sm3.gameNumber = 1u;
			sm3.localSlot = 0u;
			sm3.listed = true;
			sm3.mode = "ranked";
			sm3.setupOpt = &setup3;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm3);

			{
				std::lock_guard lk(srvMtx);
				releaseHeldChunk = true;
			}
			srvCv.notify_all();

			{
				std::unique_lock lk(srvMtx);
				CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] {
					bool sawStop602 = false;
					int offerCount = 0;
					for (const auto& p : requestPaths)
					{
						if (p == "/v1/live/s4_602_2222333344445555/stop")
							sawStop602 = true;
						if (p == "/v1/live/offer")
							++offerCount;
					}
					return sawStop602 && offerCount >= 2;
				}));
			}

			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			CHECK(!ForGloryOnline::CoreBackend::Detail::IsHttpWorkerJoinableForTest());
		}

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "");
		stopSrv.store(true, std::memory_order_release);
		srv.join();
		fs::remove_all(tmpDir, ec);
	}

	// P1 #2: Starting Game 2 on the same stream while Game 1 is still draining S4SF + S4SE in
	// g_spectateDrainQueue MUST enqueue Game 2's POST /v1/live/offer behind G1_S4SE so wire order
	// is strictly G1_S4SF... -> G1_S4SE -> G2 /offer -> G2_S4SH -> G2_S4SF(first_frame=0).
	// Also verifies a queued Game 2 /offer is cleanly discarded on stream switch before dispatch.
	void TestP1SameStreamGame2OfferFifoBehindGame1Drain()
	{
		std::cout << "[Test] P1 #2: Same-stream Game 2 /offer queues strictly behind G1 S4SF/S4SE (zero Frame-0 desync) and discards cleanly on switch\n";
		TestNet::Socket ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK(ls != TestNet::kInvalidSocket);
		if (ls == TestNet::kInvalidSocket)
			return;
		int reuse = 1;
		::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(0);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
		CHECK(::listen(ls, 16) == 0);
		sockaddr_in bound{};
		TestNet::SockLen blen = sizeof(bound);
		CHECK(::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t port = ntohs(bound.sin_port);

		auto decodeB64 = [](const std::string& b64) -> std::vector<uint8_t> {
			static constexpr int8_t kDec[128] = {
				-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
				-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
				-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
				52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
				-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
				15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
				-1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
				41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1
			};
			std::vector<uint8_t> out;
			uint32_t acc = 0u;
			int bits = 0;
			for (unsigned char c : b64)
			{
				if (c == '=' || c >= 128u || kDec[c] < 0)
					continue;
				acc = (acc << 6) | static_cast<uint32_t>(kDec[c]);
				bits += 6;
				if (bits >= 8)
				{
					bits -= 8;
					out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
				}
			}
			return out;
		};

		struct WireEvent
		{
			std::string path;
			std::string body;
			bool hasChunk = false;
			smash4_online::SpectateChunkKind chunkKind = smash4_online::SpectateChunkKind::kHeader;
			int32_t firstFrame = -1;
			uint32_t frameCount = 0u;
			uint32_t headerGameNumber = 0u;
		};

		std::mutex srvMtx;
		std::condition_variable srvCv;
		bool holdNextChunk = false;
		bool chunkHeld = false;
		bool releaseHeldChunk = false;
		bool gameInProgress = false;
		int32_t nextExpectedFrame = 0;
		std::vector<WireEvent> wireEvents;
		std::atomic<bool> stopSrv{ false };

		auto readHttpReq = [](TestNet::Socket conn) -> std::string {
			TestNet::SetRecvTimeoutMs(conn, 1500);
			std::string raw;
			char buf[4096]{};
			size_t headerEnd = std::string::npos;
			size_t contentLen = 0u;
			for (;;)
			{
				const int n = ::recv(conn, buf, sizeof(buf), 0);
				if (n <= 0)
					break;
				raw.append(buf, static_cast<size_t>(n));
				if (headerEnd == std::string::npos)
				{
					headerEnd = raw.find("\r\n\r\n");
					if (headerEnd != std::string::npos)
					{
						const std::string hdrs = raw.substr(0u, headerEnd);
						size_t p = hdrs.find("Content-Length:");
						if (p == std::string::npos)
							p = hdrs.find("content-length:");
						if (p != std::string::npos)
						{
							const size_t vStart = hdrs.find_first_not_of(" \t", p + 15u);
							if (vStart != std::string::npos)
								contentLen = static_cast<size_t>(std::strtoull(hdrs.c_str() + vStart, nullptr, 10));
						}
					}
				}
				if (headerEnd != std::string::npos && raw.size() >= headerEnd + 4u + contentLen)
					break;
			}
			return raw;
		};

		auto extractPath = [](const std::string& raw) -> std::string {
			const size_t sp1 = raw.find(' ');
			if (sp1 == std::string::npos)
				return {};
			const size_t sp2 = raw.find(' ', sp1 + 1u);
			if (sp2 == std::string::npos)
				return {};
			return raw.substr(sp1 + 1u, sp2 - sp1 - 1u);
		};

		std::thread srv([&] {
			while (!stopSrv.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 15'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) > 0)
				{
					TestNet::Socket conn = ::accept(ls, nullptr, nullptr);
					if (conn != TestNet::kInvalidSocket)
					{
						const std::string req = readHttpReq(conn);
						const std::string path = extractPath(req);
						const size_t bodyPos = req.find("\r\n\r\n");
						const std::string body = (bodyPos != std::string::npos) ? req.substr(bodyPos + 4u) : std::string{};
						std::string replyBody = R"({"ok":true})";

						if (path == "/v1/live/offer")
						{
							std::lock_guard lk(srvMtx);
							// Mirror mm/src/live.rs: if Game 1 has NOT received S4SE yet, mm is still
							// Playing and returns fromFrame = nextExpectedFrame (non-zero!). Once S4SE
							// transitions the stream to Between, mm returns fromFrame = 0.
							const int32_t fromFrame = gameInProgress ? nextExpectedFrame : 0;
							replyBody = std::string(R"({"role":"primary","fromFrame":)") +
								std::to_string(fromFrame) + R"(,"rateBps":24576})";
							WireEvent ev{};
							ev.path = path;
							ev.body = body;
							wireEvents.push_back(std::move(ev));
							srvCv.notify_all();
						}
						else if (path.find("/chunk") != std::string::npos)
						{
							replyBody = R"({"accepted":true})";
							WireEvent ev{};
							ev.path = path;
							ev.body = body;
							picojson::value cv;
							if (picojson::parse(cv, body).empty() && cv.is<picojson::object>())
							{
								const auto& co = cv.get<picojson::object>();
								const auto it = co.find("dataB64");
								if (it != co.end() && it->second.is<std::string>())
								{
									const auto wire = decodeB64(it->second.get<std::string>());
									smash4_online::SpectateChunk decoded{};
									size_t consumed = 0u;
									if (smash4_online::decode_spectate_chunk(wire.data(), wire.size(), decoded, &consumed) ==
									    smash4_online::SpectateDecodeStatus::kOk)
									{
										ev.hasChunk = true;
										ev.chunkKind = decoded.header.kind;
										if (decoded.header.kind == smash4_online::SpectateChunkKind::kHeader)
											ev.headerGameNumber = decoded.stream_header.game_number;
										else if (decoded.header.kind == smash4_online::SpectateChunkKind::kFrames)
										{
											ev.firstFrame = decoded.frame_chunk.first_frame;
											ev.frameCount = decoded.frame_chunk.frame_count;
										}
									}
								}
							}
							std::unique_lock lk(srvMtx);
							if (ev.hasChunk)
							{
								if (ev.chunkKind == smash4_online::SpectateChunkKind::kHeader)
								{
									gameInProgress = true;
									nextExpectedFrame = 90;
								}
								else if (ev.chunkKind == smash4_online::SpectateChunkKind::kFrames)
								{
									nextExpectedFrame = ev.firstFrame + static_cast<int32_t>(ev.frameCount);
								}
								else if (ev.chunkKind == smash4_online::SpectateChunkKind::kEnd)
								{
									gameInProgress = false;
									nextExpectedFrame = 0;
								}
							}
							wireEvents.push_back(std::move(ev));
							if (holdNextChunk)
							{
								holdNextChunk = false;
								chunkHeld = true;
								srvCv.notify_all();
								srvCv.wait_for(lk, std::chrono::seconds(5), [&] {
									return releaseHeldChunk || stopSrv.load(std::memory_order_acquire);
								});
							}
							else
							{
								srvCv.notify_all();
							}
						}
						else if (!path.empty())
						{
							std::lock_guard lk(srvMtx);
							if (path.find("/stop") != std::string::npos)
							{
								gameInProgress = false;
								nextExpectedFrame = 0;
							}
							WireEvent ev{};
							ev.path = path;
							ev.body = body;
							wireEvents.push_back(std::move(ev));
							srvCv.notify_all();
						}

						const std::string resp =
							"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
							std::to_string(replyBody.size()) + "\r\nConnection: close\r\n\r\n" + replyBody;
						(void)::send(conn, resp.c_str(), static_cast<int>(resp.size()), 0);
						TestNet::CloseSocket(conn);
					}
				}
			}
			TestNet::CloseSocket(ls);
		});

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_g2_offer_fifo_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
		WriteAllText(tmpDir / "user.json",
			std::string(R"({"uid":"u-g2fifo","playKey":"pk-g2fifo","connectCode":"FIF#701","displayName":"Game2Fifo","accountsUrl":")") +
			baseUrl + R"("})");

		const auto steadyNowUs = []() -> uint64_t {
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		};

		auto waitForPrimary = [&]() {
			const auto t0 = std::chrono::steady_clock::now();
			while (ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role != smash4_online::SpectateRole::kPrimary &&
			       std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 5000)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		};

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);

		// Subtest A: Same-stream Game 2 /offer MUST wait behind G1 S4SF + S4SE in exact wire FIFO.
		{
			{
				std::lock_guard lk(srvMtx);
				wireEvents.clear();
				holdNextChunk = true;
				chunkHeld = false;
				releaseHeldChunk = false;
				gameInProgress = false;
				nextExpectedFrame = 0;
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43116u, baseUrl);

			const auto setup1 = MakeDoublesSetup(0x7070707012345678ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm1{};
			sm1.matchId = "m-701-7070707012345678";
			sm1.gameNumber = 1u;
			sm1.localSlot = 0u;
			sm1.listed = true;
			sm1.mode = "ranked";
			sm1.score = { 0u, 0u };
			sm1.setupOpt = &setup1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm1);
			waitForPrimary();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 90; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x7100u + static_cast<uint32_t>(f)));

			// Send Game 1 S4SH and hold it in flight on the server.
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
			{
				std::unique_lock lk(srvMtx);
				CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] { return chunkHeld; }));
			}

			// End Game 1 -> pushes 3 S4SF chunks + S4SE onto g_spectateDrainQueue.
			ForGloryOnline::CoreBackend::SpectateEndGame();

			// Immediately start Game 2 on the SAME stream while Game 1 is still draining!
			const auto setup2 = MakeDoublesSetup(0x7070707012345678ULL, 2u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta sm2 = sm1;
			sm2.gameNumber = 2u;
			sm2.score = { 1u, 0u };
			sm2.setupOpt = &setup2;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm2);

			// Push Game 2 frames 0..29 while Game 1 is still draining.
			for (int32_t f = 0; f < 30; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x7200u + static_cast<uint32_t>(f)));

			// Release Game 1's held S4SH so the entire FIFO drains cleanly.
			{
				std::lock_guard lk(srvMtx);
				releaseHeldChunk = true;
			}
			srvCv.notify_all();

			waitForPrimary();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			// Pump Game 2 so G2_S4SH + G2_S4SF(0..29) are delivered.
			const auto tPump = std::chrono::steady_clock::now();
			while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tPump).count() < 5000)
			{
				ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 2'000'000ull);
				{
					std::lock_guard lk(srvMtx);
					int s4shCount = 0;
					bool sawG2Frames = false;
					for (const auto& ev : wireEvents)
					{
						if (ev.hasChunk && ev.chunkKind == smash4_online::SpectateChunkKind::kHeader)
							++s4shCount;
						else if (s4shCount >= 2 && ev.hasChunk && ev.chunkKind == smash4_online::SpectateChunkKind::kFrames)
							sawG2Frames = true;
					}
					if (s4shCount >= 2 && sawG2Frames)
						break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}

			std::vector<WireEvent> eventsCopy;
			{
				std::lock_guard lk(srvMtx);
				eventsCopy = wireEvents;
			}

			int idxG1Offer = -1;
			int idxG1Header = -1;
			int idxG1LastFrames = -1;
			int idxG1End = -1;
			int idxG2Offer = -1;
			int idxG2Header = -1;
			int idxG2FirstFrames = -1;
			int32_t g2FirstFrameNum = -1;
			int offerCount = 0;
			int headerCount = 0;
			for (int i = 0; i < static_cast<int>(eventsCopy.size()); ++i)
			{
				const auto& ev = eventsCopy[static_cast<size_t>(i)];
				if (ev.path == "/v1/live/offer")
				{
					++offerCount;
					if (offerCount == 1)
						idxG1Offer = i;
					else if (offerCount == 2)
						idxG2Offer = i;
				}
				else if (ev.hasChunk)
				{
					if (ev.chunkKind == smash4_online::SpectateChunkKind::kHeader)
					{
						++headerCount;
						if (headerCount == 1)
							idxG1Header = i;
						else if (headerCount == 2)
							idxG2Header = i;
					}
					else if (ev.chunkKind == smash4_online::SpectateChunkKind::kFrames)
					{
						if (headerCount == 1)
							idxG1LastFrames = i;
						else if (headerCount == 2 && idxG2FirstFrames < 0)
						{
							idxG2FirstFrames = i;
							g2FirstFrameNum = ev.firstFrame;
						}
					}
					else if (ev.chunkKind == smash4_online::SpectateChunkKind::kEnd && idxG1End < 0)
					{
						idxG1End = i;
					}
				}
			}

			CHECK(idxG1Offer >= 0);
			CHECK(idxG1Header > idxG1Offer);
			CHECK(idxG1LastFrames > idxG1Header);
			CHECK(idxG1End > idxG1LastFrames);
			CHECK(idxG2Offer > idxG1End);
			CHECK(idxG2Header > idxG2Offer);
			CHECK(idxG2FirstFrames > idxG2Header);
			CHECK(g2FirstFrameNum == 0);

			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// Subtest B: Switching streams before a queued Game 2 /offer dispatches MUST discard
		// the queued Game 2 /offer cleanly without leaking or corrupting the next stream.
		{
			{
				std::lock_guard lk(srvMtx);
				wireEvents.clear();
				holdNextChunk = true;
				chunkHeld = false;
				releaseHeldChunk = false;
				gameInProgress = false;
				nextExpectedFrame = 0;
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43117u, baseUrl);

			const auto setupX1 = MakeDoublesSetup(0x8080808012345678ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta smX1{};
			smX1.matchId = "m-702-8080808012345678";
			smX1.gameNumber = 1u;
			smX1.localSlot = 0u;
			smX1.listed = true;
			smX1.mode = "ranked";
			smX1.score = { 0u, 0u };
			smX1.setupOpt = &setupX1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smX1);
			waitForPrimary();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 60; ++f)
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x7300u + static_cast<uint32_t>(f)));

			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 1'000'000ull);
			{
				std::unique_lock lk(srvMtx);
				CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] { return chunkHeld; }));
			}

			// End Game 1 on Stream X and queue Game 2 /offer (score [1,0]) behind it.
			ForGloryOnline::CoreBackend::SpectateEndGame();
			const auto setupX2 = MakeDoublesSetup(0x8080808012345678ULL, 2u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta smX2 = smX1;
			smX2.gameNumber = 2u;
			smX2.score = { 1u, 0u };
			smX2.setupOpt = &setupX2;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smX2);

			// Immediately switch to Stream Y before Stream X's queued Game 2 /offer dispatches!
			const auto setupY1 = MakeDoublesSetup(0x9090909012345678ULL, 1u);
			ForGloryOnline::CoreBackend::SpectateMatchMeta smY1{};
			smY1.matchId = "m-703-9090909012345678";
			smY1.gameNumber = 1u;
			smY1.localSlot = 0u;
			smY1.listed = true;
			smY1.mode = "ranked";
			smY1.score = { 0u, 0u };
			smY1.setupOpt = &setupY1;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(smY1);

			{
				std::lock_guard lk(srvMtx);
				releaseHeldChunk = true;
			}
			srvCv.notify_all();

			waitForPrimary();
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			{
				std::unique_lock lk(srvMtx);
				CHECK(srvCv.wait_for(lk, std::chrono::seconds(5), [&] {
					bool sawStopX = false;
					bool sawOfferY = false;
					for (const auto& ev : wireEvents)
					{
						if (ev.path == "/v1/live/s4_702_8080808012345678/stop")
							sawStopX = true;
						if (ev.path == "/v1/live/offer" && ev.body.find("s4_703_9090909012345678") != std::string::npos)
							sawOfferY = true;
					}
					return sawStopX && sawOfferY;
				}));
			}

			int offersForStreamX = 0;
			int offersForStreamY = 0;
			bool sawStaleG2ScoreOnX = false;
			{
				std::lock_guard lk(srvMtx);
				for (const auto& ev : wireEvents)
				{
					if (ev.path == "/v1/live/offer")
					{
						if (ev.body.find("s4_702_8080808012345678") != std::string::npos)
						{
							++offersForStreamX;
							if (ev.body.find("[1,0]") != std::string::npos)
								sawStaleG2ScoreOnX = true;
						}
						if (ev.body.find("s4_703_9090909012345678") != std::string::npos)
							++offersForStreamY;
					}
				}
			}
			// Only Stream X Game 1's initial /offer should have been sent; queued Game 2 /offer was discarded!
			CHECK(offersForStreamX == 1);
			CHECK(!sawStaleG2ScoreOnX);
			CHECK(offersForStreamY == 1);

			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "");
		stopSrv.store(true, std::memory_order_release);
		srv.join();
		fs::remove_all(tmpDir, ec);
	}

	void TestBug348LiveSpectatePacingAndCatchup()
	{
		std::cout << "[Test] Bug #348: Live spectate pacing, stride-15 catch-up, underrun 120f hysteresis & zero burst\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_bug348_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		const fs::path g1Path = tmpDir / "game1.sm4live";
		const fs::path commPath = tmpDir / "comm.json";

		auto writeComm = [&](bool cut, bool streamOver) {
			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-348");
			root["streamOver"] = picojson::value(streamOver);
			root["closeOnEnd"] = picojson::value(false);
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(g1Path.string());
			q0["cut"] = picojson::value(cut);
			q.emplace_back(std::move(q0));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());
		};

		// Subtest 0: Pure Rollback::ComputeSpectateFramePaceStep() 59.94 fps pacing contract:
		//  - 1.00x -> ~16.683ms/frame (59.94 fps, NOT unthrottled!), 0.98x -> ~17.024ms, 1.02x -> ~16.356ms
		//  - fastForward runs unthrottled (0 sleep, nextLastPacedNs=0) with nextResimulating == skipPresent
		//  - exiting fastForward clears nextResimulating=false and re-anchors cleanly
		//  - resetPacer after BUFFERING wait (both 50ms < 250ms and 2000ms > 250ms) NEVER bursts frames!
		//  - hostile speeds (NaN, Inf, 0, negative, extreme) clamp safely to [0.90, 1.10] / 1.00x
		{
			constexpr uint64_t kT0 = 10'000'000'000ULL;
			constexpr uint64_t kSimNs = 3'000'000ULL; // 3ms simulated frame execution time

			// Anchor on first frame (lastPacedNs == 0) -> no sleep, anchor at kT0, nextResim == false.
			const auto p0 = Rollback::ComputeSpectateFramePaceStep(0ULL, kT0, 1.00f, false, false, false);
			CHECK(p0.nextLastPacedNs == kT0);
			CHECK(p0.paceSleepUntilNs == 0ULL);
			CHECK(!p0.nextResimulating);
			CHECK(p0.framePeriodNs >= 16'683'000ULL && p0.framePeriodNs <= 16'684'000ULL);

			// Steady 1.00x frame: finishes 3ms later -> MUST sleep to kT0 + 16.683ms (59.94 fps!).
			const auto p1 = Rollback::ComputeSpectateFramePaceStep(p0.nextLastPacedNs, kT0 + kSimNs, 1.00f, false, false, false);
			CHECK(p1.paceSleepUntilNs == kT0 + p1.framePeriodNs);
			CHECK(p1.paceSleepUntilNs > kT0 + 16'680'000ULL);
			CHECK(p1.nextLastPacedNs == p1.paceSleepUntilNs);
			CHECK(!p1.nextResimulating);

			// Slow nudge 0.98x -> ~17.024ms/frame.
			const auto pSlow = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, 0.98f, false, false, false);
			CHECK(pSlow.framePeriodNs >= 17'020'000ULL && pSlow.framePeriodNs <= 17'028'000ULL);
			CHECK(pSlow.paceSleepUntilNs == kT0 + pSlow.framePeriodNs);
			CHECK(!pSlow.nextResimulating);

			// Fast nudge 1.02x -> ~16.356ms/frame.
			const auto pFast = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, 1.02f, false, false, false);
			CHECK(pFast.framePeriodNs >= 16'352'000ULL && pFast.framePeriodNs <= 16'360'000ULL);
			CHECK(pFast.paceSleepUntilNs == kT0 + pFast.framePeriodNs);
			CHECK(!pFast.nextResimulating);

			// 60-frame steady pacing check across 0.98x, 1.00x, 1.02x (verifies exact wall-clock rate).
			auto sim60FramesMs = [&](float speed) -> double {
				uint64_t lastPaced = 0ULL;
				uint64_t wallNs = kT0;
				for (int f = 0; f < 60; ++f)
				{
					wallNs += kSimNs;
					const auto step = Rollback::ComputeSpectateFramePaceStep(lastPaced, wallNs, speed, false, false, false);
					CHECK(!step.nextResimulating);
					lastPaced = step.nextLastPacedNs;
					if (step.paceSleepUntilNs > wallNs)
						wallNs = step.paceSleepUntilNs;
				}
				return static_cast<double>(wallNs - kT0) / 1e6;
			};
			const double ms100 = sim60FramesMs(1.00f);
			const double ms098 = sim60FramesMs(0.98f);
			const double ms102 = sim60FramesMs(1.02f);
			CHECK(ms100 >= 980.0 && ms100 <= 1010.0);
			CHECK(ms098 >= 1000.0 && ms098 <= 1030.0);
			CHECK(ms102 >= 960.0 && ms102 <= 990.0);
			CHECK(ms098 > ms100 && ms100 > ms102);

			// fastForward == true: unthrottled (0 sleep, lastPaced reset to 0) + skipPresent -> nextResimulating.
			const auto ffSkip = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, 4.0f, true, true, false);
			CHECK(ffSkip.paceSleepUntilNs == 0ULL);
			CHECK(ffSkip.nextLastPacedNs == 0ULL);
			CHECK(ffSkip.nextResimulating);

			const auto ffPres = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, 4.0f, true, false, false);
			CHECK(ffPres.paceSleepUntilNs == 0ULL);
			CHECK(ffPres.nextLastPacedNs == 0ULL);
			CHECK(!ffPres.nextResimulating);

			// Exiting fastForward -> normal live: clears nextResimulating=false, re-anchors cleanly,
			// and the VERY NEXT frame sleeps full 16.68ms (zero burst!).
			const uint64_t tExitFf = kT0 + 500'000'000ULL;
			const auto exitFf = Rollback::ComputeSpectateFramePaceStep(ffSkip.nextLastPacedNs, tExitFf, 1.00f, false, false, true);
			CHECK(!exitFf.nextResimulating);
			CHECK(exitFf.nextLastPacedNs == tExitFf);
			CHECK(exitFf.paceSleepUntilNs == 0ULL);
			const auto afterExitFf = Rollback::ComputeSpectateFramePaceStep(exitFf.nextLastPacedNs, tExitFf + kSimNs, 1.00f, false, false, false);
			CHECK(!afterExitFf.nextResimulating);
			CHECK(afterExitFf.paceSleepUntilNs == tExitFf + afterExitFf.framePeriodNs);

			// resetPacer after short 50ms BUFFERING wait (< 250ms drift threshold): MUST re-anchor
			// to nowNs so playback does NOT burst 3 frames at 0ms sleep to "catch up" the 50ms wait!
			const uint64_t tShortWait = kT0 + 50'000'000ULL;
			const auto afterShortBuf = Rollback::ComputeSpectateFramePaceStep(kT0, tShortWait, 1.00f, false, false, true);
			CHECK(afterShortBuf.nextLastPacedNs == tShortWait);
			CHECK(afterShortBuf.paceSleepUntilNs == 0ULL);
			const auto nextAfterShortBuf = Rollback::ComputeSpectateFramePaceStep(
				afterShortBuf.nextLastPacedNs, tShortWait + kSimNs, 1.00f, false, false, false);
			CHECK(nextAfterShortBuf.paceSleepUntilNs == tShortWait + nextAfterShortBuf.framePeriodNs);

			// Long 2.0s stall (> 250ms drift threshold) re-anchors even without resetPacer!
			const uint64_t tLongWait = kT0 + 2'000'000'000ULL;
			const auto afterLongBuf = Rollback::ComputeSpectateFramePaceStep(kT0, tLongWait, 1.00f, false, false, false);
			CHECK(afterLongBuf.nextLastPacedNs == tLongWait);
			CHECK(afterLongBuf.paceSleepUntilNs == 0ULL);

			// Hostile speeds (NaN, +Inf, -Inf, 0, negative, extreme) stay finite & bounded in [0.90, 1.10].
			const auto pNan = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, std::numeric_limits<float>::quiet_NaN(), false, false, false);
			const auto pInf = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, std::numeric_limits<float>::infinity(), false, false, false);
			const auto pNeg = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, -2.0f, false, false, false);
			const auto pLo = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, 0.20f, false, false, false);
			const auto pHi = Rollback::ComputeSpectateFramePaceStep(kT0, kT0 + kSimNs, 8.0f, false, false, false);
			CHECK(pNan.framePeriodNs == p1.framePeriodNs);
			CHECK(pInf.framePeriodNs == p1.framePeriodNs);
			CHECK(pNeg.framePeriodNs == p1.framePeriodNs);
			CHECK(pLo.framePeriodNs >= 18'530'000ULL && pLo.framePeriodNs <= 18'545'000ULL); // 0.90x
			CHECK(pHi.framePeriodNs >= 15'160'000ULL && pHi.framePeriodNs <= 15'175'000ULL); // 1.10x

			// Real HighResPacingTimer micro-timing check (3 frames at 59.94 fps = ~50.05ms wall clock).
			Rollback::HighResPacingTimer timer;
			const uint64_t realStartNs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			uint64_t realLastPaced = realStartNs;
			for (int f = 0; f < 3; ++f)
			{
				const uint64_t nowNs = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::nanoseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
				const auto ps = Rollback::ComputeSpectateFramePaceStep(realLastPaced, nowNs, 1.00f, false, false, false);
				realLastPaced = ps.nextLastPacedNs;
				CHECK(ps.paceSleepUntilNs > nowNs);
				CHECK(timer.WaitUntilSteadyUs(ps.paceSleepUntilNs / 1000ULL, Rollback::HighResPacingTimer::kDefaultPacingSpinTailUs));
			}
			const uint64_t realEndNs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			const double realElapsedMs = static_cast<double>(realEndNs - realStartNs) / 1e6;
			CHECK(realElapsedMs >= 42.0 && realElapsedMs <= 150.0);
		}

		// Subtest 1: Manual "Go Live" (RequestCatchUpToLive) at 270f ahead (between 180f and 360f)
		// MUST engage stride-15 skipPresent and clear cleanly at <= 180f cushion with resetPacer=true!
		{
			WriteAllBytes(g1Path, BuildSm4LiveBytes(348u, 1u, 270u, /*includeEnd=*/false, 0x34800001ULL));
			writeComm(false, false);

			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);

			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::IsActiveMatchPlayback());
			CHECK(!Smash4Spectate::ShouldSkipPresentForCatchup());

			// Trigger manual catch-up at ~269f ahead (above 180f target, below 360f auto-trigger).
			Smash4Spectate::RequestCatchUpToLive();
			int skippedCount = 0;
			int presentedDuringCatchup = 0;
			bool sawResetOnExitCatchup = false;
			for (int step = 0; step < 95; ++step)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				const auto ps = Smash4Spectate::GetLastPacingStateForTest();
				if (ov.catchingUp)
				{
					CHECK(ps.fastForward);
					CHECK(ov.presentStride == smash4_online::kSpectateCatchupPresentStride);
					CHECK(ps.skipPresent == Smash4Spectate::ShouldSkipPresentForCatchup());
					if (Smash4Spectate::ShouldSkipPresentForCatchup())
						++skippedCount;
					else
						++presentedDuringCatchup;
				}
				else
				{
					CHECK(!ps.fastForward);
					CHECK(!ps.skipPresent);
					sawResetOnExitCatchup = ps.resetPacer;
					break;
				}
			}
			CHECK(skippedCount >= 70);
			CHECK(presentedDuringCatchup >= 4);
			CHECK(sawResetOnExitCatchup);
			CHECK(!Smash4Spectate::ShouldSkipPresentForCatchup());
			CHECK(!Smash4Spectate::ShouldMuteAudioForCatchup());
			const auto ovAfter = Smash4Spectate::GetOverlaySnapshot();
			CHECK(!ovAfter.catchingUp);
			CHECK(ovAfter.phase == Smash4Spectate::UiPillPhase::kLive);

			// Drain remaining ~180f -> enter kUnderrunBuffering -> confirm 90f holds, 120f resumes with resetPacer=true.
			for (int i = 0; i < 185; ++i)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				if (Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kBuffering)
					break;
			}
			CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kBuffering);

			// Grow stream by +90f (total 360f): still < 120f ahead, MUST hold in BUFFERING.
			WriteAllBytes(g1Path, BuildSm4LiveBytes(348u, 1u, 360u, /*includeEnd=*/false, 0x34800001ULL));
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kBuffering);

			// Grow stream by +30f (total 390f, 120f ahead): resumes cleanly to kLive with resetPacer=true!
			WriteAllBytes(g1Path, BuildSm4LiveBytes(348u, 1u, 390u, /*includeEnd=*/false, 0x34800001ULL));
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kLive);
			const auto psResume = Smash4Spectate::GetLastPacingStateForTest();
			CHECK(psResume.resetPacer);
			CHECK(!psResume.fastForward);
			CHECK(!psResume.skipPresent);
			CHECK(!Smash4Spectate::ShouldSkipPresentForCatchup());
			CHECK(!Smash4Spectate::ShouldMuteAudioForCatchup());

			// Next steady live frame MUST NOT re-trigger resetPacer and must steer smoothly.
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			const auto psSteady = Smash4Spectate::GetLastPacingStateForTest();
			CHECK(!psSteady.resetPacer);
			CHECK(!psSteady.fastForward);
			CHECK(!psSteady.skipPresent);
			CHECK(psSteady.targetSpeed >= 0.97f && psSteady.targetSpeed <= 1.03f);

			Smash4Spectate::Shutdown();
		}

		// Subtest 2: Late-join 25s (1500f) in progress -> clean fast-forward down to 180f cushion,
		// drops to 1.00x with resetPacer=true, skipPresent=false, audio unmuted, and 0 subsequent BUFFERING!
		{
			WriteAllBytes(g1Path, BuildSm4LiveBytes(349u, 1u, 1500u, /*includeEnd=*/false, 0x34900002ULL));
			writeComm(false, false);

			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();

			bool exitedCatchup = false;
			int catchupSteps = 0;
			int catchupSkips = 0;
			for (int i = 0; i < 1400; ++i)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				const auto ps = Smash4Spectate::GetLastPacingStateForTest();
				if (ov.catchingUp)
				{
					CHECK(ps.fastForward);
					CHECK(ov.muteAudio);
					++catchupSteps;
					if (ps.skipPresent)
						++catchupSkips;
				}
				else
				{
					CHECK(ov.phase == Smash4Spectate::UiPillPhase::kLive);
					CHECK(!ov.muteAudio);
					CHECK(!ps.fastForward);
					CHECK(!ps.skipPresent);
					CHECK(ps.resetPacer);
					CHECK(std::fabs(ps.targetSpeed - 1.00f) < 0.001f);
					CHECK((ov.liveEdgeFrame - ov.currentFrame) <= smash4_online::kSpectateDefaultLiveBufferFrames);
					exitedCatchup = true;
					break;
				}
			}
			CHECK(exitedCatchup);
			CHECK(catchupSteps >= 1300);
			CHECK(catchupSkips >= 1200);

			// Feed steady 30f chunks every 30 frames for 180 frames (3s): ZERO BUFFERING, ZERO catch-up!
			uint32_t totalWritten = 1500u;
			for (int f = 0; f < 180; ++f)
			{
				if ((f % 30) == 29)
				{
					totalWritten += 30u;
					WriteAllBytes(g1Path, BuildSm4LiveBytes(349u, 1u, totalWritten, /*includeEnd=*/false, 0x34900002ULL));
				}
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				const auto ps = Smash4Spectate::GetLastPacingStateForTest();
				CHECK(ov.phase == Smash4Spectate::UiPillPhase::kLive);
				CHECK(!ov.catchingUp);
				CHECK(!ov.muteAudio);
				CHECK(!ps.fastForward);
				CHECK(!ps.skipPresent);
				CHECK(!ps.resetPacer);
			}

			Smash4Spectate::Shutdown();
		}

		fs::remove_all(tmpDir, ec);
	}

	void TestEndCountdownBusyExplainerAndCatchupUx()
	{
		std::cout << "[Test] 0.3.28 Spectate UX: 5s cancellable end countdown, 15s busy-connection explainer, catch-up %/ETA/slow/click-to-watch\n";

		// 1. Pure 5-second cancellable end countdown state machine + overlay copy.
		{
			Smash4Spectate::EndCountdownState cd{};
			CHECK(!Smash4Spectate::AdvanceEndCountdown(cd, /*eligible=*/true, /*autoPlay=*/false, 1000u));
			CHECK(cd.active);
			CHECK(cd.secondsLeft == 5u);

			Smash4Spectate::OverlaySnapshot snap{};
			snap.endCountdownActive = cd.active;
			snap.endCountdownAutoPlay = cd.autoPlay;
			snap.endCountdownSecondsLeft = cd.secondsLeft;
			CHECK(Smash4SpectateOverlay::BuildEndCountdownText(snap) == "Stream ended - closing in 5s");

			CHECK(!Smash4Spectate::AdvanceEndCountdown(cd, /*eligible=*/true, /*autoPlay=*/false, 3100u));
			CHECK(cd.active);
			CHECK(cd.secondsLeft == 3u);
			snap.endCountdownSecondsLeft = cd.secondsLeft;
			CHECK(Smash4SpectateOverlay::BuildEndCountdownText(snap) == "Stream ended - closing in 3s");

			CHECK(Smash4Spectate::AdvanceEndCountdown(cd, /*eligible=*/true, /*autoPlay=*/false, 6000u));
			CHECK(!cd.active);
			CHECK(cd.expired);

			// Auto-play variant + cancellation keeps ended frame held indefinitely.
			Smash4Spectate::EndCountdownState ap{};
			CHECK(!Smash4Spectate::AdvanceEndCountdown(ap, /*eligible=*/true, /*autoPlay=*/true, 2000u));
			snap.endCountdownActive = ap.active;
			snap.endCountdownAutoPlay = ap.autoPlay;
			snap.endCountdownSecondsLeft = ap.secondsLeft;
			CHECK(Smash4SpectateOverlay::BuildEndCountdownText(snap) == "Next game in 5s");

			Smash4Spectate::CancelEndCountdownState(ap);
			CHECK(!ap.active);
			CHECK(ap.cancelled);
			CHECK(!Smash4Spectate::AdvanceEndCountdown(ap, /*eligible=*/true, /*autoPlay=*/true, 99999u));
			CHECK(!ap.expired);

			// ComputeSpectateStatusState respects holdEndedFrame.
			Smash4Spectate::SpectateStatusInputs stIn{};
			stIn.matchLaunchedForCurrentFile = true;
			stIn.clientPhase = smash4_online::SpectatePlaybackPhase::kGameEnded;
			stIn.streamOver = true;
			stIn.closeOnEnd = true;
			stIn.holdEndedFrame = true;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(stIn)) == "ended");
			stIn.holdEndedFrame = false;
			CHECK(std::string(Smash4Spectate::ComputeSpectateStatusState(stIn)) == "close");
		}

		// 2. Pure 15-second busy-connection explainer state machine + overlay copy.
		{
			Smash4Spectate::WaitingExplainerState we{};
			Smash4Spectate::UpdateWaitingExplainer(we, /*isWaitingForData=*/true, 1000u);
			CHECK(we.waiting);
			CHECK(!we.showBusyExplainer);
			Smash4Spectate::UpdateWaitingExplainer(we, /*isWaitingForData=*/true, 15999u);
			CHECK(!we.showBusyExplainer);
			Smash4Spectate::UpdateWaitingExplainer(we, /*isWaitingForData=*/true, 16000u);
			CHECK(we.showBusyExplainer);
			CHECK(we.waitingSeconds == 15u);

			Smash4Spectate::OverlaySnapshot snap{};
			snap.showBusyConnectionExplainer = true;
			CHECK(Smash4SpectateOverlay::BuildBusyWaitExplainerText(snap) ==
			      "Waiting for data... The stream pauses while the players' connection is busy.");

			// Resuming playback clears the explainer immediately.
			Smash4Spectate::UpdateWaitingExplainer(we, /*isWaitingForData=*/false, 17000u);
			CHECK(!we.waiting);
			CHECK(!we.showBusyExplainer);
		}

		// 3. Pure catch-up % + ETA + <1.5x slow warning + overlay copy.
		{
			Smash4Spectate::CatchupProgressState cp{};
			// Start at frame 0 with live edge at 1380 (target buffer 180 -> 1200 frames to catch up).
			Smash4Spectate::UpdateCatchupProgress(cp, true, 0u, 1380u, 180u, false, 1000u);
			CHECK(cp.active);
			CHECK(cp.percent == 0u);
			CHECK(!cp.slow);

			// Advance 180 frames in 1000 ms -> 3.0x speed (net 2.0x live gain) -> ETA > 0, not slow.
			Smash4Spectate::UpdateCatchupProgress(cp, true, 180u, 1440u, 180u, false, 2000u);
			CHECK(cp.percent > 0u && cp.percent < 99u);
			CHECK(!cp.slow);
			CHECK(cp.etaSeconds > 0u);

			Smash4Spectate::OverlaySnapshot snap{};
			snap.catchingUp = true;
			snap.catchupPercent = 42u;
			snap.catchupEtaSeconds = 12u;
			snap.catchupSlow = false;
			CHECK(Smash4SpectateOverlay::BuildCatchupText(snap) == "Catching up to live (42%) - about 12s");

			// Slow PC: 72 frames in 1000 ms = 1.2x (< 1.5x threshold) -> slow warning!
			Smash4Spectate::CatchupProgressState slowCp{};
			Smash4Spectate::UpdateCatchupProgress(slowCp, true, 0u, 1380u, 180u, false, 1000u);
			Smash4Spectate::UpdateCatchupProgress(slowCp, true, 72u, 1440u, 180u, false, 2000u);
			CHECK(slowCp.slow);
			snap.catchupSlow = true;
			CHECK(Smash4SpectateOverlay::BuildCatchupText(snap) == "Catching up slowly");
		}

		// 4. End-to-end Smash4Spectate integration: cancel countdown, 15s busy explainer, click-to-watch-here.
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_0328_ux_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			const fs::path commPath = tmpDir / "ux_comm.json";
			const fs::path statusPath = tmpDir / "ux_comm.json.status.json";
			const fs::path g1Path = tmpDir / "ux_game1.sm4live";

			// Empty file initially (live stream waiting for data).
			{
				picojson::object root;
				root["mode"] = picojson::value("mirror");
				root["commandId"] = picojson::value("cmd-ux-1");
				root["streamOver"] = picojson::value(false);
				root["closeOnEnd"] = picojson::value(true);
				picojson::array q;
				picojson::object q0;
				q0["path"] = picojson::value(g1Path.string());
				q0["cut"] = picojson::value(false);
				q.emplace_back(std::move(q0));
				root["queue"] = picojson::value(std::move(q));
				WriteAllText(commPath, picojson::value(root).serialize());
			}

			Smash4Spectate::SetTestClockMsForTest(100000u);
			Smash4Spectate::InitWithCommPathForTest(commPath);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false));
			CHECK(!Smash4Spectate::GetOverlaySnapshot().showBusyConnectionExplainer);

			// 14s waiting -> still silent; 15s waiting -> busy-connection explainer appears!
			Smash4Spectate::SetTestClockMsForTest(114000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false));
			CHECK(!Smash4Spectate::GetOverlaySnapshot().showBusyConnectionExplainer);

			Smash4Spectate::SetTestClockMsForTest(115000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false));
			CHECK(Smash4Spectate::GetOverlaySnapshot().showBusyConnectionExplainer);

			// Now stream delivers 600 frames (>6s ahead -> triggers catch-up).
			WriteAllBytes(g1Path, BuildSm4LiveBytes(4196250900u, 1u, 600u, /*includeEnd=*/false, 0xABCDEF0123456789ULL));
			Smash4Spectate::SetTestClockMsForTest(116000u);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				CHECK(!ov.showBusyConnectionExplainer);
				CHECK(ov.catchingUp);
			}

			// Clicking canvas drops to 1x right here (`CancelCatchUpAndWatchHere`).
			// P1 #4: Must IMMEDIATELY unmute host audio and flip status.json from "seeking" -> "playing"!
			CHECK(Smash4Spectate::IsHostAudioMutedForTest());
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "seeking");
			}
			Smash4Spectate::CancelCatchUpAndWatchHere();
			CHECK(!Smash4Spectate::IsHostAudioMutedForTest());
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "playing");
			}
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				CHECK(!ov.catchingUp);
				CHECK(ov.userDroppedCatchUp);
				CHECK(ov.presentStride == 1u);
				CHECK(!ov.muteAudio);
				CHECK(!Smash4Spectate::IsHostAudioMutedForTest());
				const auto ps = Smash4Spectate::GetLastPacingStateForTest();
				CHECK(ps.targetSpeed == 1.0f);
				CHECK(!ps.fastForward);
				CHECK(!ps.skipPresent);
				CHECK(ps.resetPacer);
				const auto pill = Smash4SpectateOverlay::BuildPillTextPlan(ov);
				CHECK(pill.clickableGoLive);
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "playing");
			}

			// Clicking GO LIVE re-enables catch-up!
			Smash4Spectate::RequestCatchUpToLive();
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetOverlaySnapshot().catchingUp);

			// End stream + mark cut=true and finish frames -> 5s countdown starts, then CancelEndCountdown holds "ended"!
			{
				picojson::object root;
				root["mode"] = picojson::value("mirror");
				root["commandId"] = picojson::value("cmd-ux-1");
				root["streamOver"] = picojson::value(true);
				root["closeOnEnd"] = picojson::value(true);
				picojson::array q;
				picojson::object q0;
				q0["path"] = picojson::value(g1Path.string());
				q0["cut"] = picojson::value(true);
				q.emplace_back(std::move(q0));
				root["queue"] = picojson::value(std::move(q));
				WriteAllText(commPath, picojson::value(root).serialize());
			}
			Smash4Spectate::SetTestClockMsForTest(120000u);
			for (int i = 0; i < 610; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetOverlaySnapshot().endCountdownActive);

			// Cancel countdown (simulating keypress or clicking X) -> stays "ended" even 10s later!
			Smash4Spectate::CancelEndCountdown();
			CHECK(!Smash4Spectate::GetOverlaySnapshot().endCountdownActive);
			Smash4Spectate::SetTestClockMsForTest(130000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "ended");
			}

			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
			fs::remove_all(tmpDir, ec);
		}
	}

	void TestSpectatePolishP0P1P2Regressions()
	{
		std::cout << "[Test] 0.3.28 Spectate Polish P0/P1/P2 regressions (click-to-watch, pause/drain/shutdown, final-frame hold, controller cancel, cold-boot wait, ended ETA, top-center HUD)\n";

		// 1. P0 #1 + P2 #11: Click-to-watch-here pill click, hover/popup/focus guards, and top-center placement.
		{
			Smash4SpectateOverlay::CatchupClickInputs c{};
			// Clicking directly on the catch-up pill cancels even when AnyWindow is hovered.
			c.catchupPillClicked = true;
			c.mouseLeftClicked = true;
			c.anyImGuiWindowHovered = true;
			c.anyPopupOpen = false;
			c.appFocused = true;
			c.appFocusedPrevFrame = true;
			CHECK(Smash4SpectateOverlay::ShouldCancelCatchupOnCanvasClick(c));

			// Clicking Exit / Chat (hovered ImGui window, NOT catch-up pill) MUST NOT cancel.
			c.catchupPillClicked = false;
			c.anyImGuiWindowHovered = true;
			CHECK(!Smash4SpectateOverlay::ShouldCancelCatchupOnCanvasClick(c));

			// Open popup MUST NOT cancel.
			c.anyImGuiWindowHovered = false;
			c.anyPopupOpen = true;
			CHECK(!Smash4SpectateOverlay::ShouldCancelCatchupOnCanvasClick(c));

			// Clicking unfocused window to refocus MUST NOT cancel (even on canvas or pill).
			c.anyPopupOpen = false;
			c.appFocused = true;
			c.appFocusedPrevFrame = false;
			CHECK(!Smash4SpectateOverlay::ShouldCancelCatchupOnCanvasClick(c));
			c.catchupPillClicked = true;
			CHECK(!Smash4SpectateOverlay::ShouldCancelCatchupOnCanvasClick(c));

			// Clean focused open-canvas click cancels!
			c.catchupPillClicked = false;
			c.appFocusedPrevFrame = true;
			c.mouseLeftClicked = true;
			CHECK(Smash4SpectateOverlay::ShouldCancelCatchupOnCanvasClick(c));

			// P2 #11: Secondary pill sits cleanly in upper-center safe zone (never overlapping bottom 1P-4P HUD or top-right pill).
			const Smash4SpectateOverlay::SafeRect safe720{ 0.0f, 0.0f, 1280.0f, 720.0f, 1.0f };
			const auto topCenter = Smash4SpectateOverlay::ComputeTopCenterPillBounds(safe720, 480.0f, 30.0f);
			const auto topRight = Smash4SpectateOverlay::ComputeTopRightPillBounds(safe720, 220.0f, 30.0f);
			CHECK(topCenter.y0 >= 10.0f && topCenter.y1 < topRight.y0);
			CHECK(topCenter.y1 < 100.0f); // completely clear of bottom 1P-4P fighter %/stock HUD (y>=560)
			CHECK(std::fabs((topCenter.x0 + topCenter.x1) * 0.5f - 640.0f) <= 1.0f);
		}

		// 2. P1 #3: Controller cancel edge detector (held button ignored, rising edges of NavInputs / Emu / GC cancel, chat text input suppressed).
		{
			Smash4SpectateOverlay::EndCountdownCancelTracker tr{};
			Smash4SpectateOverlay::EndCountdownInputSnapshot snap{};
			snap.navButtonsMask = 0x01u;
			snap.emuControllerButtons[0] = 0x02ull;
			snap.gcPortButtons[0] = 0x0100u; // A already held when countdown starts
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));
			CHECK(tr.armed);
			// Same held buttons on next frame -> still false.
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));

			// Rising edge on NavInputs (e.g. B / Cancel) -> cancels!
			snap.navButtonsMask |= 0x02u;
			CHECK(Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));

			// Reset and test rising edge on emulated controller (SDL/XInput Start/A/B).
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, false, false, snap));
			snap = {};
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));
			snap.emuControllerButtons[1] = 0x04ull;
			CHECK(Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));

			// Reset and test rising edge on native WUP-028 GameCube adapter button (START on port 3).
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, false, false, snap));
			snap = {};
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));
			snap.gcPortButtons[3] = 0x1000u;
			CHECK(Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, false, snap));

			// Typing in chat (wantTextInput=true) suppresses cancel.
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, false, false, snap));
			snap = {};
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, true, snap));
			snap.anyKeyboardKeyPressed = true;
			snap.gcPortButtons[0] = 0x0200u;
			CHECK(!Smash4SpectateOverlay::DetectEndCountdownCancelEdge(tr, true, true, snap));
		}

		// 3. P1 #3 (final-frame freeze) + P1 #5 (cold boot exclusion & byte-progress reset) + P2 #10 (gameEnded catch-up math).
		{
			// P2 #10: When gameEnded == true, targetBufferFrames (180) is NOT subtracted.
			Smash4Spectate::CatchupProgressState cp{};
			Smash4Spectate::UpdateCatchupProgress(cp, true, 0u, 1000u, 180u, /*gameEnded=*/true, 1000u);
			// Advance 90 frames in 1000ms -> 1.5x speed; jump to frame 820 (180f before end).
			Smash4Spectate::UpdateCatchupProgress(cp, true, 90u, 1000u, 180u, /*gameEnded=*/true, 2000u);
			Smash4Spectate::UpdateCatchupProgress(cp, true, 820u, 1000u, 180u, /*gameEnded=*/true, 2100u);
			CHECK(cp.percent == 82u); // NOT prematurely 99%!
			CHECK(cp.etaSeconds == 2u); // 180f / 60 = 3s at 1.5x = 2s (NOT 1s!)

			// P1 #5: Cold boot (!baseSnapshotReady) and headerArmed pre-launch NEVER trigger busy explainer;
			// arriving bytes/frames during kBuffering reset waitingSinceMs!
			CHECK(!Smash4Spectate::ShouldCountWaitingForBusyExplainer(
				false, false, false, /*baseSnapshotReady=*/false, false, false, Smash4Spectate::UiPillPhase::kLoading));
			CHECK(!Smash4Spectate::ShouldCountWaitingForBusyExplainer(
				false, false, false, /*baseSnapshotReady=*/true, false, /*headerArmed=*/true, Smash4Spectate::UiPillPhase::kLoading));
			CHECK(Smash4Spectate::ShouldCountWaitingForBusyExplainer(
				false, false, false, /*baseSnapshotReady=*/true, false, /*headerArmed=*/false, Smash4Spectate::UiPillPhase::kLoading));
			CHECK(Smash4Spectate::ShouldCountWaitingForBusyExplainer(
				false, false, false, /*baseSnapshotReady=*/true, true, true, Smash4Spectate::UiPillPhase::kBuffering));

			Smash4Spectate::WaitingExplainerState we{};
			Smash4Spectate::UpdateWaitingExplainer(we, true, 1000u, /*observedBytes=*/100u, /*observedFrames=*/60u);
			Smash4Spectate::UpdateWaitingExplainer(we, true, 11000u, /*observedBytes=*/100u, /*observedFrames=*/60u);
			CHECK(!we.showBusyExplainer);
			// New chunk arrives at t=11000ms -> resets waitingSinceMs!
			Smash4Spectate::UpdateWaitingExplainer(we, true, 11000u, /*observedBytes=*/240u, /*observedFrames=*/90u);
			CHECK(!we.showBusyExplainer);
			CHECK(we.waitingSeconds == 0u);
			// At t=17000ms (only 6s after chunk arrived, even though 16s after initial wait), still hidden!
			Smash4Spectate::UpdateWaitingExplainer(we, true, 17000u, /*observedBytes=*/240u, /*observedFrames=*/90u);
			CHECK(!we.showBusyExplainer);
			// At t=26000ms (full 15s of silence since last bytes) -> now shown!
			Smash4Spectate::UpdateWaitingExplainer(we, true, 26000u, /*observedBytes=*/240u, /*observedFrames=*/90u);
			CHECK(we.showBusyExplainer);

			// P1 #3: ShouldFreezeGuestSimAtGameEnd pure truth table + multi-threaded freeze/wakeup check.
			CHECK(Smash4Spectate::ShouldFreezeGuestSimAtGameEnd(true, false, false, false, false, true, true, false, false));
			CHECK(Smash4Spectate::ShouldFreezeGuestSimAtGameEnd(true, false, false, false, false, false, false, false, false));
			CHECK(!Smash4Spectate::ShouldFreezeGuestSimAtGameEnd(true, false, false, false, false, true, true, false, /*expired=*/true));
			CHECK(!Smash4Spectate::ShouldFreezeGuestSimAtGameEnd(true, /*hasNext=*/true, false, false, false, false, false, false, false));

			const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_p1_hold_coldboot_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			const fs::path commPath = tmpDir / "hold_comm.json";
			const fs::path statusPath = tmpDir / "hold_comm.json.status.json";
			const fs::path g1Path = tmpDir / "hold_game1.sm4live";
			WriteAllBytes(g1Path, BuildSm4LiveBytes(4196250911u, 1u, 60u, /*includeEnd=*/true, 0x1122334455667788ULL));
			WriteAllText(commPath,
				std::string(R"({"mode":"mirror","commandId":"cmd-hold","streamOver":true,"closeOnEnd":true,"queue":[{"path":")") +
				"hold_game1.sm4live" + R"(","cut":false}]})");

			// Cold boot >= 20s BEFORE BaseSnapshot MUST NOT show busy-connection explainer!
			Smash4Spectate::SetTestClockMsForTest(50000u);
			Smash4Spectate::InitWithCommPathForTest(commPath);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/false, /*inMatch=*/false));
			Smash4Spectate::SetTestClockMsForTest(70000u);
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/false, /*inMatch=*/false));
			CHECK(!Smash4Spectate::GetOverlaySnapshot().showBusyConnectionExplainer);

			// Launch & play through all 60 frames to kGameEnded -> RunEndCountdownHoldStepForTest
			// genuinely holds guest sim frozen and invokes repaint callback until CancelEndCountdown wakes it!
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();
			for (int i = 0; i < 65; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetOverlaySnapshot().endCountdownActive);

			static std::atomic<int> s_holdRepaints{ 0 };
			s_holdRepaints.store(0, std::memory_order_release);
			Smash4Spectate::RegisterBufferingRepaintCallback([]() noexcept {
				s_holdRepaints.fetch_add(1, std::memory_order_relaxed);
			});
			std::atomic<bool> holdReturned{ false };
			std::thread waker([&]() {
				std::this_thread::sleep_for(std::chrono::milliseconds(40));
				Smash4Spectate::CancelEndCountdown();
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
				Smash4Spectate::RequestExitSpectate();
			});
			const bool froze = Smash4Spectate::RunEndCountdownHoldStepForTest(2000u);
			holdReturned.store(true, std::memory_order_release);
			waker.join();
			Smash4Spectate::RegisterBufferingRepaintCallback(nullptr);
			CHECK(froze);
			CHECK(holdReturned.load(std::memory_order_acquire));
			CHECK(s_holdRepaints.load(std::memory_order_acquire) >= 1);
			CHECK(!Smash4Spectate::GetOverlaySnapshot().endCountdownActive);

			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
			fs::remove_all(tmpDir, ec);
		}

		// 4. P0 #2 (CoreBackendSpectate): Shutdown while paused (0 /resume, 1 /stop, worker joined),
		//    ResetSpectateStateLocked while paused (0 HTTP, worker NOT respawned), and normal post-game
		//    drain while paused with a STRICTLY SYNCHRONOUS test HTTP sink (zero mutex deadlock;
		//    role=witness drops stale chunks -> 0 chunks; role=primary drains from exact fromFrame + S4SE).
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_p0_2_corebackend_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			WriteAllText(tmpDir / "user.json",
				R"({"uid":"u-p02","playKey":"pk-p02","connectCode":"P02#123","displayName":"P02Host","accountsUrl":"http://127.0.0.1:18082"})");

			const auto steadyNowUs = []() -> uint64_t {
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			};

			auto setupPausedPrimary = [&](const char* matchId,
			                              const std::string& resumeRoleJson,
			                              std::mutex& capMtx,
			                              std::vector<std::string>& urls,
			                              std::vector<std::string>& chunkBodies,
			                              bool synchronousSink) {
				ForGloryOnline::CoreBackend::SetActive(true);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43118u, "http://127.0.0.1:18082");
				ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
					[&, resumeRoleJson, synchronousSink](
						const std::string&,
						const std::string& url,
						const std::string& body,
						const std::vector<std::pair<std::string, std::string>>&,
						std::function<void(smash4_online::HttpPostResponse)> cb) {
						{
							std::lock_guard lk(capMtx);
							urls.push_back(url);
							if (url.find("/chunk") != std::string::npos)
								chunkBodies.push_back(body);
						}
						if (!synchronousSink || !cb)
							return;
						if (url.find("/v1/live/offer") != std::string::npos)
							cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
						else if (url.find("/resume") != std::string::npos)
							cb({ true, 200, resumeRoleJson, {} });
						else if (url.find("/chunk") != std::string::npos)
							cb({ true, 200, R"({"accepted":true})", {} });
						else
							cb({ true, 200, R"({"ok":true})", {} });
					});

				const auto setup = MakeDoublesSetup(0xDEADBEEF00000002ULL, 1u);
				ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
				sm.matchId = matchId;
				sm.gameNumber = 1u;
				sm.localSlot = 0u;
				sm.listed = true;
				sm.mode = "ranked";
				sm.setupOpt = &setup;
				ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
				for (int32_t f = 0; f < 60; ++f)
					CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x7000u + static_cast<uint32_t>(f)));
				const uint64_t t0 = steadyNowUs();
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'000'000ull);
				// Trigger congestion pause via 5f rollback spike.
				ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
					t0 + 1'100'000ull, 20.0f, 60u, 1u, 5u, 5u, 0u, nullptr);
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'200'000ull);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion);
			};

			auto countUrl = [](std::mutex& m, const std::vector<std::string>& urls, const char* needle) -> size_t {
				std::lock_guard lk(m);
				size_t n = 0u;
				for (const auto& u : urls)
					if (u.find(needle) != std::string::npos)
						++n;
				return n;
			};

			// Subtest A: Shutdown() while paused -> ZERO /resume, 1 /stop (2s timeout), worker cleanly joined!
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				ForGloryOnline::CoreBackend::Detail::ResetLastSpectateStopTimeoutMsForTest();
				setupPausedPrimary("m-801-1111111122222222", R"({"role":"primary","fromFrame":30})", m, urls, chunks, true);
				const size_t chunksBeforeShutdown = countUrl(m, urls, "/chunk");
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
				CHECK(countUrl(m, urls, "/resume") == 0u);
				CHECK(countUrl(m, urls, "/stop") == 1u);
				CHECK(countUrl(m, urls, "/chunk") == chunksBeforeShutdown);
				CHECK(ForGloryOnline::CoreBackend::Detail::GetLastSpectateStopTimeoutMsForTest() == 2000u);
				CHECK(!ForGloryOnline::CoreBackend::Detail::IsHttpWorkerJoinableForTest());
			}

			// Subtest B: ResetSpectateStateLocked() while paused -> ZERO HTTP (no /resume, no /stop) and no worker respawn!
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				setupPausedPrimary("m-802-1111111133333333", R"({"role":"primary","fromFrame":30})", m, urls, chunks, true);
				const size_t urlsBeforeReset = urls.size();
				ForGloryOnline::CoreBackend::Detail::ResetSpectateStateLocked();
				CHECK(urls.size() == urlsBeforeReset);
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
				CHECK(!ForGloryOnline::CoreBackend::Detail::IsHttpWorkerJoinableForTest());
			}

			// Subtest C: Normal game end while paused + synchronous sink replying role=witness ->
			// ZERO deadlock on g_spectateUploaderMtx, 1 /resume, ZERO stale post-pause chunks (no 403 NotPrimary)!
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				setupPausedPrimary("m-803-1111111144444444", R"({"role":"witness","fromFrame":60,"rateBps":0})", m, urls, chunks, true);
				const size_t chunksBeforeEnd = countUrl(m, urls, "/chunk");
				ForGloryOnline::CoreBackend::ReplayEndGame("{}", 60u);
				ForGloryOnline::CoreBackend::SpectateEndGame();
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(countUrl(m, urls, "/chunk") == chunksBeforeEnd); // ZERO stale Primary chunks sent!
				CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().active);
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			// Subtest C2 (Finding 1 - P0): 61 frames (non-multiple of 30, leaving 1 partial tail frame
			// in batch_frames_) on synchronous HTTP sink replying role=witness AND role=primary ->
			// ZERO self-deadlock on g_spectateUploaderMtx, 1 /resume, ZERO spurious S4SW digests on Witness!
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				setupPausedPrimary("m-812-11111111aaaa1111", R"({"role":"witness","fromFrame":61,"rateBps":0})", m, urls, chunks, true);
				// Push frame 60 (total 61 frames, non-multiple of 30!) so batch_frames_ has 1 tail frame.
				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> tailPads{};
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(60, 0x0Fu, tailPads, 4u, 0x7060u));
				const size_t chunksBeforeEnd = countUrl(m, urls, "/chunk");
				ForGloryOnline::CoreBackend::ReplayEndGame("{}", 61u);
				ForGloryOnline::CoreBackend::SpectateEndGame();
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(countUrl(m, urls, "/chunk") == chunksBeforeEnd); // ZERO spurious S4SW digest & ZERO deadlock!
				CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().active);
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				setupPausedPrimary("m-813-11111111aaaa2222", R"({"role":"primary","fromFrame":30,"rateBps":24576})", m, urls, chunks, true);
				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> tailPads{};
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(60, 0x0Fu, tailPads, 4u, 0x7061u));
				const size_t chunksBeforeEnd = countUrl(m, urls, "/chunk");
				ForGloryOnline::CoreBackend::ReplayEndGame("{}", 61u);
				ForGloryOnline::CoreBackend::SpectateEndGame();
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(countUrl(m, urls, "/chunk") > chunksBeforeEnd); // Drains S4SH + [30..60) + [60..61) + S4SE cleanly!
				CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().active);
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			// Subtest D: Normal game end while paused + synchronous sink replying role=primary fromFrame=30 ->
			// ZERO deadlock, drains frames from 30 + S4SE cleanly!
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				setupPausedPrimary("m-804-1111111155555555", R"({"role":"primary","fromFrame":30,"rateBps":24576})", m, urls, chunks, true);
				const size_t chunksBeforeEnd = countUrl(m, urls, "/chunk");
				ForGloryOnline::CoreBackend::ReplayEndGame("{}", 60u);
				ForGloryOnline::CoreBackend::SpectateEndGame();
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(countUrl(m, urls, "/chunk") > chunksBeforeEnd);
				CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().active);
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			// Subtest E: Failed POST /chunk (transient 429/timeout) retries exact chunk
			// in-place (0 dropped frames -> 0 400 NonContiguousFrame!), AND permanent drop after
			// retries exhaust prepends a resync S4SH before the next S4SF (0 400 storm!).
			{
				auto decodeChunkKindAndFirstFrame = [](const std::string& body,
				                                       smash4_online::SpectateChunkKind& outKind,
				                                       int32_t& outFirstFrame) -> bool {
					static constexpr int8_t kDec[128] = {
						-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
						-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
						-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
						52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
						-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
						15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
						-1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
						41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1
					};
					picojson::value cv;
					if (!picojson::parse(cv, body).empty() || !cv.is<picojson::object>())
						return false;
					const auto& co = cv.get<picojson::object>();
					const auto it = co.find("dataB64");
					if (it == co.end() || !it->second.is<std::string>())
						return false;
					std::vector<uint8_t> wire;
					uint32_t acc = 0u;
					int bits = 0;
					for (unsigned char c : it->second.get<std::string>())
					{
						if (c == '=' || c >= 128u || kDec[c] < 0) continue;
						acc = (acc << 6) | static_cast<uint32_t>(kDec[c]);
						bits += 6;
						if (bits >= 8) { bits -= 8; wire.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu)); }
					}
					smash4_online::SpectateChunk dec{};
					if (smash4_online::decode_spectate_chunk(wire.data(), wire.size(), dec) !=
					    smash4_online::SpectateDecodeStatus::kOk)
						return false;
					outKind = dec.header.kind;
					outFirstFrame = (dec.header.kind == smash4_online::SpectateChunkKind::kFrames)
						? dec.frame_chunk.first_frame
						: -1;
					return true;
				};

				std::mutex m;
				int failCountForF0 = 0;
				int failCountForF30 = 0;
				int accepted400Count = 0;
				bool resyncPending = false;
				int32_t expectedNextFrame = 0;
				std::vector<std::pair<smash4_online::SpectateChunkKind, int32_t>> delivered;

				ForGloryOnline::CoreBackend::SetActive(true);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43119u, "http://127.0.0.1:18082");
				ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
					[&](const std::string&,
					    const std::string& url,
					    const std::string& body,
					    const std::vector<std::pair<std::string, std::string>>&,
					    std::function<void(smash4_online::HttpPostResponse)> cb) {
						if (url.find("/v1/live/offer") != std::string::npos)
						{
							cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
							return;
						}
						if (url.find("/chunk") != std::string::npos)
						{
							smash4_online::SpectateChunkKind kind{};
							int32_t firstFrame = -1;
							CHECK(decodeChunkKindAndFirstFrame(body, kind, firstFrame));
							std::lock_guard lk(m);
							// Inject 1 transient 429 on firstFrame=0 -> must retry exact chunk & succeed!
							if (kind == smash4_online::SpectateChunkKind::kFrames && firstFrame == 0 && failCountForF0 < 1)
							{
								++failCountForF0;
								cb({ true, 429, R"({"error":"rate_limited"})", {} });
								return;
							}
							// Inject 3 consecutive 503 failures on firstFrame=30 (exhausting 2 retries) ->
							// must prepend resync S4SH BEFORE firstFrame=60 so mm accepts f=60 with 200!
							if (kind == smash4_online::SpectateChunkKind::kFrames && firstFrame == 30 && failCountForF30 < 3)
							{
								++failCountForF30;
								cb({ false, 0, {}, {} });
								return;
							}
							if (kind == smash4_online::SpectateChunkKind::kHeader)
							{
								resyncPending = true;
								delivered.push_back({ kind, -1 });
								cb({ true, 200, R"({"accepted":true})", {} });
								return;
							}
							if (kind == smash4_online::SpectateChunkKind::kFrames)
							{
								if (firstFrame != expectedNextFrame && !resyncPending)
								{
									++accepted400Count;
									cb({ true, 400, R"({"error":"NonContiguousFrame"})", {} });
									return;
								}
								resyncPending = false;
								expectedNextFrame = firstFrame + 30;
								delivered.push_back({ kind, firstFrame });
								cb({ true, 200, R"({"accepted":true})", {} });
								return;
							}
							delivered.push_back({ kind, -1 });
							cb({ true, 200, R"({"accepted":true})", {} });
							return;
						}
						cb({ true, 200, R"({"ok":true})", {} });
					});

				const auto setup = MakeDoublesSetup(0xCAFEBABE00000773ULL, 1u);
				ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
				sm.matchId = "m-805-1111111166666666";
				sm.gameNumber = 1u;
				sm.localSlot = 0u;
				sm.listed = true;
				sm.mode = "ranked";
				sm.setupOpt = &setup;
				ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);

				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
				for (int32_t f = 0; f < 120; ++f)
					CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x7730u + static_cast<uint32_t>(f)));

				// End game -> post-game drain flushes S4SH + f=0 (retried once after 429 with >=1s backoff) +
				// f=30 (dropped after 2 backed-off retries -> resync S4SH prepended with >=1s backoff!) +
				// f=60 + f=90 + S4SE.
				const uint64_t tEnd = steadyNowUs();
				ForGloryOnline::CoreBackend::ReplayEndGame("{}", 120u);
				ForGloryOnline::CoreBackend::SpectateEndGame();

				// Finding 4a: HTTP 429 retry MUST NOT fire 0ms back-to-back inside the same 1s window!
				CHECK(failCountForF0 == 1);
				CHECK(failCountForF30 == 0);
				// Still inside the 1s backoff window (+0.5s) -> still 0 retries!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 500'000ull);
				CHECK(failCountForF30 == 0);
				// Past 1s backoff (+1.1s) -> f=0 retry succeeds, then f=30 hits first failure & backs off 1s!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 1'100'000ull);
				CHECK(failCountForF30 == 1);
				// Still inside f=30's 1s backoff (+1.6s) -> no immediate retry!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 1'600'000ull);
				CHECK(failCountForF30 == 1);
				// Past f=30's 1s backoff (+2.2s) -> f=30 retry #1 fails & backs off 2s!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 2'200'000ull);
				CHECK(failCountForF30 == 2);
				// Still inside f=30's 2s backoff (+3.7s) -> no retry yet!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 3'700'000ull);
				CHECK(failCountForF30 == 2);
				// Past f=30's 2s backoff (+4.3s) -> f=30 retry #2 fails (exhausted) & prepends resync S4SH with 1s backoff!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 4'300'000ull);
				CHECK(failCountForF30 == 3);
				// Resync S4SH must NOT fire immediately inside the same 1s window (+4.8s)!
				{
					std::lock_guard lk(m);
					bool sawF60Early = false;
					for (const auto& d : delivered)
						if (d.first == smash4_online::SpectateChunkKind::kFrames && d.second == 60)
							sawF60Early = true;
					CHECK(!sawF60Early);
				}
				// Past resync S4SH 1s backoff (+5.4s) -> resync S4SH + f=60 + f=90 + S4SE all deliver cleanly!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(tEnd + 5'400'000ull);

				CHECK(failCountForF0 == 1);
				CHECK(failCountForF30 == 3);
				CHECK(accepted400Count == 0); // ZERO 400 NonContiguousFrame errors!
				bool sawF0 = false, sawF60 = false, sawF90 = false, sawResyncBeforeF60 = false, sawEnd = false;
				for (size_t i = 0u; i < delivered.size(); ++i)
				{
					if (delivered[i].first == smash4_online::SpectateChunkKind::kFrames && delivered[i].second == 0) sawF0 = true;
					if (delivered[i].first == smash4_online::SpectateChunkKind::kFrames && delivered[i].second == 60)
					{
						sawF60 = true;
						if (i > 0u && delivered[i - 1u].first == smash4_online::SpectateChunkKind::kHeader)
							sawResyncBeforeF60 = true;
					}
					if (delivered[i].first == smash4_online::SpectateChunkKind::kFrames && delivered[i].second == 90) sawF90 = true;
					if (delivered[i].first == smash4_online::SpectateChunkKind::kEnd) sawEnd = true;
				}
				CHECK(sawF0);
				CHECK(sawResyncBeforeF60);
				CHECK(sawF60);
				CHECK(sawF90);
				CHECK(sawEnd);

				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			// Subtest F (Finding 3): Failed mid-game POST /resume (429 -> 503 -> 200) MUST NOT wedge
			// permanently in kStandby; retries with bounded exponential backoff (1s -> 2s) and recovers!
			{
				std::mutex m;
				int resumeAttempts = 0;
				std::vector<std::string> urls;
				ForGloryOnline::CoreBackend::SetActive(true);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43120u, "http://127.0.0.1:18082");
				ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
					[&](const std::string&,
					    const std::string& url,
					    const std::string&,
					    const std::vector<std::pair<std::string, std::string>>&,
					    std::function<void(smash4_online::HttpPostResponse)> cb) {
						{
							std::lock_guard lk(m);
							urls.push_back(url);
						}
						if (url.find("/v1/live/offer") != std::string::npos)
							cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
						else if (url.find("/resume") != std::string::npos)
						{
							int attempt = 0;
							{
								std::lock_guard lk(m);
								attempt = ++resumeAttempts;
							}
							if (attempt == 1)
								cb({ true, 429, R"({"error":"rate_limited"})", {} });
							else if (attempt == 2)
								cb({ true, 503, R"({"error":"unavailable"})", {} });
							else
								cb({ true, 200, R"({"role":"primary","fromFrame":60,"rateBps":24576})", {} });
						}
						else
							cb({ true, 200, R"({"accepted":true})", {} });
					});

				const auto setup = MakeDoublesSetup(0xCAFEBABE00000806ULL, 1u);
				ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
				sm.matchId = "m-806-1111111177777777";
				sm.gameNumber = 1u;
				sm.localSlot = 0u;
				sm.listed = true;
				sm.mode = "ranked";
				sm.setupOpt = &setup;
				ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
				for (int32_t f = 0; f < 60; ++f)
					CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x8060u + static_cast<uint32_t>(f)));
				const uint64_t t0 = steadyNowUs();
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'000'000ull);
				// Trigger congestion pause (5f rollback spike) -> kStandby.
				ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
					t0 + 1'100'000ull, 20.0f, 60u, 1u, 5u, 5u, 0u, nullptr);
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'200'000ull);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kStandby);

				// Clean telemetry for >=5s (clean_resume_ms) -> mid-game POST /resume attempt #1 returns 429!
				ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
					t0 + 1'300'000ull, 20.0f, 120u, 1u, 5u, 0u, 0u, nullptr);
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'400'000ull);
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 6'500'000ull);
				CHECK(resumeAttempts == 1);
				CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kStandby);

				// Before 1s backoff (+7.0s): MUST NOT retry yet.
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 7'000'000ull);
				CHECK(resumeAttempts == 1);

				// Past 1s backoff (+7.6s): retry #2 fires and gets 503 -> schedules 2s backoff.
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 7'600'000ull);
				CHECK(resumeAttempts == 2);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kStandby);

				// Before 2s backoff (+9.1s): MUST NOT retry yet.
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 9'100'000ull);
				CHECK(resumeAttempts == 2);

				// Past 2s backoff (+9.7s): retry #3 fires, gets 200 role=primary -> recovers cleanly!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 9'700'000ull);
				CHECK(resumeAttempts == 3);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			// Subtest G (Finding 4b): Cross-stream stale retry drop -> timed-out/5xx in-flight chunk
			// from Match A completing AFTER switching to Match B MUST be dropped (0 retries of Match A)!
			{
				std::mutex m;
				std::vector<std::string> urls;
				std::function<void(smash4_online::HttpPostResponse)> deferredMatchAChunkCb;
				ForGloryOnline::CoreBackend::SetActive(true);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43121u, "http://127.0.0.1:18082");
				ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
					[&](const std::string&,
					    const std::string& url,
					    const std::string&,
					    const std::vector<std::pair<std::string, std::string>>&,
					    std::function<void(smash4_online::HttpPostResponse)> cb) {
						{
							std::lock_guard lk(m);
							urls.push_back(url);
						}
						if (url.find("/v1/live/offer") != std::string::npos)
						{
							cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
							return;
						}
						// Hold Match A's first /chunk in-flight asynchronously!
						if (url.find("s4_810_") != std::string::npos && url.find("/chunk") != std::string::npos &&
						    !deferredMatchAChunkCb)
						{
							deferredMatchAChunkCb = std::move(cb);
							return;
						}
						cb({ true, 200, R"({"accepted":true})", {} });
					});

				const auto setupA = MakeDoublesSetup(0xCAFEBABE00000810ULL, 1u);
				ForGloryOnline::CoreBackend::SpectateMatchMeta smA{};
				smA.matchId = "m-810-1111111188888888";
				smA.gameNumber = 1u;
				smA.localSlot = 0u;
				smA.listed = true;
				smA.mode = "ranked";
				smA.setupOpt = &setupA;
				ForGloryOnline::CoreBackend::SpectateBeginMatch(smA);

				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
				for (int32_t f = 0; f < 30; ++f)
					CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x8100u + static_cast<uint32_t>(f)));
				const uint64_t t0 = steadyNowUs();
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'000'000ull);
				CHECK(static_cast<bool>(deferredMatchAChunkCb));

				// Switch to Match B BEFORE Match A's in-flight chunk finishes!
				const auto setupB = MakeDoublesSetup(0xCAFEBABE00000811ULL, 1u);
				ForGloryOnline::CoreBackend::SpectateMatchMeta smB{};
				smB.matchId = "m-811-1111111199999999";
				smB.gameNumber = 1u;
				smB.localSlot = 0u;
				smB.listed = true;
				smB.mode = "ranked";
				smB.setupOpt = &setupB;
				ForGloryOnline::CoreBackend::SpectateBeginMatch(smB);

				const size_t matchAChunksBeforeFailure = countUrl(m, urls, "s4_810_1111111188888888/chunk");
				// Now Match A's stale in-flight chunk times out (503/transport failure)!
				deferredMatchAChunkCb({ false, 0, {}, {} });
				// Advance past any retry backoff window and pump Match B!
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 3'000'000ull);
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 5'000'000ull);
				// Match A MUST NOT have been retried into Match B's drain queue!
				CHECK(countUrl(m, urls, "s4_810_1111111188888888/chunk") == matchAChunksBeforeFailure);

				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			// Subtest H (Finding 2 - P1): TOCTOU race on g_spectateDeferredStop ->
			// (1) /resume completing synchronously INSIDE deferred.FlushUnlocked() during
			//     StopSpectateUploaderLocked(..., completed=true, sendStop=true) fires POST /stop
			//     EXACTLY ONCE strictly after /resume and drain chunks!
			// (2) Async /resume completing after StopSpectateUploaderLocked returns also fires POST /stop
			//     EXACTLY ONCE strictly after drain chunks!
			// (3) Re-entrant SpectateEndGame() while awaiting /resume emits at most ONE POST /resume,
			//     and subsequent StopSpectateUploaderLocked(..., completed=true, sendStop=true) still
			//     fires POST /stop EXACTLY ONCE!
			{
				// H1: Synchronous /resume inside FlushUnlocked() on 61 frames with sendStop=true.
				std::mutex m;
				std::vector<std::string> urls;
				std::vector<std::string> chunks;
				setupPausedPrimary("m-814-11111111bbbb1111", R"({"role":"primary","fromFrame":30,"rateBps":24576})", m, urls, chunks, true);
				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> tailPads{};
				CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(60, 0x0Fu, tailPads, 4u, 0x8140u));
				{
					std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
					ForGloryOnline::CoreBackend::Detail::StopSpectateUploaderLocked(
						61u, /*completed=*/true, /*sendStop=*/true, /*forShutdown=*/false);
				}
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(countUrl(m, urls, "/stop") == 1u);
				// /stop MUST come strictly AFTER /resume and the drained chunks!
				{
					std::lock_guard lk(m);
					size_t resumeIdx = SIZE_MAX;
					size_t lastChunkIdx = 0u;
					size_t stopIdx = SIZE_MAX;
					for (size_t i = 0u; i < urls.size(); ++i)
					{
						if (urls[i].find("/resume") != std::string::npos) resumeIdx = i;
						if (urls[i].find("/chunk") != std::string::npos) lastChunkIdx = i;
						if (urls[i].find("/stop") != std::string::npos) stopIdx = i;
					}
					CHECK(resumeIdx != SIZE_MAX);
					CHECK(stopIdx != SIZE_MAX);
					CHECK(resumeIdx < lastChunkIdx);
					CHECK(lastChunkIdx < stopIdx);
				}
				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}
			{
				// H2 + Finding 3b: Async /resume captured from SpectateEndGame(), re-entrant
				// SpectateEndGame() emits 0 duplicate /resume, then StopSpectateUploaderLocked(true, true)
				// arms deferred stop and async /resume completion fires POST /stop EXACTLY ONCE!
				std::mutex m;
				std::vector<std::string> urls;
				std::function<void(smash4_online::HttpPostResponse)> pendingResumeCb;
				ForGloryOnline::CoreBackend::SetActive(true);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43122u, "http://127.0.0.1:18082");
				ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
					[&](const std::string&,
					    const std::string& url,
					    const std::string&,
					    const std::vector<std::pair<std::string, std::string>>&,
					    std::function<void(smash4_online::HttpPostResponse)> cb) {
						{
							std::lock_guard lk(m);
							urls.push_back(url);
						}
						if (url.find("/v1/live/offer") != std::string::npos)
							cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
						else if (url.find("/resume") != std::string::npos)
							pendingResumeCb = std::move(cb);
						else
							cb({ true, 200, R"({"accepted":true})", {} });
					});

				const auto setup = MakeDoublesSetup(0xCAFEBABE00000815ULL, 1u);
				ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
				sm.matchId = "m-815-11111111bbbb2222";
				sm.gameNumber = 1u;
				sm.localSlot = 0u;
				sm.listed = true;
				sm.mode = "ranked";
				sm.setupOpt = &setup;
				ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);

				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
				for (int32_t f = 0; f < 61; ++f)
					CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x0Fu, pads, 4u, 0x8150u + static_cast<uint32_t>(f)));
				const uint64_t t0 = steadyNowUs();
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'000'000ull);
				ForGloryOnline::CoreBackend::SpectateObserveTransportMetricsForTest(
					t0 + 1'100'000ull, 20.0f, 61u, 1u, 5u, 5u, 0u, nullptr);
				ForGloryOnline::CoreBackend::SpectatePumpOnce(t0 + 1'200'000ull);
				CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().paused_for_congestion);

				// First SpectateEndGame() sends 1 /resume (held async); re-entrant SpectateEndGame() sends 0 more!
				ForGloryOnline::CoreBackend::ReplayEndGame("{}", 61u);
				ForGloryOnline::CoreBackend::SpectateEndGame();
				ForGloryOnline::CoreBackend::SpectateEndGame();
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(static_cast<bool>(pendingResumeCb));

				// Now set ends while /resume is still in flight -> arms deferred stop, 0 /stop yet.
				{
					std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
					ForGloryOnline::CoreBackend::Detail::StopSpectateUploaderLocked(
						61u, /*completed=*/true, /*sendStop=*/true, /*forShutdown=*/false);
				}
				CHECK(countUrl(m, urls, "/resume") == 1u);
				CHECK(countUrl(m, urls, "/stop") == 0u);

				// Now async /resume resolves -> drains remaining chunks + fires POST /stop EXACTLY ONCE!
				pendingResumeCb({ true, 200, R"({"role":"primary","fromFrame":30,"rateBps":24576})", {} });
				CHECK(countUrl(m, urls, "/stop") == 1u);

				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
			}

			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
			fs::remove_all(tmpDir, ec);
		}
	}

	void TestSpectateBoUiBlindReviewRegressions()
	{
		std::cout << "[Test] Spectate BO UI blind-review regressions (LIVE pill & 60fps pacer, catch-up vs GO LIVE, between-games hold -> end-countdown, B-button cancel)\n";

		// 1. P0-2: Live 60 fps + target_speed nanosecond pacer prevents VSync-off buffer drain.
		{
			constexpr uint64_t t0 = 1'000'000'000ull;
			// Initial call anchors to nowNs (zero burst).
			CHECK(Smash4Spectate::ComputeSpectatePaceDeadlineNs(0u, t0, 1.0f) == t0);
			// 1.0x -> +16,666,667 ns.
			const uint64_t d1x = Smash4Spectate::ComputeSpectatePaceDeadlineNs(t0, t0 + 1'000'000ull, 1.0f);
			CHECK(d1x == t0 + 16'666'667ull);
			// 0.98x slow nudge (when ahead < 120f) -> slower period (~17.007ms) to rebuild jitter buffer.
			const uint64_t dSlow = Smash4Spectate::ComputeSpectatePaceDeadlineNs(t0, t0 + 1'000'000ull, 0.98f);
			CHECK(dSlow > d1x && (dSlow - t0) >= 17'000'000ull && (dSlow - t0) <= 17'015'000ull);
			// 1.02x fast nudge -> slightly faster period (~16.340ms).
			const uint64_t dFast = Smash4Spectate::ComputeSpectatePaceDeadlineNs(t0, t0 + 1'000'000ull, 1.02f);
			CHECK(dFast < d1x && (dFast - t0) >= 16'330'000ull && (dFast - t0) <= 16'350'000ull);
			// Re-anchors cleanly after >100ms stall (never bursts).
			CHECK(Smash4Spectate::ComputeSpectatePaceDeadlineNs(t0, t0 + 250'000'000ull, 1.0f) == t0 + 250'000'000ull);
		}

		// 2. P1-1 + P1-2 + P2-1/2: Overlay text plans & B-button catch-up cancel edge detector.
		{
			// Active catch-up MUST suppress "GO LIVE -Ns" in the top-right pill!
			Smash4Spectate::OverlaySnapshot catchupSnap{};
			catchupSnap.active = true;
			catchupSnap.phase = Smash4Spectate::UiPillPhase::kBehindLive;
			catchupSnap.catchingUp = true;
			catchupSnap.userDroppedCatchUp = false;
			catchupSnap.liveLagSeconds = 32.0f;
			catchupSnap.catchupPercent = 11u;
			catchupSnap.catchupEtaSeconds = 24u;
			const auto catchupPlan = Smash4SpectateOverlay::BuildPillTextPlan(catchupSnap);
			CHECK(!catchupPlan.clickableGoLive);
			CHECK(catchupPlan.badgeLabel == "CATCHING UP");
			CHECK(catchupPlan.badgeLabel.find("GO LIVE") == std::string::npos);
			CHECK(Smash4SpectateOverlay::BuildCatchupText(catchupSnap) == "Catching up to live (11%) - about 24s");

			// 1x behind-live (userDroppedCatchUp) MUST enable clickable "GO LIVE -Ns"!
			Smash4Spectate::OverlaySnapshot behind1x = catchupSnap;
			behind1x.catchingUp = false;
			behind1x.userDroppedCatchUp = true;
			const auto behindPlan = Smash4SpectateOverlay::BuildPillTextPlan(behind1x);
			CHECK(behindPlan.clickableGoLive);
			CHECK(behindPlan.badgeLabel == "GO LIVE -32s");
			CHECK(Smash4SpectateOverlay::BuildCatchupText(behind1x).empty());

			// Between-games hold emits upper-center between-games pill; end-countdown takes over cleanly!
			Smash4Spectate::OverlaySnapshot betweenSnap{};
			betweenSnap.active = true;
			betweenSnap.phase = Smash4Spectate::UiPillPhase::kBetweenGames;
			CHECK(Smash4SpectateOverlay::BuildBetweenGamesText(betweenSnap) == "Between games - waiting for next match...");
			CHECK(Smash4SpectateOverlay::BuildEndCountdownText(betweenSnap).empty());

			Smash4Spectate::OverlaySnapshot endSnap = betweenSnap;
			endSnap.phase = Smash4Spectate::UiPillPhase::kEnded;
			endSnap.endCountdownActive = true;
			endSnap.endCountdownSecondsLeft = 5u;
			CHECK(Smash4SpectateOverlay::BuildBetweenGamesText(endSnap).empty());
			CHECK(Smash4SpectateOverlay::BuildEndCountdownText(endSnap) == "Stream ended - closing in 5s");

			// Controller B-button rising edge cancels catch-up (held B ignored; chat text input suppressed).
			Smash4SpectateOverlay::CatchupCancelTracker tr{};
			CHECK(!Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, true, false, /*cancelButtonDown=*/true));
			CHECK(!Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, true, false, /*cancelButtonDown=*/true));
			CHECK(!Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, true, false, /*cancelButtonDown=*/false));
			CHECK(Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, true, false, /*cancelButtonDown=*/true));
			// Suppressed while typing in chat.
			CHECK(!Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, false, false, false));
			CHECK(!Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, true, true, false));
			CHECK(!Smash4SpectateOverlay::DetectCatchupCancelEdge(tr, true, true, true));
		}

		// 3. End-to-end: Playing state with ahead >= 30f emits LIVE (never BUFFERING),
		//    and frozen BetweenGames hold transitions cleanly to EndCountdown on streamOver=true!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_bo_ui_regressions_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			const fs::path commPath = tmpDir / "bo_comm.json";
			const fs::path g1Path = tmpDir / "bo_game1.sm4live";
			WriteAllBytes(g1Path, BuildSm4LiveBytes(4196250922u, 1u, 210u, /*includeEnd=*/false, 0xAABBCCDDEEFF0011ULL));
			WriteAllText(commPath,
				R"({"mode":"mirror","commandId":"cmd-bo","streamOver":false,"closeOnEnd":false,"queue":[{"path":"bo_game1.sm4live","cut":false}]})");

			Smash4Spectate::SetTestClockMsForTest(10000u);
			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);
			Smash4Spectate::OnMatchSimStarted();

			// Play until ahead == 59f (still >= 30f, steady playing) -> MUST emit LIVE, NEVER BUFFERING!
			for (int i = 0; i < 151; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				const uint32_t ahead = (ov.liveEdgeFrame > ov.currentFrame) ? (ov.liveEdgeFrame - ov.currentFrame) : 0u;
				CHECK(ahead >= 30u);
				CHECK(ov.phase == Smash4Spectate::UiPillPhase::kLive);
				const auto plan = Smash4SpectateOverlay::BuildPillTextPlan(ov);
				CHECK(plan.showRedDot);
				CHECK(!plan.showAmberDot);
				CHECK(plan.badgeLabel == "LIVE");
			}

			// Mark cut=true, streamOver=false and drain remaining frames -> BetweenGames hold!
			WriteAllText(commPath,
				R"({"mode":"mirror","commandId":"cmd-bo","streamOver":false,"closeOnEnd":false,"queue":[{"path":"bo_game1.sm4live","cut":true}]})");
			for (int i = 0; i < 65; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				CHECK(ov.phase == Smash4Spectate::UiPillPhase::kBetweenGames);
				CHECK(!ov.endCountdownActive);
				CHECK(Smash4SpectateOverlay::BuildBetweenGamesText(ov) == "Between games - waiting for next match...");
				CHECK(Smash4SpectateOverlay::BuildEndCountdownText(ov).empty());
			}

			// While still frozen on the final frame, flip streamOver=true + closeOnEnd=true ->
			// RunEndCountdownHoldStepForTest MUST transition cleanly from BetweenGames -> EndCountdown and repaint!
			static std::atomic<int> s_repaints{ 0 };
			s_repaints.store(0, std::memory_order_release);
			Smash4Spectate::RegisterBufferingRepaintCallback([]() noexcept {
				s_repaints.fetch_add(1, std::memory_order_relaxed);
			});
			std::atomic<bool> observedCountdown{ false };
			std::thread driver([&]() {
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
				WriteAllText(commPath,
					R"({"mode":"mirror","commandId":"cmd-bo","streamOver":true,"closeOnEnd":true,"queue":[{"path":"bo_game1.sm4live","cut":true}]})");
				for (int tries = 0; tries < 50; ++tries)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
					const auto ov = Smash4Spectate::GetOverlaySnapshot();
					if (ov.phase == Smash4Spectate::UiPillPhase::kEnded &&
					    ov.endCountdownActive &&
					    ov.endCountdownSecondsLeft == 5u &&
					    Smash4SpectateOverlay::BuildEndCountdownText(ov) == "Stream ended - closing in 5s" &&
					    Smash4SpectateOverlay::BuildBetweenGamesText(ov).empty())
					{
						observedCountdown.store(true, std::memory_order_release);
						break;
					}
				}
				Smash4Spectate::RequestExitSpectate();
			});
			const bool froze = Smash4Spectate::RunEndCountdownHoldStepForTest(3000u);
			driver.join();
			Smash4Spectate::RegisterBufferingRepaintCallback(nullptr);
			CHECK(froze);
			CHECK(observedCountdown.load(std::memory_order_acquire));
			CHECK(s_repaints.load(std::memory_order_acquire) >= 2);

			Smash4Spectate::SetTestClockMsForTest(std::nullopt);
			Smash4Spectate::Shutdown();
			fs::remove_all(tmpDir, ec);
		}
	}
	void TestPrivateRoomWatchDecoupledUpload()
	{
		struct CapturedHttp
		{
			std::string method;
			std::string url;
			std::string body;
		};
		std::mutex capMtx;
		std::vector<CapturedHttp> calls;
		struct PendingReply
		{
			std::function<void(smash4_online::HttpPostResponse)> cb;
			smash4_online::HttpPostResponse resp;
		};
		std::vector<PendingReply> replies;
		auto drainReplies = [&]() {
			for (;;)
			{
				std::vector<PendingReply> batch;
				{
					std::lock_guard lk(capMtx);
					batch.swap(replies);
				}
				if (batch.empty())
					break;
				for (auto& r : batch)
				{
					if (r.cb)
						r.cb(std::move(r.resp));
				}
			}
		};

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_priv_room_watch_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		WriteAllText(tmpDir / "user.json",
			R"({"uid":"u-inv-0","playKey":"pk-inv-secret","connectCode":"INV#1","displayName":"InvP1","accountsUrl":"http://127.0.0.1:18080"})");

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:18080");
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
			[&](const std::string& method,
			    const std::string& url,
			    const std::string& body,
			    const std::vector<std::pair<std::string, std::string>>&,
			    std::function<void(smash4_online::HttpPostResponse)> cb) {
				std::lock_guard lk(capMtx);
				calls.push_back({ method, url, body });
				if (url.find("/v1/live/offer") != std::string::npos)
					replies.push_back({ cb, { true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} } });
				else if (url.find("/chunk") != std::string::npos)
					replies.push_back({ cb, { true, 200, R"({"accepted":true})", {} } });
				else
					replies.push_back({ cb, { true, 200, R"({"ok":true})", {} } });
			});

		const auto setup = MakeDoublesSetup(0xCAFEBABE12345678ULL, 1u);
		ForGloryOnline::CoreBackend::SpectateMatchMeta meta{};
		meta.matchId = "r-INV999-303-cafebabe12345678";
		meta.gameNumber = 1u;
		meta.localSlot = 0u;
		meta.listed = false;
		meta.roomWatchEnabled = true;
		meta.mode = "room";
		meta.region = "NA";
		meta.modKey = "vanilla";
		meta.manifestSha256Hex = std::string(64u, 'c');
		meta.roomCode = "INV999";
		meta.setupOpt = &setup;
		for (uint8_t s = 0u; s < 2u; ++s)
		{
			ForGloryOnline::CoreBackend::SpectateOfferPlayerMeta p{};
			p.slot = s;
			p.uid = "u-inv-" + std::to_string(s);
			p.displayName = "InvP" + std::to_string(s + 1u);
			p.fighterId = static_cast<uint16_t>(4u + s);
			meta.players.push_back(std::move(p));
		}

		ForGloryOnline::CoreBackend::SpectateBeginMatch(meta);
		drainReplies();

		std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
		for (int32_t f = 0; f < 45; ++f)
		{
			pads[0].sx = static_cast<int8_t>(f);
			CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x03u, pads, 2u, 0x5000u + static_cast<uint32_t>(f)));
		}
		ForGloryOnline::CoreBackend::SpectatePumpOnce(1'000'000ull);
		drainReplies();
		ForGloryOnline::CoreBackend::SpectatePumpOnce(2'000'000ull);
		drainReplies();
		ForGloryOnline::CoreBackend::SpectateEndGame();
		drainReplies();
		ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
		drainReplies();

		bool sawOffer = false;
		bool sawChunk = false;
		bool sawStop = false;
		{
			std::lock_guard lk(capMtx);
			for (const auto& c : calls)
			{
				if (c.url.find("/v1/live/offer") != std::string::npos)
				{
					sawOffer = true;
					picojson::value v;
					CHECK(picojson::parse(v, c.body).empty() && v.is<picojson::object>());
					const auto& o = v.get<picojson::object>();
					CHECK(o.at("listed").get<bool>() == false);
					CHECK(o.at("roomWatchEnabled").get<bool>() == true);
				}
				else if (c.url.find("/chunk") != std::string::npos)
				{
					sawChunk = true;
				}
				else if (c.url.find("/stop") != std::string::npos)
				{
					sawStop = true;
				}
			}
		}
		CHECK(sawOffer);
		CHECK(sawChunk);
		CHECK(sawStop);

		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
		ForGloryOnline::CoreBackend::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		fs::remove_all(tmpDir, ec);
	}

	void TestV0330SpectateGoLiveAndBootAudioSuppression()
	{
		std::cout << "[Test] 0.3.30 Spectate: boot/between-game audio suppression, GO LIVE dead-zone guard, stride-present & GPU drain\n";

		// 1. Pure host-audio mute policy across all spectate lifecycle phases.
		CHECK(!Smash4Spectate::ShouldMuteHostAudioForSpectateState(false, false, false, false, false, false, false));
		CHECK(Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, /*baseSnap=*/false, false, false, false, false, false));
		CHECK(Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, true, /*launched=*/false, false, false, false, false));
		CHECK(Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, true, true, /*simStarted=*/false, false, false, false));
		CHECK(Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, true, true, true, /*finished=*/true, false, false));
		CHECK(Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, true, true, true, false, /*buffering=*/true, false));
		CHECK(Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, true, true, true, false, false, /*catchup=*/true));
		// Only unmuted during active live 1x gameplay!
		CHECK(!Smash4Spectate::ShouldMuteHostAudioForSpectateState(true, true, true, true, false, false, false));

		// 2. Pure "GO LIVE" pill Schmitt-trigger hysteresis & dead-zone guard:
		//    Never show a no-op "GO LIVE -2s" when already <= 180f cushion, and never flash on normal 4.0s chunk bursts.
		CHECK(!Smash4Spectate::ShouldShowBehindLivePill(false, /*userDropped=*/true, /*ahead=*/120u, /*currentlyBehind=*/true));
		CHECK(!Smash4Spectate::ShouldShowBehindLivePill(false, /*userDropped=*/true, /*ahead=*/180u, /*currentlyBehind=*/true));
		CHECK(Smash4Spectate::ShouldShowBehindLivePill(false, /*userDropped=*/true, /*ahead=*/181u, /*currentlyBehind=*/true));
		CHECK(!Smash4Spectate::ShouldShowBehindLivePill(false, /*userDropped=*/true, /*ahead=*/239u, /*currentlyBehind=*/false));
		CHECK(Smash4Spectate::ShouldShowBehindLivePill(false, /*userDropped=*/true, /*ahead=*/240u, /*currentlyBehind=*/false));
		CHECK(Smash4Spectate::ShouldShowBehindLivePill(/*catchingUp=*/true, false, 150u, false));
		CHECK(!Smash4Spectate::ShouldShowBehindLivePill(false, false, 241u, /*currentlyBehind=*/false));
		CHECK(!Smash4Spectate::ShouldShowBehindLivePill(false, false, 329u, /*currentlyBehind=*/false));
		CHECK(Smash4Spectate::ShouldShowBehindLivePill(false, false, 330u, /*currentlyBehind=*/false));
		CHECK(Smash4Spectate::ShouldShowBehindLivePill(false, false, 241u, /*currentlyBehind=*/true));
		CHECK(!Smash4Spectate::ShouldShowBehindLivePill(false, false, 240u, /*currentlyBehind=*/true));

		// 3. Pure Latte swap-present & GPU idle drain predicates (fixes frozen screen + 0x1357abc0 GPU cmd error).
		CHECK(Smash4Spectate::ShouldPresentSpectateSwapInLatte(/*spectateRollbackActive=*/true, /*skipPresent=*/true));
		CHECK(Smash4Spectate::ShouldPresentSpectateSwapInLatte(/*spectateRollbackActive=*/true, /*skipPresent=*/false));
		CHECK(!Smash4Spectate::ShouldPresentSpectateSwapInLatte(/*spectateRollbackActive=*/false, /*skipPresent=*/true));
		CHECK(Smash4Spectate::ShouldPresentSpectateSwapInLatte(/*spectateRollbackActive=*/false, /*skipPresent=*/false));

		CHECK(Rollback::ShouldDrainGpuBeforeEnteringResim(/*prevWasResim=*/false, /*nextIsResim=*/true, 0u));
		CHECK(Rollback::ShouldDrainGpuBeforeEnteringResim(/*prevWasResim=*/true, /*nextIsResim=*/true, 42u));
		CHECK(!Rollback::ShouldDrainGpuBeforeEnteringResim(/*prevWasResim=*/true, /*nextIsResim=*/true, 0u));
		CHECK(!Rollback::ShouldDrainGpuBeforeEnteringResim(/*prevWasResim=*/false, /*nextIsResim=*/false, 42u));
		CHECK(!Rollback::ShouldDrainGpuBeforeEnteringResim(/*prevWasResim=*/true, /*nextIsResim=*/false, 42u));

		// 4. End-to-end Smash4Spectate boot audio mute -> live 1x unmute -> GO LIVE no-op guard -> shutdown unmute.
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_0330_golive_audio_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		const fs::path commPath = tmpDir / "comm.json";
		const fs::path g1Path = tmpDir / "game1.sm4live";
		WriteAllBytes(g1Path, BuildSm4LiveBytes(330001u, 1u, 300u, /*includeEnd=*/false, 0x33000001ULL));
		{
			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-0330");
			root["streamOver"] = picojson::value(false);
			root["closeOnEnd"] = picojson::value(true);
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(g1Path.string());
			q0["cut"] = picojson::value(false);
			q.emplace_back(std::move(q0));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());
		}

		// Cold boot: muted immediately on Init and stays muted before BaseSnapshot & before BattleScene::OnSimStart!
		Smash4Spectate::InitWithCommPathForTest(commPath);
		CHECK(Smash4Spectate::IsHostAudioMutedForTest());
		CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/false, /*inMatch=*/false));
		CHECK(Smash4Spectate::IsHostAudioMutedForTest());
		bool launched = false;
		CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
		CHECK(launched);
		CHECK(Smash4Spectate::IsHostAudioMutedForTest());

		// BattleScene::OnSimStart with 300f buffered (5.0s, < 360f auto-catchup) -> plays live 1x and UNMUTES!
		Smash4Spectate::OnMatchSimStarted();
		CHECK(!Smash4Spectate::IsHostAudioMutedForTest());

		// Click "GO LIVE" at ~299f ahead (> 180f cushion): IMMEDIATELY flips overlay to catchingUp=true,
		// mutes audio during fast-forward, catches up to <= 180f, and unmutes cleanly on arrival!
		Smash4Spectate::RequestCatchUpToLive();
		{
			const auto ovImmediate = Smash4Spectate::GetOverlaySnapshot();
			CHECK(ovImmediate.catchingUp);
			CHECK(ovImmediate.phase == Smash4Spectate::UiPillPhase::kBehindLive);
		}
		bool sawCatchupMuted = false;
		bool reachedLive = false;
		for (int i = 0; i < 140; ++i)
		{
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			const auto ov = Smash4Spectate::GetOverlaySnapshot();
			if (ov.catchingUp)
			{
				if (Smash4Spectate::IsHostAudioMutedForTest())
					sawCatchupMuted = true;
			}
			else
			{
				reachedLive = (ov.phase == Smash4Spectate::UiPillPhase::kLive);
				break;
			}
		}
		CHECK(sawCatchupMuted);
		CHECK(reachedLive);
		CHECK(!Smash4Spectate::IsHostAudioMutedForTest());

		// If user cancels catch-up while already within <= 180f cushion, next step clears userDroppedCatchUp
		// so the overlay stays LIVE instead of flashing a broken clickable "GO LIVE -2s" dead button.
		Smash4Spectate::CancelCatchUpAndWatchHere();
		CHECK(Smash4Spectate::PollOnceForTest(true, true));
		{
			const auto ov = Smash4Spectate::GetOverlaySnapshot();
			CHECK(ov.phase == Smash4Spectate::UiPillPhase::kLive);
			CHECK(!ov.userDroppedCatchUp);
			const auto pill = Smash4SpectateOverlay::BuildPillTextPlan(ov);
			CHECK(!pill.clickableGoLive);
		}

		Smash4Spectate::Shutdown();
		CHECK(!Smash4Spectate::IsHostAudioMutedForTest());
		fs::remove_all(tmpDir, ec);
	}

	void TestV0330NonDlcSpectateDlcStageGateAndMidSetStandby()
	{
		std::cout << "[Test] 0.3.30 Non-DLC Live Spectate DLC-Stage Gate (Base+DLC fighters OK, Cold DLC blocked, Mid-Set G1->G2 standby->G3 resume)\n";
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_v0330_nondlc_stage_gate";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		auto buildGameStream = [](uint32_t matchId,
		                          uint32_t gameNum,
		                          uint16_t stageId,
		                          uint16_t p1FighterId,
		                          uint16_t p2FighterId,
		                          uint32_t frameCount,
		                          bool includeEnd,
		                          uint64_t seed) -> std::vector<uint8_t> {
			smash4_online::MatchSetupPacket s4ms{};
			s4ms.mode = smash4_online::kMatchModeRanked;
			s4ms.stage_id = stageId;
			s4ms.stage_form = 0u;
			s4ms.stock_count = 2u;
			s4ms.time_seconds = 360u;
			s4ms.ruleset_bits = smash4_online::kRuleSkipResults;
			s4ms.match_index = gameNum;
			s4ms.set_game_number = gameNum;
			s4ms.session_seed = seed;
			s4ms.match_seed = smash4_online::derive_match_seed_v1(seed, gameNum);
			s4ms.active_player_mask = 0x03u;
			for (uint8_t s = 0u; s < 2u; ++s)
			{
				smash4_online::MatchPlayerSetup mp{};
				mp.slot = s;
				mp.pad_type = smash4_online::PadType::kGcc;
				mp.fighter_id = (s == 0u) ? p1FighterId : p2FighterId;
				mp.costume_id = s;
				mp.team_id = 0xFFu;
				s4ms.players.push_back(std::move(mp));
			}
			smash4_online::SpectateStreamHeader hdr{};
			hdr.match_id = matchId;
			hdr.game_number = gameNum;
			CHECK(smash4_online::encode_match_setup_packet(s4ms, hdr.match_setup_bytes));
			std::vector<uint8_t> out;
			smash4_online::SpectateUploader up;
			smash4_online::SpectateUploaderConfig ucfg{};
			ucfg.initial_role = smash4_online::SpectateRole::kPrimary;
			ucfg.num_players = 2u;
			ucfg.chunk_frames = 30u;
			ucfg.warmup_rate_bps = 1000000u;
			ucfg.steady_rate_bps = 1000000u;
			ucfg.drain_rate_bps = 1000000u;
			ucfg.max_unacked_bytes = 1024u * 1024u;
			ucfg.max_queue_bytes = 1024u * 1024u;
			smash4_online::SpectateUploaderCallbacks cbs{};
			cbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& b) {
				out.insert(out.end(), b.begin(), b.end());
				up.ack_bytes(b.size());
				return true;
			};
			CHECK(up.start(ucfg, hdr, std::move(cbs), 1000ull));
			std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
			for (uint32_t f = 0u; f < frameCount; ++f)
			{
				slots[0].pad.buttons = 0x0100u;
				slots[0].input_flags = smash4_online::kReplayInputFlagConnected;
				slots[1].pad.buttons = 0x0200u;
				slots[1].input_flags = smash4_online::kReplayInputFlagConnected;
				CHECK(up.push_confirmed_frame(static_cast<int32_t>(f), slots, 2u, 0ull, 0x100u + f, true));
			}
			if (includeEnd)
			{
				smash4_online::ReplayEndSummary endSummary{};
				endSummary.final_frame = frameCount;
				endSummary.end_method = smash4_online::ReplayEndMethod::kGame;
				endSummary.winner_slot = 0u;
				up.stop(&endSummary, 2000000ull);
			}
			else
			{
				up.pump_once(5000000ull);
			}
			return out;
		};

		// 1. Cold launch on an unowned DLC stage (stage 48 Dream Land 64) MUST fail closed:
		//    never requests match launch, sets kError with DLC message, keeps audio muted!
		{
			const fs::path commPath = tmpDir / "cold_dlc_comm.json";
			const fs::path statusPath = tmpDir / "cold_dlc_comm.json.status.json";
			const fs::path g1Path = tmpDir / "cold_dlc_g1.sm4live";
			WriteAllBytes(g1Path, buildGameStream(701u, 1u, /*stageId=*/48u, /*Cloud=*/55u, /*Bayo=*/58u, 240u, false, 0xAA01ULL));
			WriteAllText(commPath, R"({"mode":"mirror","commandId":"cmd-cold-dlc","queue":[{"path":"cold_dlc_g1.sm4live","cut":false}]})");

			Smash4Spectate::SetLocalUnownedDlcStageMaskForTest(Smash4Online::kAllDlcStagesUnownedMask);
			Smash4Spectate::InitWithCommPathForTest(commPath);
			bool reqLaunch = false;
			Smash4Online::MatchSetup sOut{};
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &reqLaunch, &sOut));
			CHECK(!reqLaunch);
			CHECK(Smash4Spectate::IsHostAudioMutedForTest());
			const auto ov = Smash4Spectate::GetOverlaySnapshot();
			CHECK(ov.phase == Smash4Spectate::UiPillPhase::kError);
			CHECK(ov.errorMessage.find("DLC stage") != std::string::npos);

			const std::string stTxt = ReadAllText(statusPath);
			picojson::value sv;
			CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
			if (sv.is<picojson::object>())
			{
				const auto& so = sv.get<picojson::object>();
				CHECK(so.at("state").get<std::string>() == "error");
				CHECK(so.at("error").get<std::string>().find("DLC stage") != std::string::npos);
			}
			Smash4Spectate::Shutdown();
		}

		// 2. Mid-Set Transition on Non-DLC spectator (unownedMask=0xFF):
		//    - G1: Base stage Smashville (30) with DLC fighters Cloud (55) vs Bayonetta (58) -> LAUNCHES cleanly!
		//    - G2: Unowned DLC stage Dream Land 64 (48) -> DOES NOT LAUNCH! Enters calm spectator standby
		//          (audio muted, "DLC STAGE" pill, "Game 2 is on a DLC stage - waiting for the next base-stage game (or close to return)",
		//           status.json state == "between")!
		//    - G3: Base stage Battlefield (1) with Ryu (54) vs Corrin (57) -> RESUMES AUTOMATICALLY!
		{
			const fs::path commPath = tmpDir / "midset_comm.json";
			const fs::path statusPath = tmpDir / "midset_comm.json.status.json";
			const fs::path g1Path = tmpDir / "midset_g1.sm4live";
			const fs::path g2Path = tmpDir / "midset_g2.sm4live";
			const fs::path g3Path = tmpDir / "midset_g3.sm4live";

			WriteAllBytes(g1Path, buildGameStream(702u, 1u, /*Smashville=*/30u, /*Cloud=*/55u, /*Bayo=*/58u, 200u, true, 0xBB01ULL));
			WriteAllBytes(g2Path, buildGameStream(702u, 2u, /*DreamLand64=*/48u, /*Cloud=*/55u, /*Bayo=*/58u, 200u, false, 0xBB02ULL));
			WriteAllBytes(g3Path, buildGameStream(702u, 3u, /*Battlefield=*/1u, /*Ryu=*/54u, /*Corrin=*/57u, 200u, false, 0xBB03ULL));

			WriteAllText(commPath, R"({"mode":"mirror","commandId":"cmd-midset","queue":[{"path":"midset_g1.sm4live","cut":false}]})");

			Smash4Spectate::SetLocalUnownedDlcStageMaskForTest(Smash4Online::kAllDlcStagesUnownedMask);
			Smash4Spectate::InitWithCommPathForTest(commPath);

			// G1 launches cleanly on Smashville (30) even though both fighters are DLC (Cloud 55 & Bayonetta 58)!
			bool req1 = false;
			Smash4Online::MatchSetup s1{};
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &req1, &s1));
			CHECK(req1);
			CHECK(s1.stageId == 30u);
			CHECK(s1.players[0].fighterId == 55u);
			CHECK(s1.players[1].fighterId == 58u);
			Smash4Spectate::OnMatchSimStarted();

			// Queue G2 (Dream Land 64, stage 48) and mark G1 cut -> drain G1 until advancing into G2.
			WriteAllText(commPath,
				R"({"mode":"mirror","commandId":"cmd-midset","queue":[{"path":"midset_g1.sm4live","cut":true},{"path":"midset_g2.sm4live","cut":false}]})");

			bool sawDlcStandby = false;
			bool unexpectedG2Launch = false;
			for (int i = 0; i < 260 && !sawDlcStandby; ++i)
			{
				bool req = false;
				Smash4Online::MatchSetup s{};
				CHECK(Smash4Spectate::PollOnceForTest(true, true, &req, &s));
				if (req)
					unexpectedG2Launch = true;
				if (Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kDlcStageStandby)
					sawDlcStandby = true;
			}
			CHECK(!unexpectedG2Launch);
			CHECK(sawDlcStandby);
			CHECK(Smash4Spectate::IsHostAudioMutedForTest());
			{
				const auto ov2 = Smash4Spectate::GetOverlaySnapshot();
				CHECK(ov2.dlcStageStandby);
				CHECK(ov2.dlcStandbyStageId == 48u);
				CHECK(ov2.gameNumber == 2u);
				CHECK(ov2.muteAudio);
				const auto pill2 = Smash4SpectateOverlay::BuildPillTextPlan(ov2);
				CHECK(pill2.showAmberDot);
				CHECK(pill2.badgeLabel == "DLC STAGE");
				const std::string standbyMsg = Smash4SpectateOverlay::BuildDlcStageStandbyText(ov2);
				CHECK(standbyMsg == "Game 2 is on a DLC stage - waiting for the next base-stage game (or close to return)");

				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "between");
			}

			// Now G3 arrives on Battlefield (1) -> advances out of standby and RESUMES AUTOMATICALLY!
			WriteAllText(commPath,
				R"({"mode":"mirror","commandId":"cmd-midset","queue":[{"path":"midset_g1.sm4live","cut":true},{"path":"midset_g2.sm4live","cut":true},{"path":"midset_g3.sm4live","cut":false}]})");
			bool req3 = false;
			Smash4Online::MatchSetup s3{};
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &req3, &s3));
			CHECK(req3);
			CHECK(s3.stageId == 1u);
			CHECK(s3.players[0].fighterId == 54u);
			CHECK(s3.players[1].fighterId == 57u);
			const auto ov3 = Smash4Spectate::GetOverlaySnapshot();
			CHECK(!ov3.dlcStageStandby);
			CHECK(ov3.gameNumber == 3u);

			// Verify set ending during DLC standby (no G3) transitions cleanly to kEnded!
			WriteAllText(commPath,
				R"({"mode":"mirror","commandId":"cmd-midset","streamOver":false,"queue":[{"path":"midset_g1.sm4live","cut":true},{"path":"midset_g2.sm4live","cut":false}]})");
			Smash4Spectate::Shutdown();
			Smash4Spectate::InitWithCommPathForTest(commPath);
			// Re-run quick G1 -> G2 standby -> streamOver=true check:
			WriteAllText(commPath, R"({"mode":"mirror","commandId":"cmd-midset-end","queue":[{"path":"midset_g1.sm4live","cut":false}]})");
			bool reqEnd1 = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqEnd1));
			CHECK(reqEnd1);
			WriteAllText(commPath,
				R"({"mode":"mirror","commandId":"cmd-midset-end","streamOver":true,"queue":[{"path":"midset_g1.sm4live","cut":true},{"path":"midset_g2.sm4live","cut":true}]})");
			bool sawEnded = false;
			for (int i = 0; i < 260 && !sawEnded; ++i)
			{
				bool req = false;
				CHECK(Smash4Spectate::PollOnceForTest(true, true, &req));
				CHECK(!req);
				if (Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded)
					sawEnded = true;
			}
			CHECK(sawEnded);

			Smash4Spectate::Shutdown();
		}

		Smash4Spectate::SetLocalUnownedDlcStageMaskForTest(std::nullopt);
		fs::remove_all(tmpDir, ec);
	}

	void TestBug413BehindLiveHysteresisAndGoLiveInteractivity()
	{
		std::cout << "[Test] Bug #413: Schmitt-trigger LIVE/GO LIVE hysteresis (zero chunk-sawtooth flash) & interactive GO LIVE\n";

		// 1. End-to-end chunk-burst sawtooth right around the 4.0s (240f) live-edge ceiling:
		//    Start with 270f (4.5s) buffered -> drain across 240f -> append 30f chunks every 30 frames
		//    so ahead oscillates repeatedly across 215f..280f (3.58s..4.67s).
		//    The top-right pill MUST stay strictly "LIVE" with ZERO flashes of "GO LIVE"!
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_bug413_hysteresis_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		const fs::path commPath = tmpDir / "comm.json";
		const fs::path g1Path = tmpDir / "game1.sm4live";
		{
			picojson::object root;
			root["mode"] = picojson::value("mirror");
			root["commandId"] = picojson::value("cmd-413-sawtooth");
			root["streamOver"] = picojson::value(false);
			root["closeOnEnd"] = picojson::value(false);
			picojson::array q;
			picojson::object q0;
			q0["path"] = picojson::value(g1Path.string());
			q0["cut"] = picojson::value(false);
			q.emplace_back(std::move(q0));
			root["queue"] = picojson::value(std::move(q));
			WriteAllText(commPath, picojson::value(root).serialize());
		}

		// Build a live uploader so we can append incremental 30-frame chunks realistically.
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

		const auto setup = MakeDoublesSetup(0x4130000000000001ULL, 1u);
		smash4_online::SpectateStreamHeader hdr{};
		hdr.match_id = 41301u;
		hdr.game_number = 1u;
		CHECK(smash4_online::encode_match_setup_packet(setup, hdr.match_setup_bytes));
		hdr.game_uid = smash4_online::compute_spectate_game_uid(41301u, 0x4130000000000001ULL, 1u, hdr.match_setup_bytes);
		hdr.meta_json = R"({"mode":"unranked"})";

		std::vector<uint8_t> staged;
		smash4_online::SpectateUploaderCallbacks cbs{};
		cbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& chunkBytes) {
			staged.insert(staged.end(), chunkBytes.begin(), chunkBytes.end());
			up.ack_bytes(chunkBytes.size());
			return true;
		};
		CHECK(up.start(cfg, hdr, std::move(cbs), 1000ull));

		int32_t nextFrame = 0;
		auto appendFrames = [&](int count, uint64_t tsUs) {
			std::array<wiiunet::smash4::Smash4Pad, 4> pads{};
			for (int i = 0; i < count; ++i)
			{
				const int32_t f = nextFrame++;
				CHECK(up.OnConfirmedReplayFrame(f, pads, 0ull, 0x2000u + static_cast<uint32_t>(f), true, 4u));
			}
			up.pump_once(tsUs);
			if (!staged.empty())
			{
				WriteAllBytes(g1Path, staged, /*append=*/true);
				staged.clear();
			}
		};

		// Seed 270 frames (4.5s) - slightly above the 4.0s live ceiling, below auto-catchup (6.0s).
		appendFrames(270, 5000000ull);

		Smash4Spectate::InitWithCommPathForTest(commPath);
		bool launched = false;
		CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
		CHECK(launched);
		Smash4Spectate::OnMatchSimStarted();

		uint32_t sawtoothFlashes = 0u;
		uint64_t ts = 6000000ull;
		for (int step = 0; step < 240; ++step)
		{
			if (step > 0 && (step % 30) == 0)
			{
				ts += 500000ull;
				appendFrames(30, ts);
			}
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			const auto ov = Smash4Spectate::GetOverlaySnapshot();
			const auto pill = Smash4SpectateOverlay::BuildPillTextPlan(ov);
			if (ov.phase != Smash4Spectate::UiPillPhase::kLive || pill.clickableGoLive)
				++sawtoothFlashes;
		}
		CHECK(sawtoothFlashes == 0u);

		// 2. When lag genuinely grows past enter threshold (>= 330f / 5.5s, e.g. on an ended game
		//    where auto-catchup does not engage), pill enters kBehindLive ("GO LIVE -Xs") cleanly ONCE,
		//    stays rock-solid without flickering back to LIVE across 30f drain, and clicking GO LIVE
		//    is guaranteed interactive (immediately activates catchingUp=true).
		{
			// Append 120 more frames + S4SE so buffered ahead jumps to ~360f (6.0s) on an ended game.
			appendFrames(120, ts + 500000ull);
			smash4_online::ReplayEndSummary es{};
			es.final_frame = static_cast<uint32_t>(nextFrame);
			es.end_flags = smash4_online::kReplayEndFlagCompleted;
			up.stop(&es, ts + 1000000ull);
			if (!staged.empty())
			{
				WriteAllBytes(g1Path, staged, /*append=*/true);
				staged.clear();
			}
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			const auto ovBehind = Smash4Spectate::GetOverlaySnapshot();
			CHECK(ovBehind.phase == Smash4Spectate::UiPillPhase::kBehindLive);
			CHECK(!ovBehind.catchingUp);
			const auto pillBehind = Smash4SpectateOverlay::BuildPillTextPlan(ovBehind);
			CHECK(pillBehind.clickableGoLive);
			CHECK(!pillBehind.showRedDot);
			CHECK(pillBehind.badgeLabel.find("GO LIVE -") == 0u);

			// Drain 40 frames (still > 240f exit threshold): MUST stay rock-solid kBehindLive (zero flicker).
			for (int i = 0; i < 40; ++i)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				const auto ovHold = Smash4Spectate::GetOverlaySnapshot();
				CHECK(ovHold.phase == Smash4Spectate::UiPillPhase::kBehindLive);
				CHECK(!ovHold.catchingUp);
			}

			// Clicking GO LIVE MUST always be interactive (immediately starts catch-up).
			Smash4Spectate::RequestCatchUpToLive();
			const auto ovClick = Smash4Spectate::GetOverlaySnapshot();
			CHECK(ovClick.catchingUp);
			CHECK(ovClick.phase == Smash4Spectate::UiPillPhase::kBehindLive);
			const auto pillClick = Smash4SpectateOverlay::BuildPillTextPlan(ovClick);
			CHECK(!pillClick.clickableGoLive);
			CHECK(pillClick.badgeLabel == "CATCHING UP");

			// Step down until within <= 180f cushion, then call CancelCatchUpAndWatchHere():
			// MUST immediately stay/settle kLive with ZERO 1-frame flash of dead GO LIVE!
			for (int i = 0; i < 200; ++i)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				const auto ovNow = Smash4Spectate::GetOverlaySnapshot();
				if (ovNow.liveEdgeFrame <= ovNow.currentFrame + smash4_online::kSpectateDefaultLiveBufferFrames)
					break;
			}
			Smash4Spectate::CancelCatchUpAndWatchHere();
			const auto ovAfterCancel = Smash4Spectate::GetOverlaySnapshot();
			CHECK(ovAfterCancel.phase == Smash4Spectate::UiPillPhase::kLive);
			CHECK(!ovAfterCancel.userDroppedCatchUp);
			CHECK(!Smash4SpectateOverlay::BuildPillTextPlan(ovAfterCancel).clickableGoLive);
		}

		// 3. Stable ImGui widget ID for GO LIVE across lag-second ticks (-6s -> -5s -> -4s)
		//    and strict mutual exclusivity across LIVE / BUFFERING / CATCHING UP / GO LIVE.
		{
			const std::string id6 = Smash4SpectateOverlay::FormatGoLiveButtonId("GO LIVE -6s");
			const std::string id5 = Smash4SpectateOverlay::FormatGoLiveButtonId("GO LIVE -5s");
			const std::string id4 = Smash4SpectateOverlay::FormatGoLiveButtonId("GO LIVE -4s");
			const auto sep6 = id6.find("###");
			const auto sep5 = id5.find("###");
			const auto sep4 = id4.find("###");
			CHECK(sep6 != std::string::npos && sep5 != std::string::npos && sep4 != std::string::npos);
			CHECK(id6.substr(sep6) == id5.substr(sep5));
			CHECK(id5.substr(sep5) == id4.substr(sep4));
			CHECK(id6.substr(0, sep6) == "GO LIVE -6s");

			const Smash4Spectate::UiPillPhase allPhases[] = {
				Smash4Spectate::UiPillPhase::kLive,
				Smash4Spectate::UiPillPhase::kBehindLive,
				Smash4Spectate::UiPillPhase::kBuffering,
				Smash4Spectate::UiPillPhase::kLoading,
				Smash4Spectate::UiPillPhase::kBetweenGames,
				Smash4Spectate::UiPillPhase::kEnded,
				Smash4Spectate::UiPillPhase::kError,
				Smash4Spectate::UiPillPhase::kDlcStageStandby,
			};
			for (const auto ph : allPhases)
			{
				for (const bool cu : { false, true })
				{
					Smash4Spectate::OverlaySnapshot snap{};
					snap.active = true;
					snap.phase = ph;
					snap.catchingUp = cu;
					snap.liveLagSeconds = 5.2f;
					const auto plan = Smash4SpectateOverlay::BuildPillTextPlan(snap);
					// Red dot (LIVE), amber dot (BUFFERING/DLC), and clickable GO LIVE MUST be mutually exclusive.
					const int exclusiveModes =
						(plan.showRedDot ? 1 : 0) +
						(plan.showAmberDot ? 1 : 0) +
						(plan.clickableGoLive ? 1 : 0);
					CHECK(exclusiveModes <= 1);
					if (plan.clickableGoLive)
					{
						CHECK(ph == Smash4Spectate::UiPillPhase::kBehindLive);
						CHECK(!cu);
					}
				}
			}
		}

		Smash4Spectate::Shutdown();
		fs::remove_all(tmpDir, ec);
	}

	void TestBug416SaveReplaysOffPreservesLiveSpectateAndWritesZeroFiles()
	{
		std::cout << "  [Case] Bug #416: Save Replays OFF writes zero .sm4rep files, honors launcher Settings fallback, and preserves Live Spectate...\n";
		const fs::path tmpRoot = fs::temp_directory_path() / "cemu_bug416_save_replays_off_test";
		std::error_code ec;
		fs::remove_all(tmpRoot, ec);
		const fs::path onlineDir = tmpRoot / "online";
		const fs::path customReplayDir = tmpRoot / "user_replays";
		fs::create_directories(onlineDir, ec);
		fs::create_directories(customReplayDir, ec);
		WriteAllText(onlineDir / "user.json",
			R"({"uid":"uid-bug416","displayName":"Bug416Player","connectCode":"B416#1","playKey":"pk-bug416"})");

		auto countSm4RepFiles = [](const fs::path& root) -> size_t {
			size_t n = 0u;
			std::error_code walkEc;
			if (!fs::exists(root, walkEc))
				return 0u;
			for (const auto& entry : fs::recursive_directory_iterator(root, walkEc))
			{
				if (entry.is_regular_file(walkEc) && entry.path().extension() == ".sm4rep")
					++n;
			}
			return n;
		};

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(onlineDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:18080");
		ForGloryOnline::CoreBackend::SetReplayDirOverride({});

		auto decodeBase64Local = [](const std::string& b64) -> std::vector<uint8_t> {
			static const std::string kChars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
			std::vector<uint8_t> out;
			int val = 0, valb = -8;
			for (unsigned char c : b64)
			{
				if (c == '=')
					break;
				const auto pos = kChars.find(static_cast<char>(c));
				if (pos == std::string::npos)
					continue;
				val = (val << 6) + static_cast<int>(pos);
				valb += 6;
				if (valb >= 0)
				{
					out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
					valb -= 8;
				}
			}
			return out;
		};

		std::mutex capMtx;
		struct CapturedEndChunk
		{
			uint32_t finalFrame = 0u;
			uint8_t endFlags = 0u;
		};
		std::vector<CapturedEndChunk> endChunks;
		int frameChunksSeen = 0;

		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
			[&](const std::string&,
			    const std::string& url,
			    const std::string& body,
			    const std::vector<std::pair<std::string, std::string>>&,
			    std::function<void(smash4_online::HttpPostResponse)> cb) {
				if (url.find("/v1/live/offer") != std::string::npos)
				{
					cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
					return;
				}
				if (url.find("/chunk") != std::string::npos)
				{
					picojson::value cv;
					if (picojson::parse(cv, body).empty() && cv.is<picojson::object>())
					{
						const auto& co = cv.get<picojson::object>();
						if (auto it = co.find("dataB64"); it != co.end() && it->second.is<std::string>())
						{
							const auto raw = decodeBase64Local(it->second.get<std::string>());
							smash4_online::SpectateChunk chunk{};
							if (smash4_online::decode_spectate_chunk(raw.data(), raw.size(), chunk) ==
							    smash4_online::SpectateDecodeStatus::kOk)
							{
								std::lock_guard lk(capMtx);
								if (chunk.header.kind == smash4_online::SpectateChunkKind::kFrames)
									++frameChunksSeen;
								else if (chunk.header.kind == smash4_online::SpectateChunkKind::kEnd)
									endChunks.push_back({ chunk.end_summary.final_frame, chunk.end_summary.end_flags });
							}
						}
					}
					cb({ true, 200, R"({"accepted":true})", {} });
					return;
				}
				cb({ true, 200, R"({"ok":true})", {} });
			});

		const auto steadyNowUs = []() -> uint64_t {
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		};

		// 1. Explicit Save Replays OFF + Live Spectate ON: zero .sm4rep files on disk,
		//    Live Spectate STILL streams S4SF + S4SE with accurate non-zero finalFrame!
		{
			ForGloryOnline::CoreBackend::SetReplayDirOverride(customReplayDir);
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(false);
			const auto setup = MakeDoublesSetup(0x4160000011112222ULL, 1u);

			BrawlOnlineCore::ReplaySessionMeta rm{};
			rm.matchId = "bug416-off-spectate-on";
			rm.gameNumber = 1u;
			rm.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm));

			ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
			sm.matchId = rm.matchId;
			sm.gameNumber = 1u;
			sm.listed = true;
			sm.mode = "unranked";
			sm.setupOpt = &setup;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);
			CHECK(ForGloryOnline::CoreBackend::GetSpectateUploaderStats().role == smash4_online::SpectateRole::kPrimary);

			for (uint32_t f = 0u; f < 45u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x0Fu;
				fr.checksum = 0x41600000u + f;
				for (int s = 0; s < 4; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u;
					fr.padSlots[s][4] = 128u;
					fr.padSlots[s][5] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 2'000'000ull);

			bool recActive = true;
			std::string lastPath;
			uint32_t framesRec = 99u;
			uint32_t specChunks = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(recActive, lastPath, framesRec, specChunks);
			CHECK(!recActive);
			CHECK(framesRec == 0u);
			CHECK(specChunks >= 1u);

			// Call SpectateEndGame() directly (which passes g_replayFramesRecorded == 0 when Save Replays is OFF)
			// to verify S4SE end chunk still carries accurate non-zero final_frame from SpectateUploader!
			ForGloryOnline::CoreBackend::SpectateEndGame();
			for (int p = 0; p < 16; ++p)
				ForGloryOnline::CoreBackend::SpectatePumpOnce(steadyNowUs() + 3'000'000ull + static_cast<uint64_t>(p) * 100'000ull);
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 45u);
			CHECK(countSm4RepFiles(customReplayDir) == 0u);
			CHECK(countSm4RepFiles(onlineDir / "replays") == 0u);
			{
				std::lock_guard lk(capMtx);
				CHECK(frameChunksSeen >= 1);
				CHECK(!endChunks.empty());
				if (!endChunks.empty())
					CHECK(endChunks.back().finalFrame >= 45u);
			}
		}

		// 2. Launcher Settings fallback: when FORGLORY_ENABLE_REPLAYS is unset and override is nullopt,
		//    `<onlineDir>/../Settings` with `settings.enableNetplayReplays = false` suppresses all .sm4rep writes!
		{
			WriteAllText(tmpRoot / "Settings", R"({"settings":{"enableNetplayReplays":false}})");
			ForGloryOnline::CoreBackend::SetReplayDirOverride({});
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(std::nullopt);

			BrawlOnlineCore::ReplaySessionMeta rm{};
			rm.matchId = "bug416-settings-fallback-off";
			rm.gameNumber = 1u;
			rm.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm));
			for (uint32_t f = 0u; f < 10u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x03u;
				fr.checksum = 0x41610000u + f;
				for (int s = 0; s < 2; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u;
					fr.padSlots[s][4] = 128u;
					fr.padSlots[s][5] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 10u);
			CHECK(countSm4RepFiles(onlineDir / "replays") == 0u);
			CHECK(countSm4RepFiles(customReplayDir) == 0u);
		}

		// 3. Explicit override=false beats Settings file having enableNetplayReplays=true (isolated playback safety).
		{
			WriteAllText(tmpRoot / "Settings", R"({"settings":{"enableNetplayReplays":true}})");
			ForGloryOnline::CoreBackend::SetReplayDirOverride(customReplayDir);
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(false);

			BrawlOnlineCore::ReplaySessionMeta rm{};
			rm.matchId = "bug416-override-beats-settings";
			rm.gameNumber = 1u;
			rm.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm));
			for (uint32_t f = 0u; f < 5u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x03u;
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 5u);
			CHECK(countSm4RepFiles(customReplayDir) == 0u);
			CHECK(countSm4RepFiles(onlineDir / "replays") == 0u);
		}

		// 4. Save Replays ON (enabled) writes a valid .sm4rep file normally.
		{
			ForGloryOnline::CoreBackend::SetReplayDirOverride(customReplayDir);
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(true);

			BrawlOnlineCore::ReplaySessionMeta rm{};
			rm.matchId = "bug416-enabled-writes-file";
			rm.gameNumber = 1u;
			rm.listed = false;
			CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rm));
			for (uint32_t f = 0u; f < 8u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x03u;
				for (int s = 0; s < 2; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u;
					fr.padSlots[s][4] = 128u;
					fr.padSlots[s][5] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 8u);
			CHECK(countSm4RepFiles(customReplayDir) == 1u);
		}

		ForGloryOnline::CoreBackend::SetReplayDirOverride({});
		ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(std::nullopt);
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest({});
		ForGloryOnline::CoreBackend::Shutdown();
		fs::remove_all(tmpRoot, ec);
	}

	void TestSpectate4xMHandicapRulesMetaAndCrcParity()
	{
		std::cout << "[Test] 0.3.33 Spectate 4xM handicap/rules/Mii S4SH parity & live gameplay_crc32 verification\n";

		// 1. Producer -> S4SH wire encode/decode -> Consumer round-trip for 4xM Direct/Room
		//    (Handicap Mode 2: 3f buffer idx=1, Auto L-Cancel idx=3, Turbo idx=7, non-Mii customs,
		//    Mii Fighter record, portColor, substageVariant, pauseEnabled, damageRatio, items+mask).
		{
			Smash4Online::MatchSetup src{};
			src.stageId = 19u; // Orbital Gate Assault
			src.stageForm = 0u;
			src.substageVariant = 2;
			src.stockCount = 4u;
			src.timeMinutes = 8u;
			src.teamBattle = false;
			src.teamAttack = true;
			src.pauseEnabled = true;
			src.allowCustomMiiSize = false;
			src.customSpecialsEnabled = true;
			src.competitiveTimeoutTiebreak = true;
			src.matchSeed = 0x1122334455667788ULL;

			src.players[0].active = true;
			src.players[0].fighterId = 12u;
			src.players[0].costumeId = 2u;
			src.players[0].handicapIdx = 1u; // 10% = 3f buffer
			src.players[0].portColor = 7u;
			src.players[0].displayName = "Alpha";
			src.players[0].connectCode = "ALPH#101";
			src.players[0].nametag = "ALPHA";
			src.players[0].customSpecials = { 1u, 2u, 0u, 2u };

			src.players[1].active = true;
			src.players[1].fighterId = 1u; // Mii Brawler
			src.players[1].costumeId = 0u;
			src.players[1].handicapIdx = 7u; // 80% = Turbo
			src.players[1].portColor = 12u;
			src.players[1].displayName = "BetaMii";
			src.players[1].connectCode = "BETA#202";
			src.players[1].nametag = "MII";
			src.players[1].customSpecials = { 2u, 1u, 2u, 0u };
			smash4_online::CustomMiiSyncRecord miiRec{};
			CHECK(smash4_online::build_default_custom_mii_sync_record(0u, miiRec));
			src.players[1].hasMii = true;
			src.players[1].miiClass = miiRec.mii_class;
			src.players[1].miiVoice = miiRec.voice;
			src.players[1].miiHatId = miiRec.hat_id;
			src.players[1].miiOutfitId = miiRec.outfit_id;
			src.players[1].miiFavColor = miiRec.fav_color;
			src.players[1].miiCustomSize = false;
			src.players[1].miiStoreData = miiRec.ffl_store_data;

			smash4_online::MatchSetupPacket s4ms{};
			s4ms.mode = smash4_online::kMatchModeDirect;
			s4ms.stage_id = src.stageId;
			s4ms.stage_form = src.stageForm;
			s4ms.stock_count = src.stockCount;
			s4ms.time_seconds = static_cast<uint16_t>(src.timeMinutes) * 60u;
			s4ms.ruleset_bits = smash4_online::kRuleSkipResults | smash4_online::kRuleCustomsOn;
			s4ms.match_index = 1u;
			s4ms.set_game_number = 1u;
			s4ms.session_seed = 0x1020304050607080ULL;
			s4ms.match_seed = smash4_online::derive_match_seed_v1(s4ms.session_seed, 1u);
			s4ms.active_player_mask = 0x03u;
			for (uint8_t s = 0u; s < 2u; ++s)
			{
				smash4_online::MatchPlayerSetup mp{};
				mp.slot = s;
				mp.pad_type = smash4_online::PadType::kGcc;
				mp.fighter_id = src.players[s].fighterId;
				mp.costume_id = src.players[s].costumeId;
				mp.team_id = 0xFFu;
				s4ms.players.push_back(mp);
			}

			Smash4Spectate::SpectateHeaderRuleInputs rIn{};
			rIn.matchId = "m-4333-4xm";
			rIn.gameNumber = 1u;
			rIn.modKey = "4xm";
			rIn.modLabel = "4xM 1.8.2";
			rIn.style = 1u;
			rIn.damageRatio = 15u;
			rIn.itemFrequency = 2u;
			rIn.itemSwitchMask = { 0x11111111u, 0x22222222u, 0x33333333u };
			rIn.scoreDisplay = true;
			rIn.damageGauge = false;
			rIn.pauseEnabled = true;
			rIn.handicapMode = 2u;
			rIn.maxHandicapPct = 300u;

			std::string metaJson;
			Smash4Spectate::PopulateSpectateHeaderMetaAndS4msRules(src, rIn, s4ms, metaJson);
			CHECK(!metaJson.empty() && metaJson.size() < 16384u);
			CHECK(s4ms.launch_rate_x10 == 15u);
			CHECK((s4ms.ruleset_bits & smash4_online::kRuleItemsOn) != 0u);
			CHECK(s4ms.stock_count == 4u);

			// Must pass strict S4SH wire encoder + decoder (including extract_miis_from_meta_json!).
			std::vector<uint8_t> s4msBytes;
			CHECK(smash4_online::encode_match_setup_packet(s4ms, s4msBytes));
			smash4_online::SpectateStreamHeader hdr{};
			hdr.match_id = 4333u;
			hdr.game_number = 1u;
			hdr.game_uid = smash4_online::compute_spectate_game_uid(4333u, s4ms.session_seed, 1u, s4msBytes);
			hdr.match_setup_bytes = s4msBytes;
			hdr.meta_json = metaJson;
			std::vector<uint8_t> s4shWire;
			CHECK(smash4_online::encode_spectate_header_chunk(hdr, 0u, s4shWire));
			smash4_online::SpectateChunk decodedChunk{};
			CHECK(smash4_online::decode_spectate_chunk(s4shWire.data(), s4shWire.size(), decodedChunk) ==
			      smash4_online::SpectateDecodeStatus::kOk);

			Smash4Online::MatchSetup dst{};
			Smash4Online::ReplayRuleOverrides dstRules{};
			uint8_t gcMask = 0u;
			CHECK(Smash4Spectate::BuildMatchSetupFromSpectateHeader(
				decodedChunk.stream_header, decodedChunk.decoded_match_setup, dst, gcMask, &dstRules));
			CHECK(gcMask == 0x03u);
			CHECK(dst.substageVariant == 2);
			CHECK(dst.pauseEnabled == true);
			CHECK(dst.players[0].handicapIdx == 1u);
			CHECK(dst.players[1].handicapIdx == 7u);
			CHECK(dst.players[0].portColor == 7u);
			CHECK(dst.players[1].portColor == 12u);
			CHECK(dst.players[0].customSpecials == (std::array<uint8_t, 4>{ 1u, 2u, 0u, 2u }));
			CHECK(dst.players[1].customSpecials == (std::array<uint8_t, 4>{ 2u, 1u, 2u, 0u }));
			CHECK(dst.players[1].hasMii);
			CHECK(dst.players[1].miiStoreData == miiRec.ffl_store_data);
			CHECK(dstRules.active);
			CHECK(dstRules.style == 1u);
			CHECK(dstRules.damageRatio == 15u);
			CHECK(dstRules.itemFrequency == 2u);
			CHECK(dstRules.itemSwitchMask == (std::array<uint32_t, 3>{ 0x11111111u, 0x22222222u, 0x33333333u }));
			CHECK(dstRules.scoreDisplay == true);
			CHECK(dstRules.damageGauge == false);
			CHECK(dstRules.handicapPct == 80u);
			const auto hcPol = Smash4Online::ResolveReplayHandicapPolicy(dstRules);
			CHECK(hcPol.handicapMode == 2u);
			CHECK(hcPol.maxHandicapPct == 80u);
		}

		// 2. Time mode (style=0 -> s4ms.stock_count=0), Handicap Off (mode=0 -> clamps handicapIdx=0),
		//    and 8-Player Smash with 8 custom Miis stays compact < 16 KiB!
		{
			Smash4Online::MatchSetup src8{};
			src8.stageId = 1u;
			src8.stockCount = 2u;
			src8.timeMinutes = 5u;
			src8.matchSeed = 0x5566778899AABBCCULL;
			smash4_online::MatchSetupPacket s4ms8{};
			s4ms8.mode = smash4_online::kMatchModeRoom;
			s4ms8.stage_id = 1u;
			s4ms8.time_seconds = 300u;
			s4ms8.ruleset_bits = smash4_online::kRuleSkipResults;
			s4ms8.match_index = 2u;
			s4ms8.set_game_number = 2u;
			s4ms8.session_seed = 0x2233445566778899ULL;
			s4ms8.match_seed = smash4_online::derive_match_seed_v1(s4ms8.session_seed, 2u);
			s4ms8.active_player_mask = 0xFFu;
			for (uint8_t s = 0u; s < 8u; ++s)
			{
				src8.players[s].active = true;
				src8.players[s].fighterId = static_cast<uint8_t>(1u + (s % 3u));
				src8.players[s].handicapIdx = 3u; // Must clamp to 0 when handicapMode=0
				src8.players[s].displayName = "Player" + std::to_string(s + 1);
				src8.players[s].connectCode = "PLYR#00" + std::to_string(s + 1);
				src8.players[s].customSpecials = { 1u, 1u, 2u, 0u };
				smash4_online::MatchPlayerSetup mp{};
				mp.slot = s;
				mp.pad_type = smash4_online::PadType::kGcc;
				mp.fighter_id = src8.players[s].fighterId;
				mp.team_id = 0xFFu;
				s4ms8.players.push_back(mp);
			}
			Smash4Spectate::SpectateHeaderRuleInputs rTime{};
			rTime.matchId = "m-8p-time";
			rTime.gameNumber = 2u;
			rTime.modKey = "vanilla";
			rTime.style = 0u; // Time mode
			rTime.damageRatio = 10u;
			rTime.itemFrequency = 0u;
			rTime.scoreDisplay = true;
			rTime.damageGauge = true;
			rTime.handicapMode = 0u;
			rTime.maxHandicapPct = 0u;

			std::string meta8;
			Smash4Spectate::PopulateSpectateHeaderMetaAndS4msRules(src8, rTime, s4ms8, meta8);
			CHECK(s4ms8.stock_count == 0u);
			CHECK((s4ms8.ruleset_bits & smash4_online::kRuleItemsOn) == 0u);
			CHECK(meta8.size() < 16384u);

			std::vector<uint8_t> s4ms8Bytes;
			CHECK(smash4_online::encode_match_setup_packet(s4ms8, s4ms8Bytes));
			smash4_online::SpectateStreamHeader hdr8{};
			hdr8.match_id = 4334u;
			hdr8.game_number = 2u;
			hdr8.game_uid = smash4_online::compute_spectate_game_uid(4334u, s4ms8.session_seed, 2u, s4ms8Bytes);
			hdr8.match_setup_bytes = s4ms8Bytes;
			hdr8.meta_json = meta8;
			std::vector<uint8_t> s4sh8Wire;
			CHECK(smash4_online::encode_spectate_header_chunk(hdr8, 0u, s4sh8Wire));
			smash4_online::SpectateChunk dec8{};
			CHECK(smash4_online::decode_spectate_chunk(s4sh8Wire.data(), s4sh8Wire.size(), dec8) ==
			      smash4_online::SpectateDecodeStatus::kOk);

			Smash4Online::MatchSetup dst8{};
			Smash4Online::ReplayRuleOverrides dstRules8{};
			uint8_t gcMask8 = 0u;
			CHECK(Smash4Spectate::BuildMatchSetupFromSpectateHeader(
				dec8.stream_header, dec8.decoded_match_setup, dst8, gcMask8, &dstRules8));
			CHECK(dstRules8.style == 0u);
			CHECK(dstRules8.handicapPct == 0u);
			CHECK(Smash4Online::ResolveReplayHandicapPolicy(dstRules8).handicapMode == 0u);
			for (uint8_t s = 0u; s < 8u; ++s)
			{
				CHECK(dst8.players[s].active);
				CHECK(dst8.players[s].handicapIdx == 0u);
				CHECK(dst8.players[s].hasMii);
			}
		}

		// 3. Live spectate gameplay_crc32 verification: pass increments crc_checks_passed,
		//    duplicate check on same frame is ignored, mismatch increments crc_checks_failed
		//    and logs DESYNC strictly ONCE per game.
		{
			const fs::path tmpRoot = fs::temp_directory_path() / "cemu_spectate_crc_verify_test";
			std::error_code ec;
			fs::remove_all(tmpRoot, ec);
			fs::create_directories(tmpRoot, ec);
			const fs::path liveFile = tmpRoot / "1.sm4live";
			const fs::path commFile = tmpRoot / "comm.json";

			smash4_online::MatchSetupPacket s4ms{};
			s4ms.mode = smash4_online::kMatchModeDirect;
			s4ms.stage_id = 1u;
			s4ms.stock_count = 4u;
			s4ms.time_seconds = 480u;
			s4ms.ruleset_bits = smash4_online::kRuleSkipResults;
			s4ms.match_index = 1u;
			s4ms.set_game_number = 1u;
			s4ms.session_seed = 0xCAFE0001ULL;
			s4ms.match_seed = smash4_online::derive_match_seed_v1(s4ms.session_seed, 1u);
			s4ms.active_player_mask = 0x03u;
			for (uint8_t s = 0u; s < 2u; ++s)
			{
				smash4_online::MatchPlayerSetup mp{};
				mp.slot = s;
				mp.pad_type = smash4_online::PadType::kGcc;
				mp.fighter_id = 4u;
				mp.team_id = 0xFFu;
				s4ms.players.push_back(mp);
			}
			std::vector<uint8_t> s4msBytes;
			CHECK(smash4_online::encode_match_setup_packet(s4ms, s4msBytes));
			smash4_online::SpectateStreamHeader hdr{};
			hdr.match_id = 4335u;
			hdr.game_number = 1u;
			hdr.game_uid = smash4_online::compute_spectate_game_uid(4335u, s4ms.session_seed, 1u, s4msBytes);
			hdr.match_setup_bytes = s4msBytes;
			hdr.meta_json = R"({"modKey":"4xm","handicapMode":2,"maxHandicapPct":300,"handicapPct":10,"players":[{"slot":0,"handicapIdx":1},{"slot":1,"handicapIdx":0}]})";

			std::vector<uint8_t> streamWire;
			std::vector<uint8_t> chunkWire;
			CHECK(smash4_online::encode_spectate_header_chunk(hdr, 0u, chunkWire));
			streamWire.insert(streamWire.end(), chunkWire.begin(), chunkWire.end());

			// 7 chunks (210 frames > 180f initial buffer), with known tail CRCs at frames 29, 59, 89...
			const uint32_t kCrc29 = 0x11112222u;
			const uint32_t kCrc59 = 0x33334444u;
			const uint32_t kCrc89 = 0x55556666u;
			for (int c = 0; c < 7; ++c)
			{
				smash4_online::SpectateFrameChunk fc{};
				fc.first_frame = c * 30;
				fc.frame_count = 30u;
				fc.num_players = 2u;
				fc.has_gameplay_crc = true;
				fc.tail_gameplay_crc32 = (c == 0) ? kCrc29 : (c == 1) ? kCrc59 : (c == 2) ? kCrc89 : (0xAAA00000u + static_cast<uint32_t>(c));
				fc.frames.resize(30u);
				CHECK(smash4_online::encode_spectate_frames_chunk(fc, static_cast<uint32_t>(c + 1), true, chunkWire));
				streamWire.insert(streamWire.end(), chunkWire.begin(), chunkWire.end());
			}
			{
				std::ofstream ofs(liveFile, std::ios::binary | std::ios::trunc);
				ofs.write(reinterpret_cast<const char*>(streamWire.data()), static_cast<std::streamsize>(streamWire.size()));
			}
			WriteAllText(commFile, R"({"mode":"mirror","queue":["1.sm4live"]})");

			Smash4Spectate::InitWithCommPathForTest(commFile);
			bool launched = false;
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false, &launched));
			CHECK(launched);

			// Advance to frame 29 (tail of chunk 0), verify matching CRC.
			for (int step = 0; step < 30; ++step)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 29);
			bool matched = false;
			bool logged = false;
			CHECK(Smash4Spectate::VerifyCompletedFrameCrcForTest(kCrc29, &matched, &logged));
			CHECK(matched);
			CHECK(!logged);
			CHECK(Smash4Spectate::GetClientStatusForTest().crc_checks_passed == 1u);
			CHECK(Smash4Spectate::GetClientStatusForTest().crc_checks_failed == 0u);
			// Re-verifying same frame 29 MUST be a no-op!
			CHECK(!Smash4Spectate::VerifyCompletedFrameCrcForTest(0xDEADBEEFu, &matched, &logged));

			// Advance to frame 59 (tail of chunk 1), inject MISMATCH -> logs DESYNC once!
			for (int step = 0; step < 30; ++step)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 59);
			CHECK(Smash4Spectate::VerifyCompletedFrameCrcForTest(kCrc59 ^ 0x1u, &matched, &logged));
			CHECK(!matched);
			CHECK(logged);
			CHECK(Smash4Spectate::GetClientStatusForTest().crc_checks_failed == 1u);

			// Advance to frame 89 (tail of chunk 2), inject 2nd MISMATCH -> increments fail count, does NOT re-log!
			for (int step = 0; step < 30; ++step)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 89);
			CHECK(Smash4Spectate::VerifyCompletedFrameCrcForTest(kCrc89 ^ 0x2u, &matched, &logged));
			CHECK(!matched);
			CHECK(!logged);
			CHECK(Smash4Spectate::GetClientStatusForTest().crc_checks_failed == 2u);

			Smash4Spectate::Shutdown();
			fs::remove_all(tmpRoot, ec);
		}
	}

	void TestPhaseA2InProcessRoomWatchEndToEnd()
	{
		std::cout << "[Test] Phase A2 In-Process RoomWatch (SSE/reconnect, zero chat bleed, DLC standby, Bo3 & CSS re-sync)...\n";

		// 1. Unified MatchLifecyclePhase::RoomWatching predicates (fail-closed against CSS/MM/IPC).
		CHECK(Smash4Online::MatchLifecyclePhaseToState(Smash4Online::MatchLifecyclePhase::RoomWatching) ==
		      Smash4Online::State::RoomWatching);
		CHECK(std::string_view(Smash4Online::MatchLifecyclePhaseToString(
		          Smash4Online::MatchLifecyclePhase::RoomWatching)) == "room_watching");
		CHECK(!Smash4Online::IsOnCssInteractive(Smash4Online::MatchLifecyclePhase::RoomWatching, true, false));
		CHECK(!Smash4Online::CanRouteOnlineCssInput(Smash4Online::MatchLifecyclePhase::RoomWatching, true, true, false));
		CHECK(!Smash4Online::CanStartMatchmaking(Smash4Online::MatchLifecyclePhase::RoomWatching, false));
		CHECK(!Smash4Online::CanTriggerOnlineCssStart(Smash4Online::MatchLifecyclePhase::RoomWatching, false));
		CHECK(!Smash4Online::CanAcceptLauncherIpc(Smash4Online::MatchLifecyclePhase::RoomWatching, false));
		CHECK(!Smash4Online::CanSyncGuestRulesFromRoomSnapshot(
		          Smash4Online::MatchLifecyclePhase::RoomWatching, false, false, false));

		// 2. CoreBackendRoomWatch URL builder & error mapper.
		const std::string rwUrl = ForGloryOnline::CoreBackend::BuildRoomWatchStreamUrl(
			"https://4glory.gg/", "s4_777_abc", "RW42AB", 2u, 15u);
		CHECK(rwUrl == "https://4glory.gg/v1/live/s4_777_abc/watch?game=2&chunk=15&code=RW42AB&room_watch=1");
		CHECK(ForGloryOnline::CoreBackend::BuildRoomWatchStreamUrl(
			"https://4glory.gg", "../evil", "RW42AB", 0u, 0u).empty());
		CHECK(ForGloryOnline::CoreBackend::MapRoomWatchHttpErrorToUserMessage(403u, R"({"error":"playing"})") ==
		      "You are currently playing in this match.");
		CHECK(ForGloryOnline::CoreBackend::MapRoomWatchHttpErrorToUserMessage(403u, R"({"error":"stream_forbidden"})") ==
		      "Spectating is disabled for this match.");
		CHECK(ForGloryOnline::CoreBackend::MapRoomWatchHttpErrorToUserMessage(404u, "") ==
		      "The room match already ended.");

		// 3. CoreBackendRoomWatch availability poller (camelCase wire JSON + opted-out fail-closed).
		{
			int getCalls = 0;
			std::string lastGetUrl;
			ForGloryOnline::CoreBackend::SetRoomWatchHttpGetSinkForTest(
				[&](const std::string& url,
				    const std::vector<std::pair<std::string, std::string>>&,
				    std::function<void(smash4_online::HttpPostResponse)> cb) {
					++getCalls;
					lastGetUrl = url;
					smash4_online::HttpPostResponse resp{};
					resp.transport_ok = true;
					resp.http_status = 200;
					resp.body = (getCalls == 1)
						? R"({"code":"RW42AB","isPrivate":true,"inGame":true,"joinable":false,"players":3,"maxPlayers":8,"manifestSha256":"00","streamId":"s4_rw_42","roomWatchEnabled":true})"
						: R"({"code":"RW42AB","isPrivate":true,"inGame":true,"joinable":false,"players":3,"maxPlayers":8,"manifestSha256":"00","streamId":"s4_rw_42","roomWatchEnabled":false})";
					cb(std::move(resp));
				});
			ForGloryOnline::CoreBackend::PollRoomWatchAvailability("RW42AB", true, true);
			auto av1 = ForGloryOnline::CoreBackend::GetRoomWatchAvailability();
			CHECK(getCalls == 1);
			CHECK(lastGetUrl.find("/v1/rooms/RW42AB") != std::string::npos);
			CHECK(av1.checked && av1.inGame && av1.roomWatchEnabled && av1.streamId == "s4_rw_42");

			// Opted-out clears streamId fail-closed!
			ForGloryOnline::CoreBackend::PollRoomWatchAvailability("RW42AB", true, true);
			auto av2 = ForGloryOnline::CoreBackend::GetRoomWatchAvailability();
			CHECK(getCalls == 2);
			CHECK(av2.checked && av2.inGame && !av2.roomWatchEnabled && av2.streamId.empty());

			// Ineligible clears cached state immediately.
			ForGloryOnline::CoreBackend::PollRoomWatchAvailability("RW42AB", false, true);
			auto av3 = ForGloryOnline::CoreBackend::GetRoomWatchAvailability();
			CHECK(!av3.checked && av3.streamId.empty());
			ForGloryOnline::CoreBackend::SetRoomWatchHttpGetSinkForTest(nullptr);
		}

		// 4. CoreBackendRoomWatch SSE transport: fragmented stream + zero spectator chat bleed + reconnect resume!
		{
			std::vector<std::string> seenUrls;
			std::mutex evMtx;
			std::vector<smash4_online::SpectateSseEvent> gotEvents;
			std::atomic<bool> closed{ false };

			ForGloryOnline::CoreBackend::SetRoomWatchSseSinkForTest(
				[&](const std::string& url,
				    const std::vector<std::pair<std::string, std::string>>& hdrs,
				    std::function<bool(std::string_view)> onBytes,
				    std::function<void(uint32_t, const std::string&)> onStatus,
				    const std::atomic<bool>&) {
					seenUrls.push_back(url);
					bool hasSseAccept = false;
					for (const auto& kv : hdrs)
					{
						if (kv.first == "Accept" && kv.second == "text/event-stream")
							hasSseAccept = true;
					}
					CHECK(hasSseAccept);
					onStatus(200u, {});
					if (seenUrls.size() == 1u)
					{
						// Pass 1: fragmented welcome + spectator chat (MUST BE DROPPED!) + game 1 + chunk 0 -> drop connection
						const std::string pass1 =
							"event: welcome\ndata: {\"type\":\"welcome\",\"roomWatch\":true}\n\n"
							"event: chat\ndata: {\"type\":\"chat\",\"text\":\"PUBLIC SPECTATOR BLEED\"}\n\n"
							"event: game\ndata: {\"type\":\"game\",\"game\":1,\"data\":\"AQID\"}\n\n"
							"event: chunk\ndata: {\"type\":\"chunk\",\"game\":1,\"chunk\":0,\"data\":\"BAUG\"}\n\n";
						for (size_t i = 0u; i < pass1.size(); i += 11u)
							(void)onBytes(std::string_view(pass1.data() + i, std::min<size_t>(11u, pass1.size() - i)));
					}
					else
					{
						// Pass 2: resumed at game=1&chunk=1 -> delivers chunk 1 + over!
						const std::string pass2 =
							"event: chunk\ndata: {\"type\":\"chunk\",\"game\":1,\"chunk\":1,\"data\":\"BwgJ\"}\n\n"
							"event: over\ndata: {\"type\":\"over\",\"reason\":\"done\"}\n\n";
						(void)onBytes(pass2);
					}
				});

			ForGloryOnline::CoreBackend::RoomWatchStreamCallbacks cbs{};
			cbs.onEvent = [&](const smash4_online::SpectateSseEvent& ev) {
				std::lock_guard lk(evMtx);
				gotEvents.push_back(ev);
			};
			cbs.onClosed = [&]() { closed.store(true, std::memory_order_release); };

			CHECK(ForGloryOnline::CoreBackend::StartRoomWatchStream("RW42AB", "s4_rw_sse", std::move(cbs)));
			for (int i = 0; i < 400 && !closed.load(std::memory_order_acquire); ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			ForGloryOnline::CoreBackend::StopRoomWatchStream();
			ForGloryOnline::CoreBackend::SetRoomWatchSseSinkForTest(nullptr);

			CHECK(closed.load(std::memory_order_acquire));
			CHECK(seenUrls.size() == 2u);
			CHECK(seenUrls[0].find("game=0&chunk=0&code=RW42AB&room_watch=1") != std::string::npos);
			CHECK(seenUrls[1].find("game=1&chunk=1&code=RW42AB&room_watch=1") != std::string::npos);
			CHECK(gotEvents.size() == 5u);
			CHECK(gotEvents[0].kind == smash4_online::SpectateSseEventKind::kWelcome && gotEvents[0].room_watch);
			CHECK(gotEvents[1].kind == smash4_online::SpectateSseEventKind::kGame && gotEvents[1].game_number == 1u);
			CHECK(gotEvents[2].kind == smash4_online::SpectateSseEventKind::kChunk && gotEvents[2].chunk_seq == 0u);
			CHECK(gotEvents[3].kind == smash4_online::SpectateSseEventKind::kChunk && gotEvents[3].chunk_seq == 1u);
			CHECK(gotEvents[4].kind == smash4_online::SpectateSseEventKind::kOver);
		}

		// 5. Smash4Spectate in-process RoomWatch: zero chat bleed, Bo3 base -> DLC standby -> base resume,
		//    zero close-Cemu on exit/DLC, host audio unmuted before launch & after exit!
		{
			std::atomic<int> cleanCloseCalls{ 0 };
			ForGloryOnline::CoreBackend::RegisterCleanCloseCallback([&]() {
				cleanCloseCalls.fetch_add(1, std::memory_order_relaxed);
			});
			Smash4Spectate::SetLocalUnownedDlcStageMaskForTest(0xFFu); // Non-DLC sit-out player!

			auto makeGameChunks = [](uint32_t gnum, uint16_t stageId, uint16_t f0, uint16_t f1,
			                         int numFrames, std::vector<uint8_t>& outHdr,
			                         std::vector<uint8_t>& outFrames, std::vector<uint8_t>& outEnd) {
				auto s4ms = MakeDoublesSetup(0xA2000000ull + gnum, gnum);
				s4ms.stage_id = stageId;
				s4ms.ruleset_bits = smash4_online::kRuleSkipResults;
				s4ms.active_player_mask = 0x03u;
				s4ms.players.resize(2u);
				s4ms.players[0].fighter_id = static_cast<uint8_t>(f0);
				s4ms.players[1].fighter_id = static_cast<uint8_t>(f1);
				s4ms.players[0].team_id = 0u;
				s4ms.players[1].team_id = 1u;
				std::vector<uint8_t> s4msBytes;
				CHECK(smash4_online::encode_match_setup_packet(s4ms, s4msBytes));
				smash4_online::SpectateStreamHeader sh{};
				sh.match_id = 500u + gnum;
				sh.game_number = gnum;
				sh.game_uid = smash4_online::compute_spectate_game_uid(sh.match_id, s4ms.session_seed, gnum, s4msBytes);
				sh.match_setup_bytes = s4msBytes;
				sh.meta_json = R"({"mode":"room","game":)" + std::to_string(gnum) + "}";
				CHECK(smash4_online::encode_spectate_header_chunk(sh, 1u, outHdr));

				smash4_online::SpectateFrameChunk fc{};
				fc.first_frame = 0;
				fc.frame_count = static_cast<uint16_t>(numFrames);
				fc.num_players = 2u;
				fc.frames.resize(static_cast<size_t>(numFrames));
				for (int f = 0; f < numFrames; ++f)
				{
					fc.frames[static_cast<size_t>(f)][0].pad.buttons = static_cast<uint16_t>((f & 1) ? 0x0100u : 0x0200u);
					fc.frames[static_cast<size_t>(f)][1].pad.buttons = 0x0400u;
				}
				CHECK(smash4_online::encode_spectate_frames_chunk(fc, 2u, true, outFrames));

				smash4_online::ReplayEndSummary end{};
				end.final_frame = static_cast<uint32_t>(numFrames);
				end.end_flags = smash4_online::kReplayEndFlagCompleted;
				CHECK(smash4_online::encode_spectate_end_chunk(end, 3u, 0x12345678u, outEnd));
			};

			// 5a. Cold-start RoomWatch on DLC stage 48 (Dream Land 64) with !hasDlc:
			//     MUST enter calm DLC standby, keep audio UNMUTED on CSS, NEVER close Cemu, and exit cleanly on user request!
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW42AB", "s4_rw_cold_dlc"));
			CHECK(Smash4Spectate::IsEnabled());
			CHECK(Smash4Spectate::IsRoomWatchMode());
			CHECK(!Smash4Spectate::IsStandaloneCliMode());
			// Zero spectator chat bleed!
			CHECK(!Smash4Online::ResolveOnlineChatIsSpectate(
				Smash4Spectate::IsStandaloneCliMode(), false, true));
			CHECK(!Smash4Spectate::IsHostAudioMutedForTest());
			CHECK(!Smash4Spectate::HasRoomWatchLeftCss());

			std::vector<uint8_t> dlcH, dlcF, dlcE;
			makeGameChunks(1u, 48u, 4u, 5u, 30, dlcH, dlcF, dlcE);
			smash4_online::SpectateSseEvent evDlc{};
			evDlc.kind = smash4_online::SpectateSseEventKind::kGame;
			evDlc.game_number = 1u;
			evDlc.data_bytes = dlcH;
			Smash4Spectate::OnRoomWatchSseEvent(evDlc);
			bool reqDlc = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqDlc));
			CHECK(!reqDlc); // NEVER launches unowned DLC stage!
			CHECK(!Smash4Spectate::HasRoomWatchLeftCss());
			CHECK(!Smash4Spectate::IsHostAudioMutedForTest()); // Still on Room CSS -> Room audio stays live!
			{
				const auto ov = Smash4Spectate::GetOverlaySnapshot();
				CHECK(ov.isRoomWatch);
				CHECK(ov.dlcStageStandby);
				CHECK(ov.phase == Smash4Spectate::UiPillPhase::kDlcStageStandby);
				CHECK(Smash4SpectateOverlay::BuildEndCountdownText(ov).empty());
				CHECK(Smash4SpectateOverlay::BuildDlcStageStandbyText(ov).find("return to room") != std::string::npos);
				CHECK(Smash4SpectateOverlay::BuildExitButtonText(true) == "Hold (B) Return to Room");
				CHECK(Smash4SpectateOverlay::BuildExitButtonText(false) == "Exit");
			}
			// Early exit via RequestExitSpectate -> arms RoomWatch exit WITHOUT closing Cemu!
			Smash4Spectate::RequestExitSpectate();
			CHECK(Smash4Spectate::ConsumePendingRoomWatchExit());
			CHECK(cleanCloseCalls.load(std::memory_order_relaxed) == 0);
			Smash4Spectate::StopRoomWatch();
			CHECK(!Smash4Spectate::IsEnabled() && !Smash4Spectate::IsRoomWatchMode());

			// 5b. Full Bo3: G1 Smashville (19) -> G2 Dream Land 64 (48, DLC standby!) -> G3 Battlefield (1, auto-resume!) -> over -> auto-exit to CSS!
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW42AB", "s4_rw_bo3"));
			std::vector<uint8_t> g1H, g1F, g1E, g2H, g2F, g2E, g3H, g3F, g3E;
			makeGameChunks(1u, 19u, 4u, 5u, 30, g1H, g1F, g1E);
			makeGameChunks(2u, 48u, 4u, 5u, 30, g2H, g2F, g2E);
			makeGameChunks(3u, 1u, 54u, 57u, 30, g3H, g3F, g3E);

			auto pushEv = [](smash4_online::SpectateSseEventKind k, uint32_t g, const std::vector<uint8_t>& b) {
				smash4_online::SpectateSseEvent ev{};
				ev.kind = k;
				ev.game_number = g;
				ev.data_bytes = b;
				Smash4Spectate::OnRoomWatchSseEvent(ev);
			};
			pushEv(smash4_online::SpectateSseEventKind::kGame, 1u, g1H);
			pushEv(smash4_online::SpectateSseEventKind::kChunk, 1u, g1F);
			pushEv(smash4_online::SpectateSseEventKind::kEnd, 1u, g1E);

			bool req1 = false;
			Smash4Online::MatchSetup s1{};
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &req1, &s1));
			CHECK(req1 && s1.stageId == 19u);
			CHECK(Smash4Spectate::HasRoomWatchLeftCss());
			Smash4Spectate::OnMatchSimStarted();
			CHECK(Smash4Spectate::IsActiveMatchPlayback());
			GameCube::PadStatus gcPad{};
			CHECK(Smash4Spectate::TryGetActiveGcInput(0u, gcPad));
			CHECK(gcPad.buttons != 0u);

			// Queue G2 (unowned DLC stage 48) and step G1 to completion -> MUST enter mid-set DLC standby (muted)!
			pushEv(smash4_online::SpectateSseEventKind::kGame, 2u, g2H);
			pushEv(smash4_online::SpectateSseEventKind::kChunk, 2u, g2F);
			pushEv(smash4_online::SpectateSseEventKind::kEnd, 2u, g2E);
			bool sawMidsetDlc = false;
			for (int i = 0; i < 60 && !sawMidsetDlc; ++i)
			{
				bool r = false;
				CHECK(Smash4Spectate::PollOnceForTest(true, true, &r));
				CHECK(!r);
				if (Smash4Spectate::GetOverlaySnapshot().dlcStageStandby)
					sawMidsetDlc = true;
			}
			CHECK(sawMidsetDlc);
			CHECK(Smash4Spectate::IsHostAudioMutedForTest());
			CHECK(!Smash4Spectate::ConsumePendingRoomWatchExit());

			// Queue G3 (Battlefield, base stage 1) -> MUST auto-resume out of DLC standby!
			pushEv(smash4_online::SpectateSseEventKind::kGame, 3u, g3H);
			pushEv(smash4_online::SpectateSseEventKind::kChunk, 3u, g3F);
			pushEv(smash4_online::SpectateSseEventKind::kEnd, 3u, g3E);
			bool req3 = false;
			Smash4Online::MatchSetup s3{};
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &req3, &s3));
			CHECK(req3 && s3.stageId == 1u && s3.players[0].fighterId == 54u);
			CHECK(!Smash4Spectate::GetOverlaySnapshot().dlcStageStandby);

			// Stream ends (kOver) -> drains G3 frames -> automatically arms clean Room CSS re-sync!
			pushEv(smash4_online::SpectateSseEventKind::kOver, 3u, {});
			bool armedExit = false;
			for (int i = 0; i < 60 && !armedExit; ++i)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true));
				if (Smash4Spectate::ConsumePendingRoomWatchExit())
					armedExit = true;
			}
			CHECK(armedExit);
			CHECK(cleanCloseCalls.load(std::memory_order_relaxed) == 0);
			Smash4Spectate::StopRoomWatch();
			CHECK(!Smash4Spectate::IsHostAudioMutedForTest());

			// 5c. Room kick while watching immediately arms RoomWatch exit back to CSS!
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW42AB", "s4_rw_kick"));
			Smash4Spectate::NotifyRoomWatchRoomState(/*inRoom=*/false, false, false, false, false);
			CHECK(Smash4Spectate::ConsumePendingRoomWatchExit());
			CHECK(cleanCloseCalls.load(std::memory_order_relaxed) == 0);
			Smash4Spectate::StopRoomWatch();

			Smash4Spectate::SetLocalUnownedDlcStageMaskForTest(std::nullopt);
			ForGloryOnline::CoreBackend::RegisterCleanCloseCallback(nullptr);
		}

		// 6. Unified WUP-028 GC + mapped controller 0.5s Hold-B RoomWatch exit tracker.
		{
			Smash4SpectateOverlay::RoomWatchHoldBTracker tr{};
			// Pre-held B upon entering RoomWatch or immediately after catch-up cancel must NOT exit until released first.
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 1000ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 2500ull));
			// Clean release arms tracker.
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, false, 2600ull));
			// Short tap (400ms) does not fire.
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 3000ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 3400ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, false, 3450ull));
			// Ignored when typing in Room Chat, unfocused, or catching up.
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, true, false, true, 4000ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, false, false, false, true, 4600ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, true, true, 5200ull));
			// Re-arm after release, then continuous >= 500ms hold fires once and disarms.
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, false, 5300ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 5400ull));
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 5899ull));
			CHECK(Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 5900ull));
			// Still held after firing does NOT double-fire.
			CHECK(!Smash4SpectateOverlay::DetectRoomWatchHoldBExit(tr, true, true, false, false, true, 6500ull));
		}

		// 7. Regression tests for RoomWatch wait-loop room-state pumping (Defect #1), active-fighter
		//    teardown suppression (Defect #2), 5P-8P overflow sit-out slot Y shortcut (Defect #3),
		//    and strict per-game SSE routing / chunk_seq dedup / overflow cut (Defect #4).
		{
			// 7a. Defect #3: Overflow sit-out room slots 4..7 have ResolveLocalCssCursorIdx == -1,
			//     yet IsLocalRoomMemberSittingOutOrWatching MUST return true for slots 4..7!
			std::vector<BrawlOnlineCore::RoomSlotInfo> slots8(8u);
			for (size_t i = 0u; i < 8u; ++i)
			{
				slots8[i].occupied = true;
				slots8[i].sittingOut = (i >= 4u);
			}
			for (int s = 4; s < 8; ++s)
			{
				CHECK(Smash4Online::ResolveLocalCssCursorIdx(true, s) == -1);
				CHECK(Smash4Online::IsLocalRoomMemberSittingOutOrWatching(true, s, slots8));
			}
			CHECK(!Smash4Online::IsLocalRoomMemberSittingOutOrWatching(true, 0, slots8));
			CHECK(!Smash4Online::IsLocalRoomMemberSittingOutOrWatching(false, 4, slots8));
			CHECK(!Smash4Online::IsLocalRoomMemberSittingOutOrWatching(true, 8, slots8));

			// 7b. Defect #2: Active-fighter teardown suppression & OnRoomWatchGuestMatchExit.
			CHECK(Smash4Online::ShouldSuppressActiveFighterMatchTeardown(true));
			CHECK(!Smash4Online::ShouldSuppressActiveFighterMatchTeardown(false));

			auto makeSimpleGame = [](uint32_t gnum, uint16_t stageId, int numFrames,
			                         std::vector<uint8_t>& outHdr,
			                         std::vector<uint8_t>& outFrames,
			                         std::vector<uint8_t>& outEnd) {
				auto s4ms = MakeDoublesSetup(0xB3000000ull + gnum, gnum);
				s4ms.stage_id = stageId;
				s4ms.ruleset_bits = smash4_online::kRuleSkipResults;
				s4ms.active_player_mask = 0x03u;
				s4ms.players.resize(2u);
				s4ms.players[0].fighter_id = 4u;
				s4ms.players[1].fighter_id = 5u;
				s4ms.players[0].team_id = 0u;
				s4ms.players[1].team_id = 1u;
				std::vector<uint8_t> s4msBytes;
				CHECK(smash4_online::encode_match_setup_packet(s4ms, s4msBytes));
				smash4_online::SpectateStreamHeader sh{};
				sh.match_id = 900u + gnum;
				sh.game_number = gnum;
				sh.game_uid = smash4_online::compute_spectate_game_uid(sh.match_id, s4ms.session_seed, gnum, s4msBytes);
				sh.match_setup_bytes = s4msBytes;
				sh.meta_json = R"({"mode":"room","game":)" + std::to_string(gnum) + "}";
				CHECK(smash4_online::encode_spectate_header_chunk(sh, 1u, outHdr));

				smash4_online::SpectateFrameChunk fc{};
				fc.first_frame = 0;
				fc.frame_count = static_cast<uint16_t>(numFrames);
				fc.num_players = 2u;
				fc.frames.resize(static_cast<size_t>(numFrames));
				for (int f = 0; f < numFrames; ++f)
					fc.frames[static_cast<size_t>(f)][0].pad.buttons = 0x0100u;
				CHECK(smash4_online::encode_spectate_frames_chunk(fc, 2u, true, outFrames));

				smash4_online::ReplayEndSummary end{};
				end.final_frame = static_cast<uint32_t>(numFrames);
				end.end_flags = smash4_online::kReplayEndFlagCompleted;
				CHECK(smash4_online::encode_spectate_end_chunk(end, 3u, 0xABCDEF01u, outEnd));
			};

			// Case 2A: Guest match exits early while Game 2 is already queued -> does NOT arm RoomWatch exit!
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW99AB", "s4_rw_exit_g2"));
			std::vector<uint8_t> g1H, g1F, g1E, g2H, g2F, g2E;
			makeSimpleGame(1u, 19u, 20, g1H, g1F, g1E);
			makeSimpleGame(2u, 1u, 20, g2H, g2F, g2E);
			auto pushSeq = [](smash4_online::SpectateSseEventKind k, uint32_t g, uint32_t seq, bool hasSeq, const std::vector<uint8_t>& b) {
				smash4_online::SpectateSseEvent ev{};
				ev.kind = k;
				ev.game_number = g;
				ev.has_chunk_seq = hasSeq;
				ev.chunk_seq = seq;
				ev.data_bytes = b;
				Smash4Spectate::OnRoomWatchSseEvent(ev);
			};
			pushSeq(smash4_online::SpectateSseEventKind::kGame, 1u, 0u, false, g1H);
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 1u, 0u, true, g1F);
			// Defect #4: Duplicate chunk_seq=0 AND unknown explicit game_number=99 MUST be ignored cleanly!
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 1u, 0u, true, g1F);
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 99u, 0u, true, std::vector<uint8_t>(64u, 0xFFu));
			pushSeq(smash4_online::SpectateSseEventKind::kGame, 2u, 0u, false, g2H);
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 2u, 0u, true, g2F);

			bool req1 = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &req1));
			CHECK(req1);
			Smash4Spectate::OnMatchSimStarted();
			Smash4Spectate::OnRoomWatchGuestMatchExit(/*reachedCss=*/false);
			CHECK(!Smash4Spectate::ConsumePendingRoomWatchExit()); // G2 queued -> stay in RoomWatch!
			CHECK(!Smash4Spectate::IsActiveMatchPlayback());
			Smash4Spectate::StopRoomWatch();

			// Case 2B: Guest match drops all the way back to HookPushCss with no next game queued ->
			//          MUST immediately arm ConsumePendingRoomWatchExit so CSS never deadlocks!
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW99AB", "s4_rw_exit_css"));
			pushSeq(smash4_online::SpectateSseEventKind::kGame, 1u, 0u, false, g1H);
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 1u, 0u, true, g1F);
			bool reqCss = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqCss));
			CHECK(reqCss);
			Smash4Spectate::OnMatchSimStarted();
			Smash4Spectate::OnRoomWatchGuestMatchExit(/*reachedCss=*/true);
			CHECK(!Smash4Spectate::IsActiveMatchPlayback());
			CHECK(Smash4Spectate::ConsumePendingRoomWatchExit());
			Smash4Spectate::StopRoomWatch();

			// 7c. Defect #4: Buffer overflow on a game marks target->cut = true fail-closed.
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW99AB", "s4_rw_overflow"));
			pushSeq(smash4_online::SpectateSseEventKind::kGame, 1u, 0u, false, g1H);
			// Oversized chunk (> 8 MiB per-game cap) triggers fail-closed cut = true.
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 1u, 0u, true,
				std::vector<uint8_t>((8u * 1024u * 1024u) + 128u, 0xABu));
			// Follow-up valid chunk after overflow MUST be dropped (not create a frame hole!).
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 1u, 1u, true, g1F);
			bool reqOv = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqOv));
			CHECK(reqOv); // Header was valid before overflow chunk cut the buffer.
			Smash4Spectate::OnMatchSimStarted();
			// Because buffer is cut with 0 frame chunks, stepping playback sees finished/cut immediately (no hang!).
			CHECK(Smash4Spectate::PollOnceForTest(true, true));
			Smash4Spectate::StopRoomWatch();

			// 7d. Defect #1: Mid-buffering hold AND mid-between-games final-frame hold MUST invoke
			//     RegisterRoomWatchPumpCallback on each 16ms wait slice and exit promptly on kick/lobby!
			static std::atomic<int> s_pumpTicks{ 0 };
			static std::atomic<int> s_pumpMode{ 0 }; // 1 = kick on tick 2, 2 = lobby return on tick 2
			Smash4Spectate::RegisterRoomWatchPumpCallback([]() {
				const int n = s_pumpTicks.fetch_add(1, std::memory_order_relaxed) + 1;
				if (n >= 2)
				{
					const int mode = s_pumpMode.load(std::memory_order_acquire);
					if (mode == 1)
						Smash4Spectate::NotifyRoomWatchRoomState(/*inRoom=*/false, true, true, false, false);
					else if (mode == 2)
						Smash4Spectate::NotifyRoomWatchRoomState(/*inRoom=*/true, true, true, false, /*anyPeerInGame=*/false);
				}
			});

			// 7d-i: Buffering hold (header + 0 frames, stalled SSE) -> room kick via pump callback breaks out promptly!
			s_pumpTicks.store(0, std::memory_order_release);
			s_pumpMode.store(1, std::memory_order_release);
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW99AB", "s4_rw_pump_buf"));
			pushSeq(smash4_online::SpectateSseEventKind::kGame, 1u, 0u, false, g1H);
			bool reqBuf = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqBuf));
			CHECK(reqBuf);
			Smash4Spectate::OnMatchSimStarted();
			const auto t0 = std::chrono::steady_clock::now();
			CHECK(Smash4Spectate::PollOnceForTest(true, true, nullptr, nullptr, /*allowBufferWait=*/true));
			const auto dtBufMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count();
			CHECK(dtBufMs < 1500);
			CHECK(s_pumpTicks.load(std::memory_order_relaxed) >= 2);
			CHECK(Smash4Spectate::ConsumePendingRoomWatchExit());
			Smash4Spectate::StopRoomWatch();

			// 7d-ii: Between-games final-frame hold (G1 ended with S4SE, no G2, no kOver because uploader crashed)
			//        -> room return-to-lobby via pump callback breaks out promptly!
			s_pumpTicks.store(0, std::memory_order_release);
			s_pumpMode.store(2, std::memory_order_release);
			CHECK(Smash4Spectate::StartRoomWatchForTest("RW99AB", "s4_rw_pump_hold"));
			pushSeq(smash4_online::SpectateSseEventKind::kGame, 1u, 0u, false, g1H);
			pushSeq(smash4_online::SpectateSseEventKind::kChunk, 1u, 0u, true, g1F);
			pushSeq(smash4_online::SpectateSseEventKind::kEnd, 1u, 1u, true, g1E);
			bool reqHold = false;
			CHECK(Smash4Spectate::PollOnceForTest(true, false, &reqHold));
			CHECK(reqHold);
			Smash4Spectate::OnMatchSimStarted();
			const auto t1 = std::chrono::steady_clock::now();
			bool brokeOut = false;
			for (int i = 0; i < 40 && !brokeOut; ++i)
			{
				CHECK(Smash4Spectate::PollOnceForTest(true, true, nullptr, nullptr, /*allowBufferWait=*/true));
				if (Smash4Spectate::ConsumePendingRoomWatchExit())
					brokeOut = true;
			}
			const auto dtHoldMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t1).count();
			CHECK(brokeOut);
			CHECK(dtHoldMs < 2000);
			CHECK(s_pumpTicks.load(std::memory_order_relaxed) >= 2);
			Smash4Spectate::StopRoomWatch();
			Smash4Spectate::RegisterRoomWatchPumpCallback(nullptr);
		}
	}
} // namespace

int main()
{
#if defined(_WIN32)
	WSADATA wsa{};
	CHECK(::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
	TestCanonicalIdsAndBase64();
	TestSpectateHttpProtocolAndWitnessTakeover();
	TestSpectateClientSeamlessSetAndChatIpc();
	TestFix3Fix4Fix7Regressions();
	TestSpectateOverlayPlanAndLayout();
	TestBug345RegressionsA1B1C1C5();
	TestP1PostGameDrainAsyncFifo50ChunksNoOverflow();
	TestP1EmptyCutPostBaseSnapshotAndP2ShortCutPill();
	TestP1PostSetCloseAndSwitchPreserveQueuedStop();
	TestP1SameStreamGame2OfferFifoBehindGame1Drain();
	TestBug348LiveSpectatePacingAndCatchup();
	TestEndCountdownBusyExplainerAndCatchupUx();
	TestSpectatePolishP0P1P2Regressions();
	TestSpectateBoUiBlindReviewRegressions();
	TestPrivateRoomWatchDecoupledUpload();
	TestV0330SpectateGoLiveAndBootAudioSuppression();
	TestV0330NonDlcSpectateDlcStageGateAndMidSetStandby();
	TestBug413BehindLiveHysteresisAndGoLiveInteractivity();
	TestBug416SaveReplaysOffPreservesLiveSpectateAndWritesZeroFiles();
	TestSpectate4xMHandicapRulesMetaAndCrcParity();
	TestPhaseA2InProcessRoomWatchEndToEnd();

#if defined(_WIN32)
	::WSACleanup();
#endif
	if (g_failures != 0)
	{
		std::cerr << "[FAIL] CemuSpectateProtocolAndClientTest had " << g_failures << " failure(s)\n";
		return 1;
	}
	std::cout << "[PASS] CemuSpectateProtocolAndClientTest (all spectate protocol, client, set transition & overlay tests passed)\n";
	return 0;
}
