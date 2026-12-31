// Regression tests for CafeTitleList cold-cache mandatory scan synchronization (#334).
// Compiles src/Cafe/TitleList/TitleList.cpp directly against deterministic filesystem
// fixtures and controlled TitleInfo scan timing so races are reproduced deterministically.

#include "Cafe/TitleList/TitleList.h"
#include "Cafe/TitleList/ParsedMetaXml.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, const char* msg, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, line, msg, expr);
			++g_failures;
		}
	}

#define CHECK(cond, msg) Check((cond), #cond, (msg), __LINE__)

	struct FakeTitleSpec
	{
		TitleId titleId{ 0 };
		uint16 version{ 0 };
		std::string name;
		int delayMs{ 0 };
		bool throwOnConstruct{ false };
		bool waitForGate{ false };
	};

	std::mutex g_stubMutex;
	std::unordered_map<std::string, FakeTitleSpec> g_titleSpecsByDirName;

	// Gate used to deterministically pause RefreshWorkerThread mid-scan.
	std::mutex g_gateMutex;
	std::condition_variable g_gateCV;
	bool g_gateWorkerEntered{ false };
	bool g_gateRelease{ true };

	void ResetStubs()
	{
		{
			std::unique_lock lock(g_stubMutex);
			g_titleSpecsByDirName.clear();
		}
		{
			std::unique_lock lock(g_gateMutex);
			g_gateWorkerEntered = false;
			g_gateRelease = true;
		}
	}

	void ArmScanGate()
	{
		std::unique_lock lock(g_gateMutex);
		g_gateWorkerEntered = false;
		g_gateRelease = false;
	}

	bool WaitForWorkerToReachGate(int timeoutMs)
	{
		std::unique_lock lock(g_gateMutex);
		return g_gateCV.wait_for(lock, std::chrono::milliseconds(timeoutMs), [] {
			return g_gateWorkerEntered;
		});
	}

	void ReleaseScanGate()
	{
		{
			std::unique_lock lock(g_gateMutex);
			g_gateRelease = true;
		}
		g_gateCV.notify_all();
	}

	void RegisterFakeTitle(const std::string& dirName, FakeTitleSpec spec)
	{
		std::unique_lock lock(g_stubMutex);
		g_titleSpecsByDirName[dirName] = std::move(spec);
	}

	void CreateTitleSkeleton(const fs::path& dir)
	{
		std::error_code ec;
		fs::create_directories(dir / "code", ec);
		fs::create_directories(dir / "content", ec);
		fs::create_directories(dir / "meta", ec);
	}

	uint64_t HashPathKey(const fs::path& path)
	{
		std::error_code ec;
		fs::path canonical = fs::weakly_canonical(path, ec);
		const std::string s = ec ? path.generic_string() : canonical.generic_string();
		return static_cast<uint64_t>(std::hash<std::string>{}(s)) | 1ull;
	}
}

// Minimal host/logging stubs required by TitleList.cpp and CemuCommon in this headless test binary.
uint64 s_loggingFlagMask = 0;
bool cemuLog_log(LogType, std::string_view) { return false; }
void SetThreadName(const char*) {}
std::string_view& ltrim(std::string_view& s, const std::string& chars)
{
	const auto pos = s.find_first_not_of(chars);
	s = (pos == std::string_view::npos) ? std::string_view{} : s.substr(pos);
	return s;
}

// Minimal TitleInfo stubs to exercise the real CafeTitleList implementation headlessly.
TitleInfo::TitleInfo(const fs::path& path)
{
	m_fullPath = path;
	m_titleFormat = TitleDataFormat::HOST_FS;
	m_uid = HashPathKey(path);

	FakeTitleSpec spec{};
	bool found = false;
	{
		std::unique_lock lock(g_stubMutex);
		const std::string dirName = path.filename().string();
		auto it = g_titleSpecsByDirName.find(dirName);
		if (it != g_titleSpecsByDirName.end())
		{
			spec = it->second;
			found = true;
		}
	}
	if (!found)
	{
		m_isValid = false;
		return;
	}

	if (spec.waitForGate)
	{
		std::unique_lock lock(g_gateMutex);
		g_gateWorkerEntered = true;
		g_gateCV.notify_all();
		g_gateCV.wait(lock, [] { return g_gateRelease; });
	}
	if (spec.delayMs > 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(spec.delayMs));
	if (spec.throwOnConstruct)
		throw std::runtime_error("simulated scan I/O error");

	m_parsedAppXml = new ParsedAppXml{};
	m_parsedAppXml->title_id = spec.titleId;
	m_parsedAppXml->title_version = spec.version;
	m_parsedAppXml->app_type = 0x80000000u;
	m_parsedAppXml->group_id = 0x10144Fu;
	m_parsedAppXml->sdk_version = 21213u;

	m_parsedMetaXml = nullptr;
	m_parsedCosXml = new ParsedCosXml{};
	m_hasParsedXmlFiles = true;
	m_isValid = true;
}

TitleInfo::TitleInfo(const fs::path& path, std::string_view subPath)
{
	m_fullPath = path;
	m_subPath = std::string(subPath);
	m_isValid = false;
}

TitleInfo::TitleInfo(const CachedInfo& cachedInfo)
{
	m_fullPath = cachedInfo.path;
	m_subPath = cachedInfo.subPath;
	m_titleFormat = cachedInfo.titleDataFormat;
	m_uid = HashPathKey(cachedInfo.path);
	m_cachedInfo = new CachedInfo(cachedInfo);
	m_isValid = (cachedInfo.titleId != 0);
}

TitleInfo::~TitleInfo()
{
	delete m_parsedMetaXml;
	delete m_parsedAppXml;
	delete m_parsedCosXml;
	delete m_cachedInfo;
}

TitleInfo::CachedInfo TitleInfo::MakeCacheEntry()
{
	if (m_cachedInfo)
		return *m_cachedInfo;
	CachedInfo info{};
	info.titleDataFormat = m_titleFormat;
	info.path = m_fullPath;
	info.subPath = m_subPath;
	info.titleId = GetAppTitleId();
	info.titleVersion = GetAppTitleVersion();
	info.sdkVersion = GetAppSDKVersion();
	info.titleName = GetMetaTitleName();
	info.region = GetMetaRegion();
	info.group_id = GetAppGroup();
	info.app_type = GetAppType();
	return info;
}

bool TitleInfo::IsValid() const { return m_isValid; }
uint64 TitleInfo::GetUID() { return m_uid; }
fs::path TitleInfo::GetPath() const { return m_fullPath; }
void TitleInfo::UnmountAll() {}
bool TitleInfo::ParseXmlInfo() { return m_isValid; }

TitleId TitleInfo::GetAppTitleId() const
{
	if (m_cachedInfo) return m_cachedInfo->titleId;
	return m_parsedAppXml ? m_parsedAppXml->title_id : 0;
}

uint16 TitleInfo::GetAppTitleVersion() const
{
	if (m_cachedInfo) return m_cachedInfo->titleVersion;
	return m_parsedAppXml ? m_parsedAppXml->title_version : 0;
}

uint32 TitleInfo::GetAppSDKVersion() const
{
	if (m_cachedInfo) return m_cachedInfo->sdkVersion;
	return m_parsedAppXml ? m_parsedAppXml->sdk_version : 0;
}

uint32 TitleInfo::GetAppGroup() const
{
	if (m_cachedInfo) return m_cachedInfo->group_id;
	return m_parsedAppXml ? m_parsedAppXml->group_id : 0;
}

uint32 TitleInfo::GetAppType() const
{
	if (m_cachedInfo) return m_cachedInfo->app_type;
	return m_parsedAppXml ? m_parsedAppXml->app_type : 0;
}

std::string TitleInfo::GetMetaTitleName() const
{
	if (m_cachedInfo) return m_cachedInfo->titleName;
	return "Super Smash Bros. for Wii U";
}

CafeConsoleRegion TitleInfo::GetMetaRegion() const
{
	if (m_cachedInfo) return m_cachedInfo->region;
	return CafeConsoleRegion::USA;
}

bool TitleInfo::ParseWuaTitleFolderName(std::string_view, TitleId&, uint16&)
{
	return false;
}

namespace
{
	constexpr TitleId kSmash4BaseId = 0x0005000010144F00ull;
	constexpr TitleId kSmash4UpdateId = 0x0005000E10144F00ull;
	constexpr TitleId kSmash4DlcId = 0x0005000C10144F00ull;

	// Case 1: Cold-cache race repro (exact Bug #334).
	// Missing title_list_cache.xml -> Refresh() -> WaitForMandatoryScan() must block until
	// RefreshWorkerThread finishes scanning and publishes Base + Update v304 + DLC.
	fs::path TestCase1_ColdCacheWaitsForUpdateAndDlc(const fs::path& rootDir)
	{
		CafeTitleList::Shutdown();
		ResetStubs();
		const fs::path cacheFile = rootDir / "title_list_cache.xml";
		std::error_code ec;
		fs::remove(cacheFile, ec);

		const fs::path gamesDir = rootDir / "games";
		CreateTitleSkeleton(gamesDir / "smash4_base");
		CreateTitleSkeleton(gamesDir / "smash4_update_v304");
		CreateTitleSkeleton(gamesDir / "smash4_dlc");

		ArmScanGate();
		RegisterFakeTitle("smash4_base", FakeTitleSpec{ kSmash4BaseId, 16, "Super Smash Bros. for Wii U", 0, false, false });
		RegisterFakeTitle("smash4_update_v304", FakeTitleSpec{ kSmash4UpdateId, 304, "Super Smash Bros. for Wii U", 40, false, true });
		RegisterFakeTitle("smash4_dlc", FakeTitleSpec{ kSmash4DlcId, 128, "Super Smash Bros. for Wii U", 0, false, false });

		CafeTitleList::Initialize(cacheFile);
		CafeTitleList::AddScanPath(gamesDir);
		CafeTitleList::Refresh();

		CHECK(WaitForWorkerToReachGate(3000), "Worker thread must reach Update scan gate");

		std::atomic<bool> waiterReturned{ false };
		std::thread waiter([&] {
			CafeTitleList::WaitForMandatoryScan();
			waiterReturned.store(true, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		CHECK(!waiterReturned.load(std::memory_order_acquire),
			"WaitForMandatoryScan must NOT return while cold-cache worker scan is still running (#334)");

		ReleaseScanGate();
		waiter.join();
		CHECK(waiterReturned.load(std::memory_order_acquire), "WaitForMandatoryScan must wake once scan finishes");

		GameInfo2 info = CafeTitleList::GetGameInfo(kSmash4BaseId);
		CHECK(info.IsValid(), "Cold-cache WaitForMandatoryScan must populate base title");
		CHECK(info.HasUpdate(), "Cold-cache WaitForMandatoryScan must wait for Update v304 before returning (#334)");
		CHECK(info.GetVersion() == 304, "Cold-cache GetGameInfo must see Update v304, not Base v16 (#334)");
		CHECK(info.HasAOC(), "Cold-cache WaitForMandatoryScan must wait for DLC/AOC before returning (#334)");

		// Wait for StoreCacheFile() to finish so Case 4 can reuse the persisted cache XML.
		for (int i = 0; i < 200 && CafeTitleList::IsScanning(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		CHECK(fs::exists(cacheFile, ec), "Cold-cache scan should persist title_list_cache.xml");

		CafeTitleList::Shutdown();
		return cacheFile;
	}

	// Case 2: Concurrent Refresh() mid-mandatory-scan must not lose the second pass.
	void TestCase2_ConcurrentRefreshDuringMandatoryScan(const fs::path& rootDir)
	{
		CafeTitleList::Shutdown();
		ResetStubs();
		const fs::path cacheFile = rootDir / "title_list_cache.xml";
		std::error_code ec;
		fs::remove(cacheFile, ec);

		const fs::path path1 = rootDir / "path1";
		const fs::path path2 = rootDir / "path2";
		CreateTitleSkeleton(path1 / "smash4_base_only");
		CreateTitleSkeleton(path2 / "smash4_update_late");

		ArmScanGate();
		RegisterFakeTitle("smash4_base_only", FakeTitleSpec{ kSmash4BaseId, 16, "Super Smash Bros. for Wii U", 0, false, true });
		RegisterFakeTitle("smash4_update_late", FakeTitleSpec{ kSmash4UpdateId, 304, "Super Smash Bros. for Wii U", 20, false, false });

		CafeTitleList::Initialize(cacheFile);
		CafeTitleList::AddScanPath(path1);
		CafeTitleList::Refresh();

		CHECK(WaitForWorkerToReachGate(3000), "Pass 1 worker must reach base gate");

		// Add path2 and request another refresh while pass 1 is still active.
		CafeTitleList::AddScanPath(path2);
		CafeTitleList::Refresh();

		std::thread releaser([] {
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			ReleaseScanGate();
		});
		CafeTitleList::WaitForMandatoryScan();
		releaser.join();

		GameInfo2 info = CafeTitleList::GetGameInfo(kSmash4BaseId);
		CHECK(info.IsValid() && info.HasUpdate() && info.GetVersion() == 304,
			"WaitForMandatoryScan must wait for queued second Refresh() pass before clearing mandatory scan");

		CafeTitleList::Shutdown();
	}

	// Case 3: Calling WaitForMandatoryScan() on cold cache WITHOUT calling Refresh() first must never deadlock.
	void TestCase3_WaitWithoutPriorRefreshAutoStartsScan(const fs::path& rootDir)
	{
		CafeTitleList::Shutdown();
		ResetStubs();
		const fs::path cacheFile = rootDir / "title_list_cache.xml";
		std::error_code ec;
		fs::remove(cacheFile, ec);

		const fs::path gamesDir = rootDir / "games";
		CreateTitleSkeleton(gamesDir / "smash4_base_auto");
		CreateTitleSkeleton(gamesDir / "smash4_update_auto");

		RegisterFakeTitle("smash4_base_auto", FakeTitleSpec{ kSmash4BaseId, 16, "Super Smash Bros. for Wii U", 0, false, false });
		RegisterFakeTitle("smash4_update_auto", FakeTitleSpec{ kSmash4UpdateId, 304, "Super Smash Bros. for Wii U", 30, false, false });

		CafeTitleList::Initialize(cacheFile);
		CafeTitleList::AddScanPath(gamesDir);
		// Intentionally omit CafeTitleList::Refresh()!

		CafeTitleList::WaitForMandatoryScan();
		GameInfo2 info = CafeTitleList::GetGameInfo(kSmash4BaseId);
		CHECK(info.IsValid() && info.HasUpdate() && info.GetVersion() == 304,
			"WaitForMandatoryScan without prior Refresh() must start scan and populate Base + Update v304");

		CafeTitleList::Shutdown();
	}

	// Case 4: Warm boot with valid title_list_cache.xml must stay 100% wait-free even while background Refresh() is blocked.
	void TestCase4_WarmCacheIsWaitFree(const fs::path& existingCacheFile, const fs::path& rootDir)
	{
		CafeTitleList::Shutdown();
		ResetStubs();

		const fs::path slowDir = rootDir / "slow_games";
		CreateTitleSkeleton(slowDir / "slow_title");
		ArmScanGate();
		RegisterFakeTitle("slow_title", FakeTitleSpec{ kSmash4BaseId, 16, "Super Smash Bros. for Wii U", 0, false, true });

		CafeTitleList::Initialize(existingCacheFile);
		CafeTitleList::AddScanPath(slowDir);
		CafeTitleList::Refresh();

		CHECK(WaitForWorkerToReachGate(3000), "Background refresh worker must reach gate on warm boot");

		const auto t0 = std::chrono::steady_clock::now();
		CafeTitleList::WaitForMandatoryScan();
		const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count();

		CHECK(elapsedMs < 50, "Warm-cache WaitForMandatoryScan must return immediately without waiting for background scan");
		GameInfo2 info = CafeTitleList::GetGameInfo(kSmash4BaseId);
		CHECK(info.IsValid() && info.HasUpdate() && info.GetVersion() == 304,
			"Warm-cache GetGameInfo must immediately see cached Base + Update v304");

		ReleaseScanGate();
		CafeTitleList::Shutdown();
	}

	// Case 5: Worker exception during mandatory scan must never deadlock WaitForMandatoryScan().
	void TestCase5_WorkerExceptionNeverDeadlocksWaiter(const fs::path& rootDir)
	{
		CafeTitleList::Shutdown();
		ResetStubs();
		const fs::path cacheFile = rootDir / "title_list_cache.xml";
		std::error_code ec;
		fs::remove(cacheFile, ec);

		const fs::path gamesDir = rootDir / "games";
		CreateTitleSkeleton(gamesDir / "broken_title");
		RegisterFakeTitle("broken_title", FakeTitleSpec{ kSmash4BaseId, 16, "Broken", 20, true, false });

		CafeTitleList::Initialize(cacheFile);
		CafeTitleList::AddScanPath(gamesDir);
		CafeTitleList::Refresh();

		CafeTitleList::WaitForMandatoryScan();
		for (int i = 0; i < 200 && CafeTitleList::IsScanning(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		CHECK(!CafeTitleList::IsScanning(), "Worker must clear active state after exception");

		CafeTitleList::Shutdown();
	}

	// Case 6: Rapid back-to-back Refresh() bursts concurrent with StoreCacheFile() must never deadlock.
	void TestCase6_RapidRefreshBurstsNoJoinDeadlock(const fs::path& rootDir)
	{
		CafeTitleList::Shutdown();
		ResetStubs();
		const fs::path cacheFile = rootDir / "title_list_cache.xml";
		std::error_code ec;
		fs::remove(cacheFile, ec);

		const fs::path gamesDir = rootDir / "games";
		CreateTitleSkeleton(gamesDir / "smash4_base");
		CreateTitleSkeleton(gamesDir / "smash4_update_v304");
		RegisterFakeTitle("smash4_base", FakeTitleSpec{ kSmash4BaseId, 16, "Super Smash Bros. for Wii U", 0, false, false });
		RegisterFakeTitle("smash4_update_v304", FakeTitleSpec{ kSmash4UpdateId, 304, "Super Smash Bros. for Wii U", 2, false, false });

		CafeTitleList::Initialize(cacheFile);
		CafeTitleList::AddScanPath(gamesDir);
		for (int i = 0; i < 12; ++i)
		{
			CafeTitleList::Refresh();
			std::this_thread::sleep_for(std::chrono::milliseconds(3));
		}
		CafeTitleList::WaitForMandatoryScan();
		for (int i = 0; i < 300 && CafeTitleList::IsScanning(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));

		CHECK(!CafeTitleList::IsScanning(), "Rapid refresh burst must drain cleanly without join deadlock");
		GameInfo2 info = CafeTitleList::GetGameInfo(kSmash4BaseId);
		CHECK(info.IsValid() && info.HasUpdate() && info.GetVersion() == 304,
			"Rapid refresh burst must preserve Base + Update v304");

		CafeTitleList::Shutdown();
	}

	// Case 7: ParsedMetaXml::Parse must never throw std::invalid_argument / std::out_of_range
	// (0xe06d7363) on malformed, empty, whitespace, negative, or overflowing <title_id> strings.
	void TestCase7_ParsedMetaXmlMalformedTitleIdNoThrow()
	{
		auto parseStr = [](const std::string& xml) -> ParsedMetaXml* {
			std::vector<uint8> buf(xml.begin(), xml.end());
			return ParsedMetaXml::Parse(buf.data(), buf.size());
		};

		const char* badXmls[] = {
			"<menu><title_id></title_id></menu>",
			"<menu><title_id>   </title_id></menu>",
			"<menu><title_id>NOT_HEX</title_id></menu>",
			"<menu><title_id>-1</title_id></menu>",
			"<menu><title_id>0005000010144F00EXTRA</title_id></menu>",
			"<menu><title_id>FFFFFFFFFFFFFFFFFF</title_id></menu>",
			"<menu><title_id>0000000000000000</title_id></menu>",
			"<menu><title_version>304</title_version></menu>",
		};
		for (const char* xml : badXmls)
		{
			bool threw = false;
			ParsedMetaXml* res = nullptr;
			try
			{
				res = parseStr(xml);
			}
			catch (...)
			{
				threw = true;
			}
			CHECK(!threw, "ParsedMetaXml::Parse must never throw on malformed <title_id>");
			CHECK(res == nullptr, "ParsedMetaXml::Parse must return nullptr on invalid <title_id>");
			delete res;
		}

		ParsedMetaXml* okUpper = parseStr("<menu><title_id>0005000010144F00</title_id><title_version>304</title_version></menu>");
		CHECK(okUpper != nullptr && okUpper->GetTitleId() == 0x0005000010144F00ULL && okUpper->GetTitleVersion() == 304u,
			"ParsedMetaXml::Parse must parse valid 16-hex uppercase title_id");
		delete okUpper;

		ParsedMetaXml* okPrefix = parseStr("<menu><title_id>  0x0005000010144f00 \n</title_id></menu>");
		CHECK(okPrefix != nullptr && okPrefix->GetTitleId() == 0x0005000010144F00ULL,
			"ParsedMetaXml::Parse must parse trimmed lowercase 0x-prefixed title_id");
		delete okPrefix;
	}
}

int main()
{
	const fs::path tempRoot = fs::temp_directory_path() / "cemu_titlelist_mandatory_scan_test";
	std::error_code ec;
	fs::remove_all(tempRoot, ec);
	fs::create_directories(tempRoot, ec);

	const fs::path persistedCache = TestCase1_ColdCacheWaitsForUpdateAndDlc(tempRoot / "case1_cold_cache");
	TestCase2_ConcurrentRefreshDuringMandatoryScan(tempRoot / "case2_concurrent_refresh");
	TestCase3_WaitWithoutPriorRefreshAutoStartsScan(tempRoot / "case3_wait_without_refresh");
	TestCase4_WarmCacheIsWaitFree(persistedCache, tempRoot / "case4_warm_cache");
	TestCase5_WorkerExceptionNeverDeadlocksWaiter(tempRoot / "case5_worker_exception");
	TestCase6_RapidRefreshBurstsNoJoinDeadlock(tempRoot / "case6_rapid_refresh");
	TestCase7_ParsedMetaXmlMalformedTitleIdNoThrow();

	CafeTitleList::Shutdown();
	fs::remove_all(tempRoot, ec);
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuTitleListMandatoryScanTest FAILED (%d failure(s))\n", g_failures);
		return 1;
	}
	std::printf("CemuTitleListMandatoryScanTest PASSED (7/7 scenarios)\n");
	return 0;
}
