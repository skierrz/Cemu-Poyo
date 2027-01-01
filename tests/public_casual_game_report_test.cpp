// Deterministic unit & isolation test suite for Public Unranked 1v1 and 2v2 Doubles
// POST /v1/ranked/report-game reporting (BrawlOnlineCore::PublicCasualOnGameResult):
//   - Canonical "m-<match_id>-<session_seed:016x>" matchId synthesis matching mm/src/engine.rs
//   - Public Unranked 1v1 normal completion payload (local win, opponent win, stay-paired rematches)
//   - Public 2v2 Doubles normal completion payload (explicit 4-seat players[] matching ranked.rs
//     ReportedTwosPlayer AND mm_matches.teams fallback when remote peer UUIDs are absent)
//   - Strict isolation from ALL Ranked Bo3 / set / sidecar / poll / rating state
//   - Exhaustive exclusion of Ranked, Rooms, Direct, Offline/Training, Replay, Spectate, and aborts

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include <picojson.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] public_casual_game_report_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(expr) Check((expr), #expr, __LINE__)

	struct CapturedPost
	{
		std::string url;
		std::string bodyJson;
		std::vector<std::pair<std::string, std::string>> headers;
	};

	bool ParseJsonObj(const std::string& raw, picojson::object& out)
	{
		out.clear();
		picojson::value v;
		if (!picojson::parse(v, raw).empty() || !v.is<picojson::object>())
			return false;
		out = v.get<picojson::object>();
		return true;
	}

	bool HasHeader(const std::vector<std::pair<std::string, std::string>>& headers,
	               const std::string& key,
	               const std::string& expectedVal)
	{
		for (const auto& kv : headers)
		{
			if (kv.first == key && kv.second == expectedVal)
				return true;
		}
		return false;
	}

	void WriteUserJson(const std::filesystem::path& onlineDir,
	                   const std::string& uid,
	                   const std::string& playKey)
	{
		std::filesystem::create_directories(onlineDir);
		std::ofstream ofs(onlineDir / "user.json", std::ios::binary | std::ios::trunc);
		ofs << "{\"uid\":\"" << uid << "\",\"displayName\":\"CasualTester\","
		    << "\"connectCode\":\"CASU#101\",\"playKey\":\"" << playKey << "\"}";
	}

	struct RankedStateSnapshot
	{
		bool setOver = false;
		std::string endNotice;
		std::string matchId;
		std::string lastPendingMatchId;
		uint64_t pollGen = 0u;
		uint64_t pollToken = 0u;
		bool pollActive = false;
		int localSlot = 0;
		bool enteredStageSelect = false;
		bool game1Live = false;
		uint32_t gamesCompleted = 0u;
		bool abortReported = false;
		float rating = 0.0f;
		float change = 0.0f;
		bool hasChange = false;
		bool sidecarExists = false;
	};

	RankedStateSnapshot CaptureRankedState(const std::filesystem::path& sidecarPath)
	{
		RankedStateSnapshot s{};
		std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
		s.setOver = ForGloryOnline::CoreBackend::Detail::g_rankedSetOver;
		s.endNotice = ForGloryOnline::CoreBackend::Detail::g_rankedEndNotice;
		s.matchId = ForGloryOnline::CoreBackend::Detail::g_rankedMatchId;
		s.lastPendingMatchId = ForGloryOnline::CoreBackend::Detail::g_lastPendingRankedMatchId;
		s.pollGen = ForGloryOnline::CoreBackend::Detail::g_rankedResultPollGen;
		s.pollToken = ForGloryOnline::CoreBackend::Detail::g_rankedResultPollToken;
		s.pollActive = ForGloryOnline::CoreBackend::Detail::g_rankedResultPollActive;
		s.localSlot = ForGloryOnline::CoreBackend::Detail::g_rankedLocalSlot;
		s.enteredStageSelect = ForGloryOnline::CoreBackend::Detail::g_rankedEnteredStageSelect;
		s.game1Live = ForGloryOnline::CoreBackend::Detail::g_rankedGame1Live;
		s.gamesCompleted = ForGloryOnline::CoreBackend::Detail::g_rankedGamesCompleted;
		s.abortReported = ForGloryOnline::CoreBackend::Detail::g_rankedAbortReported;
		s.rating = ForGloryOnline::CoreBackend::Detail::g_rankedRankInfo.rating;
		s.change = ForGloryOnline::CoreBackend::Detail::g_rankedRankInfo.change;
		s.hasChange = ForGloryOnline::CoreBackend::Detail::g_rankedRankInfo.hasChange;
		s.sidecarExists = std::filesystem::exists(sidecarPath);
		return s;
	}

	void CheckRankedStateUnchanged(const RankedStateSnapshot& a, const RankedStateSnapshot& b)
	{
		CHECK(a.setOver == b.setOver);
		CHECK(a.endNotice == b.endNotice);
		CHECK(a.matchId == b.matchId);
		CHECK(a.lastPendingMatchId == b.lastPendingMatchId);
		CHECK(a.pollGen == b.pollGen);
		CHECK(a.pollToken == b.pollToken);
		CHECK(a.pollActive == b.pollActive);
		CHECK(a.localSlot == b.localSlot);
		CHECK(a.enteredStageSelect == b.enteredStageSelect);
		CHECK(a.game1Live == b.game1Live);
		CHECK(a.gamesCompleted == b.gamesCompleted);
		CHECK(a.abortReported == b.abortReported);
		CHECK(a.rating == b.rating);
		CHECK(a.change == b.change);
		CHECK(a.hasChange == b.hasChange);
		CHECK(a.sidecarExists == b.sidecarExists);
	}

	void TestCanonicalPublicMatchIdResolution()
	{
		// Live SM4M MatchFound sends numeric match_id + 64-bit session_seed with empty canonical_match_id.
		CHECK(ForGloryOnline::ResolveCanonicalPublicMatchId(
			"658386183", true, 658386183u, "", 0x0123456789abcdefULL) ==
			"m-658386183-0123456789abcdef");

		// Zero-padded lower hex seed (leading zeros preserved).
		CHECK(ForGloryOnline::ResolveCanonicalPublicMatchId(
			"42", true, 42u, "", 0x00000000000000abULL) ==
			"m-42-00000000000000ab");

		// Explicit canonical_match_id wins when present.
		CHECK(ForGloryOnline::ResolveCanonicalPublicMatchId(
			"42", true, 42u, "m-42-fedcba9876543210", 0x1111ULL) ==
			"m-42-fedcba9876543210");

		// Already-canonical handover ID is preserved untouched even if stored assignment differs.
		CHECK(ForGloryOnline::ResolveCanonicalPublicMatchId(
			"m-99-aaaaaaaaaaaaaaaa", true, 42u, "m-42-bbbbbbbbbbbbbbbb", 0x1111ULL) ==
			"m-99-aaaaaaaaaaaaaaaa");

		// Stale stored assignment for a different match never overwrites handoverMatchId.
		CHECK(ForGloryOnline::ResolveCanonicalPublicMatchId(
			"777", true, 42u, "", 0x0123456789abcdefULL) == "777");
	}

	void TestUnranked1v1ReportsAndRankedIsolation(const std::filesystem::path& onlineDir)
	{
		const std::string localUid = "11111111-2222-3333-4444-555555555555";
		const std::string playKey = "unranked-secret-play-key";
		const auto sidecarPath = onlineDir / "active-ranked.json";
		WriteUserJson(onlineDir, localUid, playKey);

		// Seed a sentinel Ranked state so any accidental touch is caught immediately.
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::g_mmHost = "127.0.0.1";
			ForGloryOnline::CoreBackend::Detail::g_accountsUrl = "http://127.0.0.1:18080";
			ForGloryOnline::CoreBackend::Detail::g_accountsUrlExplicit = true;
			ForGloryOnline::CoreBackend::Detail::g_onlineDir = onlineDir;
			ForGloryOnline::CoreBackend::Detail::g_initialized = true;
			ForGloryOnline::CoreBackend::Detail::ParseUserJsonFileLocked(true);

			ForGloryOnline::CoreBackend::Detail::g_rankedMatchId = "m-sentinel-ranked";
			ForGloryOnline::CoreBackend::Detail::g_rankedSetOver = false;
			ForGloryOnline::CoreBackend::Detail::g_rankedGamesCompleted = 1u;
			ForGloryOnline::CoreBackend::Detail::g_rankedAbortReported = false;
			ForGloryOnline::CoreBackend::Detail::g_lastPendingRankedMatchId = "m-prev-ranked";
			ForGloryOnline::CoreBackend::Detail::g_rankedResultPollGen = 7u;
			ForGloryOnline::CoreBackend::Detail::g_rankedResultPollActive = false;
			ForGloryOnline::CoreBackend::Detail::g_rankedRankInfo.rating = 1525.0f;
			ForGloryOnline::CoreBackend::Detail::g_rankedRankInfo.change = 12.5f;
			ForGloryOnline::CoreBackend::Detail::g_rankedRankInfo.hasChange = true;

			ForGloryOnline::CoreBackend::Detail::g_hasStoredAssignment = true;
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment = {};
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment.match_id = 658386183u;
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment.session_seed = 0x0123456789abcdefULL;
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment.canonical_match_id.clear();
		}

		const auto beforeRanked = CaptureRankedState(sidecarPath);
		std::vector<CapturedPost> posts;
		ForGloryOnline::CoreBackend::SetPublicCasualReportSinkForTest(
			[&](const std::string& url,
			    const std::string& bodyJson,
			    const std::vector<std::pair<std::string, std::string>>& headers) {
				posts.push_back(CapturedPost{ url, bodyJson, headers });
			});

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "658386183";
		ho.mode = BrawlOnlineCore::SearchMode::Unranked;
		ho.localSlot = 0;

		// Game 1: Local player (slot 0) wins on Battlefield (stageId=1).
		BrawlOnlineCore::ReportedGameResult g1{};
		g1.end = 0u;
		g1.game = 1u;
		g1.winner = 0u;
		g1.numPlayers = 2;
		g1.presentMask = 0x03u;
		g1.stageId = 1u;
		g1.fighterId = { 3u, 14u, 0u, 0u };
		g1.stocks = { 2, 0, 0, 0 };
		ForGloryOnline::CoreBackend::PublicCasualOnGameResult(ho, g1);

		// Game 2 (stay-paired rematch): Opponent (slot 1) wins on Smashville (stageId=41).
		BrawlOnlineCore::ReportedGameResult g2 = g1;
		g2.game = 2u;
		g2.winner = 1u;
		g2.stageId = 41u;
		g2.fighterId = { 3u, 22u, 0u, 0u };
		g2.stocks = { 0, 1, 0, 0 };
		ForGloryOnline::CoreBackend::PublicCasualOnGameResult(ho, g2);

		// Game 3 (stay-paired rematch): Local wins again -> gameIndex increments cleanly to 3.
		BrawlOnlineCore::ReportedGameResult g3 = g1;
		g3.game = 3u;
		g3.winner = 0u;
		g3.stageId = 2u;
		ForGloryOnline::CoreBackend::PublicCasualOnGameResult(ho, g3);

		CHECK(posts.size() == 3u);
		if (posts.size() == 3u)
		{
			// Verify Game 1 payload + headers.
			CHECK(posts[0].url == "http://127.0.0.1:18080/v1/ranked/report-game");
			CHECK(HasHeader(posts[0].headers, "X-Sm4shNet-Uid", localUid));
			CHECK(HasHeader(posts[0].headers, "X-Sm4shNet-PlayKey", playKey));
			CHECK(HasHeader(posts[0].headers, "Content-Type", "application/json"));

			picojson::object o1;
			CHECK(ParseJsonObj(posts[0].bodyJson, o1));
			CHECK(o1["uid"].get<std::string>() == localUid);
			CHECK(o1["playKey"].get<std::string>() == playKey);
			CHECK(o1["matchId"].get<std::string>() == "m-658386183-0123456789abcdef");
			CHECK(static_cast<uint32_t>(o1["gameIndex"].get<double>()) == 1u);
			CHECK(o1["winner"].get<std::string>() == localUid);
			CHECK(o1["winnerIsOpponent"].get<bool>() == false);
			CHECK(static_cast<int>(o1["stageId"].get<double>()) == 1);
			CHECK(o1.find("players") == o1.end());
			const auto& c1 = o1["characters"].get<picojson::array>();
			CHECK(c1.size() == 2u);
			CHECK(static_cast<int>(c1[0].get<double>()) == 3);
			CHECK(static_cast<int>(c1[1].get<double>()) == 14);

			// Verify Game 2 payload (opponent win: winner omitted, winnerIsOpponent=true, gameIndex=2).
			picojson::object o2;
			CHECK(ParseJsonObj(posts[1].bodyJson, o2));
			CHECK(o2["matchId"].get<std::string>() == "m-658386183-0123456789abcdef");
			CHECK(static_cast<uint32_t>(o2["gameIndex"].get<double>()) == 2u);
			CHECK(o2.find("winner") == o2.end());
			CHECK(o2["winnerIsOpponent"].get<bool>() == true);
			CHECK(static_cast<int>(o2["stageId"].get<double>()) == 41);

			// Verify Game 3 increments gameIndex=3 cleanly without colliding on gameIndex=1.
			picojson::object o3;
			CHECK(ParseJsonObj(posts[2].bodyJson, o3));
			CHECK(static_cast<uint32_t>(o3["gameIndex"].get<double>()) == 3u);
			CHECK(o3["winner"].get<std::string>() == localUid);
			CHECK(o3["winnerIsOpponent"].get<bool>() == false);
		}

		// Verify ZERO Ranked state mutation and ZERO active-ranked.json creation.
		const auto afterRanked = CaptureRankedState(sidecarPath);
		CheckRankedStateUnchanged(beforeRanked, afterRanked);
		ForGloryOnline::CoreBackend::SetPublicCasualReportSinkForTest({});
	}

	void TestTwosDoublesExplicitPlayersAndFallback(const std::filesystem::path& onlineDir)
	{
		const std::string u0 = "11111111-2222-3333-4444-555555555555";
		const std::string u1 = "22222222-2222-3333-4444-555555555555";
		const std::string u2 = "33333333-2222-3333-4444-555555555555";
		const std::string u3 = "44444444-2222-3333-4444-555555555555";
		const auto sidecarPath = onlineDir / "active-ranked.json";

		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::g_hasStoredAssignment = true;
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment = {};
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment.match_id = 9001u;
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment.session_seed = 0xaabbccddeeff0011ULL;
			ForGloryOnline::CoreBackend::Detail::g_storedAssignment.canonical_match_id.clear();
		}

		const auto beforeRanked = CaptureRankedState(sidecarPath);
		std::vector<CapturedPost> posts;
		ForGloryOnline::CoreBackend::SetPublicCasualReportSinkForTest(
			[&](const std::string& url,
			    const std::string& bodyJson,
			    const std::vector<std::pair<std::string, std::string>>& headers) {
				posts.push_back(CapturedPost{ url, bodyJson, headers });
			});

		// Case A: Explicit 4-seat UUIDs populated -> emits exact ReportedTwosPlayer players[] matching ranked.rs.
		BrawlOnlineCore::MatchHandover hoExplicit{};
		hoExplicit.matchId = "9001";
		hoExplicit.mode = BrawlOnlineCore::SearchMode::Twos;
		hoExplicit.teamBattle = true;
		hoExplicit.localSlot = 0;
		auto makePlayer = [](int slot, bool local, const std::string& uid, uint8_t team) {
			BrawlOnlineCore::MatchedPlayer p{};
			p.slot = slot;
			p.isLocal = local;
			p.uid = uid;
			p.team = team;
			return p;
		};
		hoExplicit.players = {
			makePlayer(0, true, u0, 0u),
			makePlayer(1, false, u1, 0u),
			makePlayer(2, false, u2, 1u),
			makePlayer(3, false, u3, 1u),
		};

		BrawlOnlineCore::ReportedGameResult twosRes{};
		twosRes.end = 0u;
		twosRes.game = 1u;
		twosRes.winner = 1u; // Local player's teammate (team 0) won -> local team won!
		twosRes.numPlayers = 4;
		twosRes.presentMask = 0x0Fu;
		twosRes.stageId = 1u;
		twosRes.fighterId = { 5u, 6u, 7u, 8u };
		twosRes.team = { 0u, 0u, 1u, 1u };
		twosRes.stocks = { 0, 2, 0, 0 };
		twosRes.quitter = 2u; // Slot 2 left after elimination (0 stocks) -> left=true, eliminated=true.
		ForGloryOnline::CoreBackend::PublicCasualOnGameResult(hoExplicit, twosRes);

		// Case B: Current SM4M MatchFound wire where remote peer UUIDs are empty -> omit players[] cleanly
		// so accounts resolves teams/pairs from mm_matches without HTTP 422, and opposing team win sets
		// winnerIsOpponent=true with winner omitted.
		BrawlOnlineCore::MatchHandover hoWire = hoExplicit;
		hoWire.players[1].uid.clear();
		hoWire.players[2].uid.clear();
		hoWire.players[3].uid.clear();
		BrawlOnlineCore::ReportedGameResult twosOppWin = twosRes;
		twosOppWin.game = 2u;
		twosOppWin.winner = 3u; // Team 1 won -> opponent team won!
		twosOppWin.quitter = 0xFFu;
		ForGloryOnline::CoreBackend::PublicCasualOnGameResult(hoWire, twosOppWin);

		CHECK(posts.size() == 2u);
		if (posts.size() == 2u)
		{
			picojson::object oa;
			CHECK(ParseJsonObj(posts[0].bodyJson, oa));
			CHECK(oa["matchId"].get<std::string>() == "m-9001-aabbccddeeff0011");
			CHECK(static_cast<uint32_t>(oa["gameIndex"].get<double>()) == 1u);
			CHECK(oa["winner"].get<std::string>() == u0);
			CHECK(oa["winnerIsOpponent"].get<bool>() == false);
			CHECK(oa["characters"].get<picojson::array>().size() == 4u);
			CHECK(oa.find("players") != oa.end() && oa["players"].is<picojson::array>());
			const auto& pa = oa["players"].get<picojson::array>();
			CHECK(pa.size() == 4u);
			if (pa.size() == 4u)
			{
				const auto& p0 = pa[0].get<picojson::object>();
				const auto& p1 = pa[1].get<picojson::object>();
				const auto& p2 = pa[2].get<picojson::object>();
				const auto& p3 = pa[3].get<picojson::object>();
				CHECK(p0.at("uid").get<std::string>() == u0);
				CHECK(static_cast<int>(p0.at("team").get<double>()) == 0);
				CHECK(p0.at("left").get<bool>() == false);
				CHECK(p0.at("eliminated").get<bool>() == false); // 0 stocks but did not leave
				CHECK(p1.at("uid").get<std::string>() == u1);
				CHECK(static_cast<int>(p1.at("team").get<double>()) == 0);
				CHECK(p2.at("uid").get<std::string>() == u2);
				CHECK(static_cast<int>(p2.at("team").get<double>()) == 1);
				CHECK(p2.at("left").get<bool>() == true);
				CHECK(p2.at("eliminated").get<bool>() == true); // left after 0 stocks
				CHECK(p3.at("uid").get<std::string>() == u3);
				CHECK(static_cast<int>(p3.at("team").get<double>()) == 1);
				CHECK(p3.at("left").get<bool>() == false);
				CHECK(p3.at("eliminated").get<bool>() == false);
			}

			picojson::object ob;
			CHECK(ParseJsonObj(posts[1].bodyJson, ob));
			CHECK(ob["matchId"].get<std::string>() == "m-9001-aabbccddeeff0011");
			CHECK(static_cast<uint32_t>(ob["gameIndex"].get<double>()) == 2u);
			CHECK(ob.find("winner") == ob.end());
			CHECK(ob["winnerIsOpponent"].get<bool>() == true);
			CHECK(ob.find("players") == ob.end());
			CHECK(ob["characters"].get<picojson::array>().size() == 4u);
		}

		const auto afterRanked = CaptureRankedState(sidecarPath);
		CheckRankedStateUnchanged(beforeRanked, afterRanked);
		ForGloryOnline::CoreBackend::SetPublicCasualReportSinkForTest({});
	}

	void TestExclusionsForRoomsDirectOfflineReplaySpectateAndRanked(const std::filesystem::path& onlineDir)
	{
		const auto sidecarPath = onlineDir / "active-ranked.json";
		const auto beforeRanked = CaptureRankedState(sidecarPath);
		int postCount = 0;
		ForGloryOnline::CoreBackend::SetPublicCasualReportSinkForTest(
			[&](const std::string&, const std::string&, const std::vector<std::pair<std::string, std::string>>&) {
				++postCount;
			});

		// 1. Smash4Online::ShouldReportPublicCasualGameResult gate checks.
		using SM = BrawlOnlineCore::SearchMode;
		// Allowed: public Unranked 1v1 and public 2v2 Doubles on normal valid finish.
		CHECK(Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Unranked, true, 8u, false, false));
		CHECK(Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Twos, true, 8u, false, false));
		// Excluded: Ranked (handled by RankedOnGameResult).
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, true, false, false, true, SM::Ranked, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, true, false, false, true, SM::Unranked, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Ranked, true, 8u, false, false));
		// Excluded: Rooms (inRoomMode, mockRoomActive, Teams, Party).
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, true, false, true, SM::Unranked, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, true, false, true, SM::Twos, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, true, true, SM::Unranked, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Teams, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Party, true, 8u, false, false));
		// Excluded: Direct 1v1 / 2v2.
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Direct, true, 8u, false, false));
		// Excluded: Offline / Training (startNetSession=false or hasActiveHandover=false).
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			false, false, false, false, true, SM::Unranked, true, 8u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, false, SM::Unranked, true, 8u, false, false));
		// Excluded: Replay and Spectate playback.
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Unranked, true, 8u, true, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Twos, true, 8u, false, true));
		// Excluded: No Contest (endReason=9) or invalid winner.
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Unranked, true, 9u, false, false));
		CHECK(!Smash4Online::ShouldReportPublicCasualGameResult(
			true, false, false, false, true, SM::Unranked, false, 8u, false, false));

		// 2. CoreBackend::PublicCasualOnGameResult defense-in-depth mode & completion guards.
		BrawlOnlineCore::ReportedGameResult validRep{};
		validRep.end = 0u;
		validRep.game = 1u;
		validRep.winner = 0u;
		validRep.numPlayers = 2;
		validRep.presentMask = 0x03u;
		validRep.stageId = 1u;

		for (SM disallowed : { SM::Ranked, SM::Direct, SM::Teams, SM::Party })
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "m-55-0123456789abcdef";
			ho.mode = disallowed;
			ho.localSlot = 0;
			ForGloryOnline::CoreBackend::PublicCasualOnGameResult(ho, validRep);
		}

		BrawlOnlineCore::MatchHandover hoUnranked{};
		hoUnranked.matchId = "m-55-0123456789abcdef";
		hoUnranked.mode = SM::Unranked;
		hoUnranked.localSlot = 0;

		// Non-normal completion (Quit=1, Runback=2, Desync=3), cancelled, draw, or out-of-range gameIndex.
		for (uint8_t badEnd : { uint8_t{1u}, uint8_t{2u}, uint8_t{3u} })
		{
			auto r = validRep;
			r.end = badEnd;
			ForGloryOnline::CoreBackend::PublicCasualOnGameResult(hoUnranked, r);
		}
		{
			auto r = validRep;
			r.cancelled = true;
			ForGloryOnline::CoreBackend::PublicCasualOnGameResult(hoUnranked, r);
		}
		{
			auto r = validRep;
			r.winner = 0xFEu;
			ForGloryOnline::CoreBackend::PublicCasualOnGameResult(hoUnranked, r);
		}
		{
			auto r = validRep;
			r.game = ForGloryOnline::CoreBackend::kMaxCasualReportGameIndex + 1u;
			ForGloryOnline::CoreBackend::PublicCasualOnGameResult(hoUnranked, r);
		}

		CHECK(postCount == 0);
		const auto afterRanked = CaptureRankedState(sidecarPath);
		CheckRankedStateUnchanged(beforeRanked, afterRanked);
		ForGloryOnline::CoreBackend::SetPublicCasualReportSinkForTest({});
	}

	void TestSmash4MatchSetupWiring()
	{
#ifdef CEMU_REPO_ROOT_DIR
		const std::filesystem::path setupPath =
			std::filesystem::path(CEMU_REPO_ROOT_DIR) / "src" / "Cafe" / "Online" / "Smash4" / "Smash4MatchSetup.cpp";
		std::ifstream ifs(setupPath, std::ios::binary);
		CHECK(static_cast<bool>(ifs));
		if (ifs)
		{
			std::ostringstream oss;
			oss << ifs.rdbuf();
			const std::string src = oss.str();
			CHECK(src.find("ShouldReportPublicCasualGameResult(") != std::string::npos);
			CHECK(src.find("BrawlOnlineCore::PublicCasualOnGameResult(g_activeHandover,") != std::string::npos);
		}
#endif
	}
} // namespace

int main()
{
	const auto unique = std::to_string(
		std::chrono::steady_clock::now().time_since_epoch().count());
	const auto tempDir = std::filesystem::temp_directory_path() / ("cemu_public_casual_report_test_" + unique);
	std::error_code ec;
	std::filesystem::create_directories(tempDir, ec);

	TestCanonicalPublicMatchIdResolution();
	TestUnranked1v1ReportsAndRankedIsolation(tempDir);
	TestTwosDoublesExplicitPlayersAndFallback(tempDir);
	TestExclusionsForRoomsDirectOfflineReplaySpectateAndRanked(tempDir);
	TestSmash4MatchSetupWiring();

	std::filesystem::remove_all(tempDir, ec);
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuPublicCasualGameReportTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuPublicCasualGameReportTest PASSED\n");
	return 0;
}
