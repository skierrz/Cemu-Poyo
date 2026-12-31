// Headless regression & lifecycle suite for Layer 1 active-ranked.json sidecar
// and game-status.json mirrored Ranked fields across every Ranked transition:
//   - RankedOnSessionStart() writes atomic active-ranked.json (beforeStageSelect=true, game1Live=false, gamesCompleted=0)
//   - RankedOnStageSelect() flips beforeStageSelect=false while keeping game1Live=false
//   - RankedOnLiveSimFrame(599) does NOT set game1Live; RankedOnLiveSimFrame(600) flips game1Live=true
//   - RankedOnGameResult() (1-0 mid-set) updates gamesCompleted=1 and keeps sidecar present
//   - RankedOnGameResult() (2-0 set decided) unlinks active-ranked.json immediately
//   - RankedOnPingDeclined(), RankedOnPeerGone(), RankedOnCleanup(), and Shutdown() all unlink immediately

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"

#include <picojson.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] ranked_active_sidecar_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(expr) Check((expr), #expr, __LINE__)

	int CurrentPid()
	{
#if defined(_WIN32)
		return ::_getpid();
#else
		return static_cast<int>(::getpid());
#endif
	}

	bool ReadJsonObject(const std::filesystem::path& p, picojson::object& out)
	{
		out.clear();
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return false;
		std::ostringstream oss;
		oss << ifs.rdbuf();
		picojson::value v;
		if (!picojson::parse(v, oss.str()).empty() || !v.is<picojson::object>())
			return false;
		out = v.get<picojson::object>();
		return true;
	}

	void WriteUserJson(const std::filesystem::path& onlineDir, const std::string& uid)
	{
		std::filesystem::create_directories(onlineDir);
		std::ofstream ofs(onlineDir / "user.json", std::ios::binary | std::ios::trunc);
		ofs << "{\"uid\":\"" << uid << "\",\"displayName\":\"TestPlayer\",\"connectCode\":\"TEST#101\",\"playKey\":\"test-key\"}";
	}

	BrawlOnlineCore::MatchHandover MakeHandover(const std::string& matchId)
	{
		BrawlOnlineCore::MatchHandover ho{};
		ho.mode = BrawlOnlineCore::SearchMode::Ranked;
		ho.matchId = matchId;
		ho.localSlot = 0;
		return ho;
	}

	void TestFullBo3SidecarLifecycleAndThreshold(const std::filesystem::path& onlineDir)
	{
		const auto sidecarPath = onlineDir / "active-ranked.json";
		const auto statusPath = onlineDir / "game-status.json";
		const std::string uid = "11111111-2222-3333-4444-555555555555";
		WriteUserJson(onlineDir, uid);

		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::g_mmHost = "127.0.0.1";
			ForGloryOnline::CoreBackend::Detail::g_onlineDir = onlineDir;
			ForGloryOnline::CoreBackend::Detail::g_initialized = true;
			ForGloryOnline::CoreBackend::Detail::ParseUserJsonFileLocked(true);
		}

		// 1. Session start creates atomic active-ranked.json with pre-stage & pre-game1 flags.
		ForGloryOnline::CoreBackend::RankedOnSessionStart(MakeHandover("m-test-bo3-1"));
		CHECK(std::filesystem::exists(sidecarPath));
		picojson::object sc;
		CHECK(ReadJsonObject(sidecarPath, sc));
		CHECK(static_cast<int>(sc["version"].get<double>()) == 1);
		CHECK(static_cast<int>(sc["pid"].get<double>()) == CurrentPid());
		CHECK(sc["matchId"].get<std::string>() == "m-test-bo3-1");
		CHECK(sc["uid"].get<std::string>() == uid);
		CHECK(sc["beforeStageSelect"].get<bool>() == true);
		CHECK(sc["game1Live"].get<bool>() == false);
		CHECK(static_cast<int>(sc["gamesCompleted"].get<double>()) == 0);
		CHECK(sc["startedAtMs"].get<double>() > 0.0);
		CHECK(sc["updatedAtMs"].get<double>() >= sc["startedAtMs"].get<double>());

		// Mirrored fields in game-status.json.
		picojson::object gs;
		CHECK(ReadJsonObject(statusPath, gs));
		CHECK(gs["rankedMatchId"].get<std::string>() == "m-test-bo3-1");
		CHECK(gs["rankedBeforeStageSelect"].get<bool>() == true);
		CHECK(gs["rankedGame1Live"].get<bool>() == false);
		CHECK(static_cast<int>(gs["rankedGamesCompleted"].get<double>()) == 0);

		// 2. Stage select flips beforeStageSelect=false while keeping game1Live=false.
		ForGloryOnline::CoreBackend::RankedOnStageSelect();
		CHECK(ReadJsonObject(sidecarPath, sc));
		CHECK(sc["beforeStageSelect"].get<bool>() == false);
		CHECK(sc["game1Live"].get<bool>() == false);
		CHECK(static_cast<int>(sc["gamesCompleted"].get<double>()) == 0);

		// 3. Frame 599 is strictly below the 600-frame (10s) Game 1 live threshold.
		ForGloryOnline::CoreBackend::RankedOnLiveSimFrame(599u);
		CHECK(ReadJsonObject(sidecarPath, sc));
		CHECK(sc["game1Live"].get<bool>() == false);

		// 4. Frame 600 flips game1Live=true immediately.
		ForGloryOnline::CoreBackend::RankedOnLiveSimFrame(600u);
		CHECK(ReadJsonObject(sidecarPath, sc));
		CHECK(sc["beforeStageSelect"].get<bool>() == false);
		CHECK(sc["game1Live"].get<bool>() == true);
		CHECK(static_cast<int>(sc["gamesCompleted"].get<double>()) == 0);

		// 5. Game 1 result (1-0) increments gamesCompleted=1 and keeps sidecar present for Game 2.
		BrawlOnlineCore::ReportedGameResult g1{};
		g1.end = 0u;
		g1.game = 1u;
		g1.winner = 0u;
		g1.numPlayers = 2u;
		g1.presentMask = 0x03u;
		ForGloryOnline::CoreBackend::RankedOnGameResult(g1);
		CHECK(std::filesystem::exists(sidecarPath));
		CHECK(ReadJsonObject(sidecarPath, sc));
		CHECK(sc["game1Live"].get<bool>() == true);
		CHECK(static_cast<int>(sc["gamesCompleted"].get<double>()) == 1);

		// 6. Game 2 result (2-0) decides Bo3 set -> immediately unlinks active-ranked.json.
		BrawlOnlineCore::ReportedGameResult g2 = g1;
		g2.game = 2u;
		ForGloryOnline::CoreBackend::RankedOnGameResult(g2);
		CHECK(!std::filesystem::exists(sidecarPath));
	}

	void TestUnlinkOnAbortAndShutdownPaths(const std::filesystem::path& onlineDir)
	{
		const auto sidecarPath = onlineDir / "active-ranked.json";

		// Ping declined unlinks immediately.
		ForGloryOnline::CoreBackend::RankedOnSessionStart(MakeHandover("m-test-ping-1"));
		CHECK(std::filesystem::exists(sidecarPath));
		ForGloryOnline::CoreBackend::RankedOnPingDeclined();
		CHECK(!std::filesystem::exists(sidecarPath));

		// Peer gone unlinks immediately.
		ForGloryOnline::CoreBackend::RankedOnSessionStart(MakeHandover("m-test-peer-1"));
		CHECK(std::filesystem::exists(sidecarPath));
		ForGloryOnline::CoreBackend::RankedOnPeerGone(true);
		CHECK(!std::filesystem::exists(sidecarPath));

		// Local cleanup unlinks immediately.
		ForGloryOnline::CoreBackend::RankedOnSessionStart(MakeHandover("m-test-cleanup-1"));
		CHECK(std::filesystem::exists(sidecarPath));
		ForGloryOnline::CoreBackend::RankedOnCleanup();
		CHECK(!std::filesystem::exists(sidecarPath));

		// Clean Shutdown() unlinks immediately (even if active set was unfinished).
		ForGloryOnline::CoreBackend::RankedOnSessionStart(MakeHandover("m-test-shutdown-1"));
		CHECK(std::filesystem::exists(sidecarPath));
		ForGloryOnline::CoreBackend::Shutdown();
		CHECK(!std::filesystem::exists(sidecarPath));
	}
} // namespace

int main()
{
	const auto unique = std::to_string(
		std::chrono::steady_clock::now().time_since_epoch().count());
	const auto tempDir = std::filesystem::temp_directory_path() / ("cemu_ranked_sidecar_test_" + unique);
	std::error_code ec;
	std::filesystem::create_directories(tempDir, ec);

	TestFullBo3SidecarLifecycleAndThreshold(tempDir);
	TestUnlinkOnAbortAndShutdownPaths(tempDir);

	std::filesystem::remove_all(tempDir, ec);
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuRankedActiveSidecarTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuRankedActiveSidecarTest PASSED\n");
	return 0;
}
