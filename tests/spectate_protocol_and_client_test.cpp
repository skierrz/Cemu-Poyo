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
#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4SpectateOverlay.h"
#include "Cafe/Rollback/Rollback.h"
#include "smash4_online/spectate_stream.h"

#include <picojson.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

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
			hdrVan.meta_json = R"({"modKey":"vanilla","isMod":false})";
			Smash4Online::MatchSetup setupVan{};
			uint8_t gcMaskVan = 0u;
			CHECK(Smash4Spectate::BuildMatchSetupFromSpectateHeader(hdrVan, s4ms, setupVan, gcMaskVan));
			CHECK(setupVan.players[0].keyConfig[0] == 0u);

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
			for (int i = 0; i < 220; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			{
				const std::string stTxt = ReadAllText(statusPath);
				picojson::value sv;
				CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
				CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded);
			}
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
			for (int i = 0; i < 65; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 59);
			const std::string stTxt = ReadAllText(statusPath);
			picojson::value sv;
			CHECK(picojson::parse(sv, stTxt).empty() && sv.is<picojson::object>());
			if (sv.is<picojson::object>())
				CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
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
#if defined(_WIN32)
		std::cout << "[Test] P1 #3: Async postGameDrain (50+ chunks) never overflows 32-item g_httpQueue and preserves FIFO + non-spectate POSTs\n";
		SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK(ls != INVALID_SOCKET);
		if (ls == INVALID_SOCKET)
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
		int blen = sizeof(bound);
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

		auto readHttpReq = [](SOCKET conn) -> std::string {
			DWORD rto = 1500;
			::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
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
					SOCKET conn = ::accept(ls, nullptr, nullptr);
					if (conn != INVALID_SOCKET)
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
						::closesocket(conn);
					}
				}
			}
			::closesocket(ls);
		});

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_spectate_drain50_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
		WriteAllText(tmpDir / "user.json",
			std::string(R"({"uid":"u-drain50","playKey":"pk-drain50","connectCode":"DRN#050","displayName":"Drain50","accountsUrl":")") +
			baseUrl + R"("})");

		_putenv_s("FORGLORY_DISABLE_CHAT", "1");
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
		_putenv_s("FORGLORY_DISABLE_CHAT", "");
		stopSrv.store(true, std::memory_order_release);
		srv.join();
		fs::remove_all(tmpDir, ec);
#endif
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
			CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/false));
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
				CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded);
			}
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

			// Drain remaining frames -> ends cleanly with "close" and kEnded!
			for (int i = 0; i < 25; ++i)
				CHECK(Smash4Spectate::PollOnceForTest(/*launchReady=*/true, /*inMatch=*/true));
			CHECK(Smash4Spectate::GetActiveStepFrameIndex() == 29);
			CHECK(Smash4Spectate::GetOverlaySnapshot().phase == Smash4Spectate::UiPillPhase::kEnded);
			{
				picojson::value sv;
				CHECK(picojson::parse(sv, ReadAllText(statusPath)).empty() && sv.is<picojson::object>());
				if (sv.is<picojson::object>())
					CHECK(sv.get<picojson::object>().at("state").get<std::string>() == "close");
			}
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
#if defined(_WIN32)
		std::cout << "[Test] P1 #1: Queued /stop in g_spectateDrainQueue survives post-set Shutdown() and stream switch\n";
		SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK(ls != INVALID_SOCKET);
		if (ls == INVALID_SOCKET)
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
		int blen = sizeof(bound);
		CHECK(::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t port = ntohs(bound.sin_port);

		std::mutex srvMtx;
		std::condition_variable srvCv;
		bool holdNextChunk = false;
		bool chunkHeld = false;
		bool releaseHeldChunk = false;
		std::vector<std::string> requestPaths;
		std::atomic<bool> stopSrv{ false };

		auto readHttpReq = [](SOCKET conn) -> std::string {
			DWORD rto = 1500;
			::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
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
					SOCKET conn = ::accept(ls, nullptr, nullptr);
					if (conn != INVALID_SOCKET)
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
							::closesocket(conn);
						});
					}
				}
			}
			for (auto& t : connThreads)
			{
				if (t.joinable())
					t.join();
			}
			::closesocket(ls);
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

		_putenv_s("FORGLORY_DISABLE_CHAT", "1");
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

		_putenv_s("FORGLORY_DISABLE_CHAT", "");
		stopSrv.store(true, std::memory_order_release);
		srv.join();
		fs::remove_all(tmpDir, ec);
#endif
	}

	// P1 #2: Starting Game 2 on the same stream while Game 1 is still draining S4SF + S4SE in
	// g_spectateDrainQueue MUST enqueue Game 2's POST /v1/live/offer behind G1_S4SE so wire order
	// is strictly G1_S4SF... -> G1_S4SE -> G2 /offer -> G2_S4SH -> G2_S4SF(first_frame=0).
	// Also verifies a queued Game 2 /offer is cleanly discarded on stream switch before dispatch.
	void TestP1SameStreamGame2OfferFifoBehindGame1Drain()
	{
#if defined(_WIN32)
		std::cout << "[Test] P1 #2: Same-stream Game 2 /offer queues strictly behind G1 S4SF/S4SE (zero Frame-0 desync) and discards cleanly on switch\n";
		SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK(ls != INVALID_SOCKET);
		if (ls == INVALID_SOCKET)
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
		int blen = sizeof(bound);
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

		auto readHttpReq = [](SOCKET conn) -> std::string {
			DWORD rto = 1500;
			::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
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
					SOCKET conn = ::accept(ls, nullptr, nullptr);
					if (conn != INVALID_SOCKET)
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
						::closesocket(conn);
					}
				}
			}
			::closesocket(ls);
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

		_putenv_s("FORGLORY_DISABLE_CHAT", "1");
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

		_putenv_s("FORGLORY_DISABLE_CHAT", "");
		stopSrv.store(true, std::memory_order_release);
		srv.join();
		fs::remove_all(tmpDir, ec);
#endif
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
