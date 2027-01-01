// Regression test for #611: mid-match frame freezes caused by synchronous
// CoreBackend filesystem I/O (game-status.json, active-ranked.json, IPC polls,
// user.json, quick-chat.json) executing on the PPC game thread under Detail::g_mtx.

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

namespace
{
	int g_failures = 0;

	void CheckImpl(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			++g_failures;
			std::fprintf(stderr, "[FAIL] midmatch_disk_stall_test.cpp:%d: %s\n", line, expr);
		}
	}

#define CHECK(expr) CheckImpl(static_cast<bool>(expr), #expr, __LINE__)

	std::filesystem::path MakeTempDir(const char* suffix)
	{
		const auto base = std::filesystem::temp_directory_path() /
			("forglory_bug611_" + std::string(suffix));
		std::error_code ec;
		std::filesystem::remove_all(base, ec);
		std::filesystem::create_directories(base, ec);
		return base;
	}

	void WriteTextFile(const std::filesystem::path& p, const std::string& body)
	{
		std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
		ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
		ofs.flush();
	}

	std::string ReadTextFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::in | std::ios::binary);
		if (!ifs.is_open())
			return {};
		std::ostringstream ss;
		ss << ifs.rdbuf();
		return ss.str();
	}

	uint64_t ElapsedMs(std::chrono::steady_clock::time_point t0)
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count());
	}

	// 1. Mid-match GetAccountInfo() and QuickChatTick() must NEVER touch user.json / quick-chat.json on disk.
	void TestNoMidMatchUserJsonOrQuickChatStat()
	{
		using namespace ForGloryOnline::CoreBackend;
		const auto tmpDir = MakeTempDir("user_qc");
		WriteTextFile(
			tmpDir / "user.json",
			R"({"uid":"3294c8b6-555f-45d8-8931-0d13916fb22d","displayName":"casa","connectCode":"CASA#397","playKey":"pk-test"})");
		WriteTextFile(
			tmpDir / "quick-chat.json",
			R"(["glhf","runback","gg","nice","wp","fun","ty","clean","mb","oops","lol","wow","brb","lag","last","ggs"])");

		Init(tmpDir.string(), "127.0.0.1", 0, "");
		QuickChatSetOnCss(true);

		const auto accBefore = GetAccountInfo();
		CHECK(accBefore.loggedIn);
		CHECK(accBefore.connectCode == "CASA#397");

		std::string sent;
		const auto qcBefore = QuickChatTick(sent);
		CHECK(qcBefore.messages.size() == 16u && qcBefore.messages[0] == "glhf");

		// Enter an active match (leave CSS, enter MeleeScene + roomScreen=5).
		QuickChatSetOnCss(false);
		SetCurrentSceneName("MeleeScene");
		RoomSetScreen(5u);

		// Mutate/remove both files on disk and wait past both 500ms (quick-chat) and 1000ms (user.json) throttles.
		std::error_code ec;
		std::filesystem::remove(tmpDir / "user.json", ec);
		WriteTextFile(
			tmpDir / "quick-chat.json",
			R"(["MUTATED","runback","gg","nice","wp","fun","ty","clean","mb","oops","lol","wow","brb","lag","last","ggs"])");
		std::this_thread::sleep_for(std::chrono::milliseconds(1050));

		// Mid-match calls MUST use cached RAM state with zero synchronous disk stat/reads.
		const auto accMidMatch = GetAccountInfo();
		CHECK(accMidMatch.loggedIn);
		CHECK(accMidMatch.connectCode == "CASA#397");

		const auto qcMidMatch = QuickChatTick(sent);
		CHECK(qcMidMatch.messages.size() == 16u && qcMidMatch.messages[0] == "glhf");

		// Returning to Online CSS restores normal disk reload cleanly.
		SetCurrentSceneName("CharacterSelectNormalScene");
		RoomSetScreen(2u);
		QuickChatSetOnCss(true);
		std::this_thread::sleep_for(std::chrono::milliseconds(1050));
		const auto accMenu = GetAccountInfo();
		CHECK(!accMenu.loggedIn);
		const auto qcMenu = QuickChatTick(sent);
		CHECK(qcMenu.messages.size() == 16u && qcMenu.messages[0] == "MUTATED");

		Shutdown();
		std::filesystem::remove_all(tmpDir, ec);
	}

	// 2. Simulated 350ms host storage stall on C: during active match:
	//    - Periodic 2.0s GameAliveBeat() game-status.json write MUST NOT block the game thread (< 50ms).
	//    - Concurrent GetRoomSnapshot()/GetAccountInfo()/QuickChatTick() MUST NOT block on Detail::g_mtx (< 50ms).
	//    - RankedOnLiveSimFrame(600) writing active-ranked.json + game-status.json MUST NOT block (< 50ms).
	//    - Both files still land intact on disk once the drive stall clears.
	void TestStalledDiskNeverBlocksMidMatchGameThreadOrMutex()
	{
		using namespace ForGloryOnline::CoreBackend;
		const auto tmpDir = MakeTempDir("stalled_disk");
		WriteTextFile(
			tmpDir / "user.json",
			R"({"uid":"3294c8b6-555f-45d8-8931-0d13916fb22d","displayName":"casa","connectCode":"CASA#397","playKey":"pk-test"})");

		Init(tmpDir.string(), "127.0.0.1", 0, "");
		CHECK(Detail::IsIpcDiskWorkerRunning());

		BrawlOnlineCore::MatchHandover ho{};
		ho.mode = BrawlOnlineCore::SearchMode::Ranked;
		ho.matchId = "m-bug611-stall-1";
		ho.localSlot = 0;
		ForGloryOnline::CoreBackend::RankedOnSessionStart(ho);
		ForGloryOnline::CoreBackend::RankedOnStageSelect();

		// Enter active match cleanly, then arm a 350ms simulated C: storage stall on every atomic write.
		SetCurrentSceneName("MeleeScene");
		RoomSetScreen(5u);
		Detail::FlushIpcDiskWorkerForTest();

		std::atomic<int> hookWrites{ 0 };
		std::atomic<bool> stallEntered{ false };
		std::mutex gateMtx;
		std::condition_variable gateCv;
		bool releaseGate = false;

		Detail::SetAtomicWriteHookForTest([&](const std::filesystem::path& p, std::string_view content) -> bool {
			hookWrites.fetch_add(1, std::memory_order_acq_rel);
			stallEntered.store(true, std::memory_order_release);
			{
				std::unique_lock lk(gateMtx);
				gateCv.wait_for(lk, std::chrono::milliseconds(350), [&]() { return releaseGate; });
			}
			return AtomicWriteFileBytes(p, content);
		});

		// Force the 2.000s periodic heartbeat to be due on the very next GameAliveBeat().
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_lastStatusWriteMs = 0u;
		}

		// GameAliveBeat() MUST return immediately (< 50ms) instead of blocking 350ms on disk!
		const auto tBeat = std::chrono::steady_clock::now();
		GameAliveBeat();
		const uint64_t beatMs = ElapsedMs(tBeat);
		CHECK(beatMs < 50u);

		// Wait until background worker actually enters the simulated 350ms disk stall.
		const auto waitStart = std::chrono::steady_clock::now();
		while (!stallEntered.load(std::memory_order_acquire) && ElapsedMs(waitStart) < 500u)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		CHECK(stallEntered.load(std::memory_order_acquire));

		// While the background worker is stalled on disk, EVERY hot-path call requiring Detail::g_mtx
		// MUST complete immediately (< 50ms), proving Detail::g_mtx is never held across disk I/O!
		const auto tOther = std::chrono::steady_clock::now();
		(void)GetRoomSnapshot();
		(void)GetAccountInfo();
		std::string sent;
		(void)QuickChatTick(sent);
		RankedOnLiveSimFrame(600u);
		const uint64_t otherMs = ElapsedMs(tOther);
		CHECK(otherMs < 50u);

		// Release the simulated disk stall and flush -> both active-ranked.json and game-status.json land cleanly.
		{
			std::lock_guard lk(gateMtx);
			releaseGate = true;
		}
		gateCv.notify_all();
		Detail::FlushIpcDiskWorkerForTest();

		CHECK(hookWrites.load(std::memory_order_acquire) >= 2);
		const std::string sidecar = ReadTextFile(tmpDir / "active-ranked.json");
		const std::string status = ReadTextFile(tmpDir / "game-status.json");
		CHECK(sidecar.find("\"game1Live\":true") != std::string::npos);
		CHECK(status.find("\"rankedGame1Live\":true") != std::string::npos);

		Detail::SetAtomicWriteHookForTest({});
		Shutdown();
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
	}

	// 3. Coalescing + stale-overwrite immunity on InMatch -> Menu transition + sidecar delete immunity.
	void TestCoalescingAndStaleOverwriteImmunity()
	{
		using namespace ForGloryOnline::CoreBackend;
		const auto tmpDir = MakeTempDir("coalesce_stale");
		Init(tmpDir.string(), "127.0.0.1", 0, "");
		SetCurrentSceneName("MeleeScene");
		RoomSetScreen(5u);
		Detail::FlushIpcDiskWorkerForTest();

		std::mutex gateMtx;
		std::condition_variable gateCv;
		bool blockFirstWrite = true;
		std::atomic<bool> firstWriteStarted{ false };
		std::atomic<int> totalWrites{ 0 };

		Detail::SetAtomicWriteHookForTest([&](const std::filesystem::path& p, std::string_view content) -> bool {
			const int n = totalWrites.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (n == 1)
			{
				firstWriteStarted.store(true, std::memory_order_release);
				std::unique_lock lk(gateMtx);
				gateCv.wait_for(lk, std::chrono::milliseconds(500), [&]() { return !blockFirstWrite; });
			}
			return AtomicWriteFileBytes(p, content);
		});

		// Trigger first async write (screen="match") which pauses inside the hook.
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_lastStatusWriteMs = 0u;
		}
		GameAliveBeat();
		const auto t0 = std::chrono::steady_clock::now();
		while (!firstWriteStarted.load(std::memory_order_acquire) && ElapsedMs(t0) < 500u)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		CHECK(firstWriteStarted.load(std::memory_order_acquire));

		// Enqueue 12 rapid updates while write #1 is stalled: all MUST coalesce to 1 latest-wins pending slot.
		for (int i = 0; i < 12; ++i)
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_lastStatusWriteMs = 0u;
			Detail::WriteGameStatusLocked(false);
		}

		// Transition out of match -> Online CSS while write #1 is still finishing:
		// release write #1 on a helper thread so menu sync WriteGameStatusLocked(true) races with it.
		std::thread releaser([&]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			{
				std::lock_guard lk(gateMtx);
				blockFirstWrite = false;
			}
			gateCv.notify_all();
		});

		RoomSetScreen(2u);
		SetCurrentSceneName("CharacterSelectNormalScene");
		releaser.join();
		Detail::FlushIpcDiskWorkerForTest();

		// Coalescing prevented 12 separate disk writes, AND final disk content MUST be online-css (never clobbered by match!).
		CHECK(totalWrites.load(std::memory_order_acquire) <= 3);
		const std::string finalStatus = ReadTextFile(tmpDir / "game-status.json");
		CHECK(finalStatus.find("\"screen\":\"online-css\"") != std::string::npos);
		CHECK(finalStatus.find("\"scene\":\"CharacterSelectNormalScene\"") != std::string::npos);

		Detail::SetAtomicWriteHookForTest({});
		Shutdown();
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
	}

	// 4. Mid-match live IPC files (input-delay.json, music-off.json) are still delivered off-thread
	//    via IpcDiskWorker without synchronous game-thread filesystem polling.
	void TestMidMatchOffThreadIpcDelivery()
	{
		using namespace ForGloryOnline::CoreBackend;
		const auto tmpDir = MakeTempDir("midmatch_ipc");
		Init(tmpDir.string(), "127.0.0.1", 0, "");

		static std::atomic<int> s_musicHits{ 0 };
		static std::atomic<bool> s_musicVal{ false };
		s_musicHits.store(0, std::memory_order_relaxed);
		s_musicVal.store(false, std::memory_order_relaxed);
		SetMuteMusicChangedCallback([](bool off) noexcept {
			s_musicVal.store(off, std::memory_order_release);
			s_musicHits.fetch_add(1, std::memory_order_acq_rel);
		});

		ConfigureDelayPolicy(ForGloryOnline::DelayPolicyConfig{
			ForGloryOnline::DelayMode::Fixed, ForGloryOnline::AutoDelayProfile::Normal, 2 });
		SetCurrentSceneName("MeleeScene");
		RoomSetScreen(5u);

		// Write both input-delay.json and music-off.json during the active match.
		WriteTextFile(tmpDir / "input-delay.json", R"({"version":1,"id":"req-mid-1","inputDelay":4})");
		WriteTextFile(tmpDir / "music-off.json", R"({"version":1,"id":"req-mus-1","musicOff":true})");

		// Pump GameAliveBeat() at 60 Hz cadence until off-thread worker delivers both payloads (<= 1s).
		const auto t0 = std::chrono::steady_clock::now();
		while (ElapsedMs(t0) < 1000u)
		{
			GameAliveBeat();
			if (GetDelayPolicy().fixedFrames == 4 && s_musicHits.load(std::memory_order_acquire) >= 1)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		}

		CHECK(GetDelayPolicy().mode == ForGloryOnline::DelayMode::Fixed);
		CHECK(GetDelayPolicy().fixedFrames == 4);
		CHECK(s_musicHits.load(std::memory_order_acquire) == 1);
		CHECK(s_musicVal.load(std::memory_order_acquire) == true);

		SetMuteMusicChangedCallback(nullptr);
		Shutdown();
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
	}
}

int main()
{
	TestNoMidMatchUserJsonOrQuickChatStat();
	TestStalledDiskNeverBlocksMidMatchGameThreadOrMutex();
	TestCoalescingAndStaleOverwriteImmunity();
	TestMidMatchOffThreadIpcDelivery();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "midmatch_disk_stall_test: %d FAILURE(S)\n", g_failures);
		return 1;
	}
	std::printf("midmatch_disk_stall_test: ALL PASS\n");
	return 0;
}
