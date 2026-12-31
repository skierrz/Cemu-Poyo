// Red-before-fix / green-after-fix regression tests for:
//   #445: Early startup close (WM_CLOSE during [Startup] LaunchTitle before coreinit::RPLMapped)
//         crashing in OSAlarm_Shutdown -> __OSLockSchedulerSlow (0xc0000005 WRITE at 0x24)
//         and detached _LaunchTitleThread racing CafeSystem::ShutdownTitle().
//   #446: Closing General Settings during direct game launch crashing in
//         MainWindow::OpenSettings -> m_game_list->ReloadGameEntries() on null m_game_list,
//         plus sibling unguarded m_game_list / m_info_bar accesses in MainWindow.cpp.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Cafe/OS/libs/coreinit/coreinit_SchedulerLock.h"

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] early_shutdown_and_settings_regression_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define ES_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadWholeFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return {};
		std::ostringstream oss;
		oss << ifs.rdbuf();
		return oss.str();
	}

	std::string ExtractFunctionBody(const std::string& src, const std::string& signatureNeedle)
	{
		const size_t sigPos = src.find(signatureNeedle);
		if (sigPos == std::string::npos)
			return {};
		const size_t openPos = src.find('{', sigPos);
		if (openPos == std::string::npos)
			return {};
		int depth = 0;
		for (size_t i = openPos; i < src.size(); ++i)
		{
			if (src[i] == '{')
				++depth;
			else if (src[i] == '}')
			{
				--depth;
				if (depth == 0)
					return src.substr(openPos, i - openPos + 1);
			}
		}
		return {};
	}

	void TestSchedulerLockPreInitRuntime()
	{
		// 1. Fresh SchedulerLock starts uninitialized (before coreinit::RPLMapped).
		coreinit::SchedulerLock lockA;
		ES_CHECK(!lockA.IsInitialized());

		// 2. Locking before Initialize() must lazy-initialize safely instead of crashing
		//    with 0xc0000005 WRITE at 0x24 on an uninitialized Windows CRITICAL_SECTION.
		lockA.Lock();
		ES_CHECK(lockA.IsInitialized());
		lockA.Unlock();

		// 3. TryLock before Initialize() must also lazy-initialize safely.
		coreinit::SchedulerLock lockB;
		ES_CHECK(!lockB.IsInitialized());
		const bool acquired = lockB.TryLock();
		ES_CHECK(acquired);
		ES_CHECK(lockB.IsInitialized());
		if (acquired)
			lockB.Unlock();

		// 4. Repeated Initialize() calls (simulating title relaunch) must be idempotent.
		lockB.Initialize();
		lockB.Initialize();
		lockB.Lock();
		lockB.Unlock();

		// 5. Concurrent multi-thread Lock/Unlock race before Initialize() must never crash
		//    or corrupt the shared counter.
		coreinit::SchedulerLock lockC;
		std::atomic<int> sharedCounter{ 0 };
		std::vector<std::thread> threads;
		for (int t = 0; t < 4; ++t)
		{
			threads.emplace_back([&]() {
				for (int i = 0; i < 500; ++i)
				{
					lockC.Lock();
					sharedCounter.fetch_add(1, std::memory_order_relaxed);
					lockC.Unlock();
				}
			});
		}
		for (auto& th : threads)
			th.join();
		ES_CHECK(lockC.IsInitialized());
		ES_CHECK(sharedCounter.load() == 2000);
	}

	void TestEarlyShutdownSourceInvariants(const std::filesystem::path& repoRoot)
	{
		// #445A: coreinit_Scheduler.cpp must use SchedulerLock (lazy call_once init) and expose IsSchedulerLockInitialized.
		const std::string schedSrc = ReadWholeFile(repoRoot / "src/Cafe/OS/libs/coreinit/coreinit_Scheduler.cpp");
		ES_CHECK(!schedSrc.empty());
		ES_CHECK(schedSrc.find("coreinit_SchedulerLock.h") != std::string::npos);
		ES_CHECK(schedSrc.find("IsSchedulerLockInitialized") != std::string::npos);

		// #445B: OSAlarm_Shutdown() and __OSDeleteAllActivePPCThreads() must short-circuit when
		// scheduler lock has never been initialized (early close before coreinit::RPLMapped).
		const std::string alarmSrc = ReadWholeFile(repoRoot / "src/Cafe/OS/libs/coreinit/coreinit_Alarm.cpp");
		const std::string alarmShutdown = ExtractFunctionBody(alarmSrc, "void OSAlarm_Shutdown()");
		ES_CHECK(!alarmShutdown.empty());
		const size_t alarmGuardPos = alarmShutdown.find("IsSchedulerLockInitialized");
		const size_t alarmLockPos = alarmShutdown.find("__OSLockScheduler");
		ES_CHECK(alarmGuardPos != std::string::npos && alarmLockPos != std::string::npos && alarmGuardPos < alarmLockPos);

		const std::string threadSrc = ReadWholeFile(repoRoot / "src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp");
		const std::string delThreads = ExtractFunctionBody(threadSrc, "void __OSDeleteAllActivePPCThreads()");
		ES_CHECK(!delThreads.empty());
		const size_t delGuardPos = delThreads.find("IsSchedulerLockInitialized");
		const size_t delLockPos = delThreads.find("__OSLockScheduler");
		ES_CHECK(delGuardPos != std::string::npos && delLockPos != std::string::npos && delGuardPos < delLockPos);

		// #445C: CafeSystem::LaunchForegroundTitle must NOT detach _LaunchTitleThread; ShutdownTitle
		// must cancel & join the launch thread before tearing down subsystems, and cemu_initForGame
		// must exit the GPU init spin loop if shutdown was requested.
		const std::string cafeSrc = ReadWholeFile(repoRoot / "src/Cafe/CafeSystem.cpp");
		const std::string launchFn = ExtractFunctionBody(cafeSrc, "void LaunchForegroundTitle()");
		const std::string shutdownFn = ExtractFunctionBody(cafeSrc, "void ShutdownTitle()");
		const std::string initGameFn = ExtractFunctionBody(cafeSrc, "void cemu_initForGame()");
		ES_CHECK(!launchFn.empty());
		ES_CHECK(!shutdownFn.empty());
		ES_CHECK(!initGameFn.empty());
		ES_CHECK(launchFn.find(".detach()") == std::string::npos);
		const size_t joinPos = shutdownFn.find("JoinLaunchTitleThread");
		const size_t schedEndPos = shutdownFn.find("OSSchedulerEnd");
		ES_CHECK(joinPos != std::string::npos && schedEndPos != std::string::npos && joinPos < schedEndPos);
		ES_CHECK(initGameFn.find("IsLaunchShutdownRequested") != std::string::npos);
	}

	void TestMainWindowNullGameListInvariants(const std::filesystem::path& repoRoot)
	{
		// #446: Direct game launch (-g / -t) sets m_game_list = nullptr and m_info_bar = nullptr.
		// Verify OpenSettings, OnGameListBeginUpdate, OnGameListEndUpdate, and OnRequestGameListRefresh
		// all null-guard m_game_list and m_info_bar cleanly.
		const std::string mwSrc = ReadWholeFile(repoRoot / "src/gui/wxgui/MainWindow.cpp");
		ES_CHECK(!mwSrc.empty());

		const std::string openSettings = ExtractFunctionBody(mwSrc, "void MainWindow::OpenSettings()");
		ES_CHECK(!openSettings.empty());
		const size_t pathsPos = openSettings.find("if (paths_modified)");
		const size_t reloadPos = openSettings.find("m_game_list->ReloadGameEntries()");
		ES_CHECK(pathsPos != std::string::npos && reloadPos != std::string::npos);
		const std::string pathsBlock = openSettings.substr(pathsPos, reloadPos - pathsPos + 40);
		ES_CHECK(pathsBlock.find("if (m_game_list)") != std::string::npos ||
		         pathsBlock.find("if(m_game_list)") != std::string::npos);

		const std::string beginUpd = ExtractFunctionBody(mwSrc, "void MainWindow::OnGameListBeginUpdate(");
		ES_CHECK(!beginUpd.empty());
		ES_CHECK(beginUpd.find("m_game_list &&") != std::string::npos);
		ES_CHECK(beginUpd.find("m_info_bar") != std::string::npos);
		ES_CHECK(beginUpd.find("&& m_info_bar") != std::string::npos || beginUpd.find("if (m_info_bar)") != std::string::npos);

		const std::string endUpd = ExtractFunctionBody(mwSrc, "void MainWindow::OnGameListEndUpdate(");
		ES_CHECK(!endUpd.empty());
		ES_CHECK(endUpd.find("if (m_info_bar)") != std::string::npos || endUpd.find("if(m_info_bar)") != std::string::npos);

		const std::string reqRefresh = ExtractFunctionBody(mwSrc, "void MainWindow::OnRequestGameListRefresh(");
		ES_CHECK(!reqRefresh.empty());
		ES_CHECK(reqRefresh.find("if (m_game_list)") != std::string::npos || reqRefresh.find("if(m_game_list)") != std::string::npos);
	}
}

int main()
{
	const std::filesystem::path repoRoot(CEMU_REPO_ROOT_DIR);
	TestSchedulerLockPreInitRuntime();
	TestEarlyShutdownSourceInvariants(repoRoot);
	TestMainWindowNullGameListInvariants(repoRoot);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "early_shutdown_and_settings_regression_test: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("early_shutdown_and_settings_regression_test: ALL PASSED\n");
	return 0;
}
