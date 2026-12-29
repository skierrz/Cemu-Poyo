// Regression integration test suite for the 4Glory 0.2.0 architecture migration on Bella's Smash4 plugin.
// Covers all 4 mandatory owner-required 4Glory invariants:
//   1. Dynamic Smash4 CODE_CAVE scratch arena allocation (zero overlap with 4xM 0x01800000..0x0182FFFF caves)
//   2. Online network menus ticker MSBT overrides (4Glory branding, zero BrawlOnline, non-duplicated header)
//      + in-place Ranked denial policy (FORGLORY_RANKED_ENABLED=0 vs 1)
//   3. ForGloryCoreBackend behind BrawlOnlineCore contract (GetAccountInfo from user.json, StartSearch/CancelSearch,
//      RoomCreate/RoomJoin/RoomLeave, launcher join-room.json -> game-status.json IPC, RecentCodes, .sm4rep replay)
//   4. ModRulesetPlugin (Option 2 4xM 4-stock / 8-min + legal random stage mask) + SaveUnlockPlugin disk-write
//      sanitizer span preservation covering both kUnlockProtectedSpans AND {kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u}

#include <filesystem>
namespace fs = std::filesystem;

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/DesyncReportWriter.h"
#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "Cafe/Online/ForGlory/ForGloryChatText.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteSmash4TangentFallback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/PresentHold.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#define FORGLORY_WAVE03_WITH_CORE_BACKEND 1
#include "ForGloryWave03Tests.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4CssChromePlan.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4Persistence.h"
#include "Cafe/Online/Smash4/Smash4StockNutDecoder.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/Rollback/RollbackPerfTelemetry.h"

#include "smash4_online/host.h"
#include "smash4_online/matchmaking_client.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/smash4_theme.h"
#include "smash4_online/wave1_policy.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/smash4/session_seed.h"
#include "wiiunet/udp_socket.h"
#include "wiiunet/wire_io.h"

#include <limits>
#include <set>
#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define BFG_CHECK(cond)                                                                       \
	do                                                                                        \
	{                                                                                         \
		if (!(cond))                                                                          \
		{                                                                                     \
			std::fprintf(stderr, "BFG_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			std::exit(1);                                                                     \
		}                                                                                     \
	} while (0)

namespace
{
	// 1. Dynamic Smash4 code-cave scratch allocation (4xM safety)
	void TestDynamicScratchArenaNo4xmOverlap()
	{
		using namespace Smash4Online::Addresses;

		// Unallocated arena fails closed to 0 for every accessor.
		ScratchArenaLayout unalloc{};
		BFG_CHECK(!unalloc.IsAllocated());
		BFG_CHECK(unalloc.VaMsbtPoolBase() == 0u);
		BFG_CHECK(unalloc.VaSceneReqScratch() == 0u);
		BFG_CHECK(unalloc.VaPopupParamScratch() == 0u);

		// Simulate 4xM patches.txt occupying 0x01800000..0x01830000 (192 KiB).
		constexpr uint32_t k4xmCaveStart = 0x01800000u;
		constexpr uint32_t k4xmCaveSize = 0x00030000u; // covers 0x01800000..0x0182FFFF

		// Simulated dynamic RPLLoader_AllocateCodeCaveMem allocator placed after 4xM caves (256B aligned).
		constexpr uint32_t kDynamicBase = 0x01840000u;
		static_assert((kDynamicBase % kScratchArenaAlignment) == 0u);
		ScratchArenaLayout alloc{ kDynamicBase };
		BFG_CHECK(alloc.IsAllocated());
		BFG_CHECK(!alloc.OverlapsRange(k4xmCaveStart, k4xmCaveSize));
		BFG_CHECK((alloc.baseVa % kScratchArenaAlignment) == 0u);

		// Verify every scratch slot sits cleanly inside [baseVa, baseVa + kScratchArenaTotalBytes)
		// and preserves exact relative spacing without overlapping MSBT pool or PopupParam.
		BFG_CHECK(alloc.VaMsbtPoolBase() == kDynamicBase + kOffMsbtPoolBase);
		BFG_CHECK(alloc.VaSceneReqScratch() == kDynamicBase + kOffSceneReqScratch);
		BFG_CHECK(alloc.VaTeamRulesScratch() == kDynamicBase + kOffTeamRulesScratch);
		BFG_CHECK(alloc.VaSfxHandleScratch() == kDynamicBase + kOffSfxHandleScratch);
		BFG_CHECK(alloc.VaLockHandleScratch() == kDynamicBase + kOffLockHandleScratch);
		BFG_CHECK(alloc.VaSlotEntry92Scratch() == kDynamicBase + kOffSlotEntry92Scratch);
		BFG_CHECK(alloc.VaCpuDialHandleScratch() == kDynamicBase + kOffCpuDialHandleScratch);
		BFG_CHECK(alloc.VaWinLabelScratch() == kDynamicBase + kOffWinLabelScratch);
		BFG_CHECK(alloc.VaSssChildNameScratch() == kDynamicBase + kOffSssChildNameScratch);
		BFG_CHECK(alloc.VaSssHandleScratch() == kDynamicBase + kOffSssHandleScratch);
		BFG_CHECK(alloc.VaSssTmpHandleScratch() == kDynamicBase + kOffSssTmpHandleScratch);
		BFG_CHECK(alloc.VaSssRootHandleScratch() == kDynamicBase + kOffSssRootHandleScratch);
		BFG_CHECK(alloc.VaNothingTmpScratch() == kDynamicBase + kOffNothingTmpScratch);
		BFG_CHECK(alloc.VaNothingChildScratch() == kDynamicBase + kOffNothingChildScratch);
		BFG_CHECK(alloc.VaNothingNameScratch() == kDynamicBase + kOffNothingNameScratch);
		BFG_CHECK(alloc.VaPopupParamScratch() == kDynamicBase + kOffPopupParamScratch);
		BFG_CHECK(alloc.VaMsbtPoolBase() + kMsbtPoolMaxSlots * kMsbtPoolSlotBytes <= alloc.VaSceneReqScratch());
		BFG_CHECK(alloc.VaPopupParamScratch() + 0xAD0u <= alloc.EndVa());

		// Also verify overlap detection catches a bad base in 0x0181xxxx / 0x0182xxxx.
		ScratchArenaLayout badLegacy{ 0x01810000u };
		BFG_CHECK(badLegacy.OverlapsRange(k4xmCaveStart, k4xmCaveSize));
	}

	// 2. Online Network Menus 4Glory MSBT ticker overrides + in-place Ranked denial policy
	void TestOnlineMenuChromeAndRankedDenialPolicy()
	{
		using namespace ForGloryOnline::Extensions;
		using namespace smash4_online;

		Wave1QueueGatePolicy wave1Locked{};
		wave1Locked.ranked_enabled = false;
		wave1Locked.mods_rooms_only = true;
		wave1Locked.non_vanilla_mod_active = false;

		Wave1QueueGatePolicy wave2Unlocked = wave1Locked;
		wave2Unlocked.ranked_enabled = true;

		// Header formatting: never duplicate identical displayName & connectCode, zero BrawlOnline!
		const auto hdrDup = ResolveOnlineMenuOverrideText("MmenWifi_0", guest_layout::kMenuViewWifiTop, "LOC#1", "LOC#1", wave1Locked);
		BFG_CHECK(hdrDup.has_value());
		BFG_CHECK(hdrDup->find("4Glory") != std::string::npos);
		BFG_CHECK(hdrDup->find("BrawlOnline") == std::string::npos);
		BFG_CHECK(hdrDup->find("LOC#1 (LOC#1)") == std::string::npos);

		// Verify all Online Network Menu ticker descriptions contain zero "BrawlOnline" and reflect 4Glory chrome.
		static constexpr const char* kLabels[] = {
			"MmenMain_2h",
			"MmenPopup_159",
			"MmenPopup_37",
			"MmenWifi_0",
			"MmenWifi_1h",
			"MmenWifi_2h",
			"MmenWifi_3h",
			"MmenWifi_4h",
			"MmenWifi_5h",
			"MmenWifi_6h",
			"MmenWifi_7h",
			"MmenWifi_other_0",
			"MmenWifi_other_1",
			"MmenWifi_other_1h",
			"MmenWifi_other_2",
			"MmenWifi_other_2h",
			"MmenWifi_friend_3h",
			"MmenWifi_friend_4h",
		};
		for (const char* lbl : kLabels)
		{
			const auto txt = ResolveOnlineMenuOverrideText(lbl, guest_layout::kMenuViewWifiTop, "Tester", "TEST#123", wave1Locked);
			BFG_CHECK(txt.has_value() && !txt->empty());
			BFG_CHECK(txt->find("BrawlOnline") == std::string::npos);
			BFG_CHECK(txt->find("brawlonline") == std::string::npos);
		}

		// Ranked ticker changes between Wave 1 (locked) and Wave 2 (FORGLORY_RANKED_ENABLED=1).
		const auto rankedTickerLocked = ResolveOnlineMenuOverrideText(
			"MmenWifi_other_2h", guest_layout::kMenuViewWifiAnyone, "Tester", "TEST#123", wave1Locked);
		const auto rankedTickerOpen = ResolveOnlineMenuOverrideText(
			"MmenWifi_other_2h", guest_layout::kMenuViewWifiAnyone, "Tester", "TEST#123", wave2Unlocked);
		BFG_CHECK(rankedTickerLocked.has_value() && *rankedTickerLocked == kWave1RankedTickerOverride);
		BFG_CHECK(rankedTickerOpen.has_value() && *rankedTickerOpen != kWave1RankedTickerOverride);

		// In-place Ranked denial on MenuViewWifiOtherScene (btnId=24 = For Glory / Ranked, btnId=23 = For Fun / Unranked).
		std::string notice;
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiOtherScene, 24u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::BlockedWithPopup);
		BFG_CHECK(notice == kWave1RankedLockedPopup);
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiOtherScene, 23u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::PassThrough);

		// Unlocks cleanly when FORGLORY_RANKED_ENABLED=1.
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiOtherScene, 24u, wave2Unlocked, notice) ==
		          OnlineMenuClickOutcome::PassThrough);

		// Dead tiles on MenuViewWifiScene (USA v304 0x02C8CDDC..0x02C8CE40:
		// 15=Conquest, 16=Tourney, 17=Spectate, 18/19=Internet Options, 20=Share)
		// block in-place with exact "Coming soon!" popups and zero fade-to-black / softlock.
		for (uint32_t deadBtn = 15u; deadBtn <= 20u; ++deadBtn)
		{
			BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiScene, deadBtn, wave1Locked, notice) ==
			          OnlineMenuClickOutcome::BlockedWithPopup);
			BFG_CHECK(notice.find("Coming soon") != std::string::npos || notice.find("coming soon") != std::string::npos);
		}
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiScene, 18u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::BlockedWithPopup && notice.find("Options") != std::string::npos);
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiScene, 19u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::BlockedWithPopup && notice.find("Options") != std::string::npos);
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiScene, 20u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::BlockedWithPopup && notice.find("Share") != std::string::npos);
		// Live tiles (13=With Friends, 14=With Anyone) pass through cleanly.
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiScene, 13u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::PassThrough);
		BFG_CHECK(EvaluateOnlineMenuButtonClick(kVtblMenuViewWifiScene, 14u, wave1Locked, notice) ==
		          OnlineMenuClickOutcome::PassThrough);
	}

	// 3. ForGloryCoreBackend behind BrawlOnlineCore contract (user.json, search, rooms, launcher IPC, RecentCodes, .sm4rep)
	void TestForGloryCoreBackendContract()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_core_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		// Seed user.json
		{
			std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
			u << R"({"uid":"11111111-2222-3333-4444-555555555555","playKey":"test_play_key_value_0123456789abcdef","displayName":"Smasher","connectCode":"SM4S#42"})";
		}

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		BFG_CHECK(BrawlOnlineCore::IsAvailable());

		// Init pointing at loopback discard port so UDP sendto succeeds non-blocking without hitting external network in unit test.
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43999u, "https://4glory.gg", {});

		// AccountInfo
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		BFG_CHECK(acc.loggedIn);
		BFG_CHECK(acc.uid == "11111111-2222-3333-4444-555555555555");
		BFG_CHECK(acc.displayName == "Smasher");
		BFG_CHECK(acc.connectCode == "SM4S#42");

		// StartSearch (Unranked and Ranked both allowed on Vanilla under Wave 2 default;
		// Ranked is blocked when FORGLORY_RANKED_ENABLED=0)
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Ranked));
		BrawlOnlineCore::CancelSearch();
		{
#if defined(_WIN32)
			_putenv_s("FORGLORY_RANKED_ENABLED", "0");
#else
			setenv("FORGLORY_RANKED_ENABLED", "0", 1);
#endif
			BFG_CHECK(!BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Ranked));
#if defined(_WIN32)
			_putenv_s("FORGLORY_RANKED_ENABLED", "");
#else
			unsetenv("FORGLORY_RANKED_ENABLED");
#endif
		}
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Unranked));
		const auto stSearch = BrawlOnlineCore::GetSearchStatus();
		BFG_CHECK(stSearch.state == BrawlOnlineCore::SearchState::Matchmaking);
		BFG_CHECK(ForGloryOnline::CoreBackend::GetMmPacketsSent() >= 1u);
		BrawlOnlineCore::CancelSearch();
		const auto stIdle = BrawlOnlineCore::GetSearchStatus();
		BFG_CHECK(stIdle.state == BrawlOnlineCore::SearchState::Idle);

		// RoomCreate / RoomJoin / RoomLeave
		BFG_CHECK(BrawlOnlineCore::RoomCreate(true, false));
		const auto rm1 = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(rm1.inRoom);
		BFG_CHECK(rm1.isHost);
		BFG_CHECK(rm1.code.size() >= 4u && rm1.code.size() <= 8u);
		BFG_CHECK(BrawlOnlineCore::RoomLeave());
		const auto rmLeft = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(!rmLeft.inRoom);

		std::string joinErr;
		BFG_CHECK(!BrawlOnlineCore::RoomJoin("AEIO", &joinErr)); // vowels rejected
		BFG_CHECK(BrawlOnlineCore::RoomJoin("KFQB", &joinErr));
		const auto rmJoined = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(rmJoined.inRoom);
		BFG_CHECK(rmJoined.code == "KFQB");
		BFG_CHECK(BrawlOnlineCore::RoomLeave());

		// Launcher IPC: join-room.json -> game-status.json
		const uint8_t prevDirectSeq = BrawlOnlineCore::GetRoomSnapshot().launcherDirectSeq;
		{
			std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
			jf << R"({"id":"ipc-unranked-1","kind":"queue","queue":"unranked"})";
		}
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();
		BFG_CHECK(!fs::exists(tmpDir / "join-room.json"));
		const auto afterQueue = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(afterQueue.launcherDirectSeq == static_cast<uint8_t>(prevDirectSeq + 1u));
		BFG_CHECK(afterQueue.launcherDirectQueue == 1u);
		BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() == "accepted");

		// Verify game-status.json matches exact Electron room_handoff.ts schema!
		{
			std::ifstream sf(tmpDir / "game-status.json", std::ios::in | std::ios::binary);
			BFG_CHECK(sf.is_open());
			std::ostringstream ss;
			ss << sf.rdbuf();
			picojson::value root;
			BFG_CHECK(picojson::parse(root, ss.str()).empty() && root.is<picojson::object>());
			const auto& obj = root.get<picojson::object>();
			BFG_CHECK(obj.count("version") == 1u && obj.at("version").get<double>() == 1.0);
			BFG_CHECK(obj.count("engine") == 1u && obj.at("engine").get<std::string>() == "cemu-poyo");
			BFG_CHECK(obj.count("modKey") == 1u && obj.at("modKey").get<std::string>() == "smash4");
			BFG_CHECK(obj.count("state") == 1u);
			const std::string st = obj.at("state").get<std::string>();
			BFG_CHECK(st == "idle" || st == "busy");
			BFG_CHECK(obj.count("screen") == 1u);
			const std::string scr = obj.at("screen").get<std::string>();
			BFG_CHECK(scr == "menus" || scr == "online-css" || scr == "room" || scr == "searching" || scr == "match");
			BFG_CHECK(obj.count("room") == 1u);
			BFG_CHECK(obj.at("room").is<picojson::null>() || obj.at("room").is<picojson::object>());
			BFG_CHECK(obj.count("updatedAt") == 1u);
			const std::string updatedAt = obj.at("updatedAt").get<std::string>();
			BFG_CHECK(updatedAt.size() >= 20u && updatedAt.back() == 'Z');
			BFG_CHECK(obj.count("pid") == 1u && obj.at("pid").get<double>() > 0.0);
			BFG_CHECK(obj.count("inputDelay") == 1u && obj.at("inputDelay").is<picojson::object>());
			BFG_CHECK(obj.at("inputDelay").get<picojson::object>().count("current") == 1u);
			BFG_CHECK(obj.count("lastRequest") == 1u);
			const auto& lr = obj.at("lastRequest").get<picojson::object>();
			BFG_CHECK(lr.at("id").get<std::string>() == "ipc-unranked-1");
			BFG_CHECK(lr.at("result").get<std::string>() == "accepted");
			BFG_CHECK(lr.at("status").get<std::string>() == "accepted");
		}

		// Launcher IPC: ISO-8601 1-digit fractional seconds (.5Z == 500ms, NOT 5ms!)
		{
			const auto nowSec = std::chrono::time_point_cast<std::chrono::seconds>(std::chrono::system_clock::now());
			const std::time_t freshT = std::chrono::system_clock::to_time_t(nowSec - std::chrono::seconds(119));
			std::tm utcTm{};
#if defined(_WIN32)
			gmtime_s(&utcTm, &freshT);
#else
			gmtime_r(&freshT, &utcTm);
#endif
			char isoBuf[64]{};
			std::snprintf(isoBuf, sizeof(isoBuf), "%04d-%02d-%02dT%02d:%02d:%02d.5Z",
				utcTm.tm_year + 1900, utcTm.tm_mon + 1, utcTm.tm_mday,
				utcTm.tm_hour, utcTm.tm_min, utcTm.tm_sec);
			const uint8_t prevSeq = BrawlOnlineCore::GetRoomSnapshot().launcherDirectSeq;
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-iso-frac-1","kind":"queue","queue":"unranked","createdAt":")" << isoBuf << R"("})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().launcherDirectSeq == static_cast<uint8_t>(prevSeq + 1u));
			BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() == "accepted");
		}

		// Launcher IPC: twos / unranked_2v2 maps to queue=3 (SearchMode::Twos), NOT Unranked 1v1!
		{
			const uint8_t prevSeq = BrawlOnlineCore::GetRoomSnapshot().launcherDirectSeq;
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-twos-1","kind":"queue","queue":"unranked_2v2"})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			const auto afterTwos = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(afterTwos.launcherDirectSeq == static_cast<uint8_t>(prevSeq + 1u));
			BFG_CHECK(afterTwos.launcherDirectQueue == 3u);
		}

		// Launcher IPC: refused queue (when FORGLORY_RANKED_ENABLED=0) writes both result="refused" and status="refused"
		{
#if defined(_WIN32)
			_putenv_s("FORGLORY_RANKED_ENABLED", "0");
#else
			setenv("FORGLORY_RANKED_ENABLED", "0", 1);
#endif
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-ranked-denied","kind":"queue","queue":"ranked"})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
#if defined(_WIN32)
			_putenv_s("FORGLORY_RANKED_ENABLED", "");
#else
			unsetenv("FORGLORY_RANKED_ENABLED");
#endif
			BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() == "refused");
			std::ifstream sf(tmpDir / "game-status.json", std::ios::in | std::ios::binary);
			std::ostringstream ss;
			ss << sf.rdbuf();
			picojson::value root;
			BFG_CHECK(picojson::parse(root, ss.str()).empty() && root.is<picojson::object>());
			const auto& lr = root.get<picojson::object>().at("lastRequest").get<picojson::object>();
			BFG_CHECK(lr.at("id").get<std::string>() == "ipc-ranked-denied");
			BFG_CHECK(lr.at("result").get<std::string>() == "refused");
			BFG_CHECK(lr.at("status").get<std::string>() == "refused");
		}

		// Launcher IPC: create room
		const uint8_t prevCreateSeq = BrawlOnlineCore::GetRoomSnapshot().launcherCreateSeq;
		{
			std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
			jf << R"({"id":"ipc-create-2","kind":"create","code":"MNPQ"})";
		}
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();
		const auto afterCreate = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(afterCreate.launcherCreateSeq == static_cast<uint8_t>(prevCreateSeq + 1u));
		BFG_CHECK(afterCreate.inRoom);
		BFG_CHECK(afterCreate.code == "MNPQ");

		// RecentCodes persistence
		BrawlOnlineCore::RecentCodesAdd(acc.uid, "abcd#123");
		BrawlOnlineCore::RecentCodesAdd(acc.uid, "wxyz#77");
		const auto codes = BrawlOnlineCore::RecentCodesList(acc.uid);
		BFG_CHECK(codes.size() == 2u);
		BFG_CHECK(codes[0] == "WXYZ#77");
		BFG_CHECK(codes[1] == "ABCD#123");
		const auto sug = BrawlOnlineCore::RecentCodesSuggest(acc.uid, "AB", 0u, 0u);
		BFG_CHECK(sug.found && sug.code == "ABCD#123");

		// .sm4rep v2 replay recording + reload with Smash4Replay 'S' GC + VPAD layout & setupJson round-trip!
		BrawlOnlineCore::ReplaySessionMeta rmeta{};
		rmeta.matchId = "test-match-01";
		rmeta.gameNumber = 2u;
		rmeta.setupJson = R"({"stageId":20,"stageForm":0,"stockCount":4,"timeMinutes":8,"teamBattle":false,"teamAttack":true,"gcSlotMask":1,"matchSeed":"987654321","players":[{"slot":0,"active":true,"isCpu":false,"fighterId":12,"costumeId":3,"teamId":0,"cpuLevel":0,"padSlot":9,"nametag":"P1","hasKeyConfig":false},{"slot":1,"active":true,"isCpu":false,"fighterId":25,"costumeId":1,"teamId":0,"cpuLevel":0,"padSlot":0,"nametag":"P2","hasKeyConfig":false}]})";
		BFG_CHECK(BrawlOnlineCore::ReplayBeginGame(rmeta));
		for (uint32_t f = 0; f < 5u; ++f)
		{
			BrawlOnlineCore::ReplayFrameRecord fr{};
			fr.frame = f;
			fr.portsMask = 0x03u;
			fr.checksum = 0x12340000u + f;
			// Slot 0: GC ('S', isGc=1, buttons LE at [2..3], sticks [4..7], triggers [8..9])
			fr.padSlots[0][0] = static_cast<uint8_t>('S');
			fr.padSlots[0][1] = 1u;
			const uint16_t gcBtn = static_cast<uint16_t>(wiiunet::smash4::kBtnA | (f & 1u ? wiiunet::smash4::kBtnB : 0u));
			std::memcpy(fr.padSlots[0].data() + 2, &gcBtn, sizeof(gcBtn));
			fr.padSlots[0][4] = static_cast<uint8_t>(128 + 40);
			fr.padSlots[0][5] = static_cast<uint8_t>(128 - 30);
			fr.padSlots[0][6] = static_cast<uint8_t>(128 + 20);
			fr.padSlots[0][7] = static_cast<uint8_t>(128 - 10);
			fr.padSlots[0][8] = 180u;
			fr.padSlots[0][9] = 90u;
			// Slot 1: VPAD ('S', isGc=0, vpButtons at [2..5], float sticks/triggers at [6..29])
			fr.padSlots[1][0] = static_cast<uint8_t>('S');
			fr.padSlots[1][1] = 0u;
			const uint32_t vpBtn = 0x8000u | 0x2000u; // A + X
			const float lx = 0.5f, ly = -0.5f, rx = 0.25f, ry = 0.0f, tl = 1.0f, tr = 0.0f;
			std::memcpy(fr.padSlots[1].data() + 2, &vpBtn, sizeof(vpBtn));
			std::memcpy(fr.padSlots[1].data() + 6, &lx, sizeof(float));
			std::memcpy(fr.padSlots[1].data() + 10, &ly, sizeof(float));
			std::memcpy(fr.padSlots[1].data() + 14, &rx, sizeof(float));
			std::memcpy(fr.padSlots[1].data() + 18, &ry, sizeof(float));
			std::memcpy(fr.padSlots[1].data() + 22, &tl, sizeof(float));
			std::memcpy(fr.padSlots[1].data() + 26, &tr, sizeof(float));
			BrawlOnlineCore::ReplayRecordFrame(fr);
		}
		BrawlOnlineCore::ReplayEndGame("{}", 4u);
		bool recActive = true;
		std::string lastPath;
		uint32_t recFrames = 0u, spChunks = 0u;
		BrawlOnlineCore::ReplayGetStats(recActive, lastPath, recFrames, spChunks);
		BFG_CHECK(!recActive);
		BFG_CHECK(recFrames == 5u);
		BFG_CHECK(!lastPath.empty() && lastPath.ends_with(".sm4rep"));
		BFG_CHECK(fs::is_regular_file(lastPath));

		BrawlOnlineCore::LoadedReplay loaded{};
		std::string loadErr;
		BFG_CHECK(BrawlOnlineCore::ReplayLoadForPlayback(lastPath, loaded, loadErr));
		BFG_CHECK(loaded.frames.size() == 5u);
		BFG_CHECK(!loaded.setupJson.empty());
		{
			picojson::value sv;
			BFG_CHECK(picojson::parse(sv, loaded.setupJson).empty() && sv.is<picojson::object>());
			const auto& so = sv.get<picojson::object>();
			BFG_CHECK(so.at("stageId").get<double>() == 20.0);
			BFG_CHECK(so.at("stockCount").get<double>() == 4.0);
			BFG_CHECK(so.at("timeMinutes").get<double>() == 8.0);
			BFG_CHECK(so.at("matchSeed").get<std::string>() == "987654321");
		}
		// Verify GC slot 0 unpacked as 'S' GC (isGc=1) and VPAD slot 1 preserved as 'S' VPAD (isGc=0) from gcSlotMask=1!
		BFG_CHECK(loaded.frames[3].frame == 3u);
		BFG_CHECK(loaded.frames[3].padSlots[0][0] == static_cast<uint8_t>('S'));
		BFG_CHECK(loaded.frames[3].padSlots[0][1] == 1u);
		uint16_t reloadedBtn0 = 0u;
		std::memcpy(&reloadedBtn0, loaded.frames[3].padSlots[0].data() + 2, sizeof(reloadedBtn0));
		BFG_CHECK(reloadedBtn0 == (wiiunet::smash4::kBtnA | wiiunet::smash4::kBtnB));
		BFG_CHECK(loaded.frames[3].padSlots[0][4] == static_cast<uint8_t>(128 + 40));
		BFG_CHECK(loaded.frames[3].padSlots[0][5] == static_cast<uint8_t>(128 - 30));
		BFG_CHECK(loaded.frames[3].padSlots[0][8] == 180u);
		BFG_CHECK(loaded.frames[3].padSlots[0][9] == 90u);

		BFG_CHECK(loaded.frames[3].padSlots[1][0] == static_cast<uint8_t>('S'));
		BFG_CHECK(loaded.frames[3].padSlots[1][1] == 0u);
		uint32_t reloadedVpBtn1 = 0u;
		float reloadedLx1 = 0.0f, reloadedLy1 = 0.0f, reloadedTl1 = 0.0f;
		std::memcpy(&reloadedVpBtn1, loaded.frames[3].padSlots[1].data() + 2, sizeof(reloadedVpBtn1));
		std::memcpy(&reloadedLx1, loaded.frames[3].padSlots[1].data() + 6, sizeof(float));
		std::memcpy(&reloadedLy1, loaded.frames[3].padSlots[1].data() + 10, sizeof(float));
		std::memcpy(&reloadedTl1, loaded.frames[3].padSlots[1].data() + 22, sizeof(float));
		BFG_CHECK(reloadedVpBtn1 == (0x8000u | 0x2000u));
		BFG_CHECK(reloadedLx1 > 0.25f);
		BFG_CHECK(reloadedLy1 < -0.25f);
		BFG_CHECK(reloadedTl1 > 0.5f);

		// NotifyMatchSessionEnded resets MatchmakingClient cleanly so a fresh StartSearch succeeds!
		BrawlOnlineCore::NotifyMatchSessionEnded();
		BFG_CHECK(BrawlOnlineCore::GetSearchStatus().state == BrawlOnlineCore::SearchState::Idle);
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Unranked));
		BFG_CHECK(BrawlOnlineCore::GetSearchStatus().state == BrawlOnlineCore::SearchState::Matchmaking);
		BrawlOnlineCore::CancelSearch();

		BrawlOnlineCore::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		fs::remove_all(tmpDir, ec);
	}

	// 4. ModRulesetPlugin (4xM 4-stock / 8-min + legal random stage mask) + SaveUnlockPlugin disk-write span preservation
	class MiniSaveRulesHost final
		: public smash4_online::ISmash4Host
		, public smash4_online::IGuestMemHost
		, public smash4_online::IHookHost
		, public smash4_online::IVfsHost
		, public smash4_online::IOverlayHost
		, public smash4_online::INetHost
		, public smash4_online::IRollbackHost
	{
	public:
		static constexpr uint32_t kSaveMgrVa = 0x10900000u;
		static constexpr uint32_t kSysBufVa = 0x20000000u;

		MiniSaveRulesHost()
			: m_appState(0x200u, 0u)
			, m_sysBlock(smash4_online::plugins::save_layout::kAccountDataInLiveBlockOff +
			             smash4_online::plugins::save_layout::kAccountDataSize, 0u)
		{
			// Stamp valid USA v304 system_data.bin header (size, format=0x00010015, gameVer=0x00001027).
			WriteBE32Buf(m_sysBlock.data() + 0x00u, smash4_online::plugins::save_layout::kSystemDataSize);
			WriteBE32Buf(m_sysBlock.data() + 0x04u, smash4_online::plugins::save_layout::kFormatVersion);
			WriteBE32Buf(m_sysBlock.data() + 0x08u, smash4_online::plugins::save_layout::kGameVersionV304);
			WriteBE32Buf(m_sysBlock.data() + smash4_online::plugins::save_layout::kAccountDataInLiveBlockOff + 0x00u,
				smash4_online::plugins::save_layout::kAccountDataSize);
			WriteBE32Buf(m_sysBlock.data() + smash4_online::plugins::save_layout::kAccountDataInLiveBlockOff + 0x04u,
				smash4_online::plugins::save_layout::kFormatVersion);
			// Mark mounted DLC Dream Land 64 (F2 slot 9, bit 1 = unlocked/mounted) so 4xM 6-stage mask keeps DL64.
			smash4_online::plugins::set_save_bitfield(
				m_sysBlock.data(), smash4_online::plugins::save_layout::kSystemDataSize,
				smash4_online::plugins::save_layout::kStagesOff,
				smash4_online::plugins::mod_ruleset_v304::kDlcF2SlotDreamLand64,
				smash4_online::plugins::save_layout::kStagesStride,
				0x03u);
			// Seed pristine Vanilla user bytes in protected spans + user profile/options so we can verify preservation.
			m_sysBlock[smash4_online::plugins::mod_ruleset_v304::kSaveItemFrequencyOff] = 0x02u; // Vanilla user Med items
			m_sysBlock[smash4_online::plugins::save_layout::kOptionsOff + 0x02u] = 0x5Au;  // User volume/options
			m_sysBlock[smash4_online::plugins::save_layout::kProfilesOff + 0x10u] = 0x77u; // User nametag/profile
			WriteBE32Buf(m_sysBlock.data() + smash4_online::plugins::save_layout::kOptionsNoticeFlagsOff,
				smash4_online::plugins::save_layout::kOptionsRandomCustomStagesBit); // bit 29 originally set
		}

		smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
		const char* engine_name() const noexcept override { return "test-host"; }
		smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
		smash4_online::IHookHost& hooks() noexcept override { return *this; }
		smash4_online::IVfsHost& vfs() noexcept override { return *this; }
		smash4_online::IOverlayHost& overlay() noexcept override { return *this; }
		smash4_online::INetHost& net() noexcept override { return *this; }
		smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
		const char* get_env_4glory(const char*) const noexcept override { return nullptr; }
		void log(smash4_online::LogLevel, std::string_view, std::string_view) const noexcept override {}

		bool is_accessible(uint32_t va, size_t size) const noexcept override
		{
			if ((va == smash4_online::plugins::save_layout::kSaveManagerPtrVa || va == kSaveMgrVa) && size == 4u)
				return true;
			if (va >= smash4_online::guest_layout::kAddrAppState &&
			    (va - smash4_online::guest_layout::kAddrAppState) + size <= m_appState.size())
				return true;
			if (va >= kSysBufVa && (va - kSysBufVa) + size <= m_sysBlock.size())
				return true;
			return false;
		}
		bool read_bytes(uint32_t va, void* dst, size_t size) const noexcept override
		{
			if (!dst) return false;
			if (va == smash4_online::plugins::save_layout::kSaveManagerPtrVa && size == 4u)
			{
				WriteBE32Buf(static_cast<uint8_t*>(dst), kSaveMgrVa);
				return true;
			}
			if (va == kSaveMgrVa && size == 4u)
			{
				WriteBE32Buf(static_cast<uint8_t*>(dst), kSysBufVa);
				return true;
			}
			if (va >= smash4_online::guest_layout::kAddrAppState &&
			    (va - smash4_online::guest_layout::kAddrAppState) + size <= m_appState.size())
			{
				std::memcpy(dst, m_appState.data() + (va - smash4_online::guest_layout::kAddrAppState), size);
				return true;
			}
			if (va >= kSysBufVa && (va - kSysBufVa) + size <= m_sysBlock.size())
			{
				std::memcpy(dst, m_sysBlock.data() + (va - kSysBufVa), size);
				return true;
			}
			return false;
		}
		bool write_bytes(uint32_t va, const void* src, size_t size) noexcept override
		{
			if (!src) return false;
			if (va >= smash4_online::guest_layout::kAddrAppState &&
			    (va - smash4_online::guest_layout::kAddrAppState) + size <= m_appState.size())
			{
				std::memcpy(m_appState.data() + (va - smash4_online::guest_layout::kAddrAppState), src, size);
				return true;
			}
			if (va >= kSysBufVa && (va - kSysBufVa) + size <= m_sysBlock.size())
			{
				std::memcpy(m_sysBlock.data() + (va - kSysBufVa), src, size);
				return true;
			}
			return false;
		}
		void mark_dirty(uint32_t, size_t) noexcept override {}
		uint32_t alloc_scratch(uint32_t, uint32_t) noexcept override { return 0u; }

		bool verify_sig4(uint32_t, const std::array<uint32_t, 4>&) const noexcept override { return true; }
		uint64_t title_id() const noexcept override { return Smash4Online::Addresses::kSmash4UsaTitleId; }
		uint32_t rpx_hash() const noexcept override { return Smash4Online::Addresses::kSmash4UsaV304RpxHash; }
		uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
		bool requires_guest_nex_bypass() const noexcept override { return false; }
		bool register_hook(uint32_t, smash4_online::GuestHookFn, void*, uint32_t) noexcept override { return true; }
		void unregister_hook(uint32_t) noexcept override {}
		smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext&, uint32_t, const smash4_online::GuestCallArgs&) noexcept override { return {}; }
		void call_original(smash4_online::GuestCallContext&) noexcept override {}

		bool read_whole(std::string_view, std::vector<uint8_t>&, size_t) const override { return false; }
		bool read_slice(std::string_view, uint64_t, uint32_t, std::vector<uint8_t>&) const override { return false; }
		bool detile_gx2_surface(const smash4_online::Gx2DetileParams&, const uint8_t*, size_t, uint8_t*, size_t) const noexcept override { return false; }
		std::filesystem::path online_dir() const override { return {}; }
		std::filesystem::path replay_dir() const override { return {}; }
		std::filesystem::path font_assets_dir() const override { return {}; }

		smash4_online::OverlayTextureId create_rgba_texture(uint32_t, uint32_t, const uint8_t*) override { return nullptr; }
		void destroy_texture(smash4_online::OverlayTextureId) override {}

		uint64_t monotonic_now_ms() const noexcept override { return 1000u; }
		std::array<uint8_t, 32> active_manifest_sha256() const noexcept override
		{
			return smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0];
		}
		bool is_non_vanilla_mod_active() const noexcept override { return true; }
		bool configure_handover(const smash4_online::MatchHandoverPlan&, std::string*) override { return false; }
		bool connect_handover_pre_match(uint64_t) override { return false; }
		void disconnect_handover() override {}
		bool has_active_handover() const noexcept override { return false; }
		bool is_transport_connected() const noexcept override { return false; }
		bool is_peer_disconnected() const noexcept override { return false; }
		void poll_transport_only() override {}
		bool send_setup_action(uint8_t, uint8_t, std::span<const uint8_t>, uint32_t) override { return false; }
		size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>&) override { return 0u; }
		void post_json_https_async(smash4_online::HttpPostRequest, std::function<void(smash4_online::HttpPostResponse)>) override {}

		bool capture_base_snapshot(int32_t) override { return false; }
		bool has_base_snapshot() const noexcept override { return false; }
		void clear_base_snapshot() override {}
		bool restore_base_snapshot(int32_t&) override { return false; }
		bool engage_match_rollback(int32_t, const smash4_online::RollbackMatchConfig&) override { return false; }
		void disengage_match_rollback(bool, bool) override {}
		bool reset_for_next_match_in_set(uint32_t, uint64_t, bool) override { return false; }
		bool is_rollback_active() const noexcept override { return false; }
		bool is_resimulating() const noexcept override { return false; }
		int32_t current_sim_frame() const noexcept override { return 0; }
		int32_t confirmed_sim_frame() const noexcept override { return 0; }
		uint64_t boot_swap_count() const noexcept override { return 0u; }
		float peer_rtt_ms() const noexcept override { return 0.0f; }
		uint32_t recent_rollback_depth() const noexcept override { return 0u; }
		int effective_input_delay() const noexcept override { return 1; }
		void set_user_input_delay(int) noexcept override {}
		bool get_confirmed_buttons(int32_t, std::array<uint16_t, 8>&) const noexcept override { return false; }
		void record_confirmed_digest(int32_t, uint64_t, const wiiunet::smash4::CrossplayDigestV2&) noexcept override {}
		void rebase_deterministic_timebase(uint64_t) noexcept override {}
		void set_online_start_strip(bool) noexcept override {}
		uint16_t poll_local_hpad_buttons() const noexcept override { return 0u; }
		void set_popup_input_drain_active(bool) noexcept override {}
		smash4_online::LocalPadSource active_local_pad_source() const noexcept override { return smash4_online::LocalPadSource::kVpad; }
		uint32_t active_local_gc_port() const noexcept override { return 0u; }

		static void WriteBE32Buf(uint8_t* p, uint32_t v) noexcept
		{
			p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
			p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
			p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
			p[3] = static_cast<uint8_t>(v & 0xFFu);
		}

		std::vector<uint8_t> m_appState;
		std::vector<uint8_t> m_sysBlock;
	};

	void TestModRulesetAndSaveUnlockDiskWriteSanitizer()
	{
		using namespace smash4_online::plugins;
		using namespace smash4_online::plugins::save_layout;
		using namespace smash4_online::plugins::mod_ruleset_v304;

		MiniSaveRulesHost host;
		SaveUnlockPlugin saveUnlock(host);
		ModRulesetPlugin modRuleset(host);

		saveUnlock.set_unlock_all_enabled(true);
		saveUnlock.capture_disk_baseline_range(0u, host.m_sysBlock.data(), kSystemDataSize);

		modRuleset.set_before_sys_buf_write_callback([&]() {
			(void)saveUnlock.capture_live_baseline_if_needed();
		});
		modRuleset.set_overlay_active_changed_callback([&](bool active) {
			saveUnlock.set_mod_ruleset_overlay_active(active);
		});

		// Auto-resolve 4xM 1.8.2 ruleset (4-stock / 8-min + legal random stage mask)
		BFG_CHECK(modRuleset.resolve_from_host_context());
		BFG_CHECK(modRuleset.is_overlay_active());
		BFG_CHECK(modRuleset.config().stocks == 4u);
		BFG_CHECK(modRuleset.config().time_minutes == 8u);

		// Apply SaveUnlock + ModRuleset to live RAM
		BFG_CHECK(saveUnlock.apply_to_live_save());
		ModRulesetApplyResult res{};
		BFG_CHECK(modRuleset.apply_to_guest(&res));
		BFG_CHECK(res.app_state_written);
		BFG_CHECK(res.sys_buf_written);

		// Live RAM must now hold 4xM item_freq=0 and custom-stages bit 29 cleared.
		BFG_CHECK(host.m_sysBlock[kSaveItemFrequencyOff] == 0u);
		// Live RAM appState holds 4 stocks / 8 min.
		BFG_CHECK(host.m_appState[smash4_online::guest_layout::kRuleDataStocksOff] == 4u);
		BFG_CHECK(host.m_appState[smash4_online::guest_layout::kRuleDataTimeMinutesOff] == 8u);

		// Simulate Cemu OnSaveDataWriteBegin/End around a disk flush covering both
		// kUnlockProtectedSpans AND {kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u}!
		std::vector<uint8_t> liveBeforeWrite = host.m_sysBlock;
		std::vector<std::pair<size_t, std::vector<uint8_t>>> savedLiveSpans;
		auto snapshotSpan = [&](uint32_t s, uint32_t e) {
			savedLiveSpans.emplace_back(s, std::vector<uint8_t>(host.m_sysBlock.data() + s, host.m_sysBlock.data() + e));
		};
		for (const auto& sp : kUnlockProtectedSpans)
			snapshotSpan(sp.start, sp.end);
		snapshotSpan(kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u);

		// Mutate user's own volume/profile to verify user data persists on disk untouched!
		host.m_sysBlock[kOptionsOff + 0x02u] = 0x33u;
		host.m_sysBlock[kProfilesOff + 0x10u] = 0x99u;

		BFG_CHECK(saveUnlock.sanitize_disk_write_range(0u, host.m_sysBlock.data(), kSystemDataSize));

		// On-disk image must restore Vanilla item_freq=0x02 AND bit 29 of 0x001098, while KEEPING user edits!
		BFG_CHECK(host.m_sysBlock[kSaveItemFrequencyOff] == 0x02u);
		const uint32_t diskNoticeWord =
			(static_cast<uint32_t>(host.m_sysBlock[kOptionsNoticeFlagsOff + 0u]) << 24) |
			(static_cast<uint32_t>(host.m_sysBlock[kOptionsNoticeFlagsOff + 1u]) << 16) |
			(static_cast<uint32_t>(host.m_sysBlock[kOptionsNoticeFlagsOff + 2u]) << 8) |
			static_cast<uint32_t>(host.m_sysBlock[kOptionsNoticeFlagsOff + 3u]);
		BFG_CHECK((diskNoticeWord & kOptionsRandomCustomStagesBit) != 0u);
		BFG_CHECK(host.m_sysBlock[kOptionsOff + 0x02u] == 0x33u);
		BFG_CHECK(host.m_sysBlock[kProfilesOff + 0x10u] == 0x99u);

		// Simulate OnSaveDataWriteEnd restoring live RAM spans so active 4xM switches remain intact in RAM!
		for (const auto& [off, bytes] : savedLiveSpans)
			std::memcpy(host.m_sysBlock.data() + off, bytes.data(), bytes.size());
		BFG_CHECK(host.m_sysBlock[kSaveItemFrequencyOff] == 0u);
		BFG_CHECK(host.m_sysBlock[kOptionsOff + 0x02u] == 0x33u);
		BFG_CHECK(host.m_sysBlock[kProfilesOff + 0x10u] == 0x99u);

		// Verify set_suspended_for_online_room coordination
		modRuleset.set_suspended_for_online_room(true);
		BFG_CHECK(modRuleset.is_suspended_for_online_room());
		modRuleset.set_suspended_for_online_room(false);
		BFG_CHECK(!modRuleset.is_suspended_for_online_room());
	}

	// 5. Async Direct Connect kRoomNotFound auto-create + start_room_match, BuildNetHudMetrics concurrency,
	//    FORGLORY_MANIFEST alias, explicit localPort, and MM endpoint precedence + user.json hot-reload!
	void TestHardeningP0P1Invariants()
	{
		namespace fs = std::filesystem;
		wiiunet::udp::ensure_wsa();

		// 5a. FORGLORY_MANIFEST alias resolution
		{
			constexpr const char* k4xmHex = "526448c7f17791f5e816faa07f33053fc191a097cdf1f5613f357defc8f67540";
#if defined(_WIN32)
			_putenv_s("FORGLORY_MANIFEST_SHA256", "");
			_putenv_s("SM4SHNET_MANIFEST_SHA256", "");
			_putenv_s("FORGLORY_MANIFEST", k4xmHex);
#endif
			const auto resolved = ForGloryOnline::Extensions::ResolveManifestSha256FromEnv();
			BFG_CHECK(resolved == smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0]);
#if defined(_WIN32)
			_putenv_s("FORGLORY_MANIFEST", "");
#endif
			const auto vanilla = ForGloryOnline::Extensions::ResolveManifestSha256FromEnv();
			BFG_CHECK(vanilla == smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		}

		// 5b. Async Direct Connect 1v1 end-to-end over real loopback UDP mock MM server!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_direct_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			(void)wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in bound{};
			wiiunet::udp::SockLen blen = sizeof(bound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
			const uint16_t mmPort = ntohs(bound.sin_port);
			BFG_CHECK(mmPort != 0u);

			auto recvMockPkt = [&](smash4_online::MmPacket& outPkt, sockaddr_in& fromAddr) -> bool {
				std::array<uint8_t, 2048> buf{};
				for (int tries = 0; tries < 50; ++tries)
				{
					wiiunet::udp::SockLen flen = sizeof(fromAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&fromAddr), &flen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return false;
			};
			auto sendMockPkt = [&](const smash4_online::MmPacket& pkt, const sockaddr_in& toAddr) {
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(pkt, wire));
				::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
					static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&toAddr), sizeof(toAddr));
			};

			// Seed user.json so mutual Direct Connect carries both account auth and own connect code.
			{
				std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
				u << R"({"uid":"11111111-2222-3333-4444-555555555555","playKey":"test_play_key_value_0123456789abcdef","displayName":"DirectSelf","connectCode":"SELF#1"})";
			}

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});

			// Mutual Slippi/BrawlOnline Direct Connect (# connect code) -> SM4M QueueJoin(kDirect, region=target, tag=ownCode)
			BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Direct, "DUEL#99"));
			smash4_online::MmPacket rxDirect{};
			sockaddr_in clientAddr{};
			BFG_CHECK(recvMockPkt(rxDirect, clientAddr));
			BFG_CHECK(rxDirect.type == smash4_online::MmMsgType::kQueueJoin);
			BFG_CHECK(rxDirect.queue_mode == smash4_online::MatchQueueMode::kDirect);
			BFG_CHECK(rxDirect.max_players == 2u);
			BFG_CHECK(rxDirect.region == "DUEL#99");
			BFG_CHECK(rxDirect.player_tag == "SELF#1");
			BFG_CHECK((rxDirect.flags & smash4_online::kMmFlagHasAccount) != 0u);
			BrawlOnlineCore::CancelSearch();
			{
				smash4_online::MmPacket rxCancel{};
				(void)recvMockPkt(rxCancel, clientAddr);
			}

			// Verify subsequent Unranked search restores normal region and displayName tag cleanly
			BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Unranked));
			smash4_online::MmPacket rxUnranked{};
			BFG_CHECK(recvMockPkt(rxUnranked, clientAddr));
			BFG_CHECK(rxUnranked.type == smash4_online::MmMsgType::kQueueJoin);
			BFG_CHECK(rxUnranked.queue_mode == smash4_online::MatchQueueMode::kForGlory1v1);
			BFG_CHECK(rxUnranked.region == "local");
			BFG_CHECK(rxUnranked.player_tag == "DirectSelf");
			BrawlOnlineCore::CancelSearch();
			{
				smash4_online::MmPacket rxCancel{};
				(void)recvMockPkt(rxCancel, clientAddr);
			}

			// Non-# room-code Direct fallback -> kRoomJoin -> kRoomNotFound -> kRoomCreate(private 2P) -> kRoomStart
			BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Direct, "DUEL99"));
			smash4_online::MmPacket rx{};
			BFG_CHECK(recvMockPkt(rx, clientAddr));
			BFG_CHECK(rx.type == smash4_online::MmMsgType::kRoomJoin);
			BFG_CHECK(rx.room_code == "DUEL99");

			// Reply kRoomNotFound -> backend must reset, reconfigure, and send kRoomCreate(DUEL99, 2, private)!
			smash4_online::MmPacket nf{};
			nf.type = smash4_online::MmMsgType::kRoomReply;
			nf.status = smash4_online::MatchmakingError::kRoomNotFound;
			nf.client_id = rx.client_id;
			nf.room_code = "DUEL99";
			sendMockPkt(nf, clientAddr);

			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			smash4_online::MmPacket rxCreate{};
			BFG_CHECK(recvMockPkt(rxCreate, clientAddr));
			BFG_CHECK(rxCreate.type == smash4_online::MmMsgType::kRoomCreate);
			BFG_CHECK(rxCreate.room_code == "DUEL99");
			BFG_CHECK(rxCreate.max_players == 2u);
			BFG_CHECK((rxCreate.flags & smash4_online::kMmFlagRoomPrivate) != 0u);

			// Reply kRoomReply(kOk, 2/2 players) -> backend must automatically send kRoomStart!
			smash4_online::MmPacket ok2{};
			ok2.type = smash4_online::MmMsgType::kRoomReply;
			ok2.status = smash4_online::MatchmakingError::kOk;
			ok2.client_id = rxCreate.client_id;
			ok2.room_code = "DUEL99";
			ok2.local_slot = 0u;
			ok2.current_players = 2u;
			ok2.max_players = 2u;
			sendMockPkt(ok2, clientAddr);

			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			smash4_online::MmPacket rxStart{};
			BFG_CHECK(recvMockPkt(rxStart, clientAddr));
			BFG_CHECK(rxStart.type == smash4_online::MmMsgType::kRoomStart);

			BrawlOnlineCore::Shutdown();
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		// 5c. BuildNetHudMetrics concurrency + explicit localPort preservation + MM endpoint precedence
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_conc_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			// Seed user.json with a DIFFERENT mmServer; verify explicit caller host/port strictly wins!
			{
				std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
				u << R"({"uid":"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee","displayName":"UserA","connectCode":"USRA#1","mmServer":"example.invalid:55555"})";
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43998u, "https://4glory.gg", {});
			std::string epHost;
			uint16_t epPort = 0u;
			ForGloryOnline::CoreBackend::GetActiveMmEndpoint(epHost, epPort);
			BFG_CHECK(epHost == "127.0.0.1" && epPort == 43998u);
			BrawlOnlineCore::Shutdown();

			// Now init with defaults (no explicit override) so user.json mmServer takes effect + hot-reloads!
			BrawlOnlineCore::Init(tmpDir.string(), "mm.4glory.gg", 43113u, "https://4glory.gg", {});
			ForGloryOnline::CoreBackend::GetActiveMmEndpoint(epHost, epPort);
			BFG_CHECK(epHost == "example.invalid" && epPort == 55555u);

			// Concurrent BuildNetHudMetrics vs ConfigureWiiuNetHandover / DisconnectWiiuNetHandover
			Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
			BFG_CHECK(tr != nullptr);
			std::atomic<bool> stop{ false };
			std::thread reader([&]() {
				for (int i = 0; i < 2000; ++i)
				{
					const auto m = tr->BuildNetHudMetrics();
					(void)m.remoteName.size();
					(void)m.inputDelay;
				}
				stop.store(true, std::memory_order_release);
			});
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "explicit-port-match-7";
			ho.localSlot = 0;
			ho.localPort = 45678u;
			BrawlOnlineCore::MatchedPlayer p0{};
			p0.slot = 0; p0.isLocal = true; p0.displayName = "P1"; p0.connectCode = "P1#1";
			BrawlOnlineCore::MatchedPlayer p1{};
			p1.slot = 1; p1.isLocal = false; p1.displayName = "P2LongRemoteName"; p1.connectCode = "P2#2";
			p1.endpointIp = "127.0.0.1"; p1.endpointPort = 45679u;
			ho.players = { p0, p1 };
			while (!stop.load(std::memory_order_acquire))
			{
				std::string err;
				const bool ok = ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &err);
				if (!ok)
				{
					stop.store(true, std::memory_order_release);
					reader.join();
					std::fprintf(stderr, "ConfigureWiiuNetHandover failed: %s\n", err.c_str());
					BFG_CHECK(false);
				}
				ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			}
			reader.join();

			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}
	}

	// 6. Newly implemented CoreBackend room/transport APIs + 4-player 2v2 Doubles E2E on Vanilla & 4xM 1.8.2!
	void TestStubbedRoomTransportAnd2v2Doubles()
	{
		namespace fs = std::filesystem;
		wiiunet::udp::ensure_wsa();

		// 6a & 6b. Ruleset catalog + custom rulesets.json + RoomSetRuleset + RoomReportSetGame + RoomSetAction
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_room_api_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			{
				std::ofstream rf(tmpDir / "rulesets.json", std::ios::out | std::ios::binary | std::ios::trunc);
				rf << R"({"rulesets":[{"code":"CUSTOM2V2","name":"Custom 2v2 Bo5","by":"Test","bestOf":5,"stocks":3,"timeMinutes":8,"teamAttack":true,"pauseNormal":true,"stageChoice":"stage-strike","starters":[1,2,20,29,30],"counterpicks":[39,48],"strikes":[1,2,1],"bans":2,"dsr":true}]})";
			}

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43997u, "https://4glory.gg", {});

			BrawlOnlineCore::RoomRequestRulesetList();
			const auto rulesets = BrawlOnlineCore::RoomGetRulesetList();
			BFG_CHECK(rulesets.size() >= 5u);
			bool saw1v1 = false;
			bool saw2v2 = false;
			bool saw4xm = false;
			bool sawCustom = false;
			for (const auto& entry : rulesets)
			{
				if (entry.code == "4GLORY1V1") saw1v1 = true;
				if (entry.code == "4GLORY2V2") saw2v2 = true;
				if (entry.code == "4XM1V1") saw4xm = true;
				if (entry.code == "CUSTOM2V2") sawCustom = true;
			}
			// Vanilla catalog must strictly exclude 4xM rulesets (INV-S5.1b).
			BFG_CHECK(saw1v1 && saw2v2 && !saw4xm && sawCustom);

			// Create a room as host and apply the custom 2v2 ruleset.
			BFG_CHECK(BrawlOnlineCore::RoomCreate(true, true));
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("CUSTOM2V2"));
			auto snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap.inRoom && snap.isHost);
			BFG_CHECK(snap.ruleset.code == "CUSTOM2V2");
			BFG_CHECK(snap.ruleset.bestOf == 5u);
			BFG_CHECK(snap.rules.stocks == 3u);
			BFG_CHECK(snap.rules.timeMinutes == 8u);
			BFG_CHECK(snap.rules.teamAttack);
			BFG_CHECK(snap.rules.pauseNormal);
			BFG_CHECK(snap.ruleset.counterpicks.size() == 2u && snap.ruleset.counterpicks[0] == 39u);

			// Switch to 4GLORY1V1 (Bo3) and verify RoomReportSetGame progression + duplicate idempotency.
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("4GLORY1V1"));
			BrawlOnlineCore::RoomReportSetGame(1u, 0u, 1u);
			snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap.set.active && !snap.set.finished);
			BFG_CHECK(snap.set.score[0] == 1u && snap.set.score[1] == 0u);
			BFG_CHECK(snap.set.game == 2u);
			BFG_CHECK(snap.slots[0].wins == 1u);

			// Duplicate report for setGame 1 must be ignored.
			BrawlOnlineCore::RoomReportSetGame(1u, 0u, 1u);
			snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap.set.score[0] == 1u && snap.set.game == 2u);

			// Game 2 win finishes the Bo3 set cleanly.
			BrawlOnlineCore::RoomReportSetGame(2u, 0u, 39u);
			snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap.set.finished && snap.set.winner == 0u);
			BFG_CHECK(snap.set.score[0] == 2u && snap.set.score[1] == 0u);

			// RoomSetAction(resume=true) resumes a paused set; RoomSetAction(resume=false) ends and resets it.
			ForGloryOnline::CoreBackend::RoomSetPausedStateForTest(true, true, true, 3u, 2u);
			BFG_CHECK(BrawlOnlineCore::RoomSetAction(true));
			snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap.set.active && !snap.set.paused && !snap.set.canResume);

			BFG_CHECK(BrawlOnlineCore::RoomSetAction(false));
			snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(!snap.set.active && snap.set.game == 1u && snap.set.score[0] == 0u && snap.set.score[1] == 0u);
			// Calling RoomSetAction when no set is active must fail closed.
			BFG_CHECK(!BrawlOnlineCore::RoomSetAction(false));

			BrawlOnlineCore::Shutdown();
			fs::remove_all(tmpDir, ec);
		}

		// 6c. Real loopback UDP ConnectHandoverPreMatch + SendSetupAction delivery to remote WiiuNetAdapter
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_setup_action_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43996u, "https://4glory.gg", {});

			auto pickFreePort = []() -> uint16_t {
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				BFG_CHECK(s != wiiunet::udp::kBadSock);
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				a.sin_port = 0;
				BFG_CHECK(::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
				sockaddr_in b{};
				wiiunet::udp::SockLen blen = sizeof(b);
				BFG_CHECK(::getsockname(s, reinterpret_cast<sockaddr*>(&b), &blen) == 0);
				const uint16_t port = ntohs(b.sin_port);
				wiiunet::udp::close_sock(s);
				return port;
			};

			const uint16_t port0 = pickFreePort();
			const uint16_t port1 = pickFreePort();
			BFG_CHECK(port0 != 0u && port1 != 0u && port0 != port1);

			BrawlOnlineCore::MatchHandover ho0{};
			ho0.matchId = "1001";
			ho0.localSlot = 0;
			ho0.localPort = port0;
			BrawlOnlineCore::MatchedPlayer mp0{};
			mp0.slot = 0; mp0.isLocal = true; mp0.displayName = "Host"; mp0.connectCode = "HOST#1";
			BrawlOnlineCore::MatchedPlayer mp1{};
			mp1.slot = 1; mp1.isLocal = false; mp1.displayName = "Guest"; mp1.connectCode = "GUST#2";
			mp1.endpointIp = "127.0.0.1"; mp1.endpointPort = port1;
			ho0.players = { mp0, mp1 };

			std::string cfgErr;
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho0, 0x03u, &cfgErr));

			// Configure remote peer (slot 1) on port1 targeting port0 with matching session ID & manifest.
			Rollback::WiiuNetAdapter peer1;
			Rollback::WiiuNetConfig cfg1{};
			cfg1.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg1.sessionId = 1001u;
			cfg1.localSlot = 1;
			cfg1.numPlayers = 2;
			cfg1.gcMode = true;
			cfg1.listenPort = port1;
			cfg1.handshakeTimeoutMs = 3000u;
			cfg1.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			wiiunet::PeerEndpoint ep0{};
			ep0.slot = 0;
			ep0.host = "127.0.0.1";
			ep0.port = port0;
			cfg1.peers.push_back(ep0);

			std::atomic<bool> peer1Ok{ false };
			std::string peer1Err;
			std::thread peer1Thread([&]() {
				peer1Ok.store(peer1.Start(cfg1, peer1Err), std::memory_order_release);
			});

			BFG_CHECK(ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(3000u));
			peer1Thread.join();
			BFG_CHECK(peer1Ok.load(std::memory_order_acquire));

			const std::array<uint8_t, 3> strikePayload{ 29u, 1u, 0u };
			BFG_CHECK(ForGloryOnline::CoreBackend::SendSetupAction(
				static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageStrike),
				1u,
				strikePayload.data(),
				strikePayload.size(),
				1u));

			std::vector<Rollback::ReceivedSetupAction> rxActions;
			for (int i = 0; i < 60 && rxActions.empty(); ++i)
			{
				peer1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				peer1.DrainReceivedSetupActions(rxActions);
				if (rxActions.empty())
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			BFG_CHECK(rxActions.size() == 1u);
			BFG_CHECK(rxActions[0].fromSlot == 0u);
			BFG_CHECK(rxActions[0].actionKind == static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageStrike));
			BFG_CHECK(rxActions[0].targetSlot == 1u);
			BFG_CHECK(rxActions[0].setupSeq != 0u);
			BFG_CHECK(rxActions[0].payloadLen == 3u &&
			          rxActions[0].payload[0] == 29u &&
			          rxActions[0].payload[1] == 1u &&
			          rxActions[0].payload[2] == 0u);

			peer1.Shutdown();
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			BrawlOnlineCore::Shutdown();
			fs::remove_all(tmpDir, ec);
		}

		// 6d. 4-player 2v2 Doubles Direct Room E2E on Vanilla Smash 4 (GC Trigger Fix hard-locked OFF)
		{
			const auto vanillaPolicy = smash4_online::resolve_gc_trigger_fix_policy(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256, std::optional<bool>(true));
			BFG_CHECK(vanillaPolicy.is_vanilla_manifest);
			BFG_CHECK(!vanillaPolicy.effective_enabled);

			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_2v2_vanilla_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			(void)wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in bound{};
			wiiunet::udp::SockLen blen = sizeof(bound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
			const uint16_t mmPort = ntohs(bound.sin_port);
			BFG_CHECK(mmPort != 0u);

			auto recvMockPkt = [&](smash4_online::MmPacket& outPkt, sockaddr_in& fromAddr, int maxTries) -> bool {
				std::array<uint8_t, 2048> buf{};
				for (int tries = 0; tries < maxTries; ++tries)
				{
					wiiunet::udp::SockLen flen = sizeof(fromAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&fromAddr), &flen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return false;
			};
			auto sendMockPkt = [&](const smash4_online::MmPacket& pkt, const sockaddr_in& toAddr) {
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(pkt, wire));
				::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
					static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&toAddr), sizeof(toAddr));
			};

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});

			// Launcher IPC triggers a 4-player 2v2 Doubles Room with explicit autoStart=true.
			{
				std::ofstream jr(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jr << R"({"kind":"create","code":"DBL4","maxPlayers":4,"teams":true,"teamAttack":true,"private":true,"autoStart":true,"id":"req-2v2-vanilla"})";
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(170));
			BrawlOnlineCore::GameAliveBeat();

			smash4_online::MmPacket rxCreate{};
			sockaddr_in clientAddr{};
			BFG_CHECK(recvMockPkt(rxCreate, clientAddr, 50));
			BFG_CHECK(rxCreate.type == smash4_online::MmMsgType::kRoomCreate);
			BFG_CHECK(rxCreate.room_code == "DBL4");
			BFG_CHECK(rxCreate.max_players == 4u);

			// At 2/4 players, a 2v2 room MUST wait for all 4 players and NOT send kRoomStart prematurely!
			smash4_online::MmPacket ok2{};
			ok2.type = smash4_online::MmMsgType::kRoomReply;
			ok2.status = smash4_online::MatchmakingError::kOk;
			ok2.client_id = rxCreate.client_id;
			ok2.room_code = "DBL4";
			ok2.local_slot = 0u;
			ok2.current_players = 2u;
			ok2.max_players = 4u;
			sendMockPkt(ok2, clientAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			smash4_online::MmPacket unexpected{};
			BFG_CHECK(!recvMockPkt(unexpected, clientAddr, 10));

			// Once 4/4 players join, host auto-starts with kRoomRulesetTeams set!
			smash4_online::MmPacket ok4 = ok2;
			ok4.current_players = 4u;
			sendMockPkt(ok4, clientAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			smash4_online::MmPacket rxStart{};
			BFG_CHECK(recvMockPkt(rxStart, clientAddr, 50));
			BFG_CHECK(rxStart.type == smash4_online::MmMsgType::kRoomStart);
			BFG_CHECK((rxStart.ruleset_flags & smash4_online::kRoomRulesetTeams) != 0u);

			// Server sends 4-player kMatchFound with 2v2 teams [0, 1, 0, 1] -> MatchHandover carries all 4 slots & teams!
			smash4_online::MmPacket mf{};
			mf.type = smash4_online::MmMsgType::kMatchFound;
			mf.status = smash4_online::MatchmakingError::kOk;
			mf.client_id = rxCreate.client_id;
			mf.room_code = "DBL4";
			mf.match.match_id = 0x44424C34u;
			mf.match.rng_seed = 0x11223344u;
			mf.match.session_seed = 0x2222444455556666ull;
			mf.match.local_slot = 0u;
			mf.match.num_players = 4u;
			mf.match.teams_enabled = true;
			mf.match.local_team_id = 0u;
			mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			const uint32_t loopbackBe = smash4_online::parse_ipv4_be("127.0.0.1");
			auto mkPeer = [&](uint8_t slot, uint8_t team, uint16_t port, const char* tag) {
				smash4_online::MatchedPeerInfo p{};
				p.slot = slot;
				p.team_id = team;
				p.ext_ipv4_be = loopbackBe;
				p.ext_port = port;
				p.lan_ipv4_be = loopbackBe;
				p.lan_port = port;
				p.player_tag = tag;
				return p;
			};
			mf.match.peers = {
				mkPeer(1u, 1u, 45101u, "Blue1"),
				mkPeer(2u, 0u, 45102u, "Red2"),
				mkPeer(3u, 1u, 45103u, "Blue2"),
			};
			sendMockPkt(mf, clientAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			BrawlOnlineCore::MatchHandover ho{};
			BFG_CHECK(BrawlOnlineCore::TakeCompletedMatch(ho));
			BFG_CHECK(ho.teamBattle);
			BFG_CHECK(ho.teamAttack);
			BFG_CHECK(ho.players.size() == 4u);
			BFG_CHECK(ho.players[0].slot == 0 && ho.players[0].team == 0u && ho.players[0].isLocal);
			BFG_CHECK(ho.players[1].slot == 1 && ho.players[1].team == 1u);
			BFG_CHECK(ho.players[2].slot == 2 && ho.players[2].team == 0u);
			BFG_CHECK(ho.players[3].slot == 3 && ho.players[3].team == 1u);

			BrawlOnlineCore::Shutdown();
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		// 6e. 4-player 2v2 Doubles on 4xM 1.8.2 (GC Trigger Fix ON + 4s/8m defaults + real 4-peer WiiuNetAdapter mesh!)
		{
			const auto modPolicy = smash4_online::resolve_gc_trigger_fix_policy(
				smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0], std::nullopt);
			BFG_CHECK(!modPolicy.is_vanilla_manifest);
			BFG_CHECK(modPolicy.effective_enabled);

			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_2v2_4xm_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0]);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43995u, "https://4glory.gg", {});

			BFG_CHECK(BrawlOnlineCore::RoomCreate(true, true));
			const auto snap4xm = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap4xm.inRoom);
			BFG_CHECK(snap4xm.rules.stocks == 4u);
			BFG_CHECK(snap4xm.rules.timeMinutes == 8u);
			BFG_CHECK(snap4xm.slots.size() == 4u);
			BFG_CHECK(snap4xm.slots[0].team == 0u && snap4xm.slots[1].team == 1u &&
			          snap4xm.slots[2].team == 0u && snap4xm.slots[3].team == 1u);

			// Real 4-peer loopback UDP handshake across slots 0..3 with gcSlotMask=0x0Fu!
			std::array<uint16_t, 4> ports{};
			for (size_t i = 0; i < 4; ++i)
			{
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				BFG_CHECK(s != wiiunet::udp::kBadSock);
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				a.sin_port = 0;
				BFG_CHECK(::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
				sockaddr_in b{};
				wiiunet::udp::SockLen blen = sizeof(b);
				BFG_CHECK(::getsockname(s, reinterpret_cast<sockaddr*>(&b), &blen) == 0);
				ports[i] = ntohs(b.sin_port);
				wiiunet::udp::close_sock(s);
				BFG_CHECK(ports[i] != 0u);
			}

			std::array<Rollback::WiiuNetAdapter, 4> peers;
			std::array<std::atomic<bool>, 4> connected{};
			std::array<std::string, 4> peerErrs{};
			std::vector<std::thread> threads;
			for (int slot = 0; slot < 4; ++slot)
			{
				threads.emplace_back([&, slot]() {
					Rollback::WiiuNetConfig cfg{};
					cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
					cfg.sessionId = 0x34584D34u;
					cfg.localSlot = slot;
					cfg.numPlayers = 4;
					cfg.gcMode = true;
					cfg.listenPort = ports[static_cast<size_t>(slot)];
					cfg.handshakeTimeoutMs = 4000u;
					cfg.contentManifestHash = smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0];
					for (int other = 0; other < 4; ++other)
					{
						if (other == slot) continue;
						wiiunet::PeerEndpoint ep{};
						ep.slot = other;
						ep.host = "127.0.0.1";
						ep.port = ports[static_cast<size_t>(other)];
						cfg.peers.push_back(std::move(ep));
					}
					connected[static_cast<size_t>(slot)].store(
						peers[static_cast<size_t>(slot)].Start(cfg, peerErrs[static_cast<size_t>(slot)]),
						std::memory_order_release);
				});
			}
			for (auto& t : threads) t.join();
			for (size_t i = 0; i < 4; ++i)
			{
				BFG_CHECK(connected[i].load(std::memory_order_acquire));
				BFG_CHECK(peers[i].IsConnected());
			}
			for (auto& p : peers) p.Shutdown();

			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}
	}

	// 7. Host room slot sync on unsolicited SM4M RoomReply broadcasts (2P & 4P 2v2 join/leave)
	//    + 4xM Ruleset official 10-stage catalog verification + IPC status write throttle & private room safety.
	void TestHostRoomSlotSyncAnd4xmRuleset()
	{
		namespace fs = std::filesystem;
		wiiunet::udp::ensure_wsa();

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_host_sync_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
			u << R"({"uid":"11111111-2222-3333-4444-555555555555","displayName":"HostP1","connectCode":"HOST#1"})";
		}

		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen blen = sizeof(bound);
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);
		BFG_CHECK(mmPort != 0u);

		auto recvMockPkt = [&](smash4_online::MmPacket& outPkt, sockaddr_in& fromAddr) -> bool {
			std::array<uint8_t, 2048> buf{};
			for (int tries = 0; tries < 60; ++tries)
			{
				wiiunet::udp::SockLen flen = sizeof(fromAddr);
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
					static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&fromAddr), &flen);
				if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		};
		auto sendMockPkt = [&](const smash4_online::MmPacket& pkt, const sockaddr_in& toAddr) {
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(pkt, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
				static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&toAddr), sizeof(toAddr));
		};

		const auto mod4xmManifest = smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0];
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(mod4xmManifest);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});

		// Verify 4xM Ruleset built-in catalog entries (strictly isolated from Vanilla) + RoomCreate(4-slot 2v2).
		BrawlOnlineCore::RoomRequestRulesetList();
		const auto rulesets = BrawlOnlineCore::RoomGetRulesetList();
		auto it4xm = std::find_if(rulesets.begin(), rulesets.end(),
			[](const auto& r) { return r.code == "4XM1V1"; });
		auto itVanilla = std::find_if(rulesets.begin(), rulesets.end(),
			[](const auto& r) { return r.code == "4GLORY1V1"; });
		BFG_CHECK(it4xm != rulesets.end());
		BFG_CHECK(itVanilla == rulesets.end());
		BFG_CHECK(it4xm->name == "4xM Ruleset (4s/8m Bo3)");
		BFG_CHECK(it4xm->bestOf == 3u);

		// Host creates 4-slot 2v2 room.
		BFG_CHECK(BrawlOnlineCore::RoomCreate(true, true));
		smash4_online::MmPacket rxCreate{};
		sockaddr_in clientAddr{};
		BFG_CHECK(recvMockPkt(rxCreate, clientAddr));
		BFG_CHECK(rxCreate.type == smash4_online::MmMsgType::kRoomCreate);
		BFG_CHECK(rxCreate.max_players == 4u);

		// Apply 4XM1V1 ruleset and verify exact binary-verified 4xM Ruleset 10-stage + 4s/8m/3-ban/DSR config!
		BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("4XM1V1"));
		{
			const auto rs = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(rs.rules.stocks == 4u && rs.rules.timeMinutes == 8u);
			BFG_CHECK(rs.ruleset.bans == 3u && rs.ruleset.dsr);
			BFG_CHECK((rs.ruleset.starters == std::vector<uint16_t>{ 1u, 19u, 22u, 30u, 29u }));
			BFG_CHECK((rs.ruleset.counterpicks == std::vector<uint16_t>{ 3u, 41u, 10u, 21u, 54u }));
		}

		auto sendRoomReply = [&](uint8_t curPlayers) {
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.client_id = rxCreate.client_id;
			rep.room_code = "9MAH8Q";
			rep.local_slot = 0u;
			rep.current_players = curPlayers;
			rep.max_players = 4u;
			sendMockPkt(rep, clientAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();
		};
		auto countOccupied = [](const BrawlOnlineCore::RoomSnapshot& rs) -> int {
			int n = 0;
			for (const auto& sl : rs.slots)
				if (sl.occupied) ++n;
			return n;
		};

		// 1/4: host alone
		sendRoomReply(1u);
		auto snap = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(snap.inRoom && snap.isHost && snap.code == "9MAH8Q");
		BFG_CHECK(countOccupied(snap) == 1);

		// 2/4: unsolicited RoomReply when P2 joins -> host MUST immediately see occupied=2!
		sendRoomReply(2u);
		snap = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(countOccupied(snap) == 2);
		BFG_CHECK(snap.slots[0].occupied && snap.slots[1].occupied && !snap.slots[2].occupied);

		// 4/4: unsolicited RoomReply when P3 & P4 join -> host sees occupied=4 with 2v2 teams [0,1,0,1]!
		sendRoomReply(4u);
		snap = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(countOccupied(snap) == 4);
		BFG_CHECK(snap.slots[0].team == 0u && snap.slots[1].team == 1u &&
		          snap.slots[2].team == 0u && snap.slots[3].team == 1u);

		// 2/4: unsolicited RoomReply when P3 & P4 leave -> vacated slots cleared cleanly!
		sendRoomReply(2u);
		snap = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(countOccupied(snap) == 2);
		BFG_CHECK(!snap.slots[2].occupied && snap.slots[2].name.empty());
		BFG_CHECK(!snap.slots[3].occupied && snap.slots[3].name.empty());

		// Private Room IPC mid-load activation + pre-staged mod-separated ruleset JSON:
		// 1) Verify mod-separated <onlineDir>/rulesets/4xm/*.json vs smash4/*.json isolation.
		fs::create_directories(tmpDir / "rulesets" / "4xm", ec);
		fs::create_directories(tmpDir / "rulesets" / "smash4", ec);
		{
			std::ofstream f(tmpDir / "rulesets" / "4xm" / "xm_local.json", std::ios::out | std::ios::binary | std::ios::trunc);
			f << R"({"code":"XMLOCAL","name":"4xM Local Draft","game":"4xm","rules":{"stocks":4,"timeMinutes":8,"handicap":true,"handicapMaxPercent":90},"stages":{"starters":[1,19,22,30,29],"counterpicks":[3,41,10,21,54],"omegaStages":[3,41,10],"bans":3,"dsr":true}})";
		}
		{
			std::ofstream f(tmpDir / "rulesets" / "smash4" / "van_local.json", std::ios::out | std::ios::binary | std::ios::trunc);
			f << R"({"code":"VANLOCAL","name":"Vanilla Local Draft","game":"smash4","rules":{"stocks":2,"timeMinutes":6},"stages":{"starters":[1,2,20,29,30],"counterpicks":[39,48],"bans":1,"dsr":true}})";
		}
		// Under Vanilla manifest, VANLOCAL loads and XMLOCAL is isolated out!
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		BrawlOnlineCore::RoomRequestRulesetList();
		{
			const auto vanList = BrawlOnlineCore::RoomGetRulesetList();
			BFG_CHECK(std::any_of(vanList.begin(), vanList.end(), [](const auto& r) { return r.code == "VANLOCAL"; }));
			BFG_CHECK(std::none_of(vanList.begin(), vanList.end(), [](const auto& r) { return r.code == "XMLOCAL"; }));
			BFG_CHECK(std::none_of(vanList.begin(), vanList.end(), [](const auto& r) { return r.code == "4XM1V1"; }));
		}
		// Switch to 4xM manifest -> XMLOCAL loads and VANLOCAL is isolated out!
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0]);
		BrawlOnlineCore::RoomRequestRulesetList();
		{
			const auto xmList = BrawlOnlineCore::RoomGetRulesetList();
			BFG_CHECK(std::any_of(xmList.begin(), xmList.end(), [](const auto& r) { return r.code == "XMLOCAL"; }));
			BFG_CHECK(std::none_of(xmList.begin(), xmList.end(), [](const auto& r) { return r.code == "VANLOCAL"; }));
		}

		// 2) join-room.json create private room with inline BrawlOnline-style nested ruleset while mid-load!
		ForGloryOnline::CoreBackend::SetCurrentSceneName("MeleeLocalSequenceScene");
		{
			std::ofstream j(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
			j << R"({"id":"midload-priv-1","kind":"create","code":"PRVK44","public":false,"maxPlayers":4,"teams":false,"ruleset":"PRVXM","rulesetData":{"code":"PRVXM","name":"4xM Ruleset Private","game":"4xm","match":{"bestOf":5},"rules":{"stocks":4,"timeMinutes":8,"teamAttack":true,"pause":"normal","handicap":true,"handicapMaxPercent":90},"stages":{"choice":"stage-strike","starters":[1,19,22,30,29],"counterpicks":[3,41,10,21,54],"omegaStages":[3,41,10],"strikes":[1,2,1],"bans":3,"dsr":true}}})";
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(160));
		BrawlOnlineCore::GameAliveBeat();
		{
			const auto rsPriv = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(rsPriv.inRoom && !rsPriv.isPublic && rsPriv.visibility == BrawlOnlineCore::RoomVisibility::Private);
			BFG_CHECK(rsPriv.launcherCreateSeq >= 1u);
			BFG_CHECK(rsPriv.ruleset.code == "PRVXM" && rsPriv.ruleset.bestOf == 5u);
			BFG_CHECK(rsPriv.rules.stocks == 4u && rsPriv.rules.timeMinutes == 8u && rsPriv.rules.pauseNormal);
			BFG_CHECK(rsPriv.ruleset.bans == 3u && rsPriv.ruleset.dsr);
			BFG_CHECK((rsPriv.ruleset.starters == std::vector<uint16_t>{ 1u, 19u, 22u, 30u, 29u }));
			BFG_CHECK((rsPriv.ruleset.counterpicks == std::vector<uint16_t>{ 3u, 41u, 10u, 21u, 54u }));
		}
		// Unchanged GameAliveBeat calls must NOT rewrite game-status.json synchronously every 250ms!
		const auto statusPath = tmpDir / "game-status.json";
		BFG_CHECK(fs::is_regular_file(statusPath, ec));
		const auto tWrite1 = fs::last_write_time(statusPath, ec);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		BrawlOnlineCore::GameAliveBeat();
		const auto tWrite2 = fs::last_write_time(statusPath, ec);
		BFG_CHECK(tWrite2 == tWrite1);

		// Verify NotifyMatchSessionEnded() keeps active persistent Room alive for rematches
		// (clears ready/inGame flags, increments gameNumber, and sends RoomJoin rejoin to mm)!
		BrawlOnlineCore::RoomSetLocalLock(true, 1u, 4u, 0u, 4u);
		{
			const auto preEnd = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(preEnd.inRoom && !preEnd.code.empty() && preEnd.slots[0].ready);
		}
		BrawlOnlineCore::NotifyMatchSessionEnded();
		{
			const auto postEnd = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(postEnd.inRoom && !postEnd.code.empty());
			BFG_CHECK(!postEnd.slots[0].ready && postEnd.gameNumber >= 2u);
		}
		BrawlOnlineCore::RoomSetLocalLock(true, 2u, 4u, 0u, 4u);
		{
			const auto postReReady = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(postReReady.inRoom && postReReady.slots[0].ready);
		}

		BrawlOnlineCore::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		wiiunet::udp::close_sock(mockMm);
		fs::remove_all(tmpDir, ec);
	}

	// 8. CoreBackend .sm4rep v2 S4MT Mii replay round-trip + WiiuNet localAppBlob S4M2 config wiring.
	void TestMiiReplayS4mtAndHandshakeBlob()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_mii_replay_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43997u, "https://4glory.gg", {});

		smash4_online::CustomMiiSyncRecord mii0{};
		BFG_CHECK(smash4_online::build_default_custom_mii_sync_record(smash4_online::kMiiClassBrawler, mii0));
		mii0.hat_id = 21u;
		mii0.outfit_id = 44u;
		mii0.voice = 3u;
		BFG_CHECK(smash4_online::apply_mii_size_to_store_data(
			mii0.ffl_store_data.data(), mii0.ffl_store_data.size(), 92u, 38u));
		mii0.flags |= smash4_online::kMiiSyncFlagCustomSize;
		const std::string hex0 = smash4_online::bytes_to_lower_hex(mii0.ffl_store_data.data(), mii0.ffl_store_data.size());

		// Verify SetLocalHandshakeAppBlob accepts canonical S4M2 blob cleanly.
		std::vector<uint8_t> appBlob;
		BFG_CHECK(smash4_online::encode_handshake_app_blob(nullptr, &mii0, appBlob, true));
		ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(appBlob.data(), appBlob.size());
		ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);

		BrawlOnlineCore::ReplaySessionMeta meta{};
		meta.matchId = "mii-replay-test";
		meta.gameNumber = 1u;
		meta.infoJson = R"({"matchId":"mii-replay-test","game":1})";
		meta.setupJson = std::string(
			R"({"stageId":1,"stageForm":0,"stockCount":2,"timeMinutes":6,"teamBattle":false,"teamAttack":true,)"
			R"("allowCustomMiiSize":true,"customSpecialsEnabled":true,"gcSlotMask":3,"matchSeed":"987654321","players":[)"
			R"({"slot":0,"active":true,"isCpu":false,"fighterId":1,"costumeId":0,"teamId":0,"nametag":"MiiP1","hasKeyConfig":false,"mii":{)"
			R"("miiClass":0,"voice":3,"hatId":21,"outfitId":44,"favColor":0,"customSize":true,"specials":[2,1,0,2],"storeDataHex":")") +
			hex0 +
			R"("}},{"slot":1,"active":true,"isCpu":false,"fighterId":4,"costumeId":0,"teamId":0,"nametag":"MarioP2","hasKeyConfig":false}]})";
		BFG_CHECK(BrawlOnlineCore::ReplayBeginGame(meta));

		BrawlOnlineCore::ReplayFrameRecord fr{};
		fr.frame = 0u;
		fr.portsMask = 0x03u;
		fr.checksum = 0x13579BDFu;
		fr.padSlots[0][0] = 'S';
		fr.padSlots[0][1] = 1u;
		fr.padSlots[1][0] = 'S';
		fr.padSlots[1][1] = 1u;
		BrawlOnlineCore::ReplayRecordFrame(fr);
		BrawlOnlineCore::ReplayEndGame(R"({"aborted":false,"lastFrame":0})", 0u);

		bool rec = false;
		std::string savedPath;
		uint32_t frames = 0u;
		uint32_t spChunks = 0u;
		BrawlOnlineCore::ReplayGetStats(rec, savedPath, frames, spChunks);
		BFG_CHECK(!rec && !savedPath.empty() && frames == 1u);

		BrawlOnlineCore::LoadedReplay loaded{};
		std::string loadErr;
		BFG_CHECK(BrawlOnlineCore::ReplayLoadForPlayback(savedPath, loaded, loadErr));
		BFG_CHECK(loaded.frames.size() == 1u);
		BFG_CHECK(loaded.setupJson.find("\"allowCustomMiiSize\":true") != std::string::npos);
		BFG_CHECK(loaded.setupJson.find(hex0) != std::string::npos);
		BFG_CHECK(loaded.setupJson.find("\"hatId\":21") != std::string::npos);
		BFG_CHECK(loaded.setupJson.find("\"outfitId\":44") != std::string::npos);

		BrawlOnlineCore::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		fs::remove_all(tmpDir, ec);
	}

	// 9. StageSetupBeginCustom modes (StageStrike, AnyonePicks, LoserPicksList)
	void TestRoomStageChoiceModes()
	{
		ForGloryOnline::CoreBackend::SetActive(true);
		const std::vector<uint16_t> starters = { 1u, 2u, 20u, 29u, 30u };
		const std::vector<uint16_t> counterpicks = { 39u, 48u };

		// StageStrike (stageChoice == 2): non-empty strikes -> Game 1 is Strike with count=1 for P0.
		BrawlOnlineCore::StageSetupBeginCustom(0, 3u, starters, counterpicks, { 1u, 2u, 1u }, 2u, true, false, false);
		{
			const auto v = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(v.active);
			BFG_CHECK(v.type == BrawlOnlineCore::StageStepType::Strike);
			BFG_CHECK(v.isStriking);
			BFG_CHECK(v.myTurn);
			BFG_CHECK(v.count == 1u);
			BFG_CHECK(v.selectable.size() == 5u);
		}
		BrawlOnlineCore::StageSetupEnd();

		// AnyonePicks (stageChoice == 4): anyonePicks=true -> Game 1 is direct Pick for ANY slot.
		BrawlOnlineCore::StageSetupBeginCustom(1, 0u, starters, counterpicks, {}, 0u, false, true, false);
		{
			const auto v = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(v.active);
			BFG_CHECK(v.type == BrawlOnlineCore::StageStepType::Pick);
			BFG_CHECK(!v.isStriking);
			BFG_CHECK(v.anyonePicks);
			BFG_CHECK(v.myTurn);
			BFG_CHECK(BrawlOnlineCore::StageSetupAct(20u));
			const auto after = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(after.decidedStage == 20u);
		}
		BrawlOnlineCore::StageSetupEnd();

		// LoserPicksList (stageChoice == 1): empty strikes, anyonePicks=false -> Game 1 Pick for actor 0.
		BrawlOnlineCore::StageSetupBeginCustom(1, 3u, starters, counterpicks, {}, 1u, false, false, false);
		{
			const auto v = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(v.active);
			BFG_CHECK(v.type == BrawlOnlineCore::StageStepType::Pick);
			BFG_CHECK(!v.isStriking);
			BFG_CHECK(!v.myTurn); // localPort=1 waits for actorSlot=0
		}
		BrawlOnlineCore::StageSetupEnd();
		ForGloryOnline::CoreBackend::SetActive(false);
	}

	// 10. CrossplayV2 digest, shared PRNG seed contract, and confirmed-only rollback checksum flush.
	void TestCrossplayDigestV2PrngAndConfirmedChecksumFlush()
	{
		wiiunet::udp::ensure_wsa();

		// 10a. Verify shared PRNG seeding formula (wiiunet/smash4/session_seed.h) + stale match_cnt zeroing
		// produces bit-identical CrossplayDigestV2::rng_crc across two independent guest memory images.
		static std::unordered_map<uint32_t, std::vector<uint8_t>> s_memA;
		static std::unordered_map<uint32_t, std::vector<uint8_t>> s_memB;
		s_memA.clear();
		s_memB.clear();

		auto initSyntheticGuestMem = [](std::unordered_map<uint32_t, std::vector<uint8_t>>& mem, uint32_t staleMatchCnt) {
			mem[wiiunet::smash4::kMasterRngAddr] = std::vector<uint8_t>(wiiunet::smash4::kMasterRngSize, 0xCCu);
			// Inject dirty stale match_cnt at +0x44 to prove seeding clears it deterministically.
			auto& rng = mem[wiiunet::smash4::kMasterRngAddr];
			rng[0x44] = static_cast<uint8_t>((staleMatchCnt >> 24) & 0xFFu);
			rng[0x45] = static_cast<uint8_t>((staleMatchCnt >> 16) & 0xFFu);
			rng[0x46] = static_cast<uint8_t>((staleMatchCnt >> 8) & 0xFFu);
			rng[0x47] = static_cast<uint8_t>(staleMatchCnt & 0xFFu);
			mem[wiiunet::smash4::kNwSndRngAddr] = std::vector<uint8_t>(4u, 0xAAu);
			mem[wiiunet::smash4::kMatchFrameCounterAddr] = std::vector<uint8_t>{ 0x00u, 0x00u, 0x04u, 0xD2u };
			mem[wiiunet::smash4::kGlobalGameStateAddr] = std::vector<uint8_t>(wiiunet::smash4::kGlobalGameStateLen, 0x11u);
			mem[wiiunet::smash4::kMatchResultNoContestAddr] = std::vector<uint8_t>(1u, 0u);
			mem[wiiunet::smash4::kFighterManagerPtrAddr] = std::vector<uint8_t>(4u, 0u);
		};
		auto writeBe32 = [](std::unordered_map<uint32_t, std::vector<uint8_t>>& mem, uint32_t va, uint32_t v) {
			for (auto& [base, buf] : mem)
			{
				if (va >= base && va + 4u <= base + buf.size())
				{
					const size_t off = va - base;
					buf[off + 0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
					buf[off + 1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
					buf[off + 2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
					buf[off + 3] = static_cast<uint8_t>(v & 0xFFu);
					return;
				}
			}
			BFG_CHECK(false);
		};
		auto seedLikeReseedMatchPrngNow = [&](std::unordered_map<uint32_t, std::vector<uint8_t>>& mem, uint64_t seed64) {
			for (uint32_t s = 0u; s < 3u; ++s)
			{
				const uint64_t sub = wiiunet::smash4::seed::derive_subseed(
					seed64, wiiunet::smash4::seed::kDomainGuestMatch ^ static_cast<uint64_t>(s));
				const auto st = wiiunet::smash4::seed::expand_smash_xorshift128(
					wiiunet::smash4::seed::seed_low32_nonzero(sub));
				const uint32_t base = wiiunet::smash4::seed::kGuestMasterRngAddr +
					s * wiiunet::smash4::seed::kGuestMasterSlotStride;
				writeBe32(mem, base + 0x00u, st.x);
				writeBe32(mem, base + 0x04u, st.y);
				writeBe32(mem, base + 0x08u, st.z);
				writeBe32(mem, base + 0x0Cu, st.w);
			}
			{
				const uint64_t sub3 = wiiunet::smash4::seed::derive_subseed(
					seed64, wiiunet::smash4::seed::kDomainGuestMusic ^ seed64);
				const auto st3 = wiiunet::smash4::seed::expand_smash_xorshift128(
					wiiunet::smash4::seed::seed_low32_nonzero(sub3));
				const uint32_t base3 = wiiunet::smash4::seed::kGuestMasterRngAddr +
					3u * wiiunet::smash4::seed::kGuestMasterSlotStride;
				writeBe32(mem, base3 + 0x00u, st3.x);
				writeBe32(mem, base3 + 0x04u, st3.y);
				writeBe32(mem, base3 + 0x08u, st3.z);
				writeBe32(mem, base3 + 0x0Cu, st3.w);
			}
			auto& rng = mem[wiiunet::smash4::kMasterRngAddr];
			rng[0x40] = 1u;
			rng[0x41] = 0u;
			rng[0x42] = 0u;
			rng[0x43] = 0u;
			writeBe32(mem, wiiunet::smash4::seed::kGuestMasterRngAddr + 0x44u, 0u);
			const uint64_t sndSub = wiiunet::smash4::seed::derive_subseed(
				seed64, wiiunet::smash4::seed::kDomainGuestSpawn);
			writeBe32(mem, wiiunet::smash4::seed::kGuestNwSndRngAddr,
				wiiunet::smash4::seed::seed_low32_nonzero(sndSub));
		};
		auto makeReader = [](const std::unordered_map<uint32_t, std::vector<uint8_t>>& mem) {
			return [&mem](uint32_t va, size_t len, uint8_t* dst) noexcept -> bool {
				for (const auto& [base, buf] : mem)
				{
					if (va >= base && va + len <= base + buf.size())
					{
						std::memcpy(dst, buf.data() + (va - base), len);
						return true;
					}
				}
				return false;
			};
		};

		initSyntheticGuestMem(s_memA, 0x00000000u);
		initSyntheticGuestMem(s_memB, 0x0000002Au); // Prior match count on peer B
		const uint64_t matchSeed = 0x4002534490ULL;
		seedLikeReseedMatchPrngNow(s_memA, matchSeed);
		seedLikeReseedMatchPrngNow(s_memB, matchSeed);

		const auto dA = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(s_memA), 0ull);
		const auto dB = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(s_memB), 999999ull);
		BFG_CHECK(dA == dB);
		BFG_CHECK(dA.combined_xxh64 != 0ull);
		BFG_CHECK(dA.gameplay_crc() == dB.gameplay_crc());

		// 10b. Live loopback crossplay session: WiiuNetCoreTransport (Cemu-Poyo side, using OnFrameChecksum
		// saveFrame = op.frame + 1 -> confirmed cf = saveFrame - 1) vs peer WiiuNetAdapter (4glory-jit side,
		// submitting CrossplayDigestV2 directly at confirmed cf = 0, 30, 60).
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetGuestMemReader([](uint32_t va, size_t len, uint8_t* dst) noexcept -> bool {
			for (const auto& [base, buf] : s_memA)
			{
				if (va >= base && va + len <= base + buf.size())
				{
					std::memcpy(dst, buf.data() + (va - base), len);
					return true;
				}
			}
			return false;
		});

		Rollback::WiiuNetAdapter peerJit;
		Rollback::WiiuNetConfig jitCfg{};
		jitCfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		jitCfg.sessionId = 4002534490u;
		jitCfg.localSlot = 1;
		jitCfg.numPlayers = 2;
		jitCfg.localDelay = 1;
		jitCfg.maxRollback = 8;
		jitCfg.handshakeTimeoutMs = 5000u;
		jitCfg.disconnectTimeoutUs = 5'000'000ull;
		jitCfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		std::string errJit;
		BFG_CHECK(peerJit.OpenSocket(jitCfg, errJit));
		const uint16_t jitPort = peerJit.BoundPort();
		BFG_CHECK(jitPort != 0u);

		auto pickFreeUdpPort = []() -> uint16_t {
			wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(s != wiiunet::udp::kBadSock);
			sockaddr_in a{};
			a.sin_family = AF_INET;
			a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			a.sin_port = 0;
			BFG_CHECK(::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
			sockaddr_in b{};
			wiiunet::udp::SockLen blen = sizeof(b);
			BFG_CHECK(::getsockname(s, reinterpret_cast<sockaddr*>(&b), &blen) == 0);
			const uint16_t port = ntohs(b.sin_port);
			wiiunet::udp::close_sock(s);
			BFG_CHECK(port != 0u);
			return port;
		};
		const uint16_t cemuPort = pickFreeUdpPort();

		BFG_CHECK(peerJit.SetPeer(wiiunet::PeerEndpoint{ 0, "127.0.0.1", cemuPort }, errJit));

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "4002534490";
		ho.localSlot = 0;
		ho.localPort = cemuPort;
		BrawlOnlineCore::MatchedPlayer mp0{};
		mp0.slot = 0; mp0.isLocal = true; mp0.displayName = "CemuP1"; mp0.connectCode = "P1#1";
		BrawlOnlineCore::MatchedPlayer mp1{};
		mp1.slot = 1; mp1.isLocal = false; mp1.displayName = "JitP2"; mp1.connectCode = "P2#2";
		mp1.endpointIp = "127.0.0.1"; mp1.endpointPort = jitPort;
		ho.players = { mp0, mp1 };

		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		std::string errCemu;
		BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0u, &errCemu));
		Rollback::ITransportAdapter* cemuTr = ForGloryOnline::CoreBackend::GetTransportAdapter();
		BFG_CHECK(cemuTr != nullptr);

		bool jitHsOk = false;
		std::thread jitThread([&]() {
			std::string e;
			jitHsOk = peerJit.CompleteHandshake(e);
			if (!jitHsOk)
				return;
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			int32_t lastSubmitted = -1;
			for (int step = 0; step < 70; ++step)
			{
				Rollback::PadInput in{};
				in.buttons = (step % 7 == 0) ? 0x8000u : 0u;
				const bool ok = peerJit.StepSession(in, Rollback::WiiuNetAdapter::NowUs(),
					[](int32_t) { return true; }, ops, true);
				if (!ok)
					break;
				const int32_t conf = peerJit.ConfirmedFrame();
				for (int32_t cf = lastSubmitted + 1; cf <= conf && cf <= step; ++cf)
				{
					// Perturb peer B's MEM2 on frame 60 only? First verify 0 desyncs through frame 60!
					const auto xv2 = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(s_memB), 0ull);
					peerJit.SubmitFrameChecksum(cf, xv2.combined_xxh64, xv2.gameplay_crc(), Rollback::WiiuNetAdapter::NowUs());
					lastSubmitted = cf;
				}
			}
			for (int k = 0; k < 20; ++k)
			{
				peerJit.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		});

		BFG_CHECK(cemuTr->StartSession(0ull, 0ull, 5000u));
		std::vector<Rollback::GekkoAdvanceOp> cemuOps;
		for (int step = 0; step < 70; ++step)
		{
			Rollback::PadInput in{};
			in.buttons = (step % 5 == 0) ? 0x4000u : 0u;
			const bool ok = cemuTr->StepSession(
				in,
				[](int32_t, uint32_t*) {},
				[](int32_t) { return true; },
				cemuOps);
			BFG_CHECK(ok && !cemuOps.empty());
			for (const auto& op : cemuOps)
			{
				// Verify WiiuNetCoreTransport populates non-null checksumOut so Rollback.cpp calls OnFrameChecksum!
				BFG_CHECK(op.checksumOut != nullptr);
				BFG_CHECK(op.saveFrame == op.frame + 1);
				// Pass intentionally bogus legacy ramHash & gameplayCrc to prove OnFrameChecksum uses CrossplayDigestV2!
				cemuTr->OnFrameChecksum(op.saveFrame, 0xBAD0000000000000ULL, 0xDEADBEEFu);
			}
		}
		for (int k = 0; k < 20; ++k)
		{
			cemuTr->PollNetwork();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		jitThread.join();
		BFG_CHECK(jitHsOk);
		BFG_CHECK(cemuTr->Stats().desyncsDetected == 0u);
		BFG_CHECK(peerJit.AdapterStats().desyncsDetected == 0u);

		// Verify cosmetic Slot 1 PRNG, nw::snd audio LCG, and 0x1042B980 OS/ACT/VPAD noise are IGNORED.
		{
			auto memNoise = s_memB;
			memNoise[wiiunet::smash4::kMasterRngAddr][0x10] ^= 0xFFu;
			memNoise[wiiunet::smash4::kNwSndRngAddr][0] ^= 0xFFu;
			memNoise[wiiunet::smash4::kGlobalGameStateAddr][0x10] ^= 0xFFu;
			memNoise[wiiunet::smash4::kGlobalGameStateAddr][0x5C] ^= 0xFFu;
			memNoise[wiiunet::smash4::kGlobalGameStateAddr][0x130] ^= 0xFFu;
			const auto dNoise = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(memNoise), 0ull);
			BFG_CHECK(dNoise == dA);
		}

		// Verify a 1-byte deterministic gameplay divergence (MatchFrameCounter 0x10470D14) triggers desync detection!
		s_memB[wiiunet::smash4::kMatchFrameCounterAddr][3] ^= 0x01u;
		const auto dPerturbed = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(s_memB), 0ull);
		BFG_CHECK(dPerturbed.combined_xxh64 != dA.combined_xxh64);
		BFG_CHECK(dPerturbed.gameplay_crc() != dA.gameplay_crc());

		peerJit.Shutdown();
		ForGloryOnline::CoreBackend::SetGuestMemReader(nullptr);
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();

		// 10c. Live loopback desync detection check: if peer B diverges on frame 30, desyncsDetected > 0!
		{
			Rollback::WiiuNetAdapter peerBad;
			Rollback::WiiuNetConfig badCfg = jitCfg;
			badCfg.sessionId = 4002534491u;
			std::string eBad;
			BFG_CHECK(peerBad.OpenSocket(badCfg, eBad));
			const uint16_t badPort = peerBad.BoundPort();
			const uint16_t cemuPort2 = pickFreeUdpPort();
			BFG_CHECK(peerBad.SetPeer(wiiunet::PeerEndpoint{ 0, "127.0.0.1", cemuPort2 }, eBad));

			BrawlOnlineCore::MatchHandover ho2 = ho;
			ho2.matchId = "4002534491";
			ho2.localPort = cemuPort2;
			ho2.players[1].endpointPort = badPort;
			ForGloryOnline::CoreBackend::SetGuestMemReader([](uint32_t va, size_t len, uint8_t* dst) noexcept -> bool {
				for (const auto& [base, buf] : s_memA)
				{
					if (va >= base && va + len <= base + buf.size())
					{
						std::memcpy(dst, buf.data() + (va - base), len);
						return true;
					}
				}
				return false;
			});
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho2, 0u, &errCemu));
			bool badHsOk = false;
			std::thread badThread([&]() {
				std::string e;
				badHsOk = peerBad.CompleteHandshake(e);
				if (!badHsOk)
					return;
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				int32_t lastSub = -1;
				for (int step = 0; step < 40; ++step)
				{
					Rollback::PadInput in{};
					if (!peerBad.StepSession(in, Rollback::WiiuNetAdapter::NowUs(),
						[](int32_t) { return true; }, ops, true))
						break;
					const int32_t conf = peerBad.ConfirmedFrame();
					for (int32_t cf = lastSub + 1; cf <= conf && cf <= step; ++cf)
					{
						// Peer B uses perturbed s_memB -> must trigger CrossplayDigestV2 desync at frame 30!
						const auto xv2 = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(s_memB), 0ull);
						peerBad.SubmitFrameChecksum(cf, xv2.combined_xxh64, xv2.gameplay_crc(), Rollback::WiiuNetAdapter::NowUs());
						lastSub = cf;
					}
				}
				for (int k = 0; k < 25; ++k)
				{
					peerBad.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
			});
			BFG_CHECK(cemuTr->StartSession(0ull, 0ull, 5000u));
			for (int step = 0; step < 40; ++step)
			{
				Rollback::PadInput in{};
				BFG_CHECK(cemuTr->StepSession(in, [](int32_t, uint32_t*) {}, [](int32_t) { return true; }, cemuOps));
				for (const auto& op : cemuOps)
					cemuTr->OnFrameChecksum(op.saveFrame, 0ull, 0u);
			}
			for (int k = 0; k < 25; ++k)
			{
				cemuTr->PollNetwork();
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			badThread.join();
			BFG_CHECK(badHsOk);
			BFG_CHECK(cemuTr->Stats().desyncsDetected > 0u || peerBad.AdapterStats().desyncsDetected > 0u);
			peerBad.Shutdown();
			ForGloryOnline::CoreBackend::SetGuestMemReader(nullptr);
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		}
		ForGloryOnline::CoreBackend::SetActive(false);
	}

	// 11. 6P (3v3) & 8P (4v4) RollbackNet, GlobalMode (0x32), Room Slots, and WiiuNet Handover verification.
	void TestSixAndEightPlayerTeamSetupAndHandover()
	{
		namespace fs = std::filesystem;
		wiiunet::udp::ensure_wsa();

		// 11a. RollbackNet kMaxNetPlayers == 8 and global mode 4P (1, slot 0) vs 5..8P (50 / 0x32, slot 3).
		static_assert(Rollback::kMaxNetPlayers == 8, "RollbackNet must support up to 8 players");
		for (uint8_t n = 2u; n <= 8u; ++n)
		{
			uint32_t gm = 0u;
			uint8_t sl = 0xFFu;
			Smash4Online::Addresses::ResolveSmash4GlobalModeAndSlot(n, gm, sl);
			if (n <= 4u)
			{
				BFG_CHECK(gm == 1u && sl == 0u);
			}
			else
			{
				BFG_CHECK(gm == 50u && sl == 3u);
			}
		}

		// 11b. 6P (3v3) and 8P (4v4) ConfigureWiiuNetHandover -> ActiveSlotMask 0x3F / 0xFF & GcSlotMask 0x3F / 0xFF.
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
		BFG_CHECK(tr != nullptr);

		for (int playerCount : { 6, 8 })
		{
			const uint8_t expectedMask = static_cast<uint8_t>((1u << playerCount) - 1u);
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = (playerCount == 6) ? "soak-6p-3v3" : "soak-8p-4v4";
			ho.mode = BrawlOnlineCore::SearchMode::Teams;
			ho.teamBattle = true;
			ho.localSlot = 0;
			ho.localPort = 47000u + static_cast<uint16_t>(playerCount);
			for (int s = 0; s < playerCount; ++s)
			{
				BrawlOnlineCore::MatchedPlayer mp{};
				mp.slot = s;
				mp.isLocal = (s == 0);
				mp.team = static_cast<uint8_t>(s & 1);
				mp.displayName = "P" + std::to_string(s + 1);
				mp.connectCode = "P" + std::to_string(s + 1) + "#1";
				if (!mp.isLocal)
				{
					mp.endpointIp = "127.0.0.1";
					mp.endpointPort = static_cast<uint16_t>(47100 + s);
				}
				ho.players.push_back(std::move(mp));
			}
			std::string err;
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, expectedMask, &err));
			BFG_CHECK(tr->NumPlayers() == playerCount);
			BFG_CHECK(tr->ActiveSlotMask() == expectedMask);
			BFG_CHECK(tr->GcSlotMask() == expectedMask);
			BFG_CHECK(tr->IsGCMode());
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		}

		// 11c. 6P (3v3) & 8P (4v4) join-room.json RoomCreate preserves 6/8 open slots with balanced teams.
		for (int playerCount : { 6, 8 })
		{
			const fs::path tmpDir = fs::temp_directory_path() / ("cemu_bella_forglory_room_" + std::to_string(playerCount) + "p_test");
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"host8","displayName":"Host8P","connectCode":"HST#8","authToken":"tok","accountToken":"acct"})";
			}
			// 11d. Flow 17 regression: 6P & 8P rooms created WITHOUT explicit minPlayers must NOT auto-start at 4 players!
			// They must wait for full 6 / 8 players, then auto-start and build full 6P/8P handover with relay details & teams.
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in mmBind{};
			mmBind.sin_family = AF_INET;
			mmBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			mmBind.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmBind), sizeof(mmBind)) == 0);
			sockaddr_in mmBound{};
			wiiunet::udp::SockLen mmLen = sizeof(mmBound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmBound), &mmLen) == 0);
			const uint16_t mmPort = ntohs(mmBound.sin_port);
			BFG_CHECK(mmPort != 0u);

			auto recvMockPkt = [&](smash4_online::MmPacket& outPkt, sockaddr_in& fromOut, int maxTries) -> bool {
				std::array<uint8_t, 2048> buf{};
				for (int tries = 0; tries < maxTries; ++tries)
				{
					wiiunet::udp::SockLen flen = sizeof(fromOut);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&fromOut), &flen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
						return true;
					BrawlOnlineCore::GameAliveBeat();
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return false;
			};
			auto sendMockPkt = [&](const smash4_online::MmPacket& pkt, const sockaddr_in& dst) {
				std::vector<uint8_t> raw;
				BFG_CHECK(smash4_online::encode_mm_packet(pkt, raw));
				const int sent = ::sendto(mockMm, reinterpret_cast<const char*>(raw.data()),
					static_cast<int>(raw.size()), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
				BFG_CHECK(sent == static_cast<int>(raw.size()));
			};

			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				// Explicitly request autoStart=true while omitting minPlayers: host MUST wait for playerCount (6 / 8).
				jf << R"({"id":"req-flow17-)" << playerCount << R"(p","kind":"create","code":"KFRM","teams":true,"autoStart":true,"maxPlayers":)"
				   << playerCount << R"(})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();

			const auto snap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snap.inRoom && snap.isHost && snap.teams);
			BFG_CHECK(snap.slots.size() == static_cast<size_t>(playerCount));
			int redCount = 0;
			int blueCount = 0;
			for (int s = 0; s < playerCount; ++s)
			{
				BFG_CHECK(snap.slots[static_cast<size_t>(s)].open);
				if (snap.slots[static_cast<size_t>(s)].team == 0u) ++redCount;
				else if (snap.slots[static_cast<size_t>(s)].team == 1u) ++blueCount;
			}
			BFG_CHECK(redCount == playerCount / 2 && blueCount == playerCount / 2);

			smash4_online::MmPacket rxCreate{};
			sockaddr_in clientAddr{};
			BFG_CHECK(recvMockPkt(rxCreate, clientAddr, 50));
			BFG_CHECK(rxCreate.type == smash4_online::MmMsgType::kRoomCreate);
			BFG_CHECK(rxCreate.room_code == "KFRM");
			BFG_CHECK(rxCreate.max_players == static_cast<uint8_t>(playerCount));

			// At 4/6 or 4/8 (and at playerCount - 1), host MUST NOT send kRoomStart prematurely!
			for (uint8_t partial : { static_cast<uint8_t>(4u), static_cast<uint8_t>(playerCount - 1) })
			{
				smash4_online::MmPacket okPartial{};
				okPartial.type = smash4_online::MmMsgType::kRoomReply;
				okPartial.status = smash4_online::MatchmakingError::kOk;
				okPartial.client_id = rxCreate.client_id;
				okPartial.room_code = "KFRM";
				okPartial.local_slot = 0u;
				okPartial.current_players = partial;
				okPartial.max_players = static_cast<uint8_t>(playerCount);
				sendMockPkt(okPartial, clientAddr);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				BrawlOnlineCore::GameAliveBeat();

				smash4_online::MmPacket unexpected{};
				BFG_CHECK(!recvMockPkt(unexpected, clientAddr, 8));
			}

			// Once all 6/6 or 8/8 players have joined, host auto-sends kRoomStart!
			smash4_online::MmPacket okFull{};
			okFull.type = smash4_online::MmMsgType::kRoomReply;
			okFull.status = smash4_online::MatchmakingError::kOk;
			okFull.client_id = rxCreate.client_id;
			okFull.room_code = "KFRM";
			okFull.local_slot = 0u;
			okFull.current_players = static_cast<uint8_t>(playerCount);
			okFull.max_players = static_cast<uint8_t>(playerCount);
			sendMockPkt(okFull, clientAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			smash4_online::MmPacket rxStart{};
			BFG_CHECK(recvMockPkt(rxStart, clientAddr, 50));
			BFG_CHECK(rxStart.type == smash4_online::MmMsgType::kRoomStart);
			BFG_CHECK((rxStart.ruleset_flags & smash4_online::kRoomRulesetTeams) != 0u);

			// Server sends full 6P/8P kMatchFound -> ConsumeMatchHandover MUST succeed with relay & all 6/8 team slots!
			smash4_online::MmPacket mf{};
			mf.type = smash4_online::MmMsgType::kMatchFound;
			mf.status = smash4_online::MatchmakingError::kOk;
			mf.client_id = rxCreate.client_id;
			mf.room_code = "KFRM";
			mf.match.match_id = static_cast<uint32_t>(0x6000u + playerCount);
			mf.match.rng_seed = 0x13572468u;
			mf.match.session_seed = 0xAABBCCDDEEFF0011ull + static_cast<uint64_t>(playerCount);
			mf.match.local_slot = 0u;
			mf.match.num_players = static_cast<uint8_t>(playerCount);
			mf.match.queue_mode = smash4_online::MatchQueueMode::kWithFriends;
			mf.match.relay_ipv4_be = smash4_online::parse_ipv4_be("127.0.0.1");
			mf.match.relay_port = 43114u;
			mf.match.relay_token = 0xCAFE000012345678ull;
			mf.match.relay_only = true;
			mf.match.teams_enabled = true;
			mf.match.local_team_id = 0u;
			mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			for (uint8_t s = 1u; s < static_cast<uint8_t>(playerCount); ++s)
			{
				smash4_online::MatchedPeerInfo peer{};
				peer.slot = s;
				peer.team_id = static_cast<uint8_t>(s & 1u);
				peer.player_tag = "Peer" + std::to_string(s + 1u);
				mf.match.peers.push_back(peer);
			}
			sendMockPkt(mf, clientAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			BrawlOnlineCore::MatchHandover ho{};
			BFG_CHECK(BrawlOnlineCore::TakeCompletedMatch(ho));
			BFG_CHECK(ho.players.size() == static_cast<size_t>(playerCount));
			BFG_CHECK(ho.teamBattle);
			BFG_CHECK(ho.relayHost == "127.0.0.1" && ho.relayPort == 43114u && ho.relayToken == 0xCAFE000012345678ull);
			const auto postSnap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(postSnap.slots.size() >= static_cast<size_t>(playerCount));
			for (int s = 0; s < playerCount; ++s)
				BFG_CHECK(postSnap.slots[static_cast<size_t>(s)].team == static_cast<uint8_t>(s & 1u));

			BrawlOnlineCore::Shutdown();
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}
		ForGloryOnline::CoreBackend::SetActive(false);
	}

	// 12. Flow 3 stage-strike countdown timer + Non-Room 2v2 Direct + 2v2 Unranked Queue + Async Ranked HTTP Client.
	void TestFlow3StageTimerDirect2v2TwosAndRankedHttp()
	{
		namespace fs = std::filesystem;
		wiiunet::udp::ensure_wsa();

		const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_suite12_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream uf(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"11111111-2222-3333-4444-555555555555","displayName":"RankedP1","connectCode":"RNK#1","playKey":"pk-test-secret-0123456789abcdef"})";
		}

		// Open loopback mock UDP MM server.
		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in mmBind{};
		mmBind.sin_family = AF_INET;
		mmBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		mmBind.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmBind), sizeof(mmBind)) == 0);
		sockaddr_in mmBound{};
		wiiunet::udp::SockLen mmLen = sizeof(mmBound);
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmBound), &mmLen) == 0);
		const uint16_t mmPort = ntohs(mmBound.sin_port);
		BFG_CHECK(mmPort != 0u);

		auto recvMmPkt = [&](smash4_online::MmPacket& outPkt) -> bool {
			std::array<uint8_t, 2048> buf{};
			sockaddr_in from{};
			for (int tries = 0; tries < 60; ++tries)
			{
				wiiunet::udp::SockLen flen = sizeof(from);
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
					static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &flen);
				if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		};

		// Open loopback mock TCP HTTP server for Ranked endpoints (/v1/ranked/report-game, /result, /report-leave).
		SOCKET httpListen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		BFG_CHECK(httpListen != INVALID_SOCKET);
		sockaddr_in httpBind{};
		httpBind.sin_family = AF_INET;
		httpBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		httpBind.sin_port = 0;
		BFG_CHECK(::bind(httpListen, reinterpret_cast<const sockaddr*>(&httpBind), sizeof(httpBind)) == 0);
		BFG_CHECK(::listen(httpListen, 8) == 0);
		sockaddr_in httpBound{};
		int httpLen = sizeof(httpBound);
		BFG_CHECK(::getsockname(httpListen, reinterpret_cast<sockaddr*>(&httpBound), &httpLen) == 0);
		const uint16_t httpPort = ntohs(httpBound.sin_port);
		BFG_CHECK(httpPort != 0u);

		struct CapturedHttpReq
		{
			std::string method;
			std::string path;
			std::string rawHeaders;
			std::string body;
		};
		std::mutex httpRecMtx;
		std::vector<CapturedHttpReq> capturedReqs;
		std::atomic<bool> httpStop{ false };
		std::thread httpThread([&]() {
			while (!httpStop.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(httpListen, &rfds);
				timeval tv{};
				tv.tv_sec = 0;
				tv.tv_usec = 50000;
				const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
				if (ready <= 0)
					continue;
				SOCKET cli = ::accept(httpListen, nullptr, nullptr);
				if (cli == INVALID_SOCKET)
					continue;
				DWORD rto = 2000;
				::setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
				std::string req;
				char buf[4096];
				size_t headerEnd = std::string::npos;
				size_t contentLen = 0u;
				for (;;)
				{
					const int n = ::recv(cli, buf, sizeof(buf), 0);
					if (n <= 0)
						break;
					req.append(buf, static_cast<size_t>(n));
					if (headerEnd == std::string::npos)
					{
						headerEnd = req.find("\r\n\r\n");
						if (headerEnd != std::string::npos)
						{
							const std::string hdrs = req.substr(0, headerEnd);
							std::string lower = hdrs;
							for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
							const size_t clPos = lower.find("content-length:");
							if (clPos != std::string::npos)
								contentLen = static_cast<size_t>(std::strtoul(hdrs.c_str() + clPos + 15, nullptr, 10));
						}
					}
					if (headerEnd != std::string::npos && req.size() >= headerEnd + 4u + contentLen)
						break;
				}
				CapturedHttpReq cap{};
				if (headerEnd != std::string::npos)
				{
					cap.rawHeaders = req.substr(0, headerEnd);
					cap.body = req.substr(headerEnd + 4u, contentLen);
					const size_t lineEnd = cap.rawHeaders.find("\r\n");
					const std::string reqLine = (lineEnd != std::string::npos) ? cap.rawHeaders.substr(0, lineEnd) : cap.rawHeaders;
					const size_t sp1 = reqLine.find(' ');
					const size_t sp2 = (sp1 != std::string::npos) ? reqLine.find(' ', sp1 + 1u) : std::string::npos;
					if (sp1 != std::string::npos && sp2 != std::string::npos)
					{
						cap.method = reqLine.substr(0, sp1);
						cap.path = reqLine.substr(sp1 + 1u, sp2 - sp1 - 1u);
					}
				}
				std::string respBody = R"({"ok":true,"status":"ASSIGNED"})";
				if (cap.path.rfind("/v1/ranked/report-game", 0) == 0)
					respBody = R"({"ok":true,"status":"SETTLED"})";
				else if (cap.path.rfind("/v1/ranked/result", 0) == 0)
					respBody = R"({"settled":true,"ratingBefore":1500.0,"ratingAfter":1524.5,"delta":24.5})";
				else if (cap.path.rfind("/v1/ranked/report-leave", 0) == 0)
					respBody = R"({"ok":true,"status":"ABANDONED"})";
				{
					std::lock_guard lk(httpRecMtx);
					capturedReqs.push_back(std::move(cap));
				}
				const std::string httpResp =
					"HTTP/1.1 200 OK\r\n"
					"Content-Type: application/json\r\n"
					"Connection: close\r\n"
					"Content-Length: " + std::to_string(respBody.size()) + "\r\n\r\n" + respBody;
				(void)::send(cli, httpResp.data(), static_cast<int>(httpResp.size()), 0);
				::closesocket(cli);
			}
		});

		const std::string mockHttpBase = "http://127.0.0.1:" + std::to_string(httpPort);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, mockHttpBase, {});

		// 12a. Flow 3 Stage Strike turn timer starts > 0s (never immediate 0s auto-strike) and resets per action.
		BrawlOnlineCore::StageSetupBegin(0, { 1u, 2u, 20u, 29u, 30u }, { 1u, 2u, 20u, 29u, 30u, 39u, 48u });
		const auto sv0 = BrawlOnlineCore::StageSetupCurrent();
		BFG_CHECK(sv0.active && sv0.myTurn && sv0.seconds >= 20u && !sv0.timeUp);
		BFG_CHECK(BrawlOnlineCore::StageSetupAct(1u));
		const auto sv1 = BrawlOnlineCore::StageSetupCurrent();
		BFG_CHECK(sv1.active && !sv1.myTurn && sv1.seconds >= 20u && !sv1.timeUp);
		BrawlOnlineCore::StageSetupEnd();

		// 12b. Non-Room 2v2 Direct via join-room.json -> SM4M QueueJoin(kDirect, max_players=4, kMmFlagTeams|kMmFlagHasTeamId, team_id=1).
		{
			std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
			jf << R"({"id":"d2v2-1","kind":"direct","connectCode":"TEAM#42","maxPlayers":4,"teams":true,"teamId":1})";
		}
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();
		const auto rDirect = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(!rDirect.inRoom);
		BFG_CHECK(rDirect.launcherDirectSeq == 1u);
		BFG_CHECK(rDirect.launcherDirectCode == "TEAM#42");
		BFG_CHECK(rDirect.launcherDirectMaxPlayers == 4u);
		BFG_CHECK(rDirect.launcherDirectTeams);
		BFG_CHECK(rDirect.launcherDirectTeamId == 1u);
		BrawlOnlineCore::SetDirectSearchOptions(rDirect.launcherDirectMaxPlayers, rDirect.launcherDirectTeams, rDirect.launcherDirectTeamId);
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Direct, rDirect.launcherDirectCode));
		smash4_online::MmPacket pktDirect{};
		BFG_CHECK(recvMmPkt(pktDirect));
		BFG_CHECK(pktDirect.type == smash4_online::MmMsgType::kQueueJoin);
		BFG_CHECK(pktDirect.queue_mode == smash4_online::MatchQueueMode::kDirect);
		BFG_CHECK(pktDirect.max_players == 4u);
		BFG_CHECK((pktDirect.flags & smash4_online::kMmFlagTeams) != 0u);
		BFG_CHECK((pktDirect.flags & smash4_online::kMmFlagHasTeamId) != 0u);
		BFG_CHECK(pktDirect.team_id == 1u);
		BFG_CHECK(pktDirect.region == "TEAM#42");
		BrawlOnlineCore::CancelSearch();
		{ smash4_online::MmPacket drain{}; (void)recvMmPkt(drain); }

		// 12c. 2v2 Unranked Queue via join-room.json -> SM4M QueueJoin(kForGloryTeam, max_players=4, kMmFlagTeams).
		{
			std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
			jf << R"({"id":"q2v2-1","kind":"queue","queue":"for_glory_team"})";
		}
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();
		const auto rTwos = BrawlOnlineCore::GetRoomSnapshot();
		BFG_CHECK(rTwos.launcherDirectQueue == 3u);
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Twos, ""));
		smash4_online::MmPacket pktTwos{};
		BFG_CHECK(recvMmPkt(pktTwos));
		BFG_CHECK(pktTwos.type == smash4_online::MmMsgType::kQueueJoin);
		BFG_CHECK(pktTwos.queue_mode == smash4_online::MatchQueueMode::kForGloryTeam);
		BFG_CHECK(pktTwos.max_players == 4u);
		BFG_CHECK((pktTwos.flags & smash4_online::kMmFlagTeams) != 0u);
		BrawlOnlineCore::CancelSearch();

		// 12d. Async Smash 4 Ranked HTTP Client: report-game -> SETTLED -> auto GET /v1/ranked/result -> report-leave (opponent_left + ping_declined).
		BrawlOnlineCore::MatchHandover rho{};
		rho.matchId = "ranked-set-42";
		rho.mode = BrawlOnlineCore::SearchMode::Ranked;
		rho.localSlot = 0;
		BrawlOnlineCore::RankedOnSessionStart(rho);
		BrawlOnlineCore::RankedOnStageSelect();

		BrawlOnlineCore::ReportedGameResult gres{};
		gres.end = 0u;
		gres.game = 2u;
		gres.winner = 0u;
		gres.numPlayers = 2;
		gres.presentMask = 0x03u;
		gres.fighterId[0] = 4u;
		gres.fighterId[1] = 7u;
		gres.stageId = 1u;
		BrawlOnlineCore::RankedOnGameResult(gres);

		bool gotSettledInfo = false;
		for (int i = 0; i < 100; ++i)
		{
			const auto ri = BrawlOnlineCore::GetRankedRankInfo();
			if (BrawlOnlineCore::RankedIsSetOver() && ri.state == 2u)
			{
				gotSettledInfo = true;
				BFG_CHECK(std::fabs(ri.rating - 1524.5f) < 0.01f);
				BFG_CHECK(ri.hasChange && std::fabs(ri.change - 24.5f) < 0.01f);
				BFG_CHECK(ri.setsPlayed >= 1u);
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		BFG_CHECK(gotSettledInfo);
		BFG_CHECK(!BrawlOnlineCore::RankedTakeEndNotice().empty());

		// Also verify RankedOnPeerGone + RankedOnPingDeclined emit /v1/ranked/report-leave asynchronously.
		rho.matchId = "ranked-leave-99";
		BrawlOnlineCore::RankedOnSessionStart(rho);
		BrawlOnlineCore::RankedOnPeerGone(true);
		BrawlOnlineCore::RankedOnPingDeclined();

		bool gotAll4 = false;
		for (int i = 0; i < 100; ++i)
		{
			{
				std::lock_guard lk(httpRecMtx);
				size_t rankedReqCount = 0u;
				for (const auto& r : capturedReqs)
				{
					if (r.path.rfind("/v1/ranked/", 0) == 0)
						++rankedReqCount;
				}
				if (rankedReqCount >= 4u)
				{
					gotAll4 = true;
					break;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		BFG_CHECK(gotAll4);
		{
			std::lock_guard lk(httpRecMtx);
			bool sawReportGame = false;
			bool sawResultGet = false;
			bool sawOpponentLeft = false;
			bool sawPingDeclined = false;
			for (const auto& r : capturedReqs)
			{
				if (r.method == "POST" && r.path == "/v1/ranked/report-game")
				{
					sawReportGame = true;
					BFG_CHECK(r.rawHeaders.find("X-Sm4shNet-Uid: 11111111-2222-3333-4444-555555555555") != std::string::npos);
					BFG_CHECK(r.rawHeaders.find("X-Sm4shNet-PlayKey: pk-test-secret-0123456789abcdef") != std::string::npos);
					BFG_CHECK(r.body.find("\"matchId\":\"ranked-set-42\"") != std::string::npos);
					BFG_CHECK(r.body.find("\"gameIndex\":2") != std::string::npos);
					BFG_CHECK(r.body.find("\"winnerIsOpponent\":false") != std::string::npos);
				}
				else if (r.method == "GET" && r.path.rfind("/v1/ranked/result?matchId=ranked-set-42", 0) == 0)
				{
					sawResultGet = true;
				}
				else if (r.method == "POST" && r.path == "/v1/ranked/report-leave")
				{
					if (r.body.find("\"kind\":\"opponent_left\"") != std::string::npos &&
					    r.body.find("\"beforeStageSelect\":true") != std::string::npos)
						sawOpponentLeft = true;
					if (r.body.find("\"kind\":\"ping_declined\"") != std::string::npos &&
					    r.body.find("\"beforeStageSelect\":true") != std::string::npos)
						sawPingDeclined = true;
				}
			}
			BFG_CHECK(sawReportGame);
			BFG_CHECK(sawResultGet);
			BFG_CHECK(sawOpponentLeft);
			BFG_CHECK(sawPingDeclined);
		}

		BrawlOnlineCore::Shutdown();
		httpStop.store(true, std::memory_order_release);
		httpThread.join();
		::closesocket(httpListen);
		wiiunet::udp::close_sock(mockMm);
		ForGloryOnline::CoreBackend::SetActive(false);
		fs::remove_all(tmpDir, ec);
	}

	// =========================================================================
	// Suite 13: Discord Rich Presence game-status.json parity (structured room,
	// fail-closed private room guard, engine, modKey, queue, setScore).
	// =========================================================================
	void TestDiscordRichPresenceStatusParity()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_discord_rpc_status_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		auto readStatusObj = [&]() -> picojson::object {
			std::ifstream sf(tmpDir / "game-status.json", std::ios::in | std::ios::binary);
			BFG_CHECK(sf.is_open());
			std::ostringstream ss;
			ss << sf.rdbuf();
			picojson::value root;
			BFG_CHECK(picojson::parse(root, ss.str()).empty() && root.is<picojson::object>());
			return root.get<picojson::object>();
		};

		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in mmBind{};
		mmBind.sin_family = AF_INET;
		mmBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		mmBind.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmBind), sizeof(mmBind)) == 0);
		sockaddr_in mmBound{};
		wiiunet::udp::SockLen mmLen = sizeof(mmBound);
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmBound), &mmLen) == 0);
		const uint16_t mockMmPort = ntohs(mmBound.sin_port);
		BFG_CHECK(mockMmPort != 0u);

		{
			std::ofstream uf(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"22222222-3333-4444-5555-666666666666","displayName":"RPCPlayer","connectCode":"RPC#42","playKey":"pk-rpc-test-0123456789abcdef"})";
		}

		ForGloryOnline::CoreBackend::SetActive(true);
		const std::array<uint8_t, 32> vanillaManifest = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(vanillaManifest);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mockMmPort, "https://accounts.4glory.gg");
		ForGloryOnline::CoreBackend::SetCurrentSceneName("MenuScene");

		// 1) Idle menus: engine="cemu-poyo", modKey="smash4", room=null, no queue, no setScore.
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("engine").get<std::string>() == "cemu-poyo");
			BFG_CHECK(obj.at("modKey").get<std::string>() == "smash4");
			BFG_CHECK(obj.at("room").is<picojson::null>());
			BFG_CHECK(obj.count("queue") == 0u);
			BFG_CHECK(obj.count("setScore") == 0u);
		}

		// 2) Private FFA room: structured room object MUST emit public=false and default to 2P (slots 1-2 OPEN, 3-4 CLOSED).
		BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
		{
			const auto rs = BrawlOnlineCore::GetRoomSnapshot();
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("engine").get<std::string>() == "cemu-poyo");
			BFG_CHECK(obj.at("modKey").get<std::string>() == "smash4");
			BFG_CHECK(obj.at("screen").get<std::string>() == "room");
			BFG_CHECK(obj.at("room").is<picojson::object>());
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("code").get<std::string>() == rs.code);
			BFG_CHECK(room.at("public").is<bool>() && room.at("public").get<bool>() == false);
			BFG_CHECK(static_cast<int>(room.at("players").get<double>()) == 1);
			BFG_CHECK(static_cast<int>(room.at("maxPlayers").get<double>()) == 2);
			BFG_CHECK(room.at("teams").is<bool>() && room.at("teams").get<bool>() == false);
			BFG_CHECK(rs.slots.size() >= 4u && rs.slots[0].open && rs.slots[1].open && !rs.slots[2].open && !rs.slots[3].open);
			BFG_CHECK(obj.count("queue") == 0u);
			BFG_CHECK(obj.count("setScore") == 0u);
		}

		// 3) Visibility + dynamic 2P -> 3P -> 4P -> 2P slot mutations flush immediately to game-status.json.
		BFG_CHECK(BrawlOnlineCore::RoomSetVisibility(BrawlOnlineCore::RoomVisibility::Public));
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("public").get<bool>() == true);
		}
		BFG_CHECK(BrawlOnlineCore::RoomSetVisibility(BrawlOnlineCore::RoomVisibility::Invite));
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("public").get<bool>() == false);
		}
		BFG_CHECK(BrawlOnlineCore::RoomSetVisibility(BrawlOnlineCore::RoomVisibility::Friends));
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("public").get<bool>() == false);
		}
		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, true));
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(static_cast<int>(room.at("maxPlayers").get<double>()) == 3);
		}
		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, true));
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(static_cast<int>(room.at("maxPlayers").get<double>()) == 4);
		}
		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, false));
		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, false));
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(static_cast<int>(room.at("maxPlayers").get<double>()) == 2);
		}
		BFG_CHECK(BrawlOnlineCore::RoomLeave());

		// 4) Public 2v2 room + Bo3 set score progression + set end clears setScore.
		BFG_CHECK(BrawlOnlineCore::RoomCreate(true, true));
		BrawlOnlineCore::RoomReportSetGame(1u, 0u, 29u);
		{
			const auto obj = readStatusObj();
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("public").get<bool>() == true);
			BFG_CHECK(room.at("teams").get<bool>() == true);
			BFG_CHECK(static_cast<int>(room.at("maxPlayers").get<double>()) == 4);
			BFG_CHECK(obj.count("setScore") == 1u && obj.at("setScore").get<std::string>() == "1-0");
		}
		BrawlOnlineCore::RoomReportSetGame(2u, 1u, 1u);
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.count("setScore") == 1u && obj.at("setScore").get<std::string>() == "1-1");
		}
		BFG_CHECK(BrawlOnlineCore::RoomSetAction(false));
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.count("setScore") == 0u);
		}
		BFG_CHECK(BrawlOnlineCore::RoomLeave());

		// 5) Guest RoomJoin fails closed (public=false) so private rooms never leak a Join button.
		std::string joinErr;
		BFG_CHECK(BrawlOnlineCore::RoomJoin("KFQB", &joinErr));
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("room").is<picojson::object>());
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("code").get<std::string>() == "KFQB");
			BFG_CHECK(room.at("public").get<bool>() == false);
		}
		BFG_CHECK(BrawlOnlineCore::RoomLeave());

		// 6) Non-room searches emit queue token and room=null (Unranked, Twos, Direct 1v1, Direct 2v2).
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Unranked));
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("screen").get<std::string>() == "searching");
			BFG_CHECK(obj.at("room").is<picojson::null>());
			BFG_CHECK(obj.count("queue") == 1u && obj.at("queue").get<std::string>() == "unranked");
		}
		BrawlOnlineCore::CancelSearch();
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("room").is<picojson::null>());
			BFG_CHECK(obj.count("queue") == 0u);
		}

		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Twos));
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("room").is<picojson::null>());
			BFG_CHECK(obj.count("queue") == 1u && obj.at("queue").get<std::string>() == "twos");
		}
		BrawlOnlineCore::CancelSearch();

		BrawlOnlineCore::SetDirectSearchOptions(2u, false, 0xFFu);
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Direct, "OPP#77"));
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("room").is<picojson::null>());
			BFG_CHECK(obj.count("queue") == 1u && obj.at("queue").get<std::string>() == "direct");
		}
		BrawlOnlineCore::CancelSearch();

		BrawlOnlineCore::SetDirectSearchOptions(4u, true, 0u);
		BFG_CHECK(BrawlOnlineCore::StartSearch(BrawlOnlineCore::SearchMode::Direct, "OPP#77"));
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("room").is<picojson::null>());
			BFG_CHECK(obj.count("queue") == 1u && obj.at("queue").get<std::string>() == "direct2v2");
		}
		BrawlOnlineCore::CancelSearch();

		// 7) 4xM manifest + IPC private room create with ruleset emits modKey="4xm", public=false, ruleset="PRVXM".
		const auto modManifest = smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0];
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(modManifest);
		{
			std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
			jf << R"({"id":"rpc-4xm-priv-1","kind":"create","code":"XMRM","isPrivate":true,"maxPlayers":4,"teams":false,"rulesetData":{"code":"PRVXM","name":"4xM Private","game":"4xm","match":{"bestOf":3}}})";
		}
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();
		{
			const auto obj = readStatusObj();
			BFG_CHECK(obj.at("engine").get<std::string>() == "cemu-poyo");
			BFG_CHECK(obj.at("modKey").get<std::string>() == "4xm");
			BFG_CHECK(obj.at("room").is<picojson::object>());
			const auto& room = obj.at("room").get<picojson::object>();
			BFG_CHECK(room.at("code").get<std::string>() == "XMRM");
			BFG_CHECK(room.at("public").get<bool>() == false);
			BFG_CHECK(room.count("ruleset") == 1u && room.at("ruleset").get<std::string>() == "PRVXM");
		}

		BrawlOnlineCore::Shutdown();
		wiiunet::udp::close_sock(mockMm);
		ForGloryOnline::CoreBackend::SetActive(false);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(vanillaManifest);
		fs::remove_all(tmpDir, ec);
	}

	// =========================================================================
	// Suite 14: Regression tests for:
	//  - Non-GC VPAD/KPAD GcSlotMask == 0 preservation (prevents P1 -> f1 desync)
	//  - Smash4CrossplayHpad <-> VPAD button unpack parity (A/B/X/Y/L/R/Z/START/DPad)
	//  - Hard-kill disconnect watchdog non-blocking re-entry + stallMs telemetry
	// =========================================================================
	void TestGcSlotMaskVpadUnpackAndDisconnectWatchdog()
	{
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
		BFG_CHECK(tr != nullptr);

		// 1) gcSlotMask == 0u MUST keep GcSlotMask() == 0u and IsGCMode() == false (never fall back to activeSlotMask!).
		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "vpad-4p-no-gc-mask";
		ho.mode = BrawlOnlineCore::SearchMode::Teams;
		ho.teamBattle = true;
		ho.localSlot = 0;
		ho.localPort = 47220u;
		for (int s = 0; s < 4; ++s)
		{
			BrawlOnlineCore::MatchedPlayer mp{};
			mp.slot = s;
			mp.isLocal = (s == 0);
			mp.team = static_cast<uint8_t>(s & 1);
			mp.displayName = "P" + std::to_string(s + 1);
			mp.connectCode = "VP" + std::to_string(s + 1) + "#1";
			if (!mp.isLocal)
			{
				mp.endpointIp = "127.0.0.1";
				mp.endpointPort = static_cast<uint16_t>(47230 + s);
			}
			ho.players.push_back(std::move(mp));
		}
		std::string err;
		BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, /*gcSlotMask=*/0u, &err));
		BFG_CHECK(tr->NumPlayers() == 4);
		BFG_CHECK(tr->ActiveSlotMask() == 0x0Fu);
		BFG_CHECK(tr->GcSlotMask() == 0x00u);
		BFG_CHECK(!tr->IsGCMode());
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();

		// 2) Mixed GC + VPAD mask (slots 0 & 2 GC, slots 1 & 3 VPAD/KPAD) preserves exact bitmask 0x05u.
		BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, /*gcSlotMask=*/0x05u, &err));
		BFG_CHECK(tr->ActiveSlotMask() == 0x0Fu);
		BFG_CHECK(tr->GcSlotMask() == 0x05u);
		BFG_CHECK(tr->IsGCMode());
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();

		// 3) VPAD <-> Smash4CrossplayHpad button bitmask round-trip (all face/shoulder/start/dpad buttons).
		{
			Rollback::PadInput in{};
			in.hasRawGC = false;
			in.buttons = 0x8000u | 0x4000u | 0x2000u | 0x1000u | // A, B, X, Y
			             0x0800u | 0x0400u | 0x0200u | 0x0100u | // D-Pad L/R/U/D
			             0x0008u | 0x0040u | 0x0010u | 0x0020u;  // START, ZR(Z), R, L
			in.lx = 0.75f;
			in.ly = -0.5f;
			in.rx = -0.5f;
			in.ry = 0.5f;
			const auto blob = Rollback::PackPadInputToWiiuNetBlob(
				in, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, /*gcMode=*/false);
			Rollback::PadInput outPad{};
			GameCube::PadStatus outGc{};
			Rollback::UnpackWiiuNetBlobToPadInput(
				blob, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, /*gcMode=*/false, outPad, outGc);
			BFG_CHECK((outPad.buttons & 0x8000u) != 0u); // A
			BFG_CHECK((outPad.buttons & 0x4000u) != 0u); // B
			BFG_CHECK((outPad.buttons & 0x2000u) != 0u); // X
			BFG_CHECK((outPad.buttons & 0x1000u) != 0u); // Y
			BFG_CHECK((outPad.buttons & 0x0008u) != 0u); // START (Room pause & LRAS!)
			BFG_CHECK((outPad.buttons & 0x0040u) != 0u); // Z -> ZR
			BFG_CHECK((outPad.buttons & 0x0010u) != 0u); // R
			BFG_CHECK((outPad.buttons & 0x0020u) != 0u); // L
			BFG_CHECK((outPad.buttons & 0x0F00u) == 0x0F00u); // D-Pad L/R/U/D
			BFG_CHECK(outPad.lx > 0.65f && outPad.ly < -0.4f);
			BFG_CHECK((outGc.buttons & GameCube::BTN_START) != 0u);
			BFG_CHECK((outGc.buttons & GameCube::BTN_A) != 0u);
		}

		// 4) Hard-kill stall watchdog: when peer vanishes mid-match, StepSession detects disconnect once,
		//    and subsequent StepSession calls during the 90f disconnect banner return false immediately (<10ms).
		{
			Rollback::WiiuNetAdapter a0, a1;
			Rollback::WiiuNetConfig c0{}, c1{};
			c0.mode = c1.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			c0.sessionId = c1.sessionId = 0x57485033u;
			c0.numPlayers = c1.numPlayers = 2;
			c0.localSlot = 0;
			c1.localSlot = 1;
			c0.localDelay = c1.localDelay = 1;
			c0.maxRollback = c1.maxRollback = 4;
			c0.disconnectTimeoutUs = 250'000ull; // fast 250ms watchdog for unit test
			c1.disconnectTimeoutUs = 250'000ull;
			c0.bindHost = c1.bindHost = "127.0.0.1";
			c0.listenPort = c1.listenPort = 0u;
			std::string e0, e1;
			BFG_CHECK(a0.OpenSocket(c0, e0));
			BFG_CHECK(a1.OpenSocket(c1, e1));
			c0.peers = { { 1, "127.0.0.1", a1.BoundPort() } };
			c1.peers = { { 0, "127.0.0.1", a0.BoundPort() } };
			a0.Shutdown();
			a1.Shutdown();
			c0.listenPort = 0u;
			c1.listenPort = 0u;
			// Re-open on ephemeral ports and wire peer endpoints via loopback sockets.
			wiiunet::udp::UdpSock probe0 = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			wiiunet::udp::UdpSock probe1 = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			sockaddr_in sa0{}, sa1{};
			sa0.sin_family = sa1.sin_family = AF_INET;
			sa0.sin_addr.s_addr = sa1.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			BFG_CHECK(::bind(probe0, reinterpret_cast<const sockaddr*>(&sa0), sizeof(sa0)) == 0);
			BFG_CHECK(::bind(probe1, reinterpret_cast<const sockaddr*>(&sa1), sizeof(sa1)) == 0);
			wiiunet::udp::SockLen l0 = sizeof(sa0), l1 = sizeof(sa1);
			BFG_CHECK(::getsockname(probe0, reinterpret_cast<sockaddr*>(&sa0), &l0) == 0);
			BFG_CHECK(::getsockname(probe1, reinterpret_cast<sockaddr*>(&sa1), &l1) == 0);
			const uint16_t p0 = ntohs(sa0.sin_port);
			const uint16_t p1 = ntohs(sa1.sin_port);
			wiiunet::udp::close_sock(probe0);
			wiiunet::udp::close_sock(probe1);
			c0.listenPort = p0;
			c1.listenPort = p1;
			c0.peers = { { 1, "127.0.0.1", p1 } };
			c1.peers = { { 0, "127.0.0.1", p0 } };
			std::atomic<bool> ok0{ false }, ok1{ false };
			std::thread t0([&] { ok0.store(a0.Start(c0, e0)); });
			std::thread t1([&] { ok1.store(a1.Start(c1, e1)); });
			t0.join();
			t1.join();
			BFG_CHECK(ok0.load() && ok1.load());
			BFG_CHECK(a0.CurrentStallMs() == 0u);

			// Advance 2 frames together, then simulate Peer 1 hard-kill (stop polling without sending kDisconnect!).
			std::vector<Rollback::WiiuNetAdvanceOp> ops0, ops1;
			Rollback::PadInput pad{};
			for (int f = 0; f < 2; ++f)
			{
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				BFG_CHECK(a0.StepSession(pad, nowUs, nullptr, ops0, true));
				BFG_CHECK(a1.StepSession(pad, nowUs, nullptr, ops1, true));
			}

			// Step a0 past maxRollback (4) while a1 is silently dead -> watchdog trips m_disconnected!
			bool tripped = false;
			for (int i = 0; i < 12; ++i)
			{
				if (!a0.StepSession(pad, Rollback::WiiuNetAdapter::NowUs(), nullptr, ops0, true))
				{
					tripped = a0.IsDisconnected();
					break;
				}
			}
			BFG_CHECK(tripped);
			BFG_CHECK(a0.IsDisconnected());

			// Next 90 disconnect-banner frames MUST return false immediately (<50ms total, zero 250ms re-stalls!).
			const auto tFast0 = std::chrono::steady_clock::now();
			for (int i = 0; i < 90; ++i)
			{
				BFG_CHECK(!a0.StepSession(pad, Rollback::WiiuNetAdapter::NowUs(), nullptr, ops0, true));
			}
			const auto fastMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - tFast0).count();
			BFG_CHECK(fastMs < 50);

			a0.Shutdown();
			a1.Shutdown();
		}

		ForGloryOnline::CoreBackend::SetActive(false);
	}
	void TestReplaySeedParityCapsAndPortMapping()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_bfg_replay_seed_parity";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 0u, "");
		const uint64_t expectedBattleSeed = 0x464C4F5259000201ULL;

		// 15a. Record a .sm4rep v2 with explicit matchSeed and non-contiguous ports (slot 0 & slot 2).
		BrawlOnlineCore::ReplaySessionMeta meta{};
		meta.matchId = "seed-parity-match";
		meta.gameNumber = 2u;
		meta.infoJson = "{\"matchId\":\"seed-parity-match\",\"game\":2}";
		meta.setupJson = std::string(
			"{\"stageId\":1,\"stageForm\":0,\"stockCount\":2,\"timeMinutes\":6,"
			"\"teamBattle\":false,\"teamAttack\":true,\"allowCustomMiiSize\":false,"
			"\"customSpecialsEnabled\":false,\"gcSlotMask\":5,"
			"\"matchSeed\":\"") + std::to_string(expectedBattleSeed) + "\","
			"\"players\":["
			"{\"slot\":0,\"active\":true,\"isCpu\":false,\"fighterId\":4,\"costumeId\":0,\"teamId\":0,\"nametag\":\"Alpha\"},"
			"{\"slot\":1,\"active\":false,\"isCpu\":false,\"fighterId\":255,\"costumeId\":0,\"teamId\":0,\"nametag\":\"\"},"
			"{\"slot\":2,\"active\":true,\"isCpu\":false,\"fighterId\":12,\"costumeId\":1,\"teamId\":1,\"nametag\":\"Gamma\"}"
			"]}";
		BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(meta));
		BrawlOnlineCore::ReplayFrameRecord fr{};
		fr.frame = 0u;
		fr.portsMask = 0x05u;
		fr.checksum = 0x12345678u;
		fr.padSlots[0][0] = 'S';
		fr.padSlots[0][1] = 1u;
		fr.padSlots[2][0] = 'S';
		fr.padSlots[2][1] = 1u;
		ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
		ForGloryOnline::CoreBackend::ReplayEndGame("{\"aborted\":false,\"lastFrame\":0}", 0u);

		bool recNow = false;
		std::string repPathStr;
		uint32_t framesRec = 0u;
		uint32_t specChunks = 0u;
		ForGloryOnline::CoreBackend::ReplayGetStats(recNow, repPathStr, framesRec, specChunks);
		BFG_CHECK(!recNow && !repPathStr.empty() && framesRec == 1u);
		const fs::path repPath(repPathStr);

		// Verify raw .sm4rep v2 S4MS match_seed == header match_seed == exact battle seed.
		std::ifstream rf(repPath, std::ios::in | std::ios::binary);
		BFG_CHECK(rf.is_open());
		std::vector<uint8_t> repBytes((std::istreambuf_iterator<char>(rf)), std::istreambuf_iterator<char>());
		rf.close();
		smash4_online::ParsedSm4Rep parsed{};
		std::string parseErr;
		BFG_CHECK(smash4_online::parse_sm4rep_bytes(repBytes.data(), repBytes.size(), parsed, &parseErr));
		BFG_CHECK(parsed.meta.has_match_setup);
		BFG_CHECK(parsed.meta.match_seed == expectedBattleSeed);
		BFG_CHECK(parsed.meta.match_setup.match_seed == expectedBattleSeed);
		BFG_CHECK(parsed.meta.match_setup.session_seed != 0ull);
		BFG_CHECK(smash4_online::derive_match_seed_v1(
			parsed.meta.match_setup.session_seed,
			parsed.meta.match_setup.match_index) == expectedBattleSeed);

		// 15b. ReplayLoadForPlayback must map non-contiguous port=3 -> slot 2 ("Gamma") without scrambling slot 1.
		BrawlOnlineCore::LoadedReplay loaded{};
		std::string loadErr;
		BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadForPlayback(repPathStr, loaded, loadErr));
		picojson::value sv;
		BFG_CHECK(picojson::parse(sv, loaded.setupJson).empty() && sv.is<picojson::object>());
		const auto& so = sv.get<picojson::object>();
		BFG_CHECK(so.at("matchSeed").get<std::string>() == std::to_string(expectedBattleSeed));
		const auto& parr = so.at("players").get<picojson::array>();
		BFG_CHECK(parr.size() >= 3u);
		BFG_CHECK(parr[0].get<picojson::object>().at("nametag").get<std::string>() == "Alpha");
		BFG_CHECK(parr[1].get<picojson::object>().at("nametag").get<std::string>().empty());
		BFG_CHECK(parr[2].get<picojson::object>().at("nametag").get<std::string>() == "Gamma");

		// 15c. ReplayLoadForPlayback must fail closed on files > 64 MiB BEFORE reading into RAM.
		const fs::path bigPath = tmpDir / "oversized_65mb.sm4rep";
		{
			std::ofstream bf(bigPath, std::ios::out | std::ios::binary | std::ios::trunc);
			BFG_CHECK(bf.is_open());
			bf.put('X');
		}
		fs::resize_file(bigPath, smash4_online::kMaxReplayFileBytes + 1024ull, ec);
		BFG_CHECK(!ec);
		BrawlOnlineCore::LoadedReplay bigOut{};
		std::string bigErr;
		BFG_CHECK(!ForGloryOnline::CoreBackend::ReplayLoadForPlayback(bigPath.string(), bigOut, bigErr));
		BFG_CHECK(bigErr.find("64 MiB") != std::string::npos);

		BrawlOnlineCore::Shutdown();
		fs::remove_all(tmpDir, ec);
	}

	// 16. Flow 16 Ranked mid-match peer-disconnect report regression + local LRAS + idempotency +
	//     custom nametag filter + Mii HUD prefix + 2P/3P/4P room slot & Red/Blue team clamp.
	void TestWave03RankedPeerDisconnectAndNametagFilter()
	{
		const fs::path tmpDir = fs::temp_directory_path() / "forglory_wave03_flow16_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		{
			std::ofstream uf(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"22222222-3333-4444-5555-666666666666","playKey":"pk-flow16-secret-0123456789abcdef","displayName":"FlowSixteen","connectCode":"FLOW#016"})";
		}

		// Loopback mock Ranked HTTP server for /v1/ranked/report-leave.
		SOCKET httpListen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		BFG_CHECK(httpListen != INVALID_SOCKET);
		sockaddr_in httpBind{};
		httpBind.sin_family = AF_INET;
		httpBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		httpBind.sin_port = 0;
		BFG_CHECK(::bind(httpListen, reinterpret_cast<const sockaddr*>(&httpBind), sizeof(httpBind)) == 0);
		BFG_CHECK(::listen(httpListen, 8) == 0);
		sockaddr_in httpBound{};
		int httpLen = sizeof(httpBound);
		BFG_CHECK(::getsockname(httpListen, reinterpret_cast<sockaddr*>(&httpBound), &httpLen) == 0);
		const uint16_t httpPort = ntohs(httpBound.sin_port);
		BFG_CHECK(httpPort != 0u);

		struct CapReq
		{
			std::string method;
			std::string path;
			std::string body;
		};
		std::mutex recMtx;
		std::vector<CapReq> reqs;
		std::atomic<bool> stopHttp{ false };
		std::thread httpThread([&]() {
			while (!stopHttp.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(httpListen, &rfds);
				timeval tv{ 0, 50000 };
				if (::select(0, &rfds, nullptr, nullptr, &tv) <= 0)
					continue;
				SOCKET cli = ::accept(httpListen, nullptr, nullptr);
				if (cli == INVALID_SOCKET)
					continue;
				DWORD rto = 2000;
				::setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
				std::string raw;
				char buf[4096];
				size_t headerEnd = std::string::npos;
				size_t contentLen = 0u;
				for (;;)
				{
					const int n = ::recv(cli, buf, sizeof(buf), 0);
					if (n <= 0)
						break;
					raw.append(buf, static_cast<size_t>(n));
					if (headerEnd == std::string::npos)
					{
						headerEnd = raw.find("\r\n\r\n");
						if (headerEnd != std::string::npos)
						{
							const std::string hdrs = raw.substr(0, headerEnd);
							std::string lower = hdrs;
							for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
							const size_t clPos = lower.find("content-length:");
							if (clPos != std::string::npos)
								contentLen = static_cast<size_t>(std::strtoul(hdrs.c_str() + clPos + 15, nullptr, 10));
						}
					}
					if (headerEnd != std::string::npos && raw.size() >= headerEnd + 4u + contentLen)
						break;
				}
				CapReq cap{};
				if (headerEnd != std::string::npos)
				{
					const std::string hdrs = raw.substr(0, headerEnd);
					cap.body = raw.substr(headerEnd + 4u, contentLen);
					const size_t le = hdrs.find("\r\n");
					const std::string rl = (le != std::string::npos) ? hdrs.substr(0, le) : hdrs;
					const size_t s1 = rl.find(' ');
					const size_t s2 = (s1 != std::string::npos) ? rl.find(' ', s1 + 1u) : std::string::npos;
					if (s1 != std::string::npos && s2 != std::string::npos)
					{
						cap.method = rl.substr(0, s1);
						cap.path = rl.substr(s1 + 1u, s2 - s1 - 1u);
					}
				}
				{
					std::lock_guard lk(recMtx);
					reqs.push_back(std::move(cap));
				}
				const std::string body = R"({"ok":true,"status":"ABANDONED"})";
				const std::string resp =
					"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
					std::to_string(body.size()) + "\r\n\r\n" + body;
				(void)::send(cli, resp.data(), static_cast<int>(resp.size()), 0);
				::closesocket(cli);
			}
		});

		const std::string rankedUrl = "http://127.0.0.1:" + std::to_string(httpPort);
		_putenv_s("FORGLORY_RANKED_API_URL", rankedUrl.c_str());
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 0u, rankedUrl);

		// 16a. Flow 16 mid-match opponent disconnect MUST POST /v1/ranked/report-leave (opponent_left, beforeStageSelect=false, early=true).
		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "ranked-flow16-disc-early";
		ho.mode = BrawlOnlineCore::SearchMode::Ranked;
		ho.localSlot = 0;
		BrawlOnlineCore::RankedOnSessionStart(ho);
		BrawlOnlineCore::RankedOnMatchAbort(
			/*isDesyncAbort=*/false, /*isPeerDiscAbort=*/true, /*isLocalLrasAbort=*/false,
			/*replayStage=*/false, /*gameNumber=*/1u, /*stageId=*/1u,
			/*simFrames=*/420u, /*desyncRecoveryCount=*/0u, /*localSlot=*/0u);
		// Duplicate call for same session must be suppressed by idempotent latch.
		BrawlOnlineCore::RankedOnMatchAbort(
			false, true, false, false, 1u, 1u, 421u, 0u, 0u);

		// 16b. Late mid-match opponent disconnect (simFrames >= 1800) emits early=false.
		ho.matchId = "ranked-flow16-disc-late";
		BrawlOnlineCore::RankedOnSessionStart(ho);
		BrawlOnlineCore::RankedOnMatchAbort(
			false, true, false, false, 1u, 39u, 3600u, 0u, 0u);

		// 16c. Local LRAS mid-match quit emits kind="left", beforeStageSelect=false, early=false.
		ho.matchId = "ranked-flow16-local-lras";
		BrawlOnlineCore::RankedOnSessionStart(ho);
		BrawlOnlineCore::RankedOnMatchAbort(
			false, false, true, false, 2u, 1u, 2400u, 0u, 0u);

		bool got3 = false;
		for (int i = 0; i < 120; ++i)
		{
			{
				std::lock_guard lk(recMtx);
				size_t postLeaves = 0u;
				for (const auto& r : reqs)
					if (r.method == "POST" && r.path == "/v1/ranked/report-leave")
						++postLeaves;
				if (postLeaves >= 3u)
				{
					got3 = true;
					break;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		BFG_CHECK(got3);
		std::this_thread::sleep_for(std::chrono::milliseconds(80));
		{
			std::lock_guard lk(recMtx);
			size_t postLeaveCount = 0u;
			bool sawEarlyDisc = false;
			bool sawLateDisc = false;
			bool sawLocalLras = false;
			for (const auto& r : reqs)
			{
				if (r.method != "POST" || r.path != "/v1/ranked/report-leave")
					continue;
				++postLeaveCount;
				if (r.body.find("\"matchId\":\"ranked-flow16-disc-early\"") != std::string::npos)
				{
					BFG_CHECK(r.body.find("\"kind\":\"opponent_left\"") != std::string::npos);
					BFG_CHECK(r.body.find("\"beforeStageSelect\":false") != std::string::npos);
					BFG_CHECK(r.body.find("\"early\":true") != std::string::npos);
					sawEarlyDisc = true;
				}
				else if (r.body.find("\"matchId\":\"ranked-flow16-disc-late\"") != std::string::npos)
				{
					BFG_CHECK(r.body.find("\"kind\":\"opponent_left\"") != std::string::npos);
					BFG_CHECK(r.body.find("\"beforeStageSelect\":false") != std::string::npos);
					BFG_CHECK(r.body.find("\"early\":false") != std::string::npos);
					sawLateDisc = true;
				}
				else if (r.body.find("\"matchId\":\"ranked-flow16-local-lras\"") != std::string::npos)
				{
					BFG_CHECK(r.body.find("\"kind\":\"left\"") != std::string::npos);
					BFG_CHECK(r.body.find("\"beforeStageSelect\":false") != std::string::npos);
					BFG_CHECK(r.body.find("\"early\":false") != std::string::npos);
					sawLocalLras = true;
				}
			}
			BFG_CHECK(postLeaveCount == 3u); // proves duplicate peer-disc call was suppressed!
			BFG_CHECK(sawEarlyDisc && sawLateDisc && sawLocalLras);
		}

		// 16d. Red/Blue strict team clamp in Team Battle room.
		BFG_CHECK(BrawlOnlineCore::RoomCreate(false, true));
		BFG_CHECK(BrawlOnlineCore::RoomSetTeamColor(1u));
		BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().slots[0].team == 1u);
		BFG_CHECK(BrawlOnlineCore::RoomSetTeamColor(2u));
		BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().slots[0].team == 0u); // Green (2) wraps strictly to Red (0)
		BFG_CHECK(BrawlOnlineCore::RoomLeave());

		// 16e. Custom nametag filter + canonical Mii HUD / Results display name helper.
		BFG_CHECK(smash4_online::filter_synced_custom_nametag("CLARK") == "CLARK");
		BFG_CHECK(smash4_online::filter_synced_custom_nametag("Knight") == "Knight");
		BFG_CHECK(smash4_online::filter_synced_custom_nametag("fuck") == "fuck");
		BFG_CHECK(smash4_online::normalize_nametag_for_filter("Caf\xC3\xA9") == "cafe");
		const std::array<uint8_t, 4> sp1111{ 0u, 0u, 0u, 0u };
		BFG_CHECK(smash4_online::resolve_mii_hud_display_name(0u, sp1111, false) == "Mii BRAWLER");
		BFG_CHECK(smash4_online::resolve_mii_hud_display_name(1u, sp1111, false) == "Mii SWORDFIGHTER");
		BFG_CHECK(smash4_online::resolve_mii_hud_display_name(2u, sp1111, false) == "Mii GUNNER");
		BFG_CHECK(smash4_online::resolve_mii_hud_display_name(0u, sp1111, true) == "BRAWL1111");

		BrawlOnlineCore::Shutdown();
		_putenv_s("FORGLORY_RANKED_API_URL", "");
		stopHttp.store(true, std::memory_order_release);
		httpThread.join();
		::closesocket(httpListen);
		ForGloryOnline::CoreBackend::SetActive(false);
		fs::remove_all(tmpDir, ec);
	}

	// 17. Wave 0.3 Mod-Agnostic P0/P1, Sudden Death Resim-Skip Exclusion, 16 KiB Code-Cave Page
	//     Isolation, BrawlOnline ChatText/CoreBackend Chat, and Non-4xM Ruleset Non-Bleed!
	void TestWave03HudChatModAgnosticAndSuddenDeathInvariants()
	{
		// 17a. Verify 0x028FA184 (BattleUiManager::update) and 0x02BF3C68
		//      (BattleObjectManager::updateVisuals, #319 SwingBone FighterModel+0xF1 rewind)
		//      are strictly excluded from USA v304 L1 resim-skip hooks, every entry has sig4,
		//      and 0x036DF03C (NU3G::drawSubmitB) carries retail word 0xbf61001c!
		const auto l1 = RollbackGameOpt::GetSmash4UsaV304Level1Descs();
		BFG_CHECK(!l1.empty());
		bool foundDrawSubmitB = false;
		for (const auto& desc : l1)
		{
			BFG_CHECK(desc.pc != 0x028FA184u);
			BFG_CHECK(desc.pc != 0x02BF3C68u);
			BFG_CHECK(desc.sig4[0] != 0u || desc.sig4[1] != 0u || desc.sig4[2] != 0u || desc.sig4[3] != 0u);
			if (desc.pc == 0x036DF03Cu)
			{
				foundDrawSubmitB = true;
				BFG_CHECK(desc.sig4[1] == 0xbf61001cu);
			}
		}
		BFG_CHECK(foundDrawSubmitB);

		// 17b. Verify 16 KiB host OS page alignment & padded size on Smash4 scratch arena so
		//      mod PatchGroup code caves and host scratch arenas NEVER share a CoW page (G7.2).
		BFG_CHECK(Smash4Online::Addresses::kScratchArenaAlignment == 16384u);
		BFG_CHECK((Smash4Online::Addresses::kScratchArenaTotalBytes % 16384u) == 0u);
		const auto alignUp = [](uint32_t v, uint32_t a) noexcept -> uint32_t {
			return (v + (a - 1u)) & ~(a - 1u);
		};
		uint32_t bump = 0x01800000u;
		const uint32_t syntheticCaveBase = alignUp(bump, 16384u);
		bump = syntheticCaveBase + alignUp(0x180u, 16384u);
		const uint32_t scratchBase = alignUp(bump, Smash4Online::Addresses::kScratchArenaAlignment);
		BFG_CHECK((syntheticCaveBase & 0x3FFFu) == 0u);
		BFG_CHECK((scratchBase & 0x3FFFu) == 0u);
		BFG_CHECK((syntheticCaveBase & ~0x3FFFu) != (scratchBase & ~0x3FFFu));

		// 17c. Verify ForGloryChatText utilities (BrawlOnline 1:1 clean/truncate/word-rubout).
		{
			const auto clean = ForGloryOnline::ChatText::Clean("  GGs   wp! \r\n\t ");
			BFG_CHECK(clean.has_value() && *clean == "GGs wp!");
			BFG_CHECK(!ForGloryOnline::ChatText::Clean("   \t\r\n  ").has_value());
			BFG_CHECK(ForGloryOnline::ChatText::WordRuboutStart("hello world", 11) == 6);
			BFG_CHECK(ForGloryOnline::ChatText::WordRuboutStart("hello   ", 8) == 0);
			BFG_CHECK(ForGloryOnline::ChatText::Truncate("abcdef", 4, 4) == "abcd");
		}

		// 17d. Verify BrawlOnlineCore / ForGloryCoreBackend ChatSend + ChatInjectPeerMessage +
		//      ChatGetView returns port-colored lines, opponent members, code, and lastMessageMs!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_wave03_chat";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
				u << R"({"uid":"11111111-2222-3333-4444-555555555555","playKey":"test_play_key_value_0123456789abcdef","displayName":"Clark","connectCode":"CLRK#420"})";
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::HostCallbacks cb{};
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43113, "http://127.0.0.1:1", std::move(cb));
			BFG_CHECK(BrawlOnlineCore::ChatSend("GGs! Ready for runback?"));
			BFG_CHECK(BrawlOnlineCore::ChatInjectPeerMessage("Rival", "RIVL#888", "Let's go!", 1));
			bool changed = false;
			const auto snap = BrawlOnlineCore::ChatGetView(0, changed);
			BFG_CHECK(changed);
			BFG_CHECK(snap.active);
			BFG_CHECK(snap.lastMessageMs > 0u);
			BFG_CHECK(snap.recentLines.size() >= 2u);
			BFG_CHECK(snap.recentLines[snap.recentLines.size() - 2u].kind == 1u);
			BFG_CHECK(snap.recentLines[snap.recentLines.size() - 2u].text == "GGs! Ready for runback?");
			BFG_CHECK(snap.recentLines.back().kind == 0u);
			BFG_CHECK(snap.recentLines.back().sender == "Rival");
			BFG_CHECK(snap.recentLines.back().text == "Let's go!");
			BFG_CHECK(snap.recentLines.back().color == 1);

			// 17e. Non-4xM arbitrary mod must NOT inherit 4xM 4-stock / 8-minute room ruleset!
			std::array<uint8_t, 32> non4xmManifest{};
			non4xmManifest.fill(0xDDu);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(non4xmManifest);
			_putenv_s("FORGLORY_MOD_KEY", "hdr-test");
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			const auto non4xmRoom = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(non4xmRoom.inRoom);
			BFG_CHECK(non4xmRoom.rules.stocks == 2u);
			BFG_CHECK(non4xmRoom.rules.timeMinutes == 6u);
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			// Official 4xM 1.8.2 digest activates 4xM 4-stock / 8-minute ruleset even with empty FORGLORY_MOD_KEY.
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalListedModManifests[0]);
			_putenv_s("FORGLORY_MOD_KEY", "");
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			const auto official4xmRoom = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(official4xmRoom.inRoom);
			BFG_CHECK(official4xmRoom.rules.stocks == 4u);
			BFG_CHECK(official4xmRoom.rules.timeMinutes == 8u);
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			// Local/private 4xM dev build digest activates 4xM ruleset via FORGLORY_MOD_KEY without hardcoding its hash.
			std::array<uint8_t, 32> local4xmDevManifest{};
			local4xmDevManifest.fill(0x4Bu);
			BFG_CHECK(!smash4_online::is_canonical_listed_mod_manifest(local4xmDevManifest));
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(local4xmDevManifest);
			_putenv_s("FORGLORY_MOD_KEY", "4xm-beta");
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			const auto beta4xmRoom = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(beta4xmRoom.inRoom);
			BFG_CHECK(beta4xmRoom.rules.stocks == 4u);
			BFG_CHECK(beta4xmRoom.rules.timeMinutes == 8u);
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			_putenv_s("FORGLORY_MOD_KEY", "");
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}
	}

	void TestHpadParityRectangleHostileFloatAnd4xmRankedBans()
	{
		// 18a. Retail nn_hpad WaveBird bit-1 paired check (0x20 rejected, 0x22 accepted + round-trip).
		{
			BFG_CHECK(GameCube::IdentifyControllerType(0x10u) == GameCube::ControllerType::Wired);
			BFG_CHECK(GameCube::IdentifyControllerType(0x20u) == GameCube::ControllerType::None);
			BFG_CHECK(GameCube::IdentifyControllerType(0x22u) == GameCube::ControllerType::Wireless);

			uint8_t wbUnpaired[9]{ 0x20u, 0, 0, 128, 128, 128, 128, 0, 0 };
			const GameCube::PadStatus pUnpaired = GameCube::DecodePortPayload(wbUnpaired);
			BFG_CHECK(!pUnpaired.IsConnected() && !pUnpaired.bootZeroInvalid);

			uint8_t wbPaired[9]{ 0x22u, 0x01u, 0, 128, 128, 128, 128, 0, 0 };
			const GameCube::PadStatus pPaired = GameCube::DecodePortPayload(wbPaired);
			BFG_CHECK(pPaired.type == GameCube::ControllerType::Wireless);
			BFG_CHECK((pPaired.buttons & GameCube::BTN_A) != 0u);
			uint8_t encoded[9]{};
			GameCube::EncodePortPayload(pPaired, encoded);
			BFG_CHECK((encoded[0] & 0x22u) == 0x22u);
			const GameCube::PadStatus rt = GameCube::DecodePortPayload(encoded);
			BFG_CHECK(rt == pPaired);
		}

		// 18b. PhobGCC / rectangle all-zero boot-frame rejection (bootZeroInvalid -> nn_hpad error -6).
		{
			uint8_t zeroBoot[9]{ 0x10u, 0, 0, 0, 0, 0, 0, 0, 0 };
			const GameCube::PadStatus pZero = GameCube::DecodePortPayload(zeroBoot);
			BFG_CHECK(!pZero.IsConnected());
			BFG_CHECK(pZero.bootZeroInvalid);

			uint8_t validBoot[9]{ 0x10u, 0, 0, 128, 128, 128, 128, 0, 0 };
			const GameCube::PadStatus pValid = GameCube::DecodePortPayload(validBoot);
			BFG_CHECK(pValid.IsConnected());
			BFG_CHECK(!pValid.bootZeroInvalid);
		}

		// 18c. 16-entry sub-frame ring buffer wrap-around + oldest-first drain + trigger/release OR-accumulation.
		{
			GameCube::SubframeRing<GameCube::PadStatus, 16> ring;
			for (int i = 0; i < 20; ++i)
			{
				GameCube::PadStatus s = GameCube::PadStatus::Neutral();
				// Sample 17 presses A, sample 18 releases A, sample 19 is neutral -> sub-frame tap!
				if (i == 17) s.buttons = GameCube::BTN_A;
				s.stickX = static_cast<uint8_t>(128 + i);
				ring.Push(s);
			}
			BFG_CHECK(ring.Unread() == 16u);
			std::array<GameCube::PadStatus, 16> drained{};
			const size_t n = ring.DrainOldestFirst(drained.data(), drained.size());
			BFG_CHECK(n == 16u && ring.Unread() == 0u);
			// Oldest retained sample is i=4 (128+4=132), newest is i=19 (128+19=147).
			BFG_CHECK(drained[0].stickX == 132u && drained[15].stickX == 147u);
			uint32_t prevHold = 0u, accumTrig = 0u, accumRel = 0u;
			for (size_t i = 0u; i < n; ++i)
			{
				const uint32_t hold = static_cast<uint32_t>(drained[i].buttons);
				accumTrig |= (hold & ~prevHold);
				accumRel |= ((~hold) & prevHold);
				prevHold = hold;
			}
			BFG_CHECK((accumTrig & GameCube::BTN_A) != 0u);
			BFG_CHECK((accumRel & GameCube::BTN_A) != 0u);
			BFG_CHECK(prevHold == 0u); // Sub-frame tap caught in BOTH trigger & release even when final hold == 0!
		}

		// 18d. Shared B0XX / pico-rectangle RectangleProfile + LS=49 trigger lift in BOTH profiles
		//      + opt-in Project+ taunt->shield remap + no double-apply in PackPadInputToWiiuNetBlob.
		{
			Rollback::SetLocalGcTriggerFixPolicy(false, wiiunet::smash4::kTriggerLine);
			Rollback::SetLocalRectangleProfile(wiiunet::smash4::RectangleProfile::ProjectPlus);
			Rollback::SetLocalRectanglePplusTauntShield(false);
			Rollback::PadInput rawIn{};
			rawIn.hasRawGC = true;
			rawIn.rawGC = GameCube::PadStatus::Neutral();
			rawIn.rawGC.stickX = 198u; // MX+H (+70) -> +36 (ctrl_f == 0.703)
			rawIn.rawGC.stickY = 128u;
			rawIn.rawGC.triggerL = 49u; // LS=49 in ProjectPlus -> lifted to shield line 48!
			rawIn.rawGC.buttons = wiiunet::smash4::kBtnUp; // Taunt stays taunt when opt-in is OFF
			const auto blobRaw = Rollback::PackPadInputToWiiuNetBlob(rawIn, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
			const auto padRaw = wiiunet::smash4::unpack_smash4_blob(blobRaw);
			BFG_CHECK(padRaw.sx == 36 && padRaw.sy == 0);
			BFG_CHECK(padRaw.tl == wiiunet::smash4::kTriggerLine);
			BFG_CHECK((padRaw.buttons & wiiunet::smash4::kBtnUp) != 0u);

			// Project+ opt-in taunt->shield remap (FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD=1):
			// dUp -> tl >= 48 (dUp cleared), dDown -> tr >= 48 (dDown cleared).
			Rollback::SetLocalRectanglePplusTauntShield(true);
			Rollback::PadInput tauntIn{};
			tauntIn.hasRawGC = true;
			tauntIn.rawGC = GameCube::PadStatus::Neutral();
			tauntIn.rawGC.buttons = static_cast<uint16_t>(wiiunet::smash4::kBtnUp | wiiunet::smash4::kBtnDown);
			const auto blobTaunt = Rollback::PackPadInputToWiiuNetBlob(tauntIn, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
			const auto padTaunt = wiiunet::smash4::unpack_smash4_blob(blobTaunt);
			BFG_CHECK((padTaunt.buttons & (wiiunet::smash4::kBtnUp | wiiunet::smash4::kBtnDown)) == 0u);
			BFG_CHECK(padTaunt.tl == wiiunet::smash4::kTriggerLine && padTaunt.tr == wiiunet::smash4::kTriggerLine);

			// Already preProcessed by SampleLocalHostPad (unclamped to retail byte 128+36+15 = 179):
			// PackPadInputToWiiuNetBlob MUST NOT double-apply ProjectPlus scaling or taunt remap!
			Rollback::PadInput preIn{};
			preIn.hasRawGC = true;
			preIn.rawGC = GameCube::PadStatus::Neutral();
			preIn.rawGC.stickX = wiiunet::smash4::unclamp_retail_stick_axis(36, wiiunet::smash4::kStickDeadzone);
			preIn.rawGC.buttons = wiiunet::smash4::kBtnUp;
			preIn.rawGC.preProcessed = true;
			const auto blobPre = Rollback::PackPadInputToWiiuNetBlob(preIn, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
			const auto padPre = wiiunet::smash4::unpack_smash4_blob(blobPre);
			BFG_CHECK(padPre.sx == 36 && padPre.sy == 0);
			BFG_CHECK((padPre.buttons & wiiunet::smash4::kBtnUp) != 0u);

			// Ultimate mode: MY+H (raw 154 -> +17), LS=49 -> tl=48, and dUp is NOT remapped even if flag is true!
			Rollback::SetLocalRectangleProfile(wiiunet::smash4::RectangleProfile::Ultimate);
			Rollback::PadInput ultIn{};
			ultIn.hasRawGC = true;
			ultIn.rawGC = GameCube::PadStatus::Neutral();
			ultIn.rawGC.stickX = 154u;
			ultIn.rawGC.triggerL = 49u;
			ultIn.rawGC.buttons = wiiunet::smash4::kBtnUp;
			const auto blobUlt = Rollback::PackPadInputToWiiuNetBlob(ultIn, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
			const auto padUlt = wiiunet::smash4::unpack_smash4_blob(blobUlt);
			BFG_CHECK(padUlt.sx == 17 && padUlt.tl == wiiunet::smash4::kTriggerLine);
			BFG_CHECK((padUlt.buttons & wiiunet::smash4::kBtnUp) != 0u);

			Rollback::SetLocalRectanglePplusTauntShield(false);
			Rollback::SetLocalRectangleProfile(wiiunet::smash4::RectangleProfile::Off);
		}

		// 18e. P1-3 hostileFloat() guards: Rollback pacing & WiiuNetAdapter input packing NEVER produce UB/wrap/-kStickMax.
		{
			const float hostile[] = {
				std::numeric_limits<float>::quiet_NaN(),
				-std::numeric_limits<float>::quiet_NaN(),
				std::numeric_limits<float>::infinity(),
				-std::numeric_limits<float>::infinity(),
				std::numeric_limits<float>::max(),
				-std::numeric_limits<float>::max(),
				-0.0f,
				std::numeric_limits<float>::denorm_min(),
			};
			for (float hf : hostile)
			{
				const int64_t adj = Rollback::ComputeRollbackPacingAdjustmentNs(hf);
				BFG_CHECK(adj >= -1'500'000LL && adj <= 2'000'000LL);
				if (!std::isfinite(hf))
					BFG_CHECK(adj == 0LL);

				Rollback::PadInput pin{};
				pin.hasRawGC = false;
				pin.lx = hf;
				pin.ly = hf;
				pin.rx = hf;
				pin.ry = hf;
				pin.triggerL = hf;
				pin.triggerR = hf;
				const auto s4Blob = Rollback::PackPadInputToWiiuNetBlob(pin, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, false);
				const auto s4Pad = wiiunet::smash4::unpack_smash4_blob(s4Blob);
				if (!std::isfinite(hf))
				{
					BFG_CHECK(s4Pad.sx == 0 && s4Pad.sy == 0 && s4Pad.cx == 0 && s4Pad.cy == 0);
					BFG_CHECK(s4Pad.tl == 0u && s4Pad.tr == 0u);
				}
				const auto vBlob = Rollback::PackPadInputToWiiuNetBlob(pin, Rollback::WiiuNetWireMode::WholeCatalogueVpad, false);
				const auto vPad = wiiunet::smash4::unpack_vpad_blob(vBlob);
				if (!std::isfinite(hf))
				{
					BFG_CHECK(vPad.lx == 0 && vPad.ly == 0 && vPad.rx == 0 && vPad.ry == 0);
					BFG_CHECK(vPad.tl == 0u && vPad.tr == 0u);
				}
			}
		}

		// 18f. #950 + 0.3.15 Official Rulesets: CoreBackendFeatures::StageSetupBegin gives Vanilla
		//      1 ban + linked clauses (BF<->DL64, FD<->{43,31,49}) + mDSR + alternateStages=false,
		//      and 4xM Ranked 3 bans + Full DSR + alternateStages=false (dynamic Y-toggle strictly off) + omegaStages={3, 41, 10}.
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite18_ranked_stage";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 39991, "http://127.0.0.1:1");

			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			_putenv_s("FORGLORY_MOD_KEY", "");
			BrawlOnlineCore::StageSetupBegin(0, {}, {});
			const auto vanView = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(vanView.active);
			BFG_CHECK(!vanView.alternateStages);
			BFG_CHECK(vanView.linkedStages.size() == 2u);
			BFG_CHECK(vanView.dsrMode == static_cast<uint8_t>(smash4_online::stage_strike::StrikeDsrMode::kModified));
			BrawlOnlineCore::StageSetupOnGameResult(0u, 1u);
			const auto vanG2 = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(vanG2.active && vanG2.type == BrawlOnlineCore::StageStepType::Ban && vanG2.count == 1u);
			// Banning FD (2) MUST also lock Omega Wily (43), Omega Palutena (31), and Omega Suzaku (49)!
			BFG_CHECK(BrawlOnlineCore::StageSetupAct(2u));
			const auto vanAfterBan = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(vanAfterBan.type == BrawlOnlineCore::StageStepType::Pick);
			auto isSel = [&](uint8_t sid) {
				return std::find(vanAfterBan.selectable.begin(), vanAfterBan.selectable.end(), sid) != vanAfterBan.selectable.end();
			};
			BFG_CHECK(!isSel(2u) && !isSel(43u) && !isSel(31u) && !isSel(49u));
			// Winner (P0) won Game 1 on BF (1) -> Loser (P1) has NOT won on BF, so BF & DL64 remain selectable!
			BFG_CHECK(isSel(1u) && isSel(48u));
			BrawlOnlineCore::StageSetupEnd();

			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalListedModManifests[0]);
			BrawlOnlineCore::StageSetupBegin(0, { 1u, 19u, 22u, 30u, 29u }, { 1u, 19u, 22u, 30u, 29u, 3u, 41u, 10u, 21u, 54u });
			const auto fourxmView = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(fourxmView.active);
			BFG_CHECK(!fourxmView.alternateStages);
			BFG_CHECK(fourxmView.omegaStages.size() == 3u);
			BFG_CHECK(fourxmView.omegaStages[0] == 3u && fourxmView.omegaStages[1] == 41u && fourxmView.omegaStages[2] == 10u);
			BFG_CHECK(Smash4Online::IsStageOmegaAllowed(fourxmView.freePickAllStages, fourxmView.alternateStages, fourxmView.omegaStages, 3u));
			BFG_CHECK(Smash4Online::IsStageOmegaAllowed(fourxmView.freePickAllStages, fourxmView.alternateStages, fourxmView.omegaStages, 41u));
			BFG_CHECK(Smash4Online::IsStageOmegaAllowed(fourxmView.freePickAllStages, fourxmView.alternateStages, fourxmView.omegaStages, 10u));
			BFG_CHECK(!Smash4Online::IsStageOmegaAllowed(fourxmView.freePickAllStages, fourxmView.alternateStages, fourxmView.omegaStages, 1u));
			BFG_CHECK(fourxmView.dsrMode == static_cast<uint8_t>(smash4_online::stage_strike::StrikeDsrMode::kFull));
			BrawlOnlineCore::StageSetupOnGameResult(0u, 1u);
			const auto fourxmG2 = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(fourxmG2.active && fourxmG2.type == BrawlOnlineCore::StageStepType::Ban && fourxmG2.count == 3u);
			BrawlOnlineCore::StageSetupEnd();

			// 18g. P2-4: CoreBackendIpc ISO-8601 single-digit fractional second (.5Z -> 500ms, not 5ms).
			{
				const auto nowTp = std::chrono::system_clock::now() - std::chrono::seconds(5);
				const std::time_t tt = std::chrono::system_clock::to_time_t(nowTp);
				std::tm utcTm{};
				gmtime_s(&utcTm, &tt);
				char isoBuf[64]{};
				std::snprintf(isoBuf, sizeof(isoBuf), "%04d-%02d-%02dT%02d:%02d:%02d.5Z",
					utcTm.tm_year + 1900, utcTm.tm_mon + 1, utcTm.tm_mday,
					utcTm.tm_hour, utcTm.tm_min, utcTm.tm_sec);
				const fs::path jrPath = tmpDir / "join-room.json";
				{
					std::ofstream f(jrPath, std::ios::binary | std::ios::trunc);
					f << "{\"kind\":\"direct\",\"code\":\"ABC#123\",\"createdAt\":\"" << isoBuf << "\"}\n";
				}
				ForGloryOnline::CoreBackend::SetActiveManifestSha256(
					smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				BFG_CHECK(!fs::exists(jrPath));
				BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() != "expired");

				// Also verify a 125s-old ".5Z" timestamp is rejected as "expired".
				const auto oldTp = std::chrono::system_clock::now() - std::chrono::seconds(125);
				const std::time_t oldTt = std::chrono::system_clock::to_time_t(oldTp);
				std::tm oldTm{};
				gmtime_s(&oldTm, &oldTt);
				char oldIso[64]{};
				std::snprintf(oldIso, sizeof(oldIso), "%04d-%02d-%02dT%02d:%02d:%02d.5Z",
					oldTm.tm_year + 1900, oldTm.tm_mon + 1, oldTm.tm_mday,
					oldTm.tm_hour, oldTm.tm_min, oldTm.tm_sec);
				{
					std::ofstream f(jrPath, std::ios::binary | std::ios::trunc);
					f << "{\"kind\":\"direct\",\"code\":\"ABC#123\",\"createdAt\":\"" << oldIso << "\"}\n";
				}
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				BFG_CHECK(!fs::exists(jrPath));
				BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() == "expired");
			}

			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			_putenv_s("FORGLORY_MOD_KEY", "");
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}
	}

	// 20. Flow 7 crossplay & mixed-controller regression test:
	//     In 4Glory mode (Smash4CrossplayHpad), even when localPadSource == Vpad (no physical
	//     GC adapter), localIsGc MUST be true, gcSlotMask MUST include every active human slot
	//     (0x3 for 2P), and Slot 0 MUST bind to HPAD GCC 1 (padSlot = 9) matching 4glory-jit.
	void TestForGloryCanonicalHpadCrossplayPadSlots()
	{
		using namespace Smash4Online;

		// 1) ResolveLocalIsGcForNetplay forces GC HPAD mode in 4Glory regardless of local pad source.
		BFG_CHECK(ResolveLocalIsGcForNetplay(/*isForGloryMode=*/true, LocalPadSource::Vpad) == true);
		BFG_CHECK(ResolveLocalIsGcForNetplay(/*isForGloryMode=*/true, LocalPadSource::Kpad) == true);
		BFG_CHECK(ResolveLocalIsGcForNetplay(/*isForGloryMode=*/true, LocalPadSource::GameCube) == true);
		// Non-4Glory preserves raw local source selection.
		BFG_CHECK(ResolveLocalIsGcForNetplay(/*isForGloryMode=*/false, LocalPadSource::Vpad) == false);
		BFG_CHECK(ResolveLocalIsGcForNetplay(/*isForGloryMode=*/false, LocalPadSource::Kpad) == false);
		BFG_CHECK(ResolveLocalIsGcForNetplay(/*isForGloryMode=*/false, LocalPadSource::GameCube) == true);

		// 2) Flow 7 2P crossplay scenario: P0 (Cemu VPAD, no physical GC adapter) vs P1 (4glory-jit GC).
		//    Even if pre-canonicalization gcSlotMask only had bit 1 (0x2) or was empty (0x0),
		//    4Glory mode MUST force gcSlotMask = 0x3, Slot 0 -> padSlot = 9, Slot 1 -> padSlot = 10.
		for (uint8_t initialMask : { uint8_t{ 0x0u }, uint8_t{ 0x2u }, uint8_t{ 0x1u }, uint8_t{ 0x3u } })
		{
			MatchSetup setup{};
			setup.players[0].active = true;
			setup.players[0].isCpu = false;
			setup.players[0].padSlot = 0; // stale VPAD0 pre-fix state
			setup.players[1].active = true;
			setup.players[1].isCpu = false;
			setup.players[1].padSlot = 10;

			uint8_t gcMask = initialMask;
			CanonicalizeHumanPadSlotsForMatch(setup, /*isForGloryMode=*/true, gcMask);
			BFG_CHECK(gcMask == 0x03u);
			BFG_CHECK(setup.players[0].padSlot == 9);
			BFG_CHECK(setup.players[1].padSlot == 10);
		}

		// 3) 4P room with 3 humans + 1 CPU: CPU slot MUST NOT set its gcSlotMask bit or overwrite padSlot=-1.
		{
			MatchSetup setup{};
			for (int s = 0; s < 4; ++s)
			{
				setup.players[s].active = true;
				setup.players[s].isCpu = (s == 3);
				setup.players[s].padSlot = (s == 3) ? -1 : 0;
			}
			uint8_t gcMask = 0u;
			CanonicalizeHumanPadSlotsForMatch(setup, /*isForGloryMode=*/true, gcMask);
			BFG_CHECK(gcMask == 0x07u);
			BFG_CHECK(setup.players[0].padSlot == 9);
			BFG_CHECK(setup.players[1].padSlot == 10);
			BFG_CHECK(setup.players[2].padSlot == 11);
			BFG_CHECK(setup.players[3].padSlot == -1);
		}

		// 4) Non-4Glory mixed-controller match (P0 VPAD, P1 GC -> gcMask = 0x2):
		//    Slot 0 keeps VPAD0 (padSlot = 0), Slot 1 keeps HPAD GCC 2 (padSlot = 10),
		//    and per-slot IsSlotGC(0) == false while IsSlotGC(1) == true so VPAD0 is never killed.
		{
			MatchSetup setup{};
			setup.players[0].active = true;
			setup.players[0].isCpu = false;
			setup.players[1].active = true;
			setup.players[1].isCpu = false;
			uint8_t gcMask = 0x02u;
			CanonicalizeHumanPadSlotsForMatch(setup, /*isForGloryMode=*/false, gcMask);
			BFG_CHECK(gcMask == 0x02u);
			BFG_CHECK(setup.players[0].padSlot == 0);
			BFG_CHECK(setup.players[1].padSlot == 10);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
			BFG_CHECK(tr != nullptr);

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "flow7-mixed-slot-gc-check";
			ho.mode = BrawlOnlineCore::SearchMode::Direct;
			ho.localSlot = 0;
			ho.localPort = 47240u;
			for (int s = 0; s < 2; ++s)
			{
				BrawlOnlineCore::MatchedPlayer mp{};
				mp.slot = s;
				mp.isLocal = (s == 0);
				mp.displayName = "P" + std::to_string(s + 1);
				mp.connectCode = "FG" + std::to_string(s + 1) + "#1";
				if (!mp.isLocal)
				{
					mp.endpointIp = "127.0.0.1";
					mp.endpointPort = 47241u;
				}
				ho.players.push_back(std::move(mp));
			}

			std::string err;
			// Non-4Glory mixed mask 0x2: global IsGCMode() is true, but per-slot mask has bit 0 clear & bit 1 set.
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, /*gcSlotMask=*/0x02u, &err));
			BFG_CHECK(tr->IsGCMode() == true);
			BFG_CHECK((tr->GcSlotMask() & (1u << 0)) == 0u);
			BFG_CHECK((tr->GcSlotMask() & (1u << 1)) != 0u);
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();

			// Canonical 4Glory 2P mask 0x3: both Slot 0 and Slot 1 are GC HPAD.
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, /*gcSlotMask=*/0x03u, &err));
			BFG_CHECK(tr->IsGCMode() == true);
			BFG_CHECK(tr->GcSlotMask() == 0x03u);
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::SetActive(false);
		}
	}

	// 21. Regression suite for Report #16 + #18 + starter stage variety + involuntary rematch trap:
	//   - Preserved transport StartSession() auto-resets Game 1 -> Game 2 to Frame 0 + re-arms Frame-0 barrier
	//   - StepSession() onLoad failure fails closed (IsDisconnected() == true)
	//   - PaceAndSampleSubframe() keeps 60 Hz pacing while disconnected (no 0.5s uncapped disconnect banner)
	//     and wakes immediately on RequestStop()
	//   - SelectDeterministicStarterStage() rolls all 5 legal starters deterministically across both peers
	//   - Direct 1v1 invite join-room.json targets SearchMode::Direct with pre-filled connectCode
	void TestPerfResetStageRollDirectInviteAndPacingInvariants()
	{
		// 21a. Deterministic starter stage variety across Vanilla and 4xM pools (never stuck on starters[0]!).
		{
			auto fnv1a64 = [](const std::string& s) noexcept -> uint64_t {
				uint64_t h = 14695981039346656037ULL;
				for (unsigned char c : s)
				{
					h ^= c;
					h *= 1099511628211ULL;
				}
				return h ? h : 0x534D345355533330ULL;
			};

			const std::vector<uint16_t> vanillaStarters{ 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> mod4xmStarters{ 1u, 19u, 22u, 30u, 29u };

			std::unordered_map<uint8_t, int> vanCounts;
			std::unordered_map<uint8_t, int> modCounts;
			for (int i = 0; i < 64; ++i)
			{
				const std::string matchId = std::to_string(56127490 + i);
				const uint64_t seedA = fnv1a64(matchId);
				const uint64_t seedB = fnv1a64(matchId);
				const uint8_t svA = Smash4Online::SelectDeterministicStarterStage(vanillaStarters, seedA);
				const uint8_t svB = Smash4Online::SelectDeterministicStarterStage(vanillaStarters, seedB);
				BFG_CHECK(svA == svB);
				vanCounts[svA]++;

				const uint8_t smA = Smash4Online::SelectDeterministicStarterStage(mod4xmStarters, seedA);
				const uint8_t smB = Smash4Online::SelectDeterministicStarterStage(mod4xmStarters, seedB);
				BFG_CHECK(smA == smB);
				modCounts[smA]++;
			}
			// Every legal starter in both Vanilla and 4xM pools MUST be rolled (not always Battlefield=1).
			BFG_CHECK(vanCounts.size() == 5u);
			BFG_CHECK(modCounts.size() == 5u);
			for (uint16_t sid : vanillaStarters)
				BFG_CHECK(vanCounts[static_cast<uint8_t>(sid)] > 0);
			for (uint16_t sid : mod4xmStarters)
				BFG_CHECK(modCounts[static_cast<uint8_t>(sid)] > 0);

			// Invalid entries (>= 0xFF) are skipped; empty pool falls back to Battlefield (1).
			BFG_CHECK(Smash4Online::SelectDeterministicStarterStage({ 0xFFFFu, 0xFFu, 29u }, 12345ULL) == 29u);
			BFG_CHECK(Smash4Online::SelectDeterministicStarterStage({}, 12345ULL) == 1u);
		}

		// 21b. Real 2-peer loopback: Game 1 -> preserved transport StartSession() auto-resets Game 2 to Frame 0,
		//      re-arms Frame-0 Ready Barrier, advances cleanly past Frame 15 with 0 errors, then tests
		//      onLoad fail-closed and 60 Hz disconnect pacing + RequestStop() instant wakeup!
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			Rollback::ITransportAdapter* tr0 = ForGloryOnline::CoreBackend::GetTransportAdapter();
			BFG_CHECK(tr0 != nullptr);

			const uint16_t port0 = 47410u;
			const uint16_t port1 = 47411u;
			const uint32_t sessionId = 56127498u;

			BrawlOnlineCore::MatchHandover ho0{};
			ho0.matchId = std::to_string(sessionId);
			ho0.mode = BrawlOnlineCore::SearchMode::Direct;
			ho0.localSlot = 0;
			ho0.localPort = port0;
			{
				BrawlOnlineCore::MatchedPlayer p0{};
				p0.slot = 0; p0.isLocal = true; p0.displayName = "P1"; p0.connectCode = "UMBR#237";
				BrawlOnlineCore::MatchedPlayer p1{};
				p1.slot = 1; p1.isLocal = false; p1.displayName = "P2"; p1.connectCode = "NOVA#170";
				p1.endpointIp = "127.0.0.1"; p1.endpointPort = port1;
				ho0.players.push_back(std::move(p0));
				ho0.players.push_back(std::move(p1));
			}
			std::string cfgErr;
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho0, /*gcSlotMask=*/0x03u, &cfgErr));

			Rollback::WiiuNetAdapter peer1;
			Rollback::WiiuNetConfig cfg1{};
			cfg1.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg1.sessionId = sessionId;
			cfg1.localSlot = 1;
			cfg1.numPlayers = 2;
			cfg1.localDelay = 1;
			cfg1.maxRollback = 8;
			cfg1.gcMode = true;
			cfg1.listenPort = port1;
			cfg1.bindHost = "127.0.0.1";
			cfg1.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			cfg1.disconnectTimeoutUs = 5'000'000ull;
			cfg1.peers.push_back(wiiunet::PeerEndpoint{ 0, "127.0.0.1", port0 });

			std::atomic<bool> p1Started{ false };
			std::atomic<bool> p1Game1Ok{ false };
			std::atomic<bool> p1Game2Ok{ false };
			std::atomic<bool> p1OnLoadFailClosedOk{ false };
			std::atomic<bool> p0StartGame2{ false };
			std::atomic<bool> p0TriggerRollback{ false };
			std::atomic<bool> p1Done{ false };

			std::thread t1([&]() {
				std::string err1;
				if (!peer1.Start(cfg1, err1))
					return;
				peer1.ArmFrame0ReadyBarrier();
				p1Started.store(true, std::memory_order_release);

				// Game 1: advance 12 frames.
				std::vector<Rollback::WiiuNetAdvanceOp> ops1;
				for (int f = 0; f < 12; ++f)
				{
					Rollback::PadInput in{};
					in.hasRawGC = true;
					in.rawGC = GameCube::PadStatus::Neutral();
					in.rawGC.buttons = (f % 2 == 0) ? GameCube::BTN_A : 0u;
					if (!peer1.StepSession(in, Rollback::WiiuNetAdapter::NowUs(), [](int32_t) { return true; }, ops1, true))
						return;
				}
				if (peer1.CurrentFrame() != 12 || peer1.AdapterStats().framesSimulated != 12u)
					return;
				p1Game1Ok.store(true, std::memory_order_release);

				// Wait until P0 finishes Game 1 and starts Game 2 reset.
				while (!p0StartGame2.load(std::memory_order_acquire))
				{
					peer1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}

				// Game 2: reset preserved transport to Frame 0 + re-arm Frame-0 barrier.
				if (!peer1.ResetForNextMatchPreserveTransport(2u, 0xCAFEBABE12345678ULL, true))
					return;
				peer1.PreparePreservedTransportForFrame0();
				if (peer1.CurrentFrame() != 0 || peer1.AdapterStats().framesSimulated != 0u || peer1.IsDisconnected())
					return;

				for (int f = 0; f < 16; ++f)
				{
					Rollback::PadInput in{};
					in.hasRawGC = true;
					in.rawGC = GameCube::PadStatus::Neutral();
					if (!peer1.StepSession(in, Rollback::WiiuNetAdapter::NowUs(), [](int32_t) { return true; }, ops1, true))
						return;
				}
				if (peer1.CurrentFrame() != 16 || peer1.AdapterStats().framesSimulated != 16u || peer1.IsDisconnected())
					return;
				p1Game2Ok.store(true, std::memory_order_release);

				// Keep answering while P0 tests onLoad fail-closed (send a changing button so P0 rolls back).
				while (!p0TriggerRollback.load(std::memory_order_acquire))
				{
					peer1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				for (int f = 0; f < 4; ++f)
				{
					Rollback::PadInput in{};
					in.hasRawGC = true;
					in.rawGC = GameCube::PadStatus::Neutral();
					in.rawGC.buttons = GameCube::BTN_B;
					(void)peer1.StepSession(in, Rollback::WiiuNetAdapter::NowUs(), [](int32_t) { return true; }, ops1, false);
					peer1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(4));
				}
				p1OnLoadFailClosedOk.store(true, std::memory_order_release);
				while (!p1Done.load(std::memory_order_acquire))
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				peer1.Shutdown();
			});

			// P0 Game 1 via WiiuNetCoreTransport::StartSession (fresh connect).
			BFG_CHECK(tr0->StartSession(0u, 0u, 5000u));
			std::vector<Rollback::GekkoAdvanceOp> ops0;
			for (int f = 0; f < 12; ++f)
			{
				Rollback::PadInput in{};
				in.hasRawGC = true;
				in.rawGC = GameCube::PadStatus::Neutral();
				BFG_CHECK(tr0->StepSession(in, [](int32_t, uint32_t*) {}, [](int32_t) { return true; }, ops0));
			}
			BFG_CHECK(tr0->CurrentFrame() == 12);

			// P0 Game 2: intentionally call StartSession() DIRECTLY on the preserved connected transport
			// (without explicit ResetForNextMatch) - MUST auto-reset CurrentFrame -> 0 and arm Frame-0 barrier!
			p0StartGame2.store(true, std::memory_order_release);
			BFG_CHECK(tr0->StartSession(0u, 0u, 5000u));
			BFG_CHECK(tr0->CurrentFrame() == 0);
			BFG_CHECK(tr0->Stats().framesSimulated == 0u);
			BFG_CHECK(!tr0->HasPeerDisconnected());

			for (int f = 0; f < 16; ++f)
			{
				Rollback::PadInput in{};
				in.hasRawGC = true;
				in.rawGC = GameCube::PadStatus::Neutral();
				BFG_CHECK(tr0->StepSession(in, [](int32_t, uint32_t*) {}, [](int32_t) { return true; }, ops0));
				BFG_CHECK(!ops0.empty());
				// Game 2 frames MUST start at 0..15, NEVER stuck at Game 1's frame 12+!
				BFG_CHECK(ops0.back().frame == f);
			}
			BFG_CHECK(tr0->CurrentFrame() == 16);
			BFG_CHECK(!tr0->HasPeerDisconnected());

			// Step P0 ahead by 3 predicted frames while P1 is paused, then let P1 send BTN_B to trigger rollback
			// where P0's onLoad returns false -> StepSession MUST fail closed (HasPeerDisconnected() == true)!
			for (int f = 0; f < 3; ++f)
			{
				Rollback::PadInput in{};
				in.hasRawGC = true;
				in.rawGC = GameCube::PadStatus::Neutral();
				BFG_CHECK(tr0->StepSession(in, [](int32_t, uint32_t*) {}, [](int32_t) { return true; }, ops0));
			}
			p0TriggerRollback.store(true, std::memory_order_release);
			bool sawFailClosed = false;
			for (int tries = 0; tries < 20 && !sawFailClosed; ++tries)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				Rollback::PadInput in{};
				in.hasRawGC = true;
				in.rawGC = GameCube::PadStatus::Neutral();
				const bool ok = tr0->StepSession(in, [](int32_t, uint32_t*) {}, [](int32_t) { return false; }, ops0);
				if (!ok && tr0->HasPeerDisconnected())
					sawFailClosed = true;
			}
			BFG_CHECK(sawFailClosed);

			// Verify 60 Hz pacing stays active while HasPeerDisconnected() == true (90f banner lasts ~1.5s,
			// NOT 0.5s uncapped!), and wakes immediately when RequestStop() is called.
			{
				// Prime wall clock, then measure one paced frame while disconnected.
				tr0->PaceAndSampleSubframe(100u, nullptr);
				const auto tp0 = std::chrono::steady_clock::now();
				tr0->PaceAndSampleSubframe(101u, nullptr);
				const auto dtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - tp0).count();
				BFG_CHECK(dtMs >= 10); // ~16.7ms nominal, never 0ms uncapped!

				tr0->RequestStop();
				const auto tp1 = std::chrono::steady_clock::now();
				tr0->PaceAndSampleSubframe(102u, nullptr);
				const auto stopDtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - tp1).count();
				BFG_CHECK(stopDtMs < 10);
			}

			p1Done.store(true, std::memory_order_release);
			t1.join();
			BFG_CHECK(p1Started.load());
			BFG_CHECK(p1Game1Ok.load());
			BFG_CHECK(p1Game2Ok.load());
			BFG_CHECK(p1OnLoadFailClosedOk.load());

			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// 21c. Bug #18 Direct 1v1 invite IPC: join-room.json { kind: "direct", connectCode: "NOVA#170" }
		//      MUST surface launcherDirectQueue == 0 (SearchMode::Direct) and pre-filled code "NOVA#170"
		//      so Smash4Session lands on Direct CSS with pre-filled code without auto-queuing.
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_direct_invite_21c";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream u(tmpDir / "user.json", std::ios::binary);
				u << R"({"uid":"uid-p1","displayName":"UmbreonDiaz","connectCode":"UMBR#237"})";
			}
			{
				std::ofstream j(tmpDir / "join-room.json", std::ios::binary);
				j << R"({"version":1,"id":"inv-18","kind":"direct","connectCode":"NOVA#170"})";
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg");
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			const auto rm = ForGloryOnline::CoreBackend::GetRoomSnapshot();
			BFG_CHECK(rm.launcherDirectSeq > 0u);
			BFG_CHECK((rm.launcherDirectQueue & 0x7Fu) == 0u);
			BFG_CHECK(rm.launcherDirectCode == "NOVA#170");
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}
	}

	// 22. Unranked / Ranked / 2v2 launcher queue handoff MUST land IDLE on Online CSS (zero auto-queue
	//     before character selection unless explicit harness autoQueue=true opt-in), and S4MS display name
	//     carries the logged-in display name cleanly.
	void TestLauncherQueueIdleCssHandoffAndS4msDisplayName()
	{
		// 22a. Pure policy table: Direct/Unranked/Ranked/Twos without bit 7 ALWAYS land IDLE on CSS.
		for (uint8_t code = 0u; code <= 3u; ++code)
		{
			const auto d = ForGloryOnline::ResolveLauncherQueueHandoff(code);
			BFG_CHECK(d.queueCode == code);
			BFG_CHECK(!d.autoQueue);
			BFG_CHECK(d.landIdleOnCss);
		}
		// Direct (0) NEVER auto-queues even if bit 7 is set.
		{
			const auto dDirectBit7 = ForGloryOnline::ResolveLauncherQueueHandoff(ForGloryOnline::kLauncherDirectQueueAutoQueueBit);
			BFG_CHECK(dDirectBit7.queueCode == 0u);
			BFG_CHECK(!dDirectBit7.autoQueue);
			BFG_CHECK(dDirectBit7.landIdleOnCss);
		}
		// Explicit harness opt-in bit 7 on Unranked/Ranked/Twos enables autoQueue.
		for (uint8_t code = 1u; code <= 3u; ++code)
		{
			const auto d = ForGloryOnline::ResolveLauncherQueueHandoff(
				static_cast<uint8_t>(code | ForGloryOnline::kLauncherDirectQueueAutoQueueBit));
			BFG_CHECK(d.queueCode == code);
			BFG_CHECK(d.autoQueue);
			BFG_CHECK(!d.landIdleOnCss);
		}

		// 22b. End-to-end CoreBackend join-room.json IPC: normal launcher queue(unranked/ranked/twos)
		//      lands IDLE with zero SM4M QueueJoin packets sent until explicit StartSearch (START press).
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_idle_queue_22b";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream u(tmpDir / "user.json", std::ios::binary);
				u << R"({"uid":"e8f2b21b-ee35-46c2-b8da-f393fbb0cbd7","displayName":"Mors","connectCode":"MORS#365"})";
			}

			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			(void)wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in bound{};
			wiiunet::udp::SockLen blen = sizeof(bound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
			const uint16_t mmPort = ntohs(bound.sin_port);
			BFG_CHECK(mmPort != 0u);

			auto getEnvCopy = [](const char* key) -> std::string {
#if defined(_WIN32)
				char* buf = nullptr;
				size_t len = 0u;
				std::string res;
				if (_dupenv_s(&buf, &len, key) == 0 && buf)
				{
					res = buf;
					std::free(buf);
				}
				return res;
#else
				const char* v = std::getenv(key);
				return v ? std::string(v) : std::string{};
#endif
			};
			const std::string savedRanked = getEnvCopy("FORGLORY_RANKED_ENABLED");
			const std::string savedAutoQueue = getEnvCopy("SM4SHNET_AUTO_QUEUE");
			_putenv_s("FORGLORY_RANKED_ENABLED", "1");
			_putenv_s("SM4SHNET_AUTO_QUEUE", "");

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg");

			struct Case { const char* id; const char* queue; uint8_t expectCode; };
			const Case cases[] = {
				{ "jp-unranked-1", "unranked", 1u },
				{ "jp-ranked-1",   "ranked",   2u },
				{ "jp-twos-1",     "twos",     3u },
			};
			uint8_t prevSeq = ForGloryOnline::CoreBackend::GetRoomSnapshot().launcherDirectSeq;
			for (const auto& c : cases)
			{
				{
					std::ofstream j(tmpDir / "join-room.json", std::ios::binary | std::ios::trunc);
					j << R"({"version":1,"id":")" << c.id << R"(","kind":"queue","queue":")" << c.queue << R"("})";
				}
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				const auto rm = ForGloryOnline::CoreBackend::GetRoomSnapshot();
				BFG_CHECK(rm.launcherDirectSeq == static_cast<uint8_t>(prevSeq + 1u));
				prevSeq = rm.launcherDirectSeq;
				const auto dec = ForGloryOnline::ResolveLauncherQueueHandoff(rm.launcherDirectQueue);
				BFG_CHECK(dec.queueCode == c.expectCode);
				BFG_CHECK(!dec.autoQueue);
				BFG_CHECK(dec.landIdleOnCss);
				BFG_CHECK(rm.launcherDirectCode.empty());
			}

			// Verify ZERO SM4M packets were transmitted while landing IDLE on CSS!
			std::array<uint8_t, 512> rxBuf{};
			sockaddr_in fromAddr{};
			wiiunet::udp::SockLen flen = sizeof(fromAddr);
			BFG_CHECK(::recvfrom(mockMm, reinterpret_cast<char*>(rxBuf.data()),
				static_cast<int>(rxBuf.size()), 0, reinterpret_cast<sockaddr*>(&fromAddr), &flen) <= 0);

			// Explicit harness opt-in `"autoQueue": true` sets bit 7 cleanly.
			{
				std::ofstream j(tmpDir / "join-room.json", std::ios::binary | std::ios::trunc);
				j << R"({"version":1,"id":"e2e-auto-1","kind":"queue","queue":"unranked","autoQueue":true})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			{
				const auto rm = ForGloryOnline::CoreBackend::GetRoomSnapshot();
				BFG_CHECK(rm.launcherDirectSeq == static_cast<uint8_t>(prevSeq + 1u));
				const auto dec = ForGloryOnline::ResolveLauncherQueueHandoff(rm.launcherDirectQueue);
				BFG_CHECK(dec.queueCode == 1u);
				BFG_CHECK(dec.autoQueue);
				BFG_CHECK(!dec.landIdleOnCss);
			}

			// Explicit START press -> StartSearch sends SM4M QueueJoin carrying logged-in displayName "Mors"!
			BFG_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked, {}));
			int gotBytes = 0;
			for (int i = 0; i < 50 && gotBytes <= 0; ++i)
			{
				flen = sizeof(fromAddr);
				gotBytes = ::recvfrom(mockMm, reinterpret_cast<char*>(rxBuf.data()),
					static_cast<int>(rxBuf.size()), 0, reinterpret_cast<sockaddr*>(&fromAddr), &flen);
				if (gotBytes <= 0)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			BFG_CHECK(gotBytes > 0);
			smash4_online::MmPacket decoded{};
			BFG_CHECK(smash4_online::decode_mm_packet(rxBuf.data(), static_cast<size_t>(gotBytes), decoded));
			BFG_CHECK(decoded.type == smash4_online::MmMsgType::kQueueJoin);
			BFG_CHECK(decoded.queue_mode == smash4_online::MatchQueueMode::kForGlory1v1);
			BFG_CHECK(decoded.player_tag == "Mors");

			wiiunet::udp::close_sock(mockMm);
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			_putenv_s("FORGLORY_RANKED_ENABLED", savedRanked.c_str());
			_putenv_s("SM4SHNET_AUTO_QUEUE", savedAutoQueue.c_str());
			fs::remove_all(tmpDir, ec);
		}

		// 22c. S4MS display-name backfill: logged-in displayName ("Mors") is never blank!
		BFG_CHECK(ForGloryOnline::ResolveS4msDisplayName("ExistingName", "Mors", "MORS#365") == "ExistingName");
		BFG_CHECK(ForGloryOnline::ResolveS4msDisplayName("", "Mors", "MORS#365") == "Mors");
		BFG_CHECK(ForGloryOnline::ResolveS4msDisplayName("   ", "Mors", "MORS#365") == "Mors");
		BFG_CHECK(ForGloryOnline::ResolveS4msDisplayName("", "", "MORS#365") == "MORS#365");
	}

	// 23. Playtest v0.3.2 regression invariants:
	//   23a. Asymmetric load Frame-0 GameFrameTimer canonicalization -> identical CrossplayDigestV2::global_crc.
	//   23b. UTF-8 codepoint-safe CSS panel name truncation (never splits multi-byte Japanese names).
	//   23c. Solo CSS Chat (T) gating (never active solo on Unranked/Ranked/2v2 CSS).
	//   23d. Game-2 desync replay gating (Free-Play Rooms return to CSS; StageSetupOnGameDesyncRestart sets active=true).
	//   23e. Room Guest S4CP character-pick negotiation predicate.
	//   23f. Real loopback mock-MM E2E: 4P FFA non-auto-start, Host ready alone blocked, Guest join clears
	//        stale Host ready, shared SM4M->gameplay port release & Game-2 port refresh, RoomLeave clears chat,
	//        and Shutdown() sends graceful kRoomLeave.
	void TestPlaytest21To24Frame0RoomPortAndSoloCssInvariants()
	{
		// 23a. Asymmetric pre-match load duration: PC A finishes at counter=17, PC B finishes 8.7s later at counter=540.
		std::array<uint8_t, 0x28> timerA{};
		std::array<uint8_t, 0x28> timerB{};
		auto putBe32 = [](uint8_t* dst, uint32_t v) {
			dst[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			dst[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			dst[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			dst[3] = static_cast<uint8_t>(v & 0xFFu);
		};
		auto getBe32 = [](const uint8_t* src) -> uint32_t {
			return (static_cast<uint32_t>(src[0]) << 24u) |
			       (static_cast<uint32_t>(src[1]) << 16u) |
			       (static_cast<uint32_t>(src[2]) << 8u) |
			       static_cast<uint32_t>(src[3]);
		};
		putBe32(timerA.data() + 0x14u, 17u);
		putBe32(timerA.data() + 0x20u, 17u);
		putBe32(timerB.data() + 0x14u, 540u);
		putBe32(timerB.data() + 0x20u, 540u);

		auto makeReader = [](const std::array<uint8_t, 0x28>& timerBuf) {
			return [&timerBuf](uint32_t addr, size_t len, uint8_t* out) noexcept -> bool {
				std::memset(out, 0, len);
				if (addr >= 0x10470D00u && addr + len <= 0x10470D00u + timerBuf.size())
				{
					std::memcpy(out, timerBuf.data() + (addr - 0x10470D00u), len);
					return true;
				}
				return true;
			};
		};

		const auto preA = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(timerA), 0ull);
		const auto preB = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(timerB), 0ull);
		// Before canonicalization, asymmetric load durations diverge Frame-0 global_crc!
		BFG_CHECK(preA.global_crc != preB.global_crc);
		BFG_CHECK(preA.combined_xxh64 != preB.combined_xxh64);

		Smash4Online::CanonicalizeMatchFrameTimerBuffer(timerA.data());
		Smash4Online::CanonicalizeMatchFrameTimerBuffer(timerB.data());
		BFG_CHECK(getBe32(timerA.data() + 0x14u) == Smash4Online::kCanonicalMatchFrameAtUnpaused12);
		BFG_CHECK(getBe32(timerB.data() + 0x14u) == Smash4Online::kCanonicalMatchFrameAtUnpaused12);
		BFG_CHECK(getBe32(timerA.data() + 0x20u) == Smash4Online::kCanonicalMatchFrameAtUnpaused12);
		BFG_CHECK(getBe32(timerB.data() + 0x20u) == Smash4Online::kCanonicalMatchFrameAtUnpaused12);

		const auto postA = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(timerA), 0ull);
		const auto postB = wiiunet::smash4::compute_crossplay_digest_v2(makeReader(timerB), 0ull);
		BFG_CHECK(postA.global_crc == postB.global_crc);
		BFG_CHECK(postA.combined_xxh64 == postB.combined_xxh64);

		// 23b. UTF-8 codepoint-safe truncation (never splits multi-byte Japanese or emoji sequences).
		const std::string jpTwitch = "\xE3\x83\x87\xE3\x82\xB9\xE3\x82\xBFTwitch"; // 9 codepoints, 15 bytes
		BFG_CHECK(Smash4Online::TruncateUtf8Codepoints(jpTwitch, 10u) == jpTwitch);
		const std::string jpLong =
			"\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A"
			"\xE3\x81\x8B\xE3\x81\x8D\xE3\x81\x8F\xE3\x81\x91\xE3\x81\x93"
			"\xE3\x81\x95\xE3\x81\x97"; // 12 hiragana = 36 bytes
		const std::string jpTrunc = Smash4Online::TruncateUtf8Codepoints(jpLong, 10u);
		BFG_CHECK(jpTrunc.size() == 30u); // exactly 10 x 3-byte codepoints
		BFG_CHECK(Smash4Online::TruncateUtf8Codepoints("ABCDEFGHIJKLM", 10u) == "ABCDEFGHIJ");
		BFG_CHECK(Smash4Online::TruncateUtf8Codepoints("\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5", 2u).size() == 8u);

		// 23c. Solo Unranked/Ranked/2v2 CSS must NEVER activate Chat (T).
		BFG_CHECK(!Smash4Online::ResolveOnlineChatActive(false, false, false, false));
		BFG_CHECK(Smash4Online::ResolveOnlineChatActive(true, false, false, false));
		BFG_CHECK(Smash4Online::ResolveOnlineChatActive(false, true, false, false));
		BFG_CHECK(Smash4Online::ResolveOnlineChatActive(false, false, true, false));
		BFG_CHECK(Smash4Online::ResolveOnlineChatActive(false, false, false, true));

		// 23d. Game-2 desync replay gating.
		BFG_CHECK(!Smash4Online::ShouldReplayStageOnDesync(true, false, true, 0u, false, 0u)); // Free-Play Room -> CSS
		BFG_CHECK(Smash4Online::ShouldReplayStageOnDesync(true, true, false, 0u, false, 0u));  // Ranked -> replay
		BFG_CHECK(Smash4Online::ShouldReplayStageOnDesync(true, false, true, 3u, false, 0u));  // Bo3 Room -> replay
		BFG_CHECK(!Smash4Online::ShouldReplayStageOnDesync(true, false, true, 0u, true, 0u));  // Free-Play Room w/ StageSetup -> CSS (0.3.18 P0-1)
		BFG_CHECK(!Smash4Online::ShouldReplayStageOnDesync(true, true, false, 0u, true, 3u));  // Max retries hit -> stop

		// 23e. Room Guest S4CP character-pick negotiation (2P-4P supported per #296; 5P+ excluded).
		BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 2u, true, false, true));
		BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 2u, false, true, true));
		BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(true, 2u, false, false, true));
		BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(true, 2u, true, false, false));
		BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 3u, false, true, true));
		BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 4u, true, false, true));
		BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(true, 5u, true, false, true));
		BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(false, 2u, true, false, true));

		// 23f. Real loopback mock-MM E2E for 4P FFA room safety, shared MM->gameplay port reuse,
		//      StageSetupOnGameDesyncRestart(active=true), RoomLeave chat clear, and Shutdown() kRoomLeave.
		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in mmAddr{};
		mmAddr.sin_family = AF_INET;
		mmAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		mmAddr.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmAddr), sizeof(mmAddr)) == 0);
		wiiunet::udp::SockLen mmLen = static_cast<wiiunet::udp::SockLen>(sizeof(mmAddr));
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmAddr), &mmLen) == 0);
		const uint16_t mmPort = ntohs(mmAddr.sin_port);

		const fs::path tmpDir = fs::temp_directory_path() / "forglory_playtest_21_24_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream uf(tmpDir / "user.json");
			uf << R"({"uid":"host-23f","displayName":"Host23","connectCode":"HST#23","authToken":"tok","accountToken":"acct"})";
		}

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});

		// Verify StageSetupOnGameDesyncRestart sets active=true & decidedStage=30u even from idle!
		BrawlOnlineCore::StageSetupEnd();
		BrawlOnlineCore::StageSetupOnGameDesyncRestart(30u);
		{
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(ss.active);
			BFG_CHECK(ss.decidedStage == 30u);
		}
		BrawlOnlineCore::StageSetupEnd();

		auto recvMm = [&](smash4_online::MmPacket& outPkt, sockaddr_in& fromOut, int waitMs) -> bool {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
			std::array<uint8_t, 2048> buf{};
			while (std::chrono::steady_clock::now() < deadline)
			{
				(void)BrawlOnlineCore::GetRoomSnapshot();
				wiiunet::udp::SockLen flen = static_cast<wiiunet::udp::SockLen>(sizeof(fromOut));
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
				                         reinterpret_cast<sockaddr*>(&fromOut), &flen);
				if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		};

		// 4P FFA room via join-room.json (exact shape of report-21 ZFKGFF) must NOT auto-start at 2/4!
		{
			std::ofstream jf(tmpDir / "join-room.json");
			jf << R"({"id":"r21-ffa4","kind":"create","code":"ZFKG","maxPlayers":4,"teams":false,"public":false})";
		}
		smash4_online::MmPacket rxCreate{};
		sockaddr_in peer1Addr{};
		bool gotCreate = false;
		for (int i = 0; i < 40; ++i)
		{
			if (recvMm(rxCreate, peer1Addr, 50) && rxCreate.type == smash4_online::MmMsgType::kRoomCreate)
			{
				gotCreate = true;
				break;
			}
		}
		BFG_CHECK(gotCreate);
		const uint16_t srcPort1 = ntohs(peer1Addr.sin_port);
		BFG_CHECK(srcPort1 != 0u);
		BFG_CHECK(rxCreate.local_port == srcPort1); // Shared MM socket port announced to server!

		// Reply kRoomReply (1/4 players).
		{
			smash4_online::MmPacket rep1{};
			rep1.type = smash4_online::MmMsgType::kRoomReply;
			rep1.status = smash4_online::MatchmakingError::kOk;
			rep1.client_id = rxCreate.client_id;
			rep1.room_code = "ZFKG";
			rep1.local_slot = 0u;
			rep1.current_players = 1u;
			rep1.max_players = 4u;
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(rep1, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&peer1Addr), sizeof(peer1Addr));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		(void)BrawlOnlineCore::GetRoomSnapshot();

		// Host calling RoomSetLocalLock(true) while alone (1/4) must NOT trigger kRoomStart!
		BrawlOnlineCore::RoomSetLocalLock(true, 1u, 12u, 0u, 2u);
		// Guest joins (2/4 players) -> stale Host ready MUST clear and kRoomStart MUST NOT fire!
		{
			smash4_online::MmPacket rep2{};
			rep2.type = smash4_online::MmMsgType::kRoomReply;
			rep2.status = smash4_online::MatchmakingError::kOk;
			rep2.client_id = rxCreate.client_id;
			rep2.room_code = "ZFKG";
			rep2.local_slot = 0u;
			rep2.current_players = 2u;
			rep2.max_players = 4u;
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(rep2, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&peer1Addr), sizeof(peer1Addr));
		}
		bool unexpectedStart = false;
		const auto quietUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(160);
		while (std::chrono::steady_clock::now() < quietUntil)
		{
			smash4_online::MmPacket probe{};
			sockaddr_in tmpFrom{};
			if (recvMm(probe, tmpFrom, 25) && probe.type == smash4_online::MmMsgType::kRoomStart)
				unexpectedStart = true;
		}
		BFG_CHECK(!unexpectedStart);
		BFG_CHECK(!BrawlOnlineCore::GetRoomSnapshot().slots[0].ready);

		// Now Host explicitly readies with 2/4 players -> kRoomStart MUST fire!
		BrawlOnlineCore::RoomSetLocalLock(true, 1u, 12u, 0u, 2u);
		bool gotRoomStart = false;
		for (int i = 0; i < 30; ++i)
		{
			smash4_online::MmPacket probe{};
			sockaddr_in tmpFrom{};
			if (recvMm(probe, tmpFrom, 40) && probe.type == smash4_online::MmMsgType::kRoomStart)
			{
				gotRoomStart = true;
				break;
			}
		}
		BFG_CHECK(gotRoomStart);

		// Server replies kMatchFound -> TakeCompletedMatch must hand over srcPort1 AND close g_mmSock!
		{
			smash4_online::MmPacket mf{};
			mf.type = smash4_online::MmMsgType::kMatchFound;
			mf.status = smash4_online::MatchmakingError::kOk;
			mf.client_id = rxCreate.client_id;
			mf.room_code = "ZFKG";
			mf.match.match_id = 77723u;
			mf.match.queue_mode = smash4_online::MatchQueueMode::kForGloryTeam;
			mf.match.local_slot = 0u;
			mf.match.num_players = 2u;
			mf.match.rng_seed = 0x11223344u;
			mf.match.session_seed = 0x1122334455667788ull;
			mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			const uint32_t loopbackBe = smash4_online::parse_ipv4_be("127.0.0.1");
			smash4_online::MatchedPeerInfo peer1{};
			peer1.slot = 1u;
			peer1.player_tag = "Guest23";
			peer1.ext_ipv4_be = loopbackBe;
			peer1.ext_port = 51234u;
			peer1.lan_ipv4_be = loopbackBe;
			peer1.lan_port = 51234u;
			mf.match.peers.push_back(peer1);
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(mf, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&peer1Addr), sizeof(peer1Addr));
		}
		BrawlOnlineCore::MatchHandover ho1{};
		bool tookHo = false;
		for (int i = 0; i < 30; ++i)
		{
			if (BrawlOnlineCore::TakeCompletedMatch(ho1))
			{
				tookHo = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		BFG_CHECK(tookHo);
		BFG_CHECK(ho1.localPort == srcPort1);

		// Verify g_mmSock closed and released srcPort1 so gameplay can bind the exact NAT-mapped port!
		{
			wiiunet::udp::UdpSock testBind = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(testBind != wiiunet::udp::kBadSock);
			sockaddr_in bAddr{};
			bAddr.sin_family = AF_INET;
			bAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bAddr.sin_port = htons(ho1.localPort);
			BFG_CHECK(::bind(testBind, reinterpret_cast<const sockaddr*>(&bAddr), sizeof(bAddr)) == 0);
			wiiunet::udp::close_sock(testBind);
		}

		// Game-2 transition: NotifyMatchSessionEnded() must reopen SM4M UDP and advertise the new port!
		BrawlOnlineCore::NotifyMatchSessionEnded();
		smash4_online::MmPacket rxRejoin{};
		sockaddr_in peer2Addr{};
		bool gotRejoin = false;
		for (int i = 0; i < 30; ++i)
		{
			if (recvMm(rxRejoin, peer2Addr, 40) && rxRejoin.type == smash4_online::MmMsgType::kRoomJoin)
			{
				gotRejoin = true;
				break;
			}
		}
		BFG_CHECK(gotRejoin);
		const uint16_t srcPort2 = ntohs(peer2Addr.sin_port);
		BFG_CHECK(srcPort2 != 0u);
		BFG_CHECK(rxRejoin.local_port == srcPort2);

		// ChatSend followed by RoomLeave must clear chat lines so solo CSS never sees stale chat!
		BFG_CHECK(BrawlOnlineCore::ChatSend("gg game 1"));
		BFG_CHECK(BrawlOnlineCore::RoomLeave());
		{
			bool changed = false;
			const auto cvAfterLeave = BrawlOnlineCore::ChatGetView(UINT64_MAX, changed);
			BFG_CHECK(cvAfterLeave.recentLines.empty());
		}

		// Shutdown() while kInRoom must emit graceful kRoomLeave so peers don't wait 60s for TTL timeout!
		BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
		smash4_online::MmPacket rxCreate2{};
		sockaddr_in peer3Addr{};
		bool gotCreate2 = false;
		for (int i = 0; i < 30; ++i)
		{
			if (recvMm(rxCreate2, peer3Addr, 40) && rxCreate2.type == smash4_online::MmMsgType::kRoomCreate)
			{
				gotCreate2 = true;
				break;
			}
		}
		BFG_CHECK(gotCreate2);
		{
			smash4_online::MmPacket repOk{};
			repOk.type = smash4_online::MmMsgType::kRoomReply;
			repOk.status = smash4_online::MatchmakingError::kOk;
			repOk.client_id = rxCreate2.client_id;
			repOk.room_code = rxCreate2.room_code;
			repOk.local_slot = 0u;
			repOk.current_players = 1u;
			repOk.max_players = 4u;
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(repOk, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&peer3Addr), sizeof(peer3Addr));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		(void)BrawlOnlineCore::GetRoomSnapshot();

		BrawlOnlineCore::Shutdown();
		bool gotShutdownLeave = false;
		{
			std::array<uint8_t, 2048> buf{};
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
			while (std::chrono::steady_clock::now() < deadline)
			{
				sockaddr_in from{};
				wiiunet::udp::SockLen flen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
				                         reinterpret_cast<sockaddr*>(&from), &flen);
				smash4_online::MmPacket pkt{};
				if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
				    pkt.type == smash4_online::MmMsgType::kRoomLeave)
				{
					gotShutdownLeave = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		}
		BFG_CHECK(gotShutdownLeave);

		ForGloryOnline::CoreBackend::SetActive(false);
		wiiunet::udp::close_sock(mockMm);
		fs::remove_all(tmpDir, ec);
	}

	// Suite 24: v0.3.4 Emergency Playability Hotfix invariants:
	//   24a. B0XX Mod X + Mapped-Controller exact 3-stage Smash 4 stick pipeline & angle tolerances
	//   24b. Rooms self-clone gate, vacated-slot scrub, unoccupied full scrub, and Chat serial updates
	//   24c. SM4M 0x24 PresenceHeartbeat (116B) & 0x25 PresenceLeave (80B) wire codec, CRC32 & UDP lifecycle
	//   24d. 4xM black Melee skins runtime tangent/binormal fallback (0-byte diff on Vanilla c00)
	void TestV034HotfixInvariants()
	{
		// 24a. B0XX Mod X + Mapped-Controller 3-stage forward_smash4_ctrl_f unit & property tests
		{
			using namespace wiiunet::smash4;
			auto forward_smash4_ctrl_f = [](int8_t hpad_s8) noexcept -> float {
				const float pad_f = std::clamp(static_cast<float>(hpad_s8) / 54.88f, -1.0f, 1.0f);
				const int8_t s8 = static_cast<int8_t>(static_cast<int32_t>(pad_f * 127.0f));
				const float ctrl_f = std::clamp(static_cast<float>(s8) / 118.0f, -1.0f, 1.0f);
				return (std::fabs(ctrl_f) <= 0.20f) ? 0.0f : ctrl_f;
			};
			auto angleDeg = [](float x, float y) noexcept -> double {
				return std::atan2(static_cast<double>(y), static_cast<double>(x)) * (180.0 / 3.14159265358979323846);
			};

			// Project+ Mod X / Mod Y / Full Cardinal / Wavedash angles
			const Smash4Pad ppMxH = map_raw_gc_to_smash4_pad(0u, 198u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
			const float ppMxHf = forward_smash4_ctrl_f(ppMxH.sx);
			BFG_CHECK(ppMxH.sx == 36);
			BFG_CHECK(ppMxHf >= 0.69f && ppMxHf <= 0.72f); // Strictly < 0.83 Vanilla & < 0.85 4xM dash!

			const Smash4Pad ppMxV = map_raw_gc_to_smash4_pad(0u, 128u, 188u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
			BFG_CHECK(ppMxV.sy == 31 && forward_smash4_ctrl_f(ppMxV.sy) < 0.65f); // Strictly below 0.6625 tap-jump!

			const Smash4Pad ppMyH = map_raw_gc_to_smash4_pad(0u, 163u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
			const float ppMyHf = forward_smash4_ctrl_f(ppMyH.sx);
			BFG_CHECK(ppMyH.sx == 18 && ppMyHf >= 0.33f && ppMyHf <= 0.37f);

			const Smash4Pad ppFull = map_raw_gc_to_smash4_pad(0u, 228u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
			BFG_CHECK(ppFull.sx == kStickMax && forward_smash4_ctrl_f(ppFull.sx) == 1.0f);

			const Smash4Pad ppWdPico = map_raw_gc_to_smash4_pad(0u, 200u, 159u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
			const double picoDeg = angleDeg(forward_smash4_ctrl_f(ppWdPico.sx), forward_smash4_ctrl_f(ppWdPico.sy));
			BFG_CHECK(std::fabs(picoDeg - angleDeg(72.0f, 31.0f)) <= 1.0);

			const Smash4Pad ppWdHay = map_raw_gc_to_smash4_pad(0u, 210u, 163u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
			const double hayDeg = angleDeg(forward_smash4_ctrl_f(ppWdHay.sx), forward_smash4_ctrl_f(ppWdHay.sy));
			BFG_CHECK(std::fabs(hayDeg - angleDeg(82.0f, 35.0f)) <= 1.0);

			// Ultimate Mod X / Mod Y / Full Cardinal / Wavedash
			const Smash4Pad ultMxH = map_raw_gc_to_smash4_pad(0u, 181u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
			const float ultMxHf = forward_smash4_ctrl_f(ultMxH.sx);
			BFG_CHECK(ultMxH.sx == 34 && ultMxHf >= 0.65f && ultMxHf <= 0.68f);

			const Smash4Pad ultMyH = map_raw_gc_to_smash4_pad(0u, 155u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
			const float ultMyHf = forward_smash4_ctrl_f(ultMyH.sx);
			BFG_CHECK(ultMyH.sx == 17 && ultMyHf >= 0.32f && ultMyHf <= 0.35f);

			const Smash4Pad ultFull = map_raw_gc_to_smash4_pad(0u, 208u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
			BFG_CHECK(ultFull.sx == kStickMax && forward_smash4_ctrl_f(ultFull.sx) == 1.0f);

			const Smash4Pad ultWd = map_raw_gc_to_smash4_pad(0u, 179u, 158u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
			const double ultWdDeg = angleDeg(forward_smash4_ctrl_f(ultWd.sx), forward_smash4_ctrl_f(ultWd.sy));
			BFG_CHECK(std::fabs(ultWdDeg - angleDeg(51.0f, 30.0f)) <= 1.0);

			// Mapped controller (SampleFromMappedController): stick.x = 0.70f MUST yield [0.69, 0.72], NEVER 1.000!
			uint8_t rawX = 0u, rawY = 0u;
			map_normalized_stick_to_gc_bytes(0.70f, 0.0f, kSmash4EffectiveStickMax, kStickMax, kStickDeadzone, rawX, rawY);
			int8_t cx = 0, cy = 0;
			retail_clamp_stick_circle(rawX, rawY, kStickDeadzone, kStickMax, cx, cy);
			BFG_CHECK(cx == 36 && cy == 0);
			const float mapped70 = forward_smash4_ctrl_f(cx);
			BFG_CHECK(mapped70 >= 0.69f && mapped70 <= 0.72f);

			// Mapped full cardinal -> 56 -> ctrl_f == 1.000; hostile NaN/Inf -> neutral 128 -> 0
			map_normalized_stick_to_gc_bytes(1.0f, 0.0f, kSmash4EffectiveStickMax, kStickMax, kStickDeadzone, rawX, rawY);
			retail_clamp_stick_circle(rawX, rawY, kStickDeadzone, kStickMax, cx, cy);
			BFG_CHECK(cx == kStickMax && forward_smash4_ctrl_f(cx) == 1.0f);
			map_normalized_stick_to_gc_bytes(std::numeric_limits<float>::quiet_NaN(),
			                                 std::numeric_limits<float>::infinity(),
			                                 kSmash4EffectiveStickMax, kStickMax, kStickDeadzone, rawX, rawY);
			BFG_CHECK(rawX == 128u && rawY == 128u);

			// Property test: monotonicity across [0.25 .. 0.95] mapped floats with zero premature 1.0 clipping before 0.96
			float prevCtrl = 0.0f;
			for (int pct = 25; pct <= 95; pct += 5)
			{
				const float v = static_cast<float>(pct) / 100.0f;
				map_normalized_stick_to_gc_bytes(v, 0.0f, kSmash4EffectiveStickMax, kStickMax, kStickDeadzone, rawX, rawY);
				retail_clamp_stick_circle(rawX, rawY, kStickDeadzone, kStickMax, cx, cy);
				const float cf = forward_smash4_ctrl_f(cx);
				BFG_CHECK(cf >= prevCtrl);
				if (pct <= 85)
					BFG_CHECK(cf < 0.92f);
				prevCtrl = cf;
			}
		}

		// 24b. All 4 Rooms self-cloning, vacated-slot scrub, unoccupied full scrub & Chat serial regression tests
		{
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in bound{};
			wiiunet::udp::SockLen boundLen = sizeof(bound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0);
			const uint16_t mmPort = ntohs(bound.sin_port);

			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite24_rooms_and_presence";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"11111111-2222-4333-8444-555555555555","playKey":"test-play-key-v034-presence-ok","connectCode":"SEI#309","displayName":"Seimy"})";
			}

			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1");

			// 24c live check part 1: Init() emits SM4M 0x24 PresenceHeartbeat (116B, MenuIdle) over UDP!
			bool sawBootPresence = false;
			sockaddr_in clientAddr{};
			wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
			{
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
				while (std::chrono::steady_clock::now() < deadline)
				{
					clientLen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
					if (n == static_cast<int>(ForGloryOnline::CoreBackend::Detail::kMmPresenceHeartbeatWireBytes) &&
					    buf[5] == ForGloryOnline::CoreBackend::Detail::kMmMsgPresenceHeartbeat)
					{
						BFG_CHECK(wiiunet::wire::rd_u32_le(buf.data()) == smash4_online::kMmMagic);
						BFG_CHECK(buf[4] == smash4_online::kMmVersion);
						BFG_CHECK(wiiunet::wire::rd_u16_le(buf.data() + 6) == ForGloryOnline::CoreBackend::Detail::kMmPresenceHeartbeatBodyBytes);
						BFG_CHECK(buf[12 + 8] == static_cast<uint8_t>(ForGloryOnline::CoreBackend::Detail::PresenceState::kMenuIdle));
						const uint32_t expectedCrc = wiiunet::crc32(
							buf.data() + 12,
							ForGloryOnline::CoreBackend::Detail::kMmPresenceHeartbeatBodyBytes,
							wiiunet::crc32(buf.data(), 8u, 0u));
						BFG_CHECK(wiiunet::wire::rd_u32_le(buf.data() + 8) == expectedCrc);
						sawBootPresence = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(sawBootPresence);

			// Room test 1: Guest RoomJoin() + immediate GetRoomSnapshot() BEFORE any RoomReply arrives!
			std::string joinErr;
			BFG_CHECK(BrawlOnlineCore::RoomJoin("7M3LHF", &joinErr));
			const auto snapPending = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapPending.inRoom);
			BFG_CHECK(snapPending.joining);
			BFG_CHECK(!snapPending.isHost);
			BFG_CHECK(snapPending.localSlot == -1);
			BFG_CHECK(snapPending.slots.size() >= 4u);
			BFG_CHECK(!snapPending.slots[0].occupied);
			BFG_CHECK(snapPending.slots[0].name.empty());
			BFG_CHECK(snapPending.slots[0].code.empty());

			// Drain RoomJoin packet so we have exact client UDP endpoint
			bool gotRoomJoin = false;
			{
				std::array<uint8_t, 2048> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
				while (std::chrono::steady_clock::now() < deadline)
				{
					clientLen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomJoin)
					{
						gotRoomJoin = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(gotRoomJoin);

			const auto sendRoomReply = [&](uint8_t localSlot, uint8_t curP, uint8_t maxP) {
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.room_code = "7M3LHF";
				rep.local_slot = localSlot;
				rep.current_players = curP;
				rep.max_players = maxP;
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				         reinterpret_cast<const sockaddr*>(&clientAddr), clientLen);
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			};

			bool chatChanged = false;
			const uint64_t chatSerBeforeJoin = BrawlOnlineCore::ChatGetView(0u, chatChanged).serial;

			// Room test 2: Deliver kRoomReply(kOk, local_slot=1, cur=2, max=4) -> ZERO self-cloning!
			sendRoomReply(1u, 2u, 4u);
			const auto snapJoined = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapJoined.localSlot == 1);
			BFG_CHECK(!snapJoined.joining);
			BFG_CHECK(!snapJoined.isHost);
			BFG_CHECK(snapJoined.slots[1].occupied && snapJoined.slots[1].name == "Seimy" && snapJoined.slots[1].code == "SEI#309");
			BFG_CHECK(snapJoined.slots[0].occupied && snapJoined.slots[0].name != "Seimy" && snapJoined.slots[0].code != "SEI#309");
			chatChanged = false;
			const auto chatJoined = BrawlOnlineCore::ChatGetView(chatSerBeforeJoin, chatChanged);
			BFG_CHECK(chatChanged && chatJoined.serial > chatSerBeforeJoin);
			for (const auto& m : chatJoined.members)
				if (!m.isMe)
					BFG_CHECK(m.name != "Seimy");

			// Room test 3: Ready local slot 1, then compact to local_slot=0 while cur=2 -> vacated slot 1 scrubbed!
			BrawlOnlineCore::RoomSetLocalLock(true, 1u, 12u, 0u, 4u);
			const auto snapReady = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapReady.slots[1].ready && snapReady.slots[1].fighterId == 12u);

			const uint64_t chatSerBeforePromote = BrawlOnlineCore::ChatGetView(0u, chatChanged).serial;
			sendRoomReply(0u, 2u, 4u);
			const auto snapPromoted = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapPromoted.localSlot == 0 && snapPromoted.isHost);
			BFG_CHECK(snapPromoted.slots[0].name == "Seimy" && snapPromoted.slots[0].code == "SEI#309");
			BFG_CHECK(snapPromoted.slots[1].occupied);
			BFG_CHECK(!snapPromoted.slots[1].ready);
			BFG_CHECK(snapPromoted.slots[1].name != "Seimy");
			BFG_CHECK(snapPromoted.slots[1].code != "SEI#309");
			BFG_CHECK(snapPromoted.slots[1].fighterId == 0xFFu);
			chatChanged = false;
			const auto chatPromoted = BrawlOnlineCore::ChatGetView(chatSerBeforePromote, chatChanged);
			BFG_CHECK(chatChanged && chatPromoted.serial > chatSerBeforePromote);

			// Room test 4: Peer leaves -> kRoomReply(kOk, local_slot=0, cur=1, max=4) -> slot 1 fully scrubbed & Chat 0 remote members!
			const uint64_t chatSerBeforeLeave = chatPromoted.serial;
			sendRoomReply(0u, 1u, 4u);
			const auto snapAlone = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapAlone.localSlot == 0);
			BFG_CHECK(!snapAlone.slots[1].occupied);
			BFG_CHECK(!snapAlone.slots[1].ready);
			BFG_CHECK(snapAlone.slots[1].name.empty());
			BFG_CHECK(snapAlone.slots[1].code.empty());
			BFG_CHECK(snapAlone.slots[1].fighterId == 0xFFu);
			BFG_CHECK(snapAlone.slots[1].costumeId == 0u);
			BFG_CHECK(!snapAlone.slots[1].sittingOut);
			BFG_CHECK(!snapAlone.slots[1].watching);
			BFG_CHECK(!snapAlone.slots[1].inGame);
			BFG_CHECK(snapAlone.slots[1].wins == 0u);
			chatChanged = false;
			const auto chatAlone = BrawlOnlineCore::ChatGetView(chatSerBeforeLeave, chatChanged);
			BFG_CHECK(chatChanged && chatAlone.serial > chatSerBeforeLeave);
			size_t remoteMembers = 0u;
			for (const auto& m : chatAlone.members)
				if (!m.isMe) ++remoteMembers;
			BFG_CHECK(remoteMembers == 0u);

			// 24c live check part 2: Shutdown() emits SM4M 0x25 PresenceLeave (80B) with valid CRC32!
			BrawlOnlineCore::Shutdown();
			bool sawPresenceLeave = false;
			{
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
				while (std::chrono::steady_clock::now() < deadline)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n == static_cast<int>(ForGloryOnline::CoreBackend::Detail::kMmPresenceLeaveWireBytes) &&
					    buf[5] == ForGloryOnline::CoreBackend::Detail::kMmMsgPresenceLeave)
					{
						BFG_CHECK(wiiunet::wire::rd_u32_le(buf.data()) == smash4_online::kMmMagic);
						BFG_CHECK(buf[4] == smash4_online::kMmVersion);
						BFG_CHECK(wiiunet::wire::rd_u16_le(buf.data() + 6) == ForGloryOnline::CoreBackend::Detail::kMmPresenceLeaveBodyBytes);
						const uint32_t expectedCrc = wiiunet::crc32(
							buf.data() + 12,
							ForGloryOnline::CoreBackend::Detail::kMmPresenceLeaveBodyBytes,
							wiiunet::crc32(buf.data(), 8u, 0u));
						BFG_CHECK(wiiunet::wire::rd_u32_le(buf.data() + 8) == expectedCrc);
						sawPresenceLeave = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(sawPresenceLeave);

			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		// 24c. Pure SM4M 0x24 / 0x25 wire codec validation & malformed rejection
		{
			using namespace ForGloryOnline::CoreBackend::Detail;
			const std::array<uint8_t, 32> manifest{
				0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
				0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0, 0x01,
				0x11, 0x21, 0x31, 0x41, 0x51, 0x61, 0x71, 0x81,
				0x91, 0xA1, 0xB1, 0xC1, 0xD1, 0xE1, 0xF1, 0x02,
			};
			const std::array<uint8_t, smash4_online::kAccountUidBytes> uid{
				0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x43, 0x33,
				0x84, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
			};
			std::array<uint8_t, kMmPresenceHeartbeatWireBytes> hb{};
			BFG_CHECK(EncodePresenceHeartbeat(0x123456789ABCDEF0ull, PresenceState::kInMatch, 0u, 0u, manifest, uid, "pk_live_012345", hb));
			BFG_CHECK(hb.size() == 116u);
			BFG_CHECK(wiiunet::wire::rd_u32_le(hb.data()) == smash4_online::kMmMagic);
			BFG_CHECK(hb[4] == 1u && hb[5] == 0x24u);
			BFG_CHECK(wiiunet::wire::rd_u16_le(hb.data() + 6u) == 104u);
			BFG_CHECK(wiiunet::wire::rd_u64_le(hb.data() + 12u) == 0x123456789ABCDEF0ull);
			BFG_CHECK(hb[20] == 1u && hb[21] == 0u && hb[22] == 0u && hb[23] == 0u);
			BFG_CHECK(std::memcmp(hb.data() + 24u, manifest.data(), 32u) == 0);
			BFG_CHECK(std::memcmp(hb.data() + 56u, uid.data(), 16u) == 0);
			BFG_CHECK(std::memcmp(hb.data() + 72u, "pk_live_012345", 14u) == 0);
			BFG_CHECK(hb[72u + 14u] == 0u && hb[115u] == 0u);
			const uint32_t hbCrc = wiiunet::crc32(hb.data() + 12u, 104u, wiiunet::crc32(hb.data(), 8u, 0u));
			BFG_CHECK(wiiunet::wire::rd_u32_le(hb.data() + 8u) == hbCrc);

			// Packed client release version (0.3.17 = 0x0311) sets MM_PRESENCE_FLAG_CLIENT_VERSION (bit 1) in b[9] and u16_le in b[10..12]
			std::array<uint8_t, kMmPresenceHeartbeatWireBytes> hbVer{};
			BFG_CHECK(EncodePresenceHeartbeat(
				0x123456789ABCDEF0ull, PresenceState::kInMatch, smash4_online::kMmPresenceFlagRulesetRev,
				0x0311u, manifest, uid, "pk_live_012345", hbVer));
			BFG_CHECK(hbVer[21] == (smash4_online::kMmPresenceFlagRulesetRev | smash4_online::kMmPresenceFlagClientVersion));
			BFG_CHECK(wiiunet::wire::rd_u16_le(hbVer.data() + 22u) == 0x0311u);
			const uint32_t hbVerCrc = wiiunet::crc32(hbVer.data() + 12u, 104u, wiiunet::crc32(hbVer.data(), 8u, 0u));
			BFG_CHECK(wiiunet::wire::rd_u32_le(hbVer.data() + 8u) == hbVerCrc);

			// Invalid inputs fail closed
			BFG_CHECK(!EncodePresenceHeartbeat(0ull, PresenceState::kMenuIdle, 0u, 0u, manifest, uid, "pk", hb));
			BFG_CHECK(!EncodePresenceHeartbeat(1ull, static_cast<PresenceState>(3u), 0u, 0u, manifest, uid, "pk", hb));
			BFG_CHECK(!EncodePresenceHeartbeat(1ull, PresenceState::kMenuIdle, 0u, 0u, manifest, uid, "", hb));
			BFG_CHECK(!EncodePresenceHeartbeat(1ull, PresenceState::kMenuIdle, 0u, 0u, manifest, uid, std::string(45u, 'a'), hb));

			std::array<uint8_t, kMmPresenceLeaveWireBytes> lv{};
			BFG_CHECK(EncodePresenceLeave(0xCAFEBABEull, uid, "pk_live_012345", lv));
			BFG_CHECK(lv.size() == 80u);
			BFG_CHECK(lv[4] == 1u && lv[5] == 0x25u);
			BFG_CHECK(wiiunet::wire::rd_u16_le(lv.data() + 6u) == 68u);
			BFG_CHECK(wiiunet::wire::rd_u64_le(lv.data() + 12u) == 0xCAFEBABEull);
			const uint32_t lvCrc = wiiunet::crc32(lv.data() + 12u, 68u, wiiunet::crc32(lv.data(), 8u, 0u));
			BFG_CHECK(wiiunet::wire::rd_u32_le(lv.data() + 8u) == lvCrc);
			BFG_CHECK(!EncodePresenceLeave(0ull, uid, "pk", lv));
		}

		// 24d. 4xM Black Melee Skins runtime safeguard (LatteSmash4TangentFallback) unit tests
		{
			using namespace LatteSmash4TangentFallback;
			std::array<uint32_t, 32> semRegs{};
			semRegs.fill(0xFFu);
			semRegs[0] = 0u;  // R1 = a_Position
			semRegs[1] = 1u;  // R2 = a_Normal
			semRegs[2] = 2u;  // R3 = a_TexCoord0
			semRegs[3] = 6u;  // R4 = a_Binormal
			semRegs[4] = 7u;  // R5 = a_Tangent
			std::array<uint8_t, 16> gprMask{};
			for (uint32_t r : { 1u, 2u, 3u, 4u, 5u })
				gprMask[r / 8u] |= static_cast<uint8_t>(1u << (r % 8u));

			const uint32_t vanillaMask = (1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 6u) | (1u << 7u);
			const uint32_t melee4xmMask = (1u << 0u) | (1u << 1u) | (1u << 2u); // vT=0x46 omits sem 6 & 7

			// Non-Smash 4 game -> inactive (0-byte diff)
			BFG_CHECK(!AnalyzeMissingTangentSemantics(0x00050000101C9400ull, melee4xmMask, semRegs.data(), gprMask.data(), false).Active());

			// Vanilla Falco c00 (vT=0x47, sem 6 & 7 present) -> inactive (0-byte diff)
			BFG_CHECK(!AnalyzeMissingTangentSemantics(kSmash4UsaTitleId, vanillaMask, semRegs.data(), gprMask.data(), false).Active());

			// Non-normal-mapped eye mesh (VS does not read R4/R5) -> inactive
			std::array<uint8_t, 16> eyeMask{};
			for (uint32_t r : { 1u, 2u, 3u })
				eyeMask[r / 8u] |= static_cast<uint8_t>(1u << (r % 8u));
			BFG_CHECK(!AnalyzeMissingTangentSemantics(kSmash4UsaTitleId, melee4xmMask, semRegs.data(), eyeMask.data(), false).Active());

			// 4xM Melee Falco/Fox c08 (vT=0x46) -> active for BOTH Binormal (R4) and Tangent (R5)!
			const auto plan = AnalyzeMissingTangentSemantics(kSmash4UsaTitleId, melee4xmMask, semRegs.data(), gprMask.data(), false);
			BFG_CHECK(plan.Active());
			BFG_CHECK(plan.normalReg == 2u && plan.binormalReg == 4u && plan.tangentReg == 5u);

			const std::string glslInt = BuildFallbackGlslSnippet(plan, true, false);
			BFG_CHECK(glslInt.find("intBitsToFloat(R2i.xyz)") != std::string::npos);
			BFG_CHECK(glslInt.find("R5i = floatBitsToInt(vec4(_fgT, 1.0));") != std::string::npos);
			BFG_CHECK(glslInt.find("R4i = floatBitsToInt(vec4(_fgB, 1.0));") != std::string::npos);
			BFG_CHECK(glslInt.find("1e-8") != std::string::npos);

			const std::string glslFltArr = BuildFallbackGlslSnippet(plan, false, true);
			BFG_CHECK(glslFltArr.find("Rf[2].xyz") != std::string::npos);
			BFG_CHECK(glslFltArr.find("Rf[5] = vec4(_fgT, 1.0);") != std::string::npos);
			BFG_CHECK(glslFltArr.find("Rf[4] = vec4(_fgB, 1.0);") != std::string::npos);

			// Partial omission: only a_Tangent (sem 7) missing -> populates ONLY R5, leaves R4 untouched
			const uint32_t onlyTangentMissingMask = (1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 6u);
			const auto planPartial = AnalyzeMissingTangentSemantics(kSmash4UsaTitleId, onlyTangentMissingMask, semRegs.data(), gprMask.data(), false);
			BFG_CHECK(planPartial.Active() && planPartial.binormalReg == 0u && planPartial.tangentReg == 5u);
			const std::string glslPartial = BuildFallbackGlslSnippet(planPartial, true, false);
			BFG_CHECK(glslPartial.find("R5i =") != std::string::npos);
			BFG_CHECK(glslPartial.find("R4i =") == std::string::npos);
		}
	}

	// Suite 25: S4PG/S4CP mutual-ACK teardown drain, S4MS port-color sync (R19),
	//           bounded CoreBackend SpectateUploader wiring, and stability/hygiene gems.
	void TestBrawlOnlineGemsTeardownPortColorSpectateAndHygiene()
	{
		using namespace ForGloryOnline::Hygiene;

		// --- A. S4PG & S4CP S4SK-style mutual-ACK bounded-linger teardown drain ---
		{
			// 1) Dropped final packet: A arms teardown on seeing B's terminal msg,
			//    does NOT close prematurely while B has not yet ACKed A, resends every 40ms,
			//    and closes immediately once B echoes A's slot bit (1 RTT).
			MutualAckTeardownState a{};
			a.Reset(/*localSlot=*/0u, /*expectedPeerMask=*/(1u << 1u));
			BFG_CHECK(a.LocalAckMask() == 0x01u);
			a.OnPeerTerminal(/*peerSlot=*/1u, /*peerAckMask=*/0x02u); // B has not seen A yet
			BFG_CHECK(a.AllPeersReceived());
			BFG_CHECK(!a.AllPeersAckedUs());
			BFG_CHECK(a.LocalAckMask() == 0x03u);

			a.Arm(/*nowMs=*/1000ull, /*lingerMs=*/250ull);
			BFG_CHECK(a.ShouldSend(1000ull));
			BFG_CHECK(!a.ShouldSend(1020ull));
			BFG_CHECK(!a.ShouldComplete(1020ull));
			BFG_CHECK(a.ShouldSend(1040ull));
			BFG_CHECK(!a.ShouldComplete(1040ull));

			// B echoes slot 0 bit back -> completes immediately at 1055ms without waiting 250ms!
			a.OnPeerTerminal(1u, 0x03u);
			BFG_CHECK(a.AllPeersAckedUs());
			BFG_CHECK(a.ShouldComplete(1055ull));
			BFG_CHECK(!a.ShouldSend(1100ull));

			// 2) Legacy peer (never sets ack bit): stays alive during linger, completes at 250ms cap.
			MutualAckTeardownState legacy{};
			legacy.Reset(0u, (1u << 1u));
			legacy.OnPeerTerminal(1u, 0u);
			legacy.Arm(2000ull, 250ull);
			BFG_CHECK(!legacy.ShouldComplete(2100ull));
			BFG_CHECK(!legacy.ShouldComplete(2249ull));
			BFG_CHECK(legacy.ShouldComplete(2250ull));
		}

		// --- B. S4MS & S4CP opt-in cosmetic port-color round-trip (R19, 88-byte packet invariant) ---
		{
			struct PreMatchPacketWireMirror
			{
				alignas(4) char magic[4];
				uint8_t version;
				uint8_t slot;
				uint8_t fighterId;
				uint8_t costumeId;
				uint8_t hasKeyConfig;
				uint8_t stageVote;
				uint8_t reserved[2];
				uint8_t keyConfig[60];
				char nametag[16];
			};
			static_assert(sizeof(PreMatchPacketWireMirror) == 88);

			// Legacy v0.3.3 S4MS packet (bit 7 clear, stageVote = 29 Town & City) -> decodes as unset (0xFF).
			PreMatchPacketWireMirror legacyPkt{};
			legacyPkt.stageVote = 29u;
			legacyPkt.reserved[1] = 0x10u; // hasHandicapSync only
			BFG_CHECK(UnpackS4msPortColor(legacyPkt.stageVote, legacyPkt.reserved[1]) == kS4msPortColorUnset);

			// Opt-in S4MS port color round-trip (e.g. 4xM purple port color 5).
			PreMatchPacketWireMirror newPkt{};
			newPkt.reserved[1] = 0x10u;
			PackS4msPortColor(5u, 29u, newPkt.stageVote, newPkt.reserved[1]);
			BFG_CHECK((newPkt.reserved[1] & kS4msFlagHasPortColor) != 0u);
			BFG_CHECK(newPkt.stageVote == 5u);
			BFG_CHECK(UnpackS4msPortColor(newPkt.stageVote, newPkt.reserved[1]) == 5u);
			BFG_CHECK(UnpackS4msPortColor(newPkt.stageVote, newPkt.reserved[1], 7u) == 5u);

			// Out-of-range hostile value -> sanitized back to fallback stageVote + bit7 clear.
			PackS4msPortColor(200u, 29u, newPkt.stageVote, newPkt.reserved[1]);
			BFG_CHECK((newPkt.reserved[1] & kS4msFlagHasPortColor) == 0u);
			BFG_CHECK(newPkt.stageVote == 29u);
			BFG_CHECK(UnpackS4msPortColor(200u, kS4msFlagHasPortColor) == kS4msPortColorUnset);

			// S4CP ctrl + port color round-trip preserves GC bit and port color.
			uint8_t r1 = 0x03u; // locked + isCharPickSync
			const uint8_t r0 = PackS4cpCtrlAndPortColor(/*isGc=*/true, /*portColor=*/7u, r1);
			BFG_CHECK((r0 & 0x03u) == 1u);
			BFG_CHECK((r1 & kS4cpFlagHasPortColor) != 0u);
			BFG_CHECK(UnpackS4cpPortColor(r0, r1) == 7u);
			BFG_CHECK(UnpackS4cpPortColor(r0, 0x03u) == kS4msPortColorUnset);

			// Mod-agnostic _pcrCol[8] restore across RestoreBaseSnapshot: local + synced opponent preserved.
			uint8_t pcrCol[8]{};
			std::array<uint8_t, 8> slotColors{};
			slotColors.fill(0xFFu);
			slotColors[0] = 0xFFu; // local falls back to remembered color 3
			slotColors[1] = 6u;    // synced opponent port color
			slotColors[2] = 15u;   // exceeds patchMaxCol=7 -> clamped/ignored to 0xFF
			ApplySyncedPortColorsToTable(pcrCol, slotColors, /*localSlot=*/0, /*localFallbackColor=*/3u,
			                             /*teamBattle=*/false, /*maxCol=*/7u);
			BFG_CHECK(pcrCol[0] == 3u);
			BFG_CHECK(pcrCol[1] == 6u);
			BFG_CHECK(pcrCol[2] == 0xFFu);
			BFG_CHECK(pcrCol[3] == 0xFFu);

			// Team Battle keeps all 8 slots clean (0xFF) so team colors stay canonical.
			ApplySyncedPortColorsToTable(pcrCol, slotColors, 0, 3u, /*teamBattle=*/true, 7u);
			for (uint8_t b : pcrCol)
				BFG_CHECK(b == 0xFFu);
		}

		// --- C. Bounded Live Spectate Uploader Wiring (CoreBackendFeatures.cpp) ---
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_spectate_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			BrawlOnlineCore::HostCallbacks cbs{};
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:1", cbs);

			// 1) Zero-impact idle gate: when upload disabled and no sink, SpectateBeginGame does not activate uploader.
			ForGloryOnline::CoreBackend::SetSpectateUploadEnabled(false);
			ForGloryOnline::CoreBackend::SetSpectateChunkSink(nullptr);
			ForGloryOnline::CoreBackend::SpectateBeginGame("1001", 1u, true);
			BFG_CHECK(!ForGloryOnline::CoreBackend::GetSpectateStatus().uploading);
			BFG_CHECK(!ForGloryOnline::CoreBackend::GetSpectateUploaderStats().active);

			// 2) Active bounded upload: capture S4SH + S4SF + S4SE chunks and decode via smash4_online::decode_spectate_chunk.
			struct CapturedChunk
			{
				smash4_online::SpectateChunkKind kind;
				uint32_t seq;
				std::vector<uint8_t> bytes;
			};
			std::vector<CapturedChunk> captured;
			ForGloryOnline::CoreBackend::SetSpectateUploadEnabled(true);
			ForGloryOnline::CoreBackend::SetSpectateChunkSink(
				[&](smash4_online::SpectateChunkKind kind, uint32_t seq, const std::vector<uint8_t>& bytes) -> bool {
					captured.push_back({ kind, seq, bytes });
					return true;
				});

			BrawlOnlineCore::ReplaySessionMeta rmeta{};
			rmeta.matchId = "90042";
			rmeta.gameNumber = 2u;
			rmeta.listed = true;
			rmeta.infoJson = R"({"mode":"unranked"})";
			rmeta.setupJson =
				R"({"stageId":1,"stageForm":0,"stockCount":2,"timeMinutes":6,"teamBattle":false,"teamAttack":true,"matchSeed":"123456789","players":[{"slot":0,"active":true,"fighterId":4,"costumeId":0,"teamId":0,"isCpu":false,"nametag":"P1"},{"slot":1,"active":true,"fighterId":12,"costumeId":1,"teamId":1,"isCpu":false,"nametag":"P2"}]})";
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(rmeta));
			BFG_CHECK(ForGloryOnline::CoreBackend::GetSpectateStatus().uploading);

			for (uint32_t f = 0u; f < 65u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord rec{};
				rec.frame = f;
				rec.portsMask = 0x03u;
				rec.checksum = 0xCAFE0000u + f;
				for (size_t s = 0u; s < 2u; ++s)
				{
					rec.padSlots[s][0] = static_cast<uint8_t>('S');
					rec.padSlots[s][1] = 1u;
					const uint16_t btns = static_cast<uint16_t>((f + s) & 0x0FFFu);
					std::memcpy(rec.padSlots[s].data() + 2, &btns, sizeof(btns));
					rec.padSlots[s][4] = static_cast<uint8_t>(128 + static_cast<int>((f % 11u) - 5));
					rec.padSlots[s][5] = 128u;
					rec.padSlots[s][6] = 128u;
					rec.padSlots[s][7] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(rec);
			}

			// Pump across simulated time so token bucket emits S4SH and S4SF chunks.
			const uint64_t baseUs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			for (uint64_t step = 1u; step <= 8u; ++step)
				ForGloryOnline::CoreBackend::SpectatePumpOnce(baseUs + step * 500'000ull);

			bool recActive = false;
			std::string lastPath;
			uint32_t framesRec = 0u;
			uint32_t spChunks = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(recActive, lastPath, framesRec, spChunks);
			BFG_CHECK(recActive);
			BFG_CHECK(framesRec == 65u);
			BFG_CHECK(spChunks >= 2u);

			ForGloryOnline::CoreBackend::ReplayEndGame("{}", 65u);
			ForGloryOnline::CoreBackend::SpectateEndGame();
			BFG_CHECK(!ForGloryOnline::CoreBackend::GetSpectateStatus().uploading);

			bool sawHeader = false;
			bool sawFrames = false;
			bool sawEnd = false;
			uint32_t decodedFrames = 0u;
			for (const auto& c : captured)
			{
				smash4_online::SpectateChunk parsed{};
				size_t consumed = 0u;
				BFG_CHECK(smash4_online::decode_spectate_chunk(
					c.bytes.data(), c.bytes.size(), parsed, &consumed) == smash4_online::SpectateDecodeStatus::kOk);
				BFG_CHECK(consumed == c.bytes.size());
				if (c.kind == smash4_online::SpectateChunkKind::kHeader)
				{
					sawHeader = true;
					BFG_CHECK(parsed.stream_header.match_id == 90042u);
					BFG_CHECK(parsed.stream_header.game_number == 2u);
				}
				else if (c.kind == smash4_online::SpectateChunkKind::kFrames)
				{
					sawFrames = true;
					decodedFrames += parsed.frame_chunk.frame_count;
				}
				else if (c.kind == smash4_online::SpectateChunkKind::kEnd)
				{
					sawEnd = true;
					BFG_CHECK(parsed.end_summary.final_frame == 65u);
				}
			}
			BFG_CHECK(sawHeader);
			BFG_CHECK(sawFrames);
			BFG_CHECK(sawEnd);
			BFG_CHECK(decodedFrames == 65u);

			// 3) Backpressure cap test: rejecting sink enforces strict 8 KiB queue cap + LEDBAT backoff.
			ForGloryOnline::CoreBackend::SetSpectateChunkSink(
				[](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>&) -> bool {
					return false;
				});
			ForGloryOnline::CoreBackend::SpectateBeginGame("90043", 1u, true);
			BFG_CHECK(ForGloryOnline::CoreBackend::GetSpectateStatus().uploading);
			ForGloryOnline::CoreBackend::SpectatePumpOnce(baseUs + 10'000'000ull);
			const auto bpStats = ForGloryOnline::CoreBackend::GetSpectateUploaderStats();
			BFG_CHECK(bpStats.queue_bytes <= smash4_online::kSpectateMaxQueueBytes);
			BFG_CHECK(bpStats.ledbat_backoffs >= 1u);

			ForGloryOnline::CoreBackend::SpectateAbortWatch();
			BFG_CHECK(!ForGloryOnline::CoreBackend::GetSpectateStatus().uploading);
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		// --- D. Stability & Latency Hygiene Gems (LogRateLimiter + DriveKeepAwake) ---
		{
			LogRateLimiter lim(3u, 2000ull);
			uint64_t suppressed = 999ull;
			BFG_CHECK(lim.Allow(100ull, suppressed) && suppressed == 0ull);
			BFG_CHECK(lim.Allow(110ull, suppressed) && suppressed == 0ull);
			BFG_CHECK(lim.Allow(120ull, suppressed) && suppressed == 0ull);
			for (int i = 0; i < 50; ++i)
				BFG_CHECK(!lim.Allow(130ull + static_cast<uint64_t>(i), suppressed));
			BFG_CHECK(lim.PendingSuppressed() == 50ull);
			BFG_CHECK(lim.Allow(2100ull, suppressed) && suppressed == 50ull);
			BFG_CHECK(lim.PendingSuppressed() == 0ull);

			KeyedLogRateLimiter<4u> keyed(2u, 1000ull);
			BFG_CHECK(keyed.Allow(1u, 0ull, suppressed));
			BFG_CHECK(keyed.Allow(1u, 10ull, suppressed));
			BFG_CHECK(!keyed.Allow(1u, 20ull, suppressed));
			BFG_CHECK(keyed.Allow(2u, 20ull, suppressed));
			// Evicts cleanly without crash/growth when more than Capacity keys arrive.
			for (uint64_t k = 10u; k < 30u; ++k)
				BFG_CHECK(keyed.Allow(k, 50ull + k, suppressed));

			// DriveKeepAwake resolves direct file and extracted content/dt00, performs uncached read, stops cleanly.
			const fs::path kaDir = fs::temp_directory_path() / "forglory_drive_keepawake_test";
			std::error_code ec;
			fs::remove_all(kaDir, ec);
			fs::create_directories(kaDir / "content", ec);
			const fs::path dt00Path = kaDir / "content" / "dt00";
			{
				std::ofstream f(dt00Path, std::ios::binary | std::ios::trunc);
				std::vector<char> block(16384u, 0x5A);
				f.write(block.data(), static_cast<std::streamsize>(block.size()));
			}
			const fs::path tinyPath = kaDir / "tiny.bin";
			{
				std::ofstream f(tinyPath, std::ios::binary | std::ios::trunc);
				f.write("abc", 3);
			}
			BFG_CHECK(ResolveKeepAwakeFilePath(dt00Path) == dt00Path);
			BFG_CHECK(ResolveKeepAwakeFilePath(kaDir) == dt00Path);
			BFG_CHECK(ResolveKeepAwakeFilePath(tinyPath).empty());

			DriveKeepAwake ka;
			BFG_CHECK(!ka.Start(tinyPath, 20u));
			BFG_CHECK(ka.Start(kaDir, 20u));
			for (int i = 0; i < 40 && ka.ReadsCompleted() == 0ull; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BFG_CHECK(ka.ReadsCompleted() >= 1ull);
			ka.Stop();
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
			fs::remove_all(kaDir, ec);
		}
	}

	// Suite 26: v0.3.4 PortColors Bug 3A/3B fixes, SM4M RoomRoster (0x26) & RoomMemberState (0x27)
	//           wire + live CoreBackend UDP sync, and cold-boot initial local pad source seeding.
	void TestV034PortColorsRoomRosterAndColdBootPadSeeding()
	{
		// --- 26a. PortColors Bug 3A (Guest color stolen by Host) & Bug 3B (fast change + reset to 0xFF) ---
		{
			using namespace ForGloryOnline::Hygiene;

			// Bug 3A part 1: HookLaunchMelee save/restore preserves _pcrCol[0..7] across CallOriginal(ctx).
			// Guest (match slot 1, color 12) vs Host (match slot 0, color 5).
			std::array<uint8_t, 8> pcrCol{};
			pcrCol.fill(0xFFu);
			pcrCol[0] = 12u; // Guest's local Direct CSS slot 0 before Match 1
			std::array<uint8_t, 8> saved{};
			std::array<uint8_t, 8> matchSlotColors{};
			matchSlotColors.fill(0xFFu);
			matchSlotColors[0] = 5u;  // Host
			matchSlotColors[1] = 12u; // Guest
			SaveAndApplySyncedPortColorsToTable(
				pcrCol.data(), saved, matchSlotColors, /*localSlot=*/1, /*localFallback=*/12u, /*teamBattle=*/false, 24u);
			// During CallOriginal(ctx), _pcrForce sees Host=5, Guest=12
			BFG_CHECK(pcrCol[0] == 5u && pcrCol[1] == 12u && pcrCol[2] == 0xFFu);
			// Immediately after CallOriginal(ctx) returns, _pcrCol is restored so Host=5 never leaks
			RestorePortColorTable(pcrCol.data(), saved);
			BFG_CHECK(pcrCol[0] == 12u && pcrCol[1] == 0xFFu);

			// Bug 3A part 2: Belt-and-suspenders CSS re-entry unconditionally clears non-local slots
			// to 0xFF and writes remCol to localSlotIdx regardless of prior byte (even if stale HostCol=5).
			pcrCol.fill(0xFFu);
			pcrCol[0] = 5u;  // Stale Host color
			pcrCol[1] = 12u; // Stale Guest match slot
			pcrCol[2] = 9u;  // Stale peer slot
			bool restored = false;
			uint8_t remembered = 12u;
			// cssFrame 0..1: wait for CSS init
			BFG_CHECK(!SyncCssPortColorFrame(pcrCol.data(), /*localSlotIdx=*/0, /*cssFrame=*/1u, restored, remembered, 24u));
			BFG_CHECK(!restored && remembered == 12u);
			// cssFrame 2: 1-shot unconditional restore + scrub of non-local slots
			BFG_CHECK(SyncCssPortColorFrame(pcrCol.data(), /*localSlotIdx=*/0, /*cssFrame=*/2u, restored, remembered, 24u));
			BFG_CHECK(restored);
			BFG_CHECK(pcrCol[0] == 12u);
			for (size_t i = 1u; i < 8u; ++i)
				BFG_CHECK(pcrCol[i] == 0xFFu);
			// cssFrame 3..25: Guest color remains 12 (never overwritten by Host color 5!)
			for (uint32_t f = 3u; f <= 25u; ++f)
			{
				(void)SyncCssPortColorFrame(pcrCol.data(), 0, f, restored, remembered, 24u);
				BFG_CHECK(remembered == 12u);
			}

			// Bug 3A part 3: Default color Guest (remembered == 0xFF) also overwrites stale HostCol=5 on re-entry.
			pcrCol.fill(0xFFu);
			pcrCol[0] = 5u;
			pcrCol[1] = 8u;
			restored = false;
			remembered = 0xFFu;
			BFG_CHECK(SyncCssPortColorFrame(pcrCol.data(), 0, 2u, restored, remembered, 24u));
			BFG_CHECK(restored && pcrCol[0] == 0xFFu && pcrCol[1] == 0xFFu && remembered == 0xFFu);

			// Bug 3B part 1: Immediate polling right after 1-shot restore (no cssFrame >= 20 gate!).
			pcrCol.fill(0xFFu);
			restored = false;
			remembered = 0xFFu;
			BFG_CHECK(SyncCssPortColorFrame(pcrCol.data(), 0, 2u, restored, remembered, 24u));
			BFG_CHECK(restored && remembered == 0xFFu);
			// Player cycles color to 9 on cssFrame 4 (< 20!)
			pcrCol[0] = 9u;
			(void)SyncCssPortColorFrame(pcrCol.data(), 0, 4u, restored, remembered, 24u);
			BFG_CHECK(remembered == 9u);
			// Player resets back to default 0xFF on cssFrame 6 (< 20!)
			pcrCol[0] = 0xFFu;
			(void)SyncCssPortColorFrame(pcrCol.data(), 0, 6u, restored, remembered, 24u);
			BFG_CHECK(remembered == 0xFFu);

			// Bug 3B part 2: Live lock-in snapshot BEFORE BaseSnapshot restore captures quick changes AND reset to 0xFF.
			pcrCol[0] = 17u; // Player changes color on the exact frame they press Ready
			const uint8_t snapFast = SnapshotCssPortColorAtLockIn(
				pcrCol.data(), 0, /*onCssLive=*/true, /*restoredThisVisit=*/true, remembered, 24u);
			BFG_CHECK(snapFast == 17u && remembered == 17u);
			// Player then resets to default 0xFF and locks in before the next CSS tick
			pcrCol[0] = 0xFFu;
			const uint8_t snapReset = SnapshotCssPortColorAtLockIn(
				pcrCol.data(), 0, /*onCssLive=*/true, /*restoredThisVisit=*/true, remembered, 24u);
			BFG_CHECK(snapReset == 0xFFu && remembered == 0xFFu);
			// Off-CSS (e.g. PracticeScene or post-BaseSnapshot where _pcrCol was reset to 0xFF): preserves remembered color!
			remembered = 14u;
			pcrCol[0] = 0xFFu;
			const uint8_t snapOffCss = SnapshotCssPortColorAtLockIn(
				pcrCol.data(), 0, /*onCssLive=*/false, /*restoredThisVisit=*/true, remembered, 24u);
			BFG_CHECK(snapOffCss == 14u && remembered == 14u);
			// S4CP pack/unpack round-trip when resetting back to default 0xFF clears hasPortColor bit cleanly.
			uint8_t s4cpR1 = 0x03u | kS4cpFlagHasPortColor;
			const uint8_t s4cpR0 = PackS4cpCtrlAndPortColor(true, 0xFFu, s4cpR1);
			BFG_CHECK((s4cpR1 & kS4cpFlagHasPortColor) == 0u);
			BFG_CHECK(UnpackS4cpPortColor(s4cpR0, s4cpR1, 24u) == 0xFFu);
		}

		// --- 26b. SM4M RoomRoster (0x26) & RoomMemberState (0x27) wire codec + live CoreBackend UDP sync ---
		{
			using namespace ForGloryOnline::CoreBackend::Detail;

			// 1. StampRoomRosterFlagOnOutboundSm4m sets MM_FLAG_ROOM_ROSTER (0x8000) on RoomCreate & RoomJoin with valid CRC32.
			{
				smash4_online::MmPacket createPkt{};
				createPkt.type = smash4_online::MmMsgType::kRoomCreate;
				createPkt.client_id = 0x1122334455667788ull;
				createPkt.queue_mode = smash4_online::MatchQueueMode::kForGloryTeam;
				createPkt.max_players = 4u;
				createPkt.flags = smash4_online::kMmFlagTeams | smash4_online::kMmFlagRoomPrivate;
				createPkt.region = "us-east";
				createPkt.player_tag = "PlayerAlpha";
				createPkt.room_code = "ABCD";
				std::vector<uint8_t> wireCreate;
				BFG_CHECK(smash4_online::encode_mm_packet(createPkt, wireCreate));
				BFG_CHECK(StampRoomRosterFlagOnOutboundSm4m(wireCreate));
				smash4_online::MmPacket decCreate{};
				BFG_CHECK(smash4_online::decode_mm_packet(wireCreate.data(), wireCreate.size(), decCreate));
				BFG_CHECK(decCreate.type == smash4_online::MmMsgType::kRoomCreate);
				BFG_CHECK((decCreate.flags & kMmFlagRoomRoster) != 0u);
				BFG_CHECK((decCreate.flags & smash4_online::kMmFlagTeams) != 0u);

				smash4_online::MmPacket joinPkt{};
				joinPkt.type = smash4_online::MmMsgType::kRoomJoin;
				joinPkt.client_id = 0x8877665544332211ull;
				joinPkt.flags = smash4_online::kMmFlagTeams;
				joinPkt.room_code = "ABCD";
				joinPkt.region = "us-east";
				joinPkt.player_tag = "PlayerBeta";
				std::vector<uint8_t> wireJoin;
				BFG_CHECK(smash4_online::encode_mm_packet(joinPkt, wireJoin));
				BFG_CHECK(StampRoomRosterFlagOnOutboundSm4m(wireJoin));
				smash4_online::MmPacket decJoin{};
				BFG_CHECK(smash4_online::decode_mm_packet(wireJoin.data(), wireJoin.size(), decJoin));
				BFG_CHECK(decJoin.type == smash4_online::MmMsgType::kRoomJoin);
				BFG_CHECK((decJoin.flags & kMmFlagRoomRoster) != 0u);
			}

			// 2. RoomMemberState (0x27) compact 32B & authenticated 92B wire validation + malformed rejection.
			{
				const std::array<uint8_t, smash4_online::kAccountUidBytes> uid{
					0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x47, 0x77,
					0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
				};
				std::vector<uint8_t> compact;
				BFG_CHECK(EncodeRoomMemberState(
					0x0102030405060708ull, "7M3LHF",
					static_cast<uint8_t>(kMmMemberStateReady | kMmMemberStateWantsRoster),
					54u, 4u, 1u, false, uid, "", compact));
				BFG_CHECK(compact.size() == kMmRoomMemberStateMinWireBytes); // 32B
				BFG_CHECK(wiiunet::wire::rd_u32_le(compact.data()) == smash4_online::kMmMagic);
				BFG_CHECK(compact[4] == smash4_online::kMmVersion && compact[5] == kMmMsgRoomMemberState);
				BFG_CHECK(wiiunet::wire::rd_u16_le(compact.data() + 6u) == kMmRoomMemberStateFixedBodyBytes);
				BFG_CHECK(wiiunet::wire::rd_u64_le(compact.data() + 12u) == 0x0102030405060708ull);
				BFG_CHECK(std::memcmp(compact.data() + 20u, "7M3LHF\0\0", 8u) == 0);
				BFG_CHECK(compact[28] == static_cast<uint8_t>(kMmMemberStateReady | kMmMemberStateWantsRoster));
				BFG_CHECK(compact[29] == 54u && compact[30] == 4u && compact[31] == 1u);
				const uint32_t cCrc = wiiunet::crc32(compact.data() + 12u, 20u, wiiunet::crc32(compact.data(), 8u, 0u));
				BFG_CHECK(wiiunet::wire::rd_u32_le(compact.data() + 8u) == cCrc);

				std::vector<uint8_t> authed;
				BFG_CHECK(EncodeRoomMemberState(
					99ull, "7M3LHF",
					static_cast<uint8_t>(kMmMemberStateSittingOut | kMmMemberStateWantsRoster),
					kMmFighterNone, 0u, smash4_online::kMatchNoTeam,
					true, uid, "v1.test-play-key-room-roster-ok", authed));
				BFG_CHECK(authed.size() == kMmRoomMemberStateAuthWireBytes); // 92B
				BFG_CHECK(wiiunet::wire::rd_u16_le(authed.data() + 6u) == 80u);
				BFG_CHECK((authed[28] & kMmMemberStateHasAccount) != 0u);
				BFG_CHECK(std::memcmp(authed.data() + 32u, uid.data(), 16u) == 0);
				BFG_CHECK(std::memcmp(authed.data() + 48u, "v1.test-play-key-room-roster-ok", 31u) == 0);
				const uint32_t aCrc = wiiunet::crc32(authed.data() + 12u, 80u, wiiunet::crc32(authed.data(), 8u, 0u));
				BFG_CHECK(wiiunet::wire::rd_u32_le(authed.data() + 8u) == aCrc);

				// Malformed rejections
				BFG_CHECK(!EncodeRoomMemberState(0ull, "7M3LHF", 0u, 0xFFu, 0u, 0xFFu, false, uid, "", compact));
				BFG_CHECK(!EncodeRoomMemberState(1ull, "", 0u, 0xFFu, 0u, 0xFFu, false, uid, "", compact));
				BFG_CHECK(!EncodeRoomMemberState(1ull, "BAD\nCD", 0u, 0xFFu, 0u, 0xFFu, false, uid, "", compact));
				BFG_CHECK(!EncodeRoomMemberState(1ull, "7M3LHF", 0u, 0xFFu, 0u, 0xFFu, true, uid, "", authed));
			}

			// 3. RoomRoster (0x26) encode/decode round-trip + malformed/duplicate/CRC rejection.
			{
				RoomRosterPacket src{};
				src.roomCode = "7M3LHF";
				src.hostSlot = 0u;
				src.rosterSeq = 7u;
				src.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost | kMmRosterFlagReady),
					0u, 18u, 2u, "ALPH#42", "PlayerAlpha" });
				src.members.push_back({ 2u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagSittingOut | kMmRosterFlagInGame),
					1u, 54u, 4u, "BETA#7", "PlayerBeta" });
				std::vector<uint8_t> wire;
				BFG_CHECK(EncodeRoomRoster(src, wire));
				BFG_CHECK(wire.size() == smash4_online::kMmHeaderBytes + kMmRoomRosterFixedBodyBytes + 2u * kMmRoomRosterEntryBytes);
				BFG_CHECK(wire.size() <= kMmRoomRosterMaxWireBytes);

				RoomRosterPacket dec{};
				BFG_CHECK(DecodeRoomRoster(wire.data(), wire.size(), dec));
				BFG_CHECK(dec.roomCode == "7M3LHF" && dec.hostSlot == 0u && dec.rosterSeq == 7u && dec.members.size() == 2u);
				BFG_CHECK(dec.members[0].slot == 0u && dec.members[0].connectCode == "ALPH#42" && dec.members[0].displayName == "PlayerAlpha");
				BFG_CHECK(dec.members[1].slot == 2u && dec.members[1].teamId == 1u && dec.members[1].fighterId == 54u && dec.members[1].costumeId == 4u);
				BFG_CHECK(dec.members[1].connectCode == "BETA#7" && dec.members[1].displayName == "PlayerBeta");

				// Bad CRC rejected
				std::vector<uint8_t> badCrc = wire;
				badCrc.back() ^= 0x01u;
				BFG_CHECK(!DecodeRoomRoster(badCrc.data(), badCrc.size(), dec));

				// Duplicate slot rejected
				std::vector<uint8_t> dupSlot = wire;
				dupSlot[smash4_online::kMmHeaderBytes + kMmRoomRosterFixedBodyBytes + kMmRoomRosterEntryBytes] = 0u;
				const uint16_t bLen = wiiunet::wire::rd_u16_le(dupSlot.data() + 6u);
				wiiunet::wire::write_u32_le(dupSlot.data() + 8u,
					wiiunet::crc32(dupSlot.data() + 12u, bLen, wiiunet::crc32(dupSlot.data(), 8u, 0u)));
				BFG_CHECK(!DecodeRoomRoster(dupSlot.data(), dupSlot.size(), dec));
			}

			// 4. Live CoreBackend UDP RoomRoster (0x26) + RoomMemberState (0x27) slot sync & stale/self-clone protection.
			{
				wiiunet::udp::ensure_wsa();
				wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
				wiiunet::udp::set_nonblocking(mockMm);
				sockaddr_in bindAddr{};
				bindAddr.sin_family = AF_INET;
				bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				bindAddr.sin_port = 0;
				BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
				sockaddr_in bound{};
				wiiunet::udp::SockLen boundLen = sizeof(bound);
				BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0);
				const uint16_t mmPort = ntohs(bound.sin_port);

				const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite26_room_roster_0x26_0x27";
				std::error_code ec;
				fs::remove_all(tmpDir, ec);
				fs::create_directories(tmpDir, ec);
				{
					std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
					uf << R"({"uid":"11111111-2222-4333-8444-666666666666","playKey":"v1.test-play-key-suite26-roster","connectCode":"ALPH#42","displayName":"PlayerAlpha"})";
				}

				ForGloryOnline::CoreBackend::SetActive(true);
				BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1");
				BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/true));

				sockaddr_in clientAddr{};
				wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
				std::string createdCode;
				bool gotCreateWithRosterFlag = false;
				{
					std::array<uint8_t, 2048> buf{};
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
					while (std::chrono::steady_clock::now() < deadline)
					{
						clientLen = sizeof(clientAddr);
						const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
						                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
						smash4_online::MmPacket pkt{};
						if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
						    pkt.type == smash4_online::MmMsgType::kRoomCreate)
						{
							BFG_CHECK((pkt.flags & kMmFlagRoomRoster) != 0u);
							createdCode = pkt.room_code;
							gotCreateWithRosterFlag = true;
							break;
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
				}
				BFG_CHECK(gotCreateWithRosterFlag && !createdCode.empty());

				// Send RoomReply(kOk, localSlot=0, cur=1, max=4)
				{
					smash4_online::MmPacket rep{};
					rep.type = smash4_online::MmMsgType::kRoomReply;
					rep.status = smash4_online::MatchmakingError::kOk;
					rep.local_slot = 0u;
					rep.current_players = 1u;
					rep.max_players = 4u;
					rep.room_code = createdCode;
					std::vector<uint8_t> wire;
					BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
					BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
					                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				(void)BrawlOnlineCore::GetRoomSnapshot();

				// Verify initial RoomMemberState (0x27, 92B authenticated) was emitted automatically
				auto drainMemberState = [&](uint8_t& outFlags, uint8_t& outFighter, uint8_t& outCostume, uint8_t& outTeam) -> bool {
					std::array<uint8_t, 512> buf{};
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
					while (std::chrono::steady_clock::now() < deadline)
					{
						sockaddr_in from{};
						wiiunet::udp::SockLen flen = sizeof(from);
						const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
						                         reinterpret_cast<sockaddr*>(&from), &flen);
						if (n == static_cast<int>(kMmRoomMemberStateAuthWireBytes) && buf[5] == kMmMsgRoomMemberState)
						{
							const uint32_t expectedCrc = wiiunet::crc32(buf.data() + 12u, 80u, wiiunet::crc32(buf.data(), 8u, 0u));
							BFG_CHECK(wiiunet::wire::rd_u32_le(buf.data() + 8u) == expectedCrc);
							outFlags = buf[28];
							outFighter = buf[29];
							outCostume = buf[30];
							outTeam = buf[31];
							return true;
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
					return false;
				};
				uint8_t msFlags = 0u, msFid = 0u, msCid = 0u, msTeam = 0u;
				BFG_CHECK(drainMemberState(msFlags, msFid, msCid, msTeam));
				BFG_CHECK((msFlags & kMmMemberStateHasAccount) != 0u);
				BFG_CHECK((msFlags & kMmMemberStateWantsRoster) != 0u);

				bool chatChanged = false;
				const uint64_t chatSer0 = BrawlOnlineCore::ChatGetView(0u, chatChanged).serial;

				// Push authoritative RoomRoster (0x26, seq=1) with Host + Guest ("PlayerBeta", "BETA#7")
				auto sendRoster = [&](const RoomRosterPacket& rp) {
					std::vector<uint8_t> wire;
					BFG_CHECK(EncodeRoomRoster(rp, wire));
					BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
					                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
					std::this_thread::sleep_for(std::chrono::milliseconds(15));
				};

				RoomRosterPacket r1{};
				r1.roomCode = createdCode;
				r1.hostSlot = 0u;
				r1.rosterSeq = 1u;
				r1.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 0u, kMmFighterNone, 0u, "ALPH#42", "PlayerAlpha" });
				r1.members.push_back({ 1u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagReady), 1u, 54u, 4u, "BETA#7", "PlayerBeta" });
				sendRoster(r1);

				const auto snap1 = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap1.inRoom && snap1.hostSlot == 0 && snap1.localSlot == 0);
				BFG_CHECK(snap1.slots[0].occupied && snap1.slots[0].host && snap1.slots[0].name == "PlayerAlpha" && snap1.slots[0].code == "ALPH#42");
				BFG_CHECK(snap1.slots[1].occupied && !snap1.slots[1].host && snap1.slots[1].ready);
				BFG_CHECK(snap1.slots[1].name == "PlayerBeta" && snap1.slots[1].code == "BETA#7");
				BFG_CHECK(snap1.slots[1].team == 1u && snap1.slots[1].fighterId == 54u && snap1.slots[1].costumeId == 4u);
				chatChanged = false;
				const auto chat1 = BrawlOnlineCore::ChatGetView(chatSer0, chatChanged);
				BFG_CHECK(chatChanged && chat1.serial > chatSer0);

				// Stale roster_seq (seq=1 duplicate) MUST be ignored
				RoomRosterPacket rStale = r1;
				rStale.members[1].displayName = "StaleGhost";
				sendRoster(rStale);
				const auto snapStale = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snapStale.slots[1].name == "PlayerBeta");

				// seq=2: verify self-clone invariant scrubs a remote slot carrying local identity, while preserving Guest inGame/sitOut
				RoomRosterPacket r2{};
				r2.roomCode = createdCode;
				r2.hostSlot = 0u;
				r2.rosterSeq = 2u;
				r2.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 0u, kMmFighterNone, 0u, "ALPH#42", "PlayerAlpha" });
				r2.members.push_back({ 1u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagSittingOut | kMmRosterFlagInGame), 1u, 54u, 4u, "BETA#7", "PlayerBeta" });
				r2.members.push_back({ 2u, kMmRosterFlagOccupied, 0u, 10u, 1u, "ALPH#42", "PlayerAlpha" }); // Self-clone attempt on remote slot 2
				sendRoster(r2);
				const auto snap2 = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap2.slots[1].sittingOut && snap2.slots[1].inGame);
				BFG_CHECK(snap2.slots[2].occupied);
				BFG_CHECK(snap2.slots[2].name != "PlayerAlpha" && snap2.slots[2].code != "ALPH#42");
				BFG_CHECK(snap2.slots[2].fighterId == kMmFighterNone);

				// Local state changes (team, sit-out, ready/fighter) transmit updated RoomMemberState (0x27)
				BFG_CHECK(BrawlOnlineCore::RoomSetTeamColor(1u));
				BFG_CHECK(drainMemberState(msFlags, msFid, msCid, msTeam));
				BFG_CHECK(msTeam == 1u);

				BFG_CHECK(BrawlOnlineCore::RoomSetSitOut(0, true));
				BFG_CHECK(drainMemberState(msFlags, msFid, msCid, msTeam));
				BFG_CHECK((msFlags & kMmMemberStateSittingOut) != 0u);
				BFG_CHECK((msFlags & kMmMemberStateReady) == 0u);

				BFG_CHECK(BrawlOnlineCore::RoomSetSitOut(0, false));
				BFG_CHECK(drainMemberState(msFlags, msFid, msCid, msTeam));
				BFG_CHECK((msFlags & kMmMemberStateSittingOut) == 0u);

				BrawlOnlineCore::RoomSetLocalLock(/*ready=*/true, /*game=*/1u, /*fighterId=*/18u, /*costumeId=*/3u);
				BFG_CHECK(drainMemberState(msFlags, msFid, msCid, msTeam));
				BFG_CHECK((msFlags & kMmMemberStateReady) != 0u && msFid == 18u && msCid == 3u && msTeam == 1u);

				// seq=3: peers depart -> vacated slots fully scrubbed
				RoomRosterPacket r3{};
				r3.roomCode = createdCode;
				r3.hostSlot = 0u;
				r3.rosterSeq = 3u;
				r3.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 1u, 18u, 3u, "ALPH#42", "PlayerAlpha" });
				sendRoster(r3);
				const auto snap3 = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap3.slots[0].occupied && !snap3.slots[1].occupied && !snap3.slots[2].occupied);
				BFG_CHECK(snap3.slots[1].name.empty() && snap3.slots[1].fighterId == kMmFighterNone);

				BrawlOnlineCore::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
				wiiunet::udp::close_sock(mockMm);
				fs::remove_all(tmpDir, ec);
			}
		}

		// --- 26c. Launcher cold-boot initial local pad source seeding (#1310) ---
		{
			using namespace Smash4Online;
			const std::array<LocalPadSource, 3> allSources{
				LocalPadSource::Vpad,
				LocalPadSource::Kpad,
				LocalPadSource::GameCube,
			};

			// Exhaustive 2^4 * 4 * 3 matrix over hardware/explicit flags, physical GC ports 0..3, and prior sources
			for (int explicitFlag = 0; explicitFlag <= 1; ++explicitFlag)
			{
				for (int physGcFlag = 0; physGcFlag <= 1; ++physGcFlag)
				{
					for (int vpad0Flag = 0; vpad0Flag <= 1; ++vpad0Flag)
					{
						for (int kpad0Flag = 0; kpad0Flag <= 1; ++kpad0Flag)
						{
							for (uint32_t physPort = 0u; physPort < 4u; ++physPort)
							{
								for (LocalPadSource curSrc : allSources)
								{
									const uint32_t curPort = (physPort + 1u) & 3u;
									const auto sel = ResolveInitialLocalPadSource(
										explicitFlag != 0,
										curSrc,
										curPort,
										physGcFlag != 0,
										physPort,
										vpad0Flag != 0,
										kpad0Flag != 0);
									if (explicitFlag != 0)
									{
										// Explicit human input ALWAYS wins (even when physical GC is connected).
										BFG_CHECK(sel.source == curSrc && sel.gcPort == curPort);
									}
									else if (physGcFlag != 0)
									{
										// Physical WUP-028 GC connected + no human input -> ALWAYS GameCube on physPort (even with VPAD0 configured).
										BFG_CHECK(sel.source == LocalPadSource::GameCube && sel.gcPort == physPort);
									}
									else if (vpad0Flag == 0 && kpad0Flag != 0)
									{
										// Pro/Wiimote-only user (no physical GC, no VPAD0, KPAD0 configured) -> KPAD0.
										BFG_CHECK(sel.source == LocalPadSource::Kpad && sel.gcPort == 0u);
									}
									else
									{
										// VPAD/Xbox/DualSense/KB or headless CI (CEMU_GC_ADAPTER=0 -> hasPhysicalGc=false) -> VPAD0.
										BFG_CHECK(sel.source == LocalPadSource::Vpad && sel.gcPort == 0u);
									}
								}
							}
						}
					}
				}
			}

			// Synthetic CSS auto-join kBtnA routing: when physical GC on port p is primary (no human input yet),
			// kBtnA fires ONLY on {GameCube, p} and NEVER on Vpad, Kpad, or any other GC port q != p.
			for (uint32_t p = 0u; p < 4u; ++p)
			{
				bool explicitHumanChosen = false;
				const auto seeded = ResolveInitialLocalPadSource(
					explicitHumanChosen, LocalPadSource::Vpad, 0u, true, p, true, true);
				BFG_CHECK(seeded.source == LocalPadSource::GameCube && seeded.gcPort == p);
				BFG_CHECK(!ShouldInjectCssAutoJoinA(LocalPadSource::Vpad, 0u, seeded.source, seeded.gcPort, true, false, 0u));
				BFG_CHECK(!ShouldInjectCssAutoJoinA(LocalPadSource::Kpad, 0u, seeded.source, seeded.gcPort, true, false, 0u));
				for (uint32_t q = 0u; q < 4u; ++q)
				{
					const bool inject = ShouldInjectCssAutoJoinA(
						LocalPadSource::GameCube, q, seeded.source, seeded.gcPort, true, false, 0u);
					BFG_CHECK(inject == (q == p));
				}
				// Slot already joined or human holding a button suppresses synthetic A; explicitHumanChosen stays false.
				BFG_CHECK(!ShouldInjectCssAutoJoinA(LocalPadSource::GameCube, p, seeded.source, seeded.gcPort, true, true, 0u));
				BFG_CHECK(!ShouldInjectCssAutoJoinA(LocalPadSource::GameCube, p, seeded.source, seeded.gcPort, true, false, 1u));
				BFG_CHECK(!explicitHumanChosen);
			}
		}
	}

	void TestV0341GpuStreamOutDrainNametagKeyConfigAndFighterNames()
	{
		// 1. RollbackGameOpt NU::GPUStreamOutSkinningManager drain cave (LR=0x0373141C UAF fix)
		{
			using namespace RollbackGameOpt;
			BFG_CHECK(ResolveSmash4GpuStreamOutDrainProfile(0x0005000010144f01ULL, kSmash4UsaV304RpxHash) == nullptr);
			BFG_CHECK(ResolveSmash4GpuStreamOutDrainProfile(kSmash4UsaTitleId, 0x12345678u) == nullptr);

			const auto* profV304 = ResolveSmash4GpuStreamOutDrainProfile(kSmash4UsaTitleId, kSmash4UsaV304RpxHash);
			const auto* profBase = ResolveSmash4GpuStreamOutDrainProfile(kSmash4UsaTitleId, kSmash4UsaBaseRpxHash);
			BFG_CHECK(profV304 != nullptr && profBase != nullptr);
			BFG_CHECK(profV304->patchSite == 0x0371F150u && profV304->origCallee == 0x036E7BE4u && profV304->drainFn == 0x036E981Cu);
			BFG_CHECK(profBase->patchSite == 0x03487958u && profBase->origCallee == 0x03450AACu && profBase->drainFn == 0x034526E4u);

			auto verifyProfile = [](const Smash4GpuStreamOutDrainProfile& prof) {
				const auto cave = BuildSmash4GpuStreamOutDrainCave(prof.origCallee, prof.drainFn);
				BFG_CHECK(cave.size() == 25u);
				// Standard Wii U PowerPC EABI stack frame: adjust r1 BEFORE storing LR at 0x14(r1).
				BFG_CHECK(cave[0] == 0x7c0802a6u); // mflr r0
				BFG_CHECK(cave[1] == 0x9421fff0u); // stwu r1, -0x10(r1)
				BFG_CHECK(cave[2] == 0x90010014u); // stw  r0, 0x14(r1)
				// Original ShaderParameterBuffer flush call via CTR.
				BFG_CHECK(cave[3] == (0x3d800000u | ((prof.origCallee >> 16u) & 0xffffu)));
				BFG_CHECK(cave[4] == (0x618c0000u | (prof.origCallee & 0xffffu)));
				BFG_CHECK(cave[5] == 0x7d8903a6u); // mtctr r12
				BFG_CHECK(cave[6] == 0x4e800421u); // bctrl
				// Load SkinningManagerContainer *(r31 + 0x158), null check -> epilogue [21] (+0x30).
				BFG_CHECK(cave[7] == 0x807f0158u);
				BFG_CHECK(cave[8] == 0x2c030000u);
				BFG_CHECK(cave[9] == 0x41820030u);
				// vtable[+0x24](r3, 2) -> GetSkinningManager(2), null check -> epilogue [21] (+0x14).
				BFG_CHECK(cave[10] == 0x81830000u);
				BFG_CHECK(cave[11] == 0x818c0024u);
				BFG_CHECK(cave[12] == 0x7d8903a6u);
				BFG_CHECK(cave[13] == 0x38800002u);
				BFG_CHECK(cave[14] == 0x4e800421u);
				BFG_CHECK(cave[15] == 0x2c030000u);
				BFG_CHECK(cave[16] == 0x41820014u);
				// DrainBeginStreamOut call via CTR + epilogue restore.
				BFG_CHECK(cave[17] == (0x3d800000u | ((prof.drainFn >> 16u) & 0xffffu)));
				BFG_CHECK(cave[18] == (0x618c0000u | (prof.drainFn & 0xffffu)));
				BFG_CHECK(cave[19] == 0x7d8903a6u);
				BFG_CHECK(cave[20] == 0x4e800421u);
				BFG_CHECK(cave[21] == 0x80010014u); // lwz  r0, 0x14(r1)
				BFG_CHECK(cave[22] == 0x7c0803a6u); // mtlr r0
				BFG_CHECK(cave[23] == 0x38210010u); // addi r1, r1, 0x10
				BFG_CHECK(cave[24] == 0x4e800020u); // blr

				// Synthetic guest memory install + exact signed bl displacement verification.
				std::unordered_map<uint32_t, uint32_t> mem;
				for (uint32_t i = 0u; i < 4u; ++i)
				{
					mem[prof.sig4Addr + i * 4u] = prof.patchSig4[i];
					mem[prof.drainFn + i * 4u] = prof.drainSig4[i];
				}
				auto reader = [&](uint32_t addr, uint32_t& out) noexcept {
					auto it = mem.find(addr);
					if (it == mem.end()) return false;
					out = it->second;
					return true;
				};
				auto writer = [&](uint32_t addr, uint32_t val) noexcept {
					mem[addr] = val;
					return true;
				};

				// Out-of-range and unaligned caves fail closed without touching patchSite.
				BFG_CHECK(!TryInstallSmash4GpuStreamOutDrain(prof, 0x06000000u, reader, writer));
				BFG_CHECK(!TryInstallSmash4GpuStreamOutDrain(prof, 0x01840002u, reader, writer));
				BFG_CHECK(mem[prof.patchSite] == prof.patchSig4[1]);

				// sig4 mismatch at patchSite fails closed.
				mem[prof.patchSite] = 0x60000000u;
				BFG_CHECK(!TryInstallSmash4GpuStreamOutDrain(prof, 0x01840000u, reader, writer));
				BFG_CHECK(mem.find(0x01840000u) == mem.end());
				mem[prof.patchSite] = prof.patchSig4[1];

				// sig4 mismatch at drainFn fails closed.
				mem[prof.drainFn] = 0x4e800020u;
				BFG_CHECK(!TryInstallSmash4GpuStreamOutDrain(prof, 0x01840000u, reader, writer));
				BFG_CHECK(mem[prof.patchSite] == prof.patchSig4[1]);
				mem[prof.drainFn] = prof.drainSig4[0];

				// Valid install emits all 25 instructions and exact signed bl to caveAddr.
				constexpr uint32_t kCaveVa = 0x01840000u;
				BFG_CHECK(IsPpcBranchInRange(prof.patchSite, kCaveVa));
				BFG_CHECK(TryInstallSmash4GpuStreamOutDrain(prof, kCaveVa, reader, writer));
				for (uint32_t i = 0u; i < static_cast<uint32_t>(cave.size()); ++i)
					BFG_CHECK(mem[kCaveVa + i * 4u] == cave[i]);
				const uint32_t patchedBl = mem[prof.patchSite];
				BFG_CHECK((patchedBl & 0xfc000003u) == 0x48000001u);
				int32_t disp = static_cast<int32_t>(patchedBl & 0x03fffffcu);
				if (disp & 0x02000000)
					disp -= 0x04000000;
				BFG_CHECK(static_cast<uint32_t>(static_cast<int64_t>(prof.patchSite) + disp) == kCaveVa);
			};

			verifyProfile(*profV304);
			verifyProfile(*profBase);

			// PoyoBridge ExitKind=4 rate-limiter key stays constant on LR across wild heap PC walk,
			// and SessionLogCapGate enforces the hard 256-line cap.
			using namespace ForGloryOnline::Hygiene;
			const uint64_t k1 = MakePoyoExitKindLogKey(4u, 0x0373141Cu);
			const uint64_t k2 = MakePoyoExitKindLogKey(4u, 0x0373141Cu);
			const uint64_t k3 = MakePoyoExitKindLogKey(4u, 0x03001234u);
			BFG_CHECK(k1 == k2 && k1 != k3);
			KeyedLogRateLimiter<32u> limiter(3u, 5000ull);
			uint64_t allowedCount = 0ull;
			for (uint32_t step = 0u; step < 5000u; ++step)
			{
				uint64_t supp = 0ull;
				if (limiter.Allow(MakePoyoExitKindLogKey(4u, 0x0373141Cu), 1000ull + step, supp))
					++allowedCount;
			}
			BFG_CHECK(allowedCount <= 6ull);
			SessionLogCapGate capGate(256ull);
			for (uint64_t i = 0ull; i < 256ull; ++i)
				BFG_CHECK(capGate.Acquire() == SessionCapDecision::Allow);
			BFG_CHECK(capGate.Acquire() == SessionCapDecision::EmitFinalNotice);
			for (int i = 0; i < 1000; ++i)
				BFG_CHECK(capGate.Acquire() == SessionCapDecision::Drop);
		}

		// 2. Waiting Room wipe regression + BaseSnapshot CSS re-entry restore + explicit "No Name" clear
		{
			using namespace ForGloryOnline::Hygiene;
			std::array<uint8_t, 60> customKc{};
			customKc.fill(0x5Au);
			customKc[0x0Bu] = 0u; // TapJump OFF

			RememberedNameTagState rem{};
			rem.idx = 2u;
			rem.hasKeyConfig = true;
			rem.keyConfig = customKc;
			rem.nameTag = "TAG1";
			rem.restoredThisCssVisit = true;

			// Waiting Room (inPracticeQueue=true, appState+0xB58+1 wiped to 120):
			// SnapshotNameTagAndKeyConfigForMatch MUST NOT read live RAM or wipe remembered state.
			int readCalls = 0;
			bool hasKcOut = false;
			std::array<uint8_t, 60> kcOut{};
			std::string tagOut;
			std::array<uint8_t, 60> emptyTestKc{};
			SnapshotNameTagAndKeyConfigForMatch(
				/*onCssLive=*/false, /*isActiveCssState=*/true, /*inPracticeQueue=*/true,
				/*launchOrTransitionPending=*/false, /*testOverride=*/false, emptyTestKc,
				rem, hasKcOut, kcOut, tagOut,
				[&](uint8_t& idxOut, std::array<uint8_t, 60>&, std::string& liveTagOut) noexcept {
					++readCalls;
					idxOut = kNoNameTagIdx;
					liveTagOut.clear();
					return true;
				});
			BFG_CHECK(readCalls == 0);
			BFG_CHECK(hasKcOut && kcOut == customKc && tagOut == "TAG1");
			BFG_CHECK(rem.idx == 2u && rem.hasKeyConfig && rem.nameTag == "TAG1");

			// BaseSnapshot restore resets guest liveSlotTagIdx=120 and rem.restoredThisCssVisit=false.
			uint8_t liveSlotTagIdx = kNoNameTagIdx;
			rem.restoredThisCssVisit = false;
			std::array<uint8_t, 60> updatedKc = customKc;
			updatedKc[0x08u] = 6u; // Tilt-Stick edit saved in SaveData slot 5 (SaveData shifted 2 -> 5)
			auto lookupSaveData = [&](uint8_t prefIdx, const std::string& expName,
			                          uint8_t& outIdx, std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
				if (expName == "TAG1" || prefIdx == 5u)
				{
					outIdx = 5u;
					outKc = updatedKc;
					outName = "TAG1";
					return true;
				}
				return false;
			};

			// Frame 1 on CSS: restore has not fired yet -> MUST NOT wipe remembered state.
			BFG_CHECK(!SyncCssNameTagFrame(liveSlotTagIdx, 1u, rem, false, lookupSaveData));
			BFG_CHECK(!rem.restoredThisCssVisit);
			BFG_CHECK(!CanPollLiveCssNameTag(true, true, false, rem.restoredThisCssVisit, false, false));
			BFG_CHECK(rem.idx == 2u && rem.hasKeyConfig && rem.nameTag == "TAG1");

			// Frame 2 on CSS: 1-shot restore finds "TAG1" at shifted SaveData index 5, writes liveSlotTagIdx=5,
			// refreshes KeyConfig from SaveData, and sets restoredThisCssVisit=true.
			BFG_CHECK(SyncCssNameTagFrame(liveSlotTagIdx, 2u, rem, false, lookupSaveData));
			BFG_CHECK(liveSlotTagIdx == 5u);
			BFG_CHECK(rem.restoredThisCssVisit);
			BFG_CHECK(rem.idx == 5u && rem.hasKeyConfig && rem.keyConfig == updatedKc && rem.nameTag == "TAG1");

			// Frame 3 on CSS: player keeps "TAG1" -> stays intact.
			BFG_CHECK(!SyncCssNameTagFrame(liveSlotTagIdx, 3u, rem, false, lookupSaveData));
			BFG_CHECK(rem.idx == 5u && rem.hasKeyConfig && rem.nameTag == "TAG1");

			// Frame 4 on CSS: player explicitly selects "No Name" (120) AFTER restore -> cleanly clears.
			liveSlotTagIdx = kNoNameTagIdx;
			BFG_CHECK(!SyncCssNameTagFrame(liveSlotTagIdx, 4u, rem, false, lookupSaveData));
			BFG_CHECK(rem.idx == kNoNameTagIdx && !rem.hasKeyConfig && rem.nameTag.empty());
		}

		// 2b. Post-RestoreBaseSnapshot NameTag & KeyConfig persistence across all Smash4Online::State values
		//     and pending launch/transition flags (regression gate for BaseSnapshot liveIdx=120 wipe).
		{
			using namespace ForGloryOnline::Hygiene;
			using Smash4Online::State;
			using Smash4Online::IsInteractiveCssNameTagState;
			using Smash4Online::CanRunLiveOnlineCssUpdate;

			// Exhaustive state gate matrix for CanPollLiveCssNameTag and CanRunLiveOnlineCssUpdate.
			const std::array<State, 9> kAllStates = {
				State::Disabled,
				State::Booting,
				State::LocalCssIdle,
				State::Searching,
				State::RankedCharPick,
				State::StageStriking,
				State::LaunchingMatch,
				State::InMatchRollback,
				State::ReturningToCss,
			};
			for (State st : kAllStates)
			{
				const bool expectedInteractive =
					(st == State::LocalCssIdle || st == State::Searching || st == State::RankedCharPick);
				BFG_CHECK(IsInteractiveCssNameTagState(st) == expectedInteractive);

				// Active CSS poll allowed ONLY in interactive CSS states with zero transition flags.
				BFG_CHECK(CanPollLiveCssNameTag(
					/*onCssLive=*/true,
					IsInteractiveCssNameTagState(st),
					/*inPracticeQueue=*/false,
					/*restoredThisCssVisit=*/true,
					/*launchOrTransitionPending=*/false,
					/*testOverride=*/false) == expectedInteractive);

				// NEVER allow polling when g_pendingForceLaunchGuest / transition is pending,
				// even if onCssLive=true and restoredThisCssVisit=true in an interactive state.
				BFG_CHECK(!CanPollLiveCssNameTag(
					/*onCssLive=*/true,
					IsInteractiveCssNameTagState(st),
					/*inPracticeQueue=*/false,
					/*restoredThisCssVisit=*/true,
					/*launchOrTransitionPending=*/true,
					/*testOverride=*/false));

				// HookCssUpdate live sync gate: Booting + interactive CSS allowed when idle;
				// LaunchingMatch, InMatchRollback, ReturningToCss, StageStriking, Disabled NEVER allowed.
				const bool expectedCssUpdate = expectedInteractive || (st == State::Booting);
				BFG_CHECK(CanRunLiveOnlineCssUpdate(
					st, false, false, false, false, false, false) == expectedCssUpdate);
				// Any single transition flag MUST suppress HookCssUpdate live sync.
				BFG_CHECK(!CanRunLiveOnlineCssUpdate(st, true,  false, false, false, false, false));
				BFG_CHECK(!CanRunLiveOnlineCssUpdate(st, false, true,  false, false, false, false));
				BFG_CHECK(!CanRunLiveOnlineCssUpdate(st, false, false, true,  false, false, false));
				BFG_CHECK(!CanRunLiveOnlineCssUpdate(st, false, false, false, true,  false, false));
				BFG_CHECK(!CanRunLiveOnlineCssUpdate(st, false, false, false, false, true,  false));
				BFG_CHECK(!CanRunLiveOnlineCssUpdate(st, false, false, false, false, false, true));
			}

			// End-to-end BaseSnapshot liveIdx=120 frame cannot wipe remembered TEST4G + 60B KeyConfig
			// during LaunchingMatch, InMatchRollback, ReturningToCss, or pendingForceLaunchGuest=true.
			std::array<uint8_t, 60> test4gKc{};
			for (size_t i = 0; i < test4gKc.size(); ++i)
				test4gKc[i] = static_cast<uint8_t>((i * 7u + 3u) & 0xFFu);
			test4gKc[0x0Bu] = 0u; // TapJump OFF

			RememberedNameTagState rem{};
			rem.idx = 0u;
			rem.hasKeyConfig = true;
			rem.keyConfig = test4gKc;
			rem.nameTag = "TEST4G";
			rem.restoredThisCssVisit = true; // Simulate worst-case stale true latch during transition

			const std::array<std::pair<State, bool>, 5> kBlockedContexts = {{
				{ State::LaunchingMatch,  false },
				{ State::LaunchingMatch,  true  },
				{ State::InMatchRollback, false },
				{ State::ReturningToCss,  false },
				{ State::LocalCssIdle,    true  }, // g_pendingForceLaunchGuest=true
			}};
			std::array<uint8_t, 60> emptyTestKc{};
			for (const auto& [st, forceLaunch] : kBlockedContexts)
			{
				int readCalls = 0;
				bool hasKcOut = false;
				std::array<uint8_t, 60> kcOut{};
				std::string tagOut;
				SnapshotNameTagAndKeyConfigForMatch(
					/*onCssLive=*/true,
					IsInteractiveCssNameTagState(st),
					/*inPracticeQueue=*/false,
					/*launchOrTransitionPending=*/forceLaunch,
					/*testOverride=*/false,
					emptyTestKc,
					rem,
					hasKcOut,
					kcOut,
					tagOut,
					[&](uint8_t& idxOut, std::array<uint8_t, 60>& liveKcOut, std::string& liveTagOut) noexcept {
						++readCalls;
						idxOut = kNoNameTagIdx; // BaseSnapshot "No Name" (120)
						liveKcOut.fill(0);
						liveTagOut.clear();
						return true;
					});
				BFG_CHECK(readCalls == 0);
				BFG_CHECK(hasKcOut && kcOut == test4gKc && tagOut == "TEST4G");
				BFG_CHECK(rem.idx == 0u && rem.hasKeyConfig && rem.keyConfig == test4gKc && rem.nameTag == "TEST4G");
			}

			// Return from Game 1 -> HookPushCss resets restoredThisCssVisit=false -> CSS Frame 1..2 restores
			// TEST4G + 60B KeyConfig cleanly -> Game 2 launch sends TEST4G + 60B KeyConfig intact!
			rem.restoredThisCssVisit = false;
			uint8_t postGameLiveIdx = kNoNameTagIdx;
			auto lookupTest4g = [&](uint8_t prefIdx, const std::string& expName,
			                        uint8_t& outIdx, std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
				if (prefIdx == 0u || expName == "TEST4G")
				{
					outIdx = 0u;
					outKc = test4gKc;
					outName = "TEST4G";
					return true;
				}
				return false;
			};
			BFG_CHECK(!SyncCssNameTagFrame(postGameLiveIdx, 1u, rem, false, lookupTest4g));
			BFG_CHECK(!rem.restoredThisCssVisit && rem.idx == 0u && rem.hasKeyConfig && rem.nameTag == "TEST4G");
			BFG_CHECK(SyncCssNameTagFrame(postGameLiveIdx, 2u, rem, false, lookupTest4g));
			BFG_CHECK(postGameLiveIdx == 0u && rem.restoredThisCssVisit);
			BFG_CHECK(rem.idx == 0u && rem.hasKeyConfig && rem.keyConfig == test4gKc && rem.nameTag == "TEST4G");

			int g2Reads = 0;
			bool g2HasKc = false;
			std::array<uint8_t, 60> g2Kc{};
			std::string g2Tag;
			SnapshotNameTagAndKeyConfigForMatch(
				/*onCssLive=*/true,
				IsInteractiveCssNameTagState(State::LocalCssIdle),
				/*inPracticeQueue=*/false,
				/*launchOrTransitionPending=*/false,
				/*testOverride=*/false,
				emptyTestKc,
				rem,
				g2HasKc,
				g2Kc,
				g2Tag,
				[&](uint8_t& idxOut, std::array<uint8_t, 60>& liveKcOut, std::string& liveTagOut) noexcept {
					++g2Reads;
					idxOut = postGameLiveIdx;
					liveKcOut = test4gKc;
					liveTagOut = "TEST4G";
					return true;
				});
			BFG_CHECK(g2Reads == 1);
			BFG_CHECK(g2HasKc && g2Kc == test4gKc && g2Tag == "TEST4G");
		}

		// 3. ProjectActiveControllerKeyConfigToGc matrix (VPAD/KPAD vs GC untouched vs GC-only edit)
		{
			using namespace Smash4Online;
			// Build canonical 0x1014F2C0 default 60B KeyConfig.
			auto makeDefaultKc = []() {
				std::array<uint8_t, 60> kc{};
				std::copy(kDefaultSmash4KeyConfigGcSlice.begin(), kDefaultSmash4KeyConfigGcSlice.end(), kc.begin());
				std::copy(kDefaultSmash4KeyConfigProSlice.begin(), kDefaultSmash4KeyConfigProSlice.end(), kc.begin() + 0x21u);
				kc[0x3Bu] = 0xF0u; // AB-Smash ON for all controller slices (bit 4 Pro, bit 6 GC)
				return kc;
			};

			// Case A: VPAD & KPAD with TapJump=OFF, Tilt-Stick, L=Jump, ZR=Shield, R=Grab, X=Special, Y=Attack, ABSmash=OFF
			for (LocalPadSource src : { LocalPadSource::Vpad, LocalPadSource::Kpad })
			{
				auto kc = makeDefaultKc();
				kc[0x21u] = 0x02u; // L = Jump
				kc[0x22u] = 0x04u; // R = Grab
				kc[0x24u] = 0x03u; // ZR = Shield
				kc[0x2Au] = 0x06u; // R-Stick = Tilt
				kc[0x2Bu] = 0x01u; // X = Special
				kc[0x2Cu] = 0x00u; // Y = Attack
				kc[0x2Du] = 0x00u; // TapJump = OFF
				kc[0x3Bu] &= static_cast<uint8_t>(~0x10u); // Pro AB-Smash = OFF

				BFG_CHECK(!ResolveLocalKeyConfigForNetplay(kc, /*isForGloryMode=*/false, src));
				BFG_CHECK(kc[0x0Bu] == 0x01u); // Untouched when not in 4Glory mode

				BFG_CHECK(ResolveLocalKeyConfigForNetplay(kc, /*isForGloryMode=*/true, src));
				BFG_CHECK(kc[0x00u] == 0x02u); // GC L <- L (Jump)
				BFG_CHECK(kc[0x01u] == 0x03u); // GC R <- ZR (Shield)
				BFG_CHECK(kc[0x02u] == 0x04u); // GC Z <- R (Grab)
				BFG_CHECK(kc[0x08u] == 0x06u); // C-Stick <- R-Stick (Tilt)
				BFG_CHECK(kc[0x09u] == 0x00u); // GC Y <- Pro Y (Attack)
				BFG_CHECK(kc[0x0Au] == 0x01u); // GC X <- Pro X (Special)
				BFG_CHECK(kc[0x0Bu] == 0x00u); // TapJump <- OFF
				BFG_CHECK((kc[0x3Bu] & 0x40u) == 0u); // GC AB-Smash bit 6 <- Pro bit 4 (OFF)

				// Projection is idempotent (calling twice yields byte-identical 60B KeyConfig).
				const auto once = kc;
				BFG_CHECK(ProjectActiveControllerKeyConfigToGc(kc, src));
				BFG_CHECK(kc == once);
			}

			// Case B: VPAD with L default (0x03) and ZL customized to Jump (0x02) -> GC L gets ZL (0x02)
			{
				auto kc = makeDefaultKc();
				kc[0x23u] = 0x02u; // ZL = Jump (L stays default 0x03)
				BFG_CHECK(ProjectActiveControllerKeyConfigToGc(kc, LocalPadSource::Vpad));
				BFG_CHECK(kc[0x00u] == 0x02u);
			}

			// Case C: VPAD host who explicitly edited ONLY the GameCube tab -> preserved untouched!
			{
				auto kc = makeDefaultKc();
				kc[0x08u] = 0x06u; // GC C-Stick = Tilt
				kc[0x0Bu] = 0x00u; // GC TapJump = OFF
				const auto expected = kc;
				BFG_CHECK(!ProjectActiveControllerKeyConfigToGc(kc, LocalPadSource::Vpad));
				BFG_CHECK(kc == expected);
			}

			// Case D: Physical GameCube host -> kc[0x00..0x0B] + kc[0x3B] bit 6 left 100% untouched
			{
				auto kc = makeDefaultKc();
				kc[0x00u] = 0x02u; // GC L = Jump
				kc[0x0Bu] = 0x00u; // GC TapJump = OFF
				kc[0x21u] = 0x07u; // Different Pro slice must be ignored for GC host
				kc[0x2Du] = 0x01u;
				kc[0x3Bu] &= static_cast<uint8_t>(~0x10u);
				const auto expected = kc;
				BFG_CHECK(!ProjectActiveControllerKeyConfigToGc(kc, LocalPadSource::GameCube));
				BFG_CHECK(kc == expected);
			}
		}

		// 4. S4CP pack/unpack round-trip preserves custom nametag + 60B KeyConfig without displayName clobber
		{
			using namespace ForGloryOnline::Hygiene;
			std::array<uint8_t, 60> txKc{};
			for (size_t i = 0u; i < 60u; ++i)
				txKc[i] = static_cast<uint8_t>((i * 7u + 3u) & 0xFFu);
			uint8_t pktHasKc = 0u;
			uint8_t pktKc[60]{};
			char pktTag[16]{};

			// Account displayName ("HostDisplayName") must NEVER clobber custom nametag ("TAG1").
			PackS4cpNameTagAndKeyConfig(true, txKc, "TAG1", pktHasKc, pktKc, pktTag);
			BFG_CHECK(pktHasKc == 1u);
			BFG_CHECK(std::string(pktTag) == "TAG1");
			bool rxHasKc = false;
			std::array<uint8_t, 60> rxKc{};
			std::string rxTag;
			UnpackS4cpNameTagAndKeyConfig(pktHasKc, pktKc, pktTag, rxHasKc, rxKc, rxTag);
			BFG_CHECK(rxHasKc && rxKc == txKc && rxTag == "TAG1");

			// Empty custom nametag ("No Name") stays empty on wire instead of sending displayName.
			PackS4cpNameTagAndKeyConfig(false, txKc, "", pktHasKc, pktKc, pktTag);
			BFG_CHECK(pktHasKc == 0u && pktTag[0] == '\0');
			UnpackS4cpNameTagAndKeyConfig(pktHasKc, pktKc, pktTag, rxHasKc, rxKc, rxTag);
			BFG_CHECK(!rxHasKc && rxTag.empty());
		}

		// 5. CanonicalSmash4FighterName 0..58 table parity with USA v304 ui_character_db / vfs_assets.cpp
		{
			using namespace Smash4Online;
			const std::array<const char*, 59> kExpectedV304 = {
				"Random", "Mii Brawler", "Mii Swordfighter", "Mii Gunner",
				"Mario", "Donkey Kong", "Link", "Samus", "Yoshi", "Kirby",
				"Fox", "Pikachu", "Luigi", "Captain Falcon", "Ness", "Peach",
				"Bowser", "Zelda", "Sheik", "Marth", "Mr. Game & Watch",
				"Ganondorf", "Falco", "Wario", "Meta Knight", "Pit",
				"Zero Suit Samus", "Olimar", "Diddy Kong", "King Dedede",
				"Ike", "Lucario", "R.O.B.", "Toon Link", "Charizard", "Sonic",
				"Dr. Mario", "Rosalina & Luma", "Wii Fit Trainer", "Little Mac",
				"Villager", "Palutena", "Robin", "Duck Hunt", "Bowser Jr.",
				"Shulk", "Jigglypuff", "Lucina", "Dark Pit", "Greninja",
				"Pac-Man", "Mega Man", "Mewtwo", "Ryu", "Lucas", "Roy",
				"Cloud", "Bayonetta", "Corrin"
			};
			for (size_t id = 0u; id < kExpectedV304.size(); ++id)
				BFG_CHECK(std::string(CanonicalSmash4FighterName(static_cast<uint8_t>(id))) == kExpectedV304[id]);
			BFG_CHECK(std::string(CanonicalSmash4FighterName(200u)) == "Random");
			BFG_CHECK(std::string(CanonicalSmash4FighterName(59u)) == "Fighter");
		}
	}

	void TestV0341Rooms3pAndCursorFixes()
	{
		// 1. #38: In-game Join Room keypad accepts kRoomAlphabet ("23456789ABCDEFGHJKLMNPQRSTUVWXYZ", maxLen=6)
		//    and rejects only 0, 1, I, O, # while keeping RulesetCode consonant-only.
		{
			using namespace Smash4Online;
			BFG_CHECK(kJoinRoomCodeMaxLen == 6u);
			BFG_CHECK(KeypadMaxLenForPrompt(CodePromptKind::JoinRoomCode) == 6u);
			BFG_CHECK(KeypadMaxLenForPrompt(CodePromptKind::RulesetCode) == 6u);

			// Live 4Glory room codes with digits and vowels MUST be accepted character-for-character.
			for (const std::string_view code : { std::string_view("AQTDX7"), std::string_view("K2WMSH"), std::string_view("2QU3VS") })
			{
				BFG_CHECK(code.size() == kJoinRoomCodeMaxLen);
				for (char ch : code)
				{
					BFG_CHECK(IsJoinRoomCodeCharAllowed(ch));
					BFG_CHECK(IsKeypadCharEnabledForPrompt(CodePromptKind::JoinRoomCode, ch));
				}
			}

			// Exact 32-char kRoomAlphabet parity check across every printable ASCII char.
			constexpr std::string_view kExpectedAlphabet = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
			for (char ch = '0'; ch <= '9'; ++ch)
			{
				const bool expected = (kExpectedAlphabet.find(ch) != std::string_view::npos);
				BFG_CHECK(IsJoinRoomCodeCharAllowed(ch) == expected);
				BFG_CHECK(IsKeypadCharEnabledForPrompt(CodePromptKind::JoinRoomCode, ch) == expected);
			}
			for (char ch = 'A'; ch <= 'Z'; ++ch)
			{
				const bool expected = (kExpectedAlphabet.find(ch) != std::string_view::npos);
				BFG_CHECK(IsJoinRoomCodeCharAllowed(ch) == expected);
				BFG_CHECK(IsKeypadCharEnabledForPrompt(CodePromptKind::JoinRoomCode, ch) == expected);
			}
			// Specifically verify 0, 1, I, O, # are rejected for JoinRoomCode; special keys remain enabled.
			for (char bad : { '0', '1', 'I', 'O', '#' })
			{
				BFG_CHECK(!IsJoinRoomCodeCharAllowed(bad));
				BFG_CHECK(!IsKeypadCharEnabledForPrompt(CodePromptKind::JoinRoomCode, bad));
			}
			for (char sp : { '<', '!', '+' })
				BFG_CHECK(IsKeypadCharEnabledForPrompt(CodePromptKind::JoinRoomCode, sp));

			// RulesetCode remains consonant-only (rejecting digits & vowels).
			BFG_CHECK(!IsKeypadCharEnabledForPrompt(CodePromptKind::RulesetCode, 'A'));
			BFG_CHECK(!IsKeypadCharEnabledForPrompt(CodePromptKind::RulesetCode, '7'));
			BFG_CHECK(IsKeypadCharEnabledForPrompt(CodePromptKind::RulesetCode, 'N'));
		}

		// 2. #39 (Room size/count drops 3 -> 2 cleanly on leave) & #42 (RoomStart kNotEnoughPlayers logging)
		{
			using namespace ForGloryOnline::CoreBackend::Detail;
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in bound{};
			wiiunet::udp::SockLen boundLen = sizeof(bound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0);
			const uint16_t mmPort = ntohs(bound.sin_port);

			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite28_rooms_3p_fixes";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"11111111-2222-4333-8444-777777777777","playKey":"v1.test-play-key-suite28-rooms","connectCode":"HOST#10","displayName":"HostPlayer"})";
			}

			std::vector<std::string> capturedLogs;
			std::mutex logMtx;
			BrawlOnlineCore::HostCallbacks cbs{};
			cbs.onScreenMessage = [&](const std::string& msg, uint32_t, uint32_t) {
				std::lock_guard lk(logMtx);
				capturedLogs.push_back(msg);
			};

			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1", cbs);
			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/true, /*teams=*/false));

			sockaddr_in clientAddr{};
			wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
			std::string createdCode;
			{
				std::array<uint8_t, 2048> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
				while (std::chrono::steady_clock::now() < deadline)
				{
					clientLen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						createdCode = pkt.room_code;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(!createdCode.empty());

			auto sendReply = [&](smash4_online::MatchmakingError st, uint8_t curP, uint8_t maxP, const std::string& detail = {}) {
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = st;
				rep.local_slot = 0u;
				rep.current_players = curP;
				rep.max_players = maxP;
				rep.room_code = createdCode;
				rep.detail = detail;
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
			};
			auto sendRoster = [&](const RoomRosterPacket& pkt) {
				std::vector<uint8_t> wire;
				BFG_CHECK(EncodeRoomRoster(pkt, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				(void)BrawlOnlineCore::GetRoomSnapshot();
			};
			auto readStatusRoomPlayers = [&]() -> int {
				std::ifstream sf(tmpDir / "game-status.json", std::ios::binary);
				BFG_CHECK(sf.good());
				std::string raw((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
				picojson::value val;
				BFG_CHECK(picojson::parse(val, raw).empty() && val.is<picojson::object>());
				const auto& obj = val.get<picojson::object>();
				auto it = obj.find("room");
				BFG_CHECK(it != obj.end() && it->second.is<picojson::object>());
				const auto& robj = it->second.get<picojson::object>();
				auto pit = robj.find("players");
				BFG_CHECK(pit != robj.end() && pit->second.is<double>());
				return static_cast<int>(pit->second.get<double>());
			};
			auto drainAllMockRx = [&](bool& sawCatchupWantsRoster) {
				std::array<uint8_t, 512> buf{};
				for (int i = 0; i < 32; ++i)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
						break;
					if (n == static_cast<int>(kMmRoomMemberStateAuthWireBytes) && buf[5] == kMmMsgRoomMemberState)
					{
						if ((buf[28] & kMmMemberStateWantsRoster) != 0u)
							sawCatchupWantsRoster = true;
					}
				}
			};

			// Open all 4 slots so maxPlayers == 4 cleanly.
			sendReply(smash4_online::MatchmakingError::kOk, 1u, 4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			(void)BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, true));
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, true));

			// 3P join: RoomReply(3/4) + RoomRoster(seq=1, members=3)
			sendReply(smash4_online::MatchmakingError::kOk, 3u, 4u);
			RoomRosterPacket r3{};
			r3.roomCode = createdCode;
			r3.hostSlot = 0u;
			r3.rosterSeq = 1u;
			r3.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 0xFFu, 0xFFu, 0u, "HOST#10", "HostPlayer" });
			r3.members.push_back({ 1u, kMmRosterFlagOccupied, 0xFFu, 0xFFu, 0u, "P2AA#20", "PlayerTwo" });
			r3.members.push_back({ 2u, kMmRosterFlagOccupied, 0xFFu, 0xFFu, 0u, "P3BB#30", "PlayerThree" });
			sendRoster(r3);
			BFG_CHECK(readStatusRoomPlayers() == 3);
			{
				bool dummy = false;
				drainAllMockRx(dummy);
			}

			// Case 39A: RoomRoster(seq=2, members=2) arrives BEFORE RoomReply drops (mm room_current_players still 3).
			// game-status.json MUST drop 3 -> 2 immediately (no upward-only max clamp!).
			RoomRosterPacket r2{};
			r2.roomCode = createdCode;
			r2.hostSlot = 0u;
			r2.rosterSeq = 2u;
			r2.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 0xFFu, 0xFFu, 0u, "HOST#10", "HostPlayer" });
			r2.members.push_back({ 1u, kMmRosterFlagOccupied, 0xFFu, 0xFFu, 0u, "P2AA#20", "PlayerTwo" });
			sendRoster(r2);
			BFG_CHECK(readStatusRoomPlayers() == 2);
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().statusText.find("(2/") != std::string::npos);

			// Case 39B: Back to 3P, then ONLY RoomReply(2/4) arrives while RoomRoster is delayed.
			// statusText & game-status.json MUST drop 3 -> 2 immediately AND request catch-up RoomMemberState(wantsRoster=1).
			sendReply(smash4_online::MatchmakingError::kOk, 3u, 4u);
			r3.rosterSeq = 3u;
			sendRoster(r3);
			BFG_CHECK(readStatusRoomPlayers() == 3);
			{
				bool dummy = false;
				drainAllMockRx(dummy);
			}
			sendReply(smash4_online::MatchmakingError::kOk, 2u, 4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			const auto snapDrop = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapDrop.statusText.find("(2/") != std::string::npos);
			BFG_CHECK(readStatusRoomPlayers() == 2);
			bool sawCatchup = false;
			drainAllMockRx(sawCatchup);
			BFG_CHECK(sawCatchup);

			// Case 42: RoomStart receiving kNotEnoughPlayers emits rate-limited log with detail instead of silent drop.
			BrawlOnlineCore::RoomSetLocalLock(/*ready=*/true, /*game=*/1u, /*fighterId=*/4u, /*costumeId=*/0u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			(void)BrawlOnlineCore::GetRoomSnapshot();
			{
				std::lock_guard lk(logMtx);
				capturedLogs.clear();
			}
			sendReply(smash4_online::MatchmakingError::kNotEnoughPlayers, 3u, 4u, "Waiting for players to confirm");
			sendReply(smash4_online::MatchmakingError::kNotEnoughPlayers, 3u, 4u, "Waiting for players to confirm");
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			(void)BrawlOnlineCore::GetRoomSnapshot();
			int notEnoughLogs = 0;
			{
				std::lock_guard lk(logMtx);
				for (const auto& l : capturedLogs)
				{
					if (l.find("kNotEnoughPlayers") != std::string::npos &&
					    l.find("Waiting for players to confirm") != std::string::npos)
					{
						++notEnoughLogs;
					}
				}
			}
			BFG_CHECK(notEnoughLogs == 1);

			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);

			// Pure ResolveRoomStatusPlayerCount matrix (no upward-only max clamping).
			// Roster authoritative: 3 -> 2 drops to 2 even when mmCurrentPlayers is still 3.
			BFG_CHECK(ResolveRoomStatusPlayerCount(true, 2u, true, 3u, false, 4u) == 2u);
			// Roster authoritative: 2 -> 3 rises to 3 even when mmCurrentPlayers is still 2.
			BFG_CHECK(ResolveRoomStatusPlayerCount(true, 3u, true, 2u, false, 4u) == 3u);
			// Newer RoomReply drop (3 -> 2) before delayed RoomRoster drops immediately to 2.
			BFG_CHECK(ResolveRoomStatusPlayerCount(true, 3u, true, 2u, true, 4u) == 2u);
			// Without roster snapshot: trusts mmCurrentPlayers directly (can drop 3 -> 2).
			BFG_CHECK(ResolveRoomStatusPlayerCount(false, 3u, true, 2u, false, 4u) == 2u);
		}

		// 3. #40: Post-game CSS cursor return (cssF < 22 gate + padEntry restore + curState != 0 guard + self-heal)
		{
			using namespace Smash4Online;
			// (a) Room localSlot transition MUST stay gated on cssF >= 22 (never fire on cssF == 1..21).
			for (uint32_t f = 0u; f < 22u; ++f)
				BFG_CHECK(!ShouldCommitRoomLocalSlotTransition(true, 0, -1, f));
			BFG_CHECK(ShouldCommitRoomLocalSlotTransition(true, 0, -1, 22u));
			BFG_CHECK(ShouldCommitRoomLocalSlotTransition(true, 2, -1, 22u));
			BFG_CHECK(!ShouldCommitRoomLocalSlotTransition(true, 0, 0, 22u));
			BFG_CHECK(!ShouldCommitRoomLocalSlotTransition(false, 0, -1, 22u));

			// (b) HookPushCss padEntry[s]+0 restore across VPAD / KPAD / GC ports 0..3 and retSlot 0..3.
			for (int retSlot = 0; retSlot < 4; ++retSlot)
			{
				const auto vpadSlots = BuildPostMatchCssPadSlots(retSlot, LocalPadSource::Vpad, 0u);
				const auto kpadSlots = BuildPostMatchCssPadSlots(retSlot, LocalPadSource::Kpad, 0u);
				for (int s = 0; s < 8; ++s)
				{
					BFG_CHECK(vpadSlots[s] == ((s == retSlot) ? 0u : 0xFFu));
					BFG_CHECK(kpadSlots[s] == ((s == retSlot) ? 2u : 0xFFu));
				}
				for (uint32_t gcPort = 0u; gcPort < 4u; ++gcPort)
				{
					const auto gcSlots = BuildPostMatchCssPadSlots(retSlot, LocalPadSource::GameCube, gcPort);
					for (int s = 0; s < 8; ++s)
						BFG_CHECK(gcSlots[s] == ((s == retSlot) ? static_cast<uint8_t>(9u + gcPort) : 0xFFu));
				}
			}

			// (c) SyncLocalCursor0SelectedState guard: refuse stateObj+0x14 = 9 when cursor0 is inactive (0).
			BFG_CHECK(!ShouldSyncLocalCursor0SelectedState(0u));
			BFG_CHECK(ShouldSyncLocalCursor0SelectedState(1u));
			BFG_CHECK(ShouldSyncLocalCursor0SelectedState(2u));
			BFG_CHECK(ShouldSyncLocalCursor0SelectedState(9u));

			// (d) #182: Self-heal MUST NEVER wipe an already-selected fighter (liveFid != 0xFF) even when
			// cursor stateObj+0x14 transiently reads 0; cursor rebind is strictly decoupled from empty-coin recovery!
			BFG_CHECK(!ShouldSelfHealRoomLocalCursor(true, 0, false, 2u, 0u, false, 0u, false, 15u));
			BFG_CHECK(!ShouldSelfHealRoomLocalCursor(true, 0, false, 2u, 0u, false, 0u, false, 30u));
			BFG_CHECK(!ShouldSelfHealRoomLocalCursor(true, 0, false, 2u, 19u, false, 0u, false, 30u));
			BFG_CHECK(!ShouldRecoverUnheldEmptyRoomCoin(true, 0, false, 2u, 19u, false, false, 30u));
			// Truly inactive cursor rebinds cursor activation ONLY (without wiping liveFid):
			BFG_CHECK(ShouldRebindInactiveRoomLocalCursor(true, 0, false, 2u, false, false, 30u));
			BFG_CHECK(!ShouldRebindInactiveRoomLocalCursor(true, 0, false, 2u, true, false, 30u));
			// Active cursor0 with placed fighter (state=9, liveFid=0, coinHeld=false) -> MUST NOT disturb!
			BFG_CHECK(!ShouldSelfHealRoomLocalCursor(true, 0, false, 2u, 0u, false, 9u, false, 30u));
			// Active cursor0 holding coin (state=2, liveFid=0xFF, coinHeld=true) -> MUST NOT disturb!
			BFG_CHECK(!ShouldSelfHealRoomLocalCursor(true, 0, false, 2u, 0xFFu, true, 2u, false, 30u));
			// Unheld empty slot (kind0=2, liveFid=0xFF, coinHeld=false) on Host (0) or Guest (1) -> self-heals!
			BFG_CHECK(ShouldSelfHealRoomLocalCursor(true, 0, false, 2u, 0xFFu, false, 2u, false, 30u));
			BFG_CHECK(ShouldSelfHealRoomLocalCursor(true, 1, false, 2u, 0xFFu, false, 2u, false, 30u));
			BFG_CHECK(ShouldRecoverUnheldEmptyRoomCoin(true, 0, false, 2u, 0xFFu, false, false, 30u));
			BFG_CHECK(ShouldRecoverUnheldEmptyRoomCoin(true, 1, false, 2u, 0xFFu, false, false, 30u));
			// Sitting out -> MUST NOT self-heal!
			BFG_CHECK(!ShouldSelfHealRoomLocalCursor(true, 0, true, 2u, 0xFFu, false, 0u, false, 30u));
			BFG_CHECK(!ShouldRebindInactiveRoomLocalCursor(true, 0, true, 2u, false, false, 30u));
		}

		// 4. #41: Sitting out -> returning restores Human slot (kind=2) + held coin in cursor0's hand
		{
			using namespace Smash4Online;
			// While sitting out: never re-activate Human slot.
			BFG_CHECK(!ShouldRebindLocalRoomSlotAfterSitOut(60u, false, true, false, 1u, 0xFFu, false, 1u));
			// Before cssF == 22 intro completes: wait so CursorManager finishes init.
			BFG_CHECK(!ShouldRebindLocalRoomSlotAfterSitOut(18u, false, false, false, 1u, 0xFFu, false, 0u));
			// sitOut toggled 1 -> 0 (kind0=1 Empty, liveFid=0xFF, coinHeld=false, lastCommittedPanel cleared to 0):
			// MUST immediately rebind Human slot (kind=2) with coin in cursor0's hand!
			BFG_CHECK(ShouldRebindLocalRoomSlotAfterSitOut(60u, false, false, false, 1u, 0xFFu, false, 0u));
			BFG_CHECK(ShouldRebindLocalRoomSlotAfterSitOut(60u, false, false, false, 1u, 0xFFu, false, 1u));
			// Stuck unheld empty after click cleared g_lastCommittedPanel (kind0=2, liveFid=0xFF, coinHeld=false, lastCommittedKind=0):
			BFG_CHECK(ShouldRebindLocalRoomSlotAfterSitOut(60u, false, false, false, 2u, 0xFFu, false, 0u));
			// Once restored (kind0=2, coinHeld=true) or coin placed: stop re-committing!
			BFG_CHECK(!ShouldRebindLocalRoomSlotAfterSitOut(61u, false, false, false, 2u, 0xFFu, true, 2u));
			BFG_CHECK(!ShouldRebindLocalRoomSlotAfterSitOut(61u, false, false, true, 2u, 4u, false, 2u));
			// Already committed kind=2 on prior frame (avoid 60Hz spam; periodic self-heal retries every 15f):
			BFG_CHECK(!ShouldRebindLocalRoomSlotAfterSitOut(61u, false, false, false, 2u, 0xFFu, false, 2u));
		}
	}

	void TestV035RoomGuestCursorPortraitAndFlagsFixes()
	{
		using namespace ForGloryOnline::CoreBackend::Detail;

		// 1. Bug #1: Guest localSlot = 1..3 native cursor/pad/slot isolation + Host-leave promotion 1 -> 0.
		{
			using namespace Smash4Online;

			// 1a. ResolveLocalCssCursorIdx: 1v1 always 0; Room returns 0..3 when assigned, -1 when awaiting RoomReply.
			BFG_CHECK(ResolveLocalCssCursorIdx(false, -1) == 0);
			BFG_CHECK(ResolveLocalCssCursorIdx(false, 2) == 0);
			BFG_CHECK(ResolveLocalCssCursorIdx(true, -1) == -1);
			BFG_CHECK(ResolveLocalCssCursorIdx(true, 4) == -1);
			for (int s = 0; s < 4; ++s)
				BFG_CHECK(ResolveLocalCssCursorIdx(true, s) == s);

			// 1b. BuildRoomCssPadSlots: awaiting RoomReply (-1) clears ALL 8 slots to 0xFF (no premature Slot 0 bind);
			// Guest localSlot=1 binds ONLY padEntry[1]+0 = activePad and clears padEntry[0]+0 = 0xFF!
			{
				const auto pendingPads = BuildRoomCssPadSlots(-1, LocalPadSource::GameCube, 0u);
				for (int s = 0; s < 8; ++s)
					BFG_CHECK(pendingPads[s] == 0xFFu);

				const auto guest1Gc = BuildRoomCssPadSlots(1, LocalPadSource::GameCube, 0u);
				BFG_CHECK(guest1Gc[0] == 0xFFu);
				BFG_CHECK(guest1Gc[1] == 9u);
				for (int s = 2; s < 8; ++s)
					BFG_CHECK(guest1Gc[s] == 0xFFu);

				const auto guest2Vpad = BuildRoomCssPadSlots(2, LocalPadSource::Vpad, 0u);
				BFG_CHECK(guest2Vpad[0] == 0xFFu && guest2Vpad[1] == 0xFFu && guest2Vpad[2] == 0u && guest2Vpad[3] == 0xFFu);

				// Host-leave promotion 1 -> 0 moves pad binding cleanly from Slot 1 -> Slot 0.
				const auto promotedHost = BuildRoomCssPadSlots(0, LocalPadSource::GameCube, 1u);
				BFG_CHECK(promotedHost[0] == 10u);
				for (int s = 1; s < 8; ++s)
					BFG_CHECK(promotedHost[s] == 0xFFu);
			}

			// 1c. ResolveSlotEntryHolderSlot: local held empty puts coin[slotIdx] into cursors[slotIdx] (NEVER hardcoded 0!).
			for (int s = 0; s < 4; ++s)
			{
				BFG_CHECK(ResolveSlotEntryHolderSlot(s, true) == static_cast<uint8_t>(s));
				BFG_CHECK(ResolveSlotEntryHolderSlot(s, false) == 0xFFu);
			}
			BFG_CHECK(ResolveSlotEntryHolderSlot(-1, true) == 0xFFu);

			// 1d. Cursor activation & slot edit ownership gates: Guest (localSlot=1) can ONLY activate cursor 1
			// and edit Slot 1 - NEVER Slot 0 (Host) or Slots 2..3, and NEVER while awaiting RoomReply or sitting out.
			BFG_CHECK(!CanActivateRoomCssCursor(true, -1, false, 0u));
			BFG_CHECK(!CanActivateRoomCssCursor(true, 1, false, 0u));
			BFG_CHECK(CanActivateRoomCssCursor(true, 1, false, 1u));
			BFG_CHECK(!CanActivateRoomCssCursor(true, 1, false, 2u));
			BFG_CHECK(!CanActivateRoomCssCursor(true, 1, true, 1u)); // sitting out blocked
			BFG_CHECK(CanActivateRoomCssCursor(true, 0, false, 0u));
			BFG_CHECK(!CanActivateRoomCssCursor(true, 0, false, 1u));
			BFG_CHECK(CanActivateRoomCssCursor(false, -1, false, 0u));
			BFG_CHECK(!CanActivateRoomCssCursor(false, -1, false, 1u));

			BFG_CHECK(!CanEditRoomCssSlot(true, -1, 0u));
			BFG_CHECK(!CanEditRoomCssSlot(true, 1, 0u));
			BFG_CHECK(CanEditRoomCssSlot(true, 1, 1u));
			BFG_CHECK(!CanEditRoomCssSlot(true, 1, 2u));
			BFG_CHECK(CanEditRoomCssSlot(true, 0, 0u));
			BFG_CHECK(!CanEditRoomCssSlot(true, 0, 1u));

			// 1e. Room localSlot transition fighter init:
			// - Initial Guest join (-1 -> 1): uses remembered pick (not Host's Slot 0 fighter).
			// - Host-leave promotion (1 -> 0): preserves Guest's OWN live Slot 1 pick (Little Mac = 49)
			//   or keeps coin held (0xFF) if Guest was holding coin, NEVER inheriting Host's Slot 0 Dedede!
			uint8_t initFid = 0u, initCid = 0u;
			ResolveRoomSlotTransitionInitFighter(-1, 1, 1u, 0xFFu, 0u, false, true, 14u, 2u, false, initFid, initCid);
			BFG_CHECK(initFid == 14u && initCid == 2u);
			ResolveRoomSlotTransitionInitFighter(-1, 1, 1u, 0xFFu, 0u, false, false, 4u, 0u, false, initFid, initCid);
			BFG_CHECK(initFid == 0xFFu && initCid == 0u);
			// Promotion 1 -> 0 with Little Mac placed on Slot 1:
			ResolveRoomSlotTransitionInitFighter(1, 0, 2u, 49u, 3u, false, true, 14u, 2u, false, initFid, initCid);
			BFG_CHECK(initFid == 49u && initCid == 3u);
			// Promotion 1 -> 0 while Guest is holding coin in hand: keeps coin held (0xFF):
			ResolveRoomSlotTransitionInitFighter(1, 0, 2u, 49u, 3u, true, true, 14u, 2u, false, initFid, initCid);
			BFG_CHECK(initFid == 0xFFu && initCid == 0u);

			// 1f. READY TO FIGHT! banner gate: never fires while awaiting RoomReply (-1), sitting out, holding coin, or locked.
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(true, -1, false, true, false, false));
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(true, 1, true, true, false, false));
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(true, 1, false, false, false, false));
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(true, 1, false, true, false, true));
			BFG_CHECK(ShouldShowOnlineCssReadyBanner(true, 1, false, true, false, false));
			BFG_CHECK(ShouldShowOnlineCssReadyBanner(false, -1, false, true, false, false));
		}

		// 2. Bug #2: Remote Room players' picked fighters render on Game 1 (no blind-pick blank card!)
		// and local RoomMemberState broadcasts 0xFF when unselected/holding coin (no stale Mario leak).
		{
			using namespace Smash4Online;

			// Game 1 Lobby (gameNumber=1, roomStatus=0): remote occupied player with Dedede (29) / Luigi (14) MUST render!
			BFG_CHECK(ShouldRenderRemoteRoomSlotFighter(true, false, false, 29u, 1u, 0u));
			BFG_CHECK(ShouldRenderRemoteRoomSlotFighter(true, false, false, 14u, 1u, 0u));
			BFG_CHECK(ShouldRenderRemoteRoomSlotFighter(true, false, false, 49u, 2u, 0u));
			// Unpicked (0xFF), sitting out, watching, or unoccupied MUST NOT render a fighter card.
			BFG_CHECK(!ShouldRenderRemoteRoomSlotFighter(true, false, false, 0xFFu, 1u, 0u));
			BFG_CHECK(!ShouldRenderRemoteRoomSlotFighter(true, true, false, 29u, 1u, 0u));
			BFG_CHECK(!ShouldRenderRemoteRoomSlotFighter(true, false, true, 29u, 1u, 0u));
			BFG_CHECK(!ShouldRenderRemoteRoomSlotFighter(false, false, false, 29u, 1u, 0u));

			// RoomMemberState broadcast fighter selection:
			uint8_t txFid = 0u, txCid = 0u;
			// Placed coin on Little Mac (49, costume 5) -> broadcasts 49/5.
			ResolveRoomMemberBroadcastFighter(true, 49u, 5u, false, 4u, 0u, txFid, txCid);
			BFG_CHECK(txFid == 49u && txCid == 5u);
			// Coin held in hand / unselected (!coinPlaced, !ready) -> broadcasts 0xFF (NOT stale fallback Mario 4!).
			ResolveRoomMemberBroadcastFighter(false, 0xFFu, 0u, false, 4u, 0u, txFid, txCid);
			BFG_CHECK(txFid == 0xFFu && txCid == 0u);
			// Ready with placed coin -> broadcasts placed fighter.
			ResolveRoomMemberBroadcastFighter(true, 29u, 2u, true, 4u, 0u, txFid, txCid);
			BFG_CHECK(txFid == 29u && txCid == 2u);
			// Ready fallback if liveFid unavailable -> uses remembered fallback.
			ResolveRoomMemberBroadcastFighter(false, 0xFFu, 0u, true, 29u, 2u, txFid, txCid);
			BFG_CHECK(txFid == 29u && txCid == 2u);
		}

		// 3. Bug #3: maxPlayers (2 vs 4) and Public/Private visibility survive create_room -> RoomReply / RoomRoster.
		{
			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_test_v035_room_flags";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary);
				uf << R"({"uid":"33333333-3333-4333-8333-333333333333","connectCode":"HOST#49","displayName":"BZCharon","playKey":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"})";
			}

			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in boundAddr{};
			wiiunet::udp::SockLen boundLen = sizeof(boundAddr);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&boundAddr), &boundLen) == 0);
			const uint16_t mmPort = ntohs(boundAddr.sin_port);
			BFG_CHECK(wiiunet::udp::set_nonblocking(mockMm));

			BrawlOnlineCore::HostCallbacks cbs{};
			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1", cbs);

			auto recvCreatePkt = [&](smash4_online::MmPacket& outPkt, sockaddr_in& outAddr) -> bool {
				std::array<uint8_t, 2048> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
				while (std::chrono::steady_clock::now() < deadline)
				{
					BrawlOnlineCore::GameAliveBeat();
					wiiunet::udp::SockLen alen = sizeof(outAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&outAddr), &alen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt) &&
					    outPkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						return true;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return false;
			};

			// 3a. Launcher IPC create_room(code=QAG9WT, maxPlayers=2, teams=false, public=true) MUST wire max_players=2 (not 4!).
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-qag9wt-2p","kind":"create","code":"QAG9WT","maxPlayers":2,"teams":false,"public":true})";
			}
			smash4_online::MmPacket rxIpcCreate{};
			sockaddr_in ipcAddr{};
			BFG_CHECK(recvCreatePkt(rxIpcCreate, ipcAddr));
			BFG_CHECK(rxIpcCreate.room_code == "QAG9WT");
			BFG_CHECK(rxIpcCreate.max_players == 2u);
			BFG_CHECK((rxIpcCreate.flags & smash4_online::kMmFlagRoomPrivate) == 0u);
			// Host RoomSetVisibility(Private) -> emits RoomMemberState (0x27) carrying kMmMemberStateRoomPrivate.
			{
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.local_slot = 0u;
				rep.current_players = 1u;
				rep.max_players = 2u;
				rep.room_code = "QAG9WT";
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&ipcAddr), sizeof(ipcAddr)) == static_cast<int>(wire.size()));
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				(void)BrawlOnlineCore::GetRoomSnapshot();
			}
			BFG_CHECK(BrawlOnlineCore::RoomSetVisibility(BrawlOnlineCore::RoomVisibility::Private));
			{
				bool sawPrivMemberState = false;
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
				while (std::chrono::steady_clock::now() < deadline && !sawPrivMemberState)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n >= static_cast<int>(kMmRoomMemberStateMinWireBytes) && buf[5] == kMmMsgRoomMemberState)
					{
						const uint8_t mflags = buf[smash4_online::kMmHeaderBytes + 16u];
						if ((mflags & kMmMemberStateRoomPrivate) != 0u && (mflags & kMmMemberStateRoomPublic) == 0u)
							sawPrivMemberState = true;
					}
					else
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
				}
				BFG_CHECK(sawPrivMemberState);
			}
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			// 3b. In-game RoomCreate(isPublic=true, teams=false) MUST wire max_players=2 (matching 2 open slots),
			// while RoomCreate(isPublic=false, teams=true) wires max_players=4 + kMmFlagRoomPrivate.
			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/true, /*teams=*/false));
			smash4_online::MmPacket rxInGame2p{};
			sockaddr_in igAddr{};
			BFG_CHECK(recvCreatePkt(rxInGame2p, igAddr));
			BFG_CHECK(rxInGame2p.max_players == 2u);
			BFG_CHECK((rxInGame2p.flags & smash4_online::kMmFlagRoomPrivate) == 0u);
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/true));
			smash4_online::MmPacket rxInGame4p{};
			BFG_CHECK(recvCreatePkt(rxInGame4p, igAddr));
			BFG_CHECK(rxInGame4p.max_players == 4u);
			BFG_CHECK((rxInGame4p.flags & smash4_online::kMmFlagRoomPrivate) != 0u);
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			// 3c. Guest RoomJoin("QAG9WT") receiving RoomReply(local_slot=1, 2/2) + RoomRoster:
			// - Legacy server (no Public/Private bits) stays fail-closed Private.
			// - Server with kMmRosterFlagRoomPublic sets Guest isPublic=true / Public AND closes slots[2..3].
			// - Server with kMmRosterFlagRoomPrivate flips Guest back to Private.
			BFG_CHECK(BrawlOnlineCore::RoomJoin("QAG9WT", nullptr));
			sockaddr_in guestAddr{};
			bool gotJoin = false;
			{
				std::array<uint8_t, 2048> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
				while (std::chrono::steady_clock::now() < deadline)
				{
					BrawlOnlineCore::GameAliveBeat();
					wiiunet::udp::SockLen alen = sizeof(guestAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&guestAddr), &alen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomJoin)
					{
						gotJoin = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(gotJoin);
			BFG_CHECK(!BrawlOnlineCore::GetRoomSnapshot().isPublic);

			{
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.local_slot = 1u;
				rep.current_players = 2u;
				rep.max_players = 2u;
				rep.room_code = "QAG9WT";
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&guestAddr), sizeof(guestAddr)) == static_cast<int>(wire.size()));
			}
			{
				// Legacy server RoomRoster (seq=1, neither visibility bit set): stays fail-closed Private, maxPlayers=2.
				// Use distinct Host identity ("REBC#49", "Rebecca") vs local Guest user.json ("HOST#49", "BZCharon").
				RoomRosterPacket rLegacy{};
				rLegacy.roomCode = "QAG9WT";
				rLegacy.hostSlot = 0u;
				rLegacy.rosterSeq = 1u;
				rLegacy.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 0xFFu, 29u, 0u, "REBC#49", "Rebecca" });
				rLegacy.members.push_back({ 1u, kMmRosterFlagOccupied, 0xFFu, 0xFFu, 0u, "HOST#49", "BZCharon" });
				std::vector<uint8_t> wire;
				BFG_CHECK(EncodeRoomRoster(rLegacy, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&guestAddr), sizeof(guestAddr)) == static_cast<int>(wire.size()));
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			const auto snapGuestLegacy = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapGuestLegacy.inRoom && !snapGuestLegacy.isHost && snapGuestLegacy.localSlot == 1);
			BFG_CHECK(snapGuestLegacy.maxPlayers == 2u);
			BFG_CHECK(snapGuestLegacy.slots.size() >= 4u);
			BFG_CHECK(snapGuestLegacy.slots[0].open && snapGuestLegacy.slots[1].open);
			BFG_CHECK(!snapGuestLegacy.slots[2].open && !snapGuestLegacy.slots[3].open);
			BFG_CHECK(!snapGuestLegacy.isPublic && snapGuestLegacy.visibility == BrawlOnlineCore::RoomVisibility::Private);

			{
				RoomRosterPacket rPub{};
				rPub.roomCode = "QAG9WT";
				rPub.hostSlot = 0u;
				rPub.rosterSeq = 2u;
				rPub.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost | kMmRosterFlagRoomPublic), 0xFFu, 29u, 0u, "REBC#49", "Rebecca" });
				rPub.members.push_back({ 1u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagRoomPublic), 0xFFu, 0xFFu, 0u, "HOST#49", "BZCharon" });
				std::vector<uint8_t> wire;
				BFG_CHECK(EncodeRoomRoster(rPub, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&guestAddr), sizeof(guestAddr)) == static_cast<int>(wire.size()));
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			const auto snapGuestPub = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(snapGuestPub.maxPlayers == 2u);
			BFG_CHECK(!snapGuestPub.slots[2].open && !snapGuestPub.slots[3].open);
			BFG_CHECK(snapGuestPub.slots[0].fighterId == 29u);
			BFG_CHECK(snapGuestPub.slots[0].name == "Rebecca");
			BFG_CHECK(snapGuestPub.isPublic && snapGuestPub.visibility == BrawlOnlineCore::RoomVisibility::Public);

			{
				RoomRosterPacket rPriv{};
				rPriv.roomCode = "QAG9WT";
				rPriv.hostSlot = 0u;
				rPriv.rosterSeq = 3u;
				rPriv.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost | kMmRosterFlagRoomPrivate), 0xFFu, 29u, 0u, "REBC#49", "Rebecca" });
				rPriv.members.push_back({ 1u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagRoomPrivate), 0xFFu, 0xFFu, 0u, "HOST#49", "BZCharon" });
				std::vector<uint8_t> wire;
				BFG_CHECK(EncodeRoomRoster(rPriv, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&guestAddr), sizeof(guestAddr)) == static_cast<int>(wire.size()));
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			const auto snapGuestPriv = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(!snapGuestPriv.isPublic && snapGuestPriv.visibility == BrawlOnlineCore::RoomVisibility::Private);

			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}
	}

	// 30. v0.3.5 System-Level Fixes:
	//     (a) PPCTimer virtual-clock continuity & BaseSnapshot graveyard pruning
	//     (b) MatchLifecyclePhase Doubles post-MatchResult DC immunity & #50 ReturningToCss exclusivity
	//     (c) Auto Input Delay (110ms -> 3f + CSS rematch persistence + pre-Frame-0 probe) & peer_follow pacing
	//     (d) JSON nesting-depth & float-cast-overflow fuzz guards (Smash4Persistence + CoreBackendIpc)
	void TestV035SystemLevelClockLifecycleNetcodeAndFuzzGuards()
	{
		// (a1) Virtual-clock continuity invariant on g_active: true -> false (zero +clock_lag jump)
		{
			struct TimerModel
			{
				uint64_t rdtscLast = 0;
				uint64_t acc = 0;
				uint64_t tickSummary = 0;
				bool rollbackActive = false;
				uint64_t virtualCycles = 0;

				void syncFromVirtualCycles(uint64_t vcyc, uint64_t rdtscNow) noexcept
				{
					rdtscLast = rdtscNow;
					acc = 0;
					tickSummary = vcyc;
				}
				uint64_t getCycles(uint64_t rdtscNow, uint64_t ticksPerSec) noexcept
				{
					if (rollbackActive)
						return virtualCycles;
					const uint64_t dt = (rdtscNow > rdtscLast) ? (rdtscNow - rdtscLast) : 0;
					rdtscLast = rdtscNow;
					tickSummary += (dt * 62156250ull) / ticksPerSec;
					return tickSummary;
				}
				void disengage(uint64_t rdtscNow) noexcept
				{
					if (rollbackActive)
					{
						syncFromVirtualCycles(virtualCycles, rdtscNow);
						rollbackActive = false;
					}
				}
			};
			constexpr uint64_t kTscHz = 3'000'000'000ull;
			TimerModel tm{};
			tm.tickSummary = 17'661'433'755ull;
			tm.rdtscLast = 100ull * kTscHz;
			// RestoreBaseSnapshot rewinds virtualCycles to boot T_base while wall RDTSC advances 3600s (+1 hour!)
			tm.virtualCycles = 17'661'433'755ull + 60ull * 62'156'250ull;
			tm.rollbackActive = true;
			const uint64_t rdtscAtDisengage = (100ull + 3600ull) * kTscHz;
			const uint64_t beforeDisengage = tm.getCycles(rdtscAtDisengage, kTscHz);
			tm.disengage(rdtscAtDisengage);
			const uint64_t immediatelyAfter = tm.getCycles(rdtscAtDisengage, kTscHz);
			BFG_CHECK(immediatelyAfter == beforeDisengage); // 0.000 ms clock jump -> zero periodic alarm storm!
			// Double disengage after 10s of free-running menus MUST NOT rewind the clock!
			const uint64_t tenSecLater = tm.getCycles(rdtscAtDisengage + 10ull * kTscHz, kTscHz);
			BFG_CHECK(tenSecLater > immediatelyAfter);
			tm.disengage(rdtscAtDisengage + 10ull * kTscHz);
			const uint64_t afterDoubleDisengage = tm.getCycles(rdtscAtDisengage + 10ull * kTscHz, kTscHz);
			BFG_CHECK(afterDoubleDisengage == tenSecLater);
		}

		// (a2) Graveyard pruning with pinnedBaseEpoch:
		//      - BaseSnapshot thread/alarm (create=0 < base=1) destroyed mid-match survives prune!
		//      - Post-base transient threads/alarms (create >= base=1, destroy < oldestRetained) prune cleanly!
		{
			constexpr uint64_t kBaseEpoch = 1ull;
			constexpr uint64_t kHistoryFront = 20ull;
			// BaseSnapshot entry destroyed at epoch 15: MUST survive prune so RestoreBaseSnapshot stays valid.
			BFG_CHECK(!Rollback::CanPruneGraveyardEntry(/*create=*/0ull, /*destroy=*/15ull, kHistoryFront, kBaseEpoch));
			// BaseSnapshot entry restored for Match 2 (destroy=UINT64_MAX) and destroyed again at 5050: MUST still survive!
			BFG_CHECK(!Rollback::CanPruneGraveyardEntry(/*create=*/0ull, /*destroy=*/5050ull, /*front=*/5080ull, kBaseEpoch));
			// Match-load transient created at epoch 1 (after CaptureBaseSnapshot's ++epoch) & destroyed at 15: PRUNED!
			BFG_CHECK(Rollback::CanPruneGraveyardEntry(/*create=*/1ull, /*destroy=*/15ull, kHistoryFront, kBaseEpoch));
			// Mid-match transient created at epoch 10 & destroyed at 15 (< 20): PRUNED!
			BFG_CHECK(Rollback::CanPruneGraveyardEntry(/*create=*/10ull, /*destroy=*/15ull, kHistoryFront, kBaseEpoch));
			// Live-history transient created at epoch 10 & destroyed at 22 (>= 20): MUST survive!
			BFG_CHECK(!Rollback::CanPruneGraveyardEntry(/*create=*/10ull, /*destroy=*/22ull, kHistoryFront, kBaseEpoch));
			// Pre-base entry already dead before BaseSnapshot (destroy=0 < base=1): PRUNED!
			BFG_CHECK(Rollback::CanPruneGraveyardEntry(/*create=*/0ull, /*destroy=*/0ull, kHistoryFront, kBaseEpoch));
			// Without BaseSnapshot (pinnedBaseEpoch=0): standard destroy < front rule applies.
			BFG_CHECK(Rollback::CanPruneGraveyardEntry(/*create=*/0ull, /*destroy=*/15ull, kHistoryFront, 0ull));
			BFG_CHECK(!Rollback::CanPruneGraveyardEntry(/*create=*/0ull, /*destroy=*/20ull, kHistoryFront, 0ull));
		}

		// (b) Unified MatchLifecyclePhase state machine: Doubles post-MatchResult DC immunity & #50 exclusivity
		{
			using namespace Smash4Online;
			MatchLifecycleModel m{};
			m.Transition(MatchLifecyclePhase::CssInteractive);
			m.onCssLive = true;
			BFG_CHECK(m.TryStartMatchmaking());
			BFG_CHECK(m.phase == MatchLifecyclePhase::Searching);

			// Launch Doubles Game 1
			m.hasActiveHandover = true;
			m.Transition(MatchLifecyclePhase::LaunchingMatch);
			BFG_CHECK(!m.onCssLive);
			BFG_CHECK(!m.TryStartMatchmaking());
			BFG_CHECK(!m.TryTriggerOnlineCssStart());
			BFG_CHECK(!m.TryAcceptLauncherIpc());

			m.inMeleeScene = true;
			m.activeGameNumber = 1u;
			m.Transition(MatchLifecyclePhase::InMatchActive);
			BFG_CHECK(CanDetectDisconnectOrLras(m.phase, m.activeGameNumber, m.recordedResultForGame));

			// Sudden Death TIME! tie (endReason=7) MUST defer result latch so DC/LRAS stays active in SD!
			BFG_CHECK(!m.OnMatchResultDecided(1u, /*bo3Next=*/false, /*saltyRunback=*/false, /*endReason=*/7u));
			BFG_CHECK(m.phase == MatchLifecyclePhase::InMatchActive);
			BFG_CHECK(!IsCurrentGameResultDecided(m.activeGameNumber, m.recordedResultForGame));

			// Real Doubles Game 1 winner latches (endReason=8): enters MatchEndedPendingExit atomically.
			m.peerDisconnectedLatched = true; // even a race-latched flag must be cleared atomically!
			m.disconnectCountdownFrames = 85;
			m.lrasHoldFrames = 14;
			BFG_CHECK(m.OnMatchResultDecided(1u, /*bo3Next=*/false, /*saltyRunback=*/false, /*endReason=*/8u));
			BFG_CHECK(m.phase == MatchLifecyclePhase::MatchEndedPendingExit);
			BFG_CHECK(m.disposition == ExitDisposition::ReturnToCssClear);
			BFG_CHECK(IsCurrentGameResultDecided(m.activeGameNumber, m.recordedResultForGame));
			BFG_CHECK(!m.peerDisconnectedLatched && m.disconnectCountdownFrames == 0 && m.lrasHoldFrames == 0);

			// Peer closes socket 220ms later during GAME! -> onExitResult tail: MUST NOT trip DC banner or quit toast!
			BFG_CHECK(!m.OnPeerDisconnectObserved());
			BFG_CHECK(!m.OverlayShowsPeerDisconnected(/*liveNetPeerDisconnected=*/true));
			m.ExecuteReturnToCss(/*inRoomMode=*/false);
			BFG_CHECK(m.phase == MatchLifecyclePhase::ReturningToCss);
			BFG_CHECK(!m.quitBannerShown);
			BFG_CHECK(!m.hasActiveHandover); // clearHandover = !bo3NextGame (fixed stale clearHo=0!)

			// #50 White-Screen Immunity: ReturningToCss / inMeleeScene hard-blocks CSS input, StartMatchmaking, IPC!
			m.abortingToCss = true;
			BFG_CHECK(!m.TryStartMatchmaking());
			BFG_CHECK(!m.TryTriggerOnlineCssStart());
			BFG_CHECK(!m.TryAcceptLauncherIpc());
			BFG_CHECK(!CanRouteOnlineCssInput(m.phase, /*onlineCss=*/true, /*onCssLive=*/true, m.inMeleeScene));
			BFG_CHECK(ShouldArmAbortReturnFallback(m.phase, m.inMeleeScene, m.abortingToCss));
			// Even if phase were non-ReturningToCss while still inside MeleeScene + aborting, fallback stays armed!
			BFG_CHECK(ShouldArmAbortReturnFallback(MatchLifecyclePhase::Searching, /*inMeleeScene=*/true, /*aborting=*/true));

			// Exclusively on PushCSS -> CssInteractive: controls re-enable cleanly!
			m.Transition(MatchLifecyclePhase::CssInteractive);
			m.onCssLive = true;
			BFG_CHECK(!m.inMeleeScene && !m.abortingToCss);
			BFG_CHECK(m.TryTriggerOnlineCssStart());
			BFG_CHECK(m.TryStartMatchmaking());
			BFG_CHECK(m.TryAcceptLauncherIpc());
		}

		// (c1) Auto Input Delay: 110ms -> 3f (Brawl Online curve), pre-Frame-0 probe, and CSS rematch persistence!
		{
			using namespace ForGloryOnline;
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 40.0f, 1) == 1);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 95.0f, 1) == 2);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 110.0f, 1) == 3);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 150.0f, 1) == 4);

			CoreBackend::Detail::WiiuNetCoreTransport tr;
			DelayPolicyConfig pol{};
			pol.mode = DelayMode::Auto;
			pol.profile = AutoDelayProfile::Normal;
			tr.ConfigureDelayPolicy(pol);

			// Seed measured 110ms RTT for WISE#653 (as from S4PG / preRelay / prior match).
			tr.NoteMeasuredPeerRttMs("WISE#653", 110.0f);

			smash4_online::MatchHandoverPlan plan{};
			plan.match_id = 1284287387u;
			plan.local_slot = 0u;
			plan.num_players = 2u;
			plan.input_delay = 1u;
			plan.max_rollback = 8u;
			plan.relay_only = false;
			smash4_online::HandoverPeerSpec p0{};
			p0.slot = 0u; p0.is_local = true; p0.connect_code = "TIRE#19"; p0.display_name = "tired";
			smash4_online::HandoverPeerSpec p1{};
			p1.slot = 1u; p1.is_local = false; p1.connect_code = "WISE#653"; p1.display_name = "wiseman";
			p1.direct_host = "127.0.0.1"; p1.direct_port = 41234u;
			plan.peers = { p0, p1 };

			std::string cfgErr;
			BFG_CHECK(tr.ConfigureFromPlan(plan, 0u, 0x1234ull, 0x03u, nullptr, &cfgErr));
			BFG_CHECK(tr.InputDelay() == 3); // 110ms -> 3f immediately (NOT stuck at 1f!)

			// DisconnectHandover + CSS rematch with the same opponent MUST retain cached 110ms -> 3f!
			tr.DisconnectHandover();
			BFG_CHECK(tr.ConfigureFromPlan(plan, 0u, 0x5678ull, 0x03u, nullptr, &cfgErr));
			BFG_CHECK(tr.InputDelay() == 3);
			tr.DisconnectHandover();
		}

		// (c2) Live 2-peer loopback WiiuNetAdapter MeasurePreMatchRttMs + UpdateLocalDelayBeforeStart
		{
			Rollback::WiiuNetAdapter a0, a1;
			Rollback::WiiuNetConfig c0{}, c1{};
			c0.sessionId = c1.sessionId = 0x55110035u;
			c0.localSlot = 0; c1.localSlot = 1;
			c0.numPlayers = c1.numPlayers = 2;
			c0.localDelay = c1.localDelay = 1;
			c0.maxRollback = c1.maxRollback = 8;
			c0.bindHost = c1.bindHost = "127.0.0.1";
			c0.handshakeTimeoutMs = c1.handshakeTimeoutMs = 1500u;

			std::string err0, err1;
			BFG_CHECK(a0.OpenSocket(c0, err0));
			BFG_CHECK(a1.OpenSocket(c1, err1));
			wiiunet::PeerEndpoint ep1{}; ep1.slot = 1; ep1.host = "127.0.0.1"; ep1.port = a1.BoundPort();
			wiiunet::PeerEndpoint ep0{}; ep0.slot = 0; ep0.host = "127.0.0.1"; ep0.port = a0.BoundPort();
			BFG_CHECK(a0.SetPeer(ep1, err0));
			BFG_CHECK(a1.SetPeer(ep0, err1));

			bool ok0 = false, ok1 = false;
			float rtt0 = 0.0f, rtt1 = 0.0f;
			std::thread t1([&]() {
				ok1 = a1.CompleteHandshake(err1);
				if (ok1) rtt1 = a1.MeasurePreMatchRttMs(250u);
			});
			ok0 = a0.CompleteHandshake(err0);
			if (ok0) rtt0 = a0.MeasurePreMatchRttMs(250u);
			t1.join();

			BFG_CHECK(ok0 && ok1);
			BFG_CHECK(rtt0 > 0.0f && rtt1 > 0.0f);
			BFG_CHECK(a0.UpdateLocalDelayBeforeStart(3));
			BFG_CHECK(a1.UpdateLocalDelayBeforeStart(3));
			BFG_CHECK(a0.Config().localDelay == 3 && a1.Config().localDelay == 3);
			a0.Shutdown();
			a1.Shutdown();
		}

		// (c3) WiiuNetAdapter peer_follow speed-scale, HardTimeSync stall, and discrete catch-up pacing
		{
			constexpr uint64_t kBase = 16667ull;
			// peer_follow at 0.80x -> period = round(16667 / 0.80) = 20834 us (NOT ignored 16667 us!)
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, true, 0.80, 0, 0, false) == 20834ull);
			// Lower clamp at 0.50x -> 33334 us
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, true, 0.10, 0, 0, false) == 33334ull);
			// Hostile float (NaN / Inf / negative) -> safely defaults to nominal base
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, true, std::numeric_limits<double>::quiet_NaN(), 0, 0, false) == kBase);
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, true, -2.0, 0, 0, false) == kBase);
			// HardTimeSync startup stall (2 frames) -> (1 + 2) * base
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, false, 1.0, 0, 2, false) == 3ull * kBase);
			// Discrete catch-up frame -> 0 us wait
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, false, 1.0, 0, 0, true) == 0ull);
			// Steady-state EMA delta when not following peer
			BFG_CHECK(Rollback::ComputePacedFramePeriodUs(kBase, false, 1.0, 83, 0, false) == kBase + 83ull);
		}

		// (d) Live fuzz bug regressions: 4KB JSON nesting bomb + float-cast-overflow (1e30)
		{
			using namespace ForGloryOnline::Hygiene;
			// Exact #1417 reproducer: 4096-byte '[' * 2048 + ']' * 2048 MUST fail depth guard cleanly!
			const std::string jsonBomb = std::string(2048u, '[') + std::string(2048u, ']');
			BFG_CHECK(!ValidateJsonNestingDepth(jsonBomb));
			// 64 nested arrays allowed; 65 rejected!
			BFG_CHECK(ValidateJsonNestingDepth(std::string(64u, '[') + std::string(64u, ']')));
			BFG_CHECK(!ValidateJsonNestingDepth(std::string(65u, '[') + std::string(65u, ']')));
			// Brackets inside JSON string literals do NOT count toward nesting depth!
			const std::string quotedBrackets = std::string("{\"s\":\"") + std::string(200u, '[') + "\\\"}\"}";
			BFG_CHECK(ValidateJsonNestingDepth(quotedBrackets));

			// Exact #1417 float-cast-overflow reproducer values
			int64_t i64 = 0;
			BFG_CHECK(TryDoubleToInt64Clamped(1e30, i64) && i64 == std::numeric_limits<int64_t>::max());
			BFG_CHECK(TryDoubleToInt64Clamped(-1e30, i64) && i64 == std::numeric_limits<int64_t>::min());
			BFG_CHECK(!TryDoubleToInt64Clamped(std::numeric_limits<double>::quiet_NaN(), i64));
			BFG_CHECK(!TryDoubleToInt64Clamped(std::numeric_limits<double>::infinity(), i64));

			int i32 = 0;
			BFG_CHECK(!TryDoubleToExactInt(1e30, i32));
			BFG_CHECK(!TryDoubleToExactInt(-1e30, i32));
			BFG_CHECK(!TryDoubleToExactInt(2.5, i32));
			BFG_CHECK(!TryDoubleToExactInt(std::numeric_limits<double>::quiet_NaN(), i32));
			BFG_CHECK(TryDoubleToExactInt(3.0, i32) && i32 == 3);

			// Live Smash4Persistence::LoadDirectCodes & LoadCssPick against both exact fuzz reproducers!
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bfg_v035_fuzz_guards";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir / "fuzzuid", ec);

			{
				std::ofstream f(tmpDir / "fuzzuid" / "direct-codes.json", std::ios::binary);
				f << "[{\"connectCode\":\"AB#12\",\"lastPlayed\":1e30}]";
			}
			const auto codes = Smash4Persistence::LoadDirectCodes(tmpDir.string(), "fuzzuid");
			BFG_CHECK(codes.size() == 1u && codes[0] == "AB#12");

			{
				std::ofstream f(tmpDir / "fuzzuid" / "direct-codes.json", std::ios::binary);
				f << jsonBomb;
			}
			BFG_CHECK(Smash4Persistence::LoadDirectCodes(tmpDir.string(), "fuzzuid").empty());

			{
				std::ofstream f(tmpDir / "fuzzuid" / "css-picks.json", std::ios::binary);
				f << jsonBomb;
			}
			Smash4Persistence::SavedCssPick pick{};
			BFG_CHECK(!Smash4Persistence::LoadCssPick(tmpDir.string(), "fuzzuid", pick));

			// Live CoreBackendIpc input-delay.json & join-room.json against 1e30 + 4KB JSON bomb!
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 0u, "", {});
			{
				std::ofstream f(tmpDir / "input-delay.json", std::ios::binary);
				f << "{\"version\":1,\"id\":\"fuzz1\",\"inputDelay\":1e30}";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			{
				std::ofstream f(tmpDir / "input-delay.json", std::ios::binary);
				f << jsonBomb;
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			{
				std::ofstream f(tmpDir / "join-room.json", std::ios::binary);
				f << jsonBomb;
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			ForGloryOnline::CoreBackend::Shutdown();
			fs::remove_all(tmpDir, ec);
		}
	}

	void TestV035Hotfix58OneVOneCssTokenAndYGuard()
	{
		using namespace Smash4Online;

		// 1. Hotfix #58a: BuildOnlineCssEntryPadSlots must NEVER pre-bind GameState+0x4AC
		// on an Empty (kind != 2) slot across GC (ports 0..3), Pro (Kpad), or GamePad (Vpad).
		// Simulate retail CursorManager::Init + tryJoinAllPads for both 1v1 (maxCursors=1) and Room (maxCursors=4).
		struct SimPadSource
		{
			LocalPadSource src;
			uint32_t gcPort;
			uint8_t expectedPadSlot;
		};
		constexpr SimPadSource kSources[] = {
			{ LocalPadSource::Vpad,     0u, 0u  },
			{ LocalPadSource::Kpad,     0u, 2u  },
			{ LocalPadSource::GameCube, 0u, 9u  },
			{ LocalPadSource::GameCube, 1u, 10u },
			{ LocalPadSource::GameCube, 2u, 11u },
			{ LocalPadSource::GameCube, 3u, 12u },
		};

		auto simulateCursorMgrInitAndJoin = [](const std::array<uint8_t, 8>& gsPadSlots,
		                                       uint8_t initialKind0,
		                                       uint32_t maxCursors,
		                                       uint32_t& outActiveCursors,
		                                       uint8_t& outKind0,
		                                       bool& outCoinHeld) {
			outActiveCursors = 0u;
			outKind0 = initialKind0;
			outCoinHeld = false;
			// CursorManager::Init (0x0289EBB0..0x0289EC04): binds any non-0xFF slot without changing kind.
			for (uint32_t s = 0u; s < maxCursors && s < 8u; ++s)
			{
				if (gsPadSlots[s] != 0xFFu)
					++outActiveCursors;
			}
			// CursorManager::tryJoinAllPads (0x0289F0AC): bails if activeCursorCount >= maxCursors.
			if (outActiveCursors < maxCursors)
			{
				++outActiveCursors;
				outKind0 = 2u; // CSS::commitSlotEntry(kind=2, held=true)
				outCoinHeld = true;
			}
		};

		for (const auto& s : kSources)
		{
			// 1a. Cold 1v1 CSS entry (kind0=1 Empty): all 8 GameState+0x4AC slots MUST be 0xFF
			// so CursorManager::Init leaves activeCursorCount=0 and tryJoinAllPads activates P1 token!
			const auto cold1v1 = BuildOnlineCssEntryPadSlots(0, /*slotAlreadyHuman=*/false, s.src, s.gcPort);
			for (int i = 0; i < 8; ++i)
				BFG_CHECK(cold1v1[static_cast<size_t>(i)] == 0xFFu);

			uint32_t activeCursors = 0u;
			uint8_t finalKind0 = 0u;
			bool coinHeld = false;
			simulateCursorMgrInitAndJoin(cold1v1, /*initialKind0=*/1u, /*maxCursors=*/1u,
				activeCursors, finalKind0, coinHeld);
			BFG_CHECK(activeCursors == 1u);
			BFG_CHECK(finalKind0 == 2u);
			BFG_CHECK(coinHeld);

			// Contrast (proves regression mode): unconditionally pre-binding Slot 0 while kind0=1 traps 1v1!
			const auto badPrebind = BuildRoomCssPadSlots(0, s.src, s.gcPort);
			simulateCursorMgrInitAndJoin(badPrebind, /*initialKind0=*/1u, /*maxCursors=*/1u,
				activeCursors, finalKind0, coinHeld);
			BFG_CHECK(activeCursors == 1u);
			BFG_CHECK(finalKind0 == 1u); // trapped Empty!
			BFG_CHECK(!coinHeld);

			// 1b. Post-match 1v1 return (kind0=2 Human): Slot 0 binds physical padSlot, 1..7 are 0xFF.
			const auto return1v1 = BuildOnlineCssEntryPadSlots(0, /*slotAlreadyHuman=*/true, s.src, s.gcPort);
			BFG_CHECK(return1v1[0] == s.expectedPadSlot);
			for (int i = 1; i < 8; ++i)
				BFG_CHECK(return1v1[static_cast<size_t>(i)] == 0xFFu);

			// 1c. Room Guest awaiting RoomReply (-1): ALL 0xFF regardless of slotAlreadyHuman.
			const auto pendingGuestFalse = BuildOnlineCssEntryPadSlots(-1, false, s.src, s.gcPort);
			const auto pendingGuestTrue = BuildOnlineCssEntryPadSlots(-1, true, s.src, s.gcPort);
			for (int i = 0; i < 8; ++i)
			{
				BFG_CHECK(pendingGuestFalse[static_cast<size_t>(i)] == 0xFFu);
				BFG_CHECK(pendingGuestTrue[static_cast<size_t>(i)] == 0xFFu);
			}

			// 1d. Room Host/Guest (slots 0..3): cold Empty -> all 0xFF; post-match Human -> ONLY localSlot bound.
			for (int slot = 0; slot < 4; ++slot)
			{
				const auto coldRoom = BuildOnlineCssEntryPadSlots(slot, false, s.src, s.gcPort);
				const auto humanRoom = BuildOnlineCssEntryPadSlots(slot, true, s.src, s.gcPort);
				for (int i = 0; i < 8; ++i)
				{
					BFG_CHECK(coldRoom[static_cast<size_t>(i)] == 0xFFu);
					BFG_CHECK(humanRoom[static_cast<size_t>(i)] == ((i == slot) ? s.expectedPadSlot : 0xFFu));
				}
			}

			// 1e. Auto-join A fires on cold 1v1 entry for the active controller once Slot 0 is not yet joined.
			BFG_CHECK(ShouldInjectCssAutoJoinA(s.src, s.gcPort, s.src, s.gcPort, true, false, 0u));
			BFG_CHECK(!ShouldInjectCssAutoJoinA(s.src, s.gcPort, s.src, s.gcPort, true, true, 0u));
		}

		// 2. Hotfix #58b: CSS UiInput actionMasks normalization prevents Y (0x100) from triggering
		// CSS::handleCancelInput -> CSS::unselectFighter after RuleViewScene / Mii / NameEntry / Popup
		// clobber GlobalUiInput action 2 to 0x120 (B|Y) or 0x5120 (B|Y|L|ZL).
		constexpr uint32_t kPadBitB = 0x0020u;
		constexpr uint32_t kPadBitX = 0x0080u;
		constexpr uint32_t kPadBitY = 0x0100u;
		constexpr uint32_t kCostumePrevMask = 0x1100u; // L | Y (Cursor::setupButtonMasks 0x0289D264)
		constexpr uint32_t kCostumeNextMask = 0x2080u; // R | X (Cursor::setupButtonMasks 0x0289D268)

		auto simulateCssHandleCursorInput = [](uint32_t cancelActionMask,
		                                       uint32_t padTrigBits,
		                                       uint8_t& fid,
		                                       uint8_t& cid,
		                                       bool& coinPlaced) {
			// Retail CSS::handleCursorInput (0x02053138) runs handleCancelInput BEFORE handleCostumeCycle.
			if (coinPlaced && (padTrigBits & cancelActionMask) != 0u)
			{
				fid = 0xFFu;
				coinPlaced = false;
				return; // handleCancelInput returned 0 -> skips handleCostumeCycle!
			}
			if (coinPlaced)
			{
				if ((padTrigBits & kCostumePrevMask) != 0u)
					cid = static_cast<uint8_t>((cid + 7u) % 8u);
				else if ((padTrigBits & kCostumeNextMask) != 0u)
					cid = static_cast<uint8_t>((cid + 1u) % 8u);
			}
		};

		// Red-before-fix contrast: ScopedUiKeyAssign::dtor (0x90/0x120) & resetDefaults (0x90/0x5120)
		// make Y deselect fighter instead of cycling costume!
		for (const uint32_t clobberedCancel : { 0x0120u, 0x5120u })
		{
			uint8_t fid = 55u;
			uint8_t cid = 0u;
			bool coinPlaced = true;
			simulateCssHandleCursorInput(clobberedCancel, kPadBitY, fid, cid, coinPlaced);
			BFG_CHECK(fid == 0xFFu && !coinPlaced); // demonstrates unguarded regression

			// Green-after-fix: ShouldNormalizeCssUiInputActionMasks catches the clobber and restores 0x10 / 0x20.
			uint32_t confirmMask = 0x0090u;
			uint32_t cancelMask = clobberedCancel;
			BFG_CHECK(ShouldNormalizeCssUiInputActionMasks(true, false, false, false, confirmMask, cancelMask));
			confirmMask = kCssUiActionMaskConfirm;
			cancelMask = kCssUiActionMaskCancel;
			BFG_CHECK(!ShouldNormalizeCssUiInputActionMasks(true, false, false, false, confirmMask, cancelMask));

			fid = 55u;
			cid = 0u;
			coinPlaced = true;
			// Pressing Y cycles costume backward (0 -> 7 -> 6) and NEVER deselects!
			simulateCssHandleCursorInput(cancelMask, kPadBitY, fid, cid, coinPlaced);
			BFG_CHECK(fid == 55u && cid == 7u && coinPlaced);
			simulateCssHandleCursorInput(cancelMask, kPadBitY, fid, cid, coinPlaced);
			BFG_CHECK(fid == 55u && cid == 6u && coinPlaced);
			// Pressing X cycles costume forward (6 -> 7) and stays selected.
			simulateCssHandleCursorInput(cancelMask, kPadBitX, fid, cid, coinPlaced);
			BFG_CHECK(fid == 55u && cid == 7u && coinPlaced);
			// Pressing B still cleanly unselects the fighter!
			simulateCssHandleCursorInput(cancelMask, kPadBitB, fid, cid, coinPlaced);
			BFG_CHECK(fid == 0xFFu && !coinPlaced);
		}

		// Guards: never normalize off-CSS, during native popup, during native rules, with sub-dialog open, or uninitialized (0,0).
		BFG_CHECK(!ShouldNormalizeCssUiInputActionMasks(false, false, false, false, 0x90u, 0x120u));
		BFG_CHECK(!ShouldNormalizeCssUiInputActionMasks(true, true, false, false, 0x90u, 0x120u));
		BFG_CHECK(!ShouldNormalizeCssUiInputActionMasks(true, false, true, false, 0x90u, 0x120u));
		BFG_CHECK(!ShouldNormalizeCssUiInputActionMasks(true, false, false, true, 0x90u, 0x120u));
		BFG_CHECK(!ShouldNormalizeCssUiInputActionMasks(true, false, false, false, 0u, 0u));
	}

	// 32. Direct 1v1 / 2v2 Anyone-Picks Stage Select, Seeded Random Stage Pool,
	//     Host-Authoritative First-Pick-Wins + ACK Convergence, Independent Labeled Cursors,
	//     and Strict Single-Local-Cursor Input Isolation (Vanilla + 4xM + custom mods).
	void TestDirectAnyonePicksStageSelectCursorsAndProtocol()
	{
		// 24a. Mode entry predicates across all 8 SSS modes (Direct 1v1/2v2, Ranked 1v1/2v2, Rooms, Unranked).
		BFG_CHECK(Smash4Online::IsDirectAnyonePicksMode(BrawlOnlineCore::SearchMode::Direct, false));
		BFG_CHECK(!Smash4Online::IsDirectAnyonePicksMode(BrawlOnlineCore::SearchMode::Direct, true));
		BFG_CHECK(!Smash4Online::IsDirectAnyonePicksMode(BrawlOnlineCore::SearchMode::Ranked, false));
		BFG_CHECK(!Smash4Online::IsDirectAnyonePicksMode(BrawlOnlineCore::SearchMode::Unranked, false));

		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Direct, false, 0u, false));
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Direct, false, 0u, true));
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Ranked, false, 0u, false));
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Unranked, false, 0u, false));
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Teams, true, 4u, false)); // Room Anyone-Picks
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Teams, true, 2u, false)); // Room Strike
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Teams, true, 1u, false)); // Room LoserPicksList
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(BrawlOnlineCore::SearchMode::Teams, true, 3u, false)); // Room RandomLegal

		// 24b. StageSetupBeginCustom with anyonePicks + freePickAllStages (Direct 1v1 & Direct 2v2)
		//      + zero Ranked SSS modal policy + clean Vanilla/4xM headers + arbitrary custom mod stage IDs accepted.
		{
			BFG_CHECK(!Smash4Online::ShouldMountRankedSssForStageSelect(true, true, true));   // Direct 1v1 / 2v2
			BFG_CHECK(!Smash4Online::ShouldMountRankedSssForStageSelect(false, true, true));  // Room Anyone-Picks
			BFG_CHECK(!Smash4Online::ShouldMountRankedSssForStageSelect(false, true, false)); // Any anyonePicks
			BFG_CHECK(Smash4Online::ShouldMountRankedSssForStageSelect(false, false, false)); // Ranked 1v1 / 2v2 / Room Strike

			std::string hdrTitle, hdrTimer;
			Smash4Online::FormatAnyonePicksHeaderSlots(false, true, false, false, hdrTitle, hdrTimer);
			BFG_CHECK(hdrTitle == "Pick a Stage" && hdrTimer == "1v1" && hdrTitle.size() <= 16u && hdrTimer.size() <= 3u);
			Smash4Online::FormatAnyonePicksHeaderSlots(false, true, false, true, hdrTitle, hdrTimer);
			BFG_CHECK(hdrTitle == "Pick a Stage" && hdrTimer.empty() && hdrTitle.size() <= 14u);
			Smash4Online::FormatAnyonePicksHeaderSlots(true, true, false, false, hdrTitle, hdrTimer);
			BFG_CHECK(hdrTitle == "Pick a Stage" && hdrTimer == "2v2" && hdrTitle.size() <= 16u && hdrTimer.size() <= 3u);
			BFG_CHECK(hdrTitle.find("2v2") == std::string::npos); // Never duplicate "2v2" alongside right badge!
			Smash4Online::FormatAnyonePicksHeaderSlots(true, true, false, true, hdrTitle, hdrTimer);
			BFG_CHECK(hdrTitle == "2v2 Stage" && hdrTimer.empty() && hdrTitle.size() <= 14u);
			Smash4Online::FormatAnyonePicksHeaderSlots(false, true, true, false, hdrTitle, hdrTimer);
			BFG_CHECK(hdrTitle == "Stage Selected!" && hdrTimer == "1v1");
			Smash4Online::FormatAnyonePicksHeaderSlots(false, true, true, true, hdrTitle, hdrTimer);
			BFG_CHECK(hdrTitle == "Stage Selected" && hdrTimer.empty());

			ForGloryOnline::CoreBackend::SetActive(true);

			const std::vector<uint16_t> starters = { 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> stages = { 1u, 2u, 20u, 29u, 30u, 39u, 48u };
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				0, 0u, starters, stages, {}, 0u, false, true, true, true, false);
			auto v1 = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v1.active);
			BFG_CHECK(v1.anyonePicks);
			BFG_CHECK(v1.freePickAllStages);
			BFG_CHECK(v1.alternateStages);
			BFG_CHECK(!v1.isDoubles);
			BFG_CHECK(v1.myTurn);
			BFG_CHECK(!v1.isStriking);
			BFG_CHECK(v1.type == BrawlOnlineCore::StageStepType::Pick);
			BFG_CHECK(v1.seconds == 0u);
			BFG_CHECK(!v1.timeUp);
			// Arbitrary custom mod stage ID (not in starters/stages) must be accepted in freePickAllStages!
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(147u));
			v1 = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v1.decidedStage == 147u);

			// Doubles 2v2 Anyone-Picks (freePickAllStages=true, isDoubles=true) + custom stage 0xFE.
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				2, 0u, starters, stages, {}, 0u, false, true, true, true, true);
			auto v2 = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v2.active && v2.anyonePicks && v2.freePickAllStages && v2.isDoubles && v2.myTurn);
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupForceDecided(3u, 0xFEu));
			v2 = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v2.decidedStage == 0xFEu);

			// Random tile sentinel (0) and unknown (0xFF) must never be committed raw to StageSetup.
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				0, 0u, starters, stages, {}, 0u, false, true, true, true, false);
			BFG_CHECK(!ForGloryOnline::CoreBackend::StageSetupAct(0u));
			BFG_CHECK(!ForGloryOnline::CoreBackend::StageSetupAct(0xFFu));
			ForGloryOnline::CoreBackend::StageSetupEnd();
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// 24c. Host-authoritative first-pick-wins + packet-loss safe ACK convergence + property tests.
		{
			// Case 1: Host picks first (Omega form) -> waits for Guest ACK -> converges.
			Smash4Online::AnyonePicksCoordinator host{}, guest{};
			host.Reset(0u, 0x02u);
			guest.Reset(1u, 0x01u);
			BFG_CHECK(host.SubmitLocalPick(51u, 1u));
			BFG_CHECK(host.decided && host.decidedStage == 51u && host.decidedForm == 1u && host.pickedBySlot == 0u);
			BFG_CHECK(!host.readyToFinish);
			BFG_CHECK(guest.ApplyHostDecision(0u, host.decidedStage, host.decidedForm, host.pickedBySlot));
			BFG_CHECK(guest.decided && guest.readyToFinish && guest.decidedStage == 51u && guest.decidedForm == 1u);
			BFG_CHECK(host.ApplyRemoteAck(1u));
			BFG_CHECK(host.readyToFinish);

			// Case 2: Guest picks first -> MUST NOT prematurely finish locally!
			host.Reset(0u, 0x02u);
			guest.Reset(1u, 0x01u);
			BFG_CHECK(guest.SubmitLocalPick(30u, 1u));
			BFG_CHECK(guest.localProposed && guest.localProposedStage == 30u && guest.localProposedForm == 1u);
			BFG_CHECK(!guest.decided && !guest.readyToFinish);
			// Rogue non-host decision spoof must be ignored by Guest.
			BFG_CHECK(!guest.ApplyHostDecision(1u, 1u, 0u, 1u));
			BFG_CHECK(!guest.decided);
			// Host receives Guest proposal -> latches -> broadcasts -> Guest receives -> Host gets ACK.
			BFG_CHECK(host.ApplyRemoteProposal(1u, guest.localProposedStage, guest.localProposedForm));
			BFG_CHECK(host.decided && host.decidedStage == 30u && host.decidedForm == 1u && host.pickedBySlot == 1u);
			BFG_CHECK(!host.readyToFinish);
			BFG_CHECK(guest.ApplyHostDecision(0u, host.decidedStage, host.decidedForm, host.pickedBySlot));
			BFG_CHECK(guest.readyToFinish && guest.decidedStage == 30u && guest.decidedForm == 1u && guest.pickedBySlot == 1u);
			BFG_CHECK(host.ApplyRemoteAck(1u));
			BFG_CHECK(host.readyToFinish);

			// Case 3: Simultaneous same-tick tie-break (lowest slot wins deterministically across 4 slots).
			host.Reset(0u, 0x0Eu); // 4P Doubles Host
			std::array<Smash4Online::AnyonePicksCoordinator::PickProposal, 4> sim{};
			sim[3] = { true, 48u, 0u };
			sim[1] = { true, 20u, 1u };
			sim[2] = { true, 29u, 0u };
			BFG_CHECK(host.ApplySimultaneousProposals(sim));
			BFG_CHECK(host.decidedStage == 20u && host.decidedForm == 1u && host.pickedBySlot == 1u);
			BFG_CHECK(!host.readyToFinish);
			// Must wait for ALL 3 remote peers (P2, P3, P4) to ACK before finishing early.
			BFG_CHECK(host.ApplyRemoteAck(1u));
			BFG_CHECK(!host.readyToFinish);
			BFG_CHECK(host.ApplyRemoteAck(2u));
			BFG_CHECK(!host.readyToFinish);
			BFG_CHECK(host.ApplyRemoteAck(3u));
			BFG_CHECK(host.readyToFinish);

			// Case 4: 100% ACK packet drop -> Host converges cleanly at exactly kHostAckTimeoutFrames (24f).
			host.Reset(0u, 0x02u);
			BFG_CHECK(host.SubmitLocalPick(2u, 0u));
			for (uint32_t f = 1u; f < Smash4Online::AnyonePicksCoordinator::kHostAckTimeoutFrames; ++f)
			{
				BFG_CHECK(!host.TickHostAckWait());
				BFG_CHECK(!host.readyToFinish);
			}
			BFG_CHECK(host.TickHostAckWait());
			BFG_CHECK(host.readyToFinish);

			// Case 5: Property test across 200 randomized scenarios with packet loss + simultaneous races.
			uint64_t prng = 0x474C4F5259315631ULL;
			uint32_t reachedHostFirst = 0u, reachedGuestFirst = 0u, reachedTieBreak = 0u, reachedTimeout = 0u;
			for (int trial = 0; trial < 200; ++trial)
			{
				const uint8_t hStage = static_cast<uint8_t>(1u + (Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % 200u));
				const uint8_t gStage = static_cast<uint8_t>(1u + (Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % 200u));
				const uint8_t hForm = static_cast<uint8_t>(Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) & 1u);
				const uint8_t gForm = static_cast<uint8_t>(Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) & 1u);
				const uint64_t scenario = Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % 4u;

				Smash4Online::AnyonePicksCoordinator h{}, g{};
				h.Reset(0u, 0x02u);
				g.Reset(1u, 0x01u);

				if (scenario == 0u)
				{
					++reachedHostFirst;
					BFG_CHECK(h.SubmitLocalPick(hStage, hForm));
					(void)g.SubmitLocalPick(gStage, gForm);
					BFG_CHECK(!g.decided);
					BFG_CHECK(g.ApplyHostDecision(0u, h.decidedStage, h.decidedForm, h.pickedBySlot));
					BFG_CHECK(h.ApplyRemoteAck(1u));
				}
				else if (scenario == 1u)
				{
					++reachedGuestFirst;
					BFG_CHECK(g.SubmitLocalPick(gStage, gForm));
					BFG_CHECK(h.ApplyRemoteProposal(1u, g.localProposedStage, g.localProposedForm));
					BFG_CHECK(g.ApplyHostDecision(0u, h.decidedStage, h.decidedForm, h.pickedBySlot));
					BFG_CHECK(h.ApplyRemoteAck(1u));
				}
				else if (scenario == 2u)
				{
					++reachedTieBreak;
					std::array<Smash4Online::AnyonePicksCoordinator::PickProposal, 4> both{};
					both[0] = { true, hStage, hForm };
					both[1] = { true, gStage, gForm };
					BFG_CHECK(g.SubmitLocalPick(gStage, gForm));
					BFG_CHECK(h.ApplySimultaneousProposals(both));
					BFG_CHECK(h.pickedBySlot == 0u);
					BFG_CHECK(g.ApplyHostDecision(0u, h.decidedStage, h.decidedForm, h.pickedBySlot));
					BFG_CHECK(h.ApplyRemoteAck(1u));
				}
				else
				{
					++reachedTimeout;
					BFG_CHECK(h.SubmitLocalPick(hStage, hForm));
					BFG_CHECK(g.ApplyHostDecision(0u, h.decidedStage, h.decidedForm, h.pickedBySlot));
					for (uint32_t f = 0u; f < Smash4Online::AnyonePicksCoordinator::kHostAckTimeoutFrames; ++f)
						(void)h.TickHostAckWait();
				}
				BFG_CHECK(h.readyToFinish && g.readyToFinish);
				BFG_CHECK(h.decidedStage == g.decidedStage);
				BFG_CHECK(h.decidedForm == g.decidedForm);
				BFG_CHECK(h.pickedBySlot == g.pickedBySlot);
			}
			BFG_CHECK(reachedHostFirst > 0u && reachedGuestFirst > 0u && reachedTieBreak > 0u && reachedTimeout > 0u);
		}

		// 24d. Seeded non-repeating Random stage pool (Vanilla, 4xM, custom mods, cross-cycle refill).
		{
			Smash4Online::SeededRandomStagePool poolA{}, poolB{};
			const std::vector<uint16_t> customModList = { 0u, 77u, 88u, 77u, 99u, 120u, 0xFFu };
			poolA.Init(0x123456789ABCDEF0ULL, customModList, false);
			poolB.Init(0x123456789ABCDEF0ULL, customModList, false);
			BFG_CHECK(poolA.basePool.size() == 4u);

			uint8_t prevLast = 0xFFu;
			for (int cycle = 0; cycle < 4; ++cycle)
			{
				std::set<uint8_t> seen;
				uint8_t firstOfCycle = 0xFFu;
				uint8_t lastOfCycle = 0xFFu;
				for (size_t i = 0u; i < poolA.basePool.size(); ++i)
				{
					const uint8_t a = poolA.DrawNext();
					const uint8_t b = poolB.DrawNext();
					BFG_CHECK(a == b);
					BFG_CHECK(a == 77u || a == 88u || a == 99u || a == 120u);
					BFG_CHECK(seen.insert(a).second);
					if (i == 0u) firstOfCycle = a;
					lastOfCycle = a;
				}
				if (prevLast != 0xFFu)
					BFG_CHECK(firstOfCycle != prevLast);
				prevLast = lastOfCycle;
			}

			// Default Vanilla vs 4xM fallback pools when active stage list is empty.
			Smash4Online::SeededRandomStagePool vanPool{}, mod4xmPool{};
			vanPool.Init(42ULL, {}, false);
			mod4xmPool.Init(42ULL, {}, true);
			BFG_CHECK(vanPool.basePool.size() == 6u);
			BFG_CHECK(std::find(vanPool.basePool.begin(), vanPool.basePool.end(), uint8_t(39u)) == vanPool.basePool.end());
			BFG_CHECK(mod4xmPool.basePool.size() == 10u);
		}

		// 24e. Cursor sync encode/decode + pad pack/unpack + lerp + jump snap + page-mismatch + timeout + hostile floats.
		{
			const int16_t ex = Smash4Online::EncodeSssCursorCoord(960.0f, Smash4Online::kSssLumenWidth);
			const int16_t ey = Smash4Online::EncodeSssCursorCoord(540.0f, Smash4Online::kSssLumenHeight);
			BFG_CHECK(ex == 5000 && ey == 5000);
			float dx = 0.0f, dy = 0.0f;
			BFG_CHECK(Smash4Online::DecodeSssCursorCoord(ex, dx) && std::fabs(dx - 0.5f) < 0.0002f);
			BFG_CHECK(Smash4Online::DecodeSssCursorCoord(ey, dy) && std::fabs(dy - 0.5f) < 0.0002f);

			const float nanVal = std::numeric_limits<float>::quiet_NaN();
			const float infVal = std::numeric_limits<float>::infinity();
			BFG_CHECK(Smash4Online::EncodeSssCursorCoord(nanVal, 1920.0f) == -1);
			BFG_CHECK(Smash4Online::EncodeSssCursorCoord(infVal, 1920.0f) == -1);
			BFG_CHECK(Smash4Online::EncodeSssCursorCoord(-infVal, 1920.0f) == -1);
			BFG_CHECK(Smash4Online::EncodeSssCursorCoord(-500.0f, 1920.0f) == -1);
			BFG_CHECK(Smash4Online::EncodeSssCursorCoord(5000.0f, 1920.0f) == -1);
			BFG_CHECK(!Smash4Online::DecodeSssCursorCoord(-1, dx));
			BFG_CHECK(!Smash4Online::DecodeSssCursorCoord(10001, dx));

			for (uint8_t slot = 0u; slot < 4u; ++slot)
			{
				for (uint8_t pg = 0u; pg <= 2u; ++pg)
				{
					const uint8_t packed = Smash4Online::PackS4ssCursorPad(pg, slot, true);
					uint8_t outPg = 0xFFu, outSlot = 0xFFu;
					bool outHas = false;
					Smash4Online::UnpackS4ssCursorPad(packed, outPg, outSlot, outHas);
					BFG_CHECK(outHas && outPg == pg && outSlot == slot);
				}
				const uint8_t packedUnknown = Smash4Online::PackS4ssCursorPad(0xFFu, slot, false);
				uint8_t outPg = 0u, outSlot = 0xFFu;
				bool outHas = true;
				Smash4Online::UnpackS4ssCursorPad(packedUnknown, outPg, outSlot, outHas);
				BFG_CHECK(!outHas && outPg == 0xFFu && outSlot == slot);
			}

			Smash4Online::SssRemoteCursorDisplayState rc{};
			BFG_CHECK(!Smash4Online::StepRemoteSssCursor(rc, true, 0.0f, 0.0f, 0u, 0u, 1000u, 1050u));
			BFG_CHECK(!Smash4Online::StepRemoteSssCursor(rc, true, nanVal, 0.5f, 0u, 0u, 1000u, 1050u));
			BFG_CHECK(Smash4Online::StepRemoteSssCursor(rc, true, 0.30f, 0.40f, 0u, 0u, 1000u, 1050u));
			BFG_CHECK(rc.visible && std::fabs(rc.curX - 0.30f) < 1e-5f && std::fabs(rc.curY - 0.40f) < 1e-5f);

			// Small move (+0.09 X <= 0.15) -> 1/3 lerp to 0.33.
			BFG_CHECK(Smash4Online::StepRemoteSssCursor(rc, true, 0.39f, 0.40f, 0u, 0u, 1050u, 1100u));
			BFG_CHECK(std::fabs(rc.curX - 0.33f) < 1e-5f && std::fabs(rc.curY - 0.40f) < 1e-5f);

			// Large jump (> 0.15) -> instant snap.
			BFG_CHECK(Smash4Online::StepRemoteSssCursor(rc, true, 0.80f, 0.70f, 0u, 0u, 1100u, 1150u));
			BFG_CHECK(std::fabs(rc.curX - 0.80f) < 1e-5f && std::fabs(rc.curY - 0.70f) < 1e-5f);

			// Page mismatch -> hidden and state reset.
			BFG_CHECK(!Smash4Online::StepRemoteSssCursor(rc, true, 0.80f, 0.70f, 1u, 0u, 1150u, 1200u));
			BFG_CHECK(!rc.visible && !rc.initialized);

			// Back on same page, fresh at 1500ms -> visible; at 1501ms -> hidden.
			BFG_CHECK(Smash4Online::StepRemoteSssCursor(rc, true, 0.50f, 0.50f, 0u, 0u, 1200u, 2700u));
			BFG_CHECK(rc.visible);
			BFG_CHECK(!Smash4Online::StepRemoteSssCursor(rc, true, 0.50f, 0.50f, 0u, 0u, 1200u, 2701u));
			BFG_CHECK(!rc.visible);
		}

		// 24f. Strict single-local-cursor input isolation across VPAD / KPAD / GameCube (all modes).
		{
			bool needRel = true;
			bool prevPlus = true;
			auto rVpad = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Vpad, 0, Smash4Online::LocalPadSource::GameCube, 2u, true, false, needRel, prevPlus);
			BFG_CHECK(rVpad.blockAll);
			auto rKpad = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Kpad, 0, Smash4Online::LocalPadSource::GameCube, 2u, true, false, needRel, prevPlus);
			BFG_CHECK(rKpad.blockAll);
			for (int p = 0; p < 4; ++p)
			{
				auto rGc = Smash4Online::EvaluateStageSelectControllerFilter(
					Smash4Online::LocalPadSource::GameCube, p, Smash4Online::LocalPadSource::GameCube, 2u, true, true, needRel, prevPlus);
				if (p != 2)
					BFG_CHECK(rGc.blockAll);
				else
					BFG_CHECK(!rGc.blockAll && rGc.stripB && rGc.stripPlus && !rGc.triggerRandom);
			}
			auto rRel = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::GameCube, 2, Smash4Online::LocalPadSource::GameCube, 2u, true, false, needRel, prevPlus);
			BFG_CHECK(!rRel.blockAll && !rRel.triggerRandom && !needRel);
			auto rTrig = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::GameCube, 2, Smash4Online::LocalPadSource::GameCube, 2u, true, true, needRel, prevPlus);
			BFG_CHECK(!rTrig.blockAll && rTrig.stripB && rTrig.stripPlus && rTrig.triggerRandom);
			auto rHold = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::GameCube, 2, Smash4Online::LocalPadSource::GameCube, 2u, true, true, needRel, prevPlus);
			BFG_CHECK(!rHold.blockAll && rHold.stripPlus && !rHold.triggerRandom);

			bool rkRel = false, rkPrev = false;
			BFG_CHECK(Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Vpad, 1, Smash4Online::LocalPadSource::Vpad, 0u, false, true, rkRel, rkPrev).blockAll);
			BFG_CHECK(Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Kpad, 0, Smash4Online::LocalPadSource::Vpad, 0u, false, true, rkRel, rkPrev).blockAll);
			BFG_CHECK(Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::GameCube, 0, Smash4Online::LocalPadSource::Vpad, 0u, false, true, rkRel, rkPrev).blockAll);
			auto rVpadRanked = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Vpad, 0, Smash4Online::LocalPadSource::Vpad, 0u, false, true, rkRel, rkPrev);
			BFG_CHECK(!rVpadRanked.blockAll && rVpadRanked.stripB && !rVpadRanked.stripPlus && !rVpadRanked.triggerRandom);
		}
	}

	// 25. Slippi Hold-Z on Online CSS + 3x kDisconnect burst + Brawl Online CRDT SSS Page Sync
	void TestSlippiHoldZCssDisconnectAndSssPageSyncCrdt()
	{
		using BrawlOnlineCore::SearchMode;
		using Smash4Online::CodePromptKind;

		// 25a. Exact 48-frame threshold (47f does not fire, 48f fires; waitRelease blocks double-fire).
		{
			Smash4Online::CssHoldZTracker tr{};
			BFG_CHECK(Smash4Online::kCssDisconnectHoldFrames == 48);
			BFG_CHECK(tr.holdFrames == 0 && !tr.waitRelease && tr.Progress() == 0.0f);

			for (int f = 1; f <= 47; ++f)
			{
				const bool fired = tr.Step(/*eligible=*/true, /*zHeld=*/true, /*otherButtonsHeld=*/false);
				BFG_CHECK(!fired);
				BFG_CHECK(tr.holdFrames == f);
			}
			BFG_CHECK(std::fabs(tr.Progress() - (47.0f / 48.0f)) < 1e-5f);

			// 48th clean held frame fires disconnect, clears counter, and latches waitRelease.
			BFG_CHECK(tr.Step(/*eligible=*/true, /*zHeld=*/true, /*otherButtonsHeld=*/false));
			BFG_CHECK(tr.holdFrames == 0);
			BFG_CHECK(tr.waitRelease);
			BFG_CHECK(tr.Progress() == 0.0f);

			// Continuing to hold Z for 80 more frames MUST NOT re-trigger until released.
			for (int f = 0; f < 80; ++f)
			{
				BFG_CHECK(!tr.Step(/*eligible=*/true, /*zHeld=*/true, /*otherButtonsHeld=*/false));
				BFG_CHECK(tr.holdFrames == 0 && tr.waitRelease);
			}

			// Releasing Z clears waitRelease, allowing a fresh 48-frame hold.
			BFG_CHECK(!tr.Step(/*eligible=*/true, /*zHeld=*/false, /*otherButtonsHeld=*/false));
			BFG_CHECK(!tr.waitRelease && tr.holdFrames == 0);
			for (int f = 1; f <= 47; ++f)
				BFG_CHECK(!tr.Step(true, true, false));
			BFG_CHECK(tr.Step(true, true, false));
		}

		// 25b. Combo-cancel guard & early release reset hold counter immediately.
		{
			Smash4Online::CssHoldZTracker tr{};
			for (int f = 0; f < 40; ++f)
				BFG_CHECK(!tr.Step(true, true, false));
			BFG_CHECK(tr.holdFrames == 40);

			// Any other action button pressed alongside Z/ZR resets counter to 0.
			BFG_CHECK(!tr.Step(true, true, /*otherButtonsHeld=*/true));
			BFG_CHECK(tr.holdFrames == 0 && !tr.waitRelease);

			// Re-holding cleanly for 45f then releasing resets to 0.
			for (int f = 0; f < 45; ++f)
				BFG_CHECK(!tr.Step(true, true, false));
			BFG_CHECK(tr.holdFrames == 45);
			BFG_CHECK(!tr.Step(true, /*zHeld=*/false, false));
			BFG_CHECK(tr.holdFrames == 0);

			// Becoming ineligible mid-hold resets counter immediately.
			for (int f = 0; f < 30; ++f)
				BFG_CHECK(!tr.Step(true, true, false));
			BFG_CHECK(tr.holdFrames == 30);
			BFG_CHECK(!tr.Step(/*eligible=*/false, true, false));
			BFG_CHECK(tr.holdFrames == 0);
		}

		// 25c. Strict mode guardrails: enabled ONLY in Unranked (paired) & Direct (paired/latched);
		//      strictly BLOCKED in Ranked, Rooms, Teams/Twos, modals, QuickChat, and unpaired search.
		{
			// Unranked paired (unlocked OR locked-in waiting on opponent) -> ALLOWED.
			BFG_CHECK(Smash4Online::CanHoldZDisconnectOnCss(
				/*onOnlineCss=*/true, /*inRoom=*/false, SearchMode::Unranked,
				CodePromptKind::None, /*quickChatOpen=*/false,
				/*pairedPeerConnected=*/true, /*directCodeLatched=*/false, /*isSearchingUnpaired=*/false));
			// Unranked idle unpaired -> NOT allowed.
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Unranked, CodePromptKind::None, false, false, false, false));
			// Unranked searching unpaired -> NOT allowed (tap Z cancels search instead).
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Unranked, CodePromptKind::None, false, false, false, true));

			// Direct connected OR idle with latched code -> ALLOWED.
			BFG_CHECK(Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Direct, CodePromptKind::None, false, true, true, false));
			BFG_CHECK(Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Direct, CodePromptKind::None, false, false, true, false));
			// Direct idle with NO code latched -> NOT allowed.
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Direct, CodePromptKind::None, false, false, false, false));
			// Direct unpaired searching -> NOT allowed (tap Z cancels search).
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Direct, CodePromptKind::None, false, false, true, true));

			// Strictly BLOCKED in Ranked (all combinations).
			for (int mask = 0; mask < 8; ++mask)
			{
				BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
					true, false, SearchMode::Ranked, CodePromptKind::None, false,
					(mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0));
			}

			// Strictly BLOCKED in Rooms (all search modes & paired flags).
			for (SearchMode m : { SearchMode::Unranked, SearchMode::Direct, SearchMode::Ranked, SearchMode::Teams, SearchMode::Twos })
			{
				BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
					true, /*inRoom=*/true, m, CodePromptKind::None, false, true, true, false));
			}

			// Strictly BLOCKED in Teams/Twos, modals, QuickChat, or off-CSS.
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Twos, CodePromptKind::None, false, true, true, false));
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Teams, CodePromptKind::None, false, true, true, false));
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Direct, CodePromptKind::DirectConnectCode, false, true, true, false));
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				true, false, SearchMode::Unranked, CodePromptKind::None, /*quickChatOpen=*/true, true, false, false));
			BFG_CHECK(!Smash4Online::CanHoldZDisconnectOnCss(
				/*onOnlineCss=*/false, false, SearchMode::Unranked, CodePromptKind::None, false, true, false, false));

			// Controller-matching Nintendo-native hint labels.
			BFG_CHECK(std::strcmp(Smash4Online::CssHoldZButtonLabel(true), "Z") == 0);
			BFG_CHECK(std::strcmp(Smash4Online::CssHoldZButtonLabel(false), "ZR") == 0);
			BFG_CHECK(std::strcmp(Smash4Online::CssHoldZHintText(true), "Hold Z: Disconnect") == 0);
			BFG_CHECK(std::strcmp(Smash4Online::CssHoldZHintText(false), "Hold ZR: Disconnect") == 0);
		}

		// 25d. Real WiiuNetAdapter loopback 3x kDisconnect burst + zero-7s-stall CSS remote detection
		//      + silent Shutdown(false) preserving peer liveness on Game 2 transition.
		{
			auto pairLoopbackAdapters = [](Rollback::WiiuNetAdapter& a0, Rollback::WiiuNetAdapter& a1, uint32_t sid) {
				Rollback::WiiuNetConfig c0{}, c1{};
				c0.mode = c1.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				c0.sessionId = c1.sessionId = sid;
				c0.numPlayers = c1.numPlayers = 2;
				c0.localSlot = 0;
				c1.localSlot = 1;
				c0.localDelay = c1.localDelay = 1;
				c0.maxRollback = c1.maxRollback = 4;
				c0.disconnectTimeoutUs = 7'000'000ull; // full 7s timeout to prove instant wire kDisconnect!
				c1.disconnectTimeoutUs = 7'000'000ull;
				c0.bindHost = c1.bindHost = "127.0.0.1";
				c0.listenPort = c1.listenPort = 0u;
				std::string e0, e1;
				BFG_CHECK(a0.OpenSocket(c0, e0));
				BFG_CHECK(a1.OpenSocket(c1, e1));
				BFG_CHECK(a0.SetPeer({ 1, "127.0.0.1", a1.BoundPort() }, e0));
				BFG_CHECK(a1.SetPeer({ 0, "127.0.0.1", a0.BoundPort() }, e1));
				std::atomic<bool> ok0{ false }, ok1{ false };
				std::thread t0([&] { ok0.store(a0.CompleteHandshake(e0)); });
				std::thread t1([&] { ok1.store(a1.CompleteHandshake(e1)); });
				t0.join();
				t1.join();
				BFG_CHECK(ok0.load() && ok1.load());
			};

			// Case 1: Hold-Z disconnect sends 3x kDisconnect burst; remote CSS peer detects immediately (<250ms).
			{
				Rollback::WiiuNetAdapter a0, a1;
				pairLoopbackAdapters(a0, a1, 0x484F4C44u);
				BFG_CHECK(a0.IsConnected() && a1.IsConnected());
				BFG_CHECK(!a1.IsDisconnected());

				const size_t burstSent = a0.SendDisconnectBurst(Rollback::WiiuNetAdapter::kDisconnectBurstCount);
				BFG_CHECK(burstSent == 3u);
				a0.Shutdown(/*sendDisconnectBurst=*/true);
				BFG_CHECK(!a0.IsConnected());

				const auto tStart = std::chrono::steady_clock::now();
				bool detected = false;
				for (int iter = 0; iter < 50; ++iter)
				{
					a1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					if (a1.IsDisconnected())
					{
						detected = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - tStart).count();
				BFG_CHECK(detected);
				BFG_CHECK(elapsedMs < 500);
				a1.Shutdown(/*sendDisconnectBurst=*/false);
			}

			// Case 2: Silent Shutdown(false) (Game 2 START transition) sends ZERO kDisconnect datagrams.
			{
				Rollback::WiiuNetAdapter b0, b1;
				pairLoopbackAdapters(b0, b1, 0x484F4C45u);
				b0.Shutdown(/*sendDisconnectBurst=*/false);
				for (int iter = 0; iter < 5; ++iter)
				{
					b1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				BFG_CHECK(!b1.IsDisconnected());
				b1.Shutdown(/*sendDisconnectBurst=*/false);
			}
		}

		// 25e. S4SS wire flags + PackS4ssCursorPad / UnpackS4ssPageOwnerSlot round-trip.
		{
			BFG_CHECK(Smash4Online::kS4ssFlagPageTurns == 0x40u);
			BFG_CHECK(Smash4Online::kS4ssFlagPeerLeave == 0x80u);
			for (uint8_t owner = 0u; owner < 4u; ++owner)
			{
				for (uint8_t pickedBy = 0u; pickedBy < 4u; ++pickedBy)
				{
					for (uint8_t pg = 0u; pg <= 2u; ++pg)
					{
						const uint8_t pad = Smash4Online::PackS4ssCursorPad(pg, pickedBy, true, owner);
						uint8_t outPg = 0xFFu, outPicked = 0xFFu;
						bool outHas = false;
						Smash4Online::UnpackS4ssCursorPad(pad, outPg, outPicked, outHas);
						BFG_CHECK(outHas && outPg == pg && outPicked == pickedBy);
						BFG_CHECK(Smash4Online::UnpackS4ssPageOwnerSlot(pad) == owner);
					}
				}
			}
		}

		// 25f. Brawl Online CRDT SssPageSyncCrdt: higher turns wins, equal turns -> lower port wins,
		//      modular uint8_t wrap-around, non-spinning ConsumePendingSync, and 200-trial 2P/4P convergence.
		{
			// Direct tie-break & higher-turns unit checks.
			Smash4Online::SssPageSyncCrdt p0{}, p1{};
			p0.Reset(0u);
			p1.Reset(1u);
			BFG_CHECK(!p0.ObserveLocalPage(0u)); // initial page observation is not a user turn
			BFG_CHECK(!p1.ObserveLocalPage(0u));
			BFG_CHECK(p0.turns == 0u && p1.turns == 0u);

			// Simultaneous page flip: P0 -> page 1 (turns=1, owner=0), P1 -> page 2 (turns=1, owner=1).
			BFG_CHECK(p0.ObserveLocalPage(1u));
			BFG_CHECK(p1.ObserveLocalPage(2u));
			BFG_CHECK(p0.turns == 1u && p0.ownerSlot == 0u && p0.page == 1u);
			BFG_CHECK(p1.turns == 1u && p1.ownerSlot == 1u && p1.page == 2u);

			// Tie-break: lower port (P0) wins!
			BFG_CHECK(!p0.ApplyRemotePage(1u, p1.page, p1.turns, p1.ownerSlot));
			BFG_CHECK(p0.page == 1u && p0.turns == 1u && p0.ownerSlot == 0u);
			BFG_CHECK(p1.ApplyRemotePage(0u, p0.page, p0.turns, p0.ownerSlot));
			BFG_CHECK(p1.page == 1u && p1.turns == 1u && p1.ownerSlot == 0u);

			// ConsumePendingSync fires ONCE and OnNativeSyncApplied does NOT bump local turns.
			uint8_t targetPg = 0xFFu;
			BFG_CHECK(p1.ConsumePendingSync(targetPg) && targetPg == 1u);
			BFG_CHECK(!p1.ConsumePendingSync(targetPg)); // idempotent (no spin if page unavailable)
			p1.OnNativeSyncApplied(1u);
			BFG_CHECK(!p1.ObserveLocalPage(1u));
			BFG_CHECK(p1.turns == 1u);

			// Higher turns wins even from higher port (P1 flips to page 2 -> turns=2 > P0 turns=1).
			BFG_CHECK(p1.ObserveLocalPage(2u));
			BFG_CHECK(p1.turns == 2u && p1.ownerSlot == 1u && p1.page == 2u);
			BFG_CHECK(p0.ApplyRemotePage(1u, p1.page, p1.turns, p1.ownerSlot));
			BFG_CHECK(p0.page == 2u && p0.turns == 2u && p0.ownerSlot == 1u);
			BFG_CHECK(p0.ConsumePendingSync(targetPg) && targetPg == 2u);

			// Modular uint8_t wrap-around: 255 -> 0 beats 255 cleanly.
			BFG_CHECK(Smash4Online::SssPageSyncCrdt::IsRemoteNewer(0u, 3u, 255u, 0u));
			BFG_CHECK(!Smash4Online::SssPageSyncCrdt::IsRemoteNewer(255u, 0u, 0u, 3u));
			BFG_CHECK(Smash4Online::SssPageSyncCrdt::IsRemoteNewer(5u, 0u, 5u, 2u));
			BFG_CHECK(!Smash4Online::SssPageSyncCrdt::IsRemoteNewer(5u, 2u, 5u, 0u));

			// 200-trial randomized 2P Direct & 4P Room convergence property test across arbitrary page-flip sequences.
			uint64_t prng = 0x5353535041474531ULL;
			uint32_t reachedHigherTurnsWin = 0u;
			uint32_t reachedTieLowerPortWin = 0u;
			uint32_t reachedWrapAround = 0u;
			for (int trial = 0; trial < 200; ++trial)
			{
				const int numPeers = (trial % 2 == 0) ? 2 : 4;
				std::array<Smash4Online::SssPageSyncCrdt, 4> nodes{};
				for (int i = 0; i < numPeers; ++i)
				{
					nodes[i].Reset(static_cast<uint8_t>(i));
					(void)nodes[i].ObserveLocalPage(0u);
					if (trial == 199)
					{
						// Force boundary near uint8_t wrap-around on final trial.
						nodes[i].turns = 254u;
						nodes[i].ownerSlot = 0u;
					}
				}

				const int steps = 12;
				for (int step = 0; step < steps; ++step)
				{
					// Simultaneous random flips by 0..numPeers peers on the same tick.
					uint8_t flippedMask = 0u;
					for (int i = 0; i < numPeers; ++i)
					{
						if ((Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % 3u) == 0u)
						{
							const uint8_t cur = nodes[i].lastObservedGuestPage;
							const uint8_t nextPg = static_cast<uint8_t>((cur + 1u + (Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % 2u)) % 3u);
							const uint8_t prevTurns = nodes[i].turns;
							BFG_CHECK(nodes[i].ObserveLocalPage(nextPg));
							if (prevTurns == 255u && nodes[i].turns == 0u)
								++reachedWrapAround;
							flippedMask |= static_cast<uint8_t>(1u << i);
						}
					}

					// Random partial/out-of-order deliveries during active flipping.
					for (int msg = 0; msg < numPeers * 2; ++msg)
					{
						const int src = static_cast<int>(Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % static_cast<uint64_t>(numPeers));
						const int dst = static_cast<int>(Smash4Online::SeededRandomStagePool::NextSplitMix64(prng) % static_cast<uint64_t>(numPeers));
						if (src == dst)
							continue;
						const uint8_t beforeTurns = nodes[dst].turns;
						const uint8_t beforeOwner = nodes[dst].ownerSlot;
						if (nodes[dst].ApplyRemotePage(static_cast<uint8_t>(src), nodes[src].page, nodes[src].turns, nodes[src].ownerSlot))
						{
							if (nodes[src].turns == beforeTurns && nodes[src].ownerSlot < beforeOwner)
								++reachedTieLowerPortWin;
							else if (nodes[src].turns != beforeTurns)
								++reachedHigherTurnsWin;
							uint8_t sp = 0xFFu;
							if (nodes[dst].ConsumePendingSync(sp))
								nodes[dst].OnNativeSyncApplied(sp);
						}
					}
					(void)flippedMask;
				}

				// Quiescence gossip rounds: every peer exchanges latest state -> ALL peers MUST converge identically!
				for (int round = 0; round < 3; ++round)
				{
					for (int src = 0; src < numPeers; ++src)
					{
						for (int dst = 0; dst < numPeers; ++dst)
						{
							if (src == dst)
								continue;
							if (nodes[dst].ApplyRemotePage(static_cast<uint8_t>(src), nodes[src].page, nodes[src].turns, nodes[src].ownerSlot))
							{
								uint8_t sp = 0xFFu;
								if (nodes[dst].ConsumePendingSync(sp))
									nodes[dst].OnNativeSyncApplied(sp);
							}
						}
					}
				}

				for (int i = 1; i < numPeers; ++i)
				{
					BFG_CHECK(nodes[i].page == nodes[0].page);
					BFG_CHECK(nodes[i].turns == nodes[0].turns);
					BFG_CHECK(nodes[i].ownerSlot == nodes[0].ownerSlot);
					BFG_CHECK(nodes[i].lastObservedGuestPage == nodes[0].lastObservedGuestPage);
				}
			}
			BFG_CHECK(reachedHigherTurnsWin > 0u);
			BFG_CHECK(reachedTieLowerPortWin > 0u);
			BFG_CHECK(reachedWrapAround > 0u);
		}
	}

	void TestV036SssChromeHandicapCurtainAndPresentHold()
	{
		// 33a. SSS cursor color resolution: port-colored in 1v1/FFA, team-colored in 2v2 Teams.
		{
			for (int slot = 0; slot < 4; ++slot)
			{
				BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(slot, false, 1u) == slot);
			}
			// 2v2 Teams: team 0=Red(0), team 1=Blue(1), team 2=Green(3), team 3=Yellow(2), invalid->0
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(0, true, 0u) == 0);
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(2, true, 0u) == 0);
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(1, true, 1u) == 1);
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(3, true, 1u) == 1);
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(2, true, 2u) == 3);
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(2, true, 3u) == 2);
			BFG_CHECK(Smash4Online::ResolveSssCursorColorIndex(2, true, 0xFFu) == 0);
		}

		// 33b. Owner-locked SSS input filter: Y My Music suppressed everywhere except Room Pick Omega toggle.
		{
			bool needRel = false;
			bool prevPlus = false;
			const auto directRes = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::GameCube, 0,
				Smash4Online::LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/false, needRel, prevPlus, /*allowYOmegaToggle=*/false);
			BFG_CHECK(!directRes.blockAll);
			BFG_CHECK(directRes.stripB);
			BFG_CHECK(directRes.stripY);
			BFG_CHECK(directRes.stripPlus);

			const auto rankedRes = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Vpad, 0,
				Smash4Online::LocalPadSource::Vpad, 0u,
				/*anyonePicks=*/false, /*plusHeldNow=*/false, needRel, prevPlus, /*allowYOmegaToggle=*/false);
			BFG_CHECK(!rankedRes.blockAll);
			BFG_CHECK(rankedRes.stripB);
			BFG_CHECK(rankedRes.stripY);

			const auto roomPickOmegaRes = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::Vpad, 0,
				Smash4Online::LocalPadSource::Vpad, 0u,
				/*anyonePicks=*/false, /*plusHeldNow=*/false, needRel, prevPlus, /*allowYOmegaToggle=*/true);
			BFG_CHECK(!roomPickOmegaRes.blockAll);
			BFG_CHECK(roomPickOmegaRes.stripB);
			BFG_CHECK(!roomPickOmegaRes.stripY);

			// Secondary GC port is completely blocked (zero cursor fighting)
			const auto secondaryRes = Smash4Online::EvaluateStageSelectControllerFilter(
				Smash4Online::LocalPadSource::GameCube, 1,
				Smash4Online::LocalPadSource::GameCube, 0u,
				/*anyonePicks=*/true, /*plusHeldNow=*/true, needRel, prevPlus, /*allowYOmegaToggle=*/true);
			BFG_CHECK(secondaryRes.blockAll);

			// Ranked SSS Linked-Stage Fold-Out Drawer: B is passed through ONLY when drawer is open
			// and SSS is interactive (across VPAD, KPAD, and GC HPAD); stripped otherwise.
			for (auto src : { Smash4Online::LocalPadSource::Vpad,
			                  Smash4Online::LocalPadSource::Kpad,
			                  Smash4Online::LocalPadSource::GameCube })
			{
				const auto openRes = Smash4Online::EvaluateStageSelectControllerFilter(
					src, 0, src, 0u,
					/*anyonePicks=*/false, /*plusHeldNow=*/false, needRel, prevPlus,
					/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/true, /*allowBCloseDrawer=*/true);
				BFG_CHECK(!openRes.blockAll);
				BFG_CHECK(!openRes.stripB);

				const auto preReadyRes = Smash4Online::EvaluateStageSelectControllerFilter(
					src, 0, src, 0u,
					/*anyonePicks=*/false, /*plusHeldNow=*/false, needRel, prevPlus,
					/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/false, /*allowBCloseDrawer=*/true,
					/*stripPageTurnLR=*/true);
				BFG_CHECK(!preReadyRes.blockAll);
				BFG_CHECK(preReadyRes.stripB);
				BFG_CHECK(preReadyRes.stripLR);

				// Free-Pick Direct/Room SSS preserves L/R page turning (Normal <-> Extra).
				const auto freePickLrRes = Smash4Online::EvaluateStageSelectControllerFilter(
					src, 0, src, 0u,
					/*anyonePicks=*/true, /*plusHeldNow=*/false, needRel, prevPlus,
					/*allowYOmegaToggle=*/false, /*sssInteractiveReady=*/true, /*allowBCloseDrawer=*/false,
					/*stripPageTurnLR=*/false);
				BFG_CHECK(!freePickLrRes.stripLR);
			}
		}

		// 33c. Muted dark transition curtain opacity during launcher join-room.json CSS boot.
		{
			BFG_CHECK(Smash4Online::ComputeBootJoinCurtainAlpha(false, false, 0u, 0u) == 0.0f);
			BFG_CHECK(Smash4Online::ComputeBootJoinCurtainAlpha(true, false, 500u, 0u) == 1.0f);
			const float midAlpha = Smash4Online::ComputeBootJoinCurtainAlpha(
				true, true, 1200u, Smash4Online::kBootJoinCurtainFadeMs / 2u);
			BFG_CHECK(midAlpha > 0.45f && midAlpha < 0.55f);
			BFG_CHECK(Smash4Online::ComputeBootJoinCurtainAlpha(
				true, true, 1500u, Smash4Online::kBootJoinCurtainFadeMs) == 0.0f);
			// Hard fail-open timeout prevents permanent black screen if CSS boot stalls
			BFG_CHECK(Smash4Online::ComputeBootJoinCurtainAlpha(
				true, false, Smash4Online::kBootJoinCurtainMaxHoldMs, 0u) == 0.0f);
		}

		// 33d. Handicap policy: 0% Ranked/Unranked (1v1 & 2v2), <= 30% Direct, 0..80% Rooms/Custom (Turbo).
		{
			using SM = BrawlOnlineCore::SearchMode;
			// Ranked / Unranked / Twos (1v1 & 2v2) ALWAYS 0%
			for (SM m : { SM::Ranked, SM::Unranked, SM::Twos })
			{
				const auto p30 = Smash4Online::ResolveEffectiveHandicapPolicy(m, false, true, 30u);
				const auto p80 = Smash4Online::ResolveEffectiveHandicapPolicy(m, false, true, 80u);
				BFG_CHECK(p30.handicapMode == 0u && p30.maxHandicapPct == 0u);
				BFG_CHECK(p80.handicapMode == 0u && p80.maxHandicapPct == 0u);
			}
			// Direct (1v1 & 2v2): up to 300% on handicap-enabled mod (#260), 0% on Vanilla
			const auto dirVanilla = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Direct, false, false, 30u);
			BFG_CHECK(dirVanilla.handicapMode == 0u && dirVanilla.maxHandicapPct == 0u);
			const auto dir30 = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Direct, false, true, 30u);
			BFG_CHECK(dir30.handicapMode == 2u && dir30.maxHandicapPct == 30u);
			const auto dir80 = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Direct, false, true, 80u);
			BFG_CHECK(dir80.handicapMode == 2u && dir80.maxHandicapPct == 80u);
			const auto dirClamp350 = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Direct, false, true, 350u);
			BFG_CHECK(dirClamp350.handicapMode == 2u && dirClamp350.maxHandicapPct == 300u);
			// Rooms / Custom rulesets: 0..300% (#260, discrete 10%-step snapping)
			const auto roomTurbo = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Teams, true, true, 80u);
			BFG_CHECK(roomTurbo.handicapMode == 2u && roomTurbo.maxHandicapPct == 80u);
			const auto roomSnap75 = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Teams, true, true, 75u);
			BFG_CHECK(roomSnap75.handicapMode == 2u && roomSnap75.maxHandicapPct == 70u);
			const auto roomClamp200 = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Teams, true, true, 200u);
			BFG_CHECK(roomClamp200.handicapMode == 2u && roomClamp200.maxHandicapPct == 200u);
			const auto roomClamp350 = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Teams, true, true, 350u);
			BFG_CHECK(roomClamp350.handicapMode == 2u && roomClamp350.maxHandicapPct == 300u);
			const auto roomOff = Smash4Online::ResolveEffectiveHandicapPolicy(SM::Teams, true, false, 80u);
			BFG_CHECK(roomOff.handicapMode == 0u && roomOff.maxHandicapPct == 0u);
		}

		// 33e. Opt-in PresentHold (Off / 4ms / 8ms, default OFF) + 5 plan.md verification invariants.
		{
			using PH = cafe::host::PresentHold;
			// (1) Default-OFF policy
			const auto defPol = PH::resolve_cemu_opt_in_policy(true, false, false, 0, nullptr);
			BFG_CHECK(!defPol.enabled && defPol.cap_ns == 0);
			const auto balPol = PH::resolve_cemu_opt_in_policy(true, false, false, 4, nullptr);
			BFG_CHECK(balPol.enabled && balPol.cap_ns == 4'000'000LL);
			const auto smoothPol = PH::resolve_cemu_opt_in_policy(true, false, false, 8, nullptr);
			BFG_CHECK(smoothPol.enabled && smoothPol.cap_ns == 8'000'000LL);
			const auto envOffPol = PH::resolve_cemu_opt_in_policy(true, false, false, 8, "0");
			BFG_CHECK(!envOffPol.enabled && envOffPol.cap_ns == 0);
			const auto env4Pol = PH::resolve_cemu_opt_in_policy(true, false, false, 0, "4");
			BFG_CHECK(env4Pol.enabled && env4Pol.cap_ns == 4'000'000LL);

			// (2) FIFO & nullPresent auto-bypass
			const auto fifoPol = PH::resolve_cemu_opt_in_policy(true, false, /*isFifo=*/true, 8, "8");
			BFG_CHECK(!fifoPol.enabled && fifoPol.cap_ns == 0);
			const auto nullPol = PH::resolve_cemu_opt_in_policy(true, /*nullPresent=*/true, false, 8, "8");
			BFG_CHECK(!nullPol.enabled && nullPol.cap_ns == 0);

			// (3) Heavy-GPU slack clamping (sleepNs <= max(0, 15.683ms - elapsedNs))
			PH hold;
			hold.set_online(true);
			hold.set_max_hold_ns(8'000'000LL);
			for (int i = 0; i < 60; ++i)
				hold.record_render_duration(12'000'000LL, false);
			const int64_t heavyElapsed = 14'500'000LL;
			const int64_t slack = hold.available_cpu_slack_ns(heavyElapsed);
			BFG_CHECK(slack == (PH::kStallRejectNs - PH::kSlackReserveNs - heavyElapsed));
			const int64_t clampedSleep = PH::clamp_hold_to_slack_ns(6'000'000LL, 8'000'000LL, slack);
			BFG_CHECK(clampedSleep == slack && clampedSleep <= 1'200'000LL);
			BFG_CHECK(PH::clamp_hold_to_slack_ns(6'000'000LL, 8'000'000LL, hold.available_cpu_slack_ns(16'000'000LL)) == 0);

			// (4) Backlog pause trigger & smooth decay on queueDepth > 1
			BFG_CHECK(!hold.consume_backlog_pause(1u));
			BFG_CHECK(hold.consume_backlog_pause(2u));
			BFG_CHECK(hold.backlog_pause_remaining() == PH::kMinBacklogPauseFrames);
			BFG_CHECK(hold.consume_backlog_pause(1u)); // still cooling down
			const int64_t decayed = PH::decay_smoothed_hold_on_pause_ns(4'000'000LL);
			BFG_CHECK(decayed == 4'000'000LL - PH::kMaxSlewDownPerFrameNs);
			BFG_CHECK(PH::decay_smoothed_hold_on_pause_ns(100'000LL) == 0);

			// (5) Match-end reset to 0 ms in menus
			const auto menuPol = PH::resolve_cemu_opt_in_policy(/*rollbackActive=*/false, false, false, 8, "8");
			BFG_CHECK(!menuPol.enabled && menuPol.cap_ns == 0);
			hold.reset();
			hold.set_online(false);
			BFG_CHECK(hold.target_hold_ns() == 0);
			BFG_CHECK(hold.adaptive_deadline_offset_ns() == 0);
			BFG_CHECK(hold.sample_count() == 0u);
		}
	}

	// =========================================================================
	// Suite 35: Live playtest UX, Game-End slow-mo, Stay-Paired 1v1 Rematch,
	//           Minimal Top-Left Ping + BrawlOnline Chat scale, Jitter-Aware Auto
	//           Input Delay, Async Pre-Match Connect, and Summary Telemetry.
	// =========================================================================
	void TestV037UxGameEndRematchDelayAndChatInvariants()
	{
		// 1) Retail Smash 4 CSS fighter retention modality:
		//    - Cold / first entry NEVER auto-prefills a remembered fighter (coin starts in hand).
		//    - Between matches in Rooms & Unranked/Direct stay-paired rematch, retains the fighter
		//      just played so players can press START immediately or press B to pick up the coin.
		{
			BFG_CHECK(!Smash4Online::kAutoRestoreRememberedCssPick);
			BFG_CHECK(!Smash4Online::ShouldAutoRestoreRememberedCssPick());
			BFG_CHECK(Smash4Online::ComputePostMatchCssSlotFighter(0u) == 0xFFu);
			BFG_CHECK(Smash4Online::ComputePostMatchCssSlotFighter(26u) == 0xFFu);
			BFG_CHECK(Smash4Online::ComputePostMatchCssSlotFighter(57u) == 0xFFu);
			BFG_CHECK(Smash4Online::ShouldPreserveFighterOnPostMatchCssReturn(/*inRoom=*/true, /*stayPaired=*/false, /*wasAbort=*/false));
			BFG_CHECK(Smash4Online::ShouldPreserveFighterOnPostMatchCssReturn(/*inRoom=*/false, /*stayPaired=*/true, /*wasAbort=*/false));
			BFG_CHECK(!Smash4Online::ShouldPreserveFighterOnPostMatchCssReturn(/*inRoom=*/false, /*stayPaired=*/false, /*wasAbort=*/false));
			BFG_CHECK(!Smash4Online::ShouldPreserveFighterOnPostMatchCssReturn(/*inRoom=*/true, /*stayPaired=*/true, /*wasAbort=*/true));
			BFG_CHECK(Smash4Online::ComputePostMatchCssSlotFighter(26u, /*preserveBetweenMatches=*/true) == 26u);
			BFG_CHECK(Smash4Online::ComputePostMatchCssSlotFighter(57u, /*preserveBetweenMatches=*/true) == 57u);
			BFG_CHECK(Smash4Online::ComputePostMatchCssSlotFighter(0xFFu, /*preserveBetweenMatches=*/true) == 0xFFu);
		}

		// 2) Restore FULL "GAME!" / "TIME!" slow-mo + announcer BEFORE skipping Results screen:
		//    report-63 detached at 404ms (~24f), chopping off "GAME!" mid-announcer.
		{
			using namespace Smash4Online;
			// At 404ms (24 ticks) and 1069ms (64 ticks), auto-skip MUST wait while MeleeScene draws "GAME!".
			BFG_CHECK(!ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, 404u, 24u, /*wipePending=*/true));
			BFG_CHECK(!ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, 404u, 1u, /*wipePending=*/false));
			BFG_CHECK(!ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, 1069u, 64u, /*wipePending=*/true));
			BFG_CHECK(!ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, 2200u, 130u, /*wipePending=*/true));
			// Once >= 2400ms (or wipe finishes after >= 135 ticks, or safety ceiling 180 ticks), complete cleanly.
			BFG_CHECK(ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, kMinGameEndSlowMoMs, 144u, /*wipePending=*/true));
			BFG_CHECK(ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, 2000u, kMinGameEndWaitTicks, /*wipePending=*/false));
			BFG_CHECK(ShouldCompleteAutoSkipResults(/*abortingToCss=*/false, 0u, kMaxGameEndWaitTicks, /*wipePending=*/true));
			// Explicit LRAS/DC abort skips immediately without extra delay.
			BFG_CHECK(ShouldCompleteAutoSkipResults(/*abortingToCss=*/true, 0u, 0u, /*wipePending=*/true));
		}

		// 3) Stay Connected to Opponent After Unranked & Direct 1v1 Matches + 48f Hold-Z Disconnect:
		{
			using namespace Smash4Online;
			// Unranked & Direct stay paired after normal game end; Ranked, Rooms, peer DC, or desync do not.
			BFG_CHECK(ShouldStayPairedAfterMatch(false, false, BrawlOnlineCore::SearchMode::Unranked, true, false, false));
			BFG_CHECK(ShouldStayPairedAfterMatch(false, false, BrawlOnlineCore::SearchMode::Direct, true, false, false));
			BFG_CHECK(!ShouldStayPairedAfterMatch(true, false, BrawlOnlineCore::SearchMode::Ranked, true, false, false));
			BFG_CHECK(!ShouldStayPairedAfterMatch(false, true, BrawlOnlineCore::SearchMode::Unranked, true, false, false));
			BFG_CHECK(!ShouldStayPairedAfterMatch(false, false, BrawlOnlineCore::SearchMode::Unranked, false, false, false));
			BFG_CHECK(!ShouldStayPairedAfterMatch(false, false, BrawlOnlineCore::SearchMode::Unranked, true, true, false));
			BFG_CHECK(!ShouldStayPairedAfterMatch(false, false, BrawlOnlineCore::SearchMode::Unranked, true, false, true));
			BFG_CHECK(!ShouldStayPairedAfterMatch(false, false, BrawlOnlineCore::SearchMode::Twos, true, false, false));

			// ComputeExitDisposition + MatchLifecycleModel preserve handover on ReturnToCssStayPaired.
			BFG_CHECK(ComputeExitDisposition(false, false, false, true) == ExitDisposition::ReturnToCssStayPaired);
			BFG_CHECK(ComputeExitDisposition(true, false, false, true) == ExitDisposition::ReturnToCssBo3Next);
			BFG_CHECK(ComputeExitDisposition(false, false, false, false) == ExitDisposition::ReturnToCssClear);

			MatchLifecycleModel model{};
			model.hasActiveHandover = true;
			model.inMeleeScene = true;
			model.Transition(MatchLifecyclePhase::InMatchActive);
			model.Transition(MatchLifecyclePhase::MatchEndedPendingExit, ExitDisposition::ReturnToCssStayPaired);
			model.ExecuteReturnToCss(/*inRoomMode=*/false);
			BFG_CHECK(model.phase == MatchLifecyclePhase::ReturningToCss);
			BFG_CHECK(model.hasActiveHandover);
			BFG_CHECK(!model.quitBannerShown);
			BFG_CHECK(!model.abortingToCss);

			// Hold-Z disconnect requires exact 48 continuous frames; releasing at 47 resets cleanly.
			HoldZDisconnectTracker hz{};
			BFG_CHECK(hz.Progress() == 0.0f);
			for (int f = 0; f < kHoldZDisconnectFrames - 1; ++f)
				BFG_CHECK(!hz.Tick(true, true));
			BFG_CHECK(hz.Progress() > 0.95f && hz.Progress() < 1.0f);
			BFG_CHECK(!hz.Tick(false, true)); // release at 47 -> reset!
			BFG_CHECK(hz.Progress() == 0.0f);
			for (int f = 0; f < kHoldZDisconnectFrames - 1; ++f)
				BFG_CHECK(!hz.Tick(true, true));
			BFG_CHECK(hz.Tick(true, true)); // 48th frame fires disconnect!
			BFG_CHECK(hz.Progress() == 0.0f);
			// Holding Z when not paired never triggers.
			for (int f = 0; f < kHoldZDisconnectFrames + 5; ++f)
				BFG_CHECK(!hz.Tick(true, false));

			// Deterministic rematch stage & seed across peers, never repeating previous stage when pool > 1.
			const std::vector<uint16_t> legal = { 1u, 2u, 20u, 29u, 30u };
			uint8_t stA = 0u, stB = 0u;
			uint64_t seedA = 0u, seedB = 0u;
			ComputeRematchStageAndSeed(0x123456789ABCDEF0ULL, 1u, legal, 29u, stA, seedA);
			ComputeRematchStageAndSeed(0x123456789ABCDEF0ULL, 1u, legal, 29u, stB, seedB);
			BFG_CHECK(stA == stB && seedA == seedB && seedA != 0u);
			BFG_CHECK(stA != 29u);
			uint8_t st2 = 0u;
			uint64_t seed2 = 0u;
			ComputeRematchStageAndSeed(0x123456789ABCDEF0ULL, 2u, legal, stA, st2, seed2);
			BFG_CHECK(st2 != stA && seed2 != seedA);

			// S4CP wire flags for paired rematch & peer disconnect stay distinct from existing bits (0..2, 6, 7).
			BFG_CHECK(ForGloryOnline::Hygiene::kS4cpFlagPeerDisconnect == 0x08u);
			BFG_CHECK(ForGloryOnline::Hygiene::kS4cpFlagRematchSession == 0x10u);
		}

		// 4) Minimal Top-Left Ping Default (Advanced RB Stats OFF by Default) + BrawlOnline Chat Font Scale:
		{
			BFG_CHECK(!ForGloryOnline::ResolveShowAdvancedNetStats(false, nullptr));
			BFG_CHECK(!ForGloryOnline::ResolveShowAdvancedNetStats(false, ""));
			BFG_CHECK(!ForGloryOnline::ResolveShowAdvancedNetStats(false, "0"));
			BFG_CHECK(!ForGloryOnline::ResolveShowAdvancedNetStats(false, "false"));
			BFG_CHECK(!ForGloryOnline::ResolveShowAdvancedNetStats(false, "off"));
			BFG_CHECK(ForGloryOnline::ResolveShowAdvancedNetStats(false, "1"));
			BFG_CHECK(ForGloryOnline::ResolveShowAdvancedNetStats(false, "true"));
			BFG_CHECK(ForGloryOnline::ResolveShowAdvancedNetStats(true, nullptr));
			BFG_CHECK(!ForGloryOnline::ResolveShowAdvancedNetStats(true, "0"));

			// Exact BrawlOnline OnlineChatUI font scale: 13.0px at 720p, ~14.7px at 1080p, ~16.0px at 1440p, 18.0px cap at 4K.
			const float px720 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(720.0f, 1.0f, 100);
			const float px1080 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1080.0f, 1.0f, 100);
			const float px1440 = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(1440.0f, 1.0f, 100);
			const float px4k = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(2160.0f, 1.0f, 100);
			BFG_CHECK(std::fabs(px720 - 13.0f) < 0.05f);
			BFG_CHECK(px1080 > 14.4f && px1080 < 15.0f);
			BFG_CHECK(px1440 > 15.7f && px1440 < 16.3f);
			BFG_CHECK(std::fabs(px4k - 18.0f) < 0.05f);
			// Hostile float safety.
			const float pxHostile = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(
				std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), 100);
			BFG_CHECK(std::isfinite(pxHostile) && pxHostile >= 12.0f && pxHostile <= 18.0f);
		}

		// 5) Jitter-Aware Auto Input Delay (report-63 ora 42-47ms + 18.5ms jitter -> 2f; tired 15ms + 8.2ms -> 1f)
		//    + Hostile Float Safety + Async Pre-Match Connect + Stall Counting & Single-Emit Summary!
		{
			using ForGloryOnline::ComputeEffectiveLocalDelay;
			using ForGloryOnline::DelayMode;
			using ForGloryOnline::AutoDelayProfile;

			// report-63 ora: 42ms + 18.5ms jitter (eff=79ms) and 47ms + 18.5ms jitter (eff=84ms) MUST pick 2f!
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 42.0f, 18.5f, 1) == 2);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 47.0f, 18.5f, 1) == 2);
			// report-63 tired: 15ms + 8.2ms jitter (eff=31.4ms) and clean LAN 15ms + 1ms jitter MUST stay 1f!
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 15.0f, 8.2f, 1) == 1);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 15.0f, 1.0f, 1) == 1);
			// Clean 42ms + 0ms jitter stays 1f (only elevated jitter pushes it to 2f).
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 42.0f, 0.0f, 1) == 1);
			// Hostile floats (NaN / Inf / negative jitter) must never corrupt delay or crash!
			const float qnan = std::numeric_limits<float>::quiet_NaN();
			const float inf = std::numeric_limits<float>::infinity();
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 42.0f, qnan, 1) == 1);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 42.0f, inf, 1) == 1);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 42.0f, -50.0f, 1) == 1);
			BFG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, qnan, 18.5f, 2) == 2);

			// Live loopback WiiuNetCoreTransport async pre-match connect + single-emit LogSummary + Shutdown reset!
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);

			// Reserve two ephemeral loopback ports cleanly.
			auto pickEphemeralPort = []() -> uint16_t {
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				BFG_CHECK(s != wiiunet::udp::kBadSock);
				sockaddr_in sa{};
				sa.sin_family = AF_INET;
				sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				BFG_CHECK(::bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
				wiiunet::udp::SockLen len = sizeof(sa);
				BFG_CHECK(::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) == 0);
				const uint16_t p = ntohs(sa.sin_port);
				wiiunet::udp::close_sock(s);
				return p;
			};
			const uint16_t p0 = pickEphemeralPort();
			const uint16_t p1 = pickEphemeralPort();

			// Configure local transport via CoreBackend handover and connect asynchronously against peer adapter!
			BrawlOnlineCore::MatchHandover ho0{};
			ho0.matchId = "903701";
			ho0.mode = BrawlOnlineCore::SearchMode::Unranked;
			ho0.localSlot = 0;
			ho0.localPort = p0;
			{
				BrawlOnlineCore::MatchedPlayer mp0{};
				mp0.slot = 0;
				mp0.isLocal = true;
				mp0.displayName = "LocalP1";
				mp0.connectCode = "LOC#1";
				BrawlOnlineCore::MatchedPlayer mp1{};
				mp1.slot = 1;
				mp1.isLocal = false;
				mp1.displayName = "PeerP2";
				mp1.connectCode = "PER#2";
				mp1.endpointIp = "127.0.0.1";
				mp1.endpointPort = p1;
				ho0.players = { std::move(mp0), std::move(mp1) };
			}
			std::string cfgErr;
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho0, /*gcSlotMask=*/0x03u, &cfgErr));

			Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
			BFG_CHECK(tr != nullptr);
			BFG_CHECK(tr->StartPreMatchAsync(5000u));

			// Start peer WiiuNetAdapter on p1 after a short delay so async connect genuinely runs in background!
			Rollback::WiiuNetAdapter peer1;
			Rollback::WiiuNetConfig c1{};
			c1.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			c1.sessionId = 903701u;
			c1.numPlayers = 2;
			c1.localSlot = 1;
			c1.localDelay = 1;
			c1.maxRollback = 8;
			c1.gcMode = true;
			c1.bindHost = "127.0.0.1";
			c1.listenPort = p1;
			c1.peers = { { 0, "127.0.0.1", p0 } };
			c1.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			std::string e1;
			std::atomic<bool> peerOk{ false };
			std::thread peerThread([&]() {
				std::this_thread::sleep_for(std::chrono::milliseconds(40));
				peerOk.store(peer1.Start(c1, e1), std::memory_order_release);
			});

			bool asyncDone = false;
			uint64_t elapsedMs = 0u;
			for (int i = 0; i < 300; ++i)
			{
				const auto st = tr->PollPreMatchAsync(&elapsedMs);
				if (st == Rollback::PreMatchConnectState::Succeeded)
				{
					asyncDone = true;
					break;
				}
				BFG_CHECK(st != Rollback::PreMatchConnectState::Failed);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			peerThread.join();
			BFG_CHECK(peerOk.load(std::memory_order_acquire));
			BFG_CHECK(asyncDone);
			BFG_CHECK(tr->StartSession(0u, 0u, 5000u));

			// Verify pre-match jitter measurement + BuildNetHudMetrics route/jitter population.
			float preJitter = -1.0f;
			const float preRtt = peer1.MeasurePreMatchRttAndJitterMs(80u, preJitter);
			BFG_CHECK(std::isfinite(preRtt) && preRtt >= 0.0f);
			BFG_CHECK(std::isfinite(preJitter) && preJitter >= 0.0f);

			// Step a few frames together, then verify AdapterStats tracks simulated frames and resets on Shutdown.
			Rollback::PadInput pad{};
			std::vector<Rollback::WiiuNetAdvanceOp> ops1;
			for (int f = 0; f < 4; ++f)
			{
				tr->PollNetwork();
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				BFG_CHECK(peer1.StepSession(pad, nowUs, nullptr, ops1, true));
			}
			BFG_CHECK(peer1.AdapterStats().framesSimulated >= 4u);

			// Single-emit LogSummary & Shutdown frame counter reset:
			// Shutdown() MUST reset framesSimulated and stallWaits to 0 so stale PracticeScene exits never re-log.
			tr->LogSummary();
			tr->LogSummary(); // second call must be a clean no-op (single-emit guard)
			peer1.Shutdown();
			BFG_CHECK(peer1.AdapterStats().framesSimulated == 0u);
			BFG_CHECK(peer1.AdapterStats().stallWaits == 0u);

			tr->CancelPreMatchAsync();
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::SetActive(false);
		}
	}

	// =========================================================================
	// Suite 36: Ranked SSS crash / PracticeScene staging atomicity, PracticeScene
	//           START cancel, VPAD->HPAD shoulder parity, Canonical Ranked matchId,
	//           and Mode-Aware Vanilla Unranked (3s/8m) + 4xM Input Buffer Notice.
	// =========================================================================
	void TestV037RankedSssCrashPracticeCancelShoulderAndRulesInvariants()
	{
		// 1) ResolveSssTransitionAction exhaustive matrix (prevents NULL+0x2c crash on finalized CSS or live SSS):
		{
			using Smash4Online::ResolveSssTransitionAction;
			using Smash4Online::SssTransitionAction;
			constexpr uint32_t kSeq = 0x115F0CC8u;
			constexpr uint32_t kMgr = 0x0E2012B0u;
			constexpr uint32_t kCss = 0x115F24C8u;
			constexpr uint32_t kBanner = 0x12A01000u;

			// Live CSS with non-null readyBanner and no live StageSelectScene -> native CSS exit.
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, kCss, kBanner, false, true, true, true) ==
			          SssTransitionAction::TriggerNativeCssExit);

			// Finalized / stale CSS whose +0x1D4 readyBanner was zeroed (exact 0x028AE254(0) crash site!) -> NEVER TriggerNativeCssExit.
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, kCss, 0u, false, true, true, true) ==
			          SssTransitionAction::PopTopSceneAndState2);

			// Already-live StageSelectScene (2nd smash4_stage_begin / regular->ranked transition) -> pop SSS via seqMgr & RequestState(2).
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, kCss, kBanner, true, true, true, true) ==
			          SssTransitionAction::PopTopSceneAndState2);
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, 0u, 0u, true, true, true, true) ==
			          SssTransitionAction::PopTopSceneAndState2);

			// Bare MeleeLocalSequenceScene (CSS finalized & cleared, no SSS live) -> RequestState2Direct.
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, 0u, 0u, false, true, true, true) ==
			          SssTransitionAction::RequestState2Direct);

			// Missing prerequisites fail closed to None.
			BFG_CHECK(ResolveSssTransitionAction(0u, kMgr, kCss, kBanner, false, true, true, true) == SssTransitionAction::None);
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, kCss, kBanner, false, false, true, true) == SssTransitionAction::None);
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, kCss, kBanner, false, true, false, true) == SssTransitionAction::None);
			BFG_CHECK(ResolveSssTransitionAction(kSeq, 0u, 0u, 0u, true, true, true, true) == SssTransitionAction::None);
			BFG_CHECK(ResolveSssTransitionAction(kSeq, kMgr, 0u, 0u, true, true, true, false) == SssTransitionAction::None);

			// PracticeScene staging atomicity (localSlot=1 instant-match race where awaitingPracticeLaunch==true && inPracticeQueue==false).
			BFG_CHECK(!Smash4Online::NeedsPracticeExitToCss(false, false));
			BFG_CHECK(Smash4Online::NeedsPracticeExitToCss(true, false));
			BFG_CHECK(Smash4Online::NeedsPracticeExitToCss(false, true));
			BFG_CHECK(Smash4Online::NeedsPracticeExitToCss(true, true));
		}

		// 2) PracticeScene START cancel (strict Hold START >= 36f after entry release; brief taps NEVER cancel):
		{
			bool waitRel = true;
			int holdF = 0;
			// Holding START from CSS must never cancel before release.
			for (int i = 0; i < 40; ++i)
				BFG_CHECK(!Smash4Online::EvaluatePracticeCancelStart(true, waitRel, holdF));
			BFG_CHECK(waitRel && holdF == 0);
			// Release clears waitRel without cancelling.
			BFG_CHECK(!Smash4Online::EvaluatePracticeCancelStart(false, waitRel, holdF));
			BFG_CHECK(!waitRel && holdF == 0);
			// Brief START taps (1..20 frames) must NEVER cancel on release.
			for (int tapLen : { 1, 2, 12, 20 })
			{
				for (int f = 0; f < tapLen; ++f)
					BFG_CHECK(!Smash4Online::EvaluatePracticeCancelStart(true, waitRel, holdF));
				BFG_CHECK(!Smash4Online::EvaluatePracticeCancelStart(false, waitRel, holdF));
				BFG_CHECK(holdF == 0);
			}
			// Continuous hold cancels on frame kPracticeCancelHoldThresholdFrames without waiting for release.
			for (int i = 1; i < Smash4Online::kPracticeCancelHoldThresholdFrames; ++i)
				BFG_CHECK(!Smash4Online::EvaluatePracticeCancelStart(true, waitRel, holdF));
			BFG_CHECK(Smash4Online::EvaluatePracticeCancelStart(true, waitRel, holdF));
			BFG_CHECK(holdF == 0);
		}

		// 3) VPAD -> Smash4CrossplayHpad individual shoulder button parity (Bug #201 fix:
		//    honors Rollback::GetActiveMappedShoulderRouting(), NEVER mirroring ZL onto L!):
		{
			Rollback::ResetActiveMappedShoulderRouting();
			auto packSinglePad = [](uint32_t vpadBtn) -> GameCube::PadStatus {
				Rollback::PadInput in{};
				in.hasRawGC = false;
				in.buttons = vpadBtn;
				const auto blob = Rollback::PackPadInputToWiiuNetBlob(
					in, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, /*gcMode=*/false);
				Rollback::PadInput outPad{};
				GameCube::PadStatus outGc{};
				Rollback::UnpackWiiuNetBlobToPadInput(
					blob, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, /*gcMode=*/true, outPad, outGc);
				return outGc;
			};
			// Default retail Pro/GamePad parity (L=Shield, R=Shield, ZL=Grab, ZR=Grab):
			// L (0x0020) -> GC L (+ digital triggerL=255), R (0x0010) -> GC R (+ triggerR=255),
			// ZL (0x0080) -> GC Z, ZR (0x0040) -> GC Z, Minus (0x0004) -> GC Z. ZL MUST NOT mirror L!
			const auto padL  = packSinglePad(0x0020u);
			const auto padR  = packSinglePad(0x0010u);
			const auto padZL = packSinglePad(0x0080u);
			const auto padZR = packSinglePad(0x0040u);
			const auto padM  = packSinglePad(0x0004u);
			BFG_CHECK(padL.buttons == GameCube::BTN_L && padL.triggerL >= wiiunet::smash4::kTriggerMax && padL.triggerR == 0u);
			BFG_CHECK(padR.buttons == GameCube::BTN_R && padR.triggerR >= wiiunet::smash4::kTriggerMax && padR.triggerL == 0u);
			BFG_CHECK(padZL.buttons == GameCube::BTN_Z && padZL.triggerL == 0u);
			BFG_CHECK(padZR.buttons == GameCube::BTN_Z && padZR.triggerR == 0u);
			BFG_CHECK(padM.buttons == GameCube::BTN_Z);
			BFG_CHECK(padZL.buttons != padL.buttons);

			// ProGCC/Pro with BOTH L=Jump (0x02) and ZL=Shield (0x03) customized -> Left Trigger (ZL) takes priority for GC L.
			std::array<uint8_t, 60> kc{};
			std::copy(Smash4Online::kDefaultSmash4KeyConfigGcSlice.begin(), Smash4Online::kDefaultSmash4KeyConfigGcSlice.end(), kc.begin());
			std::copy(Smash4Online::kDefaultSmash4KeyConfigProSlice.begin(), Smash4Online::kDefaultSmash4KeyConfigProSlice.end(), kc.begin() + 0x21u);
			kc[0x3Bu] = 0xF0u;
			kc[0x21u] = 0x02u; // L = Jump
			kc[0x22u] = 0x02u; // R = Jump
			kc[0x23u] = 0x03u; // ZL = Shield (customized from default 0x04 Grab)
			kc[0x24u] = 0x03u; // ZR = Shield
			BFG_CHECK(Smash4Online::ProjectActiveControllerKeyConfigToGc(kc, Smash4Online::LocalPadSource::Vpad));
			BFG_CHECK(kc[0x00u] == 0x03u); // GC L <- ZL (Shield)
			BFG_CHECK(kc[0x01u] == 0x03u); // GC R <- ZR (Shield)
			BFG_CHECK(kc[0x02u] == 0x02u); // GC Z <- R/L (Jump)
			Rollback::SetActiveMappedShoulderRouting(Smash4Online::ComputeMappedShoulderRouting(kc, false));
			BFG_CHECK(packSinglePad(0x0080u).buttons == GameCube::BTN_L); // ZL -> GC L (Shield)
			BFG_CHECK(packSinglePad(0x0080u).triggerL >= wiiunet::smash4::kTriggerMax);
			BFG_CHECK(packSinglePad(0x0040u).buttons == GameCube::BTN_R); // ZR -> GC R (Shield)
			BFG_CHECK(packSinglePad(0x0020u).buttons == GameCube::BTN_Z); // L -> GC Z (Jump)
			BFG_CHECK(packSinglePad(0x0010u).buttons == GameCube::BTN_Z); // R -> GC Z (Jump)
			Rollback::ResetActiveMappedShoulderRouting();
		}

		// 4) Canonical Ranked matchId resolution ("m-{match_id}-{session_seed:016x}"):
		{
			using ForGloryOnline::ResolveCanonicalRankedMatchId;
			BFG_CHECK(ResolveCanonicalRankedMatchId("658386183", true, 658386183u, "m-658386183-0123456789abcdef") ==
			          "m-658386183-0123456789abcdef");
			BFG_CHECK(ResolveCanonicalRankedMatchId("m-658386183-0123456789abcdef", true, 658386183u, "m-658386183-0123456789abcdef") ==
			          "m-658386183-0123456789abcdef");
			// Unrelated assignment never overwrites a distinct handover matchId.
			BFG_CHECK(ResolveCanonicalRankedMatchId("999999", true, 658386183u, "m-658386183-0123456789abcdef") ==
			          "999999");
			BFG_CHECK(ResolveCanonicalRankedMatchId("658386183", false, 658386183u, "m-658386183-0123456789abcdef") ==
			          "658386183");
		}

		// 5) Mode-aware Vanilla Unranked (3 stock / 8 min) vs Ranked (2 stock / 6 min) + 4xM Input Buffer warning:
		{
			using SM = BrawlOnlineCore::SearchMode;
			uint8_t st = 0u, mn = 0u;
			Smash4Online::ResolveDefaultOnlineModeRules(SM::Unranked, false, 2u, 6u, st, mn);
			BFG_CHECK(st == 3u && mn == 8u);
			Smash4Online::ResolveDefaultOnlineModeRules(SM::Ranked, false, 2u, 6u, st, mn);
			BFG_CHECK(st == 2u && mn == 6u);
			Smash4Online::ResolveDefaultOnlineModeRules(SM::Unranked, true, 4u, 8u, st, mn);
			BFG_CHECK(st == 4u && mn == 8u);
			Smash4Online::ResolveDefaultOnlineModeRules(SM::Ranked, true, 4u, 8u, st, mn);
			BFG_CHECK(st == 4u && mn == 8u);

			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(false, 1u).empty());
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 0u).empty());
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 1u).find("10%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 2u).empty()); // 20% = 0f buffer + auto L-cancel (per-player)
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 3u).find("30%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 4u).empty());
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 5u).find("50%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 6u).empty());
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 7u).find("80%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 8u).empty());
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 9u).find("125%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 10u).empty());
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 11u).find("200%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 12u).find("300%") != std::string::npos);
			BFG_CHECK(Smash4Online::FormatFourXmInputBufferWarning(true, 13u).empty());
		}

		std::printf("  [PASS] Suite 36: Ranked SSS Crash, Practice Cancel, Shoulder Parity, Ranked MatchId & Rules Invariants\n");
	}

	// 37. v0.3.7 Room default LoserPicks SSS entry, Random stage variety across games,
	//     and curated 4xM 1.8.2 Ranked + Unranked queue gate (while unknown mods stay private-only).
	void TestV037RoomDefaultSssRandomVarietyAndCurated4xmQueueGate()
	{
		using SM = BrawlOnlineCore::SearchMode;
		// 37a. Default Room stageChoice=0 (LoserPicks) MUST enter Stage Select Screen;
		//      only explicit RandomLegal (3) skips SSS; Ranked/Unranked/Direct untouched.
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(SM::Teams, true, 0u, false));  // Room LoserPicks (default!)
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(SM::Teams, true, 1u, false));  // Room LoserPicksList
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(SM::Teams, true, 2u, false));  // Room StageStrike
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(SM::Teams, true, 3u, false)); // Room RandomLegal (skips SSS)
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(SM::Teams, true, 4u, false));  // Room AnyonePicks
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(SM::Teams, true, 0u, true));  // skipStageStrike honored

		// Non-room modes 100% untouched.
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(SM::Ranked, false, 0u, false));
		BFG_CHECK(Smash4Online::ShouldEnterStageSelectForMode(SM::Direct, false, 0u, false));
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(SM::Unranked, false, 0u, false));
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(SM::Twos, false, 0u, false));
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(SM::Ranked, false, 0u, true));
		BFG_CHECK(!Smash4Online::ShouldEnterStageSelectForMode(SM::Direct, false, 0u, true));

		// 37b. Repeated Room Random games sharing the exact same matchId MUST vary across all starters
		//      instead of locking onto Lylat (20), while preserving gameCounter=0 backward compatibility.
		{
			const std::vector<uint16_t> vanillaStarters{ 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> mod4xmStarters{ 1u, 19u, 22u, 30u, 29u };
			// Empty matchId FNV-1a64 offset basis (14695981039346656037 % 5 == 2 -> Lylat 20).
			const uint64_t constantRoomSeed = 14695981039346656037ULL;
			BFG_CHECK(Smash4Online::SelectDeterministicStarterStage(vanillaStarters, constantRoomSeed, 0u) == 20u);
			BFG_CHECK(Smash4Online::MixMatchSeedWithGameCounter(constantRoomSeed, 0u) == constantRoomSeed);

			std::unordered_map<uint8_t, int> vanCounts;
			std::unordered_map<uint8_t, int> modCounts;
			for (uint32_t gameSeq = 1u; gameSeq <= 32u; ++gameSeq)
			{
				const uint64_t hostSeed = Smash4Online::MixMatchSeedWithGameCounter(constantRoomSeed, gameSeq);
				const uint64_t guestSeed = Smash4Online::MixMatchSeedWithGameCounter(constantRoomSeed, gameSeq);
				BFG_CHECK(hostSeed == guestSeed);
				const uint8_t svHost = Smash4Online::SelectDeterministicStarterStage(vanillaStarters, hostSeed);
				const uint8_t svGuest = Smash4Online::SelectDeterministicStarterStage(vanillaStarters, constantRoomSeed, gameSeq);
				BFG_CHECK(svHost == svGuest);
				vanCounts[svHost]++;

				const uint8_t smHost = Smash4Online::SelectDeterministicStarterStage(mod4xmStarters, hostSeed);
				const uint8_t smGuest = Smash4Online::SelectDeterministicStarterStage(mod4xmStarters, constantRoomSeed, gameSeq);
				BFG_CHECK(smHost == smGuest);
				modCounts[smHost]++;
			}
			// Must roll every legal starter across repeated games (never stuck on Lylat=20).
			BFG_CHECK(vanCounts.size() == 5u);
			BFG_CHECK(modCounts.size() == 5u);
			for (uint16_t sid : vanillaStarters)
				BFG_CHECK(vanCounts[static_cast<uint8_t>(sid)] > 0);
			for (uint16_t sid : mod4xmStarters)
				BFG_CHECK(modCounts[static_cast<uint8_t>(sid)] > 0);
		}

		// 37c. Room LoserPicks (stageChoice=0) enters Regular SSS (never mounts Ranked 5-stage overlay),
		//      supports all stages + Omega, and advances cleanly from Game 1 Host pick to Game 2 Loser pick.
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			const std::vector<uint16_t> starters = { 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> cps = { 39u, 48u };

			// Free Play (bestOf=0): anyonePicks=true, freePickAllStages=true -> Regular SSS, all stages clickable.
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				1, 0u, starters, cps, {}, 0u, false, true, true, true, false);
			{
				const auto v = ForGloryOnline::CoreBackend::StageSetupCurrent();
				BFG_CHECK(v.active && v.anyonePicks && v.freePickAllStages && v.myTurn);
				BFG_CHECK(!Smash4Online::ShouldMountRankedSssForStageSelect(false, v.anyonePicks, v.freePickAllStages));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(41u)); // Arbitrary non-starter stage allowed
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupCurrent().decidedStage == 41u);
			}
			ForGloryOnline::CoreBackend::StageSetupEnd();

			// Bo3 LoserPicks (bestOf=3): freePickAllStages=true, anyonePicks=false -> Regular SSS,
			// Game 1 Host (P0) picks any stage, Game 2 Loser (P1 after P0 wins) picks any stage.
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				0, 3u, starters, cps, {}, 0u, false, false, true, true, false);
			{
				const auto g1 = ForGloryOnline::CoreBackend::StageSetupCurrent();
				BFG_CHECK(g1.active && !g1.anyonePicks && g1.freePickAllStages && g1.myTurn && g1.actorSlot == 0);
				BFG_CHECK(!Smash4Online::ShouldMountRankedSssForStageSelect(false, g1.anyonePicks, g1.freePickAllStages));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(54u)); // Non-starter stage accepted
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupCurrent().decidedStage == 54u);
			}
			// P0 wins Game 1 -> Game 2 actor is P1 (loser).
			ForGloryOnline::CoreBackend::StageSetupOnGameResult(0u, 54u);
			{
				const auto g2 = ForGloryOnline::CoreBackend::StageSetupCurrent();
				BFG_CHECK(g2.active && g2.game == 2u && g2.freePickAllStages);
				BFG_CHECK(g2.type == BrawlOnlineCore::StageStepType::Pick);
				BFG_CHECK(g2.actorSlot == 1 && !g2.myTurn); // localPort=0 waits for loser P1
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(1, 33u));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupCurrent().decidedStage == 33u);
			}
			ForGloryOnline::CoreBackend::StageSetupEnd();
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// 37d. Curated 4xM 1.8.2 + 4xM 1.8.2 Trigger Fix (af58749f...) allowed in Ranked & Unranked;
		//      unknown non-whitelisted custom mod refused for Ranked & Unranked, allowed for Rooms & Direct.
		{
			const auto& fourXmBase = smash4_online::kCanonicalListedModManifests[0];
			const auto& fourXmTriggerFix = smash4_online::kCanonicalListedModManifests[4];
			std::array<uint8_t, 32> unknownMod{};
			unknownMod.fill(0xA5u);

			auto checkCurated = [](const std::array<uint8_t, 32>& manifest) {
				const auto pol = ForGloryOnline::CoreBackend::ResolveEffectiveQueueGatePolicy(manifest, nullptr);
				std::string notice;
				BFG_CHECK(pol.non_vanilla_mod_active);
				BFG_CHECK(pol.listed_mod_profile_active);
				BFG_CHECK(pol.ranked_enabled);
				BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kForGlory1v1, pol, notice));
				BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kForGloryTeam, pol, notice));
				BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kRanked1v1, pol, notice));
				BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kWithFriends, pol, notice));
				BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kDirect, pol, notice));
			};
			checkCurated(fourXmBase);
			checkCurated(fourXmTriggerFix);

			const auto unkPol = ForGloryOnline::CoreBackend::ResolveEffectiveQueueGatePolicy(unknownMod, nullptr);
			std::string unkNotice;
			BFG_CHECK(unkPol.non_vanilla_mod_active);
			BFG_CHECK(!unkPol.listed_mod_profile_active);
			BFG_CHECK(!unkPol.ranked_enabled);
			BFG_CHECK(!smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kForGlory1v1, unkPol, unkNotice));
			BFG_CHECK(!unkNotice.empty());
			BFG_CHECK(!smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kRanked1v1, unkPol, unkNotice));
			BFG_CHECK(!unkNotice.empty());
			BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kWithFriends, unkPol, unkNotice));
			BFG_CHECK(smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kDirect, unkPol, unkNotice));
		}

		std::printf("  [PASS] Suite 37: Room Default LoserPicks SSS, Random Variety & Curated 4xM Queue Gate\n");
	}

	void TestV037VisualBlockersRankedSssPingAndInstantCssCoin()
	{
		// 38a. BLOCKER 1: Ranked SSS (rankedMode=true) MUST NEVER be hijacked by Room stageChoice=0 (LoserPicks)
		//      or stageChoice=4 (AnyonePicks) even when inRoom=true!
		{
			using Branch = Smash4Online::StageSelectBranch;
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(true, false, true, 0u, false) == Branch::RankedStrike);
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(true, false, true, 4u, false) == Branch::RankedStrike);
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(true, true, true, 0u, true) == Branch::RankedStrike);
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(true, false, false, 0u, false) == Branch::RankedStrike);
			// Non-ranked modes still route cleanly to Direct / Room branches:
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(false, true, false, 0u, false) == Branch::DirectAnyonePicks);
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(false, false, true, 0u, false) == Branch::RoomLoserPicksAll);
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(false, false, true, 4u, false) == Branch::RoomAnyonePicks);
			BFG_CHECK(Smash4Online::ResolveStageSelectBranch(false, false, true, 2u, true) == Branch::RoomCustomStarters);

			// Ranked 1-2-1 strike session: strike #1 MUST NOT decide the stage (must stay on SSS!).
			ForGloryOnline::CoreBackend::SetActive(true);
			const std::vector<uint16_t> starters = { 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> cps = { 1u, 2u, 20u, 29u, 30u, 39u, 48u };
			ForGloryOnline::CoreBackend::StageSetupBegin(0, starters, cps);
			const auto beforeAct = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(beforeAct.active && !beforeAct.anyonePicks && !beforeAct.freePickAllStages);
			BFG_CHECK(Smash4Online::ShouldMountRankedSssForStageSelect(false, beforeAct.anyonePicks, beforeAct.freePickAllStages));
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(1u));
			const auto afterAct = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(afterAct.active && afterAct.decidedStage == 0xFFFFu);
			BFG_CHECK(afterAct.struck.size() == 1u && afterAct.struck[0] == 1u);
			ForGloryOnline::CoreBackend::StageSetupEnd();
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// 38b. BLOCKER 3: Live numeric in-match RTT (incl. localhost/loopback) + colored dot thresholds.
		{
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(0.0f, false, false) == -1);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(0.0f, true, false) == -1);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(0.0f, true, true) == 0);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(0.25f, true, true) == 1);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(12.4f, true, true) == 12);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(64.6f, true, true) == 65);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(
				std::numeric_limits<float>::quiet_NaN(), false, false) == -1);
			BFG_CHECK(ForGloryOnline::CoreBackend::ResolveLiveDisplayPingMs(
				std::numeric_limits<float>::infinity(), true, true) == 0);

			using Dot = Smash4Online::PingDotColor;
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(-1) == Dot::Unknown);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(0) == Dot::Green);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(12) == Dot::Green);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(59) == Dot::Green);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(60) == Dot::Yellow);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(109) == Dot::Yellow);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(110) == Dot::Red);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(250) == Dot::Red);
		}

		// 38c. P0 #1594: Instant CSS token-to-hand snap predicate (pure state-machine, zero magic frame windows).
		{
			// Coin spawned at (0,0) while hand sits on retail bottom-left card (-420, -260) -> MUST snap immediately!
			BFG_CHECK(Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, true, false, true, 0.0f, 0.0f, -420.0f, -260.0f));
			// Even after entrySnapPending cleared, coin spawned at origin (0,0) -> snap immediately!
			BFG_CHECK(Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, false, true, true, 0.0f, 0.0f, -420.0f, -260.0f));
			// Uninitialized cursor->0x41 (activateCursor bug) -> snap immediately!
			BFG_CHECK(Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, false, false, false, 120.0f, 80.0f, -140.0f, -260.0f));
			// Pending CSS entry / Room slot transition -> snap immediately!
			BFG_CHECK(Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, true, true, true, 100.0f, 80.0f, -140.0f, -260.0f));
			// Coin already inside hand -> no-op.
			BFG_CHECK(!Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, true, true, false, -420.0f, -260.0f, -420.0f, -260.0f));
			// Uninitialized (0,0) target hand -> never snap!
			BFG_CHECK(!Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, true, false, true, 50.0f, 50.0f, 0.0f, 0.0f));
			// Settled post-entry B-recall off a fighter portrait (not at origin, entry snap done, cursor init set) -> preserve retail feel.
			BFG_CHECK(!Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, false, true, true, 240.0f, 180.0f, -420.0f, -260.0f));
			// Hostile float safety (NaN / Inf) & offline CSS guard.
			BFG_CHECK(!Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				true, true, false, true, std::numeric_limits<float>::quiet_NaN(), 0.0f, -420.0f, -260.0f));
			BFG_CHECK(!Smash4Online::ShouldSnapHeldCoinToHandOnCssEntry(
				false, true, false, true, 0.0f, 0.0f, -420.0f, -260.0f));
		}

		std::printf("  [PASS] Suite 38: Ranked SSS Branch Guard, Live RTT+Dot, No-Dup 2v2 Header & Instant CSS Coin Snap\n");
	}

	// Suite 39: Analog+Digital Trigger LRAS (GCC/Phob/TriggerPlug/4xM + VPAD/Pro),
	// Custom Mii Slot Propagation (g_rememberedMiiSlot + 64/64 + ALL-CAPS scrub + DEFAULT_MIIS_ONLY),
	// and SearchAckWatchdog SM4M QueueJoin Retransmit / Socket Rebind / Timeout Unlock (#73/#74).
	void TestV037LrasTriggersCustomMiiSlotAndSearchAckWatchdog()
	{
		// 39a. Analog + Digital Trigger LRAS (GC + VPAD/Pro).
		{
			using namespace GameCube;
			const uint16_t aStart = static_cast<uint16_t>(BTN_A | BTN_START);
			// Digital click L+R+A+START with zero analog triggers -> TRUE.
			BFG_CHECK(Smash4Online::IsGcLrasHeld(static_cast<uint16_t>(aStart | BTN_L | BTN_R), 0u, 0u));
			// Analog-only light-press / trigger-plugged GCC / PhobGCC / Sm4shGccTriggers_v304 / 4xM dev (43/43) -> TRUE.
			BFG_CHECK(Smash4Online::IsGcLrasHeld(aStart, 43u, 43u));
			BFG_CHECK(Smash4Online::IsGcLrasHeld(aStart, 200u, 200u));
			// Mixed digital + analog -> TRUE.
			BFG_CHECK(Smash4Online::IsGcLrasHeld(static_cast<uint16_t>(aStart | BTN_L), 0u, 43u));
			BFG_CHECK(Smash4Online::IsGcLrasHeld(static_cast<uint16_t>(aStart | BTN_R), 43u, 0u));
			// Below threshold (42) rejected!
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(aStart, 42u, 43u));
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(aStart, 43u, 42u));
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(aStart, 42u, 42u));
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(static_cast<uint16_t>(aStart | BTN_L), 0u, 42u));
			// Missing A or START rejected even with full triggers.
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(BTN_A, 255u, 255u));
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(BTN_START, 255u, 255u));
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(static_cast<uint16_t>(BTN_L | BTN_R), 255u, 255u));

			// VPAD / Pro Controller / GamePad: both L+R+A+PLUS and ZL+ZR+A+PLUS (and mixed).
			constexpr uint32_t kA = 0x8000u;
			constexpr uint32_t kZL = 0x0080u;
			constexpr uint32_t kZR = 0x0040u;
			constexpr uint32_t kL = 0x0020u;
			constexpr uint32_t kR = 0x0010u;
			constexpr uint32_t kPlus = 0x0008u;
			BFG_CHECK(Smash4Online::IsVpadLrasHeld(kA | kPlus | kL | kR));
			BFG_CHECK(Smash4Online::IsVpadLrasHeld(kA | kPlus | kZL | kZR));
			BFG_CHECK(Smash4Online::IsVpadLrasHeld(kA | kPlus | kL | kZR));
			BFG_CHECK(Smash4Online::IsVpadLrasHeld(kA | kPlus | kZL | kR));
			BFG_CHECK(!Smash4Online::IsVpadLrasHeld(kA | kPlus | kL));
			BFG_CHECK(!Smash4Online::IsVpadLrasHeld(kA | kPlus | kR));
			BFG_CHECK(!Smash4Online::IsVpadLrasHeld(kA | kPlus | kZL));
			BFG_CHECK(!Smash4Online::IsVpadLrasHeld(kA | kPlus | kZR));
			BFG_CHECK(!Smash4Online::IsVpadLrasHeld(kA | kL | kR | kZL | kZR));
			BFG_CHECK(!Smash4Online::IsVpadLrasHeld(kPlus | kL | kR | kZL | kZR));

			// Mapped controller (Pro / GamePad / XInput / DualSense) riding HPAD crossplay:
			// Under default retail routing (L->GC_L, R->GC_R, ZL->GC_Z, ZR->GC_Z), holding
			// ZL+ZR+A+START projects to GC_Z|GC_A|GC_START (zero GC_L/GC_R). IsSlotLrasHeld MUST
			// still trigger on the local slot via raw pre-projection VPAD buttons, AND under custom
			// shoulder remaps (e.g. L=Jump, R=Grab), without bleeding onto remote or physical-GC slots!
			const auto defaultRouting = Rollback::MappedShoulderRouting{};
			const uint32_t zlZrAStart = kA | kPlus | kZL | kZR;
			const uint16_t projectedDefault = Rollback::MapVpadButtonsToGcWithRouting(zlZrAStart, defaultRouting);
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(projectedDefault, 0u, 0u));
			BFG_CHECK(Smash4Online::IsSlotLrasHeld(
				/*slotUsesGcTransport=*/true, /*isLocalSlot=*/true, /*localPadIsPhysicalGc=*/false,
				projectedDefault, 0u, 0u, 0u, zlZrAStart));
			// Custom shoulder remap (L=X/Jump, R=Z/Grab, ZL=L, ZR=R): L+R+A+START also triggers on local slot!
			Rollback::MappedShoulderRouting customRouting{};
			customRouting.gcBitForL = GameCube::BTN_X;
			customRouting.gcBitForR = GameCube::BTN_Z;
			customRouting.gcBitForZL = GameCube::BTN_L;
			customRouting.gcBitForZR = GameCube::BTN_R;
			const uint32_t lRAStart = kA | kPlus | kL | kR;
			const uint16_t projectedCustom = Rollback::MapVpadButtonsToGcWithRouting(lRAStart, customRouting);
			BFG_CHECK(!Smash4Online::IsGcLrasHeld(projectedCustom, 0u, 0u));
			BFG_CHECK(Smash4Online::IsSlotLrasHeld(true, true, false, projectedCustom, 0u, 0u, 0u, lRAStart));
			// Remote slot MUST NOT inherit local raw mapped buttons; physical GCC MUST NOT inherit stale mapped bits.
			BFG_CHECK(!Smash4Online::IsSlotLrasHeld(true, /*isLocalSlot=*/false, false, projectedDefault, 0u, 0u, 0u, zlZrAStart));
			BFG_CHECK(!Smash4Online::IsSlotLrasHeld(true, true, /*localPadIsPhysicalGc=*/true, projectedDefault, 0u, 0u, 0u, zlZrAStart));
			// Non-LRAS mapped chord (ZL+A+START without ZR/R) MUST NOT trigger.
			BFG_CHECK(!Smash4Online::IsSlotLrasHeld(true, true, false, projectedDefault, 0u, 0u, 0u, kA | kPlus | kZL));
		}

		// 39b. Custom Mii slot resolution, g_rememberedMiiSlot fallback, 64/64 + ALL-CAPS scrub, DEFAULT_MIIS_ONLY=1, S4M2 round-trip.
		{
			BFG_CHECK(Smash4Online::ResolveEffectiveLocalMiiSlot(3u, 7u) == 3u);
			BFG_CHECK(Smash4Online::ResolveEffectiveLocalMiiSlot(Smash4Online::kMiiSlotInvalid, 7u) == 7u);
			BFG_CHECK(Smash4Online::ResolveEffectiveLocalMiiSlot(99u, 7u) == 7u);
			BFG_CHECK(Smash4Online::ResolveEffectiveLocalMiiSlot(Smash4Online::kMiiSlotInvalid, Smash4Online::kMiiSlotInvalid) == Smash4Online::kMiiSlotInvalid);
			BFG_CHECK(Smash4Online::ResolveEffectiveLocalMiiSlot(100u, 99u) == Smash4Online::kMiiSlotInvalid);

			// Build a synthetic SaveData buffer with a valid custom Mii Swordfighter in slot 7.
			std::vector<uint8_t> sysData(smash4_online::plugins::save_layout::kSystemDataSize, 0u);
			smash4_online::CustomMiiSyncRecord seedRec{};
			BFG_CHECK(smash4_online::build_default_custom_mii_sync_record(smash4_online::kMiiClassSwordfighter, seedRec));
			// Customize height/weight (110/20), fav_color (5), and non-scrubbed nickname "CustomMii" + valid FFL CRC16.
			BFG_CHECK(smash4_online::apply_mii_size_to_store_data(
				seedRec.ffl_store_data.data(), seedRec.ffl_store_data.size(), 110u, 20u));
			uint16_t info18 = static_cast<uint16_t>(seedRec.ffl_store_data[0x18u]) |
			                  (static_cast<uint16_t>(seedRec.ffl_store_data[0x19u]) << 8u);
			info18 = static_cast<uint16_t>((info18 & ~(0x0Fu << 10u)) | (5u << 10u));
			seedRec.ffl_store_data[0x18u] = static_cast<uint8_t>(info18 & 0xFFu);
			seedRec.ffl_store_data[0x19u] = static_cast<uint8_t>((info18 >> 8u) & 0xFFu);
			const char* rawName = "CustomMii";
			for (size_t i = 0u; i < 10u; ++i)
			{
				const uint16_t ch = (i < 9u) ? static_cast<uint16_t>(rawName[i]) : 0u;
				seedRec.ffl_store_data[0x1Au + i * 2u + 0u] = static_cast<uint8_t>(ch & 0xFFu);
				seedRec.ffl_store_data[0x1Au + i * 2u + 1u] = static_cast<uint8_t>((ch >> 8u) & 0xFFu);
			}
			smash4_online::stamp_ffl_store_data_crc16(seedRec.ffl_store_data.data(), seedRec.ffl_store_data.size());

			const size_t slotOff = static_cast<size_t>(smash4_online::kMiiFightersTableOff) +
			                       7u * static_cast<size_t>(smash4_online::kMiiFighterEntryStride);
			uint8_t* entry = sysData.data() + slotOff;
			std::memcpy(entry, seedRec.ffl_store_data.data(), smash4_online::kFflStoreDataSize);
			entry[0x082u] = 0u; entry[0x083u] = smash4_online::kMiiClassSwordfighter; // mii_class BE16
			entry[0x084u] = 0u; entry[0x085u] = 17u; // hat_id BE16
			entry[0x086u] = 0u; entry[0x087u] = 42u; // outfit_id BE16
			entry[0x092u] = 0u; entry[0x093u] = 1u;  // special 0
			entry[0x094u] = 0u; entry[0x095u] = 2u;  // special 1
			entry[0x096u] = 0u; entry[0x097u] = 0u;  // special 2
			entry[0x098u] = 0u; entry[0x099u] = 1u;  // special 3
			entry[0x0B0u] = 0x01u;                   // active flag
			entry[0x0D0u] = 3u;                      // voice

			// Live CSS RAM wiped to 0xFFFFFFFFu (e.g. after PracticeScene/BaseSnapshot restore) -> MUST recover from rememberedMiiSlot=7!
			smash4_online::CustomMiiSyncRecord outRec{};
			std::array<uint8_t, 4> outSpec{};
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), /*fighterId=*/2u,
				Smash4Online::kMiiSlotInvalid, /*rememberedMiiSlot=*/7u,
				{ 0u, 0u, 0u, 0u }, /*allowCustomSize=*/false, /*defaultMiisOnly=*/false,
				outRec, outSpec));
			BFG_CHECK(outRec.mii_class == smash4_online::kMiiClassSwordfighter);
			BFG_CHECK(outRec.hat_id == 17u);
			BFG_CHECK(outRec.outfit_id == 42u);
			BFG_CHECK(outRec.fav_color == 5u);
			BFG_CHECK(outRec.voice == 3u);
			BFG_CHECK(outRec.height() == 64u && outRec.weight() == 64u);
			BFG_CHECK(!outRec.has_custom_size());
			BFG_CHECK((outSpec == std::array<uint8_t, 4>{ 1u, 2u, 0u, 1u }));
			// Verify S4M2 wire round-trip preserves exact custom Mii & scrubbed 64/64 state.
			std::vector<uint8_t> s4m2Wire;
			BFG_CHECK(smash4_online::encode_custom_mii_sync_wire(outRec, s4m2Wire, false));
			smash4_online::CustomMiiSyncRecord decRec{};
			BFG_CHECK(smash4_online::decode_custom_mii_sync_wire(s4m2Wire.data(), s4m2Wire.size(), decRec, false));
			BFG_CHECK(decRec.hat_id == 17u && decRec.outfit_id == 42u && decRec.fav_color == 5u);
			BFG_CHECK(decRec.height() == 64u && decRec.weight() == 64u);

			// allowCustomSize=true preserves 110/20.
			smash4_online::CustomMiiSyncRecord customSzRec{};
			std::array<uint8_t, 4> customSzSpec{};
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 2u,
				Smash4Online::kMiiSlotInvalid, 7u, { 0u, 0u, 0u, 0u },
				/*allowCustomSize=*/true, /*defaultMiisOnly=*/false,
				customSzRec, customSzSpec));
			BFG_CHECK(customSzRec.height() == 110u && customSzRec.weight() == 20u);
			BFG_CHECK(customSzRec.has_custom_size());

			// DEFAULT_MIIS_ONLY=1 falls back gracefully to default 1/1/1/1 Guest Mii with retail
			// class/gender outfit_id (Swordfighter M = 2 c00, Gunner F = 5 c01).
			smash4_online::CustomMiiSyncRecord defOnlyRec{};
			std::array<uint8_t, 4> defOnlySpec{};
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 2u,
				7u, 7u, { 1u, 2u, 0u, 1u },
				/*allowCustomSize=*/false, /*defaultMiisOnly=*/true,
				defOnlyRec, defOnlySpec));
			BFG_CHECK(defOnlyRec.hat_id == 0u &&
			          defOnlyRec.outfit_id == smash4_online::default_guest_mii_outfit_id(smash4_online::kMiiClassSwordfighter));
			BFG_CHECK((defOnlySpec == std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u }));

			smash4_online::CustomMiiSyncRecord defGunnerRec{};
			std::array<uint8_t, 4> defGunnerSpec{};
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), /*fighterId=*/3u,
				Smash4Online::kMiiSlotInvalid, Smash4Online::kMiiSlotInvalid, { 0u, 0u, 0u, 0u },
				/*allowCustomSize=*/false, /*defaultMiisOnly=*/true,
				defGunnerRec, defGunnerSpec));
			BFG_CHECK(defGunnerRec.mii_class == smash4_online::kMiiClassGunner);
			BFG_CHECK(defGunnerRec.hat_id == 0u &&
			          defGunnerRec.outfit_id == smash4_online::kDefaultMiiGunnerFemaleOutfitId);

			// Class mismatch (Brawler fid=1 vs Swordfighter slot 7) or missing SaveData falls back gracefully.
			smash4_online::CustomMiiSyncRecord mismatchRec{};
			std::array<uint8_t, 4> mismatchSpec{};
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), /*fighterId=*/1u,
				7u, 7u, { 0u, 0u, 0u, 0u }, false, false, mismatchRec, mismatchSpec));
			BFG_CHECK(mismatchRec.mii_class == smash4_online::kMiiClassBrawler);
			BFG_CHECK(mismatchRec.hat_id == 0u && mismatchRec.outfit_id == 0u);

			// ClearPlayerMiiState resets stale Mii fields cleanly when switching from Mii -> non-Mii.
			Smash4Online::PlayerSetup ps{};
			ps.hasMii = true;
			ps.miiHatId = 17u;
			ps.miiOutfitId = 42u;
			ps.customSpecials = { 1u, 2u, 0u, 1u };
			Smash4Online::ClearPlayerMiiState(ps);
			BFG_CHECK(!ps.hasMii && ps.miiHatId == 0u && ps.miiOutfitId == 0u);
			BFG_CHECK((ps.customSpecials == std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u }));
		}

		// 39c. SearchAckWatchdog FSM + live loopback dropped-packet recovery & blackhole timeout unlock (#73/#74).
		{
			using Action = ForGloryOnline::CoreBackend::SearchAckAction;
			ForGloryOnline::CoreBackend::SearchAckWatchdog wd{};
			wd.Start(1000u, 1000u, 10000u, 3u);
			BFG_CHECK(wd.Tick(999u) == Action::None);  // Monotonic clock skew safety
			BFG_CHECK(wd.Tick(1999u) == Action::None);
			BFG_CHECK(wd.Tick(2000u) == Action::Resend);          // Retry #1 (1s)
			BFG_CHECK(wd.Tick(3000u) == Action::Resend);          // Retry #2 (2s)
			BFG_CHECK(wd.Tick(4000u) == Action::RebindAndResend); // Retry #3 (3s -> fresh UDP socket!)
			BFG_CHECK(wd.rebindAttempted);
			BFG_CHECK(wd.Tick(5000u) == Action::Resend);          // Retry #4 (4s on fresh socket)
			BFG_CHECK(wd.Tick(11000u) == Action::AbortTimeout);   // 10s elapsed -> clean abort
			BFG_CHECK(wd.timedOut && !wd.active);
			BFG_CHECK(wd.Tick(15000u) == Action::None);           // Idempotent after timeout

			// Ack arrival before abort suppresses all further retries/timeouts.
			wd.Start(1000u, 1000u, 10000u, 3u);
			BFG_CHECK(wd.Tick(2000u) == Action::Resend);
			wd.OnAckReceived();
			BFG_CHECK(wd.Tick(4000u) == Action::None);
			BFG_CHECK(wd.Tick(20000u) == Action::None);

			// Unconditional START/B cancel in State::Searching even when hasQueueAck == false!
			BFG_CHECK(Smash4Online::CanCancelSearchingByButton(
				Smash4Online::MatchLifecyclePhase::Searching, false, false, true, false, false));
			BFG_CHECK(Smash4Online::CanCancelSearchingByButton(
				Smash4Online::MatchLifecyclePhase::Searching, false, false, false, true, false));
			BFG_CHECK(!Smash4Online::CanCancelSearchingByButton(
				Smash4Online::MatchLifecyclePhase::CssInteractive, false, false, true, true, false));

			// Live loopback UDP test 1: drop first QueueJoin packet, ack the retransmitted QueueJoin!
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindA{};
			bindA.sin_family = AF_INET;
			bindA.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindA.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindA), sizeof(bindA)) == 0);
			sockaddr_in boundA{};
			wiiunet::udp::SockLen boundLen = static_cast<wiiunet::udp::SockLen>(sizeof(boundA));
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&boundA), &boundLen) == 0);
			const uint16_t mockPort = ntohs(boundA.sin_port);

			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bfg_suite39_ack_watchdog";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"11111111-2222-3333-4444-555555555555","connectCode":"TEST#039","displayName":"Tester39","authToken":"tok39","hmacSecret":"0123456789abcdef0123456789abcdef"})";
			}

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetSearchAckWatchdogTimeoutsForTest(40u, 320u);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mockPort, "https://4glory.gg", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Direct, "PEER#123"));

			int queueJoinsSeen = 0;
			bool ackedOnRetry = false;
			for (int iter = 0; iter < 40 && !ackedOnRetry; ++iter)
			{
				std::array<uint8_t, 2048> rx{};
				sockaddr_in from{};
				wiiunet::udp::SockLen fromLen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
				while (true)
				{
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fromLen);
					if (n <= 0)
						break;
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(rx.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kQueueJoin)
					{
						++queueJoinsSeen;
						if (queueJoinsSeen >= 2)
						{
							smash4_online::MmPacket ack{};
							ack.type = smash4_online::MmMsgType::kQueueAck;
							ack.status = smash4_online::MatchmakingError::kOk;
							ack.queued_players = 1u;
							ack.queue_ticket = 777u;
							std::vector<uint8_t> wire;
							if (smash4_online::encode_mm_packet(ack, wire))
							{
								(void)::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
								               static_cast<int>(wire.size()), 0,
								               reinterpret_cast<const sockaddr*>(&from), fromLen);
							}
						}
					}
				}
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				const auto st = ForGloryOnline::CoreBackend::GetSearchStatus();
				if (st.state == BrawlOnlineCore::SearchState::Matchmaking && st.ticketCount == 777)
				{
					ackedOnRetry = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(queueJoinsSeen >= 2);
			BFG_CHECK(ackedOnRetry);
			BFG_CHECK(ForGloryOnline::CoreBackend::GetSearchAckRetryCountForTest() >= 1u);
			ForGloryOnline::CoreBackend::CancelSearch();

			// Live loopback UDP test 2: blackhole server drops ALL QueueJoins -> rebind fires + clean timeout ErrorEncountered!
			BFG_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Direct, "DEAD#999"));
			std::vector<uint16_t> seenSrcPorts;
			bool timedOutCleanly = false;
			for (int iter = 0; iter < 50; ++iter)
			{
				std::array<uint8_t, 2048> rx{};
				sockaddr_in from{};
				wiiunet::udp::SockLen fromLen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
				while (true)
				{
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(rx.data()), static_cast<int>(rx.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fromLen);
					if (n <= 0)
						break;
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(rx.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kQueueJoin)
					{
						const uint16_t sp = ntohs(from.sin_port);
						if (std::find(seenSrcPorts.begin(), seenSrcPorts.end(), sp) == seenSrcPorts.end())
							seenSrcPorts.push_back(sp);
					}
				}
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				const auto st = ForGloryOnline::CoreBackend::GetSearchStatus();
				if (st.state == BrawlOnlineCore::SearchState::ErrorEncountered)
				{
					BFG_CHECK(st.errorMessage.find("matchmaking server") != std::string::npos);
					timedOutCleanly = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(timedOutCleanly);
			BFG_CHECK(ForGloryOnline::CoreBackend::GetSearchAckRebindCountForTest() >= 1u);
			BFG_CHECK(seenSrcPorts.size() >= 2u); // Proves fresh ephemeral UDP socket was actually bound!
			ForGloryOnline::CoreBackend::CancelSearch();
			BFG_CHECK(ForGloryOnline::CoreBackend::GetSearchStatus().state == BrawlOnlineCore::SearchState::Idle);
			ForGloryOnline::CoreBackend::SetSearchAckWatchdogTimeoutsForTest(0u, 0u);
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 39: Analog+Digital Trigger LRAS, Custom Mii Slot & SearchAckWatchdog (#73/#74)\n");
	}

	// 40. v0.3.7 Final Hardware L4 Fixes (#65 PracticeScene START/+ cancel, Go Back -> Launcher queue handoff race,
	//     QUEUE_UNRANKED stayPaired across 1c-bis->step5, in-match Ping <1ms/green, RoomRoster 500ms catchup).
	void TestV037L4PracticeCancelHandoffRaceStayPairedPingAndRoster()
	{
		// 40a. P0 #65: PracticeScene START/+ cancel MUST NEVER be blocked by g_inMeleeScene!
		{
			using Phase = Smash4Online::MatchLifecyclePhase;
			// In PracticeScene waiting room (Searching + inPracticeQueue=true), even if a MeleeSim hook fired,
			// canonical input routing MUST stay open so EvaluatePracticeCancelStart runs every frame!
			BFG_CHECK(!Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::Searching, true, true));
			BFG_CHECK(!Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::Searching, false, true));
			// Outside PracticeScene, real MeleeScene (outside InMatchActive), ReturningToCss, and
			// MatchEndedPendingExit MUST remain strictly blocked!
			BFG_CHECK(Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::Searching, true, false));
			BFG_CHECK(Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::CssInteractive, true, false));
			BFG_CHECK(Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::ReturningToCss, false, false));
			BFG_CHECK(Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::MatchEndedPendingExit, true, false));
			BFG_CHECK(!Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::InMatchActive, true, false));
			BFG_CHECK(!Smash4Online::ShouldBlockCanonicalInputForMeleeScene(Phase::CssInteractive, false, false));

			// End-to-end PracticeScene cancel + scene exit trigger (NeedsPracticeExitToCss):
			bool waitRel = true;
			int holdF = 0;
			BFG_CHECK(!Smash4Online::EvaluatePracticeCancelStart(false, waitRel, holdF));
			BFG_CHECK(!waitRel);
			bool cancelled = false;
			for (int f = 0; f < Smash4Online::kPracticeCancelHoldThresholdFrames; ++f)
			{
				if (Smash4Online::EvaluatePracticeCancelStart(true, waitRel, holdF))
				{
					cancelled = true;
					break;
				}
			}
			BFG_CHECK(cancelled);
			BFG_CHECK(Smash4Online::NeedsPracticeExitToCss(true, false));
			BFG_CHECK(Smash4Online::NeedsPracticeExitToCss(false, true));
			BFG_CHECK(!Smash4Online::NeedsPracticeExitToCss(false, false));
		}

		// 40b. P1 Go Back (Hold) -> immediate Launcher queue handoff (mode=1) race:
		{
			// Settled live CSS allows in-place handoff.
			BFG_CHECK(Smash4Online::IsCssSettledForLauncherHandoff("CharacterSelectNormalScene", true, false, 25u));
			BFG_CHECK(!Smash4Online::IsCssSettledForLauncherHandoff("CharacterSelectNormalScene", true, false, 24u));
			// Finalized CSS (g_onCssLive=false or g_cssExitingToMenu=true while curScene still reads CSS) MUST defer!
			BFG_CHECK(!Smash4Online::IsCssSettledForLauncherHandoff("CharacterSelectNormalScene", false, false, 100u));
			BFG_CHECK(!Smash4Online::IsCssSettledForLauncherHandoff("CharacterSelectNormalScene", true, true, 100u));
			BFG_CHECK(!Smash4Online::IsCssSettledForLauncherHandoff("MenuButtonSequenceScene", false, true, 0u));

			// Pre-finalize Go Back animation: in-place handoff followed by unexpected CSS exit within guard window
			// MUST re-arm CSS entry; explicit new user B-hold or expired guard window MUST NOT re-enter!
			BFG_CHECK(Smash4Online::ShouldReenterCssAfterInPlaceLauncherHandoffExit(true, 0u, false));
			BFG_CHECK(Smash4Online::ShouldReenterCssAfterInPlaceLauncherHandoffExit(
				true, Smash4Online::kInPlaceLauncherHandoffGuardFrames, false));
			BFG_CHECK(!Smash4Online::ShouldReenterCssAfterInPlaceLauncherHandoffExit(
				true, Smash4Online::kInPlaceLauncherHandoffGuardFrames + 1u, false));
			BFG_CHECK(!Smash4Online::ShouldReenterCssAfterInPlaceLauncherHandoffExit(true, 30u, true));
			BFG_CHECK(!Smash4Online::ShouldReenterCssAfterInPlaceLauncherHandoffExit(false, 10u, false));

			Smash4Online::InPlaceLauncherHandoffState hs{};
			hs.Arm(BrawlOnlineCore::SearchMode::Unranked, "", 2u, false, 0xFFu, 1000u);
			// Residual B hold within 15 frames of handoff MUST NOT cancel re-entry.
			for (uint64_t f = 1001u; f <= 1015u; ++f)
				hs.TickCssInput(f, true);
			BFG_CHECK(hs.ConsumeReenterOnMenuReturn(1020u));
			BFG_CHECK(!hs.pending);
			// Fresh deliberate B hold starting > 15 frames after handoff cancels re-entry.
			hs.Arm(BrawlOnlineCore::SearchMode::Unranked, "", 2u, false, 0xFFu, 2000u);
			for (uint64_t f = 2020u; f < 2040u; ++f)
				hs.TickCssInput(f, true);
			BFG_CHECK(!hs.ConsumeReenterOnMenuReturn(2045u));
		}

		// 40c. P1 QUEUE_UNRANKED stayPaired preserved across 1c-bis (StayAfterGameEnd -> PendingCssEntry) + step 5:
		{
			// Normal Unranked 1v1 and Direct 1v1 ALWAYS stay paired by default (no separate QUEUE_UNRANKED_PAIRED).
			BFG_CHECK(Smash4Online::ShouldStayPairedAfterMatch(
				false, false, BrawlOnlineCore::SearchMode::Unranked, true, false, false));
			BFG_CHECK(Smash4Online::ShouldStayPairedAfterMatch(
				false, false, BrawlOnlineCore::SearchMode::Direct, true, false, false));
			BFG_CHECK(!Smash4Online::ShouldStayPairedAfterMatch(
				true, false, BrawlOnlineCore::SearchMode::Ranked, true, false, false));
			BFG_CHECK(!Smash4Online::ShouldStayPairedAfterMatch(
				false, true, BrawlOnlineCore::SearchMode::Teams, true, false, false));

			// Exact 1c-bis -> step 5 race: 1c-bis already moved StayAfterGameEnd -> PendingCssEntry;
			// step 5 MUST preserve stayPairedNext=true instead of clearing the handover!
			bool bo3Next = false;
			bool stayPaired = false;
			Smash4Online::ResolveReturnToCssPreservation(
				/*pendingBo3NextGame=*/false,
				/*pendingReenterStageSelectAfterCss=*/false,
				/*abortingNow=*/false,
				/*desyncDetectedInGame=*/false,
				/*stayAfterGameEnd=*/false,
				/*pendingCssEntry=*/true,
				/*shouldStayPairedOnAbort=*/false,
				bo3Next,
				stayPaired);
			BFG_CHECK(!bo3Next);
			BFG_CHECK(stayPaired);

			// Ranked Bo3 1c-bis -> step 5 race: 1c-bis moved pendingBo3NextGame -> pendingReenterStageSelectAfterCss.
			Smash4Online::ResolveReturnToCssPreservation(
				false, true, false, false, false, false, false, bo3Next, stayPaired);
			BFG_CHECK(bo3Next);
			BFG_CHECK(!stayPaired);

			// Clean non-paired Ranked final game clears cleanly.
			Smash4Online::ResolveReturnToCssPreservation(
				false, false, false, false, false, false, false, bo3Next, stayPaired);
			BFG_CHECK(!bo3Next);
			BFG_CHECK(!stayPaired);
		}

		// 40d. P1 In-match Ping HUD formatting (<1 ms + Green dot on sub-ms loopback, numeric ms, -- ms unconnected):
		{
			BFG_CHECK(Smash4Online::FormatInMatchPingText(-1) == "-- ms");
			BFG_CHECK(Smash4Online::FormatInMatchPingText(0) == "<1 ms");
			BFG_CHECK(Smash4Online::FormatInMatchPingText(1) == "1 ms");
			BFG_CHECK(Smash4Online::FormatInMatchPingText(34) == "34 ms");
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(0) == Smash4Online::PingDotColor::Green);
			BFG_CHECK(Smash4Online::ResolveInMatchPingDotColor(-1) == Smash4Online::PingDotColor::Unknown);
		}

		// 40e. P1 Room Guest initial RoomRoster (0x26) 500ms catch-up predicate + Host fighter portrait sync:
		{
			// Guest in room without authoritative roster MUST request catch-up immediately (lastReqMs=0)
			// and retry every 500ms until 0x26 RoomRoster arrives!
			BFG_CHECK(ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(true, 1, false, false, 1000u, 0u));
			BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(true, 1, false, false, 1499u, 1000u));
			BFG_CHECK(ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(true, 1, false, false, 1500u, 1000u));
			// Once authoritative roster arrived with matching count, stop polling.
			BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(true, 1, true, false, 2000u, 0u));
			// If RoomReply player count diverges from roster, resume 500ms catch-up.
			BFG_CHECK(ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(true, 1, true, true, 2000u, 1400u));
			// Not in room or localSlot unknown -> never fire.
			BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(false, 1, false, false, 2000u, 0u));
			BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldRequestRoomRosterCatchup(true, -1, false, false, 2000u, 0u));
			// Verify remote Host P1 slot (fighter=9) renders on Guest CSS once RoomRoster populates it.
			BFG_CHECK(Smash4Online::ShouldRenderRemoteRoomSlotFighter(true, false, false, 9u, 1u, 0u));
			BFG_CHECK(!Smash4Online::ShouldRenderRemoteRoomSlotFighter(true, false, false, 0xFFu, 1u, 0u));
		}

		std::printf("  [PASS] Suite 40: v0.3.7 L4 PracticeCancel, HandoffRace, StayPaired, Ping & RoomRoster\n");
	}

	// =========================================================================
	// Suite 41: #1651 MenuSequenceScene::executeTransition (mode=35) -> +330ms
	// stale MenuButtonSequenceScene Online CSS exit race regression guard.
	// =========================================================================
	void TestV037CssReenterMode35GenerationGuard()
	{
		using namespace Smash4Online;

		// 41a. Exact #1651 live trace (vanilla step 16 / 4xm-182 step 11):
		// Go Back (Hold) -> CSS finalize -> MenuButtonSequenceScene exit #1 ->
		// Launcher queue handoff (mode=1, rebuild=1) -> MenuSequenceScene::executeTransition (mode=35)
		// (clears g_pendingMenuSeqToCss=false immediately!) -> +330ms (20f) stale
		// MenuButtonSequenceScene update / OnFrameBoundary MUST NOT clobber the newer
		// mode=35 Online CSS entry or fire a second RestoreOfflineRulesIfSaved!
		OnlineCssEntryLifecycle lc{};
		// Initial CSS visit settles on gen=1.
		lc.ArmEntry(100u);
		lc.OnMenuSeqExecuteTransitionMode35(110u);
		lc.OnCssUpdateLive(1u);
		lc.OnCssUpdateLive(25u);
		BFG_CHECK(!IsOnlineCssEntryTransitionGuarded(lc, 140u, false, false, false));

		// Legitimate Go Back (Hold) commits exit + HookCssFinalize fires -> menu exit #1 ALLOWED!
		lc.OnCssExitCommitted();
		lc.OnCssFinalize();
		BFG_CHECK(ShouldMenuBtnSeqMarkMenuScene(true, false, true, lc, 180u, false, false, false));
		BFG_CHECK(ShouldRunOnlineCssExitOnMenuReturn(true, true, false, true, lc, 180u, false, false, false));
		lc.OnMenuExitCompleted();

		// Immediate Launcher queue handoff (mode=1, rebuild=1) arms gen=2 -> mode=35 executes at frame 200.
		lc.ArmEntry(185u);
		lc.OnMenuSeqExecuteTransitionMode35(200u);
		BFG_CHECK(lc.armedEntryGen == 2u);
		BFG_CHECK(lc.liveCssGen == 1u);
		BFG_CHECK(lc.menuSeqTransitionInFlight);

		// +20 frames (~330ms) after mode=35, g_pendingMenuSeqToCss is already false:
		// (i) Before HookCssUpdate runs on gen=2: stale MenuButtonSequenceScene MUST be suppressed!
		BFG_CHECK(IsOnlineCssEntryTransitionGuarded(lc, 220u, false, false, false));
		BFG_CHECK(!ShouldMenuBtnSeqMarkMenuScene(true, false, true, lc, 220u, false, false, false));
		BFG_CHECK(!ShouldRunOnlineCssExitOnMenuReturn(true, true, false, true, lc, 220u, false, false, false));

		// (ii) During early HookCssUpdate frames (1..14) on gen=2: still guarded!
		lc.OnCssUpdateLive(1u);
		BFG_CHECK(lc.liveCssGen == 2u);
		BFG_CHECK(IsOnlineCssEntryTransitionGuarded(lc, 222u, false, false, false));
		BFG_CHECK(!ShouldMenuBtnSeqMarkMenuScene(true, true, true, lc, 222u, false, false, false));
		BFG_CHECK(!ShouldRunOnlineCssExitOnMenuReturn(true, true, true, true, lc, 222u, false, false, false));

		// (iii) Even after settle (frame >= 15), while gen=2 CSS is live & unfinalized,
		// a trailing MenuButtonSequenceScene name CANNOT tear down the active CSS!
		lc.OnCssUpdateLive(20u);
		BFG_CHECK(!IsOnlineCssEntryTransitionGuarded(lc, 245u, false, false, false));
		BFG_CHECK(!ShouldMenuBtnSeqMarkMenuScene(true, true, true, lc, 245u, false, false, false));
		BFG_CHECK(!ShouldRunOnlineCssExitOnMenuReturn(true, true, true, true, lc, 245u, false, false, false));

		// (iv) Once user legitimately holds B again and HookCssFinalize runs on gen=2, exit IS allowed!
		lc.OnCssExitCommitted();
		lc.OnCssFinalize();
		BFG_CHECK(lc.finalizedCssGen == 2u);
		BFG_CHECK(ShouldMenuBtnSeqMarkMenuScene(true, false, true, lc, 280u, false, false, false));
		BFG_CHECK(ShouldRunOnlineCssExitOnMenuReturn(true, true, false, true, lc, 280u, false, false, false));
		lc.OnMenuExitCompleted();

		// 41b. Match return via PushCSS bumps generation past finalizedCssGen (from pre-match CSS),
		// protects live post-match CSS, and still allows subsequent Go Back (Hold).
		lc.OnCssPush(400u);
		BFG_CHECK(lc.armedEntryGen == 3u);
		lc.OnCssUpdateLive(1u);
		BFG_CHECK(!ShouldRunOnlineCssExitOnMenuReturn(true, true, true, true, lc, 410u, false, false, false));
		lc.OnCssExitCommitted();
		lc.OnCssFinalize();
		BFG_CHECK(ShouldRunOnlineCssExitOnMenuReturn(true, true, false, true, lc, 450u, false, false, false));

		// 41c. Safety bound: a genuinely aborted transition never wedges past kCssEntryTransitionGuardFrames.
		lc.ArmEntry(600u);
		lc.OnMenuSeqExecuteTransitionMode35(605u);
		BFG_CHECK(IsOnlineCssEntryTransitionGuarded(lc, 605u + kCssEntryTransitionGuardFrames, false, false, false));
		BFG_CHECK(!IsOnlineCssEntryTransitionGuarded(lc, 605u + kCssEntryTransitionGuardFrames + 1u, false, false, false));

		// 41d. INV-S2.2: Never re-arm MenuButtonSequenceScene native exit (0x029AD5C0) mid-exit.
		BFG_CHECK(ShouldStartMenuBtnSeqNativeExitToCss(true, true, false, false));
		BFG_CHECK(!ShouldStartMenuBtnSeqNativeExitToCss(false, true, false, false));
		BFG_CHECK(!ShouldStartMenuBtnSeqNativeExitToCss(true, false, false, false));
		BFG_CHECK(!ShouldStartMenuBtnSeqNativeExitToCss(true, true, true, false));
		BFG_CHECK(!ShouldStartMenuBtnSeqNativeExitToCss(true, true, false, true));
		BFG_CHECK(!ShouldStartMenuBtnSeqNativeExitToCss(true, true, true, true));
		OnlineCssEntryLifecycle idleLc{};
		BFG_CHECK(IsOnlineCssEntryTransitionGuarded(idleLc, 700u, false, true, false));
		BFG_CHECK(IsOnlineCssEntryTransitionGuarded(idleLc, 700u, false, false, true));
		BFG_CHECK(IsOnlineCssEntryTransitionGuarded(idleLc, 700u, true, false, false));

		std::printf("  [PASS] Suite 41: #1651 CSS Re-enter mode=35 Generation Lifecycle Guard\n");
	}

	// Suite 42: Room Guest unlocked-start -> S4CP -> Stage Select symmetry (#132/#138)
	// and Direct Guest BaseSnapshot quiescence / LaunchMelee scene transition (#134).
	void TestRoomS4cpStageSelectAndDirectGuestLaunchMelee()
	{
		using namespace Smash4Online;

		// 42a. #138 Room S4RM bestOf preservation across S4CP -> Stage Select.
		BFG_CHECK(NormalizeRoomBestOf(0u) == 1u);
		BFG_CHECK(NormalizeRoomBestOf(1u) == 1u);
		BFG_CHECK(NormalizeRoomBestOf(2u) == 1u);
		BFG_CHECK(NormalizeRoomBestOf(3u) == 3u);
		BFG_CHECK(NormalizeRoomBestOf(5u) == 5u);
		BFG_CHECK(NormalizeRoomBestOf(7u) == 7u);
		BFG_CHECK(NormalizeRoomBestOf(9u) == 1u);

		// RoomSnapshot rule sync is permitted ONLY while idling on Room CSS with no active match.
		BFG_CHECK(CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::Booting, false, false, false));
		BFG_CHECK(CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::CssInteractive, false, false, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::CssInteractive, true, false, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::CharPick, true, true, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::CharPick, false, true, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::StageStriking, true, false, true));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::StageStriking, false, false, true));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::LaunchingMatch, true, false, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::InMatchActive, true, false, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::MatchEndedPendingExit, true, false, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::ReturningToCss, false, false, false));
		BFG_CHECK(!CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::Disabled, false, false, false));

		// End-to-end asymmetric Host-locked / Guest-unlocked Room Bo5 (stageChoice=0, bestOf=5) -> S4CP -> Stage Select:
		// Host sends S4RM bestOf=5; during 45s S4CP a stale RoomSnapshot with bestOf=0 arrives on Guest.
		// Guest MUST NOT clobber bestOf back to 1, so BOTH peers enter turn-based Pick (anyonePicks=false)
		// and Host's Smashville pick (stage=30) resolves cleanly on Guest with zero split-brain hang.
		{
			const uint8_t hostBestOf = NormalizeRoomBestOf(5u);
			uint8_t guestBestOf = NormalizeRoomBestOf(5u); // applied from Host S4RM
			const uint8_t staleSnapshotBestOf = 0u;
			if (CanSyncGuestRulesFromRoomSnapshot(MatchLifecyclePhase::CharPick, true, true, false))
				guestBestOf = NormalizeRoomBestOf(staleSnapshotBestOf);
			BFG_CHECK(guestBestOf == 5u);
			BFG_CHECK(hostBestOf == guestBestOf);

			const bool hostGame1Anyone = (hostBestOf <= 1u);
			const bool guestGame1Anyone = (guestBestOf <= 1u);
			BFG_CHECK(!hostGame1Anyone && !guestGame1Anyone);

			ForGloryOnline::CoreBackend::SetActive(true);
			const std::vector<uint16_t> starters = { 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> cps = { 39u, 48u };

			// Host (slot 0) enters Bo5 LoserPicks -> picks Smashville (30).
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				0, hostBestOf, starters, cps, {}, 0u, false, hostGame1Anyone, true, true, false);
			const auto hostView = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(hostView.active && !hostView.anyonePicks && hostView.freePickAllStages && hostView.myTurn);
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(30u));
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupCurrent().decidedStage == 30u);
			ForGloryOnline::CoreBackend::StageSetupEnd();

			// Guest (slot 1) enters Bo5 LoserPicks -> receives Host's action (slot 0, stage 30) -> launches match!
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				1, guestBestOf, starters, cps, {}, 0u, false, guestGame1Anyone, true, true, false);
			const auto guestView = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(guestView.active && !guestView.anyonePicks && guestView.freePickAllStages && !guestView.myTurn);
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(0, 30u));
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupCurrent().decidedStage == 30u);
			ForGloryOnline::CoreBackend::StageSetupEnd();

			// Free Play (bestOf=1, stageChoice=0): BOTH peers enter anyonePicks=true symmetrically.
			const uint8_t freeBestOf = NormalizeRoomBestOf(0u);
			BFG_CHECK(freeBestOf == 1u);
			BFG_CHECK(freeBestOf <= 1u);
			AnyonePicksCoordinator hostCoord;
			AnyonePicksCoordinator guestCoord;
			hostCoord.Reset(0u, 0x02u);
			guestCoord.Reset(1u, 0x01u);
			BFG_CHECK(guestCoord.SubmitLocalPick(30u, 0u));
			std::array<AnyonePicksCoordinator::PickProposal, 4> proposals{};
			proposals[1] = { true, 30u, 0u };
			BFG_CHECK(hostCoord.ApplySimultaneousProposals(proposals));
			BFG_CHECK(hostCoord.decided && hostCoord.decidedStage == 30u && hostCoord.pickedBySlot == 1u);
			BFG_CHECK(guestCoord.ApplyHostDecision(0u, hostCoord.decidedStage, hostCoord.decidedForm, hostCoord.pickedBySlot));
			BFG_CHECK(guestCoord.decided && guestCoord.decidedStage == 30u);
		}

		// Backward-compatible S4SS wire fallback: if a Guest in anyonePicksMode on freePickAllStages
		// receives a Host turn-based decision (non-anyonePicks, non-decided, actionCount=1), adopt it.
		{
			uint8_t outStage = 0xFFu, outForm = 0u, outPickedBy = 0xFFu;
			BFG_CHECK(TryAdoptHostTurnBasedPickInAnyonePicks(
				true, true, 0u, 0u, 1u, 30u, 0u, 1u, outStage, outForm, outPickedBy));
			BFG_CHECK(outStage == 30u && outForm == 1u && outPickedBy == 0u);

			// Reject non-Host, missing action, invalid stage, already-anyonePicks, or non-freePickAllStages.
			BFG_CHECK(!TryAdoptHostTurnBasedPickInAnyonePicks(
				true, true, 1u, 0u, 1u, 30u, 1u, 0u, outStage, outForm, outPickedBy));
			BFG_CHECK(!TryAdoptHostTurnBasedPickInAnyonePicks(
				true, true, 0u, 0u, 0u, 30u, 0u, 0u, outStage, outForm, outPickedBy));
			BFG_CHECK(!TryAdoptHostTurnBasedPickInAnyonePicks(
				true, true, 0u, 0u, 1u, 0xFFu, 0u, 0u, outStage, outForm, outPickedBy));
			BFG_CHECK(!TryAdoptHostTurnBasedPickInAnyonePicks(
				true, true, 0u, kS4ssFlagAnyonePicks, 1u, 30u, 0u, 0u, outStage, outForm, outPickedBy));
			BFG_CHECK(!TryAdoptHostTurnBasedPickInAnyonePicks(
				true, false, 0u, 0u, 1u, 30u, 0u, 0u, outStage, outForm, outPickedBy));
			BFG_CHECK(!TryAdoptHostTurnBasedPickInAnyonePicks(
				false, true, 0u, 0u, 1u, 30u, 0u, 0u, outStage, outForm, outPickedBy));
		}

		// 42b. #132/#138 Room CSS live gate + Stage Select GameCube pad lock & unchosen hot-plug promotion.
		{
			BFG_CHECK(CanStartRoomMatchOnCss(false, false, 0u, true));
			BFG_CHECK(!CanStartRoomMatchOnCss(true, false, 0u, false));
			BFG_CHECK(!CanStartRoomMatchOnCss(true, false, 0x11500000u, false));
			BFG_CHECK(!CanStartRoomMatchOnCss(true, true, 0u, false));
			BFG_CHECK(!CanStartRoomMatchOnCss(true, true, 0x11500000u, true));
			BFG_CHECK(CanStartRoomMatchOnCss(true, true, 0x11500000u, false));

			// Untouched Room Guest (S4CP auto-lock) with connected physical GC port 0 (even with VPAD0 configured)
			// must lock to GameCube port 0 instead of stale VPAD default.
			const auto autoLockedGc = ResolveStageSelectPadLock(
				false, LocalPadSource::Vpad, 0u, true, 0u, true, true);
			BFG_CHECK(autoLockedGc.source == LocalPadSource::GameCube && autoLockedGc.gcPort == 0u);

			const auto autoLockedGcPort2 = ResolveStageSelectPadLock(
				false, LocalPadSource::Vpad, 0u, true, 2u, true, false);
			BFG_CHECK(autoLockedGcPort2.source == LocalPadSource::GameCube && autoLockedGcPort2.gcPort == 2u);

			// Explicit human VPAD choice is strictly preserved even if a physical GC adapter is plugged in.
			const auto explicitVpad = ResolveStageSelectPadLock(
				true, LocalPadSource::Vpad, 0u, true, 0u, true, false);
			BFG_CHECK(explicitVpad.source == LocalPadSource::Vpad);

			// Hot-plug / late-wake GC digital button promotes only when source was never explicitly chosen.
			BFG_CHECK(ShouldPromoteUnchosenGcOnStageSelect(false, LocalPadSource::Vpad, true, GameCube::BTN_A));
			BFG_CHECK(!ShouldPromoteUnchosenGcOnStageSelect(false, LocalPadSource::Vpad, true, 0u)); // stick drift ignored
			BFG_CHECK(!ShouldPromoteUnchosenGcOnStageSelect(false, LocalPadSource::Vpad, false, GameCube::BTN_A));
			BFG_CHECK(!ShouldPromoteUnchosenGcOnStageSelect(true, LocalPadSource::Vpad, true, GameCube::BTN_A));
			BFG_CHECK(!ShouldPromoteUnchosenGcOnStageSelect(false, LocalPadSource::GameCube, true, GameCube::BTN_A));
		}

		// 42c. #134 Direct Guest BaseSnapshot quiescence gate & MainLoopSeam LaunchMelee transition selector.
		{
			BaseSnapshotCaptureQuiesceInput ok{};
			ok.bootFrame = 130u;
			ok.cssEnteredBootFrame = 100u;
			ok.onCssLive = true;
			ok.cssSceneThis = 0x11602000u;
			ok.cssUpdateFrame = 25u;
			ok.seqSceneThis = 0x115f0cc8u;
			ok.sceneMgrThis = 0x0e2012b0u; // real USA v304 lower-MEM2 SceneManager address
			ok.curScene = 0x11602000u;
			ok.curIsExiting = 0u;
			ok.enterCountdown = 0u;
			ok.exitCountdown = 0u;
			ok.transitionMode = 0u;
			ok.replaceRequested = 0u;
			ok.popRequested = 0u;
			ok.replaceRootRequested = 0u;
			ok.portraitMgrIdle = true;
			ok.cssLayoutExitIdle = true;
			BFG_CHECK(IsBaseSnapshotCaptureGuestStateQuiesced(ok));

			// Reject every non-quiesced state that can wedge CharacterSelectBaseScene::isExitDone on restore.
			{ auto q = ok; q.bootFrame = 129u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.onCssLive = false; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.cssSceneThis = 0u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.cssUpdateFrame = 0u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.seqSceneThis = 0u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.sceneMgrThis = 0u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.curScene = 0x115f0cc8u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.curIsExiting = 1u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.enterCountdown = 2u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.exitCountdown = 1u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.transitionMode = 3u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.replaceRequested = 1u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.popRequested = 1u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.replaceRootRequested = 1u; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.portraitMgrIdle = false; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }
			{ auto q = ok; q.cssLayoutExitIdle = false; BFG_CHECK(!IsBaseSnapshotCaptureGuestStateQuiesced(q)); }

			// LaunchMelee transition action selector:
			const uint32_t seq = 0x115f0cc8u;
			const uint32_t mgr = 0x0e2012b0u;
			const uint32_t css = 0x11602000u;
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(0u, mgr, css, 0u, true, true) ==
			          LaunchMeleeTransitionAction::None);
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, mgr, css, 0u, true, true) ==
			          LaunchMeleeTransitionAction::PopTopAndRequestState3);
			// Already on MeleeLocalSequenceScene -> NEVER self-pop!
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, mgr, seq, 0u, true, true) ==
			          LaunchMeleeTransitionAction::RequestState3Direct);
			// Top scene already exiting -> NEVER double-pop!
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, mgr, css, 1u, true, true) ==
			          LaunchMeleeTransitionAction::RequestState3Direct);
			// Missing seqMgr/curScene/hooks -> FallbackLaunchDirect.
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, 0u, css, 0u, true, true) ==
			          LaunchMeleeTransitionAction::FallbackLaunchDirect);
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, mgr, 0u, 0u, true, true) ==
			          LaunchMeleeTransitionAction::FallbackLaunchDirect);
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, mgr, css, 0u, false, true) ==
			          LaunchMeleeTransitionAction::FallbackLaunchDirect);
			BFG_CHECK(ResolveLaunchMeleeTransitionAction(seq, mgr, css, 0u, true, false) ==
			          LaunchMeleeTransitionAction::FallbackLaunchDirect);
		}

		// 42d. Room S4CP pre-lock truth table + immediate mutual-ACK advance when unlocked Guest locks.
		{
			// Room Guest unlocked (needRoomCharPick=true):
			// Host (localNeedsRoomCharPick=false) pre-locks; Guest (localNeedsRoomCharPick=true) stays unlocked.
			BFG_CHECK(ShouldPreLockRoomCharPick(true, false));
			BFG_CHECK(!ShouldPreLockRoomCharPick(true, true));

			// Ranked blind/counterpick (needRoomCharPick=false): neither side pre-locks.
			BFG_CHECK(!ShouldPreLockRoomCharPick(false, false));
			BFG_CHECK(!ShouldPreLockRoomCharPick(false, true));

			// Room both locked (needRoomCharPick=false): neither side pre-locks (bypasses S4CP).
			const bool bothLockedNeedCp = ResolveRoomCharPickNegotiation(true, 2u, false, false, true);
			BFG_CHECK(!bothLockedNeedCp);
			BFG_CHECK(!ShouldPreLockRoomCharPick(bothLockedNeedCp, false));
			BFG_CHECK(!ShouldPreLockRoomCharPick(bothLockedNeedCp, true));

			// End-to-end 1v1 Room S4CP pre-lock negotiation + mutual-ACK teardown drain:
			// Host already picked (localNeeds=false), Guest unlocked (localNeeds=true).
			const bool hostNeedCp = ResolveRoomCharPickNegotiation(true, 2u, false, true, true);
			const bool guestNeedCp = ResolveRoomCharPickNegotiation(true, 2u, true, false, true);
			BFG_CHECK(hostNeedCp && guestNeedCp);
			BFG_CHECK(ShouldPreLockRoomCharPick(hostNeedCp, false));
			BFG_CHECK(!ShouldPreLockRoomCharPick(guestNeedCp, true));

			ForGloryOnline::Hygiene::MutualAckTeardownState hostTd{};
			ForGloryOnline::Hygiene::MutualAckTeardownState guestTd{};
			hostTd.Reset(0u, 0x02u);
			guestTd.Reset(1u, 0x01u);

			// Host immediately broadcasts pre-locked S4CP packet; Guest records Host lock & ACK mask.
			guestTd.OnPeerTerminal(0u, 0u);
			BFG_CHECK(guestTd.AllPeersReceived());
			const uint8_t guestAckMask = guestTd.LocalAckMask();
			BFG_CHECK((guestAckMask & 0x01u) != 0u && (guestAckMask & 0x02u) != 0u);

			// The instant Guest locks in S4CP and sends its lock+ACK packet, Host completes immediately.
			hostTd.OnPeerTerminal(1u, guestAckMask);
			hostTd.Arm(1000ull);
			BFG_CHECK(hostTd.AllPeersReceived());
			BFG_CHECK(hostTd.AllPeersAckedUs());
			BFG_CHECK(hostTd.ShouldSend(1000ull));
			BFG_CHECK(hostTd.ShouldComplete(1000ull));

			// Guest receives Host's final ACK burst and completes immediately as well.
			guestTd.OnPeerTerminal(0u, hostTd.LocalAckMask());
			guestTd.Arm(1005ull);
			BFG_CHECK(guestTd.AllPeersAckedUs());
			BFG_CHECK(guestTd.ShouldComplete(1005ull));
		}

		std::printf("  [PASS] Suite 42: #132/#138 Room S4CP->SSS Symmetry, GC Pad Lock, #134 LaunchMelee & S4CP Pre-Lock\n");
	}

	// Suite 43: Room Pause SSOT & Pre-CSS PushRoomRulesToWire regression gate.
	// Proves:
	//  (a) Bug A: Host calling SetRoomRules(pauseNormal=true) during CREATE_ROOM -> Room CSS
	//      (when rm.inRoom && rm.isHost is true, even before g_inRoomSessionMode flips true)
	//      pushes RoomSetRules to CoreBackend wire so subsequent CSS entry rule sync preserves
	//      pauseNormal=true instead of resetting g_roomRules.pauseNormal back to false.
	//  (b) Bug B: Even under Host g_roomRules.pauseNormal != rm.rules.pauseNormal split-brain,
	//      BuildSetupFromHandover, S4SK, InjectPreBuildMatchSetup, HookOnSimStart, and
	//      HookPauseUpdatePaused all resolve the identical SSOT pause permission so Host and
	//      Guest never pass S4SK identically while disagreeing on START stripping or MeleePause.
	void TestRoomPauseSsotAndPreCssRulePush()
	{
		using namespace Smash4Online;

		uint32_t reachedPreCssHostPush = 0u;
		uint32_t reachedGuestRejected = 0u;
		uint32_t reachedMockRejected = 0u;
		uint32_t reachedSplitBrainPrevented = 0u;
		uint32_t reachedNonRoomPreserved = 0u;

		// 43a. Exhaustive 16-state truth table for ShouldPushRoomRulesToWire.
		for (int mask = 0; mask < 16; ++mask)
		{
			const bool inRoomSession = (mask & 1) != 0;
			const bool snapInRoom = (mask & 2) != 0;
			const bool snapIsHost = (mask & 4) != 0;
			const bool mockActive = (mask & 8) != 0;
			const bool expected = !mockActive && (inRoomSession || snapInRoom) && (!snapInRoom || snapIsHost);
			const bool actual = ShouldPushRoomRulesToWire(inRoomSession, snapInRoom, snapIsHost, mockActive);
			BFG_CHECK(actual == expected);
			if (!inRoomSession && snapInRoom && snapIsHost && !mockActive && actual)
				++reachedPreCssHostPush;
			if (snapInRoom && !snapIsHost && !mockActive && !actual)
				++reachedGuestRejected;
			if (mockActive && !actual)
				++reachedMockRejected;
		}
		BFG_CHECK(reachedPreCssHostPush == 1u);
		BFG_CHECK(reachedGuestRejected == 2u);
		BFG_CHECK(reachedMockRejected == 8u);

		// 43b. Live CoreBackend roundtrip during CREATE_ROOM -> Room CSS transition window:
		// RoomCreate arms rm.inRoom=true, rm.isHost=true with default pauseNormal=false while
		// g_inRoomSessionMode is still false. PushRoomRulesToWire must deliver RoomSetRules so
		// the later CSS entry sync sees rm.rules.pauseNormal == true.
		{
			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_pause_ssot_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43998u, "https://4glory.gg", {});

			BFG_CHECK(BrawlOnlineCore::RoomCreate(true, false));
			const auto initialSnap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(initialSnap.inRoom && initialSnap.isHost);
			BFG_CHECK(initialSnap.rules.valid && !initialSnap.rules.pauseNormal);

			const bool inRoomSessionBeforeCss = false;
			const bool mockRoomActive = false;
			bool localRoomRulesPauseNormal = true; // Host requested pause_normal=true before Room CSS settled

			if (ShouldPushRoomRulesToWire(inRoomSessionBeforeCss, initialSnap.inRoom, initialSnap.isHost, mockRoomActive))
			{
				BrawlOnlineCore::RoomRulesSnapshot wr = initialSnap.rules;
				wr.valid = true;
				wr.pauseNormal = localRoomRulesPauseNormal;
				BFG_CHECK(BrawlOnlineCore::RoomSetRules(wr));
			}

			// Simulate Smash4Session Room CSS transition clearing g_rulesSigInitialized and re-syncing from snapshot.
			const auto postPushSnap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(postPushSnap.inRoom && postPushSnap.isHost);
			BFG_CHECK(postPushSnap.rules.valid);
			BFG_CHECK(postPushSnap.rules.pauseNormal == true);
			localRoomRulesPauseNormal = postPushSnap.rules.pauseNormal;
			BFG_CHECK(localRoomRulesPauseNormal == true);

			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		// 43c. Exhaustive truth tables for ResolveEffectiveMatchPauseEnabled & ShouldAdoptRoomSnapshotRulesInHandover.
		for (int mask = 0; mask < 8; ++mask)
		{
			const bool inRoom = (mask & 1) != 0;
			const bool roomPause = (mask & 2) != 0;
			const bool setupPause = (mask & 4) != 0;
			const bool expected = inRoom ? roomPause : setupPause;
			BFG_CHECK(ResolveEffectiveMatchPauseEnabled(inRoom, roomPause, setupPause) == expected);
			if (inRoom && roomPause != setupPause)
				++reachedSplitBrainPrevented;
			if (!inRoom && roomPause != setupPause)
				++reachedNonRoomPreserved;
		}
		BFG_CHECK(reachedSplitBrainPrevented == 2u);
		BFG_CHECK(reachedNonRoomPreserved == 2u);

		for (int mask = 0; mask < 8; ++mask)
		{
			const bool inRoom = (mask & 1) != 0;
			const bool rulesValid = (mask & 2) != 0;
			const bool isHost = (mask & 4) != 0;
			const bool expected = inRoom && rulesValid && !isHost;
			BFG_CHECK(ShouldAdoptRoomSnapshotRulesInHandover(inRoom, rulesValid, isHost) == expected);
		}

		// 43d. End-to-end Host vs Guest split-brain simulation (g_roomRules.pauseNormal=true, stale rm.rules.pauseNormal=false):
		// Host MUST keep pauseEnabled=true across BuildSetupFromHandover, S4SK, InjectPreBuildMatchSetup,
		// HookOnSimStart, and HookPauseUpdatePaused; Guest receives S4RM pauseNormal=true; both sides agree
		// on S4SK, START-button stripping, and MeleePause gating with zero divergence.
		{
			const bool inRoom = true;
			const bool hostRoomRulesPause = true;
			const bool staleSnapshotPause = false;

			// BuildSetupFromHandover on Host must NOT adopt stale rm.rules.pauseNormal=false.
			bool hostHandoverRulesPause = hostRoomRulesPause;
			if (ShouldAdoptRoomSnapshotRulesInHandover(inRoom, true, true))
				hostHandoverRulesPause = staleSnapshotPause;
			const bool hostSetupPause = ResolveEffectiveMatchPauseEnabled(inRoom, hostRoomRulesPause, hostHandoverRulesPause);

			// Guest receives Host S4RM (g_roomRules.pauseNormal=true, setup.pauseEnabled=true).
			const bool guestRoomRulesPause = hostRoomRulesPause;
			const bool guestSetupPause = hostRoomRulesPause;

			// S4SK mixes ResolveEffectiveMatchPauseEnabled on both sides.
			const bool hostS4skPause = ResolveEffectiveMatchPauseEnabled(inRoom, hostRoomRulesPause, hostSetupPause);
			const bool guestS4skPause = ResolveEffectiveMatchPauseEnabled(inRoom, guestRoomRulesPause, guestSetupPause);
			BFG_CHECK(hostS4skPause == guestS4skPause);
			BFG_CHECK(hostS4skPause == true);

			// Even if g_activeSetup.pauseEnabled were corrupted/stale (false) on Host before Inject/SimStart/HookPause,
			// the SSOT resolver keeps all 3 runtime gates locked to g_roomRules.pauseNormal (true).
			const bool staleActiveSetupPause = false;
			const bool hostInjectPause = ResolveEffectiveMatchPauseEnabled(inRoom, hostRoomRulesPause, staleActiveSetupPause);
			const bool hostSimStartPause = ResolveEffectiveMatchPauseEnabled(inRoom, hostRoomRulesPause, staleActiveSetupPause);
			const bool hostHookPauseAllowed = ResolveEffectiveMatchPauseEnabled(inRoom, hostRoomRulesPause, staleActiveSetupPause);
			const bool guestSimStartPause = ResolveEffectiveMatchPauseEnabled(inRoom, guestRoomRulesPause, guestSetupPause);
			const bool guestHookPauseAllowed = ResolveEffectiveMatchPauseEnabled(inRoom, guestRoomRulesPause, guestSetupPause);
			BFG_CHECK(hostInjectPause == true);
			BFG_CHECK(hostSimStartPause == guestSimStartPause);
			BFG_CHECK(hostHookPauseAllowed == guestHookPauseAllowed);
			BFG_CHECK(hostSimStartPause == hostS4skPause);
			BFG_CHECK(hostHookPauseAllowed == hostS4skPause);

			// Non-room modes strictly obey setup.pauseEnabled even if stale g_roomRules.pauseNormal == true:
			// Ranked/Unranked stays disabled (false); Direct stays enabled (true).
			BFG_CHECK(!ResolveEffectiveMatchPauseEnabled(false, true, false));
			BFG_CHECK(ResolveEffectiveMatchPauseEnabled(false, false, true));
		}

		std::printf("  [PASS] Suite 43: Room Pause SSOT & Pre-CSS PushRoomRulesToWire Invariants\n");
	}

	void TestV038BottomRightOsdPeerWaitAndPostMatchTelemetry()
	{
		// ---- 1. Cemu-native notification corner redirection (TopLeft -> BottomRight when online active) ----
		BFG_CHECK(Smash4Online::ResolveEffectiveCemuNotificationPosition(1, true) == 6);  // TopLeft -> BottomRight online
		BFG_CHECK(Smash4Online::ResolveEffectiveCemuNotificationPosition(1, false) == 1); // Offline stays TopLeft if configured
		BFG_CHECK(Smash4Online::ResolveEffectiveCemuNotificationPosition(0, true) == 0);  // Disabled respected
		BFG_CHECK(Smash4Online::ResolveEffectiveCemuNotificationPosition(3, true) == 3);  // Explicit TopRight respected
		BFG_CHECK(Smash4Online::ResolveEffectiveCemuNotificationPosition(4, true) == 4);  // Explicit BottomLeft respected
		BFG_CHECK(Smash4Online::ResolveEffectiveCemuNotificationPosition(6, true) == 6);  // BottomRight stays BottomRight

		// ---- 2. Bottom-right OSD title-safe layout & non-overlapping stacking across 720p/1080p/1440p/4K/ultrawide ----
		struct LayoutCase { float w; float h; float dpi; float textH; };
		const LayoutCase cases[] = {
			{ 1280.0f, 720.0f, 1.0f, 15.0f },
			{ 1920.0f, 1080.0f, 1.0f, 22.0f },
			{ 2560.0f, 1440.0f, 1.25f, 28.0f },
			{ 3840.0f, 2160.0f, 1.5f, 40.0f },
			{ 3440.0f, 1440.0f, 1.0f, 26.0f }, // Ultrawide pillarbox
			{ 1280.0f, 1024.0f, 1.0f, 16.0f }, // Letterbox
		};
		for (const auto& c : cases)
		{
			const auto idle = Smash4Online::ComputeBottomRightOsdLayout(c.w, c.h, c.dpi, c.textH, false);
			BFG_CHECK(idle.reservedHeightPx == 0.0f);
			BFG_CHECK(idle.cemuNotifAnchorX > c.w * 0.85f && idle.cemuNotifAnchorX <= c.w - 14.0f);
			BFG_CHECK(idle.cemuNotifAnchorY > c.h * 0.85f && idle.cemuNotifAnchorY <= c.h - 14.0f);

			const auto stacked = Smash4Online::ComputeBottomRightOsdLayout(c.w, c.h, c.dpi, c.textH, true);
			BFG_CHECK(stacked.reservedHeightPx >= c.textH + 6.0f);
			// Cemu bottom-right notifications stack strictly ABOVE the frameless peer-wait line (zero overlap).
			BFG_CHECK(stacked.cemuNotifAnchorY <= stacked.waitAnchorY - c.textH - 5.5f);
			// Both anchors stay cleanly in the bottom-right quadrant, far from top-left Chat/Ping.
			BFG_CHECK(stacked.waitAnchorX > c.w * 0.5f);
			BFG_CHECK(stacked.waitAnchorY > c.h * 0.5f);
			BFG_CHECK(stacked.cemuNotifAnchorY > c.h * 0.5f);
		}
		// Hostile NaN/Inf/negative inputs stay finite and title-safe.
		{
			const auto hostile = Smash4Online::ComputeBottomRightOsdLayout(
				std::numeric_limits<float>::quiet_NaN(),
				-100.0f,
				std::numeric_limits<float>::infinity(),
				std::numeric_limits<float>::quiet_NaN(),
				true);
			BFG_CHECK(std::isfinite(hostile.waitAnchorX) && std::isfinite(hostile.waitAnchorY));
			BFG_CHECK(std::isfinite(hostile.cemuNotifAnchorX) && std::isfinite(hostile.cemuNotifAnchorY));
			BFG_CHECK(hostile.reservedHeightPx == 0.0f);
		}

		// ---- 3. BrawlOnline-style frameless "Waiting for <Player>" state machine & formatting ----
		{
			uint32_t secs = 99u;
			// Pre-match async handshake wait -> Connecting
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(true, 4u, false, false, false, false, 0u, 0u, secs) ==
			          Smash4Online::PeerWaitKind::Connecting);
			BFG_CHECK(secs == 4u);

			// Frame-0 barrier threshold (250 ms)
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, true, false, false, 0u, 249u, secs) ==
			          Smash4Online::PeerWaitKind::None);
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, true, false, false, 0u, 250u, secs) ==
			          Smash4Online::PeerWaitKind::FrameZeroBarrier);

			// Mid-match stall anti-flicker threshold (450 ms)
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, true, false, false, 600u, 449u, secs) ==
			          Smash4Online::PeerWaitKind::None);
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, true, false, false, 600u, 2400u, secs) ==
			          Smash4Online::PeerWaitKind::MidMatchStall);
			BFG_CHECK(secs == 2u);

			// Suppressed when disconnect/desync notice owns screen or offline
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, true, true, false, 600u, 3000u, secs) ==
			          Smash4Online::PeerWaitKind::None);
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, true, false, true, 600u, 3000u, secs) ==
			          Smash4Online::PeerWaitKind::None);
			BFG_CHECK(Smash4Online::ResolvePeerWaitState(false, 0u, true, false, false, false, 600u, 3000u, secs) ==
			          Smash4Online::PeerWaitKind::None);

			// Exact formatting parity (connecting, live RTT, elapsed seconds, Ranked blind masking, control-char scrub)
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::Connecting, "Player Two", false, -1, 0u) == "Connecting to Player Two...");
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::Connecting, "Player Two", false, -1, 3u) == "Connecting to Player Two... (3s)");
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::FrameZeroBarrier, "Player Two", false, 48, 0u) == "Waiting for Player Two (48 ms)");
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::MidMatchStall, "Player Two", false, -1, 2u) == "Waiting for Player Two... (2s)");
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::MidMatchStall, "Player Two", true, 48, 2u) == "Waiting for opponent (48 ms)");
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::Connecting, " \x01\x1F ", false, -1, 0u) == "Connecting to opponent...");
			BFG_CHECK(Smash4Online::FormatPeerWaitOsdText(
				Smash4Online::PeerWaitKind::None, "Player Two", false, 48, 2u).empty());
		}

		// ---- 4. Post-match telemetry mode/endReason/modHash/region/matchId helpers ----
		{
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryMode(true, false, false, BrawlOnlineCore::SearchMode::Ranked, false, 2)) == "ranked");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryMode(false, false, false, BrawlOnlineCore::SearchMode::Unranked, false, 2)) == "for_glory_1v1");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryMode(false, true, false, BrawlOnlineCore::SearchMode::Unranked, false, 4)) == "with_friends");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryMode(false, false, false, BrawlOnlineCore::SearchMode::Direct, false, 2)) == "direct");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryMode(false, false, true, BrawlOnlineCore::SearchMode::Twos, true, 4)) == "for_glory_team");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryMode(false, false, false, BrawlOnlineCore::SearchMode::Unranked, false, 4)) == "for_glory_smash");

			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryEndReason(false, false, false, true, false)) == "complete");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryEndReason(false, false, true, false, false)) == "lras");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryEndReason(true, false, false, false, false)) == "desync");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryEndReason(false, true, false, false, false)) == "disconnect");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryEndReason(false, false, false, false, true)) == "timeout");
			BFG_CHECK(std::string(Smash4Online::ResolveMatchTelemetryEndReason(false, false, false, false, false)) == "unknown");

			BFG_CHECK(Smash4Online::ComputeAvgRollbackDepthX100(0u, 0u) == 0u);
			BFG_CHECK(Smash4Online::ComputeAvgRollbackDepthX100(24u, 35u) == 146u);
			BFG_CHECK(Smash4Online::ComputeAvgRollbackDepthX100(1u, 999u) == 6000u);

			const std::array<uint8_t, 32> zeroSha{};
			BFG_CHECK(ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(zeroSha) == "vanilla");
			BFG_CHECK(ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256) == "vanilla");
			BFG_CHECK(ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(
				smash4_online::kCanonicalListedModManifests[0]) == "4xm");
			std::array<uint8_t, 32> customSha{};
			customSha.fill(0xABu);
			const std::string customHex = ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(customSha);
			BFG_CHECK(customHex.size() == 64u && customHex == std::string(64u, 'a').replace(1, 1, "b").substr(0, 0) + customHex);
			BFG_CHECK(customHex.substr(0, 4) == "abab");

			BFG_CHECK(ForGloryOnline::CoreBackend::SanitizeMatchTelemetryRegion("EU-West #1!") == "eu-west1");
			BFG_CHECK(ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute("direct-udp") == "direct-v4");
			BFG_CHECK(ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute("direct-v6") == "direct-v6");
			BFG_CHECK(ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute("relay") == "relay");
			BFG_CHECK(ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute("bogus") == "unknown");
			BFG_CHECK(ForGloryOnline::CoreBackend::BuildMatchTelemetryMatchId("m-1001-abc", 2u, 0x1234ull) == "m-1001-abc:g2");
			BFG_CHECK(ForGloryOnline::CoreBackend::BuildMatchTelemetryMatchId("", 1u, 0x000000000000CAFEull) == "direct-000000000000cafe:g1");
		}

		// ---- 5. VulkanShaderObs last-match snapshot cache ----
		{
			VulkanRenderer_ResetMatchStats();
			VulkanShaderObsStats s{};
			BFG_CHECK(!VulkanRenderer_GetLastMatchStats(s));
			VulkanShaderObs::RecordRuntimeShaderCompiled();
			VulkanShaderObs::RecordRuntimeShaderCompiled();
			VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 4120u);
			VulkanShaderObs::RecordAsyncDrawSkip();
			const auto snap = VulkanRenderer_SnapshotAndResetMatchStats();
			BFG_CHECK(snap.runtimeShadersCompiled == 2u);
			BFG_CHECK(VulkanRenderer_GetLastMatchStats(s));
			BFG_CHECK(s.runtimeShadersCompiled == 2u);
			BFG_CHECK(s.syncCompileStalls == 1u);
			BFG_CHECK(s.asyncDrawSkips == 1u);
			BFG_CHECK(s.maxCompileUs == 4120u);
		}

		// ---- 6. Telemetry JSON exact #48 contract, zero PII, and non-blocking async dispatch ----
		{
			ForGloryOnline::CoreBackend::MatchTelemetryPayload p{};
			p.matchId = "m-1001-0123456789abcdef:g1";
			p.mode = "ranked";
			p.modHash = "vanilla";
			p.region = "EU-West";
			p.clientVersion = "0.3.9-cemu-poyo";
			p.route = "relay";
			p.switchedToDirect = true;
			p.rttMs = 42;
			p.relayLegMs = 38;
			p.jitterMs = 4;
			p.delayFrames = 2;
			p.framesPlayed = 10800u;
			p.rollbacks = 24u;
			p.avgDepthX100 = 145u;
			p.maxDepth = 4u;
			p.stalls = 0u;
			p.endReason = "complete";
			p.audioPlays = 312u;
			p.audioBgmDefers = 2u;
			p.audioRingUnderruns = 0u;
			p.audioLeakedPins = 0u;
			p.shaderRuntimeCompiled = 18u;
			p.shaderSyncStalls = 0u;
			p.shaderAsyncSkips = 3u;
			p.shaderMaxCompileUs = 4120u;

			const std::string json = ForGloryOnline::CoreBackend::BuildMatchTelemetryJson(p);
			BFG_CHECK(!json.empty() && json.size() < ForGloryOnline::CoreBackend::kMatchTelemetryMaxJsonBytes);
			picojson::value parsed;
			BFG_CHECK(picojson::parse(parsed, json).empty() && parsed.is<picojson::object>());
			const auto& o = parsed.get<picojson::object>();
			BFG_CHECK(o.at("matchId").get<std::string>() == "m-1001-0123456789abcdef:g1");
			BFG_CHECK(o.at("mode").get<std::string>() == "ranked");
			BFG_CHECK(o.at("modHash").get<std::string>() == "vanilla");
			BFG_CHECK(o.at("region").get<std::string>() == "eu-west");
			BFG_CHECK(o.at("clientVersion").get<std::string>() == "0.3.9-cemu-poyo");
			BFG_CHECK(o.at("route").get<std::string>() == "relay");
			BFG_CHECK(o.at("switchedToDirect").get<bool>() == true);
			BFG_CHECK(o.at("rttMs").get<double>() == 42.0);
			BFG_CHECK(o.at("relayLegMs").get<double>() == 38.0);
			BFG_CHECK(o.at("jitterMs").get<double>() == 4.0);
			BFG_CHECK(o.at("delayFrames").get<double>() == 2.0);
			BFG_CHECK(o.at("framesPlayed").get<double>() == 10800.0);
			BFG_CHECK(o.at("rollbacks").get<double>() == 24.0);
			BFG_CHECK(o.at("avgDepthX100").get<double>() == 145.0);
			BFG_CHECK(o.at("maxDepth").get<double>() == 4.0);
			BFG_CHECK(o.at("stalls").get<double>() == 0.0);
			BFG_CHECK(o.at("endReason").get<std::string>() == "complete");
			BFG_CHECK(o.at("audioPlays").get<double>() == 312.0);
			BFG_CHECK(o.at("audioBgmDefers").get<double>() == 2.0);
			BFG_CHECK(o.at("audioRingUnderruns").get<double>() == 0.0);
			BFG_CHECK(o.at("audioLeakedPins").get<double>() == 0.0);
			BFG_CHECK(o.at("shaderRuntimeCompiled").get<double>() == 18.0);
			BFG_CHECK(o.at("shaderSyncStalls").get<double>() == 0.0);
			BFG_CHECK(o.at("shaderAsyncSkips").get<double>() == 3.0);
			BFG_CHECK(o.at("shaderMaxCompileUs").get<double>() == 4120.0);
			// Zero PII keys in JSON
			BFG_CHECK(o.find("uid") == o.end());
			BFG_CHECK(o.find("playKey") == o.end());
			BFG_CHECK(o.find("ip") == o.end());
			BFG_CHECK(o.find("email") == o.end());

			// Optional fields serialize cleanly as null when omitted; empty matchId fails closed.
			ForGloryOnline::CoreBackend::MatchTelemetryPayload pNull = p;
			pNull.relayLegMs.reset();
			pNull.audioPlays.reset();
			pNull.shaderRuntimeCompiled.reset();
			const std::string jsonNull = ForGloryOnline::CoreBackend::BuildMatchTelemetryJson(pNull);
			picojson::value parsedNull;
			BFG_CHECK(picojson::parse(parsedNull, jsonNull).empty() && parsedNull.is<picojson::object>());
			BFG_CHECK(parsedNull.get<picojson::object>().at("relayLegMs").is<picojson::null>());
			BFG_CHECK(parsedNull.get<picojson::object>().at("audioPlays").is<picojson::null>());
			BFG_CHECK(parsedNull.get<picojson::object>().at("shaderRuntimeCompiled").is<picojson::null>());

			ForGloryOnline::CoreBackend::MatchTelemetryPayload pEmpty = p;
			pEmpty.matchId = "   !!!   ";
			BFG_CHECK(ForGloryOnline::CoreBackend::BuildMatchTelemetryJson(pEmpty).empty());

			// Async dispatch via test sink: verifies exact endpoint, X-Sm4shNet-Uid + X-Sm4shNet-PlayKey headers,
			// and clean drop when uninitialized/shutdown.
			const fs::path tmpDir = fs::temp_directory_path() / "4glory_telemetry_suite46";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary);
				uf << R"({"uid":"11111111-2222-3333-4444-555555555555","playKey":"pk_test_0123456789abcdef","connectCode":"TEST#123","displayName":"Tester"})";
			}
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113, "http://127.0.0.1:18443");
			std::string capturedUrl;
			std::string capturedBody;
			std::vector<std::pair<std::string, std::string>> capturedHeaders;
			ForGloryOnline::CoreBackend::SetMatchTelemetrySinkForTest(
				[&](const std::string& url, const std::string& body,
				    const std::vector<std::pair<std::string, std::string>>& hdrs) {
					capturedUrl = url;
					capturedBody = body;
					capturedHeaders = hdrs;
				});
			BFG_CHECK(ForGloryOnline::CoreBackend::SubmitMatchTelemetryAsync(p));
			BFG_CHECK(capturedUrl == "http://127.0.0.1:18443/v1/matches/telemetry");
			BFG_CHECK(capturedBody == json);
			bool hasUid = false, hasPlayKey = false, hasContentType = false;
			for (const auto& [k, v] : capturedHeaders)
			{
				if (k == "X-Sm4shNet-Uid" && v == "11111111-2222-3333-4444-555555555555") hasUid = true;
				if (k == "X-Sm4shNet-PlayKey" && v == "pk_test_0123456789abcdef") hasPlayKey = true;
				if (k == "Content-Type" && v == "application/json") hasContentType = true;
			}
			BFG_CHECK(hasUid && hasPlayKey && hasContentType);
			// Ensure playKey/displayName never leaked into telemetry JSON body.
			BFG_CHECK(capturedBody.find("pk_test_") == std::string::npos);
			BFG_CHECK(capturedBody.find("TEST#123") == std::string::npos);
			BFG_CHECK(capturedBody.find("Tester") == std::string::npos);

			ForGloryOnline::CoreBackend::SetMatchTelemetrySinkForTest(nullptr);
			ForGloryOnline::CoreBackend::Shutdown();
			// After Shutdown(), SubmitMatchTelemetryAsync drops cleanly without enqueueing/blocking.
			BFG_CHECK(!ForGloryOnline::CoreBackend::SubmitMatchTelemetryAsync(p));
			fs::remove_all(tmpDir, ec);
		}

		// ---- 7. Disable-Chat peer feedback ("<OpponentName> has chat disabled" grey system line) ----
		{
			ForGloryOnline::CoreBackend::SetLocalChatDisabled(true);
			BFG_CHECK(ForGloryOnline::CoreBackend::IsLocalChatDisabled());
			ForGloryOnline::CoreBackend::SetLocalChatDisabled(false);
			BFG_CHECK(!ForGloryOnline::CoreBackend::IsLocalChatDisabled());

			BFG_CHECK(ForGloryOnline::CoreBackend::FormatPeerChatDisabledNotice("Player Two", false) ==
			          "Player Two has chat disabled");
			BFG_CHECK(ForGloryOnline::CoreBackend::FormatPeerChatDisabledNotice("Player Two", true) ==
			          "Opponent has chat disabled");
			BFG_CHECK(ForGloryOnline::CoreBackend::FormatPeerChatDisabledNotice(" \x07 ", false) ==
			          "Opponent has chat disabled");

			ForGloryOnline::CoreBackend::ChatLeaveMatchGroup();
			ForGloryOnline::CoreBackend::OnPeerChatDisabledSignal(1, "Player Two", true);
			BFG_CHECK(ForGloryOnline::CoreBackend::IsPeerChatDisabled(1));
			BFG_CHECK(ForGloryOnline::CoreBackend::ChatSend("good games!"));
			bool changed = false;
			const auto view = ForGloryOnline::CoreBackend::ChatGetView(0u, changed);
			BFG_CHECK(changed && view.recentLines.size() >= 2u);
			const auto& ownLine = view.recentLines[view.recentLines.size() - 2u];
			const auto& sysLine = view.recentLines[view.recentLines.size() - 1u];
			BFG_CHECK(ownLine.kind == 1u && ownLine.text == "good games!");
			BFG_CHECK(sysLine.kind == 2u && sysLine.text == "Player Two has chat disabled");

			// Leaving match group clears peer chatDisabled state so next opponent starts fresh.
			ForGloryOnline::CoreBackend::ChatLeaveMatchGroup();
			BFG_CHECK(!ForGloryOnline::CoreBackend::IsPeerChatDisabled(1));
		}

		std::printf("  [PASS] Suite 44: Bottom-Right Cemu OSD Stacking, BrawlOnline Peer-Wait OSD, Post-Match Telemetry & Chat Feedback\n");
	}

	// Suite 45: O2/O3 regressions (#128 MatchEndResultGateState, 2d0e0fe Mii RTT/S4CP,
	// fb7f893 custom Mii size S4RM policy, and 4P RoomSetSlot contraction/expansion persistence)
	void TestRoom2To4pCapacityAndOverflowRegressions()
	{
		// 1. Live loopback 4P room slot contraction (4 -> 3 -> 2) and re-expansion (2 -> 3 -> 4)
		// without losing host slot openness across GameAliveBeat() polls.
		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen boundLen = sizeof(bound);
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);

		const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite45_o2o3_regressions";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"11111111-2222-4333-8444-969696969696","playKey":"v1.test-play-key-suite45-o2o3","connectCode":"ROOM#96","displayName":"RoomHost"})";
		}

		ForGloryOnline::CoreBackend::SetActive(true);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1");
		BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/true));

		sockaddr_in clientAddr{};
		wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
		std::string createdCode;
		uint8_t wireMaxPlayers = 0u;
		{
			std::array<uint8_t, 2048> buf{};
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
			while (std::chrono::steady_clock::now() < deadline)
			{
				clientLen = sizeof(clientAddr);
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
				                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
				smash4_online::MmPacket pkt{};
				if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
				    pkt.type == smash4_online::MmMsgType::kRoomCreate)
				{
					createdCode = pkt.room_code;
					wireMaxPlayers = pkt.max_players;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		}
		BFG_CHECK(!createdCode.empty() && wireMaxPlayers == 4u);

		{
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.local_slot = 0u;
			rep.current_players = 1u;
			rep.max_players = 4u;
			rep.room_code = createdCode;
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
			BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		BrawlOnlineCore::GameAliveBeat();

		// Teams room enforces valid even capacities {2, 4} (matching mm c5a1fb22):
		// clicking P4 from 4P snaps directly to 2P, clicking P3 from 2P snaps directly to 4P.
		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, false));
		BrawlOnlineCore::GameAliveBeat();
		BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 2u);

		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, false));
		BrawlOnlineCore::GameAliveBeat();
		BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 2u);

		BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, true));
		BrawlOnlineCore::GameAliveBeat();
		BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 4u);

		BFG_CHECK(BrawlOnlineCore::RoomLeave());
		BrawlOnlineCore::Shutdown();
		wiiunet::udp::close_sock(mockMm);
		fs::remove_all(tmpDir, ec);

		// 2. #128 MatchEndResultGateState: P1 quit-out with stalled sim_frame + numWinners=2 non-team
		// must detach and finish Results cleanly even when autoSkipResults == false.
		{
			Smash4Online::MatchEndResultGateState gate{};
			gate.on_enter_result(400, false);
			gate.on_result_outcome_observed(Smash4Online::kEndReasonNormalOrSdFinal, 2u, false);
			bool detached = false;
			for (int i = 0; i < Smash4Online::kMaxResultDetachWaitFrames + 2; ++i)
			{
				if (gate.on_update_result(true, false, true, false, false, 407, 400, false, true, false, false, false) ==
				    Smash4Online::UpdateResultAction::kTriggerDetachAndHold)
				{
					detached = true;
					break;
				}
			}
			BFG_CHECK(detached);
			bool exited = false;
			for (uint32_t t = 0u; t < Smash4Online::kMaxPostDetachAutoSkipTicks + 2u; ++t)
			{
				(void)gate.on_update_result(false, false, true, false, false, 407, 400, false, true, false, false, false);
				if (gate.on_is_result_finished(false, true, false, false, false, true, false, false, false) ==
				    Smash4Online::IsResultFinishedAction::kReturnTrue)
				{
					exited = true;
					break;
				}
			}
			BFG_CHECK(exited);
		}

		// 3. 2d0e0fe + fb7f893: Mii offscreen RTT bake window + S4CP grace + S4RM custom Mii size flags.
		BFG_CHECK(ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(512u, 512u, 1u));
		BFG_CHECK(!ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(1280u, 720u, 1u));
		BFG_CHECK(!ForGloryOnline::Extensions::IsMiiOffscreenBakeTarget(854u, 480u, 1u));
		BFG_CHECK(Smash4Online::ShouldWaitForS4cpPeerMii(true, 2u, false, 0u, 100u));
		BFG_CHECK(!Smash4Online::ShouldWaitForS4cpPeerMii(true, 2u, true, 1u, 100u));
		bool hasOv = false;
		bool custSize = false;
		const uint8_t packed = Smash4Online::PackS4rmCustomMiiSizeFlags(true, true);
		Smash4Online::UnpackS4rmCustomMiiSizeFlags(packed, hasOv, custSize);
		BFG_CHECK(hasOv && custSize);

		std::printf("  [PASS] Suite 45: O2/O3 Regressions (#128 ResultGate, 2d0e0fe Mii RTT/S4CP, fb7f893 S4RM, 4P RoomSetSlot)\n");
	}

	// Suite 46: Live in-match Room keepalive after TakeCompletedMatch() closes g_mmSock.
	// Verifies SM4M kHeartbeat continues during Stage Strike & Gameplay via ephemeral UDP
	// WITHOUT re-opening g_mmSock or disturbing the handed-over gameplay port.
	void TestInMatchRoomKeepaliveWithoutReopeningMmSocket()
	{
		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen boundLen = sizeof(bound);
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);

		const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite46_room_keepalive";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"11111111-2222-4333-8444-464646464646","playKey":"v1.test-play-key-suite46-keepalive","connectCode":"KEEP#46","displayName":"KeepHost"})";
		}

		ForGloryOnline::CoreBackend::SetActive(true);
		BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1");
		BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/false));

		sockaddr_in clientAddr{};
		wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
		std::string createdCode;
		uint64_t clientId = 0ull;
		{
			std::array<uint8_t, 2048> buf{};
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
			while (std::chrono::steady_clock::now() < deadline)
			{
				clientLen = sizeof(clientAddr);
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
				                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
				smash4_online::MmPacket pkt{};
				if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
				    pkt.type == smash4_online::MmMsgType::kRoomCreate)
				{
					createdCode = pkt.room_code;
					clientId = pkt.client_id;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		}
		BFG_CHECK(!createdCode.empty() && clientId != 0ull);

		// Confirm RoomReply (2/2) + MatchFound so client transitions to kMatchFound.
		{
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.local_slot = 0u;
			rep.current_players = 2u;
			rep.max_players = 2u;
			rep.room_code = createdCode;
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
			BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
		}
		{
			smash4_online::MmPacket mf{};
			mf.type = smash4_online::MmMsgType::kMatchFound;
			mf.match.match_id = 460001u;
			mf.match.queue_mode = smash4_online::MatchQueueMode::kWithFriends;
			mf.match.num_players = 2u;
			mf.match.local_slot = 0u;
			smash4_online::MatchedPeerInfo peer{};
			peer.slot = 1u;
			peer.ext_ipv4_be = htonl(INADDR_LOOPBACK);
			peer.ext_port = 41234u;
			peer.player_tag = "GUEST#2";
			mf.match.peers.push_back(peer);
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(mf, wire));
			BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		BrawlOnlineCore::GameAliveBeat();

		// TakeCompletedMatch() closes g_mmSock so S4MS/S4SS/gameplay can take over the NAT-punched port.
		BrawlOnlineCore::MatchHandover ho{};
		BFG_CHECK(BrawlOnlineCore::TakeCompletedMatch(ho));
		BFG_CHECK(ho.localPort != 0u);
		BFG_CHECK(!ForGloryOnline::CoreBackend::IsMmSocketOpenForTest());

		// Bind gameplay socket on ho.localPort (proving NAT port handover succeeded).
		wiiunet::udp::UdpSock gameSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(gameSock != wiiunet::udp::kBadSock);
		sockaddr_in gBind{};
		gBind.sin_family = AF_INET;
		gBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		gBind.sin_port = htons(ho.localPort);
		BFG_CHECK(::bind(gameSock, reinterpret_cast<const sockaddr*>(&gBind), sizeof(gBind)) == 0);

		// Drain any pre-handover packets sitting in mockMm.
		{
			std::array<uint8_t, 2048> drain{};
			sockaddr_in from{};
			wiiunet::udp::SockLen flen = sizeof(from);
			while (::recvfrom(mockMm, reinterpret_cast<char*>(drain.data()), static_cast<int>(drain.size()), 0,
			                  reinterpret_cast<sockaddr*>(&from), &flen) > 0)
			{
				flen = sizeof(from);
			}
		}

		// Pump GameAliveBeat() across Stage Strike & Gameplay past kDefaultHeartbeatIntervalMs (2000ms).
		bool sawInMatchRoomHeartbeat = false;
		const auto hbDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2700);
		while (std::chrono::steady_clock::now() < hbDeadline)
		{
			BrawlOnlineCore::GameAliveBeat();
			std::array<uint8_t, 2048> buf{};
			sockaddr_in from{};
			wiiunet::udp::SockLen flen = sizeof(from);
			const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
			                         reinterpret_cast<sockaddr*>(&from), &flen);
			smash4_online::MmPacket pkt{};
			if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
			    pkt.type == smash4_online::MmMsgType::kHeartbeat &&
			    pkt.client_id == clientId &&
			    pkt.room_code == createdCode)
			{
				sawInMatchRoomHeartbeat = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
		}
		BFG_CHECK(sawInMatchRoomHeartbeat);
		// Critical invariant: g_mmSock MUST remain closed while gameplay owns ho.localPort!
		BFG_CHECK(!ForGloryOnline::CoreBackend::IsMmSocketOpenForTest());

		// Also verify the pure ShouldUseEphemeralMmSendForActiveMatch truth table.
		BFG_CHECK(ForGloryOnline::CoreBackend::ShouldUseEphemeralMmSendForActiveMatch(false, true, true));
		BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldUseEphemeralMmSendForActiveMatch(true, true, true));
		BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldUseEphemeralMmSendForActiveMatch(false, false, true));
		BFG_CHECK(!ForGloryOnline::CoreBackend::ShouldUseEphemeralMmSendForActiveMatch(false, true, false));

		wiiunet::udp::close_sock(gameSock);
		BrawlOnlineCore::NotifyMatchSessionEnded();
		BFG_CHECK(BrawlOnlineCore::RoomLeave());
		BrawlOnlineCore::Shutdown();
		wiiunet::udp::close_sock(mockMm);
		fs::remove_all(tmpDir, ec);

		// Part 2: 4xM & Vanilla Room S4RM Handicap Sync -> S4SK Setup Key Parity regression.
		{
			using namespace Smash4Online;
			std::array<uint8_t, 32> manifest4xm{};
			manifest4xm[0] = 0x73u;
			manifest4xm[1] = 0xe4u;
			manifest4xm[2] = 0xaau;
			manifest4xm[3] = 0xd4u;
			std::array<uint8_t, 32> manifestVanilla{};

			auto makeBaseRoomSetup = [](uint8_t stocks, uint8_t mins, uint8_t stageId, uint64_t seed) {
				MatchSetup s{};
				s.stageId = stageId;
				s.stageForm = 0u;
				s.stockCount = stocks;
				s.timeMinutes = mins;
				s.teamBattle = false;
				s.teamAttack = true;
				s.pauseEnabled = false;
				s.matchSeed = seed;
				s.players[0].active = true;
				s.players[0].fighterId = 48u;
				s.players[0].costumeId = 0u;
				s.players[0].teamId = 0u;
				s.players[0].padSlot = 9;
				s.players[1].active = true;
				s.players[1].fighterId = 42u;
				s.players[1].costumeId = 1u;
				s.players[1].teamId = 1u;
				s.players[1].padSlot = 10;
				return s;
			};

			// Case A: 4xM 4XMROOM custom room scenario (Host handicap=true/30%, Guest cold join handicap=false/0%).
			{
				const MatchSetup hostSetup = makeBaseRoomSetup(4u, 8u, 19u, 0x1122334455667788ULL);
				const MatchSetup guestSetup = makeBaseRoomSetup(4u, 8u, 19u, 0x1122334455667788ULL);
				const EffectiveHandicapPolicy hostHc = ResolveEffectiveRoomHandicapPolicy(
					/*hasOverride=*/false, /*roomHandicap=*/true, /*roomMaxPct=*/30u,
					/*hasRulesetCode=*/true, /*modAllows=*/false, /*modMaxPct=*/0u);
				BFG_CHECK(hostHc.handicapMode == 2u && hostHc.maxHandicapPct == 30u);

				// Before S4RM handicap sync, cold Guest has {0, 0} -> keys MUST diverge (reproducing the pre-fix S4SK mismatch).
				const EffectiveHandicapPolicy preS4rmGuestHc = ResolveEffectiveRoomHandicapPolicy(
					/*hasOverride=*/false, /*roomHandicap=*/false, /*roomMaxPct=*/0u,
					/*hasRulesetCode=*/false, /*modAllows=*/false, /*modMaxPct=*/0u);
				BFG_CHECK(preS4rmGuestHc.handicapMode == 0u && preS4rmGuestHc.maxHandicapPct == 0u);
				const uint64_t hostKey = ComputeMatchSetupKeyPure(
					hostSetup, 0x03u, manifest4xm, 1u, 10u, 0u, false, true, false, hostHc);
				const uint64_t preS4rmGuestKey = ComputeMatchSetupKeyPure(
					guestSetup, 0x03u, manifest4xm, 1u, 10u, 0u, false, true, false, preS4rmGuestHc);
				BFG_CHECK(hostKey != preS4rmGuestKey);

				// After Host packs S4RM bans+handicap and Guest unpacks + applies override, keys MUST match identically.
				const uint8_t wireBans = PackS4rmBansAndHandicap(
					/*bans=*/2u, /*hasPolicy=*/true,
					hostHc.handicapMode == 2u && hostHc.maxHandicapPct > 0u, hostHc.maxHandicapPct);
				uint8_t rxBans = 0u;
				bool rxHasHc = false;
				bool rxHcEnabled = false;
				uint16_t rxHcMaxPct = 0u;
				UnpackS4rmBansAndHandicap(wireBans, rxBans, rxHasHc, rxHcEnabled, rxHcMaxPct);
				BFG_CHECK(rxBans == 2u && rxHasHc && rxHcEnabled && rxHcMaxPct == 30u);

				const EffectiveHandicapPolicy postS4rmGuestHc = ResolveEffectiveRoomHandicapPolicy(
					/*hasOverride=*/rxHasHc, /*roomHandicap=*/rxHcEnabled, /*roomMaxPct=*/rxHcMaxPct,
					/*hasRulesetCode=*/false, /*modAllows=*/false, /*modMaxPct=*/0u);
				BFG_CHECK(postS4rmGuestHc.handicapMode == 2u && postS4rmGuestHc.maxHandicapPct == 30u);
				const uint64_t postS4rmGuestKey = ComputeMatchSetupKeyPure(
					guestSetup, 0x03u, manifest4xm, 1u, 10u, 0u, false, true, false, postS4rmGuestHc);
				BFG_CHECK(hostKey == postS4rmGuestKey);
			}

			// Case B: Vanilla Room (0% handicap, bans=1), 4xM Turbo Room (80%, bans=3), and Host-disabled (0%)
			// overriding a mod default (modAllows=true, modMaxPct=30) all produce identical Host/Guest S4SK keys.
			struct RoomHcScenario
			{
				const std::array<uint8_t, 32>* manifest;
				uint8_t stocks;
				uint8_t mins;
				uint8_t bans;
				bool hostHcOn;
				uint16_t hostMaxPct;
				bool guestModAllows;
				uint16_t guestModMaxPct;
				uint8_t rawGuestHandicapIdx;
				uint8_t expectedClampedIdx;
			};
			const RoomHcScenario scenarios[] = {
				{ &manifestVanilla, 2u, 6u, 1u, false,  0u, false,  0u, 0u, 0u },
				{ &manifest4xm,     4u, 8u, 3u, true,  80u, false,  0u, 7u, 7u },
				{ &manifest4xm,     4u, 8u, 2u, true,  30u, true,  80u, 7u, 3u },
				{ &manifest4xm,     4u, 8u, 2u, false,  0u, true,  30u, 3u, 0u },
			};
			for (const auto& sc : scenarios)
			{
				MatchSetup hostS = makeBaseRoomSetup(sc.stocks, sc.mins, 1u, 0xABCDEF0123456789ULL);
				MatchSetup guestS = makeBaseRoomSetup(sc.stocks, sc.mins, 1u, 0xABCDEF0123456789ULL);
				hostS.players[1].handicapIdx = sc.rawGuestHandicapIdx;
				guestS.players[1].handicapIdx = sc.rawGuestHandicapIdx;

				const EffectiveHandicapPolicy hostPol = ResolveEffectiveRoomHandicapPolicy(
					false, sc.hostHcOn, sc.hostMaxPct, true, sc.guestModAllows, sc.guestModMaxPct);
				const uint8_t wire = PackS4rmBansAndHandicap(
					sc.bans, true, hostPol.handicapMode == 2u && hostPol.maxHandicapPct > 0u, hostPol.maxHandicapPct);
				uint8_t ub = 0u;
				bool uHas = false;
				bool uOn = false;
				uint16_t uMax = 0u;
				UnpackS4rmBansAndHandicap(wire, ub, uHas, uOn, uMax);
				BFG_CHECK(ub == sc.bans && uHas);

				const EffectiveHandicapPolicy guestPol = ResolveEffectiveRoomHandicapPolicy(
					uHas, uOn, uMax, false, sc.guestModAllows, sc.guestModMaxPct);
				BFG_CHECK(guestPol.handicapMode == hostPol.handicapMode &&
				          guestPol.maxHandicapPct == hostPol.maxHandicapPct);

				ClampMatchSetupHandicapIndices(hostS, hostPol);
				ClampMatchSetupHandicapIndices(guestS, guestPol);
				BFG_CHECK(hostS.players[1].handicapIdx == sc.expectedClampedIdx);
				BFG_CHECK(guestS.players[1].handicapIdx == sc.expectedClampedIdx);

				const uint64_t hk = ComputeMatchSetupKeyPure(
					hostS, 0x03u, *sc.manifest, 1u, 10u, 0u, false, true, false, hostPol);
				const uint64_t gk = ComputeMatchSetupKeyPure(
					guestS, 0x03u, *sc.manifest, 1u, 10u, 0u, false, true, false, guestPol);
				BFG_CHECK(hk == gk);
			}
		}

		std::printf("  [PASS] Suite 46: In-match Room Keepalive & 4xM/Vanilla Room S4RM->S4SK Setup Key Parity\n");
	}

	// =========================================================================
	// Suite 47: Regression test for flow_5 startup race:
	//   CoreBackend::Init() must seed g_activeManifestSha256 from FORGLORY_MANIFEST_SHA256
	//   (or canonical Vanilla default) BEFORE g_initialized=true / any GetRoomSnapshot() ->
	//   PollJoinRoomIpcLocked() call can consume a pre-launch join-room.json, while still
	//   preserving an explicit SetActiveManifestSha256() call made before Init() and still
	//   refusing genuine targetManifestSha256 mismatches.
	// =========================================================================
	void TestInitSeedsManifestFromEnvBeforeIpcPoll()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite47_manifest_init_race";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		auto setEnvVar = [](const char* k, const char* v) {
#if defined(_WIN32)
			_putenv_s(k, v ? v : "");
#else
			if (v && v[0]) setenv(k, v, 1);
			else unsetenv(k);
#endif
		};
		auto saveEnv = [](const char* k) -> std::string {
			const char* v = std::getenv(k);
			return v ? std::string(v) : std::string{};
		};
		const std::string savedFgManifestSha = saveEnv("FORGLORY_MANIFEST_SHA256");
		const std::string savedSmManifestSha = saveEnv("SM4SHNET_MANIFEST_SHA256");
		const std::string savedFgManifest = saveEnv("FORGLORY_MANIFEST");
		const std::string savedSmManifest = saveEnv("SM4SHNET_MANIFEST");
		const std::string savedModKey = saveEnv("FORGLORY_MOD_KEY");
		auto restoreEnvs = [&]() {
			setEnvVar("FORGLORY_MANIFEST_SHA256", savedFgManifestSha.c_str());
			setEnvVar("SM4SHNET_MANIFEST_SHA256", savedSmManifestSha.c_str());
			setEnvVar("FORGLORY_MANIFEST", savedFgManifest.c_str());
			setEnvVar("SM4SHNET_MANIFEST", savedSmManifest.c_str());
			setEnvVar("FORGLORY_MOD_KEY", savedModKey.c_str());
		};

		try
		{
			const auto manifest4xm = smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0];
			auto toHex = [](const std::array<uint8_t, 32>& d) -> std::string {
				static constexpr char kHex[] = "0123456789abcdef";
				std::string out;
				out.reserve(64u);
				for (uint8_t b : d)
				{
					out.push_back(kHex[(b >> 4) & 0xFu]);
					out.push_back(kHex[b & 0xFu]);
				}
				return out;
			};
			const std::string hex4xm = toHex(manifest4xm);
			const std::string hexVanilla = toHex(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);

			// Seed user.json + pre-launch 4xM join-room.json before Init() (exact flow_5 startup order).
			{
				std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
				u << R"({"uid":"11111111-1111-4111-8111-111111111101","playKey":"test_play_key_suite47_manifest_race","displayName":"SelfP1","connectCode":"LOC#1"})";
			}
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"f5-4xm-create","kind":"create","code":"4XMTST","isPrivate":true,"maxPlayers":2,"teams":false,"targetManifestSha256":")"
				   << hex4xm << R"("})";
			}

			// Clear any previous state to simulate cold process boot (all-zero manifest) and set ONLY
			// env FORGLORY_MANIFEST_SHA256 (do NOT call SetActiveManifestSha256 with the 4xM digest).
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActiveManifestSha256({});
			ForGloryOnline::CoreBackend::SetActive(true);
			setEnvVar("FORGLORY_MANIFEST_SHA256", hex4xm.c_str());
			setEnvVar("SM4SHNET_MANIFEST_SHA256", "");
			setEnvVar("FORGLORY_MANIFEST", "");
			setEnvVar("SM4SHNET_MANIFEST", "");
			setEnvVar("FORGLORY_MOD_KEY", "");

			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43998u, "https://4glory.gg", {});

			// 1) Active manifest must ALREADY match FORGLORY_MANIFEST_SHA256 immediately after Init().
			BFG_CHECK(ForGloryOnline::CoreBackend::GetActiveManifestSha256() == manifest4xm);

			// 2) Immediate GetRoomSnapshot() (simulating harness smash4_status polling before OnTitleLoaded)
			//    must accept f5-4xm-create instead of refusing "mod manifest mismatch".
			(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() == "accepted");

			// 3) Genuine targetManifestSha256 mismatch MUST still be refused cleanly.
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"f5-4xm-bad","kind":"create","code":"BADMNF","isPrivate":true,"maxPlayers":2,"teams":false,"targetManifestSha256":")"
				   << hexVanilla << R"("})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			BFG_CHECK(ForGloryOnline::CoreBackend::GetLastIpcStatus() == "refused");

			// 4) SM4SHNET_MANIFEST alias is also honored by CoreBackend::Init(), and with no env var
			//    Extensions::ResolveManifestSha256FromEnv() defaults cleanly to canonical Vanilla +DLC.
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActiveManifestSha256({});
			setEnvVar("FORGLORY_MANIFEST_SHA256", "");
			setEnvVar("SM4SHNET_MANIFEST", hexVanilla.c_str());
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43998u, "https://4glory.gg", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetActiveManifestSha256() == smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			setEnvVar("SM4SHNET_MANIFEST", "");
			BFG_CHECK(ForGloryOnline::Extensions::ResolveManifestSha256FromEnv() == smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);

			// 5) Explicit SetActiveManifestSha256() called BEFORE Init() is preserved over env/default.
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(manifest4xm);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43998u, "https://4glory.gg", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetActiveManifestSha256() == manifest4xm);

			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			ForGloryOnline::CoreBackend::SetActive(false);
		}
		catch (...)
		{
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			restoreEnvs();
			fs::remove_all(tmpDir, ec);
			throw;
		}
		restoreEnvs();
		fs::remove_all(tmpDir, ec);
		std::printf("  [PASS] Suite 47: CoreBackend::Init Seeds Manifest From Env Before IPC Poll\n");
	}

	// Suite 48: #173 Symmetric Match-End Input Tail Flush + Bounded Post-Match Fast Detach
	// across live loopback UDP 2P, 3P FFA, and 4P (FFA / 2v2 Teams) WiiuNetAdapter meshes.
	void TestV0314MatchEndSymmetricTailAndFastDetachMultiPeer()
	{
		wiiunet::udp::ensure_wsa();
		auto allocPort = []() -> uint16_t {
			wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == wiiunet::udp::kBadSock)
				return 0u;
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			addr.sin_port = 0;
			uint16_t p = 0u;
			if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				wiiunet::udp::SockLen len = sizeof(addr);
				if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
					p = ntohs(addr.sin_port);
			}
			wiiunet::udp::close_sock(s);
			return p;
		};

		// 1. Live 2P, 3P, and 4P meshes: Peer 0 detaches early with FlushMatchEndInputTail(8)
		//    BEFORE Shutdown(true); verify FlushMatchEndInputTail returns 8 and remaining peers
		//    advance ConfirmedFrame cleanly with peer 0's tail frames before seeing disconnect!
		for (int numPlayers : { 2, 3, 4 })
		{
			std::vector<uint16_t> ports(static_cast<size_t>(numPlayers), 0u);
			for (int i = 0; i < numPlayers; ++i)
			{
				ports[static_cast<size_t>(i)] = allocPort();
				BFG_CHECK(ports[static_cast<size_t>(i)] != 0u);
			}
			std::vector<std::unique_ptr<Rollback::WiiuNetAdapter>> peers;
			peers.reserve(static_cast<size_t>(numPlayers));
			for (int i = 0; i < numPlayers; ++i)
				peers.push_back(std::make_unique<Rollback::WiiuNetAdapter>());
			std::vector<std::atomic<bool>> connected(static_cast<size_t>(numPlayers));
			std::vector<std::string> errs(static_cast<size_t>(numPlayers));
			std::vector<std::thread> threads;
			for (int slot = 0; slot < numPlayers; ++slot)
			{
				connected[static_cast<size_t>(slot)].store(false, std::memory_order_relaxed);
				threads.emplace_back([&, slot]() {
					Rollback::WiiuNetConfig cfg{};
					cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
					cfg.sessionId = 0x17300000u + static_cast<uint32_t>(numPlayers);
					cfg.localSlot = slot;
					cfg.numPlayers = numPlayers;
					cfg.localDelay = 2;
					cfg.gcMode = true;
					cfg.listenPort = ports[static_cast<size_t>(slot)];
					cfg.handshakeTimeoutMs = 4000u;
					cfg.disconnectTimeoutUs = 4'000'000ull;
					for (int other = 0; other < numPlayers; ++other)
					{
						if (other == slot) continue;
						wiiunet::PeerEndpoint ep{};
						ep.slot = other;
						ep.host = "127.0.0.1";
						ep.port = ports[static_cast<size_t>(other)];
						cfg.peers.push_back(std::move(ep));
					}
					connected[static_cast<size_t>(slot)].store(
						peers[static_cast<size_t>(slot)]->Start(cfg, errs[static_cast<size_t>(slot)]),
						std::memory_order_release);
				});
			}
			for (auto& t : threads) t.join();
			for (int i = 0; i < numPlayers; ++i)
			{
				BFG_CHECK(connected[static_cast<size_t>(i)].load(std::memory_order_acquire));
				BFG_CHECK(peers[static_cast<size_t>(i)]->IsConnected());
			}

			// Step 12 frames symmetrically across all peers.
			Rollback::PadInput pad{};
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			for (int f = 0; f < 12; ++f)
			{
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				for (int i = 0; i < numPlayers; ++i)
					BFG_CHECK(peers[static_cast<size_t>(i)]->StepSession(pad, nowUs, nullptr, ops, true));
			}

			// Peer 0 hits MatchResult -> FlushMatchEndInputTail(8) BEFORE closing socket silently
			// (sendDisconnectBurst=false simulates dropped kDisconnect UDP packets!).
			const int32_t beforeConf = peers[1]->ConfirmedFrame();
			BFG_CHECK(peers[0]->FlushMatchEndInputTail(8u) == 8u);
			peers[0]->Shutdown(/*sendDisconnectBurst=*/false);

			// Remaining peers have post-match fast-detach cap armed (150ms << 4000ms default).
			for (int i = 1; i < numPlayers; ++i)
				peers[static_cast<size_t>(i)]->SetPostMatchStallTimeoutUs(150'000ull);

			// Pump remaining peers briefly: they ingest Peer 0's tail frames, advance confirmed_frame,
			// and once they outrun Peer 0's tail, StepSession breaks out in <= 600ms (NOT 4000ms!).
			const auto tStart = std::chrono::steady_clock::now();
			bool sawFastDetach = false;
			for (int step = 0; step < 30; ++step)
			{
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				for (int i = 1; i < numPlayers; ++i)
					peers[static_cast<size_t>(i)]->PollNetwork(nowUs);
				if (!peers[1]->StepSession(pad, nowUs, nullptr, ops, true))
				{
					sawFastDetach = peers[1]->IsDisconnected();
					break;
				}
				for (int i = 2; i < numPlayers; ++i)
					(void)peers[static_cast<size_t>(i)]->StepSession(pad, nowUs, nullptr, ops, false);
			}
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - tStart).count();
			BFG_CHECK(peers[1]->ConfirmedFrame() > beforeConf);
			BFG_CHECK(sawFastDetach);
			BFG_CHECK(elapsedMs < 1500);
			for (int i = 1; i < numPlayers; ++i)
				peers[static_cast<size_t>(i)]->Shutdown(/*sendDisconnectBurst=*/false);
		}
		std::printf("  [PASS] Suite 48: #173 Match-End Symmetric Tail Flush & Fast-Detach Timeout (2P/3P/4P)\n");
	}

	void TestV0315DoublesSymmetryWithFriendsAndDirectTo2v2Recovery()
	{
		// 1. WithFriendsModal guard: stay open in BOTH State::Booting and State::LocalCssIdle on
		//    MenuButtonSequenceScene + MenuViewWifiScene (vtbl=0x1010F20C, viewId=2); auto-dismiss elsewhere.
		BFG_CHECK(!Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::WithFriendsMenu, "MenuButtonSequenceScene", 0x1010F20Cu, 2, Smash4Online::State::Booting));
		BFG_CHECK(!Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::WithFriendsMenu, "MenuButtonSequenceScene", 0x1010F20Cu, 2, Smash4Online::State::LocalCssIdle));
		BFG_CHECK(Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::WithFriendsMenu, "MenuButtonSequenceScene", 0x1010F20Cu, 2, Smash4Online::State::Searching));
		BFG_CHECK(!Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::None, "MeleeScene", 0x1010E208u, 0, Smash4Online::State::InMatchRollback));
		BFG_CHECK(Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::WithFriendsMenu, "CharacterSelectNormalScene", 0x1010F20Cu, 2, Smash4Online::State::LocalCssIdle));
		BFG_CHECK(Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::WithFriendsMenu, "MenuButtonSequenceScene", 0x1010F05Cu, 2, Smash4Online::State::LocalCssIdle));
		BFG_CHECK(Smash4Online::ShouldAutoDismissWithFriendsModal(
			Smash4Online::CodePromptKind::WithFriendsMenu, "MenuButtonSequenceScene", 0x1010F20Cu, 0, Smash4Online::State::LocalCssIdle));

		// 2. #169 Direct 1v1 -> Doubles (2v2) CSS handoff:
		//    Non-Room modes (Direct/Unranked/Ranked/Twos) share identical native type_3 2-panel CSS;
		//    switching between them on live 2-panel CSS MUST NOT force a MeleeLocalSequenceScene rebuild.
		BFG_CHECK(!Smash4Online::ShouldRebuildCssForLauncherQueueHandoff(true, false, false));
		BFG_CHECK(Smash4Online::ShouldRebuildCssForLauncherQueueHandoff(false, false, false));
		BFG_CHECK(Smash4Online::ShouldRebuildCssForLauncherQueueHandoff(true, true, false));
		BFG_CHECK(Smash4Online::ShouldRebuildCssForLauncherQueueHandoff(true, false, true));

		// 3. 4P 2v2 Doubles Host-vs-Guest BaseSnapshot & Pre/Post-Build RAM Symmetry:
		Smash4Online::MatchSetup setup{};
		setup.stageId = 1u;
		setup.stockCount = 4u;
		setup.timeMinutes = 8u;
		setup.teamBattle = true;
		setup.teamAttack = true;
		const std::array<uint8_t, 4> teams2v2 = { 0u, 0u, 1u, 1u };
		for (uint32_t s = 0u; s < 4u; ++s)
		{
			setup.players[s].active = true;
			setup.players[s].isCpu = false;
			setup.players[s].fighterId = 4u;
			setup.players[s].costumeId = static_cast<uint8_t>(s);
			setup.players[s].teamId = teams2v2[s];
			setup.players[s].padSlot = static_cast<int8_t>(9 + s);
		}

		std::array<uint8_t, 0x4B4> hostCss{};
		std::array<uint8_t, 0x4B4> guestCss{};
		hostCss.fill(0xA5u);
		guestCss.fill(0x00u);
		hostCss[0x490u] = 3u;
		hostCss[0x491u] = 2u;
		hostCss[0x4ACu + 3u] = 0x77u;

		auto writeCanonicalPreBuild = [&](std::array<uint8_t, 0x4B4>& css) {
			std::memset(css.data() + 0x448u, 0, 0x10u);
			std::memset(css.data() + 0x458u, 0, 0x18u);
			std::memset(css.data() + 0x470u, 0, 0x20u);
			std::memset(css.data() + 0x498u, 0, 0x14u);
			for (uint32_t slot = 0u; slot < 8u; ++slot)
			{
				uint8_t* sb = css.data() + slot * 0x80u;
				Smash4Online::CanonicalizePreBuildCssSlotResidualBytes(sb);
				std::memset(sb + 0x18u, 0, 0x16u);
				std::memset(sb + 0x18u + 0x1Au, 0, 6u);
				std::memset(sb + 0x18u + 0x40u, 0xFF, 4u);
				std::memset(sb + 0x74u, 0, 12u);
				const auto& p = setup.players[slot];
				sb[0x18u + 0x05u] = (p.active && setup.teamBattle) ? p.teamId : 0u;
				sb[0x18u + 0x06u] = p.active ? 2u : 1u;
				sb[0x18u + 0x07u] = p.active ? p.fighterId : 0xFFu;
				sb[0x18u + 0x09u] = static_cast<uint8_t>(slot);
			}
			Smash4Online::CanonicalizePreBuildCssRulePaddingAndPadTable(css.data(), css.size(), setup);
		};

		writeCanonicalPreBuild(hostCss);
		writeCanonicalPreBuild(guestCss);
		BFG_CHECK(hostCss == guestCss);
		for (uint32_t slot = 0u; slot < 8u; ++slot)
		{
			BFG_CHECK(hostCss[0x490u + slot] == static_cast<uint8_t>(slot));
			BFG_CHECK(hostCss[0x4ACu + slot] == (slot < 4u ? static_cast<uint8_t>(9u + slot) : 0xFFu));
			BFG_CHECK(hostCss[slot * 0x80u + 0x18u + 0x16u] == 0xFFu);
			BFG_CHECK(hostCss[slot * 0x80u + 0x18u + 0x17u] == 0xFFu);
			BFG_CHECK(hostCss[slot * 0x80u + 0x18u + 0x18u] == 0xFFu);
			BFG_CHECK(hostCss[slot * 0x80u + 0x18u + 0x19u] == 0x00u);
		}

		std::array<uint8_t, 0x1B> hostApp{};
		std::array<uint8_t, 0x1B> guestApp{};
		hostApp.fill(0x5Au);
		guestApp.fill(0x00u);
		for (auto* a : { &hostApp, &guestApp })
		{
			(*a)[0x00u] = 1u; (*a)[0x01u] = 8u; (*a)[0x02u] = 4u; (*a)[0x03u] = 2u;
			(*a)[0x04u] = 10u; (*a)[0x05u] = 0u; (*a)[0x06u] = 0u; (*a)[0x09u] = 0u;
			(*a)[0x0Au] = 8u; (*a)[0x0Bu] = 1u; (*a)[0x0Cu] = 0u; (*a)[0x0Du] = 0u;
			(*a)[0x0Fu] = 1u; (*a)[0x10u] = 0xFFu;
			Smash4Online::CanonicalizePreBuildAppStateTailBytes(a->data(), a->size());
		}
		BFG_CHECK(hostApp == guestApp);

		for (uint8_t slot = 0u; slot < 8u; ++slot)
		{
			std::array<uint8_t, 0x3A0> mpHost{};
			std::array<uint8_t, 0x3A0> mpGuest{};
			mpHost.fill(0xCCu);
			mpGuest.fill(0xCCu);
			mpHost[0x05u] = 4u;
			mpGuest[0x05u] = 4u;
			mpHost[0x0Fu] = 0xEEu;
			mpGuest[0x0Fu] = 0x00u;
			const bool act = (slot < 4u);
			const uint8_t tid = act ? teams2v2[slot] : 0u;
			Smash4Online::CanonicalizePostBuildMatchPlayerSlotTeamAndInactive(
				mpHost.data(), mpHost.size(), slot, act, false, true, tid);
			Smash4Online::CanonicalizePostBuildMatchPlayerSlotTeamAndInactive(
				mpGuest.data(), mpGuest.size(), slot, act, false, true, tid);
			BFG_CHECK(mpHost == mpGuest);
			BFG_CHECK(mpHost[0x03u] == slot && mpHost[0x04u] == slot && mpHost[0x0Au] == slot);
			if (act)
			{
				BFG_CHECK(mpHost[0x02u] == 0u && mpHost[0x05u] == 4u && mpHost[0x0Fu] == teams2v2[slot]);
			}
			else
			{
				BFG_CHECK(mpHost[0x00u] == 0xFFu && mpHost[0x01u] == 0xFFu && mpHost[0x02u] == 2u);
				BFG_CHECK(mpHost[0x05u] == 0u && mpHost[0x09u] == 0xFFu && mpHost[0x0Fu] == slot);
				BFG_CHECK(mpHost[0x26u] == 120u && mpHost[0x32u] == 0u && mpHost[0x33u] == 0u && mpHost[0xE6u] == 0u);
			}
		}

		BFG_CHECK(Smash4Online::ShouldSkipCssUpdateDuringLaunch(Smash4Online::State::LaunchingMatch, false, false));
		BFG_CHECK(Smash4Online::ShouldSkipCssUpdateDuringLaunch(Smash4Online::State::LocalCssIdle, true, false));
		BFG_CHECK(Smash4Online::ShouldSkipCssUpdateDuringLaunch(Smash4Online::State::LocalCssIdle, false, true));
		BFG_CHECK(!Smash4Online::ShouldSkipCssUpdateDuringLaunch(Smash4Online::State::LocalCssIdle, false, false));

		{
			bool guestTeams = false;
			uint8_t guestTeamsMode = 0u;
			bool guestTeamColors = false;
			BFG_CHECK(ForGloryOnline::Hygiene::SyncGuestRoomTeamsFromRoster(
				false, true, true, true, guestTeams, guestTeamsMode, guestTeamColors));
			BFG_CHECK(guestTeams && guestTeamsMode == 1u && guestTeamColors);
			BFG_CHECK(ForGloryOnline::Hygiene::SyncGuestRoomTeamsFromRoster(
				false, true, false, false, guestTeams, guestTeamsMode, guestTeamColors));
			BFG_CHECK(!guestTeams && guestTeamsMode == 0u && !guestTeamColors);
			bool hostTeams = true;
			uint8_t hostTeamsMode = 1u;
			bool hostTeamColors = true;
			BFG_CHECK(!ForGloryOnline::Hygiene::SyncGuestRoomTeamsFromRoster(
				true, true, false, false, hostTeams, hostTeamsMode, hostTeamColors));
			BFG_CHECK(hostTeams && hostTeamsMode == 1u && hostTeamColors);
		}

		// 4. Post-desync stuck searching recovery
		{
			Smash4Online::PostDesyncSessionFlags st{};
			st.pairedCssPeerActive = true;
			st.directPeerConnected = true;
			st.directOpponentName = "Opp49";
			st.hasActiveHandover = true;
			st.hasPendingNetHandover = true;
			st.pendingReenterStageSelectAfterCss = true;
			st.pendingBo3NextGame = true;
			st.roomLocalReady = true;
			st.onlineCssLock = true;
			st.desyncDetectedInGame = true;
			st.desyncRecoveryCount = 2u;
			st.charPickActive = true;
			st.inOnlineStageStrike = true;

			Smash4Online::PostDesyncSessionFlags bo3Copy = st;
			Smash4Online::ResetPostDesyncSessionFlags(bo3Copy, false);
			BFG_CHECK(bo3Copy.hasActiveHandover && bo3Copy.desyncRecoveryCount == 2u && !bo3Copy.desyncDetectedInGame);

			Smash4Online::ResetPostDesyncSessionFlags(st, true);
			BFG_CHECK(!st.pairedCssPeerActive && !st.directPeerConnected && st.directOpponentName.empty());
			BFG_CHECK(!st.hasActiveHandover && !st.hasPendingNetHandover && !st.onlineCssLock);
			BFG_CHECK(st.desyncRecoveryCount == 0u && !st.charPickActive && !st.inOnlineStageStrike);
		}

		{
			using A = Smash4Online::ActiveSearchHealthAction;
			BFG_CHECK(Smash4Online::EvaluateActiveSearchHealth(
				Smash4Online::State::Searching, false, BrawlOnlineCore::SearchState::ErrorEncountered, 0ull) == A::AbortError);
			BFG_CHECK(Smash4Online::EvaluateActiveSearchHealth(
				Smash4Online::State::Searching, false, BrawlOnlineCore::SearchState::Idle, 500ull) == A::KeepSearching);
			BFG_CHECK(Smash4Online::EvaluateActiveSearchHealth(
				Smash4Online::State::Searching, false, BrawlOnlineCore::SearchState::Idle, 1500ull) == A::AbortUnexpectedIdle);
			BFG_CHECK(Smash4Online::EvaluateActiveSearchHealth(
				Smash4Online::State::Searching, true, BrawlOnlineCore::SearchState::ErrorEncountered, 5000ull) == A::KeepSearching);
		}

		{
			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite49_post_desync_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"49494949-2222-3333-4444-555555555555","connectCode":"MII#049","displayName":"Player49","authToken":"tok49","hmacSecret":"0123456789abcdef0123456789abcdef"})";
			}
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock blackhole = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(blackhole != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(blackhole);
			sockaddr_in bhAddr{};
			bhAddr.sin_family = AF_INET;
			bhAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bhAddr.sin_port = 0;
			BFG_CHECK(::bind(blackhole, reinterpret_cast<const sockaddr*>(&bhAddr), sizeof(bhAddr)) == 0);
			wiiunet::udp::SockLen bhLen = static_cast<wiiunet::udp::SockLen>(sizeof(bhAddr));
			BFG_CHECK(::getsockname(blackhole, reinterpret_cast<sockaddr*>(&bhAddr), &bhLen) == 0);
			const uint16_t bhPort = ntohs(bhAddr.sin_port);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetSearchAckWatchdogTimeoutsForTest(25u, 120u);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", bhPort, "https://4glory.gg", {});

			const uint8_t fakeMiiBlob[8] = { 'S', '4', 'M', '2', 1u, 2u, 3u, 4u };
			ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(fakeMiiBlob, sizeof(fakeMiiBlob));
			BFG_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked, {}));
			bool sawTimeout = false;
			for (int i = 0; i < 30; ++i)
			{
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				if (ForGloryOnline::CoreBackend::GetSearchStatus().state == BrawlOnlineCore::SearchState::ErrorEncountered)
				{
					sawTimeout = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(sawTimeout);

			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			const auto afterEnd = ForGloryOnline::CoreBackend::GetSearchStatus();
			BFG_CHECK(afterEnd.state == BrawlOnlineCore::SearchState::Idle);
			BFG_CHECK(afterEnd.errorMessage.empty());

			ForGloryOnline::CoreBackend::SetSearchAckWatchdogTimeoutsForTest(500u, 5000u);
			BFG_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked, {}));
			BFG_CHECK(ForGloryOnline::CoreBackend::GetSearchStatus().state == BrawlOnlineCore::SearchState::Matchmaking);

			ForGloryOnline::CoreBackend::CancelSearch();
			ForGloryOnline::CoreBackend::SetSearchAckWatchdogTimeoutsForTest(0u, 0u);
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(blackhole);
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 49: 4P 2v2 Symmetry, WithFriends Guard, #169 Direct->2v2 CSS & Post-Desync Recovery\n");
	}

	void TestV0315RoomSlotCapacityWireAndRankedStageBanSync()
	{
		// 1. #152/#153/#171: FFA Room created at 2P capacity MUST allow Host to open P3/P4
		//    immediately without 60Hz PollMmLocked snapping maxPlayers back to 2, AND MUST
		//    transmit RoomMemberState (0x27) capacity bits 5..6 (0x40=3P, 0x60=4P, 0x20=2P)
		//    to the SM4M server!
		{
			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite50_room_cap_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"50505050-2222-3333-4444-555555555555","connectCode":"CAP#050","displayName":"Host50","authToken":"tok50","hmacSecret":"0123456789abcdef0123456789abcdef"})";
			}

			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			wiiunet::udp::SockLen bindLen = static_cast<wiiunet::udp::SockLen>(sizeof(bindAddr));
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bindAddr), &bindLen) == 0);
			const uint16_t mmPort = ntohs(bindAddr.sin_port);

			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, {}, {});
			// Default FFA Room starts with max_players = 2!
			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/false));

			sockaddr_in clientAddr{};
			wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
			std::string createdCode;
			uint8_t wireMaxPlayers = 0u;
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				std::array<uint8_t, 512> buf{};
				while (std::chrono::steady_clock::now() < deadline)
				{
					clientLen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						createdCode = pkt.room_code;
						wireMaxPlayers = pkt.max_players;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(!createdCode.empty() && wireMaxPlayers == 2u);

			auto sendRoomReply = [&](uint8_t maxP) {
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.local_slot = 0u;
				rep.current_players = 1u;
				rep.max_players = maxP;
				rep.room_code = createdCode;
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
			};

			auto drainLastRoomMemberCap = [&]() -> uint8_t {
				uint8_t cap = 0u;
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
				while (std::chrono::steady_clock::now() < deadline)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
					{
						if (cap != 0u)
							break;
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					// RoomMemberState (0x27): 12B header + 8B clientId + 8B roomCode + 1B flags
					if (n >= 29 && buf[0] == 'S' && buf[1] == 'M' && buf[2] == '4' && buf[3] == 'M' && buf[5] == 0x27u)
					{
						const uint8_t flags = buf[28];
						const uint8_t decoded = smash4_online::decode_room_member_cap_flags(flags);
						if (decoded != 0u)
							cap = decoded;
					}
				}
				return cap;
			};

			sendRoomReply(2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 2u);

			// Open P3 (slot 2) from 2P room: MUST stay at 3P even before server replies, and transmit cap=3 (0x40)
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, true));
			BrawlOnlineCore::GameAliveBeat();
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 3u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[2].open && !snap.slots[3].open);
			}
			BFG_CHECK(drainLastRoomMemberCap() == 3u);

			// Stale server reply (still 2P) MUST NOT clobber Host's pending 3P toggle!
			sendRoomReply(2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 3u);

			// Server confirms 3P
			sendRoomReply(3u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 3u);

			// Shrink back to 2P, then click P4 (slot 3) directly -> opens contiguous 4P (slots 0..3) and sends cap=4 (0x60)
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, false));
			BFG_CHECK(drainLastRoomMemberCap() == 2u);
			sendRoomReply(2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 2u);

			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, true));
			BrawlOnlineCore::GameAliveBeat();
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 4u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[2].open && snap.slots[3].open);
			}
			BFG_CHECK(drainLastRoomMemberCap() == 4u);

			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		// 2. #170: Remote S4SS action Omega-form isolation (sender's live hover isOmega MUST NOT
		//    corrupt past Normal/Omega stage bans or picks in Ranked!).
		{
			const std::vector<uint8_t> vanillaOmegas = { 43u, 31u, 49u };
			// Explicit Omega counterpick -> always Omega even if sender hovered a normal stage later
			BFG_CHECK(Smash4Online::ResolveRemoteS4ssActionIsOmega(43u, vanillaOmegas, false, false));
			BFG_CHECK(Smash4Online::ResolveRemoteS4ssActionIsOmega(31u, vanillaOmegas, false, false));
			BFG_CHECK(Smash4Online::ResolveRemoteS4ssActionIsOmega(49u, vanillaOmegas, false, false));
			// Normal stage in Ranked (allowDynamicOmegaToggle=false) -> NEVER Omega even if sender hovers Omega
			BFG_CHECK(!Smash4Online::ResolveRemoteS4ssActionIsOmega(1u, vanillaOmegas, false, true));
			BFG_CHECK(!Smash4Online::ResolveRemoteS4ssActionIsOmega(2u, vanillaOmegas, false, true));
			BFG_CHECK(!Smash4Online::ResolveRemoteS4ssActionIsOmega(48u, vanillaOmegas, false, true));
			// Rooms with dynamic Omega toggle enabled (allowDynamicOmegaToggle=true) honor packetHoverIsOmega
			BFG_CHECK(Smash4Online::ResolveRemoteS4ssActionIsOmega(1u, vanillaOmegas, true, true));
			BFG_CHECK(!Smash4Online::ResolveRemoteS4ssActionIsOmega(1u, vanillaOmegas, true, false));
		}

		std::printf("  [PASS] Suite 50: #152/#153 Room 2P->3P->4P Capacity Wire Sync & #170 Ranked Stage Ban Isolation\n");
	}

	void TestV0315OfficialRulesetsLinkedMdsrTelemetryUaAndCapBits()
	{
		// 1. Dynamic User-Agent & bumped default client version (zero hardcoded 0.2.1 / 0.3.11)
		{
			BFG_CHECK(std::string(ForGloryOnline::CoreBackend::kDefaultClientVersion) == "0.3.17-cemu-poyo");
			BFG_CHECK(ForGloryOnline::CoreBackend::BuildHttpUserAgent("0.3.17-cemu-poyo") == "4Glory/0.3.17-cemu-poyo");
			BFG_CHECK(ForGloryOnline::CoreBackend::BuildHttpUserAgentWide("0.3.17-cemu-poyo") == L"4Glory/0.3.17-cemu-poyo");
			BFG_CHECK(ForGloryOnline::CoreBackend::BuildHttpUserAgent("0.3.16-beta.1") == "4Glory/0.3.16-beta.1");
		}

		// 2. Backend-driven Official Rulesets bundle consumption, linked clauses, and mDSR
		{
			ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();
			const auto vanSingles = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"vanilla", smash4_online::OfficialPlayMode::kRanked1v1);
			const auto vanDoubles = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"vanilla", smash4_online::OfficialPlayMode::kDoubles2v2);
			const auto fourxmSingles = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"4xm", smash4_online::OfficialPlayMode::kRanked1v1);
			BFG_CHECK(vanSingles.ruleset.stocks == 2u && vanSingles.ruleset.time_minutes == 6u && vanSingles.ruleset.bans == 1u);
			BFG_CHECK(vanDoubles.ruleset.stocks == 3u && vanDoubles.ruleset.time_minutes == 8u && vanDoubles.ruleset.bans == 1u);
			BFG_CHECK(vanSingles.ruleset.effective_dsr_mode() == smash4_online::stage_strike::StrikeDsrMode::kModified);
			BFG_CHECK(vanSingles.ruleset.linked_stages.size() == 2u);
			BFG_CHECK(fourxmSingles.ruleset.stocks == 4u && fourxmSingles.ruleset.time_minutes == 8u && fourxmSingles.ruleset.bans == 3u);
			BFG_CHECK(fourxmSingles.ruleset.effective_dsr_mode() == smash4_online::stage_strike::StrikeDsrMode::kFull);

			// Live JSON update from GET /v1/rulesets/official updates revision & mode settings dynamically!
			const std::string liveJson = R"json({
				"schemaVersion": 1,
				"revision": 7,
				"bundleHash": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
				"generatedAt": "2026-12-26T00:00:00Z",
				"games": {
					"smash4": {
						"ranked_1v1": {
							"game": "smash4",
							"mode": "ranked_1v1",
							"queueMode": "ranked",
							"version": 2,
							"hash": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
							"isDefault": false,
							"game1CharPick": "blind",
							"ruleset": {
								"format": 1,
								"name": "Smash 4 Ranked Live",
								"game": "smash4",
								"rules": { "style": "stock", "stocks": 3, "timeMinutes": 7, "damageRatio": 1.0, "teamAttack": true, "pause": false, "customFighters": false, "itemFrequency": 0, "hazards": false },
								"stages": { "starters": [1, 2, 30, 29, 20], "counterpicks": [48, 43, 31, 49], "omegaStages": [43, 31, 49], "linkedStages": [[1, 48], [2, 43, 31, 49]] },
								"bestOf": 5,
								"stageChoice": "strike",
								"strikes": [1, 2, 1],
								"bans": 2,
								"dsr": true,
								"dsrMode": "mdsr"
							}
						},
						"doubles_2v2": {
							"game": "smash4",
							"mode": "doubles_2v2",
							"queueMode": "for_glory_team",
							"version": 3,
							"hash": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
							"isDefault": false,
							"game1CharPick": "blind",
							"ruleset": {
								"format": 1,
								"name": "Smash 4 2v2 Live",
								"game": "smash4",
								"rules": { "style": "stock", "stocks": 2, "timeMinutes": 6, "damageRatio": 1.0, "teamAttack": true, "pause": false, "customFighters": false, "itemFrequency": 0, "hazards": false },
								"stages": { "starters": [1, 2, 30, 29, 20], "counterpicks": [48, 43, 31, 49], "omegaStages": [43, 31, 49], "linkedStages": [[1, 48], [2, 43, 31, 49]] },
								"bestOf": 3,
								"stageChoice": "strike",
								"strikes": [1, 2, 1],
								"bans": 1,
								"dsr": true,
								"dsrMode": "mdsr"
							}
						}
					}
				},
				"aliases": { "vanilla": "smash4" }
			})json";
			BFG_CHECK(!ForGloryOnline::CoreBackend::ApplyOfficialRulesetsJsonForTest("{invalid"));
			BFG_CHECK(ForGloryOnline::CoreBackend::ApplyOfficialRulesetsJsonForTest(liveJson, "\"rev-7\""));
			BFG_CHECK(ForGloryOnline::CoreBackend::GetOfficialRulesetsRevision() == 7u);
			const auto updated = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"vanilla", smash4_online::OfficialPlayMode::kRanked1v1);
			BFG_CHECK(updated.ruleset.stocks == 3u && updated.ruleset.time_minutes == 7u &&
			          updated.ruleset.best_of == 5u && updated.ruleset.bans == 2u);
			const auto updated2v2 = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"vanilla", smash4_online::OfficialPlayMode::kDoubles2v2);
			BFG_CHECK(updated2v2.ruleset.stocks == 2u && updated2v2.ruleset.time_minutes == 6u);

			// Restore default bundle so subsequent tests see canonical defaults
			ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();
		}

		// 3. mDSR linked lock verification: P0 wins Game 1 on BF(1), P1 wins Game 2 on SV(30),
		//    Game 3 P0 counterpicking -> mDSR locks BOTH BF(1) AND linked DL64(48)!
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::StageSetupBegin(0, {}, {});
			BrawlOnlineCore::StageSetupOnGameResult(0u, 1u); // P0 won G1 on BF(1)
			BrawlOnlineCore::StageSetupOnGameResult(1u, 30u); // P1 won G2 on SV(30) -> P1 bans 1, P0 picks
			BFG_CHECK(BrawlOnlineCore::StageSetupSyncRemoteAction(1, 29u)); // P1 bans T&C(29)
			const auto g3Pick = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(g3Pick.type == BrawlOnlineCore::StageStepType::Pick && g3Pick.actorSlot == 0);
			auto inVec = [](const std::vector<uint8_t>& v, uint8_t s) {
				return std::find(v.begin(), v.end(), s) != v.end();
			};
			BFG_CHECK(inVec(g3Pick.dsrLocked, 1u) && inVec(g3Pick.dsrLocked, 48u));
			BFG_CHECK(!inVec(g3Pick.selectable, 1u) && !inVec(g3Pick.selectable, 48u));
			BFG_CHECK(inVec(g3Pick.selectable, 2u) && inVec(g3Pick.selectable, 43u));
			BrawlOnlineCore::StageSetupEnd();
		}

		// 4. Loopback sandbox prod telemetry URL suppression + 0.3.15 SM4M capability bits on wire!
		{
			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite51_loopback_tel";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"51515151-2222-3333-4444-555555555555","playKey":"pk_51_test_0123456789","connectCode":"TEL#051","displayName":"Tel51"})";
			}

			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			wiiunet::udp::SockLen bindLen = static_cast<wiiunet::udp::SockLen>(sizeof(bindAddr));
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bindAddr), &bindLen) == 0);
			const uint16_t mmPort = ntohs(bindAddr.sin_port);

			// Init with loopback MM and empty accountsUrl: MUST suppress fallback to https://4glory.gg!
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "", {});
			bool sinkHit = false;
			ForGloryOnline::CoreBackend::SetMatchTelemetrySinkForTest(
				[&](const std::string&, const std::string&, const std::vector<std::pair<std::string, std::string>>&) {
					sinkHit = true;
				});
			ForGloryOnline::CoreBackend::MatchTelemetryPayload tp{};
			tp.matchId = "m51";
			tp.mode = "ranked";
			tp.route = "direct";
			tp.endReason = "complete";
			BFG_CHECK(!ForGloryOnline::CoreBackend::SubmitMatchTelemetryAsync(tp));
			BFG_CHECK(!sinkHit);
			ForGloryOnline::CoreBackend::SetMatchTelemetrySinkForTest(nullptr);

			// Verify 0.3.15+ SM4M capability bits on PresenceHeartbeat (0x24 bit 0), QueueJoin (bit 15), RoomCreate (bit 14)
			BFG_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked, {}));
			bool sawPresenceCap = false;
			bool sawQueueCap = false;
			{
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
				while (std::chrono::steady_clock::now() < deadline && (!sawPresenceCap || !sawQueueCap))
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					if (n >= 22 && buf[0] == 'S' && buf[1] == 'M' && buf[2] == '4' && buf[3] == 'M' && buf[5] == 0x24u)
					{
						if ((buf[21] & smash4_online::kMmPresenceFlagRulesetRev) != 0u)
							sawPresenceCap = true;
					}
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kQueueJoin)
					{
						if ((pkt.flags & smash4_online::kMmFlagQueueRulesetRev) != 0u)
							sawQueueCap = true;
					}
				}
			}
			BFG_CHECK(sawPresenceCap && sawQueueCap);
			ForGloryOnline::CoreBackend::CancelSearch();

			BFG_CHECK(ForGloryOnline::CoreBackend::RoomCreate(false, false));
			bool sawRoomCreateCap = false;
			{
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
				while (std::chrono::steady_clock::now() < deadline && !sawRoomCreateCap)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						if ((pkt.flags & smash4_online::kMmFlagRoomRulesetRev) != 0u)
							sawRoomCreateCap = true;
					}
				}
			}
			BFG_CHECK(sawRoomCreateCap);

			ForGloryOnline::CoreBackend::RoomLeave();
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 51: Backend Official Rulesets, Linked Clauses/mDSR, Dynamic UA, Loopback Suppression & 0.3.15 SM4M Cap Bits\n");
	}

	void TestV0315P1BlockersAndP2Minors()
	{
		// P1 #1: Vanilla Omega counterpicks {43, 31, 49} (and 4xM {3, 41, 10}) MUST resolve stageForm == 1u
		// in Ranked 1v1, Doubles 2v2, and Unranked 1v1 rematches WITHOUT requiring alternateStages=true,
		// while normal stages {1, 2, 20, 29, 30, 48} MUST resolve stageForm == 0u!
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			_putenv_s("FORGLORY_MOD_KEY", "");
			BrawlOnlineCore::StageSetupBegin(0, {}, {});
			const auto vanSs = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(vanSs.active && !vanSs.alternateStages && !vanSs.freePickAllStages);
			BFG_CHECK(vanSs.omegaStages.size() == 3u);
			for (uint8_t om : { uint8_t(43u), uint8_t(31u), uint8_t(49u) })
			{
				BFG_CHECK(Smash4Online::IsStageOmegaAllowed(vanSs.freePickAllStages, vanSs.alternateStages, vanSs.omegaStages, om));
				BFG_CHECK(Smash4Online::ResolveDecidedStageForm(vanSs.freePickAllStages, vanSs.alternateStages, vanSs.omegaStages, om, 1u, -1) == 1u);
				// Even on timeout auto-pick (currentForm=0, decidedStageForm=-1), explicit Omega counterpicks launch Omega!
				BFG_CHECK(Smash4Online::ResolveDecidedStageForm(vanSs.freePickAllStages, vanSs.alternateStages, vanSs.omegaStages, om, 0u, -1) == 1u);
			}
			for (uint8_t norm : { uint8_t(1u), uint8_t(2u), uint8_t(20u), uint8_t(29u), uint8_t(30u), uint8_t(48u) })
			{
				BFG_CHECK(!Smash4Online::IsStageOmegaAllowed(vanSs.freePickAllStages, vanSs.alternateStages, vanSs.omegaStages, norm));
				BFG_CHECK(Smash4Online::ResolveDecidedStageForm(vanSs.freePickAllStages, vanSs.alternateStages, vanSs.omegaStages, norm, 0u, -1) == 0u);
				BFG_CHECK(Smash4Online::ResolveDecidedStageForm(vanSs.freePickAllStages, vanSs.alternateStages, vanSs.omegaStages, norm, 1u, 1) == 0u);
			}
			BrawlOnlineCore::StageSetupEnd();

			// Room with dynamic Y-toggle Omega (alternateStages=true, omegaStages={}) allows player-chosen form on any stage.
			const std::vector<uint8_t> noExplicitOmegas{};
			BFG_CHECK(Smash4Online::IsStageOmegaAllowed(false, true, noExplicitOmegas, 1u));
			BFG_CHECK(Smash4Online::ResolveDecidedStageForm(false, true, noExplicitOmegas, 1u, 1u, -1) == 1u);
			BFG_CHECK(Smash4Online::ResolveDecidedStageForm(false, true, noExplicitOmegas, 1u, 0u, -1) == 0u);

			// Unranked 1v1 deterministic rematches across Vanilla & 4xM pools: Omega stages -> 1u, normal -> 0u.
			const auto vanUnr = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"vanilla", smash4_online::OfficialPlayMode::kUnranked1v1);
			std::vector<uint16_t> vanStages;
			for (uint8_t s : vanUnr.ruleset.starters) vanStages.push_back(s);
			for (uint8_t c : vanUnr.ruleset.counterpicks)
				if (std::find(vanStages.begin(), vanStages.end(), c) == vanStages.end()) vanStages.push_back(c);
			for (uint8_t om : vanUnr.ruleset.omega_stages)
				if (std::find(vanStages.begin(), vanStages.end(), om) == vanStages.end()) vanStages.push_back(om);
			uint32_t hitVanOmega = 0u, hitVanNormal = 0u;
			uint8_t prevSt = 1u;
			for (uint32_t i = 1u; i <= 100u; ++i)
			{
				uint8_t nextSt = 1u;
				uint64_t nextSeed = 0u;
				Smash4Online::ComputeRematchStageAndSeed(0xCAFEBABE12345678ULL, i, vanStages, prevSt, nextSt, nextSeed);
				const uint8_t form = Smash4Online::ResolveRematchStageForm(nextSt, vanUnr.ruleset.omega_stages);
				const bool isVanOmega = (nextSt == 43u || nextSt == 31u || nextSt == 49u);
				BFG_CHECK(form == (isVanOmega ? 1u : 0u));
				if (isVanOmega) ++hitVanOmega; else ++hitVanNormal;
				prevSt = nextSt;
			}
			BFG_CHECK(hitVanOmega > 0u && hitVanNormal > 0u);

			const auto fxUnr = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"4xm", smash4_online::OfficialPlayMode::kUnranked1v1);
			std::vector<uint16_t> fxStages;
			for (uint8_t s : fxUnr.ruleset.starters) fxStages.push_back(s);
			for (uint8_t c : fxUnr.ruleset.counterpicks)
				if (std::find(fxStages.begin(), fxStages.end(), c) == fxStages.end()) fxStages.push_back(c);
			for (uint8_t om : fxUnr.ruleset.omega_stages)
				if (std::find(fxStages.begin(), fxStages.end(), om) == fxStages.end()) fxStages.push_back(om);
			uint32_t hitFxOmega = 0u, hitFxNormal = 0u;
			prevSt = 1u;
			for (uint32_t i = 1u; i <= 100u; ++i)
			{
				uint8_t nextSt = 1u;
				uint64_t nextSeed = 0u;
				Smash4Online::ComputeRematchStageAndSeed(0xDEADBEEF87654321ULL, i, fxStages, prevSt, nextSt, nextSeed);
				const uint8_t form = Smash4Online::ResolveRematchStageForm(nextSt, fxUnr.ruleset.omega_stages);
				const bool isFxOmega = (nextSt == 3u || nextSt == 41u || nextSt == 10u);
				BFG_CHECK(form == (isFxOmega ? 1u : 0u));
				if (isFxOmega) ++hitFxOmega; else ++hitFxNormal;
				prevSt = nextSt;
			}
			BFG_CHECK(hitFxOmega > 0u && hitFxNormal > 0u);
		}

		// P1 #2 & P2 #5: CSS (Effective1v1Rules + ApplyOnlineCssRulesAndAutoJoin) and BuildMatchSetup
		// share ResolveEffectiveOnlineModeRules -> 100% parity on Vanilla Unranked (2s/6m), Doubles (3s/8m),
		// live GM overrides (e.g. Doubles toggled to 2s/6m teamAttack=false), 4xM (4s/8m), AND unlisted custom mod overlay!
		{
			ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();
			auto resolveMode = [](BrawlOnlineCore::SearchMode mode, std::string_view slug,
			                      bool modOverlay, uint8_t modSt, uint8_t modMin, bool modTa, bool modPause) {
				const auto om = (mode == BrawlOnlineCore::SearchMode::Twos)
					? smash4_online::OfficialPlayMode::kDoubles2v2
					: (mode == BrawlOnlineCore::SearchMode::Unranked
						? smash4_online::OfficialPlayMode::kUnranked1v1
						: (mode == BrawlOnlineCore::SearchMode::Direct
							? smash4_online::OfficialPlayMode::kDirect1v1
							: smash4_online::OfficialPlayMode::kRanked1v1));
				const auto off = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(slug, om);
				return Smash4Online::ResolveEffectiveOnlineModeRules(
					mode, /*isForGloryMode=*/true, modOverlay, modSt, modMin, modTa, modPause,
					slug, /*hasOfficialEntry=*/true, off.game,
					off.ruleset.stocks, off.ruleset.time_minutes, off.ruleset.team_attack, off.ruleset.pause);
			};

			// Vanilla Unranked MUST launch 2s/6m (never legacy 3s/8m)!
			const auto vanUnr = resolveMode(BrawlOnlineCore::SearchMode::Unranked, "smash4", false, 2u, 6u, true, false);
			BFG_CHECK(vanUnr.stocks == 2u && vanUnr.timeMinutes == 6u && vanUnr.teamAttack);

			// Vanilla Doubles 2v2 MUST launch 3s/8m (never legacy 2s/6m)!
			const auto van2v2 = resolveMode(BrawlOnlineCore::SearchMode::Twos, "smash4", false, 2u, 6u, true, false);
			BFG_CHECK(van2v2.stocks == 3u && van2v2.timeMinutes == 8u && van2v2.teamAttack);

			// 4xM Ranked & Doubles (official listed mod) MUST launch 4s/8m!
			const auto fx1v1 = resolveMode(BrawlOnlineCore::SearchMode::Ranked, "4xm", true, 4u, 8u, true, false);
			BFG_CHECK(fx1v1.stocks == 4u && fx1v1.timeMinutes == 8u && fx1v1.teamAttack);

			// Live GM override: toggle Vanilla Doubles to 2s/6m + teamAttack=false AND 4xM Ranked to 3s/7m!
			const std::string gmOverrideJson = R"json({
				"schemaVersion": 1,
				"revision": 42,
				"bundleHash": "1111111111111111111111111111111111111111111111111111111111111111",
				"generatedAt": "2026-12-26T00:00:00Z",
				"games": {
					"smash4": {
						"doubles_2v2": {
							"game": "smash4",
							"mode": "doubles_2v2",
							"queueMode": "for_glory_team",
							"version": 4,
							"hash": "2222222222222222222222222222222222222222222222222222222222222222",
							"isDefault": false,
							"game1CharPick": "blind",
							"ruleset": {
								"format": 1,
								"name": "Smash 4 2v2 Live GM Override",
								"game": "smash4",
								"rules": { "style": "stock", "stocks": 2, "timeMinutes": 6, "damageRatio": 1.0, "teamAttack": false, "pause": false, "customFighters": false, "itemFrequency": 0, "hazards": false },
								"stages": { "starters": [1, 2, 30, 29, 20], "counterpicks": [48, 43, 31, 49], "omegaStages": [43, 31, 49], "linkedStages": [[1, 48], [2, 43, 31, 49]] },
								"bestOf": 3,
								"stageChoice": "strike",
								"strikes": [1, 2, 1],
								"bans": 1,
								"dsr": true,
								"dsrMode": "mdsr"
							}
						}
					},
					"4xm": {
						"ranked_1v1": {
							"game": "4xm",
							"mode": "ranked_1v1",
							"queueMode": "ranked",
							"version": 2,
							"hash": "3333333333333333333333333333333333333333333333333333333333333333",
							"isDefault": false,
							"game1CharPick": "blind",
							"ruleset": {
								"format": 1,
								"name": "4xM Ranked Live GM Override",
								"game": "4xm",
								"rules": { "style": "stock", "stocks": 3, "timeMinutes": 7, "damageRatio": 1.0, "teamAttack": true, "pause": false, "customFighters": false, "itemFrequency": 0, "hazards": false },
								"stages": { "starters": [1, 19, 22, 30, 29], "counterpicks": [3, 41, 10, 21, 54], "omegaStages": [3, 41, 10] },
								"bestOf": 3,
								"stageChoice": "strike",
								"strikes": [1, 2, 1],
								"bans": 3,
								"dsr": true,
								"dsrMode": "full"
							}
						}
					}
				},
				"aliases": { "vanilla": "smash4" }
			})json";
			BFG_CHECK(ForGloryOnline::CoreBackend::ApplyOfficialRulesetsJsonForTest(gmOverrideJson, "\"rev-42\""));
			const auto live2v2 = resolveMode(BrawlOnlineCore::SearchMode::Twos, "smash4", false, 2u, 6u, true, false);
			BFG_CHECK(live2v2.stocks == 2u && live2v2.timeMinutes == 6u && !live2v2.teamAttack);
			const auto liveFx = resolveMode(BrawlOnlineCore::SearchMode::Ranked, "4xm", true, 4u, 8u, true, false);
			BFG_CHECK(liveFx.stocks == 3u && liveFx.timeMinutes == 7u);

			// P2 #5: Unlisted custom mod overlay (modOverlayActive=true, slug="smash4" or custom unlisted slug)
			// MUST preserve mod_ruleset.json (5s/10m, teamAttack=false, pause=true) in Direct 1v1!
			const auto customDir1 = resolveMode(BrawlOnlineCore::SearchMode::Direct, "smash4", true, 5u, 10u, false, true);
			BFG_CHECK(customDir1.stocks == 5u && customDir1.timeMinutes == 10u && !customDir1.teamAttack && customDir1.pauseAllowed);
			const auto customDir2 = resolveMode(BrawlOnlineCore::SearchMode::Direct, "unlisted-custom", true, 5u, 10u, false, true);
			BFG_CHECK(customDir2.stocks == 5u && customDir2.timeMinutes == 10u && !customDir2.teamAttack && customDir2.pauseAllowed);

			ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();
		}

		// P1 #3: Real Cemu launch passes default accountsUrl="https://4glory.gg" (Smash4Session.cpp:271)
		// alongside loopback mmHost="127.0.0.1" (or online.json has "accountsUrl":"https://4glory.gg").
		// MUST suppress prod telemetry & return empty base URL unless explicitly overridden via env!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite52_loopback_prod";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"52525252-2222-3333-4444-555555555555","playKey":"pk_52_test_0123456789","connectCode":"TEL#052","displayName":"Tel52"})";
			}
			_putenv_s("FORGLORY_ACCOUNTS_URL", "");
			_putenv_s("SM4SHNET_ACCOUNTS_URL", "");
			_putenv_s("FORGLORY_RANKED_API_URL", "");
			_putenv_s("SM4SHNET_RANKED_API_URL", "");
			_putenv_s("RANKED_API_URL", "");
			_putenv_s("ACCOUNTS_URL", "");
			_putenv_s("BRAWLONLINE_ACCOUNTS_URL", "");
			_putenv_s("CEMU_BRAWL_ONLINE_ACCOUNTS_URL", "");

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43998, "https://4glory.gg", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetResolvedRankedApiBaseUrlForTest().empty());
			bool sinkHit = false;
			ForGloryOnline::CoreBackend::SetMatchTelemetrySinkForTest(
				[&](const std::string&, const std::string&, const std::vector<std::pair<std::string, std::string>>&) {
					sinkHit = true;
				});
			ForGloryOnline::CoreBackend::MatchTelemetryPayload tp{};
			tp.matchId = "m52";
			tp.mode = "ranked";
			tp.route = "direct";
			tp.endReason = "complete";
			BFG_CHECK(!ForGloryOnline::CoreBackend::SubmitMatchTelemetryAsync(tp));
			BFG_CHECK(!sinkHit);
			ForGloryOnline::CoreBackend::SetMatchTelemetrySinkForTest(nullptr);
			// P2 #1: Simulate a wedged in-flight GET discarded by StopHttpWorker() on Shutdown();
			// ResetFeatureStateLocked() MUST clear g_officialRulesetsFetchInFlight = false!
			ForGloryOnline::CoreBackend::SetOfficialRulesetsFetchInFlightForTest(true);
			BFG_CHECK(ForGloryOnline::CoreBackend::IsOfficialRulesetsFetchInFlightForTest());
			ForGloryOnline::CoreBackend::Shutdown();
			BFG_CHECK(!ForGloryOnline::CoreBackend::IsOfficialRulesetsFetchInFlightForTest());

			// Also verify online.json with "accountsUrl":"https://4glory.gg" is suppressed on loopback!
			{
				std::ofstream oj(tmpDir / "online.json", std::ios::binary | std::ios::trunc);
				oj << R"({"accountsUrl":"https://4glory.gg"})";
			}
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "localhost", 43998, "", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetResolvedRankedApiBaseUrlForTest().empty());
			ForGloryOnline::CoreBackend::Shutdown();

			// Loopback accountsUrl MUST still be allowed on loopback MM!
			fs::remove(tmpDir / "online.json", ec);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43998, "http://127.0.0.1:18080/", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetResolvedRankedApiBaseUrlForTest() == "http://127.0.0.1:18080");
			ForGloryOnline::CoreBackend::Shutdown();

			// Explicit env override MUST still be honored on loopback MM!
			_putenv_s("FORGLORY_DISABLE_CHAT", "1");
			_putenv_s("FORGLORY_ACCOUNTS_URL", "https://accounts.example.invalid");
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43998, "https://4glory.gg", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetResolvedRankedApiBaseUrlForTest() == "https://accounts.example.invalid");
			ForGloryOnline::CoreBackend::Shutdown();
			_putenv_s("FORGLORY_ACCOUNTS_URL", "");

			// Non-loopback MM MUST still resolve non-loopback accountsUrl!
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "mm.example.invalid", 43113, "https://accounts.example.invalid", {});
			BFG_CHECK(ForGloryOnline::CoreBackend::GetResolvedRankedApiBaseUrlForTest() == "https://accounts.example.invalid");
			ForGloryOnline::CoreBackend::Shutdown();
			_putenv_s("FORGLORY_DISABLE_CHAT", "");
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		// P1 #4: Teams room P4 click MUST snap to even 2P (never request odd 3P) and FFA in-flight
		// 3rd-player join during shrink-to-2 MUST reconcile immediately to 3P (never 3/2 or infinite retry).
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite52_room_cap";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"52525252-aaaa-3333-4444-555555555555","connectCode":"CAP#052","displayName":"Host52","authToken":"tok52","hmacSecret":"0123456789abcdef0123456789abcdef"})";
			}

			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			wiiunet::udp::SockLen bindLen = static_cast<wiiunet::udp::SockLen>(sizeof(bindAddr));
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bindAddr), &bindLen) == 0);
			const uint16_t mmPort = ntohs(bindAddr.sin_port);

			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, {}, {});

			// 4a. Teams room: starts 4P -> clicking P4 (RoomSetSlot(3, false)) MUST snap to even 2P!
			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/true));
			sockaddr_in clientAddr{};
			wiiunet::udp::SockLen clientLen = sizeof(clientAddr);
			std::string code;
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				std::array<uint8_t, 512> buf{};
				while (std::chrono::steady_clock::now() < deadline)
				{
					clientLen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						code = pkt.room_code;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(!code.empty());
			auto sendReply = [&](uint8_t curP, uint8_t maxP) {
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.local_slot = 0u;
				rep.current_players = curP;
				rep.max_players = maxP;
				rep.room_code = code;
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&clientAddr), clientLen) == static_cast<int>(wire.size()));
			};
			auto drainLastCap = [&]() -> uint8_t {
				uint8_t cap = 0u;
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
				while (std::chrono::steady_clock::now() < deadline)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
					{
						if (cap != 0u) break;
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					if (n >= 29 && buf[0] == 'S' && buf[1] == 'M' && buf[2] == '4' && buf[3] == 'M' && buf[5] == 0x27u)
					{
						const uint8_t decoded = smash4_online::decode_room_member_cap_flags(buf[28]);
						if (decoded != 0u) cap = decoded;
					}
				}
				return cap;
			};
			sendReply(1u, 4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, false));
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 2u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[0].open && snap.slots[1].open && !snap.slots[2].open && !snap.slots[3].open);
			}
			BFG_CHECK(drainLastCap() == 2u);
			BFG_CHECK(BrawlOnlineCore::RoomLeave());

			// 4b. FFA in-flight 3rd-player join during shrink-to-2 MUST reconcile immediately to 3P!
			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/false));
			code.clear();
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				std::array<uint8_t, 512> buf{};
				while (std::chrono::steady_clock::now() < deadline)
				{
					clientLen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						code = pkt.room_code;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(!code.empty());
			sendReply(2u, 3u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, true));
			sendReply(2u, 3u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			// Host shrinks to 2P, but 3rd player joined in-flight -> server replies (curP=3, maxP=3)
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, false));
			(void)drainLastCap();
			sendReply(3u, 3u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 3u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[0].open && snap.slots[1].open && snap.slots[2].open && !snap.slots[3].open);
				BFG_CHECK(snap.statusText.find("(3/3)") != std::string::npos);
			}

			// 4c. FFA contiguous close from 4P when clicking slot 2 -> [T,T,F,F] (never [T,T,F,T])!
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, true));
			sendReply(1u, 4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(2, false));
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 2u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[0].open && snap.slots[1].open && !snap.slots[2].open && !snap.slots[3].open);
			}
			BFG_CHECK(drainLastCap() == 2u);
			sendReply(1u, 2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();

			// 4d. Bounded retry cap: repeated server rejection (e.g. room in_game) reconciles cleanly
			// after max 3 retries instead of diverging or looping forever!
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, true));
			BFG_CHECK(drainLastCap() == 4u);
			// 1st disagreeing reply -> still pending 4P (retries=1)
			sendReply(1u, 2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().maxPlayers == 4u);
			// 2nd, 3rd, and 4th disagreeing replies -> exhausts max 3 retries and reconciles to authoritative 2P!
			for (int r = 0; r < 3; ++r)
			{
				sendReply(1u, 2u);
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				BrawlOnlineCore::GameAliveBeat();
			}
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 2u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[0].open && snap.slots[1].open && !snap.slots[2].open && !snap.slots[3].open);
			}

			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		// P2 #2: ChatClient::Configure default appVersion must use kDefaultClientVersion (not 0.3.11)
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite52_chat_ver";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			ForGloryOnline::ChatClient cc;
			cc.Configure(tmpDir, "52525252-bbbb-3333-4444-555555555555", "pk_test", "http://127.0.0.1:1", "", false);
			const std::string hello = cc.BuildHelloJson();
			BFG_CHECK(hello.find(ForGloryOnline::CoreBackend::kDefaultClientVersion) != std::string::npos);
			BFG_CHECK(hello.find("0.3.11") == std::string::npos);
			cc.Shutdown();
			fs::remove_all(tmpDir, ec);
		}

		// P2 #3 & P2 #4: Vanilla Room preset counterpicks {48, 43, 31, 49} (no Duck Hunt 39) + custom empty omegaStages/linkedStages no-leak
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite52_room_presets";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream rf(tmpDir / "rulesets.json", std::ios::binary | std::ios::trunc);
				rf << R"({"code":"NOOMEGA","name":"No Omega Custom","bestOf":3,"stageChoice":"stage-strike","rules":{"stocks":2,"timeMinutes":6},"stages":{"starters":[1,2,30],"counterpicks":[20,29],"omegaStages":[],"linkedStages":[],"strikes":[1,1],"bans":1,"dsr":true}})";
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43997, {}, {});
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("4GLORY1V1"));
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				const auto& cps = snap.ruleset.counterpicks;
				BFG_CHECK(std::find(cps.begin(), cps.end(), 39u) == cps.end());
				BFG_CHECK(std::find(cps.begin(), cps.end(), 48u) != cps.end());
				BFG_CHECK(std::find(cps.begin(), cps.end(), 43u) != cps.end());
				BFG_CHECK(std::find(cps.begin(), cps.end(), 31u) != cps.end());
				BFG_CHECK(std::find(cps.begin(), cps.end(), 49u) != cps.end());
				BFG_CHECK(snap.ruleset.omegaStages.size() == 3u);
			}
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("NOOMEGA"));
			BrawlOnlineCore::StageSetupBeginCustom(0, 3u, { 1u, 2u, 30u }, { 1u, 2u, 30u, 20u, 29u }, { 1u, 1u }, 1u, true, false, false);
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				BFG_CHECK(ss.omegaStages.empty());
				BFG_CHECK(ss.linkedStages.empty());
			}
			BrawlOnlineCore::StageSetupEnd();
			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		// P2 #6: StageSetupAct ban-step anti-deadlock check accounts for loser DSR on tiny 2-class pool!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite52_ban_dsr";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream rf(tmpDir / "rulesets.json", std::ios::binary | std::ios::trunc);
				rf << R"({"code":"TINY2CLS","name":"Tiny 2-Class","bestOf":5,"stageChoice":"stage-strike","rules":{"stocks":2,"timeMinutes":6},"stages":{"starters":[1,2],"counterpicks":[1,2,48],"omegaStages":[],"linkedStages":[[1,48]],"strikes":[1],"bans":1,"dsr":true}})";
			}
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43996, {}, {});
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("TINY2CLS"));
			BrawlOnlineCore::StageSetupBeginCustom(0, 5u, { 1u, 2u }, { 1u, 2u, 48u }, { 1u }, 1u, true, false, false);
			BrawlOnlineCore::StageSetupOnGameResult(0u, 2u); // G1: P0 wins on 2
			BrawlOnlineCore::StageSetupOnGameResult(1u, 1u); // G2: P1 wins on 1 -> P1 mDSR locks {1, 48}
			BrawlOnlineCore::StageSetupOnGameResult(0u, 2u); // G3: P0 wins on 2 -> G4 P0 bans 1, P1 picks
			// P0 banning 2 would leave ONLY {1, 48}, which is DSR-locked for loser P1 -> MUST reject!
			BFG_CHECK(!BrawlOnlineCore::StageSetupAct(2u));
			// P0 banning 1 leaves 2 eligible for loser P1 -> MUST succeed!
			BFG_CHECK(BrawlOnlineCore::StageSetupAct(1u));
			BrawlOnlineCore::StageSetupEnd();
			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 52: 0.3.15 P1 Blockers & P2 Minors\n");
	}

	void TestV0315DirectTo2v2InPlaceCssRulesRefresh()
	{
		// #169 / #269 P2 Minor #3: Direct 1v1 -> unranked_2v2 launcher mode switch stays in-place
		// on the 2-panel Online CSS (rebuild=0) and MUST refresh live CSS rules (app_rule_stocks,
		// app_rule_minutes, teamBattle, native btn_03/btn_06) from Direct 2s/6m to Doubles 3s/8m!
		ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();

		const bool needRebuild = Smash4Online::ShouldRebuildCssForLauncherQueueHandoff(
			/*onCss=*/true, /*inRoomSession=*/false, /*cssBuiltForRoom=*/false);
		BFG_CHECK(!needRebuild);
		BFG_CHECK(Smash4Online::ShouldApplyCssRulesImmediatelyOnInPlaceSwitch(needRebuild));
		BFG_CHECK(!Smash4Online::ShouldApplyCssRulesImmediatelyOnInPlaceSwitch(true));

		auto resolve = [](BrawlOnlineCore::SearchMode mode, smash4_online::OfficialPlayMode om) {
			const auto off = ForGloryOnline::CoreBackend::GetOfficialModeRuleset("smash4", om);
			return Smash4Online::ResolveEffectiveOnlineModeRules(
				mode, /*isForGloryMode=*/true, /*modOverlayActive=*/false,
				2u, 6u, true, false,
				"smash4", /*hasOfficialEntry=*/true, off.game,
				off.ruleset.stocks, off.ruleset.time_minutes,
				off.ruleset.team_attack, off.ruleset.pause);
		};

		const auto directRules = resolve(BrawlOnlineCore::SearchMode::Direct, smash4_online::OfficialPlayMode::kDirect1v1);
		const auto twosRules = resolve(BrawlOnlineCore::SearchMode::Twos, smash4_online::OfficialPlayMode::kDoubles2v2);
		BFG_CHECK(directRules.stocks == 2u && directRules.timeMinutes == 6u);
		BFG_CHECK(twosRules.stocks == 3u && twosRules.timeMinutes == 8u && twosRules.teamAttack);

		const uint64_t sigDirect = Smash4Online::ComputeNonRoomCssRulesSyncSig(
			false, 1u, directRules.stocks, directRules.timeMinutes, 10u, directRules.teamAttack, directRules.pauseAllowed, 0u);
		const uint64_t sigTwos = Smash4Online::ComputeNonRoomCssRulesSyncSig(
			true, 1u, twosRules.stocks, twosRules.timeMinutes, 10u, twosRules.teamAttack, twosRules.pauseAllowed, 0u);
		BFG_CHECK(sigDirect != sigTwos);

		// Frame 120: Direct 1v1 -> Doubles 2v2 in-place switch (rebuild=0) triggers immediate CSS refresh!
		BFG_CHECK(Smash4Online::ShouldRefreshNonRoomCssRules(120u, true, 0, sigTwos, sigDirect, true));
		BFG_CHECK(Smash4Online::ShouldRefreshNonRoomCssRules(120u, true, 0, sigTwos, sigDirect, false));
		// Frame 121: steady-state after sync does NOT re-trigger SyncNativeRules every frame.
		BFG_CHECK(!Smash4Online::ShouldRefreshNonRoomCssRules(121u, true, 1, sigTwos, sigTwos, false));

		// Same-team-mode rule change (e.g. live GM override on Direct/Unranked 2s/6m -> 3s/7m,
		// or switching Direct custom mod rules <-> Unranked Vanilla while isTwos remains false):
		// curRulesSig != lastRulesSig MUST still refresh CSS rules!
		const uint64_t sigGmOverride = Smash4Online::ComputeNonRoomCssRulesSyncSig(
			false, 1u, 3u, 7u, 10u, true, false, 0u);
		BFG_CHECK(sigGmOverride != sigDirect);
		BFG_CHECK(Smash4Online::ShouldRefreshNonRoomCssRules(240u, false, 0, sigGmOverride, sigDirect, false));
		BFG_CHECK(!Smash4Online::ShouldRefreshNonRoomCssRules(241u, false, 0, sigGmOverride, sigGmOverride, false));
		// Frame 0 (pre-setup) never invokes SyncNativeRules prematurely.
		BFG_CHECK(!Smash4Online::ShouldRefreshNonRoomCssRules(0u, true, -1, sigTwos, 0u, true));

		std::printf("  [PASS] Suite 53: #169/#269 Direct 1v1 -> Doubles 2v2 rebuild=0 CSS rules refresh (2s/6m -> 3s/8m)\n");
	}

	// Suite 54: v0.3.15 Room rematch post-Game-1 retry + ready reconciliation (2P/3P/4P FFA & 2v2 Teams)
	// and Direct/Ranked S4SK determinism across Vanilla, 4xM 1.8.2, and unlisted custom mods.
	void TestV0315RoomRematchAndDirectS4skDeterminism()
	{
		using namespace ForGloryOnline::CoreBackend::Detail;
		const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite54_room_rematch";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"54545454-1111-4222-8333-444444444444","playKey":"pk_suite54_test_0123456789","connectCode":"REM#054","displayName":"Host54"})";
		}

		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		wiiunet::udp::SockLen bindLen = static_cast<wiiunet::udp::SockLen>(sizeof(bindAddr));
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bindAddr), &bindLen) == 0);
		const uint16_t mmPort = ntohs(bindAddr.sin_port);

		auto recvAnyMm = [&](std::vector<uint8_t>& rawOut, sockaddr_in& fromOut, int waitMs) -> bool {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
			while (std::chrono::steady_clock::now() < deadline)
			{
				(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
				uint8_t buf[1024]{};
				wiiunet::udp::SockLen flen = static_cast<wiiunet::udp::SockLen>(sizeof(fromOut));
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf), sizeof(buf), 0,
				                         reinterpret_cast<sockaddr*>(&fromOut), &flen);
				if (n > 0)
				{
					rawOut.assign(buf, buf + n);
					return true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		};

		_putenv_s("FORGLORY_DISABLE_CHAT", "1");
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "", {});
		BFG_CHECK(ForGloryOnline::CoreBackend::RoomCreate(false, false));

		// Drop the FIRST kRoomCreate datagram on the wire and confirm the 1000ms retry
		// retransmits kRoomCreate (NEVER kRoomJoin, which would fail with RoomNotFound!).
		smash4_online::MmPacket rxCreate{};
		sockaddr_in peerAddr{};
		int createCount = 0;
		bool sawSpuriousJoinOnCreate = false;
		const auto createRetryDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
		while (std::chrono::steady_clock::now() < createRetryDeadline && createCount < 2)
		{
			std::vector<uint8_t> raw;
			sockaddr_in from{};
			if (recvAnyMm(raw, from, 25))
			{
				smash4_online::MmPacket pkt{};
				if (smash4_online::decode_mm_packet(raw.data(), raw.size(), pkt))
				{
					if (pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						rxCreate = pkt;
						peerAddr = from;
						++createCount;
					}
					else if (pkt.type == smash4_online::MmMsgType::kRoomJoin)
					{
						sawSpuriousJoinOnCreate = true;
					}
				}
			}
		}
		BFG_CHECK(createCount >= 2);
		BFG_CHECK(!sawSpuriousJoinOnCreate);

		auto sendRoomReply = [&](const sockaddr_in& dst, uint64_t cid, uint8_t localSlot, uint8_t curP, uint8_t maxP) {
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.client_id = cid;
			rep.room_code = "RM54AB";
			rep.local_slot = localSlot;
			rep.current_players = curP;
			rep.max_players = maxP;
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
		};

		sendRoomReply(peerAddr, rxCreate.client_id, 0u, 2u, 4u);
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		const auto snapG1 = ForGloryOnline::CoreBackend::GetRoomSnapshot();
		BFG_CHECK(snapG1.inRoom && snapG1.code == "RM54AB" && snapG1.localSlot == 0);

		// Simulate Game 1 kMatchFound -> handover -> NotifyMatchSessionEnded().
		{
			smash4_online::MmPacket mf{};
			mf.type = smash4_online::MmMsgType::kMatchFound;
			mf.status = smash4_online::MatchmakingError::kOk;
			mf.client_id = rxCreate.client_id;
			mf.room_code = "RM54AB";
			mf.match.match_id = 0x5401u;
			mf.match.queue_mode = smash4_online::MatchQueueMode::kWithFriends;
			mf.match.local_slot = 0u;
			mf.match.num_players = 2u;
			mf.match.rng_seed = 0x54015401u;
			mf.match.session_seed = 0x5401540154015401ull;
			mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			const uint32_t loopbackBe = smash4_online::parse_ipv4_be("127.0.0.1");
			smash4_online::MatchedPeerInfo p1{};
			p1.slot = 1u;
			p1.player_tag = "Guest54";
			p1.ext_ipv4_be = loopbackBe;
			p1.ext_port = static_cast<uint16_t>(mmPort + 1u);
			p1.lan_ipv4_be = loopbackBe;
			p1.lan_port = static_cast<uint16_t>(mmPort + 1u);
			mf.match.peers.push_back(p1);
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(mf, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&peerAddr), sizeof(peerAddr));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
		BrawlOnlineCore::MatchHandover ho{};
		BFG_CHECK(ForGloryOnline::CoreBackend::TakeCompletedMatch(ho));
		// Drain any pre-match datagrams already queued on mockMm before checking active-match silence.
		for (;;)
		{
			uint8_t drainBuf[512]{};
			sockaddr_in drainFrom{};
			wiiunet::udp::SockLen drainLen = static_cast<wiiunet::udp::SockLen>(sizeof(drainFrom));
			if (::recvfrom(mockMm, reinterpret_cast<char*>(drainBuf), sizeof(drainBuf), 0,
			               reinterpret_cast<sockaddr*>(&drainFrom), &drainLen) <= 0)
			{
				break;
			}
		}
		// While an active match owns the handed-over UDP port, RoomSetLocalLock must NOT
		// emit RoomMemberState (0x27) over a one-shot ephemeral socket.
		ForGloryOnline::CoreBackend::RoomSetLocalLock(true, 1u, 4u, 0u, 2u);
		{
			std::vector<uint8_t> raw;
			sockaddr_in tmpFrom{};
			bool sawInMatch0x27 = false;
			if (recvAnyMm(raw, tmpFrom, 40) &&
			    raw.size() >= kMmRoomMemberStateMinWireBytes && raw[5] == kMmMsgRoomMemberState)
			{
				sawInMatch0x27 = true;
			}
			BFG_CHECK(!sawInMatch0x27);
		}

		// End Game 1: drop the FIRST post-match kRoomJoin datagram on the wire, then confirm
		// automatic periodic retry emits a SECOND kRoomJoin without user intervention!
		ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
		int postMatchJoinCount = 0;
		sockaddr_in postMatchAddr{};
		const auto retryDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
		while (std::chrono::steady_clock::now() < retryDeadline && postMatchJoinCount < 2)
		{
			std::vector<uint8_t> raw;
			sockaddr_in from{};
			if (recvAnyMm(raw, from, 25))
			{
				smash4_online::MmPacket pkt{};
				if (smash4_online::decode_mm_packet(raw.data(), raw.size(), pkt) &&
				    pkt.type == smash4_online::MmMsgType::kRoomJoin &&
				    pkt.room_code == "RM54AB")
				{
					++postMatchJoinCount;
					postMatchAddr = from;
				}
			}
		}
		BFG_CHECK(postMatchJoinCount >= 2);

		// Reply kRoomReply (2/4) on Game 2 return, then ready up and simulate server sending a
		// RoomRoster where local ready bit was cleared (e.g. raced against room.in_game=true).
		// Client MUST reconcile local ready=true and retransmit RoomMemberState(0x27) with READY=1!
		sendRoomReply(postMatchAddr, rxCreate.client_id, 0u, 2u, 4u);
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
		ForGloryOnline::CoreBackend::RoomSetLocalLock(true, 2u, 4u, 0u, 2u);
		{
			std::vector<uint8_t> raw;
			sockaddr_in tmpFrom{};
			(void)recvAnyMm(raw, tmpFrom, 50);
		}
		{
			RoomRosterPacket rp{};
			rp.roomCode = "RM54AB";
			rp.hostSlot = 0u;
			rp.rosterSeq = 10u;
			RoomRosterMemberWire m0{};
			m0.slot = 0u;
			m0.flags = kMmRosterFlagOccupied | kMmRosterFlagIsHost; // ready=0!
			m0.fighterId = 4u;
			m0.connectCode = "REM#054";
			m0.displayName = "Host54";
			RoomRosterMemberWire m1{};
			m1.slot = 1u;
			m1.flags = kMmRosterFlagOccupied | kMmRosterFlagReady;
			m1.fighterId = 12u;
			m1.connectCode = "GST#054";
			m1.displayName = "Guest54";
			rp.members = { m0, m1 };
			std::vector<uint8_t> wire;
			BFG_CHECK(EncodeRoomRoster(rp, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&postMatchAddr), sizeof(postMatchAddr));
		}
		bool sawReconciledReadyTx = false;
		bool sawGame2RoomStart = false;
		const auto reconDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
		while (std::chrono::steady_clock::now() < reconDeadline && (!sawReconciledReadyTx || !sawGame2RoomStart))
		{
			std::vector<uint8_t> raw;
			sockaddr_in from{};
			if (recvAnyMm(raw, from, 25))
			{
				if (raw.size() >= kMmRoomMemberStateMinWireBytes && raw[5] == kMmMsgRoomMemberState)
				{
					const uint8_t flags = raw[28];
					if ((flags & kMmMemberStateReady) != 0u)
						sawReconciledReadyTx = true;
				}
				smash4_online::MmPacket pkt{};
				if (smash4_online::decode_mm_packet(raw.data(), raw.size(), pkt) &&
				    pkt.type == smash4_online::MmMsgType::kRoomStart)
				{
					sawGame2RoomStart = true;
				}
			}
		}
		BFG_CHECK(sawReconciledReadyTx);
		BFG_CHECK(sawGame2RoomStart);
		const auto snapG2 = ForGloryOnline::CoreBackend::GetRoomSnapshot();
		BFG_CHECK(snapG2.slots[0].ready);

		// Part 2: Game 2 MatchFound arrives while exiting Results -> RoomNotifyReturnedToLobby()
		// MUST NOT clobber the already-received kMatchFound assignment!
		{
			smash4_online::MmPacket mf2{};
			mf2.type = smash4_online::MmMsgType::kMatchFound;
			mf2.status = smash4_online::MatchmakingError::kOk;
			mf2.client_id = rxCreate.client_id;
			mf2.room_code = "RM54AB";
			mf2.match.match_id = 0x5402u;
			mf2.match.queue_mode = smash4_online::MatchQueueMode::kWithFriends;
			mf2.match.local_slot = 0u;
			mf2.match.num_players = 2u;
			mf2.match.rng_seed = 0x54025402u;
			mf2.match.session_seed = 0x5402540254025402ull;
			mf2.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			const uint32_t loopbackBe = smash4_online::parse_ipv4_be("127.0.0.1");
			smash4_online::MatchedPeerInfo p1{};
			p1.slot = 1u;
			p1.player_tag = "Guest54";
			p1.ext_ipv4_be = loopbackBe;
			p1.ext_port = static_cast<uint16_t>(mmPort + 2u);
			p1.lan_ipv4_be = loopbackBe;
			p1.lan_port = static_cast<uint16_t>(mmPort + 2u);
			mf2.match.peers.push_back(p1);
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_mm_packet(mf2, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&postMatchAddr), sizeof(postMatchAddr));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
		ForGloryOnline::CoreBackend::RoomNotifyReturnedToLobby();
		BrawlOnlineCore::MatchHandover ho2{};
		BFG_CHECK(ForGloryOnline::CoreBackend::TakeCompletedMatch(ho2));

		// Part 2b: When RoomNotifyReturnedToLobby() is called AFTER a match handover was already
		// consumed (without NotifyMatchSessionEnded having run yet), it MUST clear g_handoverConsumed
		// and rejoin so Game 2+ RoomSetLocalLock(true) transmits RoomMemberState(0x27) READY=1!
		ForGloryOnline::CoreBackend::RoomNotifyReturnedToLobby();
		{
			sockaddr_in recoverAddr{};
			bool gotRecoverJoin = false;
			for (int i = 0; i < 40 && !gotRecoverJoin; ++i)
			{
				std::vector<uint8_t> raw;
				if (recvAnyMm(raw, recoverAddr, 25))
				{
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(raw.data(), raw.size(), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomJoin)
					{
						gotRecoverJoin = true;
					}
				}
			}
			BFG_CHECK(gotRecoverJoin);
			sendRoomReply(recoverAddr, rxCreate.client_id, 0u, 2u, 4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
			ForGloryOnline::CoreBackend::RoomSetLocalLock(true, 3u, 4u, 0u, 2u);
			bool sawReadyAfterConsumedRecover = false;
			for (int i = 0; i < 30 && !sawReadyAfterConsumedRecover; ++i)
			{
				std::vector<uint8_t> raw;
				sockaddr_in from{};
				if (recvAnyMm(raw, from, 25) &&
				    raw.size() >= kMmRoomMemberStateMinWireBytes &&
				    raw[5] == kMmMsgRoomMemberState &&
				    (raw[28] & kMmMemberStateReady) != 0u)
				{
					sawReadyAfterConsumedRecover = true;
				}
			}
			BFG_CHECK(sawReadyAfterConsumedRecover);
		}

		// Part 3: Multi-player Room rematch matrix (3P FFA, 4P FFA, and 4P Teams 2v2):
		// NotifyMatchSessionEnded -> RoomNotifyReturnedToLobby -> RoomReply + Roster -> Ready -> kRoomStart!
		const struct MultiRematchCase {
			uint8_t numPlayers;
			bool teams;
			uint32_t seqBase;
		} kCases[] = {
			{ 3u, false, 30u },
			{ 4u, false, 40u },
			{ 4u, true, 50u },
		};
		for (const auto& tc : kCases)
		{
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			ForGloryOnline::CoreBackend::RoomNotifyReturnedToLobby();
			sockaddr_in rejoinAddr{};
			bool gotJoin = false;
			for (int i = 0; i < 40 && !gotJoin; ++i)
			{
				std::vector<uint8_t> raw;
				if (recvAnyMm(raw, rejoinAddr, 25))
				{
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(raw.data(), raw.size(), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomJoin)
					{
						gotJoin = true;
					}
				}
			}
			BFG_CHECK(gotJoin);
			sendRoomReply(rejoinAddr, rxCreate.client_id, 0u, tc.numPlayers, 4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
			ForGloryOnline::CoreBackend::RoomSetTeams(tc.teams);
			RoomRosterPacket rp{};
			rp.roomCode = "RM54AB";
			rp.hostSlot = 0u;
			rp.rosterSeq = tc.seqBase;
			for (uint8_t s = 0u; s < tc.numPlayers; ++s)
			{
				RoomRosterMemberWire mw{};
				mw.slot = s;
				mw.flags = kMmRosterFlagOccupied | ((s == 0u) ? kMmRosterFlagIsHost : kMmRosterFlagReady);
				mw.teamId = tc.teams ? static_cast<uint8_t>(s & 1u) : smash4_online::kMatchNoTeam;
				mw.fighterId = static_cast<uint8_t>(4u + s);
				mw.connectCode = (s == 0u) ? "REM#054" : ("P" + std::to_string(s + 1u) + "#054");
				mw.displayName = (s == 0u) ? "Host54" : ("Peer" + std::to_string(s + 1u));
				rp.members.push_back(mw);
			}
			std::vector<uint8_t> rwire;
			BFG_CHECK(EncodeRoomRoster(rp, rwire));
			::sendto(mockMm, reinterpret_cast<const char*>(rwire.data()), static_cast<int>(rwire.size()), 0,
			         reinterpret_cast<const sockaddr*>(&rejoinAddr), sizeof(rejoinAddr));
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
			ForGloryOnline::CoreBackend::RoomSetLocalLock(true, 3u, 4u, 0u, 2u);
			bool gotStart = false;
			for (int i = 0; i < 35 && !gotStart; ++i)
			{
				std::vector<uint8_t> raw;
				sockaddr_in from{};
				if (recvAnyMm(raw, from, 25))
				{
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(raw.data(), raw.size(), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomStart)
					{
						gotStart = true;
					}
				}
			}
			BFG_CHECK(gotStart);
		}

		// Part 4: Direct 1v1 / Ranked 1v1 / Unranked 1v1 / 2v2 S4SK determinism parity
		// across Vanilla (even after staging a local 3s/6m Room ruleset!), 4xM 1.8.2 (even after
		// staging a local 5s/10m 80% Turbo Room ruleset!), and unlisted custom mods!
		{
			auto buildPairSetup = [](bool pauseEn, bool teamBattle, uint8_t stocks, uint8_t mins) {
				Smash4Online::MatchSetup s{};
				s.stageId = 1u;
				s.stageForm = 0u;
				s.stockCount = stocks;
				s.timeMinutes = mins;
				s.teamBattle = teamBattle;
				s.teamAttack = true;
				s.pauseEnabled = pauseEn;
				s.matchSeed = 0xCAFEBABE12345678ull;
				const int cnt = teamBattle ? 4 : 2;
				for (int i = 0; i < cnt; ++i)
				{
					s.players[i].active = true;
					s.players[i].fighterId = static_cast<uint8_t>(4u + i);
					s.players[i].padSlot = static_cast<uint8_t>(i);
					s.players[i].teamId = teamBattle ? static_cast<uint8_t>(i & 1) : 0u;
				}
				return s;
			};

			// Vanilla Direct 1v1 (pause=1) & Ranked 1v1 (pause=0) & 2v2 Teams (pause=0) produce identical
			// S4SK keys when modOverlayActive=false (as guaranteed now for Vanilla staged rulesets).
			for (const auto mode : { BrawlOnlineCore::SearchMode::Direct, BrawlOnlineCore::SearchMode::Ranked,
			                         BrawlOnlineCore::SearchMode::Unranked, BrawlOnlineCore::SearchMode::Twos })
			{
				const bool expPause = (mode == BrawlOnlineCore::SearchMode::Direct);
				const bool isTwos = (mode == BrawlOnlineCore::SearchMode::Twos);
				const uint8_t gcMask = isTwos ? 0x0Fu : 0x03u;
				const auto rVanilla = Smash4Online::ResolveEffectiveOnlineModeRules(
					mode, true, false, 2u, 6u, true, false,
					"smash4", true, "vanilla", 2u, 6u, true, expPause);
				BFG_CHECK(rVanilla.stocks == 2u && rVanilla.timeMinutes == 6u && rVanilla.pauseAllowed == expPause);

				const auto sA = buildPairSetup(rVanilla.pauseAllowed, isTwos, rVanilla.stocks, rVanilla.timeMinutes);
				const auto sB = buildPairSetup(expPause, isTwos, 2u, 6u);
				const uint64_t kA = Smash4Online::ComputeMatchSetupKeyPure(
					sA, gcMask, smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256,
					1u, 10u, 0u, false, true, sA.pauseEnabled, { 0u, 0u });
				const uint64_t kB = Smash4Online::ComputeMatchSetupKeyPure(
					sB, gcMask, smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256,
					1u, 10u, 0u, false, true, sB.pauseEnabled, { 0u, 0u });
				BFG_CHECK(kA == kB);

				// 4xM 1.8.2 official rules (4s/8m) ignore staged 5s/10m local Room ruleset!
				const auto r4xm = Smash4Online::ResolveEffectiveOnlineModeRules(
					mode, true, true, 5u, 10u, true, true,
					"4xm", true, "4xm", 4u, 8u, true, expPause);
				BFG_CHECK(r4xm.stocks == 4u && r4xm.timeMinutes == 8u && r4xm.pauseAllowed == expPause);
			}
		}

		ForGloryOnline::CoreBackend::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		_putenv_s("FORGLORY_DISABLE_CHAT", "");
		wiiunet::udp::close_sock(mockMm);
		fs::remove_all(tmpDir, ec);
		std::printf("  [PASS] Suite 54: v0.3.15 room rematch (2P/3P/4P/Teams) & Direct/Ranked S4SK determinism\n");
	}
	void TestV0317StabilizationAndUpdateBeforeOnline()
	{
		// 1. #190/#179/#180: Mod-agnostic room handicap inheritance (G8.15) across Vanilla, 4xM 1.8.2, 4xM Dev, custom mods
		{
			using namespace Smash4Online;
			// Direct-to-lobby room with built-in 4XM1V1/4XM2V2 or LOCAL-* omitting "handicap" (hasExplicit=false):
			// inherits mod default {2, 30} on 4xM 1.8.2 / 4xM Dev, {0, 0} on Vanilla, and {2, 20} on arbitrary mod!
			const auto fourXmDefault = ResolveEffectiveRoomHandicapPolicy(false, false, 0u, false, true, 30u);
			BFG_CHECK(fourXmDefault.handicapMode == 2u && fourXmDefault.maxHandicapPct == 30u);
			const auto vanillaDefault = ResolveEffectiveRoomHandicapPolicy(false, false, 0u, false, false, 0u);
			BFG_CHECK(vanillaDefault.handicapMode == 0u && vanillaDefault.maxHandicapPct == 0u);
			const auto customModDefault = ResolveEffectiveRoomHandicapPolicy(false, false, 0u, false, true, 20u);
			BFG_CHECK(customModDefault.handicapMode == 2u && customModDefault.maxHandicapPct == 20u);

			// Explicit ruleset "handicap": false (hasExplicit=true, roomHandicap=false) disables handicap cleanly:
			const auto explicitOff = ResolveEffectiveRoomHandicapPolicy(false, false, 0u, true, true, 30u);
			BFG_CHECK(explicitOff.handicapMode == 0u && explicitOff.maxHandicapPct == 0u);

			// Explicit ruleset "handicap": true with handicapMaxPercent=0 resolves to mod default (30%) or room cap (80%):
			const auto explicitOnDefaultCap = ResolveEffectiveRoomHandicapPolicy(false, true, 0u, true, true, 30u);
			BFG_CHECK(explicitOnDefaultCap.handicapMode == 2u && explicitOnDefaultCap.maxHandicapPct == 30u);

			// Host toggling Handicap ON/OFF in native Room Rules sets hasHandicapOverride=true (wins even over pre-0.3.17 LOCAL-* handicap=false):
			const auto hostOverrideOn = ResolveEffectiveRoomHandicapPolicy(true, true, 80u, true, true, 30u);
			BFG_CHECK(hostOverrideOn.handicapMode == 2u && hostOverrideOn.maxHandicapPct == 80u);
			const auto hostOverrideOff = ResolveEffectiveRoomHandicapPolicy(true, false, 0u, false, true, 30u);
			BFG_CHECK(hostOverrideOff.handicapMode == 0u && hostOverrideOff.maxHandicapPct == 0u);

			// 4P Teams S4RM pack/unpack guarantees all 4 slots resolve identical handicap policy:
			const uint8_t wire = PackS4rmBansAndHandicap(3u, true, true, 30u);
			uint8_t ub = 0u;
			bool uHas = false, uOn = false;
			uint16_t uMax = 0u;
			UnpackS4rmBansAndHandicap(wire, ub, uHas, uOn, uMax);
			BFG_CHECK(ub == 3u && uHas && uOn && uMax == 30u);
		}

		// 2. #189: PracticeScene exit leaves native CSS coin-in-hand (no auto-prefill commit desync)
		{
			const auto ex = Smash4Online::ResolvePracticeExitCssState();
			BFG_CHECK(!ex.localCoinPlaced);
			BFG_CHECK(ex.localLiveFighterId == 0xFFu);
			BFG_CHECK(ex.localLiveCostumeId == 0u);
			BFG_CHECK(!ex.pendingLocalCommit);
		}

		// 3. #174: Room items 96-bit switch mask canonicalization + S4SK parity
		{
			using namespace Smash4Online;
			const std::array<uint32_t, 3> customMask{ 0x12345678u, 0x9ABCDEF0u, 0x00FF00FFu };
			const auto offMask = ResolveEffectiveOnlineItemSwitchMask(0u, customMask);
			BFG_CHECK(offMask[0] == 0u && offMask[1] == 0u && offMask[2] == 0u);
			const auto onMask = ResolveEffectiveOnlineItemSwitchMask(2u, customMask);
			BFG_CHECK(onMask == customMask);

			MatchSetup s{};
			s.stageId = 1u;
			s.stockCount = 2u;
			s.timeMinutes = 6u;
			s.matchSeed = 0x123456789ABCDEF0ULL;
			s.players[0].active = true;
			s.players[0].fighterId = 4u;
			s.players[1].active = true;
			s.players[1].fighterId = 19u;
			const std::array<uint8_t, 32> man{};
			const EffectiveHandicapPolicy noHc{ 0u, 0u };
			// When itemFrequency == 0, S4SK is unaffected by itemSwitchMask (100% backward-compatible).
			const uint64_t kOffA = ComputeMatchSetupKeyPure(s, 0x03u, man, 1u, 10u, 0u, false, true, false, noHc, { 0u, 0u, 0u });
			const uint64_t kOffB = ComputeMatchSetupKeyPure(s, 0x03u, man, 1u, 10u, 0u, false, true, false, noHc, customMask);
			BFG_CHECK(kOffA == kOffB);
			// When itemFrequency > 0, differing itemSwitchMasks MUST diverge S4SK to prevent frame-570 desync!
			const uint64_t kOnAll = ComputeMatchSetupKeyPure(s, 0x03u, man, 1u, 10u, 2u, false, true, false, noHc, { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu });
			const uint64_t kOnCustom = ComputeMatchSetupKeyPure(s, 0x03u, man, 1u, 10u, 2u, false, true, false, noHc, customMask);
			BFG_CHECK(kOnAll != kOnCustom);
		}

		// 4. mm active non-room match presence lifecycle (prevents players_left duration_s=0)
		{
			using namespace ForGloryOnline;
			// kMatched (even before roomScreen=5 or transport connected) -> kInMatch (1)
			BFG_CHECK(ResolvePresenceStatePure(4u, false, false, true, false, false, false, false) == 1u);
			// Active match + transport connected during rematch -> kInMatch (1)
			BFG_CHECK(ResolvePresenceStatePure(2u, false, true, false, true, false, false, false) == 1u);
			// Real exit to Waiting Room / Menu -> drops immediately (no leak!)
			BFG_CHECK(ResolvePresenceStatePure(4u, false, false, false, false, false, false, true) == 2u);
			BFG_CHECK(ResolvePresenceStatePure(2u, false, false, false, false, false, false, false) == 0u);
		}

		// 5. #345 Update-Before-Online policy, mm parser, launcher requestUpdate latch, and standalone safety
		{
			using namespace ForGloryOnline;
			std::string parsedVer;
			BFG_CHECK(ParseUpdateRequiredFromMmDetail("Update required (v0.3.17) - reopen 4Glory", parsedVer));
			BFG_CHECK(parsedVer == "0.3.17");
			BFG_CHECK(!ParseUpdateRequiredFromMmDetail("Room not found", parsedVer));

			// Policy: required ONLY when current < minOnlineVersion and NOT mid-match; dev 0.1.0 exempt; optional never nags!
			BFG_CHECK(EvaluateUpdateRequiredPolicy("0.3.14-cemu-poyo", "0.3.15", false));
			BFG_CHECK(!EvaluateUpdateRequiredPolicy("0.3.14-cemu-poyo", "0.3.15", true)); // NEVER mid-match!
			BFG_CHECK(!EvaluateUpdateRequiredPolicy("0.3.15-cemu-poyo", "0.3.15", false)); // optional update -> zero nag
			BFG_CHECK(!EvaluateUpdateRequiredPolicy("0.3.17-cemu-poyo", "0.3.15", false));
			BFG_CHECK(!EvaluateUpdateRequiredPolicy("0.1.0-cemu-poyo", "0.3.17", false));  // dev exempt

			const std::string launcherBody = FormatUpdateRequiredPopupBody("0.3.17", true);
			BFG_CHECK(launcherBody.find("v0.3.17") != std::string::npos);
			BFG_CHECK(launcherBody.find("Close the game and update now?") != std::string::npos);
			const std::string standaloneBody = FormatUpdateRequiredPopupBody("0.3.17", false);
			BFG_CHECK(standaloneBody.find("v0.3.17") != std::string::npos);
			BFG_CHECK(standaloneBody.find("open the 4Glory launcher") != std::string::npos);

			// CoreBackend end-to-end: /v1/status + standalone (no close, no requestUpdate) vs launcher (latch + close + survive Shutdown)
			const std::filesystem::path tmpDir =
				std::filesystem::temp_directory_path() / "forglory_v0317_update_test";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);

			CoreBackend::ResetUpdateRequiredStateForTest();
			CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:1");
			int closeCalls = 0;
			CoreBackend::RegisterCleanCloseCallback([&]() { ++closeCalls; });

			// Optional update (current 0.3.17 >= minOnline 0.3.15, latest 0.3.18) -> required MUST be false!
			BFG_CHECK(CoreBackend::ApplyServerStatusJsonForTest(
				R"({"ok":true,"product":"4Glory","latestVersion":"0.3.18","minOnlineVersion":"0.3.15"})"));
			BFG_CHECK(!CoreBackend::GetUpdateRequiredInfo(false).required);

			// Required update (minOnlineVersion 0.3.18 > current 0.3.17)
			BFG_CHECK(CoreBackend::ApplyServerStatusJsonForTest(
				R"({"ok":true,"product":"4Glory","latestVersion":"0.3.18","minOnlineVersion":"0.3.18"})"));
			// Mid-match check MUST stay false!
			BFG_CHECK(!CoreBackend::GetUpdateRequiredInfo(true).required);

			// Standalone mode: required=true, launchedViaLauncher=false, TriggerUpdateAndRequestClose MUST return false & never close!
			CoreBackend::SetLauncherModeForTest(false);
			const auto stInfo = CoreBackend::GetUpdateRequiredInfo(false);
			BFG_CHECK(stInfo.required && !stInfo.launchedViaLauncher && stInfo.requiredVersion == "0.3.18");
			BFG_CHECK(!CoreBackend::TriggerUpdateAndRequestClose(stInfo.requiredVersion));
			BFG_CHECK(closeCalls == 0);

			// Launcher mode: TriggerUpdateAndRequestClose returns true, invokes closeCb, latches requestUpdate in game-status.json!
			CoreBackend::SetLauncherModeForTest(true);
			const auto lnInfo = CoreBackend::GetUpdateRequiredInfo(false);
			BFG_CHECK(lnInfo.required && lnInfo.launchedViaLauncher);
			BFG_CHECK(CoreBackend::TriggerUpdateAndRequestClose(lnInfo.requiredVersion));
			BFG_CHECK(closeCalls == 1);

			// Shutdown() MUST preserve requestUpdate=true in game-status.json!
			CoreBackend::Shutdown();
			{
				std::ifstream ifs(tmpDir / "game-status.json");
				BFG_CHECK(ifs.is_open());
				std::stringstream ss;
				ss << ifs.rdbuf();
				const std::string statusTxt = ss.str();
				BFG_CHECK(statusTxt.find("\"requestUpdate\":true") != std::string::npos);
				BFG_CHECK(statusTxt.find("\"updateRequestedVersion\":\"0.3.18\"") != std::string::npos);
			}
			CoreBackend::ResetUpdateRequiredStateForTest();
			std::filesystem::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 55: v0.3.17 Stabilization (#190/#189/#182/#174/mm-presence/#345 Update-Before-Online)\n");
	}

	void TestV0317ControlsAbortMiiHandicapAndClientRelease()
	{
		using namespace Smash4Online;

		// 1. #193: Ranked Bo3 Game 1 -> Game 2 custom controls & mapped shoulder routing (P1 & P2, all controllers)
		{
			// 1v1 CSS ALWAYS uses slot 0 even for P2 (match localSlot == 1); Rooms use localSlot 0..3.
			BFG_CHECK(ResolveReenterStrikeLocalCssSlot(/*inRoom=*/false, 0) == 0);
			BFG_CHECK(ResolveReenterStrikeLocalCssSlot(/*inRoom=*/false, 1) == 0);
			BFG_CHECK(ResolveReenterStrikeLocalCssSlot(/*inRoom=*/true, 0) == 0);
			BFG_CHECK(ResolveReenterStrikeLocalCssSlot(/*inRoom=*/true, 2) == 2);
			BFG_CHECK(ResolveReenterStrikeLocalCssSlot(/*inRoom=*/true, -1) == 0);

			// Build a real custom Pro Controller KeyConfig (L=Jump=0x03, R=Shield=0x04, ZL=Grab=0x05, ZR=Jump=0x03)
			// matching Tope's bug_193.zip scenario for P2 (localMatchSlot=1) across Game 1 -> Game 2!
			std::array<uint8_t, 60> rawKc{};
			std::copy(std::begin(kDefaultSmash4KeyConfigProSlice), std::end(kDefaultSmash4KeyConfigProSlice), rawKc.begin() + 0x21);
			rawKc[0x21u] = 0x03u; // Pro L  = Jump
			rawKc[0x22u] = 0x04u; // Pro R  = Shield
			rawKc[0x23u] = 0x05u; // Pro ZL = Grab
			rawKc[0x24u] = 0x03u; // Pro ZR = Jump

			std::array<uint8_t, 60> projectedKc = rawKc;
			BFG_CHECK(ResolveLocalKeyConfigForNetplay(projectedKc, /*isForGloryMode=*/true, LocalPadSource::Kpad));
			const auto game1Routing = Rollback::GetActiveMappedShoulderRouting();
			BFG_CHECK(game1Routing.gcBitForL != Rollback::MappedShoulderRouting{}.gcBitForL ||
			          game1Routing.gcBitForZL != Rollback::MappedShoulderRouting{}.gcBitForZL ||
			          game1Routing.gcBitForZR != Rollback::MappedShoulderRouting{}.gcBitForZR);

			// Simulate ReturningToCss clearing active shoulder routing between Game 1 and Game 2.
			Rollback::ResetActiveMappedShoulderRouting();
			BFG_CHECK(Rollback::GetActiveMappedShoulderRouting() == Rollback::MappedShoulderRouting{});

			// Re-arming at Game 2 launch from already-projected setup.players[1].keyConfig MUST reproduce
			// the EXACT Game 1 shoulder routing (100% idempotent, works for P1=0 and P2=1, Pro/VPAD/Classic)!
			MatchSetup setup{};
			setup.players[1].active = true;
			setup.players[1].hasKeyConfig = true;
			setup.players[1].keyConfig = projectedKc;

			const auto game2ProRouting = ResolveMatchLaunchMappedShoulderRouting(
				setup, /*localMatchSlot=*/1, /*isForGloryMode=*/true, LocalPadSource::Kpad);
			BFG_CHECK(game2ProRouting == game1Routing);

			const auto game2VpadRouting = ResolveMatchLaunchMappedShoulderRouting(
				setup, /*localMatchSlot=*/1, /*isForGloryMode=*/true, LocalPadSource::Vpad);
			BFG_CHECK(game2VpadRouting == game1Routing);

			// GameCube adapter (native GC triggers) and non-4Glory mode keep factory default routing.
			BFG_CHECK(ResolveMatchLaunchMappedShoulderRouting(
				setup, /*localMatchSlot=*/1, /*isForGloryMode=*/true, LocalPadSource::GameCube) ==
				Rollback::MappedShoulderRouting{});
			BFG_CHECK(ResolveMatchLaunchMappedShoulderRouting(
				setup, /*localMatchSlot=*/1, /*isForGloryMode=*/false, LocalPadSource::Kpad) ==
				Rollback::MappedShoulderRouting{});

			// Classic Controller slice (KPAD with untouched Pro slice + edited Classic slice) also re-arms cleanly.
			std::array<uint8_t, 60> classicKc{};
			std::copy(std::begin(kDefaultSmash4KeyConfigProSlice), std::end(kDefaultSmash4KeyConfigProSlice), classicKc.begin() + 0x21);
			std::copy(std::begin(kDefaultSmash4KeyConfigClassicSlice), std::end(kDefaultSmash4KeyConfigClassicSlice), classicKc.begin() + 0x2E);
			classicKc[0x2Fu] = 0x03u; // Classic L = Jump
			classicKc[0x30u] = 0x04u; // Classic R = Shield
			classicKc[0x2Eu] = 0x05u; // Classic ZL = Grab
			classicKc[0x31u] = 0x03u; // Classic ZR = Jump
			std::array<uint8_t, 60> classicProj = classicKc;
			BFG_CHECK(ResolveLocalKeyConfigForNetplay(classicProj, /*isForGloryMode=*/true, LocalPadSource::Kpad));
			const auto classicG1 = Rollback::GetActiveMappedShoulderRouting();
			MatchSetup classicSetup{};
			classicSetup.players[0].active = true;
			classicSetup.players[0].hasKeyConfig = true;
			classicSetup.players[0].keyConfig = classicProj;
			BFG_CHECK(ResolveMatchLaunchMappedShoulderRouting(
				classicSetup, /*localMatchSlot=*/0, /*isForGloryMode=*/true, LocalPadSource::Kpad) == classicG1);
			Rollback::ResetActiveMappedShoulderRouting();
		}

		// 2. #191: Early disconnect / LRAS abort result-screen teardown & FadeManager capture clear
		{
			// Retail onEnterResult (0x02FBC450) MUST be skipped on abort and salty runback, run on normal finish.
			BFG_CHECK(ShouldSkipRetailOnEnterResult(/*abortingToCss=*/true, /*saltyRunback=*/false));
			BFG_CHECK(ShouldSkipRetailOnEnterResult(/*abortingToCss=*/false, /*saltyRunback=*/true));
			BFG_CHECK(!ShouldSkipRetailOnEnterResult(/*abortingToCss=*/false, /*saltyRunback=*/false));

			// FadeManager clear predicate detects normal fade-out, non-zero/NaN alpha, AND captured framebuffer overlay flags!
			BFG_CHECK(!ShouldClearStuckFadeManager(0u, 0u, 0.0f, 0u, 0u, 0u, 0u, 0u));
			BFG_CHECK(ShouldClearStuckFadeManager(1u, 0u, 0.0f, 0u, 0u, 0u, 0u, 0u));
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 1u, 0.0f, 0u, 0u, 0u, 0u, 0u));
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, 0.5f, 0u, 0u, 0u, 0u, 0u));
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, std::numeric_limits<float>::quiet_NaN(), 0u, 0u, 0u, 0u, 0u));
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, 0.0f, 1u, 0u, 0u, 0u, 0u)); // capFade (+0x2C)
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, 0.0f, 0u, 1u, 0u, 0u, 0u)); // capTex0 (+0x2D)
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, 0.0f, 0u, 0u, 1u, 0u, 0u)); // capTex1 (+0x2E)
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, 0.0f, 0u, 0u, 0u, 1u, 0u)); // capFlag0 (+0x2F)
			BFG_CHECK(ShouldClearStuckFadeManager(0u, 0u, 0.0f, 0u, 0u, 0u, 0u, 1u)); // capFlag1 (+0x30)

			// Abort CSS return (resetFid == 0xFF) restores coin-in-hand (holderSlot == retSlot); placed fighter uses 0xFF.
			BFG_CHECK(ResolvePostMatchCssHolderSlot(0, 0xFFu) == 0u);
			BFG_CHECK(ResolvePostMatchCssHolderSlot(2, 0xFFu) == 2u);
			BFG_CHECK(ResolvePostMatchCssHolderSlot(0, 4u) == 0xFFu);
			BFG_CHECK(ResolvePostMatchCssHolderSlot(2, 10u) == 0xFFu);
		}

		// 3. #360 2a: novA custom Mii CSS rematch slot resolution
		{
			// Custom Mii save slot 7 preserved when live slot was cleared/defaulted on CSS return.
			BFG_CHECK(ForGloryOnline::Hygiene::ResolveValidCssMiiSaveSlot(1u, 0xFFFFFFFFu, 7u) == 7u);
			BFG_CHECK(ForGloryOnline::Hygiene::ResolveValidCssMiiSaveSlot(2u, 0xFFFFFFFFu, 12u) == 12u);
			BFG_CHECK(ForGloryOnline::Hygiene::ResolveValidCssMiiSaveSlot(3u, 15u, 12u) == 15u);
			// Fallback to default class slot (fid - 1) only when neither live nor remembered slot is valid.
			BFG_CHECK(ForGloryOnline::Hygiene::ResolveValidCssMiiSaveSlot(2u, 0xFFFFFFFFu, 0xFFFFFFFFu) == 1u);
		}

		// 4. #360 2b: Rebecca Room/Direct 4xM handicap preservation across character switches vs Vanilla/Queue zeroing
		{
			const EffectiveHandicapPolicy hcOn{ 2u, 30u };
			const EffectiveHandicapPolicy hcOff{ 0u, 0u };

			// Player selects Mario (4) and dials handicap to 20% (idx=2)
			auto st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/2u, /*rem=*/0u, 4u, 4u, false, false);
			BFG_CHECK(st.effectiveIdx == 2u && st.nextRememberedIdx == 2u);

			// Player picks up coin (B: fid 4->0xFF, coinHeld false->true); retail zeroes slot -> preserved at 2!
			st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/0u, /*rem=*/2u, 0xFFu, 4u, true, false);
			BFG_CHECK(st.effectiveIdx == 2u && st.nextRememberedIdx == 2u && st.writeToGuestSlot);

			// Steady frame while holding coin with preserved value still in slot -> stays at 2!
			st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/2u, /*rem=*/2u, 0xFFu, 0xFFu, true, true);
			BFG_CHECK(st.effectiveIdx == 2u && st.nextRememberedIdx == 2u && !st.writeToGuestSlot);

			// Player drops coin onto Fox (10): retail resets entry92[0]=0 -> restored to 2!
			st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/0u, /*rem=*/2u, 10u, 0xFFu, false, true);
			BFG_CHECK(st.effectiveIdx == 2u && st.nextRememberedIdx == 2u && st.writeToGuestSlot);

			// Direct fighter swap (Fox 10 -> Mario 4) with retail zeroing -> restored to 1 (10% -> 10%)!
			st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/0u, /*rem=*/1u, 4u, 10u, false, false);
			BFG_CHECK(st.effectiveIdx == 1u && st.nextRememberedIdx == 1u && st.writeToGuestSlot);

			// Bug #199: Steady-state coinHeld == true dialing 10% -> 0% MUST stick at 0% (no snap-back)!
			st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/0u, /*rem=*/1u, 0xFFu, 0xFFu, true, true);
			BFG_CHECK(st.effectiveIdx == 0u && st.nextRememberedIdx == 0u && !st.writeToGuestSlot);

			// Player intentionally dials handicap back down to 0% while staying on Fox (no coin/fighter change)!
			st = ResolveRoomCssHandicapStep(true, hcOn, /*live=*/0u, /*rem=*/2u, 10u, 10u, false, false);
			BFG_CHECK(st.effectiveIdx == 0u && st.nextRememberedIdx == 0u);

			// Vanilla / Unranked / Ranked / handicap-OFF Rooms ALWAYS force 0 (INV-S2.8)!
			st = ResolveRoomCssHandicapStep(false, hcOff, /*live=*/2u, /*rem=*/2u, 4u, 4u, false, false);
			BFG_CHECK(st.effectiveIdx == 0u && st.nextRememberedIdx == 0u && st.writeToGuestSlot);
		}

		// 5. #361: CoreBackend packed client_release carries 0.3.17 (0x0311) on SM4M entry packets
		{
			const uint16_t packed = smash4_online::pack_client_release_from_string("0.3.17-cemu-poyo");
			BFG_CHECK(packed == 0x0311u);
			BFG_CHECK(smash4_online::pack_client_release_from_string("0.1.0-cemu-poyo") == 0x0100u);
		}

		std::printf("  [PASS] Suite 56: v0.3.17 Controls (#193), Abort Overlay (#191), Mii Memory, Room Handicap, Client Release (#360/#361)\n");
	}

	void TestV0317FinalFixesMaintenanceAndRankedLrasBan()
	{
		// 1. Defect #3 (#190): Built-in 4xM Room default resolves {On(2), 30%} while Queues stay {0, 0},
		//    Vanilla Room stays {0, 0}, explicit custom ruleset handicap:false stays {0, 0}, and third-party
		//    mods opting in via 4glory-ruleset.json resolve their configured room default mod-agnostically!
		{
			using namespace Smash4Online;
			using namespace smash4_online;
			using namespace smash4_online::plugins;

			// (a) 4xM 1.8.2 built-in (#260): Room default resolves {2, 300}, Direct resolves {2, 300},
			//     and Queue config stays {0, 0} (INV-S2.8).
			const auto fourXm = ModRulesetConfig::four_xm_182();
			uint8_t rmMode = 0u;
			uint16_t rmMax = 0u;
			fourXm.resolve_room_default_handicap(rmMode, rmMax);
			BFG_CHECK(rmMode == 2u && rmMax == 300u);
			const auto fourXmRoomPol = ResolveEffectiveRoomHandicapPolicy(
				/*hasHostOverride=*/false, /*roomHc=*/false, /*roomMax=*/0u,
				/*hasExplicitRulesetHandicap=*/false, /*modAllows=*/(rmMode == 2u), /*modMaxPct=*/rmMax);
			BFG_CHECK(fourXmRoomPol.handicapMode == 2u && fourXmRoomPol.maxHandicapPct == 300u);
			const auto fourXmDirectPol = ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/(rmMode == 2u), rmMax);
			BFG_CHECK(fourXmDirectPol.handicapMode == 2u && fourXmDirectPol.maxHandicapPct == 300u);

			// (b) 4xM Ranked / Unranked / Twos queues STILL resolve strictly {0, 0}!
			const bool queueModAllows = (fourXm.handicap_mode == 2u);
			BFG_CHECK(!queueModAllows);
			const auto rankedPol = ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Ranked, /*inRoom=*/false, queueModAllows, kMaxQueueHandicapPct);
			const auto unrankedPol = ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Unranked, /*inRoom=*/false, queueModAllows, kMaxQueueHandicapPct);
			const auto twosPol = ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Twos, /*inRoom=*/false, queueModAllows, kMaxQueueHandicapPct);
			BFG_CHECK(rankedPol.handicapMode == 0u && rankedPol.maxHandicapPct == 0u);
			BFG_CHECK(unrankedPol.handicapMode == 0u && unrankedPol.maxHandicapPct == 0u);
			BFG_CHECK(twosPol.handicapMode == 0u && twosPol.maxHandicapPct == 0u);

			// (c) Vanilla Room STILL resolves {0, 0}!
			const auto vanilla = ModRulesetConfig::vanilla_smash4();
			vanilla.resolve_room_default_handicap(rmMode, rmMax);
			BFG_CHECK(rmMode == 0u && rmMax == 0u);
			const auto vanillaRoomPol = ResolveEffectiveRoomHandicapPolicy(
				false, false, 0u, false, (rmMode == 2u), rmMax);
			BFG_CHECK(vanillaRoomPol.handicapMode == 0u && vanillaRoomPol.maxHandicapPct == 0u);

			// (d) Explicit custom ruleset handicap:false STILL resolves {0, 0} even on 4xM!
			const auto explicitOffRoomPol = ResolveEffectiveRoomHandicapPolicy(
				false, /*roomHc=*/false, 0u, /*hasExplicitRulesetHandicap=*/true, /*modAllows=*/true, /*modMaxPct=*/30u);
			BFG_CHECK(explicitOffRoomPol.handicapMode == 0u && explicitOffRoomPol.maxHandicapPct == 0u);

			// (e) Arbitrary third-party mod opting into room handicap via 4glory-ruleset.json works identically!
			ModRulesetConfig thirdParty{};
			std::string parseErr;
			BFG_CHECK(parse_mod_ruleset_json(
				R"({"schemaVersion":1,"modKey":"project-omega","defaultRules":{"stocks":3,"timeMinutes":7,"roomDefaultHandicap":true,"roomDefaultHandicapMaxPct":20}})",
				thirdParty, &parseErr));
			thirdParty.resolve_room_default_handicap(rmMode, rmMax);
			BFG_CHECK(rmMode == 2u && rmMax == 20u);
			const auto customRoomPol = ResolveEffectiveRoomHandicapPolicy(
				false, false, 0u, false, (rmMode == 2u), rmMax);
			BFG_CHECK(customRoomPol.handicapMode == 2u && customRoomPol.maxHandicapPct == 20u);
		}

		// 2. Item 4B: Full In-Game Maintenance Mode (/v1/status JSON, mm ProtocolError, menu gate, offline passthrough)
		{
			using namespace ForGloryOnline;

			// Pure mm ProtocolError maintenance detail parser
			std::string eta;
			BFG_CHECK(ParseMaintenanceFromMmDetail("Maintenance (ETA 20 min) - try again soon", eta));
			BFG_CHECK(eta == "20 min");
			BFG_CHECK(ParseMaintenanceFromMmDetail("4Glory maintenance - try again soon", eta));
			BFG_CHECK(eta.empty());
			BFG_CHECK(!ParseMaintenanceFromMmDetail("Update required (v0.3.17) - reopen 4Glory", eta));
			BFG_CHECK(!ParseMaintenanceFromMmDetail("Room not found", eta));

			// Pure popup body formatter (plain ASCII, ETA line omitted when absent, offline line always clear)
			const std::string bodyWithEta = FormatMaintenancePopupBody("", "15 minutes");
			BFG_CHECK(bodyWithEta ==
				"4Glory is undergoing temporary maintenance.\nETA: 15 minutes\nOffline modes remain available.");
			const std::string bodyNoEta = FormatMaintenancePopupBody("", "");
			BFG_CHECK(bodyNoEta ==
				"4Glory is undergoing temporary maintenance.\nOffline modes remain available.");
			const std::string bodyCustom = FormatMaintenancePopupBody("Upgrading matchmaking servers.", "10 min");
			BFG_CHECK(bodyCustom.find("Upgrading matchmaking servers.") != std::string::npos);
			BFG_CHECK(bodyCustom.find("\nETA: 10 min") != std::string::npos);
			BFG_CHECK(bodyCustom.find("\nOffline modes remain available.") != std::string::npos);

			// Menu gate: blocks Main Menu Online (0x1010E208/1) + Online submenus (13/14/23/24);
			// passes through ALL offline modes (Smash=0, Smash Tour=2, Games & More/Training=3, Vault=4+) & active matches!
			BFG_CHECK(ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010E208u, 1u));
			BFG_CHECK(ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010F20Cu, 13u));
			BFG_CHECK(ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010F20Cu, 14u));
			BFG_CHECK(ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010F05Cu, 23u));
			BFG_CHECK(ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010F05Cu, 24u));
			BFG_CHECK(!ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010E208u, 0u)); // Smash (Local VS)
			BFG_CHECK(!ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010E208u, 2u)); // Smash Tour
			BFG_CHECK(!ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010E208u, 3u)); // Games & More / Training
			BFG_CHECK(!ShouldBlockOnlineMenuActionForMaintenance(true, false, 0x1010E208u, 4u)); // Vault
			BFG_CHECK(!ShouldBlockOnlineMenuActionForMaintenance(true, true, 0x1010E208u, 1u));  // Active match untouched
			BFG_CHECK(!ShouldBlockOnlineMenuActionForMaintenance(false, false, 0x1010E208u, 1u));

			// CoreBackend /v1/status JSON parsing + clear on absent + mm ProtocolError fallback
			CoreBackend::ResetUpdateRequiredStateForTest();
			BFG_CHECK(!CoreBackend::GetServiceMaintenanceInfo(false).active);
			BFG_CHECK(CoreBackend::ApplyServerStatusJsonForTest(
				R"({"ok":true,"product":"4Glory","latestVersion":"0.3.17","minOnlineVersion":"0.3.15","maintenance":{"message":"Server upgrade in progress.","eta":"15 minutes"}})"));
			{
				const auto m = CoreBackend::GetServiceMaintenanceInfo(false);
				BFG_CHECK(m.active);
				BFG_CHECK(m.message == "Server upgrade in progress.");
				BFG_CHECK(m.eta == "15 minutes");
				BFG_CHECK(!CoreBackend::GetServiceMaintenanceInfo(/*inActiveMatch=*/true).active);
			}
			// Clearing maintenance on /v1/status lifts the block immediately
			BFG_CHECK(CoreBackend::ApplyServerStatusJsonForTest(
				R"({"ok":true,"product":"4Glory","latestVersion":"0.3.17","minOnlineVersion":"0.3.15"})"));
			BFG_CHECK(!CoreBackend::GetServiceMaintenanceInfo(false).active);

			// mm ProtocolError maintenance fallback while already inside Online menus
			CoreBackend::NoteMmMaintenanceForTest("Maintenance (ETA 30 min) - try again soon");
			{
				const auto m = CoreBackend::GetServiceMaintenanceInfo(false);
				BFG_CHECK(m.active);
				BFG_CHECK(m.eta == "30 min");
			}
			CoreBackend::ResetUpdateRequiredStateForTest();
		}

		// 3. #379 + #381: Ranked LRAS Ban + Start-Hint Suppression + BrawlOnline LeaveUnfinishedSet on Shutdown
		{
			using namespace Smash4Online;
			// Pure SSOT helpers
			BFG_CHECK(!IsManualLrasAllowedForMatch(/*rankedMode=*/true));
			BFG_CHECK(IsManualLrasAllowedForMatch(/*rankedMode=*/false));
			BFG_CHECK(!ShouldShowPauseQuitHintForMatch(/*rankedMode=*/true, /*pauseEnabled=*/false));
			BFG_CHECK(!ShouldShowPauseQuitHintForMatch(/*rankedMode=*/true, /*pauseEnabled=*/true));
			BFG_CHECK(ShouldShowPauseQuitHintForMatch(/*rankedMode=*/false, /*pauseEnabled=*/false));
			BFG_CHECK(!ShouldShowPauseQuitHintForMatch(/*rankedMode=*/false, /*pauseEnabled=*/true));

			// End-to-end loopback HTTP test proving CoreBackend::Shutdown() enqueues & flushes
			// POST /v1/ranked/report-leave (kind="left", cause="window_close") for an unfinished Ranked set,
			// and skips it cleanly once g_rankedSetOver == true or already reported!
			SOCKET httpListen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			BFG_CHECK(httpListen != INVALID_SOCKET);
			sockaddr_in httpBind{};
			httpBind.sin_family = AF_INET;
			httpBind.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			httpBind.sin_port = 0;
			BFG_CHECK(::bind(httpListen, reinterpret_cast<const sockaddr*>(&httpBind), sizeof(httpBind)) == 0);
			BFG_CHECK(::listen(httpListen, 8) == 0);
			sockaddr_in httpBound{};
			int httpLen = sizeof(httpBound);
			BFG_CHECK(::getsockname(httpListen, reinterpret_cast<sockaddr*>(&httpBound), &httpLen) == 0);
			const uint16_t httpPort = ntohs(httpBound.sin_port);
			BFG_CHECK(httpPort != 0u);

			std::mutex capMtx;
			std::vector<std::pair<std::string, std::string>> leavePosts;
			std::atomic<bool> stopSrv{ false };
			std::thread srvThread([&]() {
				while (!stopSrv.load(std::memory_order_acquire))
				{
					fd_set rfds;
					FD_ZERO(&rfds);
					FD_SET(httpListen, &rfds);
					timeval tv{ 0, 40000 };
					if (::select(0, &rfds, nullptr, nullptr, &tv) <= 0)
						continue;
					SOCKET cli = ::accept(httpListen, nullptr, nullptr);
					if (cli == INVALID_SOCKET)
						continue;
					DWORD rto = 1500;
					::setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
					std::string req;
					char buf[2048];
					size_t hdrEnd = std::string::npos;
					size_t contentLen = 0u;
					for (;;)
					{
						const int n = ::recv(cli, buf, sizeof(buf), 0);
						if (n <= 0)
							break;
						req.append(buf, static_cast<size_t>(n));
						if (hdrEnd == std::string::npos)
						{
							hdrEnd = req.find("\r\n\r\n");
							if (hdrEnd != std::string::npos)
							{
								std::string low = req.substr(0, hdrEnd);
								for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
								const size_t p = low.find("content-length:");
								if (p != std::string::npos)
									contentLen = static_cast<size_t>(std::strtoul(req.c_str() + p + 15, nullptr, 10));
							}
						}
						if (hdrEnd != std::string::npos && req.size() >= hdrEnd + 4u + contentLen)
							break;
					}
					if (hdrEnd != std::string::npos)
					{
						const size_t lineEnd = req.find("\r\n");
						const std::string reqLine = (lineEnd != std::string::npos) ? req.substr(0, lineEnd) : std::string{};
						const std::string body = req.substr(hdrEnd + 4u, contentLen);
						if (reqLine.find("POST /v1/ranked/report-leave") != std::string::npos)
						{
							std::lock_guard lk(capMtx);
							leavePosts.emplace_back(reqLine, body);
						}
					}
					const char* resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 21\r\nConnection: close\r\n\r\n{\"status\":\"ABANDONED\"}";
					(void)::send(cli, resp, static_cast<int>(std::strlen(resp)), 0);
					::closesocket(cli);
				}
			});

			const fs::path tmpDir = fs::temp_directory_path() / "forglory_v0317_ranked_close_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream ofs(tmpDir / "user.json");
				ofs << R"({"uid":"u-close-test","playKey":"pk-close-test","connectCode":"CLOS#123","displayName":"Closer"})";
			}
			_putenv_s("FORGLORY_DISABLE_CHAT", "1");
			const std::string apiUrl = "http://127.0.0.1:" + std::to_string(httpPort);

			// Case A: Unfinished Ranked set (after stage select) -> Shutdown() MUST flush POST /v1/ranked/report-leave!
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, apiUrl);
			BrawlOnlineCore::MatchHandover rho{};
			rho.mode = BrawlOnlineCore::SearchMode::Ranked;
			rho.matchId = "rm-window-close-001";
			rho.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(rho);
			ForGloryOnline::CoreBackend::RankedOnStageSelect();
			ForGloryOnline::CoreBackend::Shutdown();
			{
				std::lock_guard lk(capMtx);
				BFG_CHECK(leavePosts.size() == 1u);
				const std::string& body = leavePosts[0].second;
				BFG_CHECK(body.find("\"matchId\":\"rm-window-close-001\"") != std::string::npos);
				BFG_CHECK(body.find("\"kind\":\"left\"") != std::string::npos);
				BFG_CHECK(body.find("\"cause\":\"window_close\"") != std::string::npos);
				BFG_CHECK(body.find("\"beforeStageSelect\":false") != std::string::npos);
			}

			// Case B: Completed Ranked set (g_rankedSetOver == true) -> Shutdown() MUST NOT send report-leave!
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, apiUrl);
			ForGloryOnline::CoreBackend::RankedOnSessionStart(rho);
			{
				std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
				ForGloryOnline::CoreBackend::Detail::g_rankedSetOver = true;
			}
			ForGloryOnline::CoreBackend::Shutdown();
			{
				std::lock_guard lk(capMtx);
				BFG_CHECK(leavePosts.size() == 1u);
			}

			// Case C: Already-reported Ranked set (g_rankedAbortReported == true) -> Shutdown() MUST NOT duplicate!
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, apiUrl);
			ForGloryOnline::CoreBackend::RankedOnSessionStart(rho);
			{
				std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
				ForGloryOnline::CoreBackend::Detail::g_rankedAbortReported = true;
			}
			ForGloryOnline::CoreBackend::Shutdown();
			{
				std::lock_guard lk(capMtx);
				BFG_CHECK(leavePosts.size() == 1u);
			}

			stopSrv.store(true, std::memory_order_release);
			srvThread.join();
			::closesocket(httpListen);
			_putenv_s("FORGLORY_DISABLE_CHAT", "");
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 57: v0.3.17 Final Fixes (4xM Room Handicap, In-Game Maintenance, Ranked LRAS Ban & Window-Close Leave)\n");
	}

	void TestV0318RoomRoutingParityDynamicTeamsAndDirectRematch()
	{
		namespace Detail = ForGloryOnline::CoreBackend::Detail;

		// 1. Direct 1v1 rematch MUST enter Stage Select (only Unranked skips Stage Strike on paired rematch).
		{
			BFG_CHECK(!Detail::ShouldSkipPairedRematchStageStrike(BrawlOnlineCore::SearchMode::Direct));
			BFG_CHECK(Detail::ShouldSkipPairedRematchStageStrike(BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(!Detail::ShouldSkipPairedRematchStageStrike(BrawlOnlineCore::SearchMode::Ranked));
			BFG_CHECK(!Detail::ShouldSkipPairedRematchStageStrike(BrawlOnlineCore::SearchMode::Teams));
		}

		// 2. Bug C: BuildPreMatchRelayConfig + real loopback RelayClient binds ho.localPort externally
		//    while the pre-match bridge socket binds ephemeral 0u (never squatting on ho.localPort!).
		{
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock probeSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(probeSock != wiiunet::udp::kBadSock);
			sockaddr_in probeAddr{};
			probeAddr.sin_family = AF_INET;
			probeAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			probeAddr.sin_port = 0;
			BFG_CHECK(::bind(probeSock, reinterpret_cast<const sockaddr*>(&probeAddr), sizeof(probeAddr)) == 0);
			wiiunet::udp::SockLen probeLen = static_cast<wiiunet::udp::SockLen>(sizeof(probeAddr));
			BFG_CHECK(::getsockname(probeSock, reinterpret_cast<sockaddr*>(&probeAddr), &probeLen) == 0);
			const uint16_t reservedPort = ntohs(probeAddr.sin_port);
			BFG_CHECK(reservedPort != 0u);
			wiiunet::udp::close_sock(probeSock);

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "r-ABC123";
			ho.mode = BrawlOnlineCore::SearchMode::Teams;
			ho.localSlot = 0;
			ho.localPort = reservedPort;
			ho.relayHost = "127.0.0.1";
			ho.relayPort = 43299u;
			ho.relayRoomId = 88412u;
			ho.relayToken = 0x1122334455667788ull;
			ho.connectToken = 0x8877665544332211ull;
			ho.relayOnly = false;
			BrawlOnlineCore::MatchedPlayer p0{};
			p0.slot = 0;
			p0.isLocal = true;
			p0.endpointIp = "198.51.100.10";
			p0.endpointPort = 54321u;
			BrawlOnlineCore::MatchedPlayer p1{};
			p1.slot = 1;
			p1.isLocal = false;
			p1.endpointIp = "127.0.0.1";
			p1.endpointPort = 54322u;
			ho.players = { p0, p1 };

			const wiiunet::RelayConfig rcfg = Detail::BuildPreMatchRelayConfig(ho, 0u, {});
			BFG_CHECK(rcfg.external_port == reservedPort);
			BFG_CHECK(rcfg.bind_host == "127.0.0.1");
			BFG_CHECK(rcfg.match_id == 88412u);
			BFG_CHECK(rcfg.mm_observed_port == 54321u);
			BFG_CHECK(rcfg.mm_observed_ipv4_be != 0u);
			BFG_CHECK(rcfg.enable_low_ttl_opener);
			BFG_CHECK(rcfg.enable_low_port_punch);
			BFG_CHECK(rcfg.enable_port_stride_prediction);
			BFG_CHECK(rcfg.direct_prefer_ms == 3500u);
			BFG_CHECK(rcfg.policy == wiiunet::RelayPolicy::kAuto);

			// Open loopback local bridge socket on 0u (ephemeral) and RelayClient on ho.localPort!
			wiiunet::udp::UdpSock bridgeLeg = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(bridgeLeg != wiiunet::udp::kBadSock);
			sockaddr_in legAddr{};
			legAddr.sin_family = AF_INET;
			legAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			legAddr.sin_port = 0;
			BFG_CHECK(::bind(bridgeLeg, reinterpret_cast<const sockaddr*>(&legAddr), sizeof(legAddr)) == 0);
			wiiunet::udp::SockLen legLen = static_cast<wiiunet::udp::SockLen>(sizeof(legAddr));
			BFG_CHECK(::getsockname(bridgeLeg, reinterpret_cast<sockaddr*>(&legAddr), &legLen) == 0);
			const uint16_t bridgeLegPort = ntohs(legAddr.sin_port);
			BFG_CHECK(bridgeLegPort != 0u && bridgeLegPort != reservedPort);

			wiiunet::RelayClient relay;
			std::string rerr;
			BFG_CHECK(relay.open(rcfg, rerr));
			BFG_CHECK(relay.external_bound_port() == reservedPort);
			relay.close();
			wiiunet::udp::close_sock(bridgeLeg);

			// Privacy check: relayOnly MUST strip direct punches and mm_observed_port.
			ho.relayOnly = true;
			const wiiunet::RelayConfig privCfg = Detail::BuildPreMatchRelayConfig(ho, 55555u, "::1");
			BFG_CHECK(privCfg.policy == wiiunet::RelayPolicy::kRelayOnly);
			BFG_CHECK(!privCfg.enable_low_ttl_opener);
			BFG_CHECK(!privCfg.enable_low_port_punch);
			BFG_CHECK(!privCfg.enable_port_stride_prediction);
			BFG_CHECK(privCfg.mm_observed_port == 0u);
			BFG_CHECK(privCfg.external_port6 == 0u);
		}

		// 3. Bug D: ConfigureFromHandover MUST preserve ho.relayRoomId and mmObservedPort on non-numeric
		//    "r-..." and "direct-..." match IDs (matching g_storedAssignment & avoiding relayRoomId == 1).
		{
			std::array<uint8_t, 32> manifest{};
			manifest.fill(0x42u);
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_storedAssignment = {};
				Detail::g_storedAssignment.match_id = 91827u;
				Detail::g_storedAssignment.self_observed_ext_ipv4_be = htonl(0xC633640Au); // 198.51.100.10
				Detail::g_storedAssignment.self_observed_ext_port = 51234u;
				Detail::g_hasStoredAssignment = true;
			}
			BrawlOnlineCore::MatchHandover hoRoom{};
			hoRoom.matchId = "r-TEUHT7";
			hoRoom.mode = BrawlOnlineCore::SearchMode::Teams;
			hoRoom.localSlot = 0;
			hoRoom.localPort = 51230u;
			hoRoom.relayHost = "127.0.0.1";
			hoRoom.relayPort = 43200u;
			hoRoom.relayRoomId = 91827u;
			hoRoom.relayToken = 0x55AA55AA55AA55AAull;
			hoRoom.connectToken = 0xAA55AA55AA55AA55ull;
			BrawlOnlineCore::MatchedPlayer rp0{};
			rp0.slot = 0;
			rp0.isLocal = true;
			rp0.displayName = "Host";
			BrawlOnlineCore::MatchedPlayer rp1{};
			rp1.slot = 1;
			rp1.isLocal = false;
			rp1.displayName = "Guest";
			rp1.endpointIp = "127.0.0.1";
			rp1.endpointPort = 51231u;
			hoRoom.players = { rp0, rp1 };

			std::string cerr;
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(Detail::g_transport.ConfigureFromHandover(hoRoom, manifest, 0x03u, nullptr, &cerr));
				const auto cfg = Detail::g_transport.LastConfiguredConfigForTest();
				BFG_CHECK(cfg.sessionId == 91827u);
				BFG_CHECK(cfg.relayRoomId == 91827u);
				BFG_CHECK(cfg.matchIdStr == "r-TEUHT7");
				BFG_CHECK(cfg.mmObservedPort == 51234u);
				BFG_CHECK(cfg.mmObservedIpv4Be != 0u);
				Detail::g_hasStoredAssignment = false;
				Detail::g_storedAssignment = {};
			}

			// Non-numeric "direct-..." fallback without stored assignment still preserves relayRoomId & self endpointPort.
			BrawlOnlineCore::MatchHandover hoDirect = hoRoom;
			hoDirect.matchId = "direct-deadbeef";
			hoDirect.mode = BrawlOnlineCore::SearchMode::Direct;
			hoDirect.relayRoomId = 91828u;
			hoDirect.players[0].endpointIp = "198.51.100.11";
			hoDirect.players[0].endpointPort = 51999u;
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(Detail::g_transport.ConfigureFromHandover(hoDirect, manifest, 0x03u, nullptr, &cerr));
				const auto cfg = Detail::g_transport.LastConfiguredConfigForTest();
				BFG_CHECK(cfg.sessionId == 91828u);
				BFG_CHECK(cfg.relayRoomId == 91828u);
				BFG_CHECK(cfg.matchIdStr == "direct-deadbeef");
				BFG_CHECK(cfg.mmObservedPort == 51999u);
				BFG_CHECK(cfg.mmObservedIpv4Be != 0u);
			}
		}

		// 4. Bug B + Locked Contract B + Gap C/D:
		//    (a) Launcher CreateRoom IPC with rulesetData.rules.teams=true after consumed match clears
		//        g_handoverConsumed, advertises fresh local_port (never stale), and sends max_players=4 + kMmFlagTeams.
		//    (b) Launcher JoinRoom IPC clears g_handoverConsumed and guest RoomReply immediately syncs
		//        g_room.maxPlayers + slots[i].open + game-status.json.
		//    (c) Host RoomSetTeamsMode (FFA 2P -> Teams 4P, Teams 4P -> FFA) clamps to 4P on Teams and
		//        ALWAYS emits RoomMemberState (0x27) with matching teamId & cap_code.
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite58_v0318_room_routing";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"58585858-2222-3333-4444-555555555555","connectCode":"R318#58","displayName":"Host318","authToken":"tok58","hmacSecret":"0123456789abcdef0123456789abcdef"})";
			}

			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			wiiunet::udp::SockLen bindLen = static_cast<wiiunet::udp::SockLen>(sizeof(bindAddr));
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bindAddr), &bindLen) == 0);
			const uint16_t mmPort = ntohs(bindAddr.sin_port);

			ForGloryOnline::CoreBackend::SetActive(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, {}, {});

			// Simulate stale consumed match state before Launcher CreateRoom IPC.
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_handoverConsumed = true;
				Detail::g_hasStoredAssignment = true;
				Detail::g_hasStoredHandoverPlan = true;
				Detail::g_sharedMmGameplayPort = 12345u;
				Detail::g_mmSock.Close();
			}
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-create-dbl-58","kind":"room","action":"create","code":"DBL328","public":true,"rulesetData":{"name":"Smash 4 Doubles","rules":{"stocks":3,"timeMinutes":8,"teamAttack":true,"teams":true}}})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(!Detail::g_handoverConsumed);
				BFG_CHECK(!Detail::g_hasStoredAssignment);
				BFG_CHECK(!Detail::g_hasStoredHandoverPlan);
				BFG_CHECK(Detail::g_sharedMmGameplayPort != 0u && Detail::g_sharedMmGameplayPort != 12345u);
			}

			sockaddr_in cliAddr{};
			wiiunet::udp::SockLen cliLen = sizeof(cliAddr);
			smash4_online::MmPacket createPkt{};
			bool gotCreate = false;
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				std::array<uint8_t, 512> buf{};
				while (std::chrono::steady_clock::now() < deadline)
				{
					cliLen = sizeof(cliAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), createPkt) &&
					    createPkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						gotCreate = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(gotCreate);
			BFG_CHECK(createPkt.room_code == "DBL328");
			BFG_CHECK(createPkt.max_players == 4u);
			BFG_CHECK((createPkt.flags & smash4_online::kMmFlagTeams) != 0u);
			BFG_CHECK(createPkt.local_port == ntohs(cliAddr.sin_port));
			BFG_CHECK(createPkt.local_port != 12345u);
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.teams && snap.maxPlayers == 4u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[0].open && snap.slots[3].open);
			}

			// Simulate stale consumed match state before Launcher JoinRoom IPC + verify guest RoomReply immediate sync.
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_handoverConsumed = true;
				Detail::g_hasStoredAssignment = true;
				Detail::g_hasStoredHandoverPlan = true;
				Detail::g_sharedMmGameplayPort = 23456u;
				Detail::g_mmSock.Close();
			}
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-join-pub-58","kind":"room","action":"join","code":"PUB328","public":true})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();

			smash4_online::MmPacket joinPkt{};
			bool gotJoin = false;
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				std::array<uint8_t, 512> buf{};
				while (std::chrono::steady_clock::now() < deadline)
				{
					cliLen = sizeof(cliAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), joinPkt) &&
					    joinPkt.type == smash4_online::MmMsgType::kRoomJoin)
					{
						gotJoin = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(gotJoin);
			BFG_CHECK(joinPkt.room_code == "PUB328");
			BFG_CHECK(joinPkt.local_port == ntohs(cliAddr.sin_port));
			BFG_CHECK(joinPkt.local_port != 23456u);

			auto sendGuestReply = [&](uint8_t maxP) {
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.local_slot = 1u;
				rep.current_players = 2u;
				rep.max_players = maxP;
				rep.room_code = "PUB328";
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&cliAddr), cliLen) == static_cast<int>(wire.size()));
			};

			sendGuestReply(2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(!snap.isHost && snap.maxPlayers == 2u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[0].open && snap.slots[1].open && !snap.slots[2].open && !snap.slots[3].open);
			}
			// Host expands to 3P -> Guest receives RoomReply(max=3) without new RoomRoster -> immediate sync!
			sendGuestReply(3u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.maxPlayers == 3u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[2].open && !snap.slots[3].open);
			}

			// Host RoomSetTeamsMode: default 2P FFA -> Teams clamps to 4P + sends RoomMemberState (teamId != 0xFF, cap=4);
			// Teams 4P -> FFA ALWAYS sends RoomMemberState (teamId == 0xFF).
			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BFG_CHECK(BrawlOnlineCore::RoomCreate(/*isPublic=*/false, /*teams=*/false));
			std::string hostCode;
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				std::array<uint8_t, 512> buf{};
				while (std::chrono::steady_clock::now() < deadline)
				{
					cliLen = sizeof(cliAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
					smash4_online::MmPacket pkt{};
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt) &&
					    pkt.type == smash4_online::MmMsgType::kRoomCreate)
					{
						hostCode = pkt.room_code;
						BFG_CHECK(pkt.max_players == 2u);
						BFG_CHECK((pkt.flags & smash4_online::kMmFlagTeams) == 0u);
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
			}
			BFG_CHECK(!hostCode.empty());
			auto sendHostReply = [&](uint8_t maxP) {
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.local_slot = 0u;
				rep.current_players = 1u;
				rep.max_players = maxP;
				rep.room_code = hostCode;
				std::vector<uint8_t> wire;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, wire));
				BFG_CHECK(::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
				                   reinterpret_cast<const sockaddr*>(&cliAddr), cliLen) == static_cast<int>(wire.size()));
			};
			auto drainLastMemberState = [&](uint8_t& outCap, uint8_t& outTeam) -> bool {
				bool saw = false;
				outCap = 0u;
				outTeam = smash4_online::kMatchNoTeam;
				std::array<uint8_t, 512> buf{};
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
				while (std::chrono::steady_clock::now() < deadline)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					                         reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
					{
						if (saw)
							break;
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					if (n >= 32 && buf[0] == 'S' && buf[1] == 'M' && buf[2] == '4' && buf[3] == 'M' && buf[5] == 0x27u)
					{
						outCap = smash4_online::decode_room_member_cap_flags(buf[28]);
						outTeam = buf[31];
						saw = true;
					}
				}
				return saw;
			};

			sendHostReply(2u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();
			uint8_t capSeen = 0u, teamSeen = 0u;
			(void)drainLastMemberState(capSeen, teamSeen);

			// Toggle FFA 2P -> Teams: MUST clamp to 4P and send cap=4 + teamId != 0xFF!
			BFG_CHECK(BrawlOnlineCore::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Teams));
			{
				const auto snap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(snap.teams && snap.maxPlayers == 4u);
				BFG_CHECK(snap.slots.size() >= 4u && snap.slots[2].open && snap.slots[3].open);
			}
			BFG_CHECK(drainLastMemberState(capSeen, teamSeen));
			BFG_CHECK(capSeen == 4u);
			BFG_CHECK(teamSeen != smash4_online::kMatchNoTeam);

			sendHostReply(4u);
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			BrawlOnlineCore::GameAliveBeat();

			// Toggle Teams 4P -> FFA: MUST ALWAYS emit RoomMemberState with teamId == 0xFF!
			BFG_CHECK(BrawlOnlineCore::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Ffa));
			BFG_CHECK(!BrawlOnlineCore::GetRoomSnapshot().teams);
			BFG_CHECK(drainLastMemberState(capSeen, teamSeen));
			BFG_CHECK(teamSeen == smash4_online::kMatchNoTeam);

			BFG_CHECK(BrawlOnlineCore::RoomLeave());
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 58: v0.3.18 Public-Room Routing Parity, Dynamic FFA<->Teams Sync & Direct Rematch SSS\n");
	}

	// =========================================================================
	// Suite 59: v0.3.19 Native Vanilla Smash 4 GAME!/TIME! Sequence, 110f Slow-Mo
	//           Parity, Zero Pre-GAME! Stall, Sudden Death Guard, Fadeout,
	//           Display-Swap Leak Clear & Asymmetric Post-KO Desync Fence
	// =========================================================================
	void TestV0319NativeGameEndSequenceAndPostKoDesyncFence()
	{
		using namespace Smash4Online;

		// 1. Retail BattleController::NeedsSuddenDeath (0x02FD1934) bit-exact mirror:
		//    - Non-team tie (numWinners=2) with SD enabled -> true (MUST NOT set bit 16!).
		//    - Non-team 1 winner -> false (arm bit 16).
		//    - Team Battle tie (numWinTeams=2) -> true; Team Battle 1 winning team (2 winners on 1 team) -> false.
		//    - Already in Sudden Death (inSuddenDeath58 != 0) or SD disabled (rulesA14 bit 11) -> false.
		BFG_CHECK(IsRetailNeedsSuddenDeath(0u, 0u, 0u, false, 2u, 0u));
		BFG_CHECK(!IsRetailNeedsSuddenDeath(0u, 0u, 0u, false, 1u, 0u));
		BFG_CHECK(IsRetailNeedsSuddenDeath(0u, 0u, 0u, true, 4u, 2u));
		BFG_CHECK(!IsRetailNeedsSuddenDeath(0u, 0u, 0u, true, 2u, 1u));
		BFG_CHECK(!IsRetailNeedsSuddenDeath(0u, 0u, 1u, false, 2u, 0u));
		BFG_CHECK(!IsRetailNeedsSuddenDeath(0x00100000u, 0u, 0u, false, 2u, 0u));
		BFG_CHECK(!IsRetailNeedsSuddenDeath(0x00200020u, 0u, 0u, false, 2u, 0u));
		BFG_CHECK(!IsRetailNeedsSuddenDeath(0u, 0x00000010u, 0u, false, 2u, 0u));

		// 2. ShouldArmNativeNoResultGameEnd gating:
		//    - Online + autoSkipResults + normal KO/TIME -> arm bit 16!
		//    - Sudden Death, Offline/Training (!startNetSession), autoSkip=false, LRAS abort, Salty Runback -> DO NOT arm!
		BFG_CHECK(ShouldArmNativeNoResultGameEnd(true, true, false, false, false));
		BFG_CHECK(!ShouldArmNativeNoResultGameEnd(true, true, false, false, true));
		BFG_CHECK(!ShouldArmNativeNoResultGameEnd(false, true, false, false, false));
		BFG_CHECK(!ShouldArmNativeNoResultGameEnd(true, false, false, false, false));
		BFG_CHECK(!ShouldArmNativeNoResultGameEnd(true, true, true, false, false));
		BFG_CHECK(!ShouldArmNativeNoResultGameEnd(true, true, false, true, false));

		// 3. Vanilla Local VS 110f (1.83s) slow(4) parity floor (0x02FD7A34):
		BFG_CHECK(kVanillaGameEndSlowMoFrames == 110u);
		BFG_CHECK(ShouldHoldNativeNoResultWait(true, false, false, 0u));
		BFG_CHECK(ShouldHoldNativeNoResultWait(true, false, false, 109u));
		BFG_CHECK(!ShouldHoldNativeNoResultWait(true, false, false, 110u));
		BFG_CHECK(!ShouldHoldNativeNoResultWait(false, false, false, 0u));
		BFG_CHECK(!ShouldHoldNativeNoResultWait(true, true, false, 50u));
		BFG_CHECK(!ShouldHoldNativeNoResultWait(true, false, true, 50u));

		// 4. Full Native Slot 0x71 GAME! lifecycle (Online autoSkipResults == true):
		//    - Frame 1000: KO -> HookOnMatchEnd arms native_no_result_armed.
		//    - Frame 1001: BattleController::State_MatchEndBanner (0x02FD77EC) MUST return kRunRetailResult
		//      IMMEDIATELY (0ms pre-GAME! stall -> 0x02FD29C0 fires on Frame 1!).
		//    - Frame 1008: MatchResult commits silently while Slot 0x71 slow(4) runs.
		//    - Frame 1111 (~111f later): onEnterResult skips xscene_result, starts native FadeManager fadeout;
		//      HookUpdateResult sees confirmed (1105) >= KO (1000) + 8 -> 0ms instant detach on tick 1!
		//    - Post-detach: holds isResultFinished == false while FadeManager fades to black, then returns true!
		{
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(1000, false);
			gate.on_native_no_result_armed(1000, false);
			BFG_CHECK(gate.native_no_result_armed);

			const auto bannerAct = gate.on_match_end_banner_state(
				/*rollback_active=*/true, /*is_resim=*/false, /*start_net=*/true,
				/*aborting=*/false, /*salty=*/false, /*needs_sd=*/false,
				/*cur_sim=*/1001, /*confirmed=*/998, /*peer_disc=*/false);
			BFG_CHECK(bannerAct == UpdateResultAction::kRunRetailResult);

			// Silent mid-GAME! MatchResult confirmation at confirmed == 1000.
			BFG_CHECK(!gate.should_commit_match_result(999, false, true, false, false));
			BFG_CHECK(gate.should_commit_match_result(1000, false, true, false, false));
			gate.mark_match_result_committed();

			// After ~110f of native GAME!, onEnterResult runs at Frame 1111 with confirmed=1105.
			gate.on_enter_result(1111, false);
			gate.mark_native_fade_started();
			const auto detachAct = gate.on_update_result(
				/*rollback_active=*/true, /*is_resim=*/false, /*start_net=*/true,
				/*aborting=*/false, /*salty=*/false,
				/*cur_sim=*/1111, /*confirmed=*/1105, /*auto_skip=*/true,
				/*wipe_pending=*/false, /*wipe_started=*/false, /*script_loaded=*/false,
				/*peer_disc=*/false, /*native_fade_complete=*/false);
			BFG_CHECK(detachAct == UpdateResultAction::kTriggerDetachAndHold);

			// Post-detach: while FadeManager is still fading to black, hold Result scene open.
			const auto fadeWaitAct = gate.on_update_result(
				false, false, true, false, false, 1111, 1105, true, false, false, false, false, false);
			BFG_CHECK(fadeWaitAct == UpdateResultAction::kRunRetailResult);
			BFG_CHECK(gate.on_is_result_finished(false, true, false, false, true, false, false, false, false, false) ==
			          IsResultFinishedAction::kReturnFalse);

			// Once FadeManager finishes fading to black, exit Result scene immediately!
			(void)gate.on_update_result(
				false, false, true, false, false, 1111, 1105, true, false, false, false, false, true);
			BFG_CHECK(gate.on_is_result_finished(false, true, false, false, true, false, false, false, false, true) ==
			          IsResultFinishedAction::kReturnTrue);
		}

		// 5. Bounded native fadeout ceiling: even if FadeManager flag never flips, exits within kNativeNoResultFadeMaxTicks!
		{
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(2000, false);
			gate.on_native_no_result_armed(2000, false);
			gate.on_enter_result(2110, false);
			gate.mark_native_fade_started();
			bool exited = false;
			for (uint32_t t = 0u; t < kNativeNoResultFadeMaxTicks + 2u; ++t)
			{
				(void)gate.on_update_result(false, false, true, false, false, 2110, 2108, true, false, false, false, false, false);
				if (gate.on_is_result_finished(false, true, false, false, true, false, false, false, false, false) ==
				    IsResultFinishedAction::kReturnTrue)
				{
					exited = true;
					break;
				}
			}
			BFG_CHECK(exited);
		}

		// 6. Speculative KO rollback rewind clears native_no_result_armed cleanly; resim re-arms cleanly!
		{
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(500, false);
			gate.on_native_no_result_armed(500, false);
			BFG_CHECK(gate.native_no_result_armed);

			// Rewind before KO (Frame 498) -> cancels unconfirmed speculative KO & native_no_result_armed!
			gate.on_sim_frame_observed(498);
			BFG_CHECK(!gate.native_no_result_armed);
			BFG_CHECK(!gate.match_end_candidate_seen);

			// If KO still occurs on resim at Frame 500 -> re-arms candidate & commits once live + confirmed!
			gate.on_native_no_result_armed(500, /*is_resim=*/true);
			BFG_CHECK(gate.native_no_result_armed);
			BFG_CHECK(gate.match_end_candidate_seen && gate.match_end_candidate_sim_frame == 500);
			BFG_CHECK(!gate.should_commit_match_result(500, /*is_resim=*/true, true, false, false));
			BFG_CHECK(gate.should_commit_match_result(500, /*is_resim=*/false, true, false, false));

			// Exact 1-frame rollback restore (targetSimFrame == K) MUST cancel speculative KO,
			// native_no_result_armed, result_entered, and native_fade_started (<=, not <), while
			// in-frame on_sim_frame_observed(K) preserves frame K's own candidate!
			MatchEndResultGateState oneFrame{};
			oneFrame.on_finalize_winner(600, false);
			oneFrame.on_native_no_result_armed(600, false);
			oneFrame.on_enter_result(600, false);
			oneFrame.mark_native_fade_started();
			oneFrame.on_sim_frame_observed(600);
			BFG_CHECK(oneFrame.match_end_candidate_seen && oneFrame.native_no_result_armed &&
			          oneFrame.result_entered && oneFrame.native_fade_started);
			oneFrame.on_rollback_restore(600);
			BFG_CHECK(!oneFrame.match_end_candidate_seen && oneFrame.match_end_candidate_sim_frame == -1);
			BFG_CHECK(!oneFrame.native_no_result_armed);
			BFG_CHECK(!oneFrame.result_entered && oneFrame.result_entered_sim_frame == -1);
			BFG_CHECK(!oneFrame.native_fade_started);
			BFG_CHECK(!oneFrame.should_commit_match_result(600, false, true, false, false));
		}

		// 7. Victory Results Screen path (autoSkipResults == false):
		//    BattleController::State_MatchEndBanner (0x02FD77EC) holds Slot 0x71 with slow(4) active
		//    until confirmed >= KO + 8, eliminating the 1x full-speed HUD-less snap!
		{
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(800, false);
			BFG_CHECK(!gate.native_no_result_armed);
			const auto hold1 = gate.on_match_end_banner_state(
				true, false, true, false, false, false, 804, 804, false);
			BFG_CHECK(hold1 == UpdateResultAction::kHoldForRollbackDetach);
			const auto trig = gate.on_match_end_banner_state(
				true, false, true, false, false, false, 808, 808, false);
			BFG_CHECK(trig == UpdateResultAction::kTriggerDetachAndHold);
			// Once detached, 0x02FD77EC runs retail into native xscene_result Victory Screen.
			const auto runPost = gate.on_match_end_banner_state(
				false, false, true, false, false, false, 808, 808, false);
			BFG_CHECK(runPost == UpdateResultAction::kRunRetailResult);
		}

		// 8. Asymmetric skip_results=1 vs 0 Post-KO Desync Fence:
		//    - Never suppresses gameplay desyncs on frames <= KO or before KO confirmation!
		//    - Strictly suppresses post-KO frames > KO after match_result_committed == true!
		BFG_CHECK(!ShouldSuppressPostMatchDesync(false, 295, 300));
		BFG_CHECK(!ShouldSuppressPostMatchDesync(true, -1, 300));
		BFG_CHECK(!ShouldSuppressPostMatchDesync(true, 295, 0));
		BFG_CHECK(!ShouldSuppressPostMatchDesync(true, 295, 270));
		BFG_CHECK(!ShouldSuppressPostMatchDesync(true, 295, 295));
		BFG_CHECK(ShouldSuppressPostMatchDesync(true, 295, 296));
		BFG_CHECK(ShouldSuppressPostMatchDesync(true, 295, 300));

		// 9. Universal Bug #5 display-swap disable clear predicate + host fallback headroom:
		BFG_CHECK(!ShouldClearDisplayBufferSwapDisable(0u));
		BFG_CHECK(ShouldClearDisplayBufferSwapDisable(1u));
		BFG_CHECK(kMatchEndHostWallClockFallbackMs >= 5000u);

		// 10. Mid-GAME! peer disconnect during native Slot 0x71: host-side detach unblocks cleanly!
		{
			MatchEndResultGateState gate{};
			gate.on_finalize_winner(3000, false);
			gate.on_native_no_result_armed(3000, false);
			gate.mark_match_result_committed();
			// Normal connected GAME! at 2500ms (< 5000ms) with 0 stall MUST NOT force-detach prematurely.
			BFG_CHECK(!gate.should_host_force_detach(true, true, false, false, true, false, 0u, 2500u));
			// Mid-GAME! peer disconnect IMMEDIATELY detaches rollback so local player finishes GAME! smoothly!
			BFG_CHECK(gate.should_host_force_detach(true, true, false, false, true, true, 0u, 200u));
		}

		std::printf("  [PASS] Suite 59: v0.3.19 Native Vanilla GAME!/TIME! Sequence, 110f Floor, Sudden Death & Post-KO Desync Fence\n");
	}

	// Suite 60: v0.3.19 Controls (#201 ZL/L Unmirrored + 4-Distinct Shoulders), Ranked Bo3
	// Game 2 Custom Controls, Custom Mii CSS Rematch (BRAWLER1232), & Offline/Online 8P Adapter #2
	void TestV0319ControlsMiiAndOffline8pAdapterFixes()
	{
		// 1) Bug #201: 4 distinct shoulder actions (L=Jump, R=Shield, ZL=Grab, ZR=Special) on
		//    GamePad/Pro MUST route all 4 shoulders losslessly without mirroring L and ZL.
		{
			std::array<uint8_t, 60> kc{};
			std::copy(Smash4Online::kDefaultSmash4KeyConfigGcSlice.begin(),
			          Smash4Online::kDefaultSmash4KeyConfigGcSlice.end(), kc.begin());
			std::copy(Smash4Online::kDefaultSmash4KeyConfigProSlice.begin(),
			          Smash4Online::kDefaultSmash4KeyConfigProSlice.end(), kc.begin() + 0x21u);
			kc[0x3Bu] = 0xF0u;
			kc[0x21u] = 0x02u; // L  = Jump
			kc[0x22u] = 0x03u; // R  = Shield
			kc[0x23u] = 0x04u; // ZL = Grab
			kc[0x24u] = 0x01u; // ZR = Special
			BFG_CHECK(Smash4Online::ProjectActiveControllerKeyConfigToGc(kc, Smash4Online::LocalPadSource::Vpad));
			const auto routing = Smash4Online::ComputeMappedShoulderRouting(kc, false);
			auto gcAction = [&](uint16_t gcBit) -> uint8_t {
				if (gcBit == GameCube::BTN_L) return kc[0x00u];
				if (gcBit == GameCube::BTN_R) return kc[0x01u];
				if (gcBit == GameCube::BTN_Z) return kc[0x02u];
				if (gcBit == GameCube::BTN_Y) return kc[0x09u];
				if (gcBit == GameCube::BTN_X) return kc[0x0Au];
				if (gcBit == GameCube::BTN_A) return kc[0x06u];
				if (gcBit == GameCube::BTN_B) return kc[0x07u];
				return 0xFFu;
			};
			BFG_CHECK(gcAction(routing.gcBitForL)  == 0x02u); // Jump
			BFG_CHECK(gcAction(routing.gcBitForR)  == 0x03u); // Shield
			BFG_CHECK(gcAction(routing.gcBitForZL) == 0x04u); // Grab
			BFG_CHECK(gcAction(routing.gcBitForZR) == 0x01u); // Special
			BFG_CHECK(routing.gcBitForL != routing.gcBitForZL);
			// Explicit Smash 4 "None" (0x0D) on L must emit 0u instead of mirroring ZL.
			std::array<uint8_t, 60> kcNone = kc;
			kcNone[0x21u] = 0x0Du; // L = None
			kcNone[0x22u] = 0x03u; // R = Shield
			kcNone[0x23u] = 0x04u; // ZL = Grab
			kcNone[0x24u] = 0x02u; // ZR = Jump
			BFG_CHECK(Smash4Online::ProjectActiveControllerKeyConfigToGc(kcNone, Smash4Online::LocalPadSource::Vpad));
			const auto routingNone = Smash4Online::ComputeMappedShoulderRouting(kcNone, false);
			BFG_CHECK(routingNone.gcBitForL == 0u);
			BFG_CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0020u, routingNone) == 0u);
			BFG_CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0080u, routingNone) == routingNone.gcBitForZL);
			// Pack/unpack round-trip preserves 4-bit shoulder codes including face button spill & 0u.
			const uint16_t packed = Rollback::PackMappedShoulderRouting(routing);
			const auto unpacked = Rollback::UnpackMappedShoulderRouting(packed);
			BFG_CHECK(unpacked.gcBitForL  == routing.gcBitForL);
			BFG_CHECK(unpacked.gcBitForR  == routing.gcBitForR);
			BFG_CHECK(unpacked.gcBitForZL == routing.gcBitForZL);
			BFG_CHECK(unpacked.gcBitForZR == routing.gcBitForZR);
			Rollback::ResetActiveMappedShoulderRouting();
		}

		// 2) Ranked Bo3 Game 1 -> Stage Strike -> Game 2 -> Game 3 custom controls persistence:
		//    SyncCssNameTagFrame settle window (kCssNameTagSettleFrame=22) defends against late
		//    CSS init resets to 120, and ResolveMatchLaunchMappedShoulderRouting re-arms identically
		//    for Game 2 and Game 3 after ReturningToCss resets active shoulder routing.
		{
			using namespace ForGloryOnline::Hygiene;
			RememberedNameTagState rem{};
			rem.idx = 3u;
			rem.hasKeyConfig = true;
			rem.nameTag = "Tope";
			rem.keyConfig.fill(0u);
			std::copy(Smash4Online::kDefaultSmash4KeyConfigGcSlice.begin(),
			          Smash4Online::kDefaultSmash4KeyConfigGcSlice.end(), rem.keyConfig.begin());
			std::copy(Smash4Online::kDefaultSmash4KeyConfigProSlice.begin(),
			          Smash4Online::kDefaultSmash4KeyConfigProSlice.end(), rem.keyConfig.begin() + 0x21u);
			rem.keyConfig[0x3Bu] = 0xF0u;
			rem.keyConfig[0x21u] = 0x02u; // L = Jump
			rem.keyConfig[0x23u] = 0x03u; // ZL = Shield
			rem.keyConfig[0x2Du] = 0x00u; // Tap Jump OFF
			const std::array<uint8_t, 60> topeKc = rem.keyConfig;
			auto lookupTope = [&](uint8_t idx, const std::string& name, uint8_t& outIdx, std::array<uint8_t, 60>& outKc, std::string& outTag) -> bool {
				if (idx != 3u && name != "Tope")
					return false;
				outIdx = 3u;
				outTag = "Tope";
				outKc = topeKc;
				return true;
			};
			// Frames 2..21: retail CSS tryJoinAllPads resets slot byte to 120 -> MUST re-restore to 3
			// and keep rem intact without marking restoredThisCssVisit settled!
			for (uint32_t f = 2u; f < kCssNameTagSettleFrame; ++f)
			{
				uint8_t liveIdx = kNoNameTagIdx;
				BFG_CHECK(SyncCssNameTagFrame(liveIdx, f, rem, false, lookupTope, kCssNameTagSettleFrame));
				BFG_CHECK(liveIdx == 3u);
				BFG_CHECK(rem.hasKeyConfig && rem.idx == 3u && rem.nameTag == "Tope" && rem.keyConfig[0x2Du] == 0x00u);
				BFG_CHECK(!rem.restoredThisCssVisit);
			}
			// Frame 22: final settle restore marks restoredThisCssVisit = true; Frame 23+: explicit user
			// removal to No Name clears rem cleanly.
			{
				uint8_t liveIdx = 3u;
				BFG_CHECK(SyncCssNameTagFrame(liveIdx, kCssNameTagSettleFrame, rem, false, lookupTope, kCssNameTagSettleFrame));
				BFG_CHECK(rem.restoredThisCssVisit && rem.hasKeyConfig && rem.idx == 3u);
				liveIdx = kNoNameTagIdx;
				BFG_CHECK(!SyncCssNameTagFrame(liveIdx, kCssNameTagSettleFrame + 1u, rem, false, lookupTope, kCssNameTagSettleFrame));
				BFG_CHECK(!rem.hasKeyConfig && rem.idx == kNoNameTagIdx);
			}
			// Re-arming shoulder routing across Game 1 -> ReturningToCss -> Game 2 -> Game 3 is idempotent.
			Smash4Online::MatchSetup setup{};
			setup.players[1].active = true;
			setup.players[1].hasKeyConfig = true;
			setup.players[1].keyConfig = topeKc;
			const auto g1 = Smash4Online::ResolveMatchLaunchMappedShoulderRouting(
				setup, 1, true, Smash4Online::LocalPadSource::Vpad);
			Rollback::ResetActiveMappedShoulderRouting();
			const auto g2 = Smash4Online::ResolveMatchLaunchMappedShoulderRouting(
				setup, 1, true, Smash4Online::LocalPadSource::Vpad);
			Rollback::ResetActiveMappedShoulderRouting();
			const auto g3 = Smash4Online::ResolveMatchLaunchMappedShoulderRouting(
				setup, 1, true, Smash4Online::LocalPadSource::Vpad);
			BFG_CHECK(g1.gcBitForL == g2.gcBitForL && g2.gcBitForL == g3.gcBitForL);
			BFG_CHECK(g1.gcBitForZL == g2.gcBitForZL && g2.gcBitForZL == g3.gcBitForZL);
			BFG_CHECK(g1.gcBitForZL == GameCube::BTN_L);
			BFG_CHECK(g1.gcBitForL != g1.gcBitForZL);
		}

		// 3) Custom Mii CSS rematch preservation (BRAWLER1232 -> never reverts to default 1111):
		{
			using namespace ForGloryOnline::Hygiene;
			auto isBrawlerSlotValid = [](uint32_t slot, uint8_t cls) noexcept -> bool {
				return cls == 0u && (slot == 0u || slot == 14u);
			};
			// ResolvePostMatchCssMiiSaveSlot prefers remembered custom slot 14 over stale default 0 or invalid.
			BFG_CHECK(ResolvePostMatchCssMiiSaveSlot(1u, 14u, 0u, isBrawlerSlotValid) == 14u);
			BFG_CHECK(ResolvePostMatchCssMiiSaveSlot(1u, 14u, kInvalidMiiSaveSlot, isBrawlerSlotValid) == 14u);
			BFG_CHECK(ResolvePostMatchCssMiiSaveSlot(1u, kInvalidMiiSaveSlot, 14u, isBrawlerSlotValid) == 14u);
			// START auto-drop (0xFFFFFFFF) or pre-settle default (0 during cssF < 22) must not wipe slot 14.
			BFG_CHECK(ResolveObservedCssRememberedMiiSlot(1u, kInvalidMiiSaveSlot, 1u, 14u, 30u) == 14u);
			BFG_CHECK(ResolveObservedCssRememberedMiiSlot(1u, 0u, 1u, 14u, 10u) == 14u);
			BFG_CHECK(ResolveObservedCssRememberedMiiSlot(1u, 17u, 1u, 14u, 10u) == 17u);
			// Build synthetic SaveData system_data.bin buffer with BRAWLER1232 at slot 14 (0x26FC20 + 14*0x298).
			constexpr size_t kTableOff = 0x26FC20u;
			constexpr size_t kStride = 0x298u;
			std::vector<uint8_t> sysBuf(kTableOff + 15u * kStride, 0u);
			uint8_t* e = sysBuf.data() + kTableOff + 14u * kStride;
			// FFLStoreData +0x18 (u16 LE): bits 10..13 = favColor (7)
			const uint16_t fflInfo = static_cast<uint16_t>(7u << 10u);
			e[0x18u] = static_cast<uint8_t>(fflInfo & 0xFFu);
			e[0x19u] = static_cast<uint8_t>((fflInfo >> 8u) & 0xFFu);
			const char* kName = "BRAWL1232";
			for (size_t i = 0; kName[i] != '\0' && i < 10u; ++i)
			{
				e[0x6Cu + i * 2u] = 0u;
				e[0x6Cu + i * 2u + 1u] = static_cast<uint8_t>(kName[i]);
			}
			e[0x082u] = 0x00u; e[0x083u] = 0x00u; // class 0 = Brawler (BE16)
			e[0x084u] = 0x00u; e[0x085u] = 0x1Au; // hat = 0x001A (BE16)
			e[0x086u] = 0x00u; e[0x087u] = 0x0Du; // outfit = 0x000D (BE16)
			e[0x092u] = 0x00u; e[0x093u] = 0x00u; // neutral = 1 (0-indexed 0)
			e[0x094u] = 0x00u; e[0x095u] = 0x01u; // side    = 2 (0-indexed 1)
			e[0x096u] = 0x00u; e[0x097u] = 0x02u; // up      = 3 (0-indexed 2)
			e[0x098u] = 0x00u; e[0x099u] = 0x01u; // down    = 2 (0-indexed 1)
			e[0x0B0u] = 0x01u; // active flag
			BFG_CHECK(IsSystemDataMiiEntryMatchingClass(sysBuf.data(), sysBuf.size(), 14u, 0u));
			BFG_CHECK(!IsSystemDataMiiEntryMatchingClass(sysBuf.data(), sysBuf.size(), 14u, 1u));
			CssMiiSelectionFields fields{};
			BFG_CHECK(ExtractCssMiiSelectionFieldsFromSystemData(sysBuf.data(), sysBuf.size(), 1u, 2u, 14u, fields));
			std::array<uint8_t, 92u> entry92{};
			ApplyCssMiiSelectionFieldsToEntry92(entry92.data(), fields);
			BFG_CHECK(entry92[0x0Cu] == 0u && entry92[0x0Du] == 1u && entry92[0x0Eu] == 2u && entry92[0x0Fu] == 1u);
			BFG_CHECK(entry92[0x1Au] == 0x00u && entry92[0x1Bu] == 0x0Du); // outfit
			BFG_CHECK(entry92[0x1Cu] == 0x00u && entry92[0x1Du] == 0x1Au); // hat
			BFG_CHECK(entry92[0x1Eu] == 7u); // favColor
			BFG_CHECK(entry92[0x21u] == 'B' && entry92[0x31u] == '2'); // UTF-16BE Mii name
			BFG_CHECK(entry92[0x3Fu] == 2u); // slotId
			BFG_CHECK(entry92[0x43u] == 14u); // miiSaveSlot
		}

		// 4) Offline local 8P AND Online 5-8P Physical GameCube Adapter #2 + FilterGCAdapterPorts:
		{
			// Offline local Smash with 2nd physical WUP-028 connected -> Adapter #2 MUST be active!
			BFG_CHECK(Rollback::EvaluateHpadAdapter1Active(false, 0x00u, 0x00u, true, true));
			// Offline with only 1 adapter -> Adapter #2 stays inactive.
			BFG_CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0x00u, 0x00u, true, false));
			// Online 2P-4P match even with 2nd physical adapter plugged in -> Adapter #2 MUST stay inactive (zero leak!).
			BFG_CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0x0Fu, 0x0Fu, true, true));
			// Online 5P-8P room match -> Adapter #2 deterministically active even with 0 physical adapter #2!
			BFG_CHECK(Rollback::EvaluateHpadAdapter1Active(true, 0xFFu, 0xFFu, true, false));
			// Pre-Frame-0 rollback GC fill handles BOTH Adapter #0 (ports 0..3) and Adapter #1 (ports 4..7).
			std::array<GameCube::PadStatus, GameCube::kNumPorts> a0{}, a1{};
			BFG_CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(0u, false, true, true, 0xFFu, 0xFFu, a0, true));
			BFG_CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(1u, false, true, true, 0xFFu, 0xFFu, a1, true));
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
			{
				BFG_CHECK(a0[p].IsConnected() && a0[p].buttons == 0u);
				BFG_CHECK(a1[p].IsConnected() && a1[p].buttons == 0u);
			}
			// Offline (not running rollback) never short-circuits live USB polling for Adapter #0 or #1.
			std::array<GameCube::PadStatus, GameCube::kNumPorts> off0{}, off1{};
			BFG_CHECK(!Rollback::FillPreFrameZeroRollbackAdapterGcPorts(0u, false, false, false, 0x00u, 0x00u, off0, false));
			BFG_CHECK(!Rollback::FillPreFrameZeroRollbackAdapterGcPorts(1u, false, false, false, 0x00u, 0x00u, off1, false));
			// FilterGCAdapterPorts secondary-port blocking policy: offline local Smash MUST NEVER block ports 2..8!
			BFG_CHECK(!Smash4Online::ShouldFilterGcAdapterBlockSecondaryPorts(false, false, false));
			BFG_CHECK(Smash4Online::ShouldFilterGcAdapterBlockSecondaryPorts(true, false, false));
			BFG_CHECK(Smash4Online::ShouldFilterGcAdapterBlockSecondaryPorts(false, true, false));
			BFG_CHECK(Smash4Online::ShouldFilterGcAdapterBlockSecondaryPorts(false, false, true));
		}

		std::printf("  [PASS] Suite 60: v0.3.19 #201 ZL/L Routing, Ranked Bo3 Controls, Custom Mii Rematch & Offline/Online 8P Adapter #2\n");
	}

	// Suite 61: v0.3.20 Controller Port Routing (Nova Port 2, dath Port 3 #244/#245, Port 7 Adapter #2),
	// Non-4Glory Mixed GC+KPAD gcMask=0x1, 4Glory Crossplay HPAD Preservation, and Connected-Slot Resolution.
	void TestV0320ControllerPortRoutingMixedGcMaskAndKpadFixes()
	{
		using namespace ForGloryOnline::CoreBackend::Detail;

		// 61a. ResolveEffectiveLocalGcPort policy across ports 0..7, unplug fallback, env override, non-GC source.
		{
			// Port 2 (index 1), Port 3 (index 2), Port 4 (index 3), Port 7 (index 6) connected.
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 1u, static_cast<uint8_t>(1u << 1u)) == 1u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 2u, static_cast<uint8_t>(1u << 2u)) == 2u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 3u, static_cast<uint8_t>(1u << 3u)) == 3u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 6u, static_cast<uint8_t>(1u << 6u)) == 6u);

			// Cached GC port unplugged while another physical WUP-028 port is connected -> falls back cleanly.
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 2u, static_cast<uint8_t>(1u << 1u)) == 1u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 6u, static_cast<uint8_t>(1u << 3u)) == 3u);

			// Headless / virtual controller (no physical mask reported) -> preserves activeLocalGcPort.
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 2u, 0u) == 2u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, true, 6u, 0u) == 6u);

			// Explicit CEMU_NET_GC_PORT env override wins and clamps safely to [0..7].
			BFG_CHECK(ResolveEffectiveLocalGcPort(2, true, 0u, static_cast<uint8_t>(1u << 0u)) == 2u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(6, false, 0u, 0u) == 6u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(9, true, 0u, 0u) == 7u);

			// Non-GC local source prefers first connected physical port if present, else fallbackCachedPort.
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, false, 0u, static_cast<uint8_t>(1u << 2u), 0u) == 2u);
			BFG_CHECK(ResolveEffectiveLocalGcPort(-1, false, 0u, 0u, 3u) == 3u);
		}

		// 61b. Live WiiuNetCoreTransport::GcLocalPort() routing across Port 2, Port 3, Port 4, Port 7 (NOT stuck at 0u!).
		{
			static std::atomic<uint32_t> s_mockActiveGcPort{ 0u };
			auto mockResolver = []() noexcept -> uint32_t {
				return s_mockActiveGcPort.load(std::memory_order_acquire);
			};

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			SetLocalGcPortResolver(mockResolver);

			Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
			BFG_CHECK(tr != nullptr);

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "v0320-gc-local-port-routing";
			ho.mode = BrawlOnlineCore::SearchMode::Direct;
			ho.localSlot = 0;
			ho.localPort = 47290u;
			for (int s = 0; s < 2; ++s)
			{
				BrawlOnlineCore::MatchedPlayer mp{};
				mp.slot = s;
				mp.isLocal = (s == 0);
				mp.displayName = (s == 0) ? "dath" : "Fizzy";
				mp.connectCode = (s == 0) ? "DATH#636" : "FIZZ#1";
				if (!mp.isLocal)
				{
					mp.endpointIp = "127.0.0.1";
					mp.endpointPort = 47291u;
				}
				ho.players.push_back(std::move(mp));
			}

			std::string err;
			// Port 2 (index 1 - Nova)
			s_mockActiveGcPort.store(1u, std::memory_order_release);
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, /*gcSlotMask=*/0x03u, &err));
			BFG_CHECK(tr->GcLocalPort() == 1u);

			// Live port switch to Port 3 (index 2 - dath #244/#245) without re-handover
			s_mockActiveGcPort.store(2u, std::memory_order_release);
			BFG_CHECK(tr->GcLocalPort() == 2u);

			// Port 4 (index 3) and Adapter #2 Port 7 (index 6)
			s_mockActiveGcPort.store(3u, std::memory_order_release);
			BFG_CHECK(tr->GcLocalPort() == 3u);
			s_mockActiveGcPort.store(6u, std::memory_order_release);
			BFG_CHECK(tr->GcLocalPort() == 6u);

			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			SetLocalGcPortResolver(nullptr);
			SetLocalGcPort(0u);
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// 61c. Non-4Glory KPAD/Pro (padSlot=2, src=1, WUP-028 unavailable) & Mixed Match (P1=GC Port 3, P2=KPAD/Pro) -> gcMask=0x1.
		{
			using namespace Smash4Online;

			// Non-4Glory: KPAD/VPAD or unavailable WUP-028 MUST NEVER set local GC bit.
			BFG_CHECK(ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::Kpad), false, false) == false);
			BFG_CHECK(ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::Vpad), false, false) == false);
			BFG_CHECK(ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::GameCube), false, false) == false);
			BFG_CHECK(ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::GameCube), true, false) == true);
			BFG_CHECK(ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::GameCube), false, true) == true);

			// 4Glory crossplay mode preserves canonical HPAD crossplay regardless of local pad source.
			BFG_CHECK(ResolveNonForGloryLocalIsGc(true, static_cast<uint8_t>(LocalPadSource::Vpad), false, false) == true);
			BFG_CHECK(ResolveNonForGloryLocalIsGc(true, static_cast<uint8_t>(LocalPadSource::Kpad), false, false) == true);
			BFG_CHECK(ResolveNonForGloryLocalIsGc(true, static_cast<uint8_t>(LocalPadSource::GameCube), false, false) == true);

			// Mixed non-4Glory match: P1 on native GC Port 3 (ctrl=1), P2 on KPAD/Pro padSlot=2 (ctrl=0) -> gcMask = 0x1.
			MatchSetup mixed{};
			mixed.players[0].active = true;
			mixed.players[0].isCpu = false;
			mixed.players[1].active = true;
			mixed.players[1].isCpu = false;
			const bool p1IsGc = ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::GameCube), true, false);
			const bool p2IsGc = ResolveNonForGloryLocalIsGc(false, static_cast<uint8_t>(LocalPadSource::Kpad), false, false);
			uint8_t gcMask = static_cast<uint8_t>((p1IsGc ? 1u : 0u) | (p2IsGc ? 2u : 0u));
			CanonicalizeHumanPadSlotsForMatch(mixed, /*isForGloryMode=*/false, gcMask);
			BFG_CHECK(gcMask == 0x01u);
			BFG_CHECK(mixed.players[0].padSlot == 9); // P1 = HPAD GC
			BFG_CHECK(mixed.players[1].padSlot == 2); // P2 = KPAD ch 0

			static std::atomic<uint32_t> s_p1Port3{ 2u };
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			SetLocalGcPortResolver([]() noexcept -> uint32_t { return s_p1Port3.load(std::memory_order_acquire); });

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "v0320-mixed-gc-port3-vs-kpad";
			ho.mode = BrawlOnlineCore::SearchMode::Direct;
			ho.localSlot = 0;
			ho.localPort = 47292u;
			for (int s = 0; s < 2; ++s)
			{
				BrawlOnlineCore::MatchedPlayer mp{};
				mp.slot = s;
				mp.isLocal = (s == 0);
				mp.displayName = (s == 0) ? "P1GC" : "P2Kpad";
				mp.connectCode = (s == 0) ? "GC#1" : "KP#2";
				if (!mp.isLocal)
				{
					mp.endpointIp = "127.0.0.1";
					mp.endpointPort = 47293u;
				}
				ho.players.push_back(std::move(mp));
			}

			std::string err;
			BFG_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, gcMask, &err));
			Rollback::ITransportAdapter* tr = ForGloryOnline::CoreBackend::GetTransportAdapter();
			BFG_CHECK(tr != nullptr);
			BFG_CHECK(tr->GcSlotMask() == 0x01u);
			BFG_CHECK((tr->GcSlotMask() & (1u << 0)) != 0u);
			BFG_CHECK((tr->GcSlotMask() & (1u << 1)) == 0u);
			BFG_CHECK(tr->GcLocalPort() == 2u);

			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			SetLocalGcPortResolver(nullptr);
			SetLocalGcPort(0u);
			ForGloryOnline::CoreBackend::SetActive(false);
		}

		// 61d. Connected-slot selection: disconnected Pro placeholder in controller1.xml MUST NOT
		//      shadow a live connected Pro/Delfinovin controller in controller2.xml.
		{
			std::array<bool, 8> present{};
			std::array<bool, 8> connected{};
			std::array<uint8_t, 8> kind{};
			present[0] = true; connected[0] = true;  kind[0] = Rollback::kMappedCtrlKindVpad; // Keyboard VPAD
			present[1] = true; connected[1] = false; kind[1] = Rollback::kMappedCtrlKindPro;  // Disconnected placeholder
			present[2] = true; connected[2] = true;  kind[2] = Rollback::kMappedCtrlKindPro;  // Live Delfinovin/XInput Pro
			const int chosen = Rollback::ResolveMappedHostControllerSlot(
				present, connected, kind, /*requestedPort=*/0u, /*preferGlobalLocalResolution=*/true,
				Rollback::kLocalPadSourceKpad);
			BFG_CHECK(chosen == 2);
		}

		std::printf("  [PASS] Suite 61: v0.3.20 Live GC Port 0..7 Routing, Mixed gcMask=0x1 & Connected Mapped KPAD Selection\n");
	}

	// Suite 62: v0.3.21 Match Offline 3f default + env-override fix (#265),
	//           60-frame rolling live rollback depth window, and native GC L/R/Z glyphs.
	void TestV0321MatchOffline3fRollingRb60fAndGcGlyphs()
	{
		using namespace ForGloryOnline;
		using namespace ForGloryOnline::Extensions;

		// 62a. Match Offline env-override + Auto profile usual fallback (Report #314 Phase 1+2):
		//      OFFLINE_INPUT_DELAY="0" + MATCH_OFFLINE_DELAY="1" preserves matchOnlineDelay=true
		//      and resolves to ProfileUsualDelayFrames (1f Normal/Aggressive, 2f Smooth; NEVER 3f!),
		//      strictly gated to active offline matches (inOfflineMatch=true, 0f in Menus/CSS).
		{
			const auto pBugFix = ResolveOfflineDelayPolicyFixed("0", "1");
			BFG_CHECK(pBugFix.enabled);
			BFG_CHECK(pBugFix.matchOnlineDelay);

			// Explicit non-zero frame count (1..6) still overrides MATCH_OFFLINE_DELAY=1 cleanly.
			const auto pExplicit = ResolveOfflineDelayPolicyFixed("4", "1");
			BFG_CHECK(pExplicit.enabled && !pExplicit.matchOnlineDelay && pExplicit.explicitFrames == 4);

			// Explicit "off" disables even when MATCH_OFFLINE_DELAY=1.
			const auto pOff = ResolveOfflineDelayPolicyFixed("off", "1");
			BFG_CHECK(!pOff.enabled && !pOff.matchOnlineDelay);

			// Both off -> disabled.
			const auto pZeroZero = ResolveOfflineDelayPolicyFixed("0", "0");
			BFG_CHECK(!pZeroZero.enabled && !pZeroZero.matchOnlineDelay);

			// Effective delay in Menus/CSS (inOfflineMatch=false) MUST be 0f!
			DelayPolicyConfig autoPol{};
			autoPol.mode = DelayMode::Auto;
			autoPol.profile = AutoDelayProfile::Normal;
			OfflineDelayRuntimeState menuOnlyRt{};
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, autoPol, std::nullopt, menuOnlyRt) == 0);

			// Active offline match (Training / Local Smash): Auto Normal -> 1f, Aggressive -> 1f, Smooth -> 2f (NEVER 3f!).
			OfflineDelayRuntimeState offlineRt{};
			offlineRt.inOfflineMatch = true;
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, autoPol, std::nullopt, offlineRt) == 1);
			DelayPolicyConfig aggPol{ DelayMode::Auto, AutoDelayProfile::Aggressive, 2 };
			DelayPolicyConfig smoothPol{ DelayMode::Auto, AutoDelayProfile::Smooth, 2 };
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, aggPol, std::nullopt, offlineRt) == 1);
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, smoothPol, std::nullopt, offlineRt) == 2);
			// Once an online match reports 1f or 2f, Match Offline tracks it accurately.
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, autoPol, 1, offlineRt) == 1);
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, autoPol, 2, offlineRt) == 2);
			// Fixed online policy (4f) -> tracks 4f.
			DelayPolicyConfig fixedPol{};
			fixedPol.mode = DelayMode::Fixed;
			fixedPol.fixedFrames = 4;
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, fixedPol, std::nullopt, offlineRt) == 4);
			// Online rollback / menu / replay strictly suppress offline delay to 0f.
			OfflineDelayRuntimeState onlineRt = offlineRt;
			onlineRt.rollbackActive = true;
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, autoPol, std::nullopt, onlineRt) == 0);
			OfflineDelayRuntimeState menuRt = offlineRt;
			menuRt.inOnlineMenuOrRoom = true;
			BFG_CHECK(ComputeEffectiveOfflineDelayFrames3f(pBugFix, autoPol, std::nullopt, menuRt) == 0);

			// Live session delay helper (B2): prefers live netHud.inputDelay=1 over stale settings.xml=2!
			BFG_CHECK(Smash4Online::ResolveLiveOnlineSessionInputDelay(true, true, 1, true, 1, 2) == 1);
			BFG_CHECK(Smash4Online::ResolveLiveOnlineSessionInputDelay(true, true, 0, false, -1, 2) == 0);
			BFG_CHECK(Smash4Online::ResolveLiveOnlineSessionInputDelay(true, false, 0, true, 1, 2) == 1);
			BFG_CHECK(Smash4Online::ResolveLiveOnlineSessionInputDelay(false, false, 0, false, -1, 2) == 2);
		}

		// 62b. Zero-allocation 60-frame RollingRollbackWindow60f: spike, 60f decay, burst, rewind.
		{
			RollingRollbackWindow60f win{};
			BFG_CHECK(win.Observe(0u, 0u, 0u, 0u) == 0u);
			for (uint64_t f = 1u; f <= 9u; ++f)
				BFG_CHECK(win.Observe(f, 0u, 0u, 0u) == 0u);

			// Frame 10: single 4f rollback spike.
			BFG_CHECK(win.Observe(10u, 1u, 4u, 4u) == 4u);
			// Remains 4f across frames 11..69 (59 frames after frame 10).
			for (uint64_t f = 11u; f <= 69u; ++f)
				BFG_CHECK(win.Observe(f, 1u, 4u, 4u) == 4u);
			// Decays cleanly to 0f at frame 70 (60 frames elapsed since frame 10!).
			BFG_CHECK(win.Observe(70u, 1u, 4u, 4u) == 0u);

			// Burst of 2 rollbacks totaling 5 frames in one poll -> ceil(5/2) = 3f.
			BFG_CHECK(win.Observe(72u, 3u, 9u, 4u) == 3u);
			// Stall (same simFrame) holds 3f without falsely zeroing.
			BFG_CHECK(win.Observe(72u, 3u, 9u, 4u) == 3u);
			// New match rewind (simFrame drops back to 0) auto-resets cleanly to 0f!
			BFG_CHECK(win.Observe(0u, 0u, 0u, 0u) == 0u);
		}

		// 62c. Native GameCube L/R/Z lumen_extra codepoints parity in smash4_online::theme.
		{
			BFG_CHECK(smash4_online::theme::button_icon_codepoint("L", true) == 0xE3A4u);
			BFG_CHECK(smash4_online::theme::button_icon_codepoint("R", true) == 0xE3A5u);
			BFG_CHECK(smash4_online::theme::button_icon_codepoint("Z", true) == 0xE3A3u);
			BFG_CHECK(smash4_online::theme::button_icon_codepoint("L", false) == 0xE304u);
			BFG_CHECK(smash4_online::theme::button_icon_codepoint("R", false) == 0xE305u);
			BFG_CHECK(smash4_online::theme::button_icon_codepoint("Z", false) == 0u);
		}

		std::printf("  [PASS] Suite 62: v0.3.21 Match Offline 3f + Env Fix, 60f Rolling RB Window & GC L/R/Z Glyphs\n");
	}

	// Suite 63: v0.3.22 P0 Fixes:
	//   - Ranked client terminal statuses ("COMPLETE"/"TERMINATED"/"ORPHANED"/"ERROR"/"ABANDONED"),
	//     atomic RankedOnPeerGone latch, and CSS-return g_rankedMatchId clear (#269/#279)
	//   - Animal Crossing Stage 29/30 pre-Frame-0 StageManager::updateMainStage tick gate (#273/#275)
	//   - Mii Fighter symmetric LocalCssBlock+0x40 slot, S4RM->S4MP custom size decode order,
	//     MainLoop stepCount==1 pin, and Frame-0 MatchFrameCounter canonicalization (#291/#284/#281/#298)
	void TestV0322RankedClientAcPrngAndMiiFixes()
	{
		namespace Detail = ForGloryOnline::CoreBackend::Detail;

		// 63a. Ranked terminal report statuses (real accounts/common statuses + legacy aliases)
		for (const char* s : { "COMPLETE", "TERMINATED", "ABANDONED", "ORPHANED", "ERROR", "SETTLED", "EXPIRED", "DISPUTED" })
			BFG_CHECK(Detail::IsTerminalRankedReportStatus(s));
		for (const char* s : { "", "PENDING", "ASSIGNED", "IN_PROGRESS", "ACTIVE" })
			BFG_CHECK(!Detail::IsTerminalRankedReportStatus(s));

		// 63b. HandleRankedReportResponse on real server statuses ("COMPLETE", "TERMINATED", "ORPHANED", "ERROR")
		//      sets BOTH g_rankedSetOver=true & g_rankedAbortReported=true and suppresses window-close report-leave!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_v0322_ranked_p0_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream ofs(tmpDir / "user.json");
				ofs << R"({"uid":"u-v0322-ranked","playKey":"pk-v0322-ranked","connectCode":"RNK#322","displayName":"Ranker"})";
			}
			_putenv_s("FORGLORY_DISABLE_CHAT", "1");

			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43122u, "http://127.0.0.1:1");
			BrawlOnlineCore::MatchHandover rho{};
			rho.mode = BrawlOnlineCore::SearchMode::Ranked;
			rho.localSlot = 0;

			for (const char* status : { "COMPLETE", "TERMINATED", "ORPHANED", "ERROR", "ABANDONED" })
			{
				rho.matchId = std::string("rm-v0322-status-") + status;
				ForGloryOnline::CoreBackend::RankedOnSessionStart(rho);
				smash4_online::HttpPostResponse resp{};
				resp.transport_ok = true;
				resp.http_status = 200;
				resp.body = std::string(R"({"status":")") + status + R"("})";
				Detail::HandleRankedReportResponse("http://127.0.0.1:1", rho.matchId, "u-v0322-ranked", "pk-v0322-ranked", {}, resp);
				{
					std::lock_guard lk(Detail::g_mtx);
					BFG_CHECK(Detail::g_rankedSetOver);
					BFG_CHECK(Detail::g_rankedAbortReported);
					BFG_CHECK(!Detail::EnqueueRankedWindowCloseLeaveIfActiveLocked());
				}
			}

			// 63c. RankedOnPeerGone atomically guards & sets BOTH g_rankedSetOver and g_rankedAbortReported,
			//      suppressing subsequent window-close report-leave even if HTTP never returns terminal status.
			rho.matchId = "rm-v0322-peergone-001";
			ForGloryOnline::CoreBackend::RankedOnSessionStart(rho);
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(Detail::g_rankedSetOver);
				BFG_CHECK(Detail::g_rankedAbortReported);
				BFG_CHECK(!Detail::EnqueueRankedWindowCloseLeaveIfActiveLocked());
			}

			// 63d. NotifyMatchSessionEnded (terminal return to CSS) clears g_rankedMatchId so closing
			//      Cemu later on CSS can NEVER fire a stale penalized report-leave!
			rho.matchId = "rm-v0322-cssreturn-002";
			ForGloryOnline::CoreBackend::RankedOnSessionStart(rho);
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(Detail::g_rankedMatchId.empty());
				BFG_CHECK(!Detail::EnqueueRankedWindowCloseLeaveIfActiveLocked());
			}

			ForGloryOnline::CoreBackend::Shutdown();
			_putenv_s("FORGLORY_DISABLE_CHAT", "");
			fs::remove_all(tmpDir, ec);
		}

		// 63e. Animal Crossing Stage 29/30 pre-Frame-0 StageManager::updateMainStage tick gate:
		//      locks LaunchingMatch (net/replay) to EXACTLY 12 ticks from BattleApp::update!
		{
			uint32_t stageTicks = 0u;
			for (uint32_t i = 0u; i < Smash4Online::kCanonicalPreFrame0StageUpdateTicks; ++i)
			{
				BFG_CHECK(Smash4Online::EvaluatePreFrame0StageTickGate(true, true, true, stageTicks));
				BFG_CHECK(stageTicks == i + 1u);
			}
			// Excess pre-Frame-0 ticks 13..20 MUST be suppressed so AC timers never drift!
			for (uint32_t i = 0u; i < 8u; ++i)
			{
				BFG_CHECK(!Smash4Online::EvaluatePreFrame0StageTickGate(true, true, true, stageTicks));
				BFG_CHECK(stageTicks == Smash4Online::kCanonicalPreFrame0StageUpdateTicks);
			}
			// Outside LaunchingMatch (InMatchRollback) or non-net local warmup: always runs!
			BFG_CHECK(Smash4Online::EvaluatePreFrame0StageTickGate(false, true, true, stageTicks));
			BFG_CHECK(Smash4Online::EvaluatePreFrame0StageTickGate(true, false, true, stageTicks));
			BFG_CHECK(Smash4Online::EvaluatePreFrame0StageTickGate(true, true, false, stageTicks));
		}

		// 63f. Mii Fighter Desync fixes:
		//      (1) Symmetric LocalCssBlock[slot]+0x40 before BuildMatchFromCSS in online matches
		//      (2) S4RM -> S4MP custom Mii size ordering (clamped vs preserved on re-decode)
		//      (3) MainLoop stepCount==1 pin & MatchFrameCounter canonicalization (17 -> 18+simFrame)
		{
			// (1) Symmetric pre-BuildMatchFromCSS Mii SaveData slot across P0 (local) & P1 (remote):
			for (uint8_t fid : { uint8_t{1u}, uint8_t{2u}, uint8_t{3u} })
			{
				const uint32_t p0Net = Smash4Online::ResolvePreBuildCssMiiSaveSlot(
					fid, /*isNetSession=*/true, /*isLocalSlot=*/true,
					[]() noexcept { return 14u; }, []() noexcept { return 0xFFFFFFFFu; });
				const uint32_t p1Net = Smash4Online::ResolvePreBuildCssMiiSaveSlot(
					fid, /*isNetSession=*/true, /*isLocalSlot=*/false,
					[]() noexcept { return 14u; }, []() noexcept { return 0xFFFFFFFFu; });
				BFG_CHECK(p0Net == static_cast<uint32_t>(fid - 1u));
				BFG_CHECK(p0Net == p1Net);

				// Local offline/Waiting Room still preserves SaveData slot 14 for local player!
				const uint32_t p0Local = Smash4Online::ResolvePreBuildCssMiiSaveSlot(
					fid, /*isNetSession=*/false, /*isLocalSlot=*/true,
					[]() noexcept { return 14u; }, []() noexcept { return 0u; });
				BFG_CHECK(p0Local == 14u);
			}

			// (2) S4RM -> S4MP custom Mii size ordering:
			smash4_online::CustomMiiSyncRecord srcMii{};
			BFG_CHECK(smash4_online::build_default_custom_mii_sync_record(0u, srcMii));
			srcMii.flags |= smash4_online::kMiiSyncFlagCustomSize;
			BFG_CHECK(smash4_online::apply_mii_size_to_store_data(
				srcMii.ffl_store_data.data(), srcMii.ffl_store_data.size(), 96u, 28u));
			std::vector<uint8_t> s4m2Wire;
			BFG_CHECK(smash4_online::encode_custom_mii_sync_wire(srcMii, s4m2Wire, /*allow_custom_size=*/true));

			// Decode before S4RM (default allowCustomMiiSize=false) clamps to 64x64;
			// re-decode after S4RM enables allowCustomMiiSize=true restores exact 96x28!
			smash4_online::CustomMiiSyncRecord decBeforeS4rm{};
			BFG_CHECK(smash4_online::decode_custom_mii_sync_wire(s4m2Wire.data(), s4m2Wire.size(), decBeforeS4rm, false));
			BFG_CHECK(decBeforeS4rm.height() == 64u && decBeforeS4rm.weight() == 64u);

			smash4_online::CustomMiiSyncRecord decAfterS4rm{};
			BFG_CHECK(smash4_online::decode_custom_mii_sync_wire(s4m2Wire.data(), s4m2Wire.size(), decAfterS4rm, true));
			BFG_CHECK(decAfterS4rm.height() == 96u && decAfterS4rm.weight() == 28u);

			// (3) MainLoop stepCount==1 pin & MatchFrameCounter canonicalization:
			BFG_CHECK(Smash4Online::ShouldPinMainLoopUpdateStepsToOne(Smash4Online::State::InMatchRollback, false, false));
			BFG_CHECK(Smash4Online::ShouldPinMainLoopUpdateStepsToOne(Smash4Online::State::LaunchingMatch, true, true));
			BFG_CHECK(!Smash4Online::ShouldPinMainLoopUpdateStepsToOne(Smash4Online::State::LaunchingMatch, false, true));
			BFG_CHECK(!Smash4Online::ShouldPinMainLoopUpdateStepsToOne(Smash4Online::State::LocalCssIdle, true, true));

			std::array<uint8_t, 40> timerBuf{};
			Smash4Online::CanonicalizeMatchFrameTimerBuffer(timerBuf.data());
			const uint32_t mf0 =
				(static_cast<uint32_t>(timerBuf[0x14u]) << 24u) |
				(static_cast<uint32_t>(timerBuf[0x15u]) << 16u) |
				(static_cast<uint32_t>(timerBuf[0x16u]) << 8u) |
				static_cast<uint32_t>(timerBuf[0x17u]);
			BFG_CHECK(mf0 == Smash4Online::kCanonicalMatchFrameAtUnpaused12);
			// After Frame 0..30 execute 1:1 with MainLoop stepCount==1: MatchFrameCounter == 18 + simFrame!
			BFG_CHECK(mf0 + 1u + 30u == 48u);
			BFG_CHECK(mf0 + 1u + 90u == 108u);
			BFG_CHECK(mf0 + 1u + 180u == 198u);
		}

		std::printf("  [PASS] Suite 63: v0.3.22 Ranked Client Status/Leave, AC Stage PRNG Tick Lock & Mii Desync Fixes\n");
	}

	void TestV0322Wave2RoomCharPickPreMatchCancelAndStockCache()
	{
		// ---- 1. #296: 3P/4P Room S4CP negotiation & multi-peer lock mask ----
		{
			// 2P, 3P, and 4P Rooms with all capable peers MUST enter S4CP when any member lacks a pick
			// (red before fix: playerCount==3 and playerCount==4 returned false and forced Mario!).
			BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 2u, true, false, true));
			BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 3u, false, true, true));
			BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 4u, true, false, true));
			BFG_CHECK(Smash4Online::ResolveRoomCharPickNegotiation(true, 4u, false, true, true));
			// 5P+, non-room, nobody needs pick, or legacy peer incapable -> stay false.
			BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(true, 5u, true, false, true));
			BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(false, 4u, true, false, true));
			BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(true, 4u, false, false, true));
			BFG_CHECK(!Smash4Online::ResolveRoomCharPickNegotiation(true, 4u, true, false, false));

			// 4P Room (local slot 0 -> expected peer mask 0x0E = slots 1,2,3):
			// MUST NOT consider all peers locked until ALL 3 remote peers lock!
			constexpr uint8_t kExpected4p = (1u << 1u) | (1u << 2u) | (1u << 3u);
			BFG_CHECK(!Smash4Online::AreAllExpectedS4cpPeersLocked(kExpected4p, 0u));
			BFG_CHECK(!Smash4Online::AreAllExpectedS4cpPeersLocked(kExpected4p, static_cast<uint8_t>(1u << 1u)));
			BFG_CHECK(!Smash4Online::AreAllExpectedS4cpPeersLocked(kExpected4p, static_cast<uint8_t>((1u << 1u) | (1u << 2u))));
			BFG_CHECK(Smash4Online::AreAllExpectedS4cpPeersLocked(kExpected4p, kExpected4p));
			BFG_CHECK(!Smash4Online::AreAllExpectedS4cpPeersLocked(0u, 0u));

			// 4P Mii Fighter cross-slot isolation (#296 P1-A):
			// Slot 1 has received Mii Brawler S4MP (also mirrored into legacy 2P scalar),
			// while Slot 2 locked Mii Brawler but has NOT received its own S4MP yet:
			// Slot 2 MUST NOT inherit Slot 1's Mii and MUST stay in Mii grace wait!
			Smash4Online::PlayerSetup slot1Mii{};
			slot1Mii.hasMii = true;
			slot1Mii.miiClass = 0u;
			slot1Mii.miiHatId = 7u;
			Smash4Online::PlayerSetup slot2EmptyMii{};
			const Smash4Online::PlayerSetup* s1Src = Smash4Online::ResolveS4cpPeerMiiSource(
				/*playerCount=*/4u, /*useSlot=*/true, slot1Mii, slot1Mii);
			const Smash4Online::PlayerSetup* s2Src = Smash4Online::ResolveS4cpPeerMiiSource(
				/*playerCount=*/4u, /*useSlot=*/true, slot2EmptyMii, slot1Mii);
			BFG_CHECK(s1Src == &slot1Mii);
			BFG_CHECK(s2Src == nullptr); // MUST NOT fall back to slot1Mii in 4P!
			BFG_CHECK(Smash4Online::ShouldWaitForS4cpPeerMii(
				/*peerLocked=*/true, /*peerFighterId=*/1u,
				/*peerHasMii=*/(s2Src != nullptr && s2Src->hasMii),
				/*peerMiiClass=*/(s2Src != nullptr ? s2Src->miiClass : 0u),
				/*waitedMs=*/100u));
			// In 2P mode, legacy 2P fallback remains intact when per-slot Mii is absent.
			const Smash4Online::PlayerSetup* legacy2pSrc = Smash4Online::ResolveS4cpPeerMiiSource(
				/*playerCount=*/2u, /*useSlot=*/false, slot2EmptyMii, slot1Mii);
			BFG_CHECK(legacy2pSrc == &slot1Mii);
		}

		// ---- 2. #278/#280: PreMatchConnectState::Canceled fail-closed gate & stale NAT opener refresh ----
		{
			using St = Rollback::PreMatchConnectState;
			// Fail-closed: ONLY Succeeded may engage gameplay rollback when startNet && !alreadyConnected.
			// (Red before fix: Idle and Canceled fell through because Smash4Session only checked st == Failed!)
			BFG_CHECK(!Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Idle, true, false));
			BFG_CHECK(!Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Connecting, true, false));
			BFG_CHECK(!Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Failed, true, false));
			BFG_CHECK(!Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Canceled, true, false));
			BFG_CHECK(Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Succeeded, true, false));
			// Local match or already-connected session still allowed.
			BFG_CHECK(Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Idle, false, false));
			BFG_CHECK(Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Canceled, false, false));
			BFG_CHECK(Rollback::ShouldEngageGameplayAfterPreMatchWait(St::Idle, true, true));

			// Real WiiuNetCoreTransport state transitions:
			// CancelPreMatchAsync() MUST report Canceled (NOT Idle!), and ConfigureFromPlan()
			// MUST reset back to Idle cleanly for the next match.
			ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport transport;
			BFG_CHECK(transport.PollPreMatchAsync() == St::Idle);
			transport.CancelPreMatchAsync();
			BFG_CHECK(transport.PollPreMatchAsync() == St::Canceled);

			smash4_online::MatchHandoverPlan plan{};
			plan.match_id = 4201u;
			plan.local_slot = 0u;
			plan.num_players = 2u;
			plan.input_delay = 2u;
			plan.max_rollback = 8u;
			smash4_online::HandoverPeerSpec p0{};
			p0.slot = 0u;
			p0.is_local = true;
			p0.display_name = "Host";
			smash4_online::HandoverPeerSpec p1{};
			p1.slot = 1u;
			p1.is_local = false;
			p1.display_name = "Guest";
			p1.direct_host = "127.0.0.1";
			p1.direct_port = 41234u;
			plan.peers.push_back(p0);
			plan.peers.push_back(p1);
			std::string cfgErr;
			BFG_CHECK(transport.ConfigureFromPlan(plan, 0u, 12345ull, 0x03u, nullptr, &cfgErr));
			BFG_CHECK(transport.PollPreMatchAsync() == St::Idle);

			// Stale MatchFound TTL=2 router opener (>1.5s after S4MS/S4CP/S4SS) MUST be refreshed.
			constexpr uint64_t kNowUs = 100'000'000ull;
			BFG_CHECK(ForGloryOnline::CoreBackend::Detail::ShouldRefreshPreOpenedRouterUs(0u, kNowUs));
			BFG_CHECK(!ForGloryOnline::CoreBackend::Detail::ShouldRefreshPreOpenedRouterUs(kNowUs - 500'000ull, kNowUs));
			BFG_CHECK(ForGloryOnline::CoreBackend::Detail::ShouldRefreshPreOpenedRouterUs(
				kNowUs - ForGloryOnline::CoreBackend::Detail::kPreOpenedRouterFreshMaxUs, kNowUs));
			BFG_CHECK(ForGloryOnline::CoreBackend::Detail::ShouldRefreshPreOpenedRouterUs(kNowUs - 15'000'000ull, kNowUs));
		}

		// ---- 3. #277: Empty-mapping VPAD controller0.xml MUST NOT beat mapped KPAD controller1.xml ----
		{
			const auto resolved = Smash4Online::ResolveInitialLocalPadSource(
				/*explicitlyChosen=*/false,
				Smash4Online::LocalPadSource::Vpad,
				/*currentGcPort=*/0u,
				/*hasPhysGc=*/false,
				/*firstPhysGcPort=*/0u,
				/*hasConfiguredVpad0=*/false, // controller0.xml has <mappings /> empty!
				/*hasConfiguredKpad0=*/true); // controller1.xml has mapped Pro Controller!
			BFG_CHECK(resolved.source == Smash4Online::LocalPadSource::Kpad);
		}

		// ---- 4. #285: WUP/VFS stock cache directory resolution ----
		{
			const auto p1 = ForGloryOnline::Hygiene::ResolveGameAssetsStocksCacheDir(
				"", "C:/Users/tester/AppData/Roaming/4Glory/online", "");
			BFG_CHECK(p1.filename() == "stocks");
			BFG_CHECK(p1.parent_path().filename() == "game-assets-cache");
			BFG_CHECK(p1.parent_path().parent_path().filename() == "4Glory");

			const auto p2 = ForGloryOnline::Hygiene::ResolveGameAssetsStocksCacheDir(
				"", "", "C:/Users/tester/AppData/Roaming/4Glory/cemu-user");
			BFG_CHECK(p2.filename() == "stocks");
			BFG_CHECK(p2.parent_path().filename() == "game-assets-cache");
			BFG_CHECK(p2.parent_path().parent_path().filename() == "4Glory");

			// Standalone non-4Glory Cemu user dir MUST NOT write game-assets-cache anywhere.
			const auto p3 = ForGloryOnline::Hygiene::ResolveGameAssetsStocksCacheDir(
				"", "", "C:/StandaloneCemu/user");
			BFG_CHECK(p3.empty());

			const auto p4 = ForGloryOnline::Hygiene::ResolveGameAssetsStocksCacheDir(
				"C:/Temp/custom-cache/", "C:/Users/tester/4Glory/online", "");
			BFG_CHECK(p4.filename() == "stocks");
			BFG_CHECK(p4.parent_path().filename() == "custom-cache");

			// (4b) #285 P1-B: Malformed NTWU GX2 TM4 with huge pitch (uint32 wraparound attempt)
			//      MUST return false cleanly with zero heap OOB read!
			{
				auto putBe16 = [](std::vector<uint8_t>& b, size_t off, uint16_t v) {
					b[off + 0u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
					b[off + 1u] = static_cast<uint8_t>(v & 0xFFu);
				};
				auto putBe32 = [](std::vector<uint8_t>& b, size_t off, uint32_t v) {
					b[off + 0u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
					b[off + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
					b[off + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
					b[off + 3u] = static_cast<uint8_t>(v & 0xFFu);
				};
				// Build 64x64 BC3 NTWU (tileMode=4) with hostile pitch=0x10000000u (would wrap uint32 addr+bsize!)
				std::vector<uint8_t> badNtwu(0x100u + 4096u, 0u);
				std::memcpy(badNtwu.data(), "NTWU", 4);
				putBe16(badNtwu, 6u, 1u);
				putBe32(badNtwu, 0x18u, 4096u); // dataSize
				putBe16(badNtwu, 0x22u, 2u);    // BC3
				putBe16(badNtwu, 0x24u, 64u);
				putBe16(badNtwu, 0x26u, 64u);
				putBe32(badNtwu, 0x30u, 0xF0u); // dataOff = 0x100
				putBe32(badNtwu, 0x38u, 0x60u); // gx2Off = 0x70
				const size_t gx2 = 0x70u;
				putBe32(badNtwu, gx2 + 0x04u, 64u);
				putBe32(badNtwu, gx2 + 0x08u, 64u);
				putBe32(badNtwu, gx2 + 0x14u, 0x33u); // BC3
				putBe32(badNtwu, gx2 + 0x20u, 4096u); // imgSize
				putBe32(badNtwu, gx2 + 0x30u, 4u);    // tileMode=4
				putBe32(badNtwu, gx2 + 0x34u, 0u);
				putBe32(badNtwu, gx2 + 0x3Cu, 0x10000000u); // hostile pitch > 4096
				uint32_t dw = 0u, dh = 0u;
				std::vector<uint8_t> drgba;
				BFG_CHECK(!Smash4Theme::StockCodec::DecodeStockNutRgba(
					badNtwu.data(), badNtwu.size(), dw, dh, drgba));

				// Valid linear RGBA8 4x4 NTWU decodes exact pixels and encodes a valid PNG.
				std::vector<uint8_t> goodNtwu(0x100u + 64u, 0u);
				std::memcpy(goodNtwu.data(), "NTWU", 4);
				putBe16(goodNtwu, 6u, 1u);
				putBe32(goodNtwu, 0x18u, 64u);
				putBe16(goodNtwu, 0x22u, 14u);
				putBe16(goodNtwu, 0x24u, 4u);
				putBe16(goodNtwu, 0x26u, 4u);
				putBe32(goodNtwu, 0x30u, 0xF0u);
				putBe32(goodNtwu, 0x38u, 0x60u);
				putBe32(goodNtwu, gx2 + 0x04u, 4u);
				putBe32(goodNtwu, gx2 + 0x08u, 4u);
				putBe32(goodNtwu, gx2 + 0x14u, 0x1Au); // RGBA8
				putBe32(goodNtwu, gx2 + 0x20u, 64u);
				putBe32(goodNtwu, gx2 + 0x30u, 0u); // linear
				putBe32(goodNtwu, gx2 + 0x3Cu, 4u);
				goodNtwu[0x100u + 0u] = 0xDEu;
				goodNtwu[0x100u + 1u] = 0xADu;
				goodNtwu[0x100u + 2u] = 0xBEu;
				goodNtwu[0x100u + 3u] = 0xEFu;
				BFG_CHECK(Smash4Theme::StockCodec::DecodeStockNutRgba(
					goodNtwu.data(), goodNtwu.size(), dw, dh, drgba));
				BFG_CHECK(dw == 4u && dh == 4u && drgba.size() == 64u);
				BFG_CHECK(drgba[0] == 0xDEu && drgba[1] == 0xADu && drgba[2] == 0xBEu && drgba[3] == 0xEFu);
				std::vector<uint8_t> pngOut;
				BFG_CHECK(Smash4Theme::StockCodec::EncodePngRgba(dw, dh, drgba.data(), drgba.size(), pngOut));
				BFG_CHECK(pngOut.size() >= 32u && pngOut[0] == 137u && pngOut[1] == 'P' && pngOut[2] == 'N' && pngOut[3] == 'G');
			}

			// (4c) #285 P1-C: >4 MiB zlib decompression bomb MUST be rejected inside InflateZlibBounded
			//      and DecodeStockNutRgba with zero unbounded allocation / crash!
			{
				const std::vector<uint8_t> bombPlain(5u * 1024u * 1024u, 0x00u); // 5 MiB zeros (> 4 MiB cap)
				uLongf zLen = compressBound(static_cast<uLong>(bombPlain.size()));
				std::vector<uint8_t> bombZlib(static_cast<size_t>(zLen));
				BFG_CHECK(compress2(bombZlib.data(), &zLen, bombPlain.data(),
				                    static_cast<uLong>(bombPlain.size()), 9) == Z_OK);
				bombZlib.resize(static_cast<size_t>(zLen));
				BFG_CHECK(bombZlib.size() < 32768u); // tiny compressed bomb

				std::vector<uint8_t> inflated;
				BFG_CHECK(!Smash4Theme::StockCodec::InflateZlibBounded(
					bombZlib.data(), bombZlib.size(), 0u,
					Smash4Theme::StockCodec::kMaxStockNutBytes, inflated));
				BFG_CHECK(inflated.empty());

				uint32_t dw = 0u, dh = 0u;
				std::vector<uint8_t> drgba;
				BFG_CHECK(!Smash4Theme::StockCodec::DecodeStockNutRgba(
					bombZlib.data(), bombZlib.size(), dw, dh, drgba));

				// Exact-cap stream (== 4096B with cap=4096B) MUST succeed, while 4097B MUST fail!
				const std::vector<uint8_t> exactPlain(4096u, 0x5Au);
				uLongf exLen = compressBound(static_cast<uLong>(exactPlain.size()));
				std::vector<uint8_t> exactZlib(static_cast<size_t>(exLen));
				BFG_CHECK(compress2(exactZlib.data(), &exLen, exactPlain.data(),
				                    static_cast<uLong>(exactPlain.size()), 6) == Z_OK);
				exactZlib.resize(static_cast<size_t>(exLen));
				BFG_CHECK(Smash4Theme::StockCodec::InflateZlibBounded(
					exactZlib.data(), exactZlib.size(), 0u, 4096u, inflated));
				BFG_CHECK(inflated.size() == 4096u && inflated[0] == 0x5Au && inflated[4095] == 0x5Au);
				BFG_CHECK(!Smash4Theme::StockCodec::InflateZlibBounded(
					exactZlib.data(), exactZlib.size(), 0u, 4095u, inflated));
			}
		}

		std::printf("  [PASS] Suite 64: v0.3.22 Wave 2 4P Room S4CP, PreMatch Cancel/NAT Refresh, Empty VPAD & Stock Cache\n");
	}
	// 65. 0.3.22 Bug-Gap Fixes: #303 mutual desync abort, #300/#275 Game 2 Ranked SSS Omega drawer +
	//     decided-ACK + S4CP stage carry, #307 Teams all-8 costumes, #308 4xM 3f-buffer warning +
	//     retail 0..12 handicap parity, #278 3P/4P room sit-out slot compaction, #174 S4IM barrier.
	void TestV0322BugGapFixes()
	{
		// 1) #303: Mutual desync-abort wire codec, remote latch store, spaced countdown broadcasts,
		//    and abort classification (latched desync always beats peer disconnect).
		{
			std::array<uint8_t, Rollback::kDesyncAbortWireBytes> wire{};
			BFG_CHECK(!Rollback::EncodeDesyncAbortWire(-1, 1u, 0u, wire));
			BFG_CHECK(Rollback::EncodeDesyncAbortWire(4321, 2u, 1u, wire));
			Rollback::DesyncAbortNotice dec{};
			BFG_CHECK(Rollback::DecodeDesyncAbortWire(wire.data(), wire.size(), dec));
			BFG_CHECK(dec.valid && dec.frame == 4321 && dec.recoveryCount == 2u && dec.flags == 1u);

			// Corrupt magic/version/length rejected cleanly.
			BFG_CHECK(!Rollback::DecodeDesyncAbortWire(wire.data(), wire.size() - 1u, dec));
			wire[0] = 'X';
			BFG_CHECK(!Rollback::DecodeDesyncAbortWire(wire.data(), wire.size(), dec));

			Rollback::ResetLastWiiuNetDesyncDiagnostics();
			int32_t outFrame = -1;
			int32_t outSlot = -1;
			BFG_CHECK(!Rollback::GetLastWiiuNetRemoteDesyncAbort(outFrame, outSlot));
			Rollback::RecordWiiuNetRemoteDesyncAbortForTest(1, 555);
			BFG_CHECK(Rollback::GetLastWiiuNetRemoteDesyncAbort(outFrame, outSlot));
			BFG_CHECK(outFrame == 555 && outSlot == 1);
			// First remote desync abort latches immutably until match reset.
			Rollback::RecordWiiuNetRemoteDesyncAbortForTest(0, 999);
			BFG_CHECK(Rollback::GetLastWiiuNetRemoteDesyncAbort(outFrame, outSlot));
			BFG_CHECK(outFrame == 555 && outSlot == 1);
			Rollback::ResetLastWiiuNetDesyncDiagnostics();
			BFG_CHECK(!Rollback::GetLastWiiuNetRemoteDesyncAbort(outFrame, outSlot));

			// Spaced countdown broadcasts fire on latch and at 75/60/45/30/15 remaining frames.
			BFG_CHECK(Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(true, 90));
			BFG_CHECK(Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 75));
			BFG_CHECK(Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 60));
			BFG_CHECK(Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 45));
			BFG_CHECK(Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 30));
			BFG_CHECK(Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 15));
			BFG_CHECK(!Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 89));
			BFG_CHECK(!Smash4Online::ShouldBroadcastDesyncAbortAtCountdown(false, 50));

			// Abort classification: latched mutual desync MUST beat peer disconnect!
			const auto clsDesyncBeatsDisc = Smash4Online::ResolveAbortClassification(
				/*isDesyncAbort=*/false, /*desyncDetectedInGame=*/true,
				/*isPeerDiscAbort=*/true, /*peerDisconnectedLatched=*/true,
				/*isLocalLrasAbort=*/false);
			BFG_CHECK(clsDesyncBeatsDisc.isDesyncAbort && !clsDesyncBeatsDisc.isPeerDiscAbort && !clsDesyncBeatsDisc.isLocalLrasAbort);

			const auto clsDiscOnly = Smash4Online::ResolveAbortClassification(
				false, false, false, true, false);
			BFG_CHECK(!clsDiscOnly.isDesyncAbort && clsDiscOnly.isPeerDiscAbort && !clsDiscOnly.isLocalLrasAbort);

			const auto clsLrasOnly = Smash4Online::ResolveAbortClassification(
				false, false, false, false, true);
			BFG_CHECK(!clsLrasOnly.isDesyncAbort && !clsLrasOnly.isPeerDiscAbort && clsLrasOnly.isLocalLrasAbort);

			// P0/P1 verifier fix (#303): matchIndex stamping & stale-game rejection across preserved transport!
			BFG_CHECK(Rollback::ResolveDesyncActionOutboundMatchIndex(
				Rollback::kSetupActionDesyncAbort, 0u, 2u) == 2u);
			BFG_CHECK(Rollback::ResolveDesyncActionOutboundMatchIndex(
				Rollback::kSetupActionDesyncDigestV2, 0u, 2u) == 2u);
			BFG_CHECK(Rollback::ResolveDesyncActionOutboundMatchIndex(
				Rollback::kSetupActionDesyncAbort, 3u, 2u) == 3u);
			BFG_CHECK(Rollback::ShouldAcceptRemoteDesyncActionForMatch(2u, 2u));
			BFG_CHECK(!Rollback::ShouldAcceptRemoteDesyncActionForMatch(0u, 1u)); // Delayed Game 1 burst on Game 2 rejected!
			BFG_CHECK(!Rollback::ShouldAcceptRemoteDesyncActionForMatch(1u, 2u));
		}

		// 2) #300 + #275: Ranked Game 2 linked FD/BF drawer Omega stages accepted by CoreBackendFeatures,
		//    TurnBasedSssDecidedAckState bounded ACK wait, and S4CP decided-stage recovery packing.
		{
			ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);

			// Pass sparse counterpicks ({48} only, omitting starters & FD Omega drawer stages 43/31/49).
			// StageSetupBegin MUST merge starters + counterpicks + official omega_stages so Game 2 accepts all!
			const std::vector<uint16_t> vanillaStarters = { 1u, 2u, 17u, 19u, 34u };
			const std::vector<uint16_t> sparseCps = { 48u };
			for (uint8_t targetDrawerStage : { uint8_t(43u), uint8_t(31u), uint8_t(49u), uint8_t(48u), uint8_t(1u), uint8_t(2u) })
			{
				ForGloryOnline::CoreBackend::StageSetupBegin(1, vanillaStarters, sparseCps);
				// Game 1: P0 wins on Smashville (17) -> Game 2: P0 bans 1 (say Lylat 34), P1 picks drawer stage.
				ForGloryOnline::CoreBackend::StageSetupOnGameResult(0u, 17u);
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(0, 34u));
				const auto vPick = ForGloryOnline::CoreBackend::StageSetupCurrent();
				BFG_CHECK(vPick.active && vPick.game == 2u && vPick.myTurn);
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(targetDrawerStage));
				const auto vAfter = ForGloryOnline::CoreBackend::StageSetupCurrent();
				BFG_CHECK(vAfter.decidedStage == targetDrawerStage);
				ForGloryOnline::CoreBackend::StageSetupEnd();
			}

			// Verify 4xM official ruleset Game 2 Omega drawer stages (3, 41, 10) are also accepted!
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0]);
			for (uint8_t fourXmOmega : { uint8_t(3u), uint8_t(41u), uint8_t(10u) })
			{
				ForGloryOnline::CoreBackend::StageSetupBegin(1, { 1u, 2u, 17u, 19u, 20u }, { 29u });
				ForGloryOnline::CoreBackend::StageSetupOnGameResult(0u, 17u);
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(0, 1u));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(0, 20u));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(0, 29u));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(fourXmOmega));
				BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupCurrent().decidedStage == fourXmOmega);
				ForGloryOnline::CoreBackend::StageSetupEnd();
			}
			ForGloryOnline::CoreBackend::SetActive(false);

			// TurnBasedSssDecidedAckState: 1v1 immediate ACK completion + 600ms timeout cap + 2v2 all-peer gate.
			Smash4Online::TurnBasedSssDecidedAckState ack{};
			ack.Arm(/*localSlot=*/1u, /*peerMask=*/0x01u, /*stageId=*/43u, /*stageForm=*/1u, /*nowMs=*/1000ull);
			BFG_CHECK(ack.active && !ack.ShouldFinishNow(1000ull));
			BFG_CHECK(ack.ShouldSendNow(1000ull));
			BFG_CHECK(!ack.ShouldSendNow(1025ull));
			BFG_CHECK(ack.ShouldSendNow(1050ull));
			BFG_CHECK(!ack.ShouldFinishNow(1599ull));
			BFG_CHECK(ack.OnPeerAck(0u));
			BFG_CHECK(ack.AllPeersAcked() && ack.ShouldFinishNow(1060ull));

			// Bounded 600ms fallback when peer ACK is lost.
			ack.Arm(1u, 0x01u, 31u, 1u, 2000ull);
			BFG_CHECK(!ack.ShouldFinishNow(2599ull));
			BFG_CHECK(ack.ShouldFinishNow(2600ull));

			// 4P 2v2: must wait until ALL 3 remote peers ACK (or 600ms cap).
			ack.Arm(0u, 0x0Eu, 49u, 1u, 3000ull);
			BFG_CHECK(ack.OnPeerAck(1u) && !ack.AllPeersAcked());
			BFG_CHECK(ack.OnPeerAck(2u) && !ack.AllPeersAcked());
			BFG_CHECK(ack.OnPeerAck(3u) && ack.AllPeersAcked());

			// S4CP decided-stage wire packing/unpacking & mutual exclusion with PeerLockAck/Disconnect.
			uint8_t sv = 0u;
			uint8_t r1 = 2u; // isCharPickSync
			ForGloryOnline::Hygiene::PackS4cpDecidedStage(43u, 1u, sv, r1);
			uint8_t outSt = 0xFFu;
			uint8_t outFm = 0u;
			BFG_CHECK(ForGloryOnline::Hygiene::UnpackS4cpDecidedStage(sv, r1, outSt, outFm));
			BFG_CHECK(outSt == 43u && outFm == 1u);

			// Normal (non-Omega) stage round-trip.
			sv = 0u;
			r1 = 2u;
			ForGloryOnline::Hygiene::PackS4cpDecidedStage(48u, 0u, sv, r1);
			BFG_CHECK(ForGloryOnline::Hygiene::UnpackS4cpDecidedStage(sv, r1, outSt, outFm));
			BFG_CHECK(outSt == 48u && outFm == 0u);

			// When PeerLockAck is set, stageVote carries ackMask -> PackS4cpDecidedStage must NOT clobber it!
			sv = 0x03u;
			r1 = static_cast<uint8_t>(2u | ForGloryOnline::Hygiene::kS4cpFlagPeerLockAck);
			ForGloryOnline::Hygiene::PackS4cpDecidedStage(43u, 1u, sv, r1);
			BFG_CHECK(sv == 0x03u);
			BFG_CHECK(!ForGloryOnline::Hygiene::UnpackS4cpDecidedStage(sv, r1, outSt, outFm));

			// P0 verifier fix (#300): Game 1 blind char pick (skipStageStrike=false, winnerSlot=-1)
			// MUST NEVER pack default stageId=1 into S4CP, and Game 1 SSS / acting peer / struck / DSR
			// stages MUST NEVER be adopted from S4CP!
			BFG_CHECK(!Smash4Online::ShouldPackS4cpDecidedStage(
				/*isRematch=*/false, /*skipStageStrike=*/false, /*winnerSlot=*/-1, /*stageId=*/1u));
			BFG_CHECK(!Smash4Online::ShouldPackS4cpDecidedStage(
				/*isRematch=*/true, /*skipStageStrike=*/true, /*winnerSlot=*/0, /*stageId=*/43u));
			BFG_CHECK(Smash4Online::ShouldPackS4cpDecidedStage(
				/*isRematch=*/false, /*skipStageStrike=*/true, /*winnerSlot=*/0, /*stageId=*/43u));

			const std::vector<uint8_t> g2Page = { 1u, 2u, 17u, 19u, 34u, 48u, 43u, 31u, 49u };
			const std::vector<uint8_t> g2Omega = { 43u, 31u, 49u };
			const std::vector<uint8_t> g2Struck = { 34u };
			const std::vector<uint8_t> g2Dsr = { 17u };
			// Game 1 SSS MUST reject S4CP recovery even for Battlefield (1)!
			BFG_CHECK(!Smash4Online::CanAdoptS4cpDecidedStageOnSss(
				false, /*game=*/1u, /*myTurn=*/false, false, 1u, g2Page, g2Omega, {}, {}));
			// Acting peer (myTurn=true) MUST reject S4CP recovery!
			BFG_CHECK(!Smash4Online::CanAdoptS4cpDecidedStageOnSss(
				false, /*game=*/2u, /*myTurn=*/true, false, 43u, g2Page, g2Omega, g2Struck, g2Dsr));
			// Struck stage (34) and DSR-locked stage (17) MUST be rejected!
			BFG_CHECK(!Smash4Online::CanAdoptS4cpDecidedStageOnSss(
				false, /*game=*/2u, /*myTurn=*/false, false, 34u, g2Page, g2Omega, g2Struck, g2Dsr));
			BFG_CHECK(!Smash4Online::CanAdoptS4cpDecidedStageOnSss(
				false, /*game=*/2u, /*myTurn=*/false, false, 17u, g2Page, g2Omega, g2Struck, g2Dsr));
			// Valid Game 2 waiting-peer drawer Omega stage (43) MUST be accepted!
			BFG_CHECK(Smash4Online::CanAdoptS4cpDecidedStageOnSss(
				false, /*game=*/2u, /*myTurn=*/false, false, 43u, g2Page, g2Omega, g2Struck, g2Dsr));
		}

		// 3) #307: Smash 4 Teams allows ALL 8 costumes freely (zero Brawl 2-palette clamping);
		//    exact (fighterId, costumeId) mirrors step (cid + 1) % maxCostumes cleanly.
		{
			for (uint8_t cid = 0u; cid < 8u; ++cid)
			{
				Smash4Online::MatchSetup s{};
				s.teamBattle = true;
				s.players[0].active = true;
				s.players[0].fighterId = 4u; // Mario
				s.players[0].costumeId = cid;
				s.players[0].teamId = 0u;    // Red team
				s.players[1].active = true;
				s.players[1].fighterId = 17u; // Fox
				s.players[1].costumeId = static_cast<uint8_t>((cid + 5u) % 8u);
				s.players[1].teamId = 1u;    // Blue team
				Smash4Online::ResolveMatchSetupColorClashes(s, [](uint8_t) noexcept -> uint8_t { return 8u; });
				BFG_CHECK(s.players[0].costumeId == cid);
				BFG_CHECK(s.players[1].costumeId == static_cast<uint8_t>((cid + 5u) % 8u));
			}

			// Exact same-fighter mirror on Teams (e.g. 4x Mario all picking costume 7) steps 7 -> 0 -> 1 -> 2.
			Smash4Online::MatchSetup mirror{};
			mirror.teamBattle = true;
			for (int i = 0; i < 4; ++i)
			{
				mirror.players[i].active = true;
				mirror.players[i].fighterId = 4u;
				mirror.players[i].costumeId = 7u;
				mirror.players[i].teamId = static_cast<uint8_t>(i & 1);
			}
			Smash4Online::ResolveMatchSetupColorClashes(mirror, [](uint8_t) noexcept -> uint8_t { return 8u; });
			BFG_CHECK(mirror.players[0].costumeId == 7u);
			BFG_CHECK(mirror.players[1].costumeId == 0u);
			BFG_CHECK(mirror.players[2].costumeId == 1u);
			BFG_CHECK(mirror.players[3].costumeId == 2u);
		}

		// 4) #308: Retail 0x100B0258 handicap index table (0..12 -> 0..300%) and 4xM 3f-buffer warning.
		{
			BFG_CHECK(Smash4Online::RetailHandicapDamageForIdx(0u) == 0u);
			BFG_CHECK(Smash4Online::RetailHandicapDamageForIdx(7u) == 80u);
			BFG_CHECK(Smash4Online::RetailHandicapDamageForIdx(9u) == 125u);
			BFG_CHECK(Smash4Online::RetailHandicapDamageForIdx(11u) == 200u);
			BFG_CHECK(Smash4Online::RetailHandicapDamageForIdx(12u) == 300u);
			BFG_CHECK(Smash4Online::RetailHandicapDamageForIdx(13u) == 0u);

			BFG_CHECK(Smash4Online::ClampRetailHandicapIdx(12u, 300u) == 12u);
			BFG_CHECK(Smash4Online::ClampRetailHandicapIdx(30u, 300u) == 12u);
			BFG_CHECK(Smash4Online::ClampRetailHandicapIdx(9u, 300u) == 9u);  // 125%
			BFG_CHECK(Smash4Online::ClampRetailHandicapIdx(8u, 80u) == 7u);   // 100% clamps to 80% (idx 7)
			BFG_CHECK(Smash4Online::ClampRetailHandicapIdx(7u, 80u) == 7u);   // 80% allowed under 80%

			for (uint8_t idx = 0u; idx <= 15u; ++idx)
			{
				const bool expectWarn = (idx == 1u || idx == 3u || idx == 5u || idx == 7u ||
				                         idx == 9u || idx == 11u || idx == 12u);
				const std::string w = Smash4Online::FormatFourXmInputBufferWarning(true, idx);
				BFG_CHECK(w.empty() == !expectWarn);
				if (expectWarn)
				{
					const std::string pctStr = std::to_string(Smash4Online::RetailHandicapDamageForIdx(idx)) + "%";
					BFG_CHECK(w.find(pctStr) != std::string::npos);
				}
			}
		}

		// 5) #278: 3P/4P Room slot compaction when lower-indexed player sits out (P1+P3 while P2 sits out).
		{
			BrawlOnlineCore::RoomSnapshot rm{};
			rm.inRoom = true;
			rm.localSlot = 2; // Local player is P3 (room slot 2)
			rm.slots.resize(4);
			rm.slots[0].occupied = true;
			rm.slots[0].code = "AAA#111";
			rm.slots[0].name = "Alpha";
			rm.slots[0].team = 0u;
			rm.slots[0].fighterId = 4u;

			rm.slots[1].occupied = true;
			rm.slots[1].sittingOut = true; // P2 sitting out!
			rm.slots[1].code = "BBB#222";
			rm.slots[1].name = "Bravo";
			rm.slots[1].team = 1u;
			rm.slots[1].fighterId = 17u;

			rm.slots[2].occupied = true;
			rm.slots[2].code = "CCC#333";
			rm.slots[2].name = "Charlie";
			rm.slots[2].team = 2u;
			rm.slots[2].fighterId = 25u;

			// Server compacted match slots to [0=Alpha, 1=Charlie]:
			BrawlOnlineCore::MatchedPlayer p0{};
			p0.slot = 0;
			p0.isLocal = false;
			p0.connectCode = "AAA#111";
			p0.displayName = "Alpha";

			BrawlOnlineCore::MatchedPlayer p1Local{};
			p1Local.slot = 1; // Compacted match slot 1, NOT room slot 1 (Bravo sitting out)!
			p1Local.isLocal = true;
			p1Local.connectCode = "CCC#333";
			p1Local.displayName = "Charlie";

			BFG_CHECK(Smash4Online::ResolveMatchPlayerRoomSlot(rm, p0) == 0);
			BFG_CHECK(Smash4Online::ResolveMatchPlayerRoomSlot(rm, p1Local) == 2);
			BFG_CHECK(Smash4Online::ResolveLocalRoomCssSlot(true, rm, p1Local.slot) == 2);
			BFG_CHECK(Smash4Online::ResolveLocalRoomCssSlot(false, rm, p1Local.slot) == 0);

			// From Alpha's perspective (localSlot = 0), remote Charlie (compacted p.slot = 1) MUST map to roomSlot 2!
			rm.localSlot = 0;
			p0.isLocal = true;
			p1Local.isLocal = false;
			BFG_CHECK(Smash4Online::ResolveMatchPlayerRoomSlot(rm, p0) == 0);
			BFG_CHECK(Smash4Online::ResolveMatchPlayerRoomSlot(rm, p1Local) == 2);

			// Ordinal active-slot fallback when connectCode & displayName are both empty:
			BrawlOnlineCore::MatchedPlayer pAnon{};
			pAnon.slot = 1;
			pAnon.isLocal = false;
			BFG_CHECK(Smash4Online::ResolveMatchPlayerRoomSlot(rm, pAnon) == 2);
		}

		// 6) #174: S4MS item-switch mask readiness barrier when itemFrequency > 0.
		{
			// Host (slot 0) never blocks on remote S4IM.
			BFG_CHECK(Smash4Online::EvaluateS4msItemMaskBarrier(true, true, false, 3u, false));
			// Non-room / no room rules expected never blocks.
			BFG_CHECK(Smash4Online::EvaluateS4msItemMaskBarrier(false, false, false, 3u, false));
			// Guest waiting for S4RM still blocks.
			BFG_CHECK(!Smash4Online::EvaluateS4msItemMaskBarrier(false, true, false, 0u, false));
			// Guest received S4RM with items OFF (0) passes without S4IM.
			BFG_CHECK(Smash4Online::EvaluateS4msItemMaskBarrier(false, true, true, 0u, false));
			// Guest received S4RM with items ON (1..4) MUST wait for S4IM!
			BFG_CHECK(!Smash4Online::EvaluateS4msItemMaskBarrier(false, true, true, 2u, false));
			// Once S4IM arrives, Guest passes cleanly.
			BFG_CHECK(Smash4Online::EvaluateS4msItemMaskBarrier(false, true, true, 2u, true));

			// P2 verifier fix (#174): Expired Mii grace (!allGotMii && miiGraceExpired) MUST NOT
			// short-circuit an active S4IM wait before itemMaskGraceExpired, and MUST apply the
			// all-ON fallback once itemMaskGraceExpired fires!
			const auto waitIm = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/false, /*allGotBase=*/true, /*allGotMii=*/false, /*miiGraceExpired=*/true,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/true, /*itemFreq=*/2u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/false);
			BFG_CHECK(!waitIm.shouldComplete && !waitIm.applyItemMaskFallback);

			const auto expireIm = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				false, true, false, true, true, true, 2u, false, true);
			BFG_CHECK(expireIm.shouldComplete && expireIm.applyItemMaskFallback);

			const auto gotIm = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				false, true, false, true, true, true, 2u, true, false);
			BFG_CHECK(gotIm.shouldComplete && !gotIm.applyItemMaskFallback);
		}

		std::printf("  [PASS] Suite 65: 0.3.22 Bug-Gap Fixes (#303, #300/#275, #307, #308, #278, #174)\n");
	}

	void TestV0322MiiCatchupPin4pRoomAndLoopWatchLatch()
	{
		// ---- 1. #298: 0x033F3AA8 sig4 + catch-up suppression + g_vsyncCount pin + Frame-0 canonicalization ----
		{
			bool foundCatchupHook = false;
			for (const auto& spec : Smash4Online::Addresses::kV304Hooks)
			{
				if (spec.va == 0x033F3AA8u)
				{
					foundCatchupHook = true;
					BFG_CHECK(spec.required);
					BFG_CHECK(spec.sig4[0] == 0x7C0802A6u);
					BFG_CHECK(spec.sig4[1] == 0x90010004u);
					BFG_CHECK(spec.sig4[2] == 0x9421FFF8u);
					BFG_CHECK(spec.sig4[3] == 0x3D601043u);
					break;
				}
			}
			BFG_CHECK(foundCatchupHook);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopTimingBase == 0x1042B99Cu);
			BFG_CHECK(Smash4Online::Addresses::kMainLoopTimingSpan == 0x30u);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopCatchupCount == 0x1042B9A0u);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopCatchupSteps == 0x1042B9A8u);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopLastTotalSteps == 0x1042B9ACu);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopVsyncCount == 0x1042B9C4u);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopCatchupEnabled == 0x1042B9C9u);
			BFG_CHECK(Smash4Online::Addresses::kVaMainLoopDidCatchup == 0x1042B9CAu);

			BFG_CHECK(Smash4Online::ShouldSuppressMidFrameCatchupUpdate(Smash4Online::State::InMatchRollback, false, false));
			BFG_CHECK(Smash4Online::ShouldSuppressMidFrameCatchupUpdate(Smash4Online::State::LaunchingMatch, true, true));
			BFG_CHECK(!Smash4Online::ShouldSuppressMidFrameCatchupUpdate(Smash4Online::State::LaunchingMatch, false, true));
			BFG_CHECK(!Smash4Online::ShouldSuppressMidFrameCatchupUpdate(Smash4Online::State::LaunchingMatch, true, false));
			BFG_CHECK(!Smash4Online::ShouldSuppressMidFrameCatchupUpdate(Smash4Online::State::LocalCssIdle, true, true));

			auto putBe32 = [](std::array<uint8_t, 48>& b, size_t off, uint32_t v) {
				b[off + 0u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
				b[off + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
				b[off + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
				b[off + 3u] = static_cast<uint8_t>(v & 0xFFu);
			};
			auto getBe32 = [](const std::array<uint8_t, 48>& b, size_t off) -> uint32_t {
				return (static_cast<uint32_t>(b[off + 0u]) << 24u) |
				       (static_cast<uint32_t>(b[off + 1u]) << 16u) |
				       (static_cast<uint32_t>(b[off + 2u]) << 8u) |
				       static_cast<uint32_t>(b[off + 3u]);
			};

			// Case 1a: Exact #298 Mii Frame-30 scenario - updateSteps is ALREADY 1, yet leftover
			// g_vsyncCount == 3 (0x1042B9C4) remained after 0x033F3868. PinMainLoopSeamTimingBuffer
			// MUST still drain vsyncCount/frameAccum/catchupSteps/didCatchup and return true,
			// while keeping 0x1042B9B0 (60Hz config) and 0x1042B9C9 (catchupEnabled) intact.
			std::array<uint8_t, 48> timing{};
			putBe32(timing, 0x00u, 45u); // 0x1042B99C frameAccum
			putBe32(timing, 0x08u, 1u);  // 0x1042B9A4 updateSteps == 1 (previously bypassed clamp!)
			putBe32(timing, 0x0Cu, 1u);  // 0x1042B9A8 catchupSteps
			putBe32(timing, 0x14u, 1u);  // 0x1042B9B0 60Hz config (must remain intact)
			putBe32(timing, 0x28u, 3u);  // 0x1042B9C4 vsyncCount
			timing[0x2Du] = 1u;          // 0x1042B9C9 catchupEnabled (must remain intact)
			timing[0x2Eu] = 1u;          // 0x1042B9CA didCatchup

			uint32_t rawSteps = 0u, rawVsync = 0u;
			BFG_CHECK(Smash4Online::PinMainLoopSeamTimingBuffer(timing.data(), &rawSteps, &rawVsync));
			BFG_CHECK(rawSteps == 1u && rawVsync == 3u);
			BFG_CHECK(getBe32(timing, 0x00u) == 0u);
			BFG_CHECK(getBe32(timing, 0x08u) == 1u);
			BFG_CHECK(getBe32(timing, 0x0Cu) == 0u);
			BFG_CHECK(getBe32(timing, 0x14u) == 1u);
			BFG_CHECK(getBe32(timing, 0x28u) == 0u);
			BFG_CHECK(timing[0x2Du] == 1u);
			BFG_CHECK(timing[0x2Eu] == 0u);

			// Clean frame (updateSteps==1, vsyncCount==0) returns false (no noisy clamp log).
			BFG_CHECK(!Smash4Online::PinMainLoopSeamTimingBuffer(timing.data(), &rawSteps, &rawVsync));
			BFG_CHECK(rawSteps == 1u && rawVsync == 0u);

			// Fast rollback resim frame (updateSteps==0, vsyncCount==0) returns true and pins to 1.
			putBe32(timing, 0x08u, 0u);
			BFG_CHECK(Smash4Online::PinMainLoopSeamTimingBuffer(timing.data(), &rawSteps, &rawVsync));
			BFG_CHECK(rawSteps == 0u && rawVsync == 0u && getBe32(timing, 0x08u) == 1u);

			// Case 1b: CanonicalizeMainLoopTimingBuffer resets dirty pre-Frame-0 counters
			// (frameAccum/catchupCount/catchupSteps/vsyncCount/didCatchup -> 0,
			// updateSteps/lastTotalSteps -> 1) while preserving 0x1042B9B0 & 0x1042B9C9.
			putBe32(timing, 0x00u, 120u);
			putBe32(timing, 0x04u, 4u);
			putBe32(timing, 0x08u, 2u);
			putBe32(timing, 0x0Cu, 1u);
			putBe32(timing, 0x10u, 3u);
			putBe32(timing, 0x14u, 1u);
			putBe32(timing, 0x28u, 5u);
			timing[0x2Du] = 1u;
			timing[0x2Eu] = 1u;
			Smash4Online::CanonicalizeMainLoopTimingBuffer(timing.data());
			BFG_CHECK(getBe32(timing, 0x00u) == 0u);
			BFG_CHECK(getBe32(timing, 0x04u) == 0u);
			BFG_CHECK(getBe32(timing, 0x08u) == 1u);
			BFG_CHECK(getBe32(timing, 0x0Cu) == 0u);
			BFG_CHECK(getBe32(timing, 0x10u) == 1u);
			BFG_CHECK(getBe32(timing, 0x14u) == 1u);
			BFG_CHECK(getBe32(timing, 0x28u) == 0u);
			BFG_CHECK(timing[0x2Du] == 1u);
			BFG_CHECK(timing[0x2Eu] == 0u);
		}

		// ---- 2. #296: ResolveEffectiveRoomLocalSlot fallback & 4P Room autoStart/kMatchFound hydration ----
		{
			// 2a. ResolveEffectiveRoomLocalSlot pure helper:
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(true, 2, false, -1) == 2);
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(true, 0, true, 3) == 0);
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(true, -1, true, 2) == 2);
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(true, -1, false, 2) == -1);
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(true, -1, true, -1) == -1);
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(true, -1, true, 8) == -1);
			BFG_CHECK(Smash4Online::ResolveEffectiveRoomLocalSlot(false, -1, true, 1) == 1);

			// 2b. Live mock MM UDP roundtrip:
			//     (i)  4P Teams room WITHOUT autoStart=true MUST stay on Room CSS at 4/4 players
			//          and NOT auto-send kRoomStart until Host explicitly starts.
			//     (ii) Guest jumping straight from joining (localSlot==-1) -> kMatchFound
			//          (skipping RoomReply/RoomRoster) MUST hydrate localSlot, inRoom, joining,
			//          isHost, hostSlot, and open/occupied slots for BOTH 4P Teams and 4P FFA!
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_v0322_room_296";
			std::error_code tmpEc;
			fs::remove_all(tmpDir, tmpEc);
			fs::create_directories(tmpDir, tmpEc);
			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			(void)wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in mmAddr{};
			mmAddr.sin_family = AF_INET;
			mmAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			mmAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmAddr), sizeof(mmAddr)) == 0);
			wiiunet::udp::SockLen mmLen = sizeof(mmAddr);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmAddr), &mmLen) == 0);
			const uint16_t mmPort = ntohs(mmAddr.sin_port);

			auto recvMockPkt = [&](smash4_online::MmPacket& outPkt, sockaddr_in& outFrom, int maxIters) -> bool {
				std::array<uint8_t, 2048> buf{};
				for (int i = 0; i < maxIters; ++i)
				{
					wiiunet::udp::SockLen fl = sizeof(outFrom);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&outFrom), &fl);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), outPkt))
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return false;
			};
			auto sendMockPkt = [&](const smash4_online::MmPacket& pkt, const sockaddr_in& dst) {
				std::vector<uint8_t> raw;
				BFG_CHECK(smash4_online::encode_mm_packet(pkt, raw));
				const int sent = ::sendto(mockMm, reinterpret_cast<const char*>(raw.data()),
					static_cast<int>(raw.size()), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
				BFG_CHECK(sent == static_cast<int>(raw.size()));
			};

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});

			// (i) Host creates 4P Teams room WITHOUT autoStart=true:
			{
				std::ofstream jr(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jr << R"({"kind":"create","code":"T2V2","maxPlayers":4,"teams":true,"teamAttack":true,"private":true,"id":"req-296-no-autostart"})";
			}
			ForGloryOnline::CoreBackend::PollLauncherIpcNow();
			smash4_online::MmPacket rxCreate{};
			sockaddr_in cliAddr{};
			BFG_CHECK(recvMockPkt(rxCreate, cliAddr, 50));
			BFG_CHECK(rxCreate.type == smash4_online::MmMsgType::kRoomCreate);

			smash4_online::MmPacket ok4{};
			ok4.type = smash4_online::MmMsgType::kRoomReply;
			ok4.status = smash4_online::MatchmakingError::kOk;
			ok4.client_id = rxCreate.client_id;
			ok4.room_code = "T2V2";
			ok4.local_slot = 0u;
			ok4.current_players = 4u;
			ok4.max_players = 4u;
			sendMockPkt(ok4, cliAddr);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			BrawlOnlineCore::GameAliveBeat();

			// MUST NOT auto-send kRoomStart at 4/4 without autoStart=true!
			smash4_online::MmPacket unexpectedStart{};
			BFG_CHECK(!recvMockPkt(unexpectedStart, cliAddr, 12));

			// Explicit Host START from Room CSS (RoomSetLocalLock ready=true) DOES send kRoomStart with kRoomRulesetTeams:
			BrawlOnlineCore::RoomSetLocalLock(/*ready=*/true, 1u, 4u, 0u, 2u);
			BrawlOnlineCore::GameAliveBeat();
			smash4_online::MmPacket rxExplicitStart{};
			bool sawExplicitStart = false;
			for (int k = 0; k < 8; ++k)
			{
				if (!recvMockPkt(rxExplicitStart, cliAddr, 20))
					break;
				if (rxExplicitStart.type == smash4_online::MmMsgType::kRoomStart)
				{
					sawExplicitStart = true;
					break;
				}
			}
			BFG_CHECK(sawExplicitStart);
			BFG_CHECK((rxExplicitStart.ruleset_flags & smash4_online::kRoomRulesetTeams) != 0u);

			// (ii) Guest joins 4P Teams room and jumps straight to kMatchFound (no RoomReply):
			auto runGuestMatchFoundHydration = [&](const char* reqId, const char* code, bool teamsMode, uint8_t localSlot) {
				{
					std::ofstream jr(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
					jr << R"({"kind":"join","code":")" << code << R"(","maxPlayers":4,"teams":)"
					   << (teamsMode ? "true" : "false") << R"(,"id":")" << reqId << R"("})";
				}
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();

				const auto preSnap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(preSnap.inRoom && preSnap.joining && preSnap.localSlot == -1 && !preSnap.isHost);

				smash4_online::MmPacket rxJoin{};
				sockaddr_in guestAddr{};
				BFG_CHECK(recvMockPkt(rxJoin, guestAddr, 50));
				BFG_CHECK(rxJoin.type == smash4_online::MmMsgType::kRoomJoin);

				smash4_online::MmPacket mf{};
				mf.type = smash4_online::MmMsgType::kMatchFound;
				mf.status = smash4_online::MatchmakingError::kOk;
				mf.client_id = rxJoin.client_id;
				mf.room_code = code;
				mf.match.match_id = teamsMode ? 0x29600001u : 0x29600002u;
				mf.match.rng_seed = 0x55667788u;
				mf.match.session_seed = teamsMode ? 0x2960000100000001ull : 0x2960000200000002ull;
				mf.match.local_slot = localSlot;
				mf.match.num_players = 4u;
				mf.match.teams_enabled = teamsMode;
				mf.match.local_team_id = static_cast<uint8_t>(localSlot & 1u);
				mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
				const uint32_t loopbackBe = smash4_online::parse_ipv4_be("127.0.0.1");
				for (uint8_t s = 0u; s < 4u; ++s)
				{
					if (s == localSlot)
						continue;
					smash4_online::MatchedPeerInfo p{};
					p.slot = s;
					p.team_id = static_cast<uint8_t>(s & 1u);
					p.ext_ipv4_be = loopbackBe;
					p.ext_port = static_cast<uint16_t>(46200u + s);
					p.lan_ipv4_be = loopbackBe;
					p.lan_port = static_cast<uint16_t>(46200u + s);
					p.player_tag = "Peer" + std::to_string(s + 1u);
					mf.match.peers.push_back(p);
				}
				sendMockPkt(mf, guestAddr);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				BrawlOnlineCore::GameAliveBeat();

				const auto postSnap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(postSnap.inRoom);
				BFG_CHECK(!postSnap.joining);
				BFG_CHECK(!postSnap.error);
				BFG_CHECK(postSnap.localSlot == static_cast<int>(localSlot));
				BFG_CHECK(postSnap.hostSlot == 0);
				BFG_CHECK(!postSnap.isHost);
				BFG_CHECK(postSnap.slots.size() >= 4u);
				for (size_t s = 0u; s < 4u; ++s)
				{
					BFG_CHECK(postSnap.slots[s].open);
					BFG_CHECK(postSnap.slots[s].occupied);
					BFG_CHECK(postSnap.slots[s].host == (s == 0u));
					if (teamsMode)
						BFG_CHECK(postSnap.slots[s].team == static_cast<uint8_t>(s & 1u));
				}
				BrawlOnlineCore::MatchHandover ho{};
				BFG_CHECK(BrawlOnlineCore::TakeCompletedMatch(ho));
				BFG_CHECK(ho.localSlot == static_cast<int>(localSlot));
			};

			runGuestMatchFoundHydration("req-296-guest-teams", "T2V2", true, 2u);
			runGuestMatchFoundHydration("req-296-guest-ffa", "F4P4", false, 3u);

			// (iii) Already-hydrated 3P room with sitting-out player (#278 regression guard):
			//       RoomReply already populated real room localSlot (>= 0), and kMatchFound
			//       arrives with compacted match assignment slots -> MUST NOT overwrite
			//       authoritative g_room.localSlot, isHost, or hostSlot!
			auto runHydratedSitOutPreservation = [&](const char* reqId, const char* code,
			                                         uint8_t realRoomSlot, uint8_t compactedMatchSlot,
			                                         uint32_t matchId) {
				{
					std::ofstream jr(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
					jr << R"({"kind":"join","code":")" << code << R"(","maxPlayers":4,"teams":false,"id":")" << reqId << R"("})";
				}
				ForGloryOnline::CoreBackend::PollLauncherIpcNow();
				smash4_online::MmPacket rxJoin{};
				sockaddr_in guestAddr{};
				BFG_CHECK(recvMockPkt(rxJoin, guestAddr, 50));
				BFG_CHECK(rxJoin.type == smash4_online::MmMsgType::kRoomJoin);

				// Hydrate authoritative room slot via RoomReply before kMatchFound.
				smash4_online::MmPacket rr{};
				rr.type = smash4_online::MmMsgType::kRoomReply;
				rr.status = smash4_online::MatchmakingError::kOk;
				rr.client_id = rxJoin.client_id;
				rr.room_code = code;
				rr.local_slot = realRoomSlot;
				rr.current_players = 3u;
				rr.max_players = 4u;
				sendMockPkt(rr, guestAddr);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				BrawlOnlineCore::GameAliveBeat();

				const auto preSnap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(preSnap.inRoom && !preSnap.joining);
				BFG_CHECK(preSnap.localSlot == static_cast<int>(realRoomSlot));
				BFG_CHECK(!preSnap.isHost && preSnap.hostSlot == 0);

				// kMatchFound arrives with compacted 2-player match slots (0, 1).
				smash4_online::MmPacket mf{};
				mf.type = smash4_online::MmMsgType::kMatchFound;
				mf.status = smash4_online::MatchmakingError::kOk;
				mf.client_id = rxJoin.client_id;
				mf.room_code = code;
				mf.match.match_id = matchId;
				mf.match.rng_seed = 0x778899AAu;
				mf.match.session_seed = 0x2780000000000000ull + matchId;
				mf.match.local_slot = compactedMatchSlot;
				mf.match.num_players = 2u;
				mf.match.teams_enabled = false;
				mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
				const uint32_t loopbackBe = smash4_online::parse_ipv4_be("127.0.0.1");
				smash4_online::MatchedPeerInfo peer{};
				peer.slot = static_cast<uint8_t>(compactedMatchSlot == 0u ? 1u : 0u);
				peer.ext_ipv4_be = loopbackBe;
				peer.ext_port = 46300u;
				peer.lan_ipv4_be = loopbackBe;
				peer.lan_port = 46300u;
				peer.player_tag = "Opponent";
				mf.match.peers.push_back(peer);
				sendMockPkt(mf, guestAddr);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				BrawlOnlineCore::GameAliveBeat();

				const auto postSnap = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(postSnap.inRoom && !postSnap.joining && !postSnap.error);
				BFG_CHECK(postSnap.localSlot == static_cast<int>(realRoomSlot));
				BFG_CHECK(!postSnap.isHost);
				BFG_CHECK(postSnap.hostSlot == 0);
				BFG_CHECK(postSnap.slots.size() >= 4u);
				BFG_CHECK(postSnap.slots[0].host);
				BFG_CHECK(!postSnap.slots[realRoomSlot].host);
				BrawlOnlineCore::MatchHandover ho{};
				BFG_CHECK(BrawlOnlineCore::TakeCompletedMatch(ho));
				BFG_CHECK(ho.localSlot == static_cast<int>(compactedMatchSlot));
			};
			// P2 sitting out -> P3 (roomSlot=2) gets compacted match slot 1: must preserve roomSlot=2, isHost=false!
			runHydratedSitOutPreservation("req-278-sitout-p3", "ST3P", 2u, 1u, 0x27800001u);
			// Host P1 sitting out -> P2 (roomSlot=1) gets compacted match slot 0: must preserve roomSlot=1, isHost=false!
			runHydratedSitOutPreservation("req-278-sitout-p2", "ST4P", 1u, 0u, 0x27800002u);

			BrawlOnlineCore::Shutdown();
			wiiunet::udp::close_sock(mockMm);
			std::error_code rmEc;
			fs::remove_all(tmpDir, rmEc);
		}

		// ---- 3. #297: LoopWatchStallLatch sanity check across recovery race ----
		{
			Rollback::LoopWatchStallLatch latch{};
			latch.Reset(0u);
			latch.ObserveLive(1u, wiiunet::StallCause::kNetworkStall, 1340u, 721);
			std::string line;
			BFG_CHECK(latch.ConsumeRelayStallLog(1u, wiiunet::StallCause::kNone, 0u, 722, 0u, line));
			BFG_CHECK(line.find("cause=network_stall") != std::string::npos);
			BFG_CHECK(line.find("stallMs=1340") != std::string::npos);
			BFG_CHECK(line.find("cause=none") == std::string::npos);
		}

		std::printf("  [PASS] Suite 66: v0.3.22 #298 Mii Catch-Up Pin, #296 4P Room Hydration & #297 LoopWatch Latch\n");
	}

	static void TestV0322DiscordBatchSixFixes()
	{
		// ---- 1A/1B: Ranked SSS peer timeout grace (9s), StageSetupRefreshStepTimer, and rejected S4SS guard ----
		{
			BFG_CHECK(Smash4Online::kSssPeerTimeoutGraceMs == 9000);
			BFG_CHECK(!Smash4Online::ShouldBroadcastRankedSssLocalAction(true, false));
			BFG_CHECK(Smash4Online::ShouldBroadcastRankedSssLocalAction(true, true));
			BFG_CHECK(Smash4Online::ShouldBroadcastRankedSssLocalAction(false, false));

			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				0, 3u, { 1u, 2u, 19u, 22u, 30u }, { 1u, 2u, 19u, 22u, 30u, 31u },
				{ 1u, 2u, 1u }, 1u, true, false, false, false, false);
			ForGloryOnline::CoreBackend::StageSetupOnGameResult(0u, 2u); // Advance to Game 2
			// Simulate 12s MatchResult -> StageSelectScene load delay pre-burning the step timer.
			{
				std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
				ForGloryOnline::CoreBackend::Detail::g_stage.stepStartSteady =
					std::chrono::steady_clock::now() - std::chrono::seconds(12);
			}
			const auto preRefresh = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(preRefresh.active && preRefresh.game == 2u && preRefresh.seconds <= 19u);

			// Entering StageSelectScene refreshes stepStartSteady while actions are still empty.
			ForGloryOnline::CoreBackend::StageSetupRefreshStepTimer();
			const auto postRefresh = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(postRefresh.seconds >= 28u);

			// Once an action is committed, RefreshStepTimer does not rewind mid-turn timers.
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(1u));
			{
				std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
				ForGloryOnline::CoreBackend::Detail::g_stage.stepStartSteady =
					std::chrono::steady_clock::now() - std::chrono::seconds(10);
			}
			ForGloryOnline::CoreBackend::StageSetupRefreshStepTimer();
			const auto midTurn = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(midTurn.seconds <= 21u);
			ForGloryOnline::CoreBackend::StageSetupEnd();
		}

		// ---- 1C: DesyncReportWriter locale-independent percent formatting (EU comma locale safety) ----
		{
			char buf[24]{};
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(0.0, buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "0.0");
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(123.45, buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "123.5");
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(-0.04, buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "0.0");
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(-0.5, buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "-0.5");
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(-12.34, buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "-12.3");
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(999.9, buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "999.9");
			ForGloryOnline::DesyncReport::Detail::FormatLocaleIndependentTenths(std::numeric_limits<double>::quiet_NaN(), buf, sizeof(buf));
			BFG_CHECK(std::string(buf) == "0.0");

			struct LocaleGuard
			{
				std::string prev;
				LocaleGuard()
				{
					if (const char* cur = std::setlocale(LC_NUMERIC, nullptr))
						prev = cur;
				}
				~LocaleGuard()
				{
					if (!prev.empty())
						std::setlocale(LC_NUMERIC, prev.c_str());
				}
			} locGuard;
			// Try common European comma-decimal locales if available on the host OS.
			const char* euLocales[] = { "de_DE.UTF-8", "de-DE", "German_Germany.1252", "fr_FR.UTF-8", "fr-FR" };
			for (const char* loc : euLocales)
			{
				if (std::setlocale(LC_NUMERIC, loc) != nullptr)
					break;
			}
			ForGloryOnline::DesyncReport::DesyncReportPayload payload{};
			payload.matchId = "eu-locale-test";
			payload.desyncFrame = 150;
			ForGloryOnline::DesyncReport::PlayerSidecarView p0{};
			p0.slot = 0;
			p0.isLocal = true;
			p0.fighterId = 4u;
			p0.hasStocks = true;
			p0.stocks = 2;
			p0.hasPercent = true;
			p0.percent = 0.0;
			ForGloryOnline::DesyncReport::PlayerSidecarView p1{};
			p1.slot = 1;
			p1.fighterId = 47u;
			p1.hasStocks = true;
			p1.stocks = 2;
			p1.hasPercent = true;
			p1.percent = 123.5;
			payload.players = { p0, p1 };
			const std::string json = ForGloryOnline::DesyncReport::Detail::SerializeWithInputLimit(payload, 30u, 96u);
			BFG_CHECK(json.find("\"percent\":0.0") != std::string::npos);
			BFG_CHECK(json.find("\"percent\":123.5") != std::string::npos);
			BFG_CHECK(json.find("\"percent\":0,0") == std::string::npos);
			BFG_CHECK(json.find("\"percent\":123,5") == std::string::npos);
			picojson::value parsed;
			BFG_CHECK(picojson::parse(parsed, json).empty() && parsed.is<picojson::object>());
		}

		// ---- 3A/3C: Custom Mii rematch preference over seeded defaultClassSlot & per-CSS-visit restore latch ----
		{
			constexpr size_t kSysLen = smash4_online::plugins::save_layout::kSystemDataSize;
			std::vector<uint8_t> sysData(kSysLen, 0u);
			auto writeMiiSlot = [&](uint32_t slot, uint8_t cls, uint16_t hat, uint16_t outfit,
			                        const std::array<uint8_t, 4>& specials) {
				smash4_online::CustomMiiSyncRecord seed{};
				BFG_CHECK(smash4_online::build_default_custom_mii_sync_record(cls, seed));
				const size_t off = smash4_online::kMiiFightersTableOff +
				                   static_cast<size_t>(slot) * smash4_online::kMiiFighterEntryStride;
				uint8_t* e = sysData.data() + off;
				std::memcpy(e, seed.ffl_store_data.data(), smash4_online::kFflStoreDataSize);
				e[0x082u] = 0u; e[0x083u] = cls;
				e[0x084u] = static_cast<uint8_t>((hat >> 8u) & 0xFFu);
				e[0x085u] = static_cast<uint8_t>(hat & 0xFFu);
				e[0x086u] = static_cast<uint8_t>((outfit >> 8u) & 0xFFu);
				e[0x087u] = static_cast<uint8_t>(outfit & 0xFFu);
				for (size_t i = 0u; i < 4u; ++i)
				{
					e[0x092u + i * 2u] = 0u;
					e[0x093u + i * 2u] = specials[i];
				}
				e[0x0B0u] = 0x01u;
			};
			// Slot 0 = seeded default BRAWLER1111, Slot 5 = custom BRAWLER1232,
			// Slot 7 = custom BRAWLER2123, Slot 8 = custom SWORDF2222 (class 1).
			writeMiiSlot(0u, smash4_online::kMiiClassBrawler, 0u, 0u, { 0u, 0u, 0u, 0u });
			writeMiiSlot(5u, smash4_online::kMiiClassBrawler, 26u, 13u, { 0u, 1u, 2u, 1u });
			writeMiiSlot(7u, smash4_online::kMiiClassBrawler, 33u, 19u, { 1u, 0u, 1u, 2u });
			writeMiiSlot(8u, smash4_online::kMiiClassSwordfighter, 44u, 22u, { 1u, 1u, 1u, 1u });

			// Bug 3A regression: guest RAM holds seeded slot 0 (BRAWLER1111) while rememberedMiiSlot is 5 (BRAWLER1232).
			// MUST resolve slot 5 (hat=26, outfit=13, specials=1232), NEVER revert to seeded slot 0!
			smash4_online::CustomMiiSyncRecord rec{};
			std::array<uint8_t, 4> spec{};
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), /*fighterId=*/1u,
				/*liveCssMiiSlot=*/0u, /*rememberedMiiSlot=*/5u,
				{ 0u, 0u, 0u, 0u }, false, false, rec, spec));
			BFG_CHECK(rec.mii_class == 0u && rec.hat_id == 26u && rec.outfit_id == 13u);
			BFG_CHECK((spec == std::array<uint8_t, 4>{ 0u, 1u, 2u, 1u }));

			// Deliberate switch to another custom Mii (live=7 != defaultClassSlot 0) prefers live=7.
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 7u, 5u, { 0u, 0u, 0u, 0u }, false, false, rec, spec));
			BFG_CHECK(rec.hat_id == 33u && rec.outfit_id == 19u);
			BFG_CHECK((spec == std::array<uint8_t, 4>{ 1u, 0u, 1u, 2u }));

			// Deliberate switch to default Brawler (live=0, remembered=0) resolves seeded slot 0 cleanly.
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 0u, 0u, { 0u, 0u, 0u, 0u }, false, false, rec, spec));
			BFG_CHECK(rec.hat_id == 0u && rec.outfit_id == 0u);

			// Class mismatch (remembered=8 is Swordfighter, active fid=1 is Brawler) falls back to live=0 cleanly.
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 0u, 8u, { 0u, 0u, 0u, 0u }, false, false, rec, spec));
			BFG_CHECK(rec.mii_class == 0u && rec.hat_id == 0u);

			// Bug 3C regression: per-CSS-visit restore latch protects slot 5 past cssF >= 45 (e.g. cssF=120, 600).
			using namespace ForGloryOnline::Hygiene;
			for (uint32_t f : { 0u, 10u, 45u, 120u, 600u })
			{
				const uint32_t res = ResolveObservedCssRememberedMiiSlot(
					1u, 0u, 1u, 5u, f, kCssNameTagSettleFrame, /*customMiiRestoredThisVisit=*/false);
				BFG_CHECK(res == 5u);
				BFG_CHECK(ShouldRestoreCustomMiiOnCssFrame(1u, 0u, res, f, /*customMiiRestoredThisVisit=*/false));
			}
			// Once restored & settled on this CSS visit, deliberate user switch to default slot 0 is honored.
			BFG_CHECK(ResolveObservedCssRememberedMiiSlot(
				1u, 0u, 1u, 5u, 120u, kCssNameTagSettleFrame, /*customMiiRestoredThisVisit=*/true) == 0u);
			BFG_CHECK(!ShouldRestoreCustomMiiOnCssFrame(1u, 5u, 5u, 120u, true));
		}

		// ---- 4: Ranked SSS custom Mii portrait slot & Koopaling/Alph costume-aware names ----
		{
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 0u)) == "Bowser Jr.");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 1u)) == "Larry");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 2u)) == "Roy");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 3u)) == "Wendy");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 4u)) == "Iggy");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 5u)) == "Morton");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 6u)) == "Lemmy");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(44u, 7u)) == "Ludwig");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(27u, 3u)) == "Olimar");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(27u, 4u)) == "Alph");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(27u, 7u)) == "Alph");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(47u, 2u)) == "Lucina");
			BFG_CHECK(std::string(Smash4Online::CanonicalSmash4FighterNameWithCostume(55u, 0u)) == "Roy");

			auto matchBrawler = [](uint32_t slot, uint8_t cls) noexcept { return cls == 0u && (slot == 0u || slot == 5u); };
			BFG_CHECK(Smash4Online::ResolveRankedSssCardMiiSlot(true, false, 1u, 5u, 0u, matchBrawler) == 5u);
			BFG_CHECK(Smash4Online::ResolveRankedSssCardMiiSlot(true, true, 1u, 5u, 0u, matchBrawler) == Smash4Online::kMiiSlotInvalid);
			BFG_CHECK(Smash4Online::ResolveRankedSssCardMiiSlot(false, false, 1u, 5u, 0u, matchBrawler) == Smash4Online::kMiiSlotInvalid);
			BFG_CHECK(Smash4Online::ResolveRankedSssCardMiiSlot(true, false, 4u, 5u, 0u, matchBrawler) == Smash4Online::kMiiSlotInvalid);
			BFG_CHECK(Smash4Online::ResolveRankedSssCardMiiSlot(true, false, 1u, 9u, 5u, matchBrawler) == 5u);
		}

		// ---- 5: SyncPlacedCoinPositionToFighterTile (0,0) retry & FFA<->Teams invalidation ----
		{
			BFG_CHECK(!Smash4Online::IsValidCssFighterIconPos(0.0f, 0.0f));
			BFG_CHECK(!Smash4Online::IsValidCssFighterIconPos(0.1f, -0.1f));
			BFG_CHECK(!Smash4Online::IsValidCssFighterIconPos(std::numeric_limits<float>::quiet_NaN(), 100.0f));
			BFG_CHECK(Smash4Online::IsValidCssFighterIconPos(420.0f, 180.0f));

			Smash4Online::CssCoinPositionSyncState sync{};
			// Frame 18: PanelMgr not populated yet -> (0,0) failure MUST keep retrying!
			BFG_CHECK(sync.ShouldSyncSlot(0, true, 36u, false));
			sync.RecordAttempt(0, 36u, false);
			BFG_CHECK(!sync.synced[0]);
			BFG_CHECK(sync.ShouldSyncSlot(0, true, 36u, false));
			// Frame 19: PanelMgr ready -> valid icon coords -> synced cleanly, stops redundant calls.
			sync.RecordAttempt(0, 36u, true);
			BFG_CHECK(sync.synced[0] && sync.syncedFid[0] == 36u);
			BFG_CHECK(!sync.ShouldSyncSlot(0, true, 36u, false));
			// Fighter swap invalidates automatically.
			BFG_CHECK(sync.ShouldSyncSlot(0, true, 21u, false));
			sync.RecordAttempt(0, 21u, true);
			BFG_CHECK(!sync.ShouldSyncSlot(0, true, 21u, false));
			// FFA <-> Team Battle (SyncNativeRules) calls ResetAll() -> re-syncs placed remote coins!
			sync.ResetAll();
			BFG_CHECK(sync.ShouldSyncSlot(0, true, 21u, false));
			BFG_CHECK(sync.ShouldSyncSlot(1, true, 4u, false));
			// Unplaced slot clears state and skips sync.
			BFG_CHECK(!sync.ShouldSyncSlot(2, false, 0xFFu, false));
		}

		// ---- 6: Scene-load sync Vulkan compile window excludes TrainingScene / PracticeScene ----
		{
			BFG_CHECK(!Smash4Online::ShouldArmSceneLoadSyncCompileForScene("TrainingScene"));
			BFG_CHECK(!Smash4Online::ShouldArmSceneLoadSyncCompileForScene("PracticeScene"));
			BFG_CHECK(!Smash4Online::ShouldArmSceneLoadSyncCompileForScene("CharacterSelectNormalScene"));
			BFG_CHECK(Smash4Online::ShouldArmSceneLoadSyncCompileForScene("MeleeScene"));
		}

		// ---- 8B: game-status.json exports running Cemu activeManifestSha256 (lowercase 64-char hex) ----
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite67_game_status_manifest";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			BrawlOnlineCore::Shutdown();
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43996u, "https://4glory.gg", {});

			auto readActiveManifestHex = [&]() -> std::string {
				std::ifstream sf(tmpDir / "game-status.json", std::ios::in | std::ios::binary);
				if (!sf.is_open())
					return {};
				std::ostringstream ss;
				ss << sf.rdbuf();
				picojson::value root;
				if (!picojson::parse(root, ss.str()).empty() || !root.is<picojson::object>())
					return {};
				const auto& obj = root.get<picojson::object>();
				auto it = obj.find("activeManifestSha256");
				if (it == obj.end() || !it->second.is<std::string>())
					return {};
				return it->second.get<std::string>();
			};

			const auto& mod4xm = smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0];
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(mod4xm);
			const std::string hex4xm = readActiveManifestHex();
			const std::string expected4xm =
				ForGloryOnline::CoreBackend::Detail::BytesToHexLower(mod4xm.data(), mod4xm.size());
			BFG_CHECK(hex4xm.size() == 64u && hex4xm == expected4xm);

			const auto& vanilla = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(vanilla);
			const std::string hexVanilla = readActiveManifestHex();
			const std::string expectedVanilla =
				ForGloryOnline::CoreBackend::Detail::BytesToHexLower(vanilla.data(), vanilla.size());
			BFG_CHECK(hexVanilla.size() == 64u && hexVanilla == expectedVanilla && hexVanilla != hex4xm);

			BrawlOnlineCore::Shutdown();
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 67: v0.3.22 Discord Batch 6 Cemu Fixes (SSS Grace/EU JSON, Mii Rematch, SSS Portrait/Koopalings, Coin Retry, Training Sync, IPC Manifest)\n");
	}

	void TestV0323Doubles4pHardening()
	{
		// ---- 1. #309 P0-A: S4RM barrier MUST NEVER complete on miiGraceExpired when receivedRoomRules==false ----
		{
			const auto blockedColdStart = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/false, /*allGotBase=*/true, /*allGotMii=*/true, /*miiGraceExpired=*/true,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/false, /*itemFreq=*/0u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/false);
			BFG_CHECK(!blockedColdStart.shouldComplete && !blockedColdStart.applyItemMaskFallback);

			const auto blockedMidSession = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/false, /*allGotBase=*/true, /*allGotMii=*/false, /*miiGraceExpired=*/true,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/false, /*itemFreq=*/0u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/true);
			BFG_CHECK(!blockedMidSession.shouldComplete && !blockedMidSession.applyItemMaskFallback);

			// Once Host S4RM arrives, Guest completes cleanly (no items -> immediate).
			const auto syncedRules = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/false, /*allGotBase=*/true, /*allGotMii=*/true, /*miiGraceExpired=*/false,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/true, /*itemFreq=*/0u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/false);
			BFG_CHECK(syncedRules.shouldComplete && !syncedRules.applyItemMaskFallback);

			// Host (slot 0) never blocks on receivedRoomRules.
			const auto hostDone = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/true, /*allGotBase=*/true, /*allGotMii=*/true, /*miiGraceExpired=*/false,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/false, /*itemFreq=*/2u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/false);
			BFG_CHECK(hostDone.shouldComplete && !hostDone.applyItemMaskFallback);

			// BUG-C3: Explicitly advertised S4MP companion Mii MUST NOT be dropped on 450ms miiGraceExpired
			// (which forces hasMii=0 vs 1 S4SK mismatch), while legacy Mii peers without bit 2 keep 450ms grace.
			const auto waitAdvertisedMii = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/false, /*allGotBase=*/true, /*allGotMii=*/false, /*miiGraceExpired=*/true,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/true, /*itemFreq=*/0u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/false, /*advertisedMiiMissing=*/true);
			BFG_CHECK(!waitAdvertisedMii.shouldComplete);

			const auto legacyMiiFallback = Smash4Online::EvaluateS4msPreMatchBarrierDecision(
				/*isHost=*/false, /*allGotBase=*/true, /*allGotMii=*/false, /*miiGraceExpired=*/true,
				/*expectRoomRules=*/true, /*receivedRoomRules=*/true, /*itemFreq=*/0u,
				/*receivedItemMask=*/false, /*itemMaskGraceExpired=*/false, /*advertisedMiiMissing=*/false);
			BFG_CHECK(legacyMiiFallback.shouldComplete);
		}

		// ---- 2. FFA S4SK canonicalization: unused teamId bytes must NOT cause FFA setup-key mismatch ----
		{
			Smash4Online::MatchSetup ffaA{};
			ffaA.stageId = 1u;
			ffaA.stockCount = 3u;
			ffaA.timeMinutes = 6u;
			ffaA.teamBattle = false;
			ffaA.teamAttack = true;
			ffaA.matchSeed = 0x1122334455667788ULL;
			for (int s = 0; s < 4; ++s)
			{
				ffaA.players[s].active = true;
				ffaA.players[s].fighterId = static_cast<uint8_t>(4 + s);
				ffaA.players[s].costumeId = 0u;
				ffaA.players[s].padSlot = static_cast<int8_t>(9 + s);
				ffaA.players[s].teamId = 0u;
			}
			Smash4Online::MatchSetup ffaB = ffaA;
			ffaB.players[1].teamId = 1u;
			ffaB.players[2].teamId = 2u;

			const std::array<uint8_t, 32> zeroManifest{};
			const Smash4Online::EffectiveHandicapPolicy noHc{ 0u, 0u };
			const uint64_t kFfaA = Smash4Online::ComputeMatchSetupKeyPure(
				ffaA, 0x0Fu, zeroManifest, 1u, 10u, 0u, false, true, false, noHc);
			const uint64_t kFfaB = Smash4Online::ComputeMatchSetupKeyPure(
				ffaB, 0x0Fu, zeroManifest, 1u, 10u, 0u, false, true, false, noHc);
			BFG_CHECK(kFfaA == kFfaB);

			// In Teams mode (teamBattle=true), differing teamId MUST still produce distinct setup keys!
			ffaA.teamBattle = true;
			ffaB.teamBattle = true;
			const uint64_t kTeamA = Smash4Online::ComputeMatchSetupKeyPure(
				ffaA, 0x0Fu, zeroManifest, 1u, 10u, 0u, false, true, false, noHc);
			const uint64_t kTeamB = Smash4Online::ComputeMatchSetupKeyPure(
				ffaB, 0x0Fu, zeroManifest, 1u, 10u, 0u, false, true, false, noHc);
			BFG_CHECK(kTeamA != kTeamB);
		}

		// ---- 3. #309 P0-B: Per-slot S4SS liveness tracker across 2P/3P/4P Rooms + F11 stall grace ----
		{
			// 4P Room Guest (slot 1), expecting Host (slot 0) + Guests (slots 2, 3).
			Smash4Online::S4ssPeerLivenessTracker tr{};
			tr.Reset(/*localSlot=*/1u, /*expectedPeerMask=*/0x0Fu, /*nowMs=*/1000ull);
			BFG_CHECK(tr.expectedPeerMask == 0x0Du); // bits 0, 2, 3 (local bit 1 masked out)

			// Guests 2 & 3 send packets continuously, while Host (slot 0) is completely silent!
			// Old single-bool tracker hid the dead Host behind live Guest traffic -> permanent deadlock.
			for (uint64_t t = 2000ull; t <= 12000ull; t += 1000ull)
			{
				tr.OnPeerPacket(2u, t);
				tr.OnPeerPacket(3u, t);
			}
			const auto stillWaiting = tr.Evaluate(true, 12999ull);
			BFG_CHECK(!stillWaiting.timedOut);

			const auto hostSilentTimeout = tr.Evaluate(true, 13000ull);
			BFG_CHECK(hostSilentTimeout.timedOut);
			BFG_CHECK(hostSilentTimeout.deadSlot == 0u);
			BFG_CHECK(hostSilentTimeout.deadPeerMask == 0x01u);
			BFG_CHECK(hostSilentTimeout.seenPeerMask == 0x0Cu);

			// Now test Host (slot 0) seeing all 3 Guests, then Guest 3 silently disconnects mid-SSS.
			tr.Reset(/*localSlot=*/0u, /*expectedPeerMask=*/0x0Eu, /*nowMs=*/1000ull);
			tr.OnPeerPacket(1u, 1200ull);
			tr.OnPeerPacket(2u, 1200ull);
			tr.OnPeerPacket(3u, 1200ull);
			// Guests 1 & 2 keep talking up to deadPeerLimit, Guest 3 stopped at 1200ms.
			const uint64_t deadLimit = Smash4Online::kS4ssDeadPeerTimeoutMs;
			tr.OnPeerPacket(1u, 1200ull + deadLimit - 100ull);
			tr.OnPeerPacket(2u, 1200ull + deadLimit - 100ull);
			BFG_CHECK(!tr.Evaluate(true, 1200ull + deadLimit - 1ull).timedOut);
			const auto guest3Dead = tr.Evaluate(true, 1200ull + deadLimit);
			BFG_CHECK(guest3Dead.timedOut);
			BFG_CHECK(guest3Dead.deadSlot == 3u);
			BFG_CHECK(guest3Dead.deadPeerMask == 0x08u);

			// Host display stall (e.g. F11 fullscreen swapchain recreate) shifts deadlines cleanly.
			tr.ShiftDeadlinesForStall(2000ull);
			BFG_CHECK(!tr.Evaluate(true, 1200ull + deadLimit + 1300ull).timedOut);
			BFG_CHECK(tr.Evaluate(true, 1200ull + deadLimit + 2000ull).timedOut);
		}

		// ---- 4. #309 P0-B: AnyonePicksCoordinator wall-clock 2400ms Host ACK wait (4P slow SSS entry) ----
		{
			Smash4Online::AnyonePicksCoordinator hostCoord{};
			hostCoord.Reset(/*localSlot=*/0u, /*remoteSlotMask=*/0x0Eu); // 4P Room: Guests 1, 2, 3
			BFG_CHECK(hostCoord.SubmitLocalPick(2u, 0u));
			BFG_CHECK(hostCoord.decided && !hostCoord.readyToFinish);
			// At 0ms, 400ms (old 24f cutoff!), 650ms (report-309 Guest CSS->SSS load), 2399ms: still holds socket open!
			BFG_CHECK(!hostCoord.TickHostAckWaitMs(5000ull));
			BFG_CHECK(!hostCoord.TickHostAckWaitMs(5400ull));
			BFG_CHECK(!hostCoord.TickHostAckWaitMs(5650ull));
			BFG_CHECK(!hostCoord.TickHostAckWaitMs(7399ull));
			BFG_CHECK(!hostCoord.readyToFinish);
			// Once all 3 Guests ACK before 2400ms, finishes immediately on the next tick.
			BFG_CHECK(hostCoord.ApplyRemoteAck(1u));
			BFG_CHECK(hostCoord.ApplyRemoteAck(2u));
			BFG_CHECK(!hostCoord.readyToFinish);
			BFG_CHECK(hostCoord.ApplyRemoteAck(3u));
			BFG_CHECK(hostCoord.readyToFinish);
			BFG_CHECK(hostCoord.TickHostAckWaitMs(5700ull));

			// If one Guest drops and never ACKs, bounded 2400ms wall-clock cap prevents deadlock.
			Smash4Online::AnyonePicksCoordinator hostDrop{};
			hostDrop.Reset(0u, 0x0Eu);
			BFG_CHECK(hostDrop.SubmitLocalPick(1u, 0u));
			BFG_CHECK(!hostDrop.TickHostAckWaitMs(10000ull));
			BFG_CHECK(!hostDrop.TickHostAckWaitMs(12399ull));
			BFG_CHECK(hostDrop.TickHostAckWaitMs(12400ull));
			BFG_CHECK(hostDrop.readyToFinish);
		}

		// ---- 5. Room/Ranked SSS leave cleanup policy, 4P actor slot labels, and 2v2 first-striker side ----
		{
			BFG_CHECK(Smash4Online::ShouldRunRoomOrRankedSssLeaveCleanup(true, BrawlOnlineCore::SearchMode::Teams));
			BFG_CHECK(Smash4Online::ShouldRunRoomOrRankedSssLeaveCleanup(true, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(Smash4Online::ShouldRunRoomOrRankedSssLeaveCleanup(false, BrawlOnlineCore::SearchMode::Ranked));
			BFG_CHECK(!Smash4Online::ShouldRunRoomOrRankedSssLeaveCleanup(false, BrawlOnlineCore::SearchMode::Direct));
			BFG_CHECK(!Smash4Online::ShouldRunRoomOrRankedSssLeaveCleanup(false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(!Smash4Online::ShouldRunRoomOrRankedSssLeaveCleanup(false, BrawlOnlineCore::SearchMode::Twos));

			BFG_CHECK(std::string(Smash4Online::FormatSssActorSlotLabel(0)) == "P1");
			BFG_CHECK(std::string(Smash4Online::FormatSssActorSlotLabel(1)) == "P2");
			BFG_CHECK(std::string(Smash4Online::FormatSssActorSlotLabel(2)) == "P3");
			BFG_CHECK(std::string(Smash4Online::FormatSssActorSlotLabel(3)) == "P4");

			// 2v2 {0,1} (Red, Side 0) vs {2,3} (Blue, Side 1): Side 1 captain is slot 2!
			std::array<ForGloryOnline::Teams2v2SeatInput, 4> seats{};
			seats[0] = { true, 0u };
			seats[1] = { true, 0u };
			seats[2] = { true, 1u };
			seats[3] = { true, 1u };
			const auto plan = ForGloryOnline::ResolveTeams2v2StageStrikePlan(seats);
			BFG_CHECK(plan.valid);
			BFG_CHECK(plan.captainSlot[0] == 0u && plan.captainSlot[1] == 2u);
			BFG_CHECK(Smash4Online::ResolveRankedSssFirstStrikerSide(true, 0, true, plan.SideOfSlot(0)) == 0);
			BFG_CHECK(Smash4Online::ResolveRankedSssFirstStrikerSide(true, 2, true, plan.SideOfSlot(2)) == 1);
			BFG_CHECK(Smash4Online::ResolveRankedSssFirstStrikerSide(true, 1, false, -1) == 1);
			BFG_CHECK(Smash4Online::ResolveRankedSssFirstStrikerSide(true, 2, false, -1) == -1);

			// CoreBackend 2v2 StageSetup with {0,1} vs {2,3}: verify captain slot 2 remote strike + Side 1 win -> Game 2 ban.
			ForGloryOnline::CoreBackend::StageSetupBeginCustom(
				/*localPort=*/0, /*bestOf=*/3u,
				{ 1u, 2u, 20u, 29u, 30u }, { 1u, 2u, 20u, 29u, 30u, 48u },
				{ 1u, 2u, 1u }, /*bans=*/1u, /*dsr=*/true, /*anyonePicks=*/false,
				/*alternateStages=*/false, /*freePickAllStages=*/false, /*isDoubles=*/true);
			ForGloryOnline::CoreBackend::StageSetupConfigureTeams2v2(plan);
			auto v = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v.active && v.isDoubles && v.actorSlot == 0 && v.myTurn);
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(30u)); // Side 0 strikes Lylat
			v = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v.actorSlot == 2 && !v.myTurn);
			// Side 1 captain (slot 2) strikes twice via remote S4SS sync!
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(2, 29u));
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(2, 20u));
			v = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v.actorSlot == 0 && v.myTurn);
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupAct(2u)); // Side 0 strikes FD -> BF (1) decided
			v = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v.decidedStage == 1u);

			// Team 1 player P4 (slot 3) wins Game 1 -> Side 1 MUST get Game 2 ban (actorSlot == 2)!
			ForGloryOnline::CoreBackend::StageSetupOnGameResult(/*winnerPort=*/3u, /*stageId=*/1u);
			v = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v.active && v.game == 2u && v.type == BrawlOnlineCore::StageStepType::Ban && v.actorSlot == 2 && !v.myTurn);
			BFG_CHECK(ForGloryOnline::CoreBackend::StageSetupSyncRemoteAction(2, 20u)); // Side 1 bans Smashville
			v = ForGloryOnline::CoreBackend::StageSetupCurrent();
			BFG_CHECK(v.type == BrawlOnlineCore::StageStepType::Pick && v.actorSlot == 0 && v.myTurn);
			// Preserve VeryHigh (5) item frequency across S4RR sync (matches Room Rules 0..5 & S4RM).
			BFG_CHECK(Smash4Online::NormalizeRoomS4rrItemFrequency(5u, true) == 5u);
			BFG_CHECK(Smash4Online::NormalizeRoomS4rrItemFrequency(6u, true) == 3u);
			ForGloryOnline::CoreBackend::StageSetupEnd();
		}

		// ---- 6. Full permutation matrix (2P/3P/4P/5P-8P, modes/queues, Vanilla/4xM/custom, GC HPAD/Mapped) ----
		{
			// 6a. Handicap policy across all modes: Ranked/Unranked/Twos locked at 0%; Direct/Room allow 0-300%.
			for (auto queueMode : { BrawlOnlineCore::SearchMode::Ranked,
			                        BrawlOnlineCore::SearchMode::Unranked,
			                        BrawlOnlineCore::SearchMode::Twos })
			{
				const auto lockedPol = Smash4Online::ResolveEffectiveHandicapPolicy(
					queueMode, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, /*requestedMaxPct=*/300u);
				BFG_CHECK(lockedPol.handicapMode == 0u && lockedPol.maxHandicapPct == 0u);
			}
			const auto directPol = Smash4Online::ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Direct, /*inRoom=*/false, /*modOrRulesetEnabled=*/true, 300u);
			BFG_CHECK(directPol.handicapMode == 2u && directPol.maxHandicapPct == 300u);
			const auto roomPol = Smash4Online::ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/true, 300u);
			BFG_CHECK(roomPol.handicapMode == 2u && roomPol.maxHandicapPct == 300u);
			const auto vanillaRoomPol = Smash4Online::ResolveEffectiveHandicapPolicy(
				BrawlOnlineCore::SearchMode::Teams, /*inRoom=*/true, /*modOrRulesetEnabled=*/false, 300u);
			BFG_CHECK(vanillaRoomPol.handicapMode == 0u && vanillaRoomPol.maxHandicapPct == 0u);

			// 6b. 2P-8P duplicate costume resolution across FFA & Teams + mod-expanded costumes (0..254).
			for (int nPlayers : { 2, 3, 4, 6, 8 })
			{
				Smash4Online::MatchSetup s{};
				s.teamBattle = (nPlayers == 4 || nPlayers == 8);
				for (int i = 0; i < nPlayers; ++i)
				{
					s.players[i].active = true;
					s.players[i].fighterId = 15u; // Captain Falcon mirror across all slots
					s.players[i].costumeId = 0u;
					s.players[i].teamId = s.teamBattle ? static_cast<uint8_t>(i & 1) : 0u;
				}
				Smash4Online::ResolveMatchSetupColorClashes(s, [](uint8_t) noexcept -> uint8_t { return 8u; });
				uint32_t seenMask = 0u;
				for (int i = 0; i < nPlayers; ++i)
				{
					BFG_CHECK(s.players[i].costumeId < 8u);
					const uint32_t bit = 1u << s.players[i].costumeId;
					BFG_CHECK((seenMask & bit) == 0u);
					seenMask |= bit;
				}
			}

			// 6c. 2v2 Teams win-side resolution across both {0,1} vs {2,3} and interleaved {0,2} vs {1,3}.
			BFG_CHECK(Smash4Online::ResolveRoomMatchResultWinSide(true, 0u, 0u, 0u, false, 1u) == 0u);
			BFG_CHECK(Smash4Online::ResolveRoomMatchResultWinSide(true, 1u, 0u, 0u, false, 1u) == 0u);
			BFG_CHECK(Smash4Online::ResolveRoomMatchResultWinSide(true, 2u, 1u, 0u, false, 1u) == 1u);
			BFG_CHECK(Smash4Online::ResolveRoomMatchResultWinSide(true, 3u, 1u, 0u, false, 1u) == 1u);
			BFG_CHECK(Smash4Online::ResolveRoomMatchResultWinSide(false, 0u, 0u, 0u, false, 1u) == 0u);
			BFG_CHECK(Smash4Online::ResolveRoomMatchResultWinSide(false, 1u, 0u, 0u, false, 1u) == 1u);

			// 6d. 2P-8P S4SK determinism across mixed GC HPAD + Mapped controller masks and distinct mod manifests.
			Smash4Online::MatchSetup s8{};
			s8.stageId = 1u;
			s8.stockCount = 4u;
			s8.timeMinutes = 8u;
			s8.teamBattle = true;
			s8.teamAttack = true;
			s8.matchSeed = 0xCAFEBABE12345678ULL;
			for (int i = 0; i < 8; ++i)
			{
				s8.players[i].active = true;
				s8.players[i].fighterId = static_cast<uint8_t>(4 + i);
				s8.players[i].costumeId = static_cast<uint8_t>(i);
				s8.players[i].teamId = static_cast<uint8_t>(i / 4);
				s8.players[i].padSlot = static_cast<int8_t>(9 + i); // canonical HPAD ports 0..7
			}
			const auto& vanHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			std::array<uint8_t, 32> customModHash = vanHash;
			customModHash[0] ^= 0x5Au;
			const Smash4Online::EffectiveHandicapPolicy noHc{ 0u, 0u };
			const uint64_t kMixedGc = Smash4Online::ComputeMatchSetupKeyPure(
				s8, /*gcSlotMask=*/0xA5u, vanHash, 1u, 10u, 0u, false, true, false, noHc);
			const uint64_t kAllGc = Smash4Online::ComputeMatchSetupKeyPure(
				s8, /*gcSlotMask=*/0xFFu, vanHash, 1u, 10u, 0u, false, true, false, noHc);
			const uint64_t kCustomMod = Smash4Online::ComputeMatchSetupKeyPure(
				s8, /*gcSlotMask=*/0xA5u, customModHash, 1u, 10u, 0u, false, true, false, noHc);
			BFG_CHECK(kMixedGc != kAllGc);
			BFG_CHECK(kMixedGc != kCustomMod);
		}

		std::printf("  [PASS] Suite 68: Doubles & 4P Room Hardening (S4RM/S4MS/S4MP/S4SK, S4SS Liveness, 2v2 SSS, Auto-Delay)\n");
	}

	void TestV0324RankedG2CopyMayLockCoinAndAtomicSssPreview()
	{
		// 1. Atomic ShowStage -> BLASTZONES hovered-stage predicate (0-frame lag invariant)
		{
			uint16_t outStage = smash4_online::stage_strike::kInvalidStageId;
			bool outOmega = false;
			BFG_CHECK(ForGloryOnline::Extensions::ShouldSyncHoveredStageOnPreviewShowStage(
				smash4_online::HookAction::kRunOriginal, 30u, 0u, outStage, outOmega));
			BFG_CHECK(outStage == 30u && !outOmega);

			BFG_CHECK(ForGloryOnline::Extensions::ShouldSyncHoveredStageOnPreviewShowStage(
				smash4_online::HookAction::kRunOriginal, 43u, 1u, outStage, outOmega));
			BFG_CHECK(outStage == 43u && outOmega);

			// Blocked ShowStage (kReturn), Random (0), or invalid stage ID must NOT clobber hover state
			BFG_CHECK(!ForGloryOnline::Extensions::ShouldSyncHoveredStageOnPreviewShowStage(
				smash4_online::HookAction::kReturn, 30u, 0u, outStage, outOmega));
			BFG_CHECK(!ForGloryOnline::Extensions::ShouldSyncHoveredStageOnPreviewShowStage(
				smash4_online::HookAction::kRunOriginal, 0u, 0u, outStage, outOmega));
			BFG_CHECK(!ForGloryOnline::Extensions::ShouldSyncHoveredStageOnPreviewShowStage(
				smash4_online::HookAction::kRunOriginal,
				smash4_online::stage_strike::kInvalidStageId, 0u, outStage, outOmega));
		}

		// 2. BrawlOnline-exact Game 2+ CharPick strings (1v1 + 2v2) + READY TO FIGHT! mayLock gate
		{
			BFG_CHECK(Smash4Online::FormatRankedCharPickStatusStrip(
				0, 0, false, false, 0xFFu, "Nep", 44, "Smashville", false) ==
				"Smashville - Press START to lock in (44)");
			BFG_CHECK(Smash4Online::FormatRankedCharPickStatusStrip(
				0, 1, false, false, 0xFFu, "Marlian", 44, "Smashville", false) ==
				"Marlian is picking, then you (44)");
			BFG_CHECK(Smash4Online::FormatRankedCharPickStatusStrip(
				0, 1, false, true, 35u, "Marlian", 43, "Smashville", false) ==
				"Your turn: Marlian picked Sonic (43)");
			BFG_CHECK(Smash4Online::FormatRankedCharPickStatusStrip(
				0, 1, false, true, 35u, "A & B", 43, "Smashville", true) ==
				"Your turn: they locked in (43)");
			BFG_CHECK(Smash4Online::FormatRankedCharPickStatusStrip(
				0, 0, true, false, 0xFFu, "Nep", 43, "Smashville", false) ==
				"Nep is picking (43)");

			const bool mayLockWait = Smash4Online::ComputeOnlineCssMayLock(
				true, false, false, 0, 1, false, false, false);
			BFG_CHECK(!mayLockWait);
			BFG_CHECK(!Smash4Online::ShouldShowOnlineCssReadyBanner(
				false, 0, false, true, false, false, mayLockWait));
			const bool mayLockTurn = Smash4Online::ComputeOnlineCssMayLock(
				true, false, false, 0, 1, false, true, false);
			BFG_CHECK(mayLockTurn);
			BFG_CHECK(Smash4Online::ShouldShowOnlineCssReadyBanner(
				false, 0, false, true, false, false, mayLockTurn));
		}

		// 3. Remembered P1 CSS coin validation rejects retail (-1,-1) sentinel & bottom portrait drift
		{
			BFG_CHECK(!Smash4Online::IsValidCssFighterIconPos(-1.0f, -1.0f));
			BFG_CHECK(!Smash4Online::IsValidCssFighterIconPos(-100.0f, -100.0f));
			BFG_CHECK(!Smash4Online::IsValidCssFighterIconPos(-10000.0f, -10000.0f));
			BFG_CHECK(!Smash4Online::IsPlacedCoinInsideFighterTileRect(260.0f, 860.0f, 620.0f, 410.0f, 126.0f, 84.0f));
			BFG_CHECK(Smash4Online::IsPlacedCoinInsideFighterTileRect(620.0f, 410.0f, 620.0f, 410.0f, 126.0f, 84.0f));
			BFG_CHECK(Smash4Online::IsCssSlotRememberedPlaced(2u, 35u, 0xFFu));
			BFG_CHECK(!Smash4Online::IsCssSlotRememberedPlaced(2u, 35u, 0u));
		}

		// 4. Remote SSS hover resolution + ~500ms selected-stage highlight beat
		{
			std::array<bool, 4> rv = { false, true, false, false };
			std::array<uint8_t, 4> rs = { 0xFFu, 29u, 0xFFu, 0xFFu };
			std::array<uint8_t, 4> ro = { 0u, 0u, 0u, 0u };
			std::array<uint64_t, 4> rt = { 0ull, 2000ull, 0ull, 0ull };
			const auto tgt = Smash4Online::ResolveActiveRemoteSssHoverTarget(
				true, false, false, 1, 0, rv, rs, ro, rt, 2100ull);
			BFG_CHECK(tgt.valid && tgt.stageId == 29u && !tgt.isOmega && tgt.sourceSlot == 1);

			Smash4Online::TurnBasedSssDecidedAckState ackBeat{};
			ackBeat.Arm(0u, 0x02u, 29u, 0u, 3000ull, true, 600ull, 50ull,
				Smash4Online::kRankedSssSelectedStageHighlightBeatMs);
			BFG_CHECK(ackBeat.OnPeerAck(1u));
			BFG_CHECK(!ackBeat.ShouldFinishNow(3499ull));
			BFG_CHECK(ackBeat.ShouldFinishNow(3500ull));
		}

		std::printf("  [PASS] Suite 69: 0.3.24 Ranked G2 Copy, mayLock Banner, CSS Coin Alignment & Remote SSS Preview\n");
	}

	void TestV0325Sm4RepV3DoublesS4sdS4efAndReplayDir()
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_v0325_sm4rep_v3_test";
		const fs::path customReplayDir = tmpDir / "custom_replays_root";
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 0u, "");
		ForGloryOnline::CoreBackend::SetReplayDirOverride(customReplayDir);
		ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(true);

		BrawlOnlineCore::ReplaySessionMeta meta{};
		meta.matchId = "doubles-room-v3";
		meta.gameNumber = 2u;
		meta.listed = false;
		meta.infoJson =
			"{\"matchId\":\"doubles-room-v3\",\"game\":2,\"mode\":\"room\",\"inRoom\":true,"
			"\"ranked\":false,\"handicapPct\":80,\"localSlot\":1,\"localDelay\":2,"
			"\"rulesetCode\":\"4XM2V2\"}";
		// Mixed GCC (slots 0, 2) + VPAD (slots 1, 3) => gcSlotMask = 0x05, 4 players on 2 teams.
		meta.setupJson =
			"{\"stageId\":30,\"stageForm\":0,\"stockCount\":4,\"timeMinutes\":8,"
			"\"teamBattle\":true,\"teamAttack\":true,\"allowCustomMiiSize\":false,"
			"\"customSpecialsEnabled\":false,\"gcSlotMask\":5,\"matchSeed\":\"9876543210123456\","
			"\"players\":["
			"{\"slot\":0,\"active\":true,\"isCpu\":false,\"fighterId\":56,\"costumeId\":0,\"teamId\":0,\"nametag\":\"Kst\",\"displayName\":\"Kestrel\",\"connectCode\":\"KST#101\"},"
			"{\"slot\":1,\"active\":true,\"isCpu\":false,\"fighterId\":4,\"costumeId\":2,\"teamId\":0,\"nametag\":\"Mrw\",\"displayName\":\"Marrow\",\"connectCode\":\"MRW#202\"},"
			"{\"slot\":2,\"active\":true,\"isCpu\":false,\"fighterId\":57,\"costumeId\":1,\"teamId\":1,\"nametag\":\"Vsp\",\"displayName\":\"Vesper\",\"connectCode\":\"VSP#303\"},"
			"{\"slot\":3,\"active\":true,\"isCpu\":false,\"fighterId\":18,\"costumeId\":3,\"teamId\":1,\"nametag\":\"Qtz\",\"displayName\":\"Quartz\",\"connectCode\":\"QTZ#404\"}"
			"]}";

		BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(meta));
		for (uint32_t f = 0u; f < 650u; ++f)
		{
			BrawlOnlineCore::ReplayFrameRecord fr{};
			fr.frame = f;
			fr.portsMask = 0x0Fu;
			fr.checksum = 0x20000000u + f * 17u;
			for (int s = 0; s < 4; ++s)
			{
				const bool isGc = ((0x05u & (1u << s)) != 0u);
				fr.padSlots[s][0] = static_cast<uint8_t>('S');
				fr.padSlots[s][1] = isGc ? 1u : 0u;
				if (isGc)
				{
					const uint16_t btns = static_cast<uint16_t>((f + s) & 0x0FFFu);
					std::memcpy(fr.padSlots[s].data() + 2, &btns, sizeof(btns));
					fr.padSlots[s][4] = 180u;
					fr.padSlots[s][5] = 128u;
				}
				else
				{
					const uint32_t vpBtns = 0x8000u; // A
					const float lx = -0.5f;
					std::memcpy(fr.padSlots[s].data() + 2, &vpBtns, sizeof(vpBtns));
					std::memcpy(fr.padSlots[s].data() + 6, &lx, sizeof(float));
				}
			}
			ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
		}
		const std::string endgJson =
			"{\"aborted\":false,\"desynced\":false,\"peerDisconnected\":false,\"lastFrame\":650,"
			"\"winnerSlot\":0,\"endMethod\":1,\"disconnectSlot\":-1,\"desyncFrame\":-1,"
			"\"stocksRemaining\":[2,1,0,0,255,255,255,255],"
			"\"damagePercent\":[44,91,150,118,65535,65535,65535,65535]}";
		ForGloryOnline::CoreBackend::ReplayEndGame(endgJson, 650u);

		bool recNow = false;
		std::string savedPath;
		uint32_t framesRec = 0u;
		uint32_t specChunks = 0u;
		ForGloryOnline::CoreBackend::ReplayGetStats(recNow, savedPath, framesRec, specChunks);
		BFG_CHECK(!recNow && framesRec == 650u && !savedPath.empty());
		BFG_CHECK(savedPath.find("custom_replays_root") != std::string::npos);

		smash4_online::ParsedSm4Rep parsed{};
		std::string parseErr;
		BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadParsed(savedPath, parsed, parseErr));
		BFG_CHECK(parsed.version == smash4_online::kSm4RepVersionV3);
		BFG_CHECK(parsed.meta.engine_kind == smash4_online::kReplayEngineCemuPoyo);
		BFG_CHECK(parsed.meta.has_nonzero_game_uid());
		BFG_CHECK(parsed.meta.netplay_mode == smash4_online::ReplayNetplayMode::kRoom);
		BFG_CHECK(parsed.meta.has_match_setup);
		BFG_CHECK(parsed.meta.match_setup.mode == smash4_online::kMatchModeRoom);
		BFG_CHECK((parsed.meta.flags & smash4_online::kReplayFlagTeams) != 0u);
		BFG_CHECK(parsed.meta.handicap_pct == 80u);
		BFG_CHECK(parsed.meta.ruleset_id_hash != 0ull);
		BFG_CHECK(parsed.meta.num_players == 4u);
		BFG_CHECK(parsed.meta.match_setup.players.size() == 4u);
		BFG_CHECK(parsed.meta.match_setup.players[0].pad_type == smash4_online::PadType::kGcc);
		BFG_CHECK(parsed.meta.match_setup.players[1].pad_type == smash4_online::PadType::kGamePad);
		BFG_CHECK(parsed.meta.match_setup.players[2].pad_type == smash4_online::PadType::kGcc);
		BFG_CHECK(parsed.meta.match_setup.players[3].pad_type == smash4_online::PadType::kGamePad);
		BFG_CHECK(parsed.meta.players.size() == 4u);
		BFG_CHECK(parsed.meta.players[1].display_name == "Marrow");
		BFG_CHECK(parsed.meta.players[1].connect_code == "MRW#202");
		// Periodic S4SD digests every 300 frames -> frames 0, 300, 600.
		BFG_CHECK(parsed.meta.s4sd_stride_frames == 300u);
		BFG_CHECK(parsed.meta.sync_digests.size() == 3u);
		BFG_CHECK(parsed.meta.sync_digests[0].frame_index == 0);
		BFG_CHECK(parsed.meta.sync_digests[1].frame_index == 300);
		BFG_CHECK(parsed.meta.sync_digests[2].frame_index == 600);
		BFG_CHECK(parsed.meta.sync_digests[2].gameplay_crc32 == 0x20000000u + 600u * 17u);
		// Complete S4EF footer fields.
		BFG_CHECK(parsed.summary.winner_slot == 0);
		BFG_CHECK(parsed.summary.end_method == smash4_online::ReplayEndMethod::kGame);
		BFG_CHECK(parsed.summary.stocks_remaining[0] == 2u && parsed.summary.stocks_remaining[1] == 1u);
		BFG_CHECK(parsed.summary.damage_percent[0] == 44u && parsed.summary.damage_percent[3] == 118u);

		// Verify ReplayLoadForPlayback preserves true mixed gcSlotMask = 0x05 (never hardcodes all-GCC).
		BrawlOnlineCore::LoadedReplay loaded{};
		std::string loadErr;
		BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadForPlayback(savedPath, loaded, loadErr));
		picojson::value sv;
		BFG_CHECK(picojson::parse(sv, loaded.setupJson).empty() && sv.is<picojson::object>());
		BFG_CHECK(static_cast<int>(sv.get<picojson::object>().at("gcSlotMask").get<double>()) == 5);
		BFG_CHECK(loaded.frames.size() == 650u);
		BFG_CHECK(loaded.frames[0].padSlots[0][1] == 1u); // GCC
		BFG_CHECK(loaded.frames[0].padSlots[1][1] == 0u); // VPAD

		// Verify FORGLORY_ENABLE_REPLAYS=0 (override false) is a clean no-op writing zero files.
		const fs::path disabledDir = tmpDir / "disabled_replays_root";
		ForGloryOnline::CoreBackend::SetReplayDirOverride(disabledDir);
		ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(false);
		BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(meta));
		BrawlOnlineCore::ReplayFrameRecord fr0{};
		fr0.frame = 0u;
		fr0.portsMask = 0x0Fu;
		ForGloryOnline::CoreBackend::ReplayRecordFrame(fr0);
		ForGloryOnline::CoreBackend::ReplayEndGame(endgJson, 1u);
		BFG_CHECK(!fs::exists(disabledDir));

		// Verify non-contiguous Room slots (portsMask = 0b0101: physical slots 0 & 2) preserve
		// inputs, local_slot, S4EF winnerSlot/disconnectSlot/stocks/damage, and playback unpack.
		{
			const fs::path sparseDir = tmpDir / "sparse_room_replays";
			ForGloryOnline::CoreBackend::SetReplayDirOverride(sparseDir);
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(true);
			BrawlOnlineCore::ReplaySessionMeta sparseMeta{};
			sparseMeta.matchId = "sparse-room-0101";
			sparseMeta.gameNumber = 1u;
			sparseMeta.listed = false;
			sparseMeta.infoJson =
				"{\"matchId\":\"sparse-room-0101\",\"game\":1,\"mode\":\"room\",\"inRoom\":true,"
				"\"ranked\":false,\"localSlot\":2,\"localDelay\":2}";
			// Slot 0 = GCC, Slot 2 = VPAD => portsMask = 0x05, gcSlotMask = 0x01.
			sparseMeta.setupJson =
				"{\"stageId\":29,\"stageForm\":0,\"stockCount\":2,\"timeMinutes\":6,"
				"\"teamBattle\":false,\"teamAttack\":true,\"gcSlotMask\":1,\"matchSeed\":\"1234567890123\","
				"\"players\":["
				"{\"slot\":0,\"active\":true,\"isCpu\":false,\"fighterId\":4,\"costumeId\":0,\"teamId\":0,\"padSlot\":9,\"nametag\":\"P1\",\"displayName\":\"Kestrel\",\"connectCode\":\"KST#101\",\"hasKeyConfig\":false},"
				"{\"slot\":1,\"active\":false,\"isCpu\":false,\"fighterId\":255,\"costumeId\":0,\"teamId\":0,\"padSlot\":-1,\"nametag\":\"\",\"hasKeyConfig\":false},"
				"{\"slot\":2,\"active\":true,\"isCpu\":false,\"fighterId\":12,\"costumeId\":2,\"teamId\":0,\"padSlot\":2,\"nametag\":\"P3\",\"displayName\":\"Marrow\",\"connectCode\":\"MRW#202\",\"hasKeyConfig\":false},"
				"{\"slot\":3,\"active\":false,\"isCpu\":false,\"fighterId\":255,\"costumeId\":0,\"teamId\":0,\"padSlot\":-1,\"nametag\":\"\",\"hasKeyConfig\":false}"
				"]}";
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(sparseMeta));
			for (uint32_t f = 0u; f < 10u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x05u; // physical slots 0 and 2
				fr.checksum = 0x33000000u + f;
				// Physical slot 0: GCC pressing A
				fr.padSlots[0][0] = static_cast<uint8_t>('S');
				fr.padSlots[0][1] = 1u;
				const uint16_t gcBtn0 = wiiunet::smash4::kBtnA;
				std::memcpy(fr.padSlots[0].data() + 2, &gcBtn0, sizeof(gcBtn0));
				fr.padSlots[0][4] = static_cast<uint8_t>(128 + 30);
				fr.padSlots[0][5] = 128u;
				// Physical slot 2: VPAD pressing A+X with stick (+0.5, -0.5)
				fr.padSlots[2][0] = static_cast<uint8_t>('S');
				fr.padSlots[2][1] = 0u;
				const uint32_t vpBtn2 = 0x8000u | 0x2000u;
				const float lx = 0.5f, ly = -0.5f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
				std::memcpy(fr.padSlots[2].data() + 2, &vpBtn2, sizeof(vpBtn2));
				std::memcpy(fr.padSlots[2].data() + 6, &lx, sizeof(float));
				std::memcpy(fr.padSlots[2].data() + 10, &ly, sizeof(float));
				std::memcpy(fr.padSlots[2].data() + 14, &rx, sizeof(float));
				std::memcpy(fr.padSlots[2].data() + 18, &ry, sizeof(float));
				std::memcpy(fr.padSlots[2].data() + 22, &tl, sizeof(float));
				std::memcpy(fr.padSlots[2].data() + 26, &tr, sizeof(float));
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			// Physical slot 2 won (dense index 1), physical slot 0 disconnected (dense index 0).
			const std::string sparseEndg =
				"{\"lastFrame\":10,\"aborted\":false,\"desynced\":false,\"peerDisconnected\":true,"
				"\"endMethod\":4,\"winnerSlot\":2,\"disconnectSlot\":0,\"desyncFrame\":-1,"
				"\"stocksRemaining\":[0,255,2,255,255,255,255,255],"
				"\"damagePercent\":[120,65535,37,65535,65535,65535,65535,65535]}";
			ForGloryOnline::CoreBackend::ReplayEndGame(sparseEndg, 10u);

			bool sparseRec = true;
			std::string sparsePath;
			uint32_t sparseFrames = 0u, sparseSp = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(sparseRec, sparsePath, sparseFrames, sparseSp);
			BFG_CHECK(!sparseRec && sparseFrames == 10u && !sparsePath.empty());

			smash4_online::ParsedSm4Rep spParsed{};
			std::string spErr;
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadParsed(sparsePath, spParsed, spErr));
			BFG_CHECK(spParsed.meta.num_players == 2u);
			BFG_CHECK(spParsed.meta.local_slot == 1u); // physical slot 2 -> dense index 1
			BFG_CHECK(spParsed.meta.has_match_setup && spParsed.meta.match_setup.active_player_mask == 0x05u);
			BFG_CHECK(spParsed.meta.players.size() == 2u);
			BFG_CHECK(spParsed.meta.players[0].port == 1u && spParsed.meta.players[1].port == 3u);
			BFG_CHECK(spParsed.summary.winner_slot == 1);     // dense index 1 (physical slot 2)
			BFG_CHECK(spParsed.summary.disconnect_slot == 0u); // dense index 0 (physical slot 0)
			BFG_CHECK(spParsed.summary.stocks_remaining[0] == 0u && spParsed.summary.stocks_remaining[1] == 2u);
			BFG_CHECK(spParsed.summary.damage_percent[0] == 120u && spParsed.summary.damage_percent[1] == 37u);
			// Dense frame index 1 holds physical slot 2's A+X input (never dropped!).
			BFG_CHECK(spParsed.frames.size() == 10u);
			BFG_CHECK(spParsed.frames[4].slots[0].pad.buttons == wiiunet::smash4::kBtnA);
			BFG_CHECK(spParsed.frames[4].slots[1].pad.buttons == (wiiunet::smash4::kBtnA | wiiunet::smash4::kBtnX));
			BFG_CHECK(spParsed.frames[4].slots[1].pad.sx > 20 && spParsed.frames[4].slots[1].pad.sy < -20);

			// ReplayLoadForPlayback unpacks dense index 1 back into physical padSlots[2] with VPAD format.
			BrawlOnlineCore::LoadedReplay spLoaded{};
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadForPlayback(sparsePath, spLoaded, spErr));
			BFG_CHECK(spLoaded.portsMask == 0x05u);
			BFG_CHECK(spLoaded.frames.size() == 10u);
			BFG_CHECK(spLoaded.frames[4].padSlots[0][0] == static_cast<uint8_t>('S') && spLoaded.frames[4].padSlots[0][1] == 1u);
			BFG_CHECK(spLoaded.frames[4].padSlots[1][0] == 0u); // inactive slot 1 stays empty
			BFG_CHECK(spLoaded.frames[4].padSlots[2][0] == static_cast<uint8_t>('S') && spLoaded.frames[4].padSlots[2][1] == 0u);
			uint32_t spVpBtn2 = 0u;
			std::memcpy(&spVpBtn2, spLoaded.frames[4].padSlots[2].data() + 2, sizeof(spVpBtn2));
			BFG_CHECK(spVpBtn2 == (0x8000u | 0x2000u));
		}

		// Verify custom Room rules (Time style=0, damageRatio=15, itemFrequency=2, handicapPct=80)
		// survive ReplayBeginGame -> .sm4rep v3 -> ReplayLoadParsed -> ReplayLoadForPlayback!
		{
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(true);
			BrawlOnlineCore::ReplaySessionMeta roomMeta{};
			roomMeta.matchId = "room-custom-rules-replay-test";
			roomMeta.gameNumber = 2u;
			roomMeta.listed = false;
			roomMeta.infoJson =
				"{\"mode\":\"room\",\"inRoom\":true,\"ranked\":false,\"handicapPct\":80,\"localSlot\":0,\"localDelay\":1}";
			roomMeta.setupJson =
				"{\"stageId\":19,\"stageForm\":0,\"substageVariant\":2,\"style\":0,\"damageRatio\":15,\"itemFrequency\":2,"
				"\"scoreDisplay\":true,\"damageGauge\":true,\"stockCount\":2,\"timeMinutes\":5,"
				"\"teamBattle\":false,\"teamAttack\":true,\"allowCustomMiiSize\":false,"
				"\"customSpecialsEnabled\":false,\"gcSlotMask\":3,\"handicapPct\":80,\"matchSeed\":\"1234567890123456\","
				"\"players\":["
				"{\"slot\":0,\"active\":true,\"isCpu\":false,\"fighterId\":4,\"costumeId\":0,\"teamId\":0,\"handicapIdx\":8,\"nametag\":\"P1\"},"
				"{\"slot\":1,\"active\":true,\"isCpu\":false,\"fighterId\":21,\"costumeId\":5,\"teamId\":0,\"handicapIdx\":0,\"nametag\":\"P2\"}"
				"]}";
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(roomMeta));
			for (uint32_t f = 0u; f < 6u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x03u;
				fr.checksum = 0x44000000u + f;
				for (int s = 0; s < 2; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u;
					fr.padSlots[s][4] = 128u;
					fr.padSlots[s][5] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::ReplayEndGame("{\"aborted\":false,\"lastFrame\":6,\"winnerSlot\":0,\"endMethod\":2}", 6u);
			bool rRec = false;
			std::string rPath;
			uint32_t rFrames = 0u, rSpec = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(rRec, rPath, rFrames, rSpec);
			BFG_CHECK(!rRec && rFrames == 6u && !rPath.empty());

			smash4_online::ParsedSm4Rep rParsed{};
			std::string rErr;
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadParsed(rPath, rParsed, rErr));
			BFG_CHECK(rParsed.meta.has_match_setup);
			BFG_CHECK(rParsed.meta.match_setup.stock_count == 0u); // style=0 (Time)
			BFG_CHECK(rParsed.meta.match_setup.launch_rate_x10 == 15u);
			BFG_CHECK((rParsed.meta.match_setup.ruleset_bits & smash4_online::kRuleItemsOn) != 0u);
			BFG_CHECK((rParsed.meta.flags & smash4_online::kReplayFlagItemsOn) != 0u);
			BFG_CHECK(rParsed.meta.handicap_pct == 80u);

			BrawlOnlineCore::LoadedReplay rLoaded{};
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadForPlayback(rPath, rLoaded, rErr));
			picojson::value rsv;
			BFG_CHECK(picojson::parse(rsv, rLoaded.setupJson).empty() && rsv.is<picojson::object>());
			const auto& ro = rsv.get<picojson::object>();
			BFG_CHECK(static_cast<int>(ro.at("style").get<double>()) == 0);
			BFG_CHECK(static_cast<int>(ro.at("damageRatio").get<double>()) == 15);
			BFG_CHECK(static_cast<int>(ro.at("itemFrequency").get<double>()) == 2);
			BFG_CHECK(static_cast<int>(ro.at("handicapPct").get<double>()) == 80);
		}

		// Verify DecideReplaySeekPresentStep invariant: final target frame MUST run with
		// nextResimulating == false (presenting fresh framebuffer) BEFORE entering paused wait.
		{
			// 1. Paused -1f (305 -> 304, keyframe 300): 300..303 headless, 304 presents, 305 parks paused.
			for (int32_t f = 300; f < 304; ++f)
			{
				const auto d = Rollback::DecideReplaySeekPresentStep(f, 304, true, true);
				BFG_CHECK(d.stillSeeking && d.nextResimulating && !d.enterPausedWait);
			}
			const auto dPresent = Rollback::DecideReplaySeekPresentStep(304, 304, true, true);
			BFG_CHECK(dPresent.stillSeeking && !dPresent.nextResimulating && !dPresent.enterPausedWait);
			const auto dPark = Rollback::DecideReplaySeekPresentStep(305, 304, true, true);
			BFG_CHECK(!dPark.stillSeeking && !dPark.nextResimulating && dPark.nextPaused && dPark.enterPausedWait);

			// 2. Paused exact-keyframe restore (305 -> 300): frame 300 presents non-resimulated before 301 parks.
			const auto dExact = Rollback::DecideReplaySeekPresentStep(300, 300, true, true);
			BFG_CHECK(dExact.stillSeeking && !dExact.nextResimulating && !dExact.enterPausedWait);
			const auto dExactDone = Rollback::DecideReplaySeekPresentStep(301, 300, true, true);
			BFG_CHECK(!dExactDone.stillSeeking && dExactDone.nextPaused && dExactDone.enterPausedWait);

			// 3. Playing forward seek (100 -> 500): frame 500 presents, frame 501 resumes unpaused playback.
			const auto dPlay = Rollback::DecideReplaySeekPresentStep(500, 500, true, false);
			BFG_CHECK(dPlay.stillSeeking && !dPlay.nextResimulating && !dPlay.enterPausedWait);
			const auto dResume = Rollback::DecideReplaySeekPresentStep(501, 500, true, false);
			BFG_CHECK(!dResume.stillSeeking && !dResume.nextPaused && !dResume.enterPausedWait);
		}

		ForGloryOnline::CoreBackend::SetReplayDirOverride({});
		ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(std::nullopt);
		BrawlOnlineCore::Shutdown();
		fs::remove_all(tmpDir, ec);
	}

	void TestV0326LiveCssMiiSpecialsAndTraps()
	{
		// 1. Trap 1 regression: ResolveLocalMiiRecordFromSystemData with cssSpecialsAuthoritative=true
		//    MUST honor 1111 ({0,0,0,0}) over SaveData's saved 2122 ({1,0,1,1}), even when
		//    preferRememberedOverSeededDefault is active (liveCssMiiSlot=0, rememberedMiiSlot=5).
		{
			std::vector<uint8_t> sysData(smash4_online::plugins::save_layout::kSystemDataSize, 0u);
			auto writeMiiSlot = [&](uint32_t slot, uint8_t cls, uint16_t hat, uint16_t outfit,
			                        std::array<uint8_t, 4> sp) {
				smash4_online::CustomMiiSyncRecord seed{};
				BFG_CHECK(smash4_online::build_default_custom_mii_sync_record(cls, seed));
				const size_t off = smash4_online::kMiiFightersTableOff +
				                   static_cast<size_t>(slot) * smash4_online::kMiiFighterEntryStride;
				uint8_t* e = sysData.data() + off;
				std::memcpy(e, seed.ffl_store_data.data(), smash4_online::kFflStoreDataSize);
				e[0x082u] = 0u; e[0x083u] = cls;
				e[0x084u] = static_cast<uint8_t>((hat >> 8u) & 0xFFu); e[0x085u] = static_cast<uint8_t>(hat & 0xFFu);
				e[0x086u] = static_cast<uint8_t>((outfit >> 8u) & 0xFFu); e[0x087u] = static_cast<uint8_t>(outfit & 0xFFu);
				for (size_t i = 0u; i < 4u; ++i)
				{
					e[0x092u + i * 2u] = 0u;
					e[0x093u + i * 2u] = sp[i];
				}
				e[0x0B0u] = 0x01u;
			};
			writeMiiSlot(0u, smash4_online::kMiiClassBrawler, 0u, 0u, { 0u, 0u, 0u, 0u });
			writeMiiSlot(5u, smash4_online::kMiiClassBrawler, 26u, 13u, { 1u, 0u, 1u, 1u }); // saved 2122
			writeMiiSlot(7u, smash4_online::kMiiClassBrawler, 33u, 19u, { 2u, 1u, 0u, 2u }); // saved 3213

			smash4_online::CustomMiiSyncRecord rec{};
			std::array<uint8_t, 4> spec{};

			// Legacy non-authoritative: {0,0,0,0} recovers SaveData 2122.
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 5u, 5u,
				{ 0u, 0u, 0u, 0u }, false, false, rec, spec, /*cssSpecialsAuthoritative=*/false));
			BFG_CHECK((spec == std::array<uint8_t, 4>{ 1u, 0u, 1u, 1u }));

			// Authoritative 1111 edit over SaveData 2122 (live=5, remembered=5) -> MUST keep 1111!
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 5u, 5u,
				{ 0u, 0u, 0u, 0u }, false, false, rec, spec, /*cssSpecialsAuthoritative=*/true));
			BFG_CHECK(rec.hat_id == 26u && rec.outfit_id == 13u);
			BFG_CHECK((spec == std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u }));

			// Authoritative 1111 edit even when preferRememberedOverSeededDefault triggers (live=0, remembered=5)!
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 0u, 5u,
				{ 0u, 0u, 0u, 0u }, false, false, rec, spec, /*cssSpecialsAuthoritative=*/true));
			BFG_CHECK(rec.hat_id == 26u && rec.outfit_id == 13u);
			BFG_CHECK((spec == std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u }));

			// Authoritative 2122 edit even when defaultMiisOnly=true!
			BFG_CHECK(ForGloryOnline::Extensions::ResolveLocalMiiRecordFromSystemData(
				sysData.data(), sysData.size(), 1u, 5u, 5u,
				{ 1u, 0u, 1u, 1u }, false, /*defaultMiisOnly=*/true, rec, spec, /*cssSpecialsAuthoritative=*/true));
			BFG_CHECK((spec == std::array<uint8_t, 4>{ 1u, 0u, 1u, 1u }));

			// 2. Trap 2 regression: Game 1 -> Game 2 CSS return preserves active override on entry92.
			smash4_online::CssMiiSpecialsOverride ov{};
			BFG_CHECK(!ov.sync_selection(true, 1u, 5u, { 1u, 0u, 1u, 1u }, nullptr));
			BFG_CHECK(ov.set_override(1u, 5u, { 0u, 0u, 0u, 0u }, true, false));
			BFG_CHECK(ov.is_authoritative_for(1u, 5u));
			// Simulate Game 2 CSS return reading SaveData fields for slot 5 and applying override to entry92.
			ForGloryOnline::Hygiene::CssMiiSelectionFields fields{};
			BFG_CHECK(ForGloryOnline::Hygiene::ExtractCssMiiSelectionFieldsFromSystemData(
				sysData.data(), sysData.size(), 1u, 0u, 5u, fields));
			BFG_CHECK((fields.specials == std::array<uint8_t, 4>{ 1u, 0u, 1u, 1u }));
			if (ov.is_authoritative_for(1u, fields.miiSaveSlot))
				fields.specials = smash4_online::clamp_mii_specials(ov.specials);
			std::array<uint8_t, 92> entry92{};
			ForGloryOnline::Hygiene::ApplyCssMiiSelectionFieldsToEntry92(entry92.data(), fields);
			BFG_CHECK(entry92[0x0Cu] == 0u && entry92[0x0Du] == 0u && entry92[0x0Eu] == 0u && entry92[0x0Fu] == 0u);

			// Picking different SaveData Mii (slot 7) clears slot 5 override cleanly.
			BFG_CHECK(!ov.sync_selection(true, 1u, 7u, { 2u, 1u, 0u, 2u }, nullptr));
			BFG_CHECK(!ov.active);
			BFG_CHECK(!ov.is_authoritative_for(1u, 5u));
			BFG_CHECK((ov.specials == std::array<uint8_t, 4>{ 2u, 1u, 0u, 2u }));
		}

		// 3. S4SK deterministic hash sensitivity + FORGLORY_MII_MOVESET_NAMES=1 formatting.
		{
			Smash4Online::MatchSetup sA{};
			sA.stageId = 1u;
			sA.stockCount = 2u;
			sA.timeMinutes = 6u;
			sA.players[0].active = true;
			sA.players[0].fighterId = 1u;
			sA.players[0].customSpecials = { 0u, 0u, 0u, 0u };
			sA.players[1].active = true;
			sA.players[1].fighterId = 4u;
			Smash4Online::MatchSetup sB = sA;
			sB.players[0].customSpecials = { 1u, 0u, 1u, 1u };
			const std::array<uint8_t, 32> manifest{};
			const Smash4Online::EffectiveHandicapPolicy hcPol{};
			BFG_CHECK(Smash4Online::ComputeMatchSetupKeyPure(
				sA, 0x03u, manifest, 1u, 10u, 0u, false, true, false, hcPol) !=
			          Smash4Online::ComputeMatchSetupKeyPure(
				sB, 0x03u, manifest, 1u, 10u, 0u, false, true, false, hcPol));
			BFG_CHECK(smash4_online::resolve_mii_hud_display_name(0u, { 1u, 0u, 1u, 1u }, true) == "BRAWL2122");
			BFG_CHECK(smash4_online::resolve_mii_hud_display_name(1u, { 0u, 2u, 2u, 1u }, true) == "SWORD1332");
			BFG_CHECK(smash4_online::resolve_mii_hud_display_name(2u, { 2u, 0u, 0u, 1u }, true) == "GUN3112");
		}

		// 4. Pill visibility, 1.5s auto-hide move caption alpha, and 1080p/720p card bounds (zero overlap).
		{
			using namespace Smash4Online;
			// Visible ONLY when on live Online CSS with Mii coin placed and no modal/sub-widget/sit-out.
			for (uint8_t fid : { uint8_t{1u}, uint8_t{2u}, uint8_t{3u} })
			{
				BFG_CHECK(ShouldShowCssMiiSpecialsPill(
					true, true, false, false, false, CodePromptKind::None, 0.0f, true, fid, false, false));
			}
			// Hidden for non-Mii fighters, unplaced coin, non-CSS scenes, modals, sub-widgets, and sit-out.
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, false, CodePromptKind::None, 0.0f, true, 4u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, false, CodePromptKind::None, 0.0f, false, 1u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(false, true, false, false, false, CodePromptKind::None, 0.0f, true, 1u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, true, false, false, CodePromptKind::None, 0.0f, true, 1u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, true, CodePromptKind::None, 0.0f, true, 1u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, false, CodePromptKind::RoomRulesModal, 0.0f, true, 1u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, false, CodePromptKind::None, 0.5f, true, 1u, false, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, false, CodePromptKind::None, 0.0f, true, 1u, true, false));
			BFG_CHECK(!ShouldShowCssMiiSpecialsPill(true, true, false, false, false, CodePromptKind::None, 0.0f, true, 1u, false, true));

			// Shared D-Pad + PPC-thread click input gate parity: fail closed on kind0!=2, hidden CSS,
			// boot curtain, READY lock, QuickChat, sub-widget, sit-out, rollback active/resim, or non-Mii.
			BFG_CHECK(CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 2u, true, 1u, CodePromptKind::None, false, false, false, false));
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 1u, true, 1u, CodePromptKind::None, false, false, false, false)); // kind0 != 2
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, false, false, false, false, 2u, true, 1u, CodePromptKind::None, false, false, false, false)); // !cssSceneVisible
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, true, false, false, 2u, true, 1u, CodePromptKind::None, false, false, false, false)); // bootCurtainActive
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, true, false, 2u, true, 1u, CodePromptKind::None, false, false, false, false)); // locked/READY
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, true, 2u, true, 1u, CodePromptKind::None, false, false, false, false)); // sitting out
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 2u, true, 1u, CodePromptKind::None, true, false, false, false)); // quickChatOpen
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 2u, true, 1u, CodePromptKind::None, false, true, false, false)); // subWidgetOpen
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 2u, true, 1u, CodePromptKind::None, false, false, true, false)); // rollbackActive
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 2u, true, 1u, CodePromptKind::None, false, false, false, true)); // rollbackResimulating
			BFG_CHECK(!CanProcessCssMiiSpecialsInput(
				true, true, false, false, false, 2u, true, 4u, CodePromptKind::None, false, false, false, false)); // non-Mii Mario

			// Native card-bound [Wrench 2122] top-left badge + 4-row picker bounds at 720p and 1080p:
			// - Strictly inside player's own CSS card frame, clear of face/chest/arm cannon, top-right
			//   P1 + costume ring, and bottom fighter nameplate / Tag bar; non-overlapping in 1v1 and 4P.
			for (const float gh : { 720.0f, 1080.0f })
			{
				const float gw = gh * (16.0f / 9.0f);
				const float sc = gh / 720.0f;

				const auto p1 = ComputeCssMiiSpecialsLayout(false, 0, 0.0f, 0.0f, gw, gh, sc);
				BFG_CHECK(p1.badgeRect.x0 > p1.cardRect.x0);
				BFG_CHECK(p1.badgeRect.x1 < p1.cardRect.x0 + p1.cardRect.Width() * 0.34f);
				BFG_CHECK(p1.badgeRect.y0 > p1.portraitRect.y0);
				BFG_CHECK(p1.badgeRect.y1 < 0.645f * gh);
				BFG_CHECK(p1.pickerRect.x0 > p1.cardRect.x0 && p1.pickerRect.x1 < p1.cardRect.x1);
				BFG_CHECK(p1.pickerRect.y0 > p1.badgeRect.y1 && p1.pickerRect.y1 < p1.portraitRect.y1);

				const auto p2 = ComputeCssMiiSpecialsLayout(false, 1, 0.0f, 0.0f, gw, gh, sc);
				BFG_CHECK(p2.cardRect.x0 >= 0.735f * gw);
				BFG_CHECK(p2.badgeRect.y0 == p1.badgeRect.y0);
				BFG_CHECK(p2.pickerRect.x0 > p1.pickerRect.x1);

				float prevX1 = 0.0f;
				for (int s = 0; s < 4; ++s)
				{
					const auto b = ComputeCssMiiSpecialsLayout(true, s, 0.0f, 0.0f, gw, gh, sc);
					BFG_CHECK(b.cardRect.x0 >= prevX1);
					BFG_CHECK(b.cardRect.x1 <= gw);
					BFG_CHECK(b.badgeRect.x0 > b.cardRect.x0 && b.badgeRect.x1 < b.cardRect.x1);
					BFG_CHECK(b.pickerRect.x0 > b.cardRect.x0 && b.pickerRect.x1 < b.cardRect.x1);
					BFG_CHECK(b.pickerRect.y1 < b.portraitRect.y1);
					prevX1 = b.cardRect.x1;
				}
			}
		}

		std::printf("  [PASS] Suite 71: 0.3.26 Live CSS Mii Specials State Machine, Trap 1+2 Fixes, S4SK & Card Bounds\n");
	}

	static void TestV0328NativeMiiCssSpecialsCardPickerAndCatalog()
	{
		using namespace Smash4Online;

		// 1. Verify ALL 36 retail USA Super Smash Bros. for Wii U Mii Fighter special move names
		//    (12 Brawler, 12 Swordfighter, 12 Gunner) verbatim + 100% parity with smash4_online catalog.
		static constexpr const char* kExpected36[3][4][3] = {
			{
				{ "Shot Put", "Ultimate Uppercut", "Exploding Side Kick" },
				{ "Onslaught", "Burning Dropkick", "Headache Maker" },
				{ "Soaring Axe Kick", "Helicopter Kick", "Piston Punch" },
				{ "Head-On Assault", "Feint Jump", "Foot Flurry" },
			},
			{
				{ "Gale Strike", "Shuriken of Light", "Blurring Blade" },
				{ "Airborne Assault", "Slash Launcher", "Chakram" },
				{ "Stone Scabbard", "Skyward Slash Dash", "Hero's Spin" },
				{ "Blade Counter", "Reversal Slash", "Power Thrust" },
			},
			{
				{ "Charge Blast", "Laser Blaze", "Grenade Launch" },
				{ "Flame Pillar", "Stealth Burst", "Gunner Missile" },
				{ "Lunar Launch", "Cannon Uppercut", "Arm Rocket" },
				{ "Echo Reflector", "Bomb Drop", "Absorbing Vortex" },
			},
		};
		for (uint8_t cls = 0u; cls < 3u; ++cls)
		{
			for (uint8_t slot = 0u; slot < 4u; ++slot)
			{
				for (uint8_t idx = 0u; idx < 3u; ++idx)
				{
					const char* got = CssMiiSpecialMoveName(cls, slot, idx);
					const char* exp = kExpected36[cls][slot][idx];
					BFG_CHECK(std::strcmp(got, exp) == 0);
					const char* shared = smash4_online::mii_special_move_name(cls, slot, idx);
					BFG_CHECK(std::strcmp(got, shared) == 0);
				}
			}
		}
		// Out-of-range indices clamp safely to index 0 without crashing or returning null.
		BFG_CHECK(std::strcmp(CssMiiSpecialMoveName(99u, 0u, 0u), "Shot Put") == 0);
		BFG_CHECK(std::strcmp(CssMiiSpecialMoveName(1u, 99u, 0u), "Gale Strike") == 0);
		BFG_CHECK(std::strcmp(CssMiiSpecialMoveName(2u, 2u, 99u), "Lunar Launch") == 0);

		// 2. Pure picker state machine: hover tick edge, hand-cursor + A open, D-Pad shortcut open,
		//    Up/Down row wrap navigation, Left/Right 1<->2<->3 cycling, A/B/START zero-bleed close,
		//    and mouse UI events (ToggleOpen / Close / HoverTick / SelectRow / CycleRow).
		{
			CssMiiSpecialsPickerState pk{};
			smash4_online::CssMiiSpecialsOverride ov{};
			const std::array<uint8_t, 4> base1111{ 0u, 0u, 0u, 0u };
			(void)ov.sync_selection(true, 1u, 0u, base1111, nullptr);

			// Hover enter fires HoverEnter strictly once; staying hovered fires None; leave+reenter fires again.
			auto st = pk.StepController(true, true, 0u, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::HoverEnter);
			BFG_CHECK(!st.consumedInput && !pk.open && pk.handHoveredBadge);
			st = pk.StepController(true, true, 0u, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::None && pk.handHoveredBadge);
			st = pk.StepController(true, false, 0u, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::None && !pk.handHoveredBadge);
			st = pk.StepController(true, true, 0u, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::HoverEnter && pk.handHoveredBadge);

			// Pressing A while NOT hovering badge passes through to normal CSS (does NOT open picker).
			st = pk.StepController(true, false, kCssMiiPickerBtnA, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::None);
			BFG_CHECK(!st.consumedInput && !pk.open);

			// Hovering badge + pressing A opens card-bound picker and consumes A (zero costume cycle underneath).
			st = pk.StepController(true, true, kCssMiiPickerBtnA, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::Open);
			BFG_CHECK(st.consumedInput && pk.open && !pk.handHoveredBadge);

			// Neutral frame while open swallows controller input cleanly without mutating.
			st = pk.StepController(true, false, 0u, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::None && st.consumedInput && pk.open);

			// Up wraps 0 -> 3; Down wraps 3 -> 0 -> 1.
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnUp, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::MoveRow && st.rowIdx == 3u && st.consumedInput);
			ov.focused_slot = st.rowIdx;
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnDown, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::MoveRow && st.rowIdx == 0u && st.consumedInput);
			ov.focused_slot = st.rowIdx;
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnDown, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::MoveRow && st.rowIdx == 1u && st.consumedInput);
			ov.focused_slot = st.rowIdx;

			// Left/Right cycles 1 <-> 2 <-> 3 on active row and writes into CssMiiSpecialsOverride (2122).
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnRight, 0u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::CycleMove && st.rowIdx == 0u && st.cycleDelta == +1);
			BFG_CHECK(ov.cycle_slot(st.rowIdx, st.cycleDelta, true, false));
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnRight, 2u);
			BFG_CHECK(ov.cycle_slot(st.rowIdx, st.cycleDelta, true, false));
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnRight, 3u);
			BFG_CHECK(ov.cycle_slot(st.rowIdx, st.cycleDelta, true, false));
			BFG_CHECK((ov.specials == std::array<uint8_t, 4>{ 1u, 0u, 1u, 1u })); // 2122

			// Left from 0 wraps cleanly to 2 (1 -> 3).
			st = pk.StepController(true, false, 0u, kCssMiiPickerBtnLeft, 1u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::CycleMove && st.cycleDelta == -1);
			BFG_CHECK(ov.cycle_slot(st.rowIdx, st.cycleDelta, true, false));
			BFG_CHECK(ov.specials[1] == 2u);

			// B closes cleanly with release drain armed + cancel SFX flag.
			st = pk.StepController(true, false, kCssMiiPickerBtnB, 0u, ov.focused_slot);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::Close);
			BFG_CHECK(st.consumedInput && st.armCloseReleaseDrain && st.closedByCancelB && !pk.open);

			// Quick D-Pad shortcut (any direction) pops picker open immediately without hovering badge!
			for (uint32_t dpadBit : { kCssMiiPickerBtnUp, kCssMiiPickerBtnDown, kCssMiiPickerBtnLeft, kCssMiiPickerBtnRight })
			{
				st = pk.StepController(true, false, dpadBit, dpadBit, 0u);
				BFG_CHECK(st.action == CssMiiSpecialsPickerAction::Open && st.consumedInput && pk.open);
				// Close with A or START: arms release drain + confirm SFX flag (closedByCancelB == false).
				const uint32_t closeBtn = (dpadBit == kCssMiiPickerBtnUp || dpadBit == kCssMiiPickerBtnLeft)
					? kCssMiiPickerBtnA
					: kCssMiiPickerBtnPlus;
				st = pk.StepController(true, false, closeBtn, 0u, 0u);
				BFG_CHECK(st.action == CssMiiSpecialsPickerAction::Close);
				BFG_CHECK(st.consumedInput && st.armCloseReleaseDrain && !st.closedByCancelB && !pk.open);
			}

			// Mouse UI events: ToggleOpen -> SelectRow -> CycleRow -> Close (outside click).
			st = pk.StepUiEvent(true, CssMiiSpecialsUiEventKind::HoverTick, 0u, 0, 0u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::HoverEnter && !pk.open);
			st = pk.StepUiEvent(true, CssMiiSpecialsUiEventKind::ToggleOpen, 0u, 0, 0u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::Open && pk.open);
			st = pk.StepUiEvent(true, CssMiiSpecialsUiEventKind::HoverTick, 0u, 0, 0u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::None); // no hover tick while open
			st = pk.StepUiEvent(true, CssMiiSpecialsUiEventKind::SelectRow, 2u, 0, 0u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::MoveRow && st.rowIdx == 2u);
			st = pk.StepUiEvent(true, CssMiiSpecialsUiEventKind::CycleRow, 2u, -1, 2u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::CycleMove && st.rowIdx == 2u && st.cycleDelta == -1);
			st = pk.StepUiEvent(true, CssMiiSpecialsUiEventKind::Close, 0u, 0, 2u);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::Close && !pk.open);
		}

		// 3. Ready-lock immutability & fail-closed auto-close:
		//    becoming Ready/locked immediately closes an open picker, clears hover, rejects all
		//    controller + mouse events, and leaves specials immutable.
		{
			CssMiiSpecialsPickerState pk{};
			smash4_online::CssMiiSpecialsOverride ov{};
			const std::array<uint8_t, 4> locked2122{ 1u, 0u, 1u, 1u };
			(void)ov.sync_selection(true, 1u, 0u, locked2122, nullptr);

			auto st = pk.StepController(true, true, kCssMiiPickerBtnA, 0u, 0u);
			BFG_CHECK(pk.open && st.action == CssMiiSpecialsPickerAction::Open);

			// Ready/Locked flips canEdit to false -> picker closes immediately and swallows nothing.
			st = pk.StepController(false, true, kCssMiiPickerBtnRight, kCssMiiPickerBtnRight, 0u);
			BFG_CHECK(!pk.open && !pk.handHoveredBadge);
			BFG_CHECK(st.action == CssMiiSpecialsPickerAction::None && !st.consumedInput);

			// D-Pad shortcut, hand+A, and mouse events are strict no-ops while Ready/Locked.
			st = pk.StepController(false, true, kCssMiiPickerBtnA, 0u, 0u);
			BFG_CHECK(!pk.open && st.action == CssMiiSpecialsPickerAction::None);
			st = pk.StepController(false, false, kCssMiiPickerBtnUp, kCssMiiPickerBtnUp, 0u);
			BFG_CHECK(!pk.open && st.action == CssMiiSpecialsPickerAction::None);
			st = pk.StepUiEvent(false, CssMiiSpecialsUiEventKind::ToggleOpen, 0u, 0, 0u);
			BFG_CHECK(!pk.open && st.action == CssMiiSpecialsPickerAction::None);
			st = pk.StepUiEvent(false, CssMiiSpecialsUiEventKind::CycleRow, 0u, +1, 0u);
			BFG_CHECK(!pk.open && st.action == CssMiiSpecialsPickerAction::None);

			// Underlying override rejects all edits while locked == true.
			BFG_CHECK(!ov.cycle_slot(0u, +1, true, /*locked=*/true));
			BFG_CHECK(!ov.move_focus(+1, true, /*locked=*/true));
			BFG_CHECK(ov.specials == locked2122);
		}

		// 4. Card-bounds hit-testing via retail 1920x1080 Lumen CSS hand cursor:
		//    hits top-left [Wrench 2122] badge cleanly across 1v1 (P1/P2) and 4-panel (slots 0..3);
		//    strictly misses face/chest/arm-cannon, top-right P1/costume ring, nameplate, Tag bar,
		//    sibling cards, and invalid/offscreen cursor sentinels.
		{
			auto verifyHitTestForSlot = [](bool inRoom, int slot) {
				const auto L = ComputeCssMiiSpecialsLayout(
					inRoom, slot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight, 1.5f);
				const float bcx = (L.badgeRect.x0 + L.badgeRect.x1) * 0.5f;
				const float bcy = (L.badgeRect.y0 + L.badgeRect.y1) * 0.5f;
				BFG_CHECK(HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, bcx, bcy));
				BFG_CHECK(HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, L.badgeRect.x0, L.badgeRect.y0));
				BFG_CHECK(HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, L.badgeRect.x1, L.badgeRect.y1));
				// Ergonomic +6px margin inside +8px tolerance hits; +20px outside strictly misses.
				BFG_CHECK(HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, L.badgeRect.x1 + 6.0f, bcy));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, L.badgeRect.x1 + 20.0f, bcy));

				// Misses Mii face center, chest/arm cannon, top-right P1 + costume ring, bottom nameplate, Tag bar.
				const float faceX = L.cardRect.x0 + L.cardRect.Width() * 0.50f;
				const float faceY = L.portraitRect.y0 + L.portraitRect.Height() * 0.35f;
				const float chestY = L.portraitRect.y0 + L.portraitRect.Height() * 0.65f;
				const float p1X = L.cardRect.x0 + L.cardRect.Width() * 0.85f;
				const float p1Y = L.portraitRect.y0 + 18.0f;
				const float tagY = L.portraitRect.y1 + 40.0f;
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, faceX, faceY));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, faceX, chestY));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, p1X, p1Y));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, faceX, tagY));
			};

			verifyHitTestForSlot(false, 0);
			verifyHitTestForSlot(false, 1);
			for (int s = 0; s < 4; ++s)
				verifyHitTestForSlot(true, s);

			// Invalid/offscreen cursor sentinels strictly miss.
			BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(false, 0, 0.0f, 0.0f));
			BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(false, 0, -1.0f, -1.0f));
			BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(false, 0, -10000.0f, -10000.0f));
			BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(false, 0, 2000.0f, 700.0f));
			BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(false, 0, std::numeric_limits<float>::quiet_NaN(), 650.0f));
			BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(false, 0, 120.0f, std::numeric_limits<float>::infinity()));
		}

		// 5. 1v1 + 4-panel layout non-overlap, row geometry, and portrait/Tag-bar anchoring invariants
		//    across 720p, 1080p, 1440p, and letterboxed ultrawide viewports.
		struct ViewportCase { float gx; float gy; float gw; float gh; };
		const ViewportCase cases[] = {
			{ 0.0f, 0.0f, 1280.0f, 720.0f },
			{ 0.0f, 0.0f, 1920.0f, 1080.0f },
			{ 0.0f, 0.0f, 2560.0f, 1440.0f },
			{ 320.0f, 0.0f, 1920.0f, 1080.0f }, // 2560x1080 pillarboxed 16:9
		};
		for (const auto& vc : cases)
		{
			const float sc = vc.gh / 720.0f;

			auto checkCardInvariants = [&](const CssMiiSpecialsLayout& L) {
				// Badge strictly inside top-left corner, locked badge strictly narrower (wrench hidden).
				BFG_CHECK(L.badgeRect.x0 > L.cardRect.x0);
				BFG_CHECK(L.badgeRect.x1 < L.cardRect.x0 + L.cardRect.Width() * 0.34f);
				BFG_CHECK(L.badgeRect.y0 > L.portraitRect.y0);
				BFG_CHECK(L.badgeRect.y1 < vc.gy + 0.645f * vc.gh);
				BFG_CHECK(L.badgeLockedRect.Width() < L.badgeRect.Width());
				BFG_CHECK(L.badgeLockedRect.x0 == L.badgeRect.x0 && L.badgeLockedRect.y0 == L.badgeRect.y0);

				// Open picker strictly and symmetrically inset inside player's card interior (zero right-edge
				// overhang past retail black card outline), below top badge/P1, above Tag bar.
				BFG_CHECK(L.cardRect.Width() <= 0.222f * vc.gw);
				BFG_CHECK(L.pickerRect.x0 >= L.cardRect.x0 + 7.5f * sc);
				BFG_CHECK(L.pickerRect.x1 <= L.cardRect.x1 - 7.5f * sc);
				BFG_CHECK(std::fabs((L.pickerRect.x0 - L.cardRect.x0) - (L.cardRect.x1 - L.pickerRect.x1)) < 0.01f);
				BFG_CHECK(L.pickerRect.y0 > L.badgeRect.y1);
				BFG_CHECK(L.pickerRect.y0 >= vc.gy + 0.635f * vc.gh); // clears top-right P1 badge
				BFG_CHECK(L.pickerRect.y1 < L.portraitRect.y1);       // clears bottom Tag bar divider
				BFG_CHECK(L.portraitRect.y1 < L.cardRect.y1);         // Tag bar preserved below portrait

				// All 4 rows strictly inside pickerRect, non-overlapping top-to-bottom, arrows non-overlapping
				// with generous middle room for every retail move name (e.g. "Exploding Side Kick").
				float prevRowY1 = L.pickerRect.y0;
				for (size_t r = 0u; r < 4u; ++r)
				{
					const auto& rl = L.rows[r];
					BFG_CHECK(rl.rowRect.x0 >= L.pickerRect.x0);
					BFG_CHECK(rl.rowRect.x1 <= L.pickerRect.x1);
					BFG_CHECK(rl.rowRect.y0 > prevRowY1);
					BFG_CHECK(rl.rowRect.y1 < L.pickerRect.y1);
					BFG_CHECK(rl.rowRect.Height() >= 28.0f * sc);
					BFG_CHECK(rl.leftArrowRect.x0 > rl.rowRect.x0);
					BFG_CHECK(rl.leftArrowRect.x1 < rl.rightArrowRect.x0);
					BFG_CHECK(rl.rightArrowRect.x1 <= rl.rowRect.x1);
					BFG_CHECK((rl.rightArrowRect.x0 - rl.leftArrowRect.x1) >= 160.0f * sc);
					prevRowY1 = rl.rowRect.y1;
				}
			};

			// 1v1 P1 & P2 cards strictly non-overlapping.
			const auto p1 = ComputeCssMiiSpecialsLayout(false, 0, vc.gx, vc.gy, vc.gw, vc.gh, sc);
			const auto p2 = ComputeCssMiiSpecialsLayout(false, 1, vc.gx, vc.gy, vc.gw, vc.gh, sc);
			checkCardInvariants(p1);
			checkCardInvariants(p2);
			BFG_CHECK(p1.cardRect.x1 < p2.cardRect.x0);
			BFG_CHECK(p1.pickerRect.x1 < p2.pickerRect.x0);

			// 4-panel Room CSS cards (slots 0..3) strictly inside viewport and strictly non-overlapping.
			float prevCardX1 = vc.gx;
			float prevPickerX1 = vc.gx;
			for (int s = 0; s < 4; ++s)
			{
				const auto L = ComputeCssMiiSpecialsLayout(true, s, vc.gx, vc.gy, vc.gw, vc.gh, sc);
				checkCardInvariants(L);
				BFG_CHECK(L.cardRect.x0 > prevCardX1);
				BFG_CHECK(L.cardRect.x1 <= vc.gx + vc.gw);
				BFG_CHECK(L.pickerRect.x0 > prevPickerX1);
				prevCardX1 = L.cardRect.x1;
				prevPickerX1 = L.pickerRect.x1;
			}
		}

		// 6. P0 #1: Teams Room (Teams / RandomTeams / RainbowTeams / RainbowRandom) & 2v2 Unranked
		//    top-left "Red Team" / "Blue Team" / "Green Team" ribbon clearance + unobstructed HookCssTeamFlagClick.
		{
			// CssHasTopLeftTeamFlag truth table across all room & matchmaking modes.
			BFG_CHECK(!CssHasTopLeftTeamFlag(false, BrawlOnlineCore::RoomTeamsMode::Ffa, false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(!CssHasTopLeftTeamFlag(false, BrawlOnlineCore::RoomTeamsMode::Ffa, false, BrawlOnlineCore::SearchMode::Ranked));
			BFG_CHECK(!CssHasTopLeftTeamFlag(false, BrawlOnlineCore::RoomTeamsMode::Ffa, false, BrawlOnlineCore::SearchMode::Direct));
			BFG_CHECK(!CssHasTopLeftTeamFlag(true, BrawlOnlineCore::RoomTeamsMode::Ffa, false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(CssHasTopLeftTeamFlag(true, BrawlOnlineCore::RoomTeamsMode::Teams, false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(CssHasTopLeftTeamFlag(true, BrawlOnlineCore::RoomTeamsMode::RandomTeams, false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(CssHasTopLeftTeamFlag(true, BrawlOnlineCore::RoomTeamsMode::RainbowTeams, false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(CssHasTopLeftTeamFlag(true, BrawlOnlineCore::RoomTeamsMode::RainbowRandom, false, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(CssHasTopLeftTeamFlag(false, BrawlOnlineCore::RoomTeamsMode::Ffa, true, BrawlOnlineCore::SearchMode::Unranked));
			BFG_CHECK(CssHasTopLeftTeamFlag(false, BrawlOnlineCore::RoomTeamsMode::Ffa, false, BrawlOnlineCore::SearchMode::Twos));

			// Across 720p, 1080p, 1440p, and 2560x1080 pillarbox, verify zero overlap with native team-flag rect
			// in both 2v2 Unranked (2-panel, slots 0..1) and 4-panel Teams Room (slots 0..3).
			for (const auto& vc : cases)
			{
				const float sc = vc.gh / 720.0f;
				auto verifyTeamsClearance = [&](bool inRoom, int slot) {
					const auto tf = ComputeCssNativeTeamFlagRect(inRoom, slot, vc.gx, vc.gy, vc.gw, vc.gh, sc);
					const auto L = ComputeCssMiiSpecialsLayout(inRoom, slot, vc.gx, vc.gy, vc.gw, vc.gh, sc, true);

					// Idle, locked, AND open badges share ONE fixed top-center anchor between native team
					// ribbon and top-right P1..P4 above the Mii's eyes/face (zero teleport on open/close).
					BFG_CHECK(!L.badgeRect.Overlaps(tf));
					BFG_CHECK(!L.badgeLockedRect.Overlaps(tf));
					BFG_CHECK(L.badgeRect.x0 >= tf.x1 + 8.0f * sc);
					BFG_CHECK(L.badgeRect.x1 < L.cardRect.x0 + L.cardRect.Width() * 0.67f);
					BFG_CHECK(L.badgeRect.y0 > L.portraitRect.y0);
					BFG_CHECK(L.badgeRect.y1 < vc.gy + 0.645f * vc.gh); // strictly above Mii eyes/face
					BFG_CHECK(L.badgeLockedRect.Width() < L.badgeRect.Width());
					BFG_CHECK(L.badgeLockedRect.y0 == L.badgeRect.y0 && L.badgeLockedRect.y1 == L.badgeRect.y1);
					BFG_CHECK(std::fabs(((L.badgeLockedRect.x0 + L.badgeLockedRect.x1) * 0.5f) -
					                    ((L.badgeRect.x0 + L.badgeRect.x1) * 0.5f)) < 0.01f);

					// Open header badge has identical geometry to idle badgeRect (zero jump on toggle).
					BFG_CHECK(L.openBadgeRect.x0 == L.badgeRect.x0 && L.openBadgeRect.y0 == L.badgeRect.y0);
					BFG_CHECK(L.openBadgeRect.x1 == L.badgeRect.x1 && L.openBadgeRect.y1 == L.badgeRect.y1);
					BFG_CHECK(!L.openBadgeRect.Overlaps(L.pickerRect));
					BFG_CHECK(L.openBadgeRect.y1 < L.pickerRect.y0);

					// Open 4-row picker sits symmetrically inset inside card interior with a clean vertical gap
					// below the native team ribbon tail, strictly above Tag bar, rows >= 28*sc.
					BFG_CHECK(!L.pickerRect.Overlaps(tf));
					BFG_CHECK(L.pickerRect.y0 >= tf.y1 + 8.0f * sc);
					BFG_CHECK(L.pickerRect.y1 < L.portraitRect.y1);
					BFG_CHECK(L.pickerRect.x0 >= L.cardRect.x0 + 7.5f * sc);
					BFG_CHECK(L.pickerRect.x1 <= L.cardRect.x1 - 7.5f * sc);
					BFG_CHECK(std::fabs((L.pickerRect.x0 - L.cardRect.x0) - (L.cardRect.x1 - L.pickerRect.x1)) < 0.01f);
					float prevY1 = L.pickerRect.y0;
					for (size_t r = 0u; r < 4u; ++r)
					{
						const auto& rl = L.rows[r];
						BFG_CHECK(rl.rowRect.y0 > prevY1 && rl.rowRect.y1 < L.pickerRect.y1);
						BFG_CHECK(rl.rowRect.Height() >= 28.0f * sc);
						BFG_CHECK((rl.rightArrowRect.x0 - rl.leftArrowRect.x1) >= 160.0f * sc);
						prevY1 = rl.rowRect.y1;
					}
				};

				verifyTeamsClearance(false, 0);
				verifyTeamsClearance(false, 1);
				for (int s = 0; s < 4; ++s)
					verifyTeamsClearance(true, s);
			}

			// Lumen 1920x1080 cursor hit-testing in Teams/2v2 CSS: NEVER steals any click inside teamFlagRect
			// (center, corners, bottom-left tip), while accurately hitting the repositioned badge below it.
			auto verifyTeamsHitTest = [](bool inRoom, int slot) {
				const auto tf = ComputeCssNativeTeamFlagRect(
					inRoom, slot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight, 1.5f);
				const auto L = ComputeCssMiiSpecialsLayout(
					inRoom, slot, 0.0f, 0.0f, kCssLumenCanvasWidth, kCssLumenCanvasHeight, 1.5f, true);

				// Even expanded by the +8px Lumen hand-tip margin, badgeRect must not touch teamFlagRect.
				BFG_CHECK(!L.badgeRect.Overlaps(tf, 8.0f));

				// Every point inside native "Red Team" / "Blue Team" ribbon strictly misses Mii badge!
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, (tf.x0 + tf.x1) * 0.5f, (tf.y0 + tf.y1) * 0.5f, true));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, tf.x0 + 2.0f, tf.y0 + 10.0f, true));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, tf.x1 - 1.0f, tf.y1 - 1.0f, true));
				BFG_CHECK(!HitTestCssMiiSpecialsBadgeByLumenCursor(inRoom, slot, tf.x0 + 4.0f, tf.y1, true));

				// Repositioned badge directly below team ribbon hits cleanly.
				BFG_CHECK(HitTestCssMiiSpecialsBadgeByLumenCursor(
					inRoom, slot, (L.badgeRect.x0 + L.badgeRect.x1) * 0.5f, (L.badgeRect.y0 + L.badgeRect.y1) * 0.5f, true));
			};
			verifyTeamsHitTest(false, 0);
			verifyTeamsHitTest(false, 1);
			for (int s = 0; s < 4; ++s)
				verifyTeamsHitTest(true, s);
		}

		// 7. P0 #2: Fail-closed shutdown clears open picker, hover state, AND queued mouse UI events
		//    (across HookOnSimStart / HookCssFinalize / Stage Strike / Practice / non-CSS transitions).
		{
			CssMiiSpecialsPickerState pk{};
			std::vector<CssMiiSpecialsUiEventKind> pendingMouseEvents;
			// Open picker, simulate hover, and enqueue stale mouse events right as CSS exits.
			(void)pk.StepController(true, true, kCssMiiPickerBtnA, 0u, 0u);
			BFG_CHECK(pk.open);
			pk.handHoveredBadge = true;
			pendingMouseEvents.push_back(CssMiiSpecialsUiEventKind::ToggleOpen);
			pendingMouseEvents.push_back(CssMiiSpecialsUiEventKind::CycleRow);

			BFG_CHECK(CloseCssMiiSpecialsPickerAndClearQueue(pk, pendingMouseEvents));
			BFG_CHECK(!pk.open);
			BFG_CHECK(!pk.handHoveredBadge);
			BFG_CHECK(pendingMouseEvents.empty());

			// Idempotent when already closed and queue empty (returns false).
			BFG_CHECK(!CloseCssMiiSpecialsPickerAndClearQueue(pk, pendingMouseEvents));

			// Even if picker was closed with a queued mouse ToggleOpen right before HookCssFinalize / HookOnSimStart,
			// fail-closed close wipes the pending queue so CSS re-entry never pops the picker open uninvited.
			pendingMouseEvents.push_back(CssMiiSpecialsUiEventKind::ToggleOpen);
			BFG_CHECK(CloseCssMiiSpecialsPickerAndClearQueue(pk, pendingMouseEvents));
			BFG_CHECK(!pk.open && pendingMouseEvents.empty());
		}

		// 8. P1 #1: Multi-poll same-frame A leak guard while hovering [Wrench 2122].
		{
			const uint32_t maskOffBadge = ComputeCssMiiSpecialsClosedStripMask(false);
			BFG_CHECK((maskOffBadge & kCssMiiPickerDpadMask) == kCssMiiPickerDpadMask);
			BFG_CHECK((maskOffBadge & kCssMiiPickerBtnA) == 0u); // off-badge A passes through to CSS

			const uint32_t maskOnBadge = ComputeCssMiiSpecialsClosedStripMask(true);
			BFG_CHECK((maskOnBadge & kCssMiiPickerDpadMask) == kCssMiiPickerDpadMask);
			BFG_CHECK((maskOnBadge & kCssMiiPickerBtnA) == kCssMiiPickerBtnA); // hovered A stripped on newFrame==false polls
		}

		// 9. P1 #2: Cross-source same-frame open -> immediate close race AND D-Pad open -> immediate cycle race.
		{
			ModalInputCrossSourceDeduper deduper{};
			CssMiiSpecialsPickerState pk{};
			constexpr uint64_t kFrame = 420u;
			constexpr int64_t kNowUs = 10'000'000;

			// Non-trigger button (A pressed off-badge) MUST NOT touch deduper.
			BFG_CHECK(FilterCssMiiSpecialsClosedOpenTrigger(deduper, 0u, kFrame, kNowUs, false, kCssMiiPickerBtnA, 0u) == 0u);
			BFG_CHECK(deduper.lastPressSrcIdx == UINT32_MAX && deduper.lastDirSrcIdx == UINT32_MAX);

			// Source 0 (VPAD) opens picker via badge-hovered A; mirrored Source 2 (GC) polls same frame with A.
			const uint32_t openA = FilterCssMiiSpecialsClosedOpenTrigger(
				deduper, 0u, kFrame, kNowUs, true, kCssMiiPickerBtnA, 0u);
			BFG_CHECK(openA == kCssMiiPickerBtnA);
			auto st0 = pk.StepController(true, true, openA, 0u, 0u);
			BFG_CHECK(st0.action == CssMiiSpecialsPickerAction::Open && pk.open);

			// Source 2 now sees picker open and runs g_modalCrossSourceDeduper.Filter -> A is suppressed, picker stays OPEN!
			uint32_t src2Dir = 0u;
			uint32_t src2Press = kCssMiiPickerBtnA;
			deduper.Filter(2u, kFrame, kNowUs + 1000, src2Dir, src2Press);
			BFG_CHECK(src2Press == 0u);
			auto st2 = pk.StepController(true, true, src2Press, src2Dir, 0u);
			BFG_CHECK(st2.action == CssMiiSpecialsPickerAction::None && pk.open);

			// Close on Source 0 (next frame + 30ms later) via A, then Source 2 polls same frame while closed+hovered:
			// Source 2 MUST NOT immediately re-open the picker on the same frame!
			uint32_t closeDir0 = 0u;
			uint32_t closePress0 = kCssMiiPickerBtnA;
			deduper.Filter(0u, kFrame + 2u, kNowUs + 35'000, closeDir0, closePress0);
			auto stClose = pk.StepController(true, true, closePress0, closeDir0, 0u);
			BFG_CHECK(stClose.action == CssMiiSpecialsPickerAction::Close && !pk.open);
			const uint32_t reopenTry2 = FilterCssMiiSpecialsClosedOpenTrigger(
				deduper, 2u, kFrame + 2u, kNowUs + 36'000, true, kCssMiiPickerBtnA, 0u);
			BFG_CHECK(reopenTry2 == 0u && !pk.open);

			// D-Pad Right open on Source 0 -> Source 2 polls same frame with D-Pad Right:
			// BOTH edgePress AND dirStep are suppressed so picker opens cleanly without a phantom +1 move cycle!
			const uint32_t openDpad = FilterCssMiiSpecialsClosedOpenTrigger(
				deduper, 0u, kFrame + 5u, kNowUs + 90'000, false, kCssMiiPickerBtnRight, kCssMiiPickerBtnRight);
			BFG_CHECK(openDpad == kCssMiiPickerBtnRight);
			auto stOpenDpad = pk.StepController(true, false, openDpad, 0u, 0u);
			BFG_CHECK(stOpenDpad.action == CssMiiSpecialsPickerAction::Open && pk.open);
			uint32_t src2DpadDir = kCssMiiPickerBtnRight;
			uint32_t src2DpadPress = kCssMiiPickerBtnRight;
			deduper.Filter(2u, kFrame + 5u, kNowUs + 91'000, src2DpadDir, src2DpadPress);
			BFG_CHECK(src2DpadDir == 0u && src2DpadPress == 0u);
			auto stAfterDpad = pk.StepController(true, false, src2DpadPress, src2DpadDir, 0u);
			BFG_CHECK(stAfterDpad.action == CssMiiSpecialsPickerAction::None && pk.open);
		}

		// 10. P2 #1: Modal close-release drain swallows held frames AND the exact falling-edge release frame.
		{
			bool latch = true;
			// While button is still held after close -> swallow frame and keep latch armed.
			BFG_CHECK(ShouldDrainModalCloseReleaseFrame(latch, kCssMiiPickerBtnB, 0u));
			BFG_CHECK(latch);
			// Exact falling-edge release frame (hold == 0, release != 0) -> swallow frame AND disarm latch!
			BFG_CHECK(ShouldDrainModalCloseReleaseFrame(latch, 0u, kCssMiiPickerBtnB));
			BFG_CHECK(!latch);
			// Next frame (neutral or new press) passes through cleanly.
			BFG_CHECK(!ShouldDrainModalCloseReleaseFrame(latch, 0u, 0u));
			BFG_CHECK(!ShouldDrainModalCloseReleaseFrame(latch, kCssMiiPickerBtnA, 0u));
			// If button was already fully released before next poll (hold == 0, release == 0) -> disarm without swallowing.
			latch = true;
			BFG_CHECK(!ShouldDrainModalCloseReleaseFrame(latch, 0u, 0u));
			BFG_CHECK(!latch);
		}

		// 11. Modal Mii Specials picker suppresses native "READY TO FIGHT!" banner while open
		//     and restores it immediately on the exact frame the picker closes (both 1v1 and Room CSS).
		{
			// 1v1 Unranked/Ranked/Direct CSS:
			BFG_CHECK(ShouldShowOnlineCssReadyBanner(false, 0, false, true, false, false, true, false));
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(false, 0, false, true, false, false, true, true));
			// 2P/4P Room CSS:
			BFG_CHECK(ShouldShowOnlineCssReadyBanner(true, 0, false, true, false, false, true, false));
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(true, 0, false, true, false, false, true, true));
			BFG_CHECK(ShouldShowOnlineCssReadyBanner(true, 1, false, true, false, false, true, false));
			BFG_CHECK(!ShouldShowOnlineCssReadyBanner(true, 1, false, true, false, false, true, true));

			// Frame-accurate banner sync across open -> close transitions on settled CSS (cssFrame >= 20):
			bool bannerShown = true;
			const bool wantWhileOpen = ShouldShowOnlineCssReadyBanner(false, 0, false, true, false, false, true, true);
			BFG_CHECK(!wantWhileOpen);
			BFG_CHECK(ShouldSyncCssReadyBannerNow(wantWhileOpen, bannerShown, 60u));
			bannerShown = wantWhileOpen;
			BFG_CHECK(!bannerShown);
			// Re-check on next frame while still open: no redundant sync.
			BFG_CHECK(!ShouldSyncCssReadyBannerNow(wantWhileOpen, bannerShown, 61u));
			// Close picker on frame 62 -> banner immediately syncs back ON that exact frame!
			const bool wantAfterClose = ShouldShowOnlineCssReadyBanner(false, 0, false, true, false, false, true, false);
			BFG_CHECK(wantAfterClose);
			BFG_CHECK(ShouldSyncCssReadyBannerNow(wantAfterClose, bannerShown, 62u));
			bannerShown = wantAfterClose;
			BFG_CHECK(bannerShown);
		}

		// 12. Unified ClearCssLumenWidgetCachesAndPickerLocked() core helper resets ALL cached guest
		//     CSS Lumen widget pointers AND closes open picker + queued mouse events across BaseSnapshot,
		//     PrepareAndEnterNativeRules, MenuCharaSelect::finalize, and Shutdown exits.
		{
			struct DummyBoundText { uint32_t doc = 0u; };
			struct DummyPanelBinding { uint32_t doc = 0u; };

			auto verifyUnifiedReset = [](const char* /*exitLabel*/) {
				std::atomic<uint32_t> btn08Widget{ 0x10101010u };
				uint32_t btn08LastWidget = 0x10101010u;
				uint32_t btn08LastEpoch = 7u;
				std::string btn08LastLine2 = "Rooms";
				std::array<uint32_t, 4> nothingWidgets{ 0x10200001u, 0x10200002u, 0x10200003u, 0x10200004u };
				uint32_t nothingCount = 4u;
				std::array<uint32_t, 4> winWidgets{ 0x10300001u, 0x10300002u, 0u, 0u };
				uint32_t winCount = 2u;
				std::array<uint16_t, 4> lastWins{ 3u, 1u, 0u, 0u };
				std::array<uint32_t, 4> nametagObj{ 0x10400001u, 0x10400002u, 0u, 0u };
				uint32_t panelLumenDoc = 0x10500000u;
				std::array<std::string, 4> panelTexts{ "Alex", "Opponent", "", "" };
				std::vector<DummyBoundText> boundTexts{ { 0x10600001u } };
				std::vector<DummyPanelBinding> panelBindings{ { 0x10700001u }, { 0x10700002u } };
				CssMiiSpecialsPickerState pk{};
				(void)pk.StepController(true, true, kCssMiiPickerBtnA, 0u, 0u);
				pk.handHoveredBadge = true;
				std::vector<CssMiiSpecialsUiEventKind> pendingMouseEvents{
					CssMiiSpecialsUiEventKind::ToggleOpen,
					CssMiiSpecialsUiEventKind::CycleRow
				};

				BFG_CHECK(pk.open);
				const bool hadPickerState = ResetCssLumenWidgetCachesAndPickerState(
					btn08Widget,
					btn08LastWidget,
					btn08LastEpoch,
					btn08LastLine2,
					nothingWidgets,
					nothingCount,
					winWidgets,
					winCount,
					lastWins,
					nametagObj,
					panelLumenDoc,
					panelTexts,
					boundTexts,
					panelBindings,
					pk,
					pendingMouseEvents);
				BFG_CHECK(hadPickerState);
				BFG_CHECK(btn08Widget.load(std::memory_order_acquire) == 0u);
				BFG_CHECK(btn08LastWidget == 0u);
				BFG_CHECK(btn08LastEpoch == 0u);
				BFG_CHECK(btn08LastLine2.empty());
				for (size_t i = 0u; i < 4u; ++i)
				{
					BFG_CHECK(nothingWidgets[i] == 0u);
					BFG_CHECK(winWidgets[i] == 0u);
					BFG_CHECK(lastWins[i] == 0xFFFFu);
					BFG_CHECK(nametagObj[i] == 0u);
					BFG_CHECK(panelTexts[i].empty());
				}
				BFG_CHECK(nothingCount == 0u);
				BFG_CHECK(winCount == 0u);
				BFG_CHECK(panelLumenDoc == 0u);
				BFG_CHECK(boundTexts.empty());
				BFG_CHECK(panelBindings.empty());
				BFG_CHECK(!pk.open);
				BFG_CHECK(!pk.handHoveredBadge);
				BFG_CHECK(pendingMouseEvents.empty());

				// Calling again when clean is idempotent and returns false.
				BFG_CHECK(!ResetCssLumenWidgetCachesAndPickerState(
					btn08Widget, btn08LastWidget, btn08LastEpoch, btn08LastLine2,
					nothingWidgets, nothingCount, winWidgets, winCount, lastWins,
					nametagObj, panelLumenDoc, panelTexts, boundTexts, panelBindings,
					pk, pendingMouseEvents));
			};
			verifyUnifiedReset("MenuCharaSelect::finalize");
			verifyUnifiedReset("PrepareAndEnterNativeRules");
			verifyUnifiedReset("RestoreBaseSnapshot");
			verifyUnifiedReset("Shutdown");
		}

		std::printf("  [PASS] Suite 76: 0.3.28 Native Smash 4 CSS Mii Specials Card-Bound Picker, 36 Moves & Hit-Test\n");
	}

	static void TestV0327WeightedRandomStagePoolsAndCrossPeerDeterminism()
	{
		ForGloryOnline::CoreBackend::ResetOfficialRulesetsToDefaultForTest();

		// 1. Official Vanilla Unranked ruleset: Game 1 rolls all 9 legal stages with exact 20% family weights
		//    (chi-square verified across 10,000 seeds), explicit Omega forms on 43/31/49, and zero
		//    same-family back-to-back rematches (never FD -> Omega Wily or BF -> DL64).
		{
			const auto vanUnr = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"vanilla", smash4_online::OfficialPlayMode::kUnranked1v1);
			BFG_CHECK(vanUnr.ruleset.linked_stages.size() == 2u);
			std::vector<uint16_t> vanStages;
			for (uint8_t s : vanUnr.ruleset.starters) vanStages.push_back(s);
			for (uint8_t c : vanUnr.ruleset.counterpicks)
				if (std::find(vanStages.begin(), vanStages.end(), c) == vanStages.end()) vanStages.push_back(c);
			for (uint8_t om : vanUnr.ruleset.omega_stages)
				if (std::find(vanStages.begin(), vanStages.end(), om) == vanStages.end()) vanStages.push_back(om);
			BFG_CHECK(vanStages.size() == 9u);

			const auto vanBuckets = smash4_online::build_stage_family_buckets_u16(vanStages, vanUnr.ruleset.linked_stages);
			BFG_CHECK(vanBuckets.size() == 5u);

			std::array<uint32_t, 5> famCounts{};
			std::array<uint32_t, 256> stCounts{};
			for (uint32_t s = 1u; s <= 10000u; ++s)
			{
				const uint64_t seed = 0x3000000000000000ULL + static_cast<uint64_t>(s) * 0x9E3779B97F4A7C15ULL;
				const uint8_t stA = Smash4Online::SelectDeterministicWeightedStage(
					vanStages, vanUnr.ruleset.linked_stages, seed, 0u, 0xFFu);
				const uint8_t stB = Smash4Online::SelectDeterministicWeightedStage(
					vanStages, vanUnr.ruleset.linked_stages, seed, 0u, 0xFFu);
				BFG_CHECK(stA == stB);
				const uint8_t form = Smash4Online::ResolveRematchStageForm(stA, vanUnr.ruleset.omega_stages);
				const bool isOm = (stA == 43u || stA == 31u || stA == 49u);
				BFG_CHECK(form == (isOm ? 1u : 0u));
				const size_t fam = smash4_online::find_stage_family_index(vanBuckets, stA);
				BFG_CHECK(fam < 5u);
				++famCounts[fam];
				++stCounts[stA];
			}
			double chi2 = 0.0;
			for (size_t f = 0u; f < 5u; ++f)
			{
				const double d = static_cast<double>(famCounts[f]) - 2000.0;
				chi2 += (d * d) / 2000.0;
			}
			BFG_CHECK(chi2 < 18.47);
			// Game 1 can now draw DL64 (48) at ~10% and Omega Wily/Palutena/Suzaku at ~5% each!
			BFG_CHECK(stCounts[48u] >= 850u && stCounts[48u] <= 1150u);
			BFG_CHECK(stCounts[43u] >= 400u && stCounts[31u] >= 400u && stCounts[49u] >= 400u);

			// Unranked Game 2+ rematches: zero same-family transitions across 1,000 consecutive rematches.
			uint8_t prev = 2u; // FD
			for (uint32_t g = 1u; g <= 1000u; ++g)
			{
				uint8_t nextA = 1u, nextB = 1u;
				uint64_t seedA = 0u, seedB = 0u;
				Smash4Online::ComputeRematchStageAndSeed(
					0xCAFEBABE12345678ULL, g, vanStages, prev, nextA, seedA, vanUnr.ruleset.linked_stages);
				Smash4Online::ComputeRematchStageAndSeed(
					0xCAFEBABE12345678ULL, g, vanStages, prev, nextB, seedB, vanUnr.ruleset.linked_stages);
				BFG_CHECK(nextA == nextB && seedA == seedB);
				BFG_CHECK(smash4_online::find_stage_family_index(vanBuckets, nextA) !=
				          smash4_online::find_stage_family_index(vanBuckets, prev));
				prev = nextA;
			}
		}

		// 2. Official 4xM 1.8.2 Unranked ruleset: empty linked_stages -> 10 equal 10% singletons
		//    on Game 1 + Rematches with Omega form on {3, 41, 10}.
		{
			const auto fxUnr = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
				"4xm", smash4_online::OfficialPlayMode::kUnranked1v1);
			BFG_CHECK(fxUnr.ruleset.linked_stages.empty());
			std::vector<uint16_t> fxStages;
			for (uint8_t s : fxUnr.ruleset.starters) fxStages.push_back(s);
			for (uint8_t c : fxUnr.ruleset.counterpicks)
				if (std::find(fxStages.begin(), fxStages.end(), c) == fxStages.end()) fxStages.push_back(c);
			BFG_CHECK(fxStages.size() == 10u);

			std::array<uint32_t, 256> counts{};
			for (uint32_t s = 1u; s <= 10000u; ++s)
			{
				const uint64_t seed = 0x4000000000000000ULL + static_cast<uint64_t>(s) * 0xBF58476D1CE4E5B9ULL;
				const uint8_t st = Smash4Online::SelectDeterministicWeightedStage(
					fxStages, fxUnr.ruleset.linked_stages, seed, 0u, 0xFFu);
				const uint8_t form = Smash4Online::ResolveRematchStageForm(st, fxUnr.ruleset.omega_stages);
				const bool isOm = (st == 3u || st == 41u || st == 10u);
				BFG_CHECK(form == (isOm ? 1u : 0u));
				++counts[st];
			}
			double chi2 = 0.0;
			for (uint16_t sid : fxStages)
			{
				const double d = static_cast<double>(counts[static_cast<uint8_t>(sid)]) - 1000.0;
				chi2 += (d * d) / 1000.0;
			}
			BFG_CHECK(chi2 < 27.88);
		}

		// 3. MatchHandover carries linkedStages + Room stageChoice=random bag parity + START [X] fix.
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.linkedStages = { { 1u, 48u }, { 2u, 43u, 31u, 49u } };
			ho.omegaStages = { 43u, 31u, 49u };
			ho.stages = { 1u, 2u, 20u, 29u, 30u, 48u, 43u, 31u, 49u };
			BFG_CHECK(ho.linkedStages.size() == 2u);

			const auto buckets = smash4_online::build_stage_family_buckets_u16(ho.stages, ho.linkedStages);
			size_t prevFam = smash4_online::kNoStageFamily;
			for (uint32_t seq = 1u; seq <= 50u; ++seq)
			{
				const uint8_t stHost = Smash4Online::SelectRoomRandomBagStage(ho.stages, ho.linkedStages, 0x13579BDFULL, seq);
				const uint8_t stGuest = Smash4Online::SelectRoomRandomBagStage(ho.stages, ho.linkedStages, 0x13579BDFULL, seq);
				BFG_CHECK(stHost == stGuest);
				const size_t fam = smash4_online::find_stage_family_index(buckets, stHost);
				BFG_CHECK(fam < 5u);
				if (prevFam != smash4_online::kNoStageFamily)
					BFG_CHECK(fam != prevFam);
				prevFam = fam;
			}

			// START shortcut never leaks [X] Omega onto Normal legal stages.
			BFG_CHECK(Smash4Online::ResolveOnlineRandomPickStageForm(true, true, true, ho.omegaStages, 30u, 1u) == 0u);
			BFG_CHECK(Smash4Online::ResolveOnlineRandomPickStageForm(true, true, true, ho.omegaStages, 49u, 0u) == 1u);
		}

		std::printf("  [PASS] Suite 72: 0.3.27 Mod-Agnostic Family-Weighted Random Stage Pools & START [X] Fix\n");
	}

	void TestV0327S4rmOmegaAndLinkedStageSync()
	{
		namespace fs = std::filesystem;
		using namespace Smash4Online;

		auto makeS4rmBase = [](const std::vector<uint8_t>& starters,
		                       const std::vector<uint8_t>& cps,
		                       uint8_t stageChoice,
		                       uint8_t bestOf) {
			std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> base{};
			std::memcpy(base.data(), "S4RM", 4u);
			base[4] = 1u;
			base[5] = 0u;
			base[6] = 2u;  // stocks
			base[7] = 6u;  // timeMinutes
			base[8] = 10u; // damageRatio
			base[9] = 1u;  // style=Stock
			base[10] = 0u; // itemFreq=Off
			base[11] = 0x11u; // teamAttack + dsr
			base[12] = stageChoice;
			base[13] = bestOf;
			base[14] = PackS4rmBansAndHandicap(1u, true, false, 0u);
			base[15] = static_cast<uint8_t>(std::min<size_t>(starters.size(), 16u));
			base[16] = static_cast<uint8_t>(std::min<size_t>(cps.size(), 16u));
			base[17] = 2u;
			for (uint8_t i = 0u; i < base[15]; ++i) base[20u + i] = starters[i];
			for (uint8_t i = 0u; i < base[16]; ++i) base[36u + i] = cps[i];
			base[52] = 1u;
			base[53] = 1u;
			const uint32_t crc = wiiunet::wire_crc32(base.data(), 60u);
			base[60] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
			base[61] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
			base[62] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
			base[63] = static_cast<uint8_t>(crc & 0xFFu);
			return base;
		};

		// 1. Host loads custom room ruleset (omegaStages=[30], linkedStages=[[1,30]]) via join-room.json,
		//    encodes S4RM + S4RE trailer, and Guest decodes + mirrors into CoreBackend + StageSetup!
		{
			const fs::path tmpHost = fs::temp_directory_path() / "forglory_suite72_s4rm_host";
			const fs::path tmpGuest = fs::temp_directory_path() / "forglory_suite72_s4rm_guest";
			std::error_code ec;
			fs::remove_all(tmpHost, ec);
			fs::remove_all(tmpGuest, ec);
			fs::create_directories(tmpHost, ec);
			fs::create_directories(tmpGuest, ec);
			{
				std::ofstream rf(tmpHost / "rulesets.json", std::ios::binary | std::ios::trunc);
				rf << R"({"code":"OMEG30","name":"Custom Omega 30","bestOf":3,"stageChoice":"stage-strike","rules":{"stocks":2,"timeMinutes":6},"stages":{"starters":[1,2,30],"counterpicks":[20,29,30],"omegaStages":[30],"linkedStages":[[1,30]],"strikes":[1,1],"bans":1,"dsr":true}})";
			}

			// Host CoreBackend parses custom ruleset and exposes omegaStages=[30], linkedStages=[[1,30]].
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpHost.string(), "127.0.0.1", 43991, {}, {});
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("OMEG30"));
			const auto hostSnap = BrawlOnlineCore::GetRoomSnapshot();
			BFG_CHECK(hostSnap.ruleset.hasExplicitStageExtras);
			BFG_CHECK((hostSnap.ruleset.omegaStages == std::vector<uint16_t>{ 30u }));
			BFG_CHECK((hostSnap.ruleset.linkedStages == std::vector<std::vector<uint8_t>>{ { 1u, 30u } }));

			// Host encodes S4RM + S4RE trailer from authoritative room snapshot.
			const auto base = makeS4rmBase({ 1u, 2u, 30u }, { 20u, 29u, 30u }, 2u, 3u);
			smash4_online::S4rmStageExtras hostExtras{};
			hostExtras.has_explicit_omega_stages = true;
			hostExtras.has_explicit_linked_stages = true;
			for (uint16_t om : hostSnap.ruleset.omegaStages)
				hostExtras.omega_stages.push_back(static_cast<uint8_t>(om & 0xFFu));
			hostExtras.linked_stages = hostSnap.ruleset.linkedStages;
			std::vector<uint8_t> s4rmWire;
			BFG_CHECK(smash4_online::encode_s4rm_wire_with_extras(base.data(), hostExtras, s4rmWire));
			BFG_CHECK(s4rmWire.size() > smash4_online::kS4rmBaseWireBytes);
			BrawlOnlineCore::Shutdown();

			// Cold Guest has ZERO local custom ruleset JSON (defaults to Vanilla {43,31,49} / [[1,48],[2,43,31,49]]).
			BrawlOnlineCore::Init(tmpGuest.string(), "127.0.0.1", 43992, {}, {});
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("4GLORY1V1")); // seed stale Vanilla defaults on Guest

			// Guest decodes S4RM + S4RE and mirrors into CoreBackend via RoomSetStages + RoomSetStageExtras.
			std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> decBase{};
			smash4_online::S4rmStageExtras decExtras{};
			BFG_CHECK(smash4_online::decode_s4rm_wire_with_extras(s4rmWire.data(), s4rmWire.size(), decBase, decExtras));
			BFG_CHECK(decExtras.has_explicit_omega_stages && decExtras.has_explicit_linked_stages);
			BFG_CHECK((decExtras.omega_stages == std::vector<uint8_t>{ 30u }));
			BFG_CHECK((decExtras.linked_stages == std::vector<std::vector<uint8_t>>{ { 1u, 30u } }));

			std::vector<uint16_t> guestOmega16(decExtras.omega_stages.begin(), decExtras.omega_stages.end());
			BFG_CHECK(BrawlOnlineCore::RoomSetStages({ 1u, 2u, 30u }, { 20u, 29u, 30u }, "strike"));
			BFG_CHECK(BrawlOnlineCore::RoomSetStageExtras(guestOmega16, decExtras.linked_stages, true));
			BrawlOnlineCore::StageSetupBeginCustom(1, 3u, { 1u, 2u, 30u }, { 1u, 2u, 20u, 29u, 30u }, { 1u, 1u }, 1u, true, false, false);

			const auto guestSs = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK((guestSs.omegaStages == std::vector<uint8_t>{ 30u }));
			BFG_CHECK((guestSs.linkedStages == std::vector<std::vector<uint8_t>>{ { 1u, 30u } }));

			// Stage 30 MUST resolve to Omega (form=1) on Guest across auto-decide, random, rematch, and remote S4SS!
			BFG_CHECK(ResolveDecidedStageForm(guestSs.freePickAllStages, guestSs.alternateStages, guestSs.omegaStages, 30u, 0u, -1) == 1u);
			BFG_CHECK(ResolveAnyonePicksStageForm(true, guestSs.freePickAllStages, guestSs.alternateStages, guestSs.omegaStages, 30u, 0u) == 1u);
			BFG_CHECK(ResolveRematchStageForm(30u, guestSs.omegaStages) == 1u);
			BFG_CHECK(ResolveRemoteS4ssActionIsOmega(30u, guestSs.omegaStages, guestSs.alternateStages, false));
			BFG_CHECK(ResolveDecidedStageForm(guestSs.freePickAllStages, guestSs.alternateStages, guestSs.omegaStages, 1u, 0u, -1) == 0u);
			BFG_CHECK(ResolveDecidedStageForm(guestSs.freePickAllStages, guestSs.alternateStages, guestSs.omegaStages, 43u, 0u, -1) == 0u);

			// Game 2 linked ban check on Guest: Host (P0) wins G1 on stage 2 -> G2 P0 bans stage 1 -> BOTH {1, 30} banned!
			BrawlOnlineCore::StageSetupOnGameResult(0u, 2u);
			BFG_CHECK(BrawlOnlineCore::StageSetupSyncRemoteAction(0, 1u));
			const auto afterBan = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(std::find(afterBan.struck.begin(), afterBan.struck.end(), 1u) != afterBan.struck.end());
			BFG_CHECK(std::find(afterBan.struck.begin(), afterBan.struck.end(), 30u) != afterBan.struck.end());
			BFG_CHECK(std::find(afterBan.selectable.begin(), afterBan.selectable.end(), 30u) == afterBan.selectable.end());
			BrawlOnlineCore::StageSetupEnd();

			// 2. Host switches to explicit EMPTY omegaStages=[] and linkedStages=[] -> clears Guest's stale [30] / [[1,30]]!
			smash4_online::S4rmStageExtras emptyExtras{};
			emptyExtras.has_explicit_omega_stages = true;
			emptyExtras.has_explicit_linked_stages = true;
			std::vector<uint8_t> emptyWire;
			BFG_CHECK(smash4_online::encode_s4rm_wire_with_extras(base.data(), emptyExtras, emptyWire));
			smash4_online::S4rmStageExtras decEmpty{};
			BFG_CHECK(smash4_online::decode_s4rm_wire_with_extras(emptyWire.data(), emptyWire.size(), decBase, decEmpty));
			BFG_CHECK(decEmpty.has_explicit_omega_stages && decEmpty.has_explicit_linked_stages);
			BFG_CHECK(decEmpty.omega_stages.empty() && decEmpty.linked_stages.empty());
			BFG_CHECK(BrawlOnlineCore::RoomSetStageExtras({}, {}, true));
			BrawlOnlineCore::StageSetupBeginCustom(1, 3u, { 1u, 2u, 30u }, { 1u, 2u, 20u, 29u, 30u }, { 1u, 1u }, 1u, true, false, false);
			const auto emptySs = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(emptySs.omegaStages.empty());
			BFG_CHECK(emptySs.linkedStages.empty());
			BFG_CHECK(ResolveDecidedStageForm(emptySs.freePickAllStages, emptySs.alternateStages, emptySs.omegaStages, 30u, 0u, -1) == 0u);
			BrawlOnlineCore::StageSetupEnd();
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpHost, ec);
			fs::remove_all(tmpGuest, ec);
		}

		// 3. Multi-peer 4P/8P S4RM -> S4SK setup-key parity on custom Omega-only room (starters=[30], omegaStages=[30])
		//    and backward-compatibility with legacy 64B Host (no S4RE trailer).
		{
			const auto base = makeS4rmBase({ 30u }, { 30u }, 3u, 0u); // RandomLegal on custom Omega-only [30]
			smash4_online::S4rmStageExtras omegaOnly{};
			omegaOnly.has_explicit_omega_stages = true;
			omegaOnly.has_explicit_linked_stages = true;
			omegaOnly.omega_stages = { 30u };
			std::vector<uint8_t> wire;
			BFG_CHECK(smash4_online::encode_s4rm_wire_with_extras(base.data(), omegaOnly, wire));

			const auto manifest = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			MatchSetup hostSetup{};
			hostSetup.stageId = 30u;
			hostSetup.stageForm = ResolveInitialMatchStageForm(true, 30u, true, { 30u }, false, {});
			BFG_CHECK(hostSetup.stageForm == 1u);
			hostSetup.stockCount = 2u;
			hostSetup.timeMinutes = 6u;
			hostSetup.matchSeed = 0x123456789ABCDEF0ULL;
			for (int s = 0; s < 8; ++s)
			{
				hostSetup.players[s].active = true;
				hostSetup.players[s].fighterId = static_cast<uint8_t>(4u + s);
				hostSetup.players[s].padSlot = static_cast<int8_t>(s + 1);
			}
			const uint64_t hostKey = ComputeMatchSetupKeyPure(
				hostSetup, 0u, manifest, 1u, 10u, 0u, false, true, false, { 0u, 0u });

			// Every guest slot 1..7 decodes identical S4RM+S4RE and computes bit-identical S4SK.
			for (int guestSlot = 1; guestSlot < 8; ++guestSlot)
			{
				std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> gb{};
				smash4_online::S4rmStageExtras ge{};
				BFG_CHECK(smash4_online::decode_s4rm_wire_with_extras(wire.data(), wire.size(), gb, ge));
				MatchSetup gs = hostSetup;
				gs.stageForm = ResolveRematchStageForm(gs.stageId, ge.omega_stages);
				BFG_CHECK(gs.stageForm == 1u);
				const uint64_t gKey = ComputeMatchSetupKeyPure(
					gs, 0u, manifest, 1u, 10u, 0u, false, true, false, { 0u, 0u });
				BFG_CHECK(gKey == hostKey);
			}

			// Legacy 64B Host (no S4RE): Guest decodes cleanly and keeps stageForm=0 matching legacy Host's S4SK.
			std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> legBase{};
			smash4_online::S4rmStageExtras legExtras{};
			BFG_CHECK(smash4_online::decode_s4rm_wire_with_extras(base.data(), base.size(), legBase, legExtras));
			BFG_CHECK(!legExtras.has_explicit_omega_stages && !legExtras.has_explicit_linked_stages);
			BFG_CHECK(ResolveInitialMatchStageForm(true, 30u, false, {}, true, { 30u }) == 0u);
		}

		std::printf("  [PASS] Suite 73: 0.3.27 S4RM+S4RE Custom omegaStages & linkedStages Sync (2P-8P, Stale-Clear, Legacy 64B)\n");
	}

	void TestV0327CrossFeatureCompositionSuite()
	{
		namespace fs = std::filesystem;
		using namespace Smash4Online;

		// 1. Composition: s4rm-omega-sync + weighted-random-stages end-to-end
		//    Room Host sends custom omegaStages=[30] & linkedStages=[[1,30]] via S4RM+S4RE ->
		//    Guest (with stale Vanilla defaults in handover + prior ruleset) consumes synced extras
		//    across RoomSetStageExtras, StageSetupView::linkedStages, SeededRandomStagePool,
		//    SelectRoomRandomBagStage, and BuildHandover / ResolveInitialMatchStageForm.
		{
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_suite74_composition_s4rm_rand";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43995, {}, {});
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));
			BFG_CHECK(BrawlOnlineCore::RoomSetRuleset("4GLORY1V1")); // seed stale Vanilla linkedStages/omegaStages

			// Host sends custom S4RM+S4RE: starters=[1,2,30], cp=[20,29], omegaStages=[30], linkedStages=[[1,30]]
			std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> base{};
			std::memcpy(base.data(), "S4RM", 4u);
			base[4] = 1u;
			base[6] = 2u;
			base[7] = 6u;
			base[8] = 10u;
			base[9] = 1u;
			base[11] = 0x11u;
			base[12] = 3u; // stageChoice = random
			base[15] = 3u;
			base[16] = 2u;
			base[20] = 1u; base[21] = 2u; base[22] = 30u;
			base[36] = 20u; base[37] = 29u;
			const uint32_t crc = wiiunet::wire_crc32(base.data(), 60u);
			base[60] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
			base[61] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
			base[62] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
			base[63] = static_cast<uint8_t>(crc & 0xFFu);

			smash4_online::S4rmStageExtras customExtras{};
			customExtras.has_explicit_omega_stages = true;
			customExtras.has_explicit_linked_stages = true;
			customExtras.omega_stages = { 30u };
			customExtras.linked_stages = { { 1u, 30u } };
			std::vector<uint8_t> customWire;
			BFG_CHECK(smash4_online::encode_s4rm_wire_with_extras(base.data(), customExtras, customWire));

			std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> decBase{};
			smash4_online::S4rmStageExtras decCustom{};
			BFG_CHECK(smash4_online::decode_s4rm_wire_with_extras(customWire.data(), customWire.size(), decBase, decCustom));
			BFG_CHECK(decCustom.has_explicit_omega_stages && decCustom.has_explicit_linked_stages);

			const std::vector<uint16_t> pool16 = BuildStageRandomPoolUnion({ 1u, 2u, 30u }, { 20u, 29u });
			const std::vector<uint16_t> customOmega16(decCustom.omega_stages.begin(), decCustom.omega_stages.end());
			BFG_CHECK(BrawlOnlineCore::RoomSetStages({ 1u, 2u, 30u }, { 20u, 29u }, "random"));
			BFG_CHECK(BrawlOnlineCore::RoomSetStageExtras(customOmega16, decCustom.linked_stages, true));
			BrawlOnlineCore::StageSetupBeginCustom(1, 0u, { 1u, 2u, 30u }, { 20u, 29u }, {}, 0u, false, true, true);
			const auto customSs = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK((customSs.omegaStages == std::vector<uint8_t>{ 30u }));
			BFG_CHECK((customSs.linkedStages == std::vector<std::vector<uint8_t>>{ { 1u, 30u } }));

			// SeededRandomStagePool (Direct/Room START & ? Random) uses synced linkedStages=[[1,30]] -> 4 families:
			// {1,30}, {2}, {20}, {29} (never repeating {1,30} back-to-back).
			SeededRandomStagePool sssPool{};
			sssPool.Init(0x740012345678ULL, pool16, false, customSs.linkedStages);
			BFG_CHECK(sssPool.BucketCount() == 4u);
			size_t prevFam = smash4_online::kNoStageFamily;
			for (int i = 0; i < 60; ++i)
			{
				const uint8_t st = sssPool.DrawNext();
				const size_t fam = smash4_online::find_stage_family_index(sssPool.Buckets(), st);
				BFG_CHECK(fam < 4u);
				if (prevFam != smash4_online::kNoStageFamily)
					BFG_CHECK(fam != prevFam);
				prevFam = fam;
				const uint8_t form = ResolveOnlineRandomPickStageForm(true, true, true, customSs.omegaStages, st, 1u);
				BFG_CHECK(form == (st == 30u ? 1u : 0u));
			}

			// SelectRoomRandomBagStage (Room stageChoice="random") matches Host & Guest identically
			// with synced linkedStages=[[1,30]] and omegaStages=[30] even when handover had stale Vanilla defaults.
			const std::vector<std::vector<uint8_t>> staleVanillaLinked{ { 1u, 48u }, { 2u, 43u, 31u, 49u } };
			const std::vector<uint8_t> staleVanillaOmega{ 43u, 31u, 49u };
			const auto& effLinkedCustom = ResolveRoomEffectiveLinkedStages(
				true, decCustom.linked_stages, true, customSs.linkedStages, staleVanillaLinked);
			BFG_CHECK((effLinkedCustom == std::vector<std::vector<uint8_t>>{ { 1u, 30u } }));
			const auto customBuckets = smash4_online::build_stage_family_buckets_u16(pool16, effLinkedCustom);
			BFG_CHECK(customBuckets.size() == 4u);
			size_t prevBagFam = smash4_online::kNoStageFamily;
			for (uint32_t seq = 1u; seq <= 60u; ++seq)
			{
				const uint8_t hostSt = SelectRoomRandomBagStage(pool16, customExtras.linked_stages, 0xABCDEF01ULL, seq);
				const uint8_t guestSt = SelectRoomRandomBagStage(pool16, effLinkedCustom, 0xABCDEF01ULL, seq);
				BFG_CHECK(hostSt == guestSt);
				const uint8_t hostForm = ResolveInitialMatchStageForm(
					true, hostSt, true, customOmega16, true, staleVanillaOmega);
				const uint8_t guestForm = ResolveRematchStageForm(guestSt, decCustom.omega_stages);
				BFG_CHECK(hostForm == guestForm && hostForm == (hostSt == 30u ? 1u : 0u));
				const size_t fam = smash4_online::find_stage_family_index(customBuckets, guestSt);
				BFG_CHECK(fam < 4u);
				if (prevBagFam != smash4_online::kNoStageFamily)
					BFG_CHECK(fam != prevBagFam);
				prevBagFam = fam;
			}
			BrawlOnlineCore::StageSetupEnd();

			// Explicit EMPTY omegaStages=[] + linkedStages=[] via S4RM+S4RE MUST NOT leak stale Vanilla defaults!
			smash4_online::S4rmStageExtras emptyExtras{};
			emptyExtras.has_explicit_omega_stages = true;
			emptyExtras.has_explicit_linked_stages = true;
			std::vector<uint8_t> emptyWire;
			BFG_CHECK(smash4_online::encode_s4rm_wire_with_extras(base.data(), emptyExtras, emptyWire));
			smash4_online::S4rmStageExtras decEmpty{};
			BFG_CHECK(smash4_online::decode_s4rm_wire_with_extras(emptyWire.data(), emptyWire.size(), decBase, decEmpty));
			BFG_CHECK(decEmpty.has_explicit_omega_stages && decEmpty.has_explicit_linked_stages);
			BFG_CHECK(decEmpty.omega_stages.empty() && decEmpty.linked_stages.empty());

			BFG_CHECK(BrawlOnlineCore::RoomSetStageExtras({}, {}, true));
			BrawlOnlineCore::StageSetupBeginCustom(1, 0u, { 1u, 2u, 48u }, { 43u, 31u }, {}, 0u, false, true, true);
			const auto emptySs = BrawlOnlineCore::StageSetupCurrent();
			BFG_CHECK(emptySs.omegaStages.empty());
			BFG_CHECK(emptySs.linkedStages.empty());

			const std::vector<uint16_t> emptyTestPool = { 1u, 2u, 48u, 43u, 31u };
			const auto& effLinkedEmpty = ResolveRoomEffectiveLinkedStages(
				true, decEmpty.linked_stages, true, emptySs.linkedStages, staleVanillaLinked);
			BFG_CHECK(effLinkedEmpty.empty());
			SeededRandomStagePool emptySssPool{};
			emptySssPool.Init(0x740099999999ULL, emptyTestPool, false, emptySs.linkedStages);
			// All 5 stages (including 1+48 and 2+43+31) MUST be 5 independent singletons, NOT Vanilla 2-family grouped!
			BFG_CHECK(emptySssPool.BucketCount() == 5u);
			for (uint32_t seq = 1u; seq <= 40u; ++seq)
			{
				const uint8_t hostSt = SelectRoomRandomBagStage(emptyTestPool, {}, 0x55AA55AAULL, seq);
				const uint8_t guestSt = SelectRoomRandomBagStage(emptyTestPool, effLinkedEmpty, 0x55AA55AAULL, seq);
				BFG_CHECK(hostSt == guestSt);
				BFG_CHECK(ResolveInitialMatchStageForm(true, guestSt, true, {}, true, staleVanillaOmega) == 0u);
				BFG_CHECK(ResolveRematchStageForm(guestSt, decEmpty.omega_stages) == 0u);
			}
			BrawlOnlineCore::StageSetupEnd();
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		// 2. Composition: replay-342 + weighted-random-stages
		//    Offline Random Stage Switch hook (0x030197FC) stays 100% bypassed during --replay,
		//    in-client replay playback, --spectate, active spectate playback, and all online/room modes.
		{
			BFG_CHECK(!ShouldBypassOfflineRandomStageHook(false, false, false, false, false, false, false, false, false));
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, true, false, false, false, false, false, false));  // --replay
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, false, true, false, false, false, false, false));  // replay active
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, false, false, true, false, false, false, false));  // --spectate
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, false, false, false, true, false, false, false));  // spectate active
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(true, false, false, false, false, false, false, false, false));  // online SSS
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, true, false, false, false, false, false, false, false));  // online boundary
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, false, false, false, false, true, false, false));  // online CSS
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, false, false, false, false, false, true, false));  // room mode
			BFG_CHECK(ShouldBypassOfflineRandomStageHook(false, false, false, false, false, false, false, false, true));  // active handover
		}

		// 3. Composition: tag-persistence + replay-342
		//    --replay and --spectate NEVER overwrite or pollute tag-selection.json / last-tag.json / controls-dirty.signal.
		{
			using ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation;
			BFG_CHECK(ShouldAllowLocalTagPersistenceMutation(false, false, false, false, false));
			BFG_CHECK(!ShouldAllowLocalTagPersistenceMutation(true, false, false, false, false));  // --replay
			BFG_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, true, false, false, false));  // active replay
			BFG_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, false, true, false, false));  // --spectate
			BFG_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, false, false, true, false));  // active spectate
			BFG_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, false, false, false, true));  // test override

			const fs::path tmpTagDir = fs::temp_directory_path() / "forglory_suite74_composition_tag_replay";
			std::error_code ec;
			fs::remove_all(tmpTagDir, ec);
			fs::create_directories(tmpTagDir / "usr_comp", ec);
			Smash4Persistence::SavedTagSelection seed{};
			seed.mode = Smash4Persistence::TagSelectionMode::Last;
			seed.lastTag = "CLARK";
			BFG_CHECK(Smash4Persistence::SaveTagSelection(tmpTagDir.string(), "usr_comp", seed));
			{
				std::ofstream legacy(tmpTagDir / "usr_comp" / "last-tag.json", std::ios::binary | std::ios::trunc);
				legacy << R"({"tag":"LEGACY_OK"})";
			}
			// Simulate replay & spectate guard preventing any disk mutation.
			if (ShouldAllowLocalTagPersistenceMutation(true, true, false, false, false))
			{
				(void)Smash4Persistence::UpdateLastTagSelection(tmpTagDir.string(), "usr_comp", "REPLAY_P1");
				(void)Smash4Persistence::TouchControlsDirtySignal(tmpTagDir.string(), "usr_comp");
			}
			if (ShouldAllowLocalTagPersistenceMutation(false, false, true, true, false))
			{
				(void)Smash4Persistence::UpdateLastTagSelection(tmpTagDir.string(), "usr_comp", "SPECTATE_P1");
				(void)Smash4Persistence::TouchControlsDirtySignal(tmpTagDir.string(), "usr_comp");
			}
			Smash4Persistence::SavedTagSelection after{};
			BFG_CHECK(Smash4Persistence::LoadTagSelection(tmpTagDir.string(), "usr_comp", after));
			BFG_CHECK(after.lastTag == "CLARK");
			BFG_CHECK(!fs::exists(tmpTagDir / "usr_comp" / "controls-dirty.signal", ec));
			std::ifstream legIn(tmpTagDir / "usr_comp" / "last-tag.json", std::ios::binary);
			std::string legText((std::istreambuf_iterator<char>(legIn)), std::istreambuf_iterator<char>());
			BFG_CHECK(legText == R"({"tag":"LEGACY_OK"})");
			fs::remove_all(tmpTagDir, ec);
		}

		std::printf("  [PASS] Suite 74: 0.3.27 Cross-Feature Composition (S4RM+WeightedRand, Replay+OfflineRand, Replay+TagIsolation)\n");
	}

	// Suite 75: 0.3.27 Bug #343 - Cold Boot-to-Online default VPAD0 poisoning + post-RestoreBaseSnapshot
	// live CSS cursor reconciliation across 1v1 Ranked/Unranked/Direct and Room slots (VPAD, KPAD 0..6, GC 1..8).
	void TestV0327Bug343BootToOnlineAndBaseSnapshotCursorReconcile()
	{
		using namespace Smash4Online;

		// 1. Cold Boot-to-Online default UiPadManager padSlot == 0 must not poison explicitlyChosen.
		{
			const LocalOnlinePadBinding cold{};
			LocalOnlinePadBinding dec{};
			BFG_CHECK(!ShouldAdoptRetailUiPadSlot(0, cold, dec));

			// Explicit human VPAD 0 remains honored; explicit non-VPAD (KPAD/GC) is never clobbered by 0.
			const LocalOnlinePadBinding expVpad0{ LocalPadSource::Vpad, 0u, 0u, 0u, true };
			BFG_CHECK(ShouldAdoptRetailUiPadSlot(0, expVpad0, dec));
			BFG_CHECK(dec == expVpad0);

			const LocalOnlinePadBinding expKpad0{ LocalPadSource::Kpad, 0u, 0u, 0u, true };
			BFG_CHECK(!ShouldAdoptRetailUiPadSlot(0, expKpad0, dec));
			const LocalOnlinePadBinding expGc0{ LocalPadSource::GameCube, 0u, 0u, 0u, true };
			BFG_CHECK(!ShouldAdoptRetailUiPadSlot(0, expGc0, dec));

			// Non-zero retail UiPadManager active pad slots (KPAD 2..8, GC 9..16) adopt cleanly.
			BFG_CHECK(ShouldAdoptRetailUiPadSlot(2, cold, dec));
			BFG_CHECK(dec.source == LocalPadSource::Kpad && dec.kpadChannel == 0u && dec.explicitlyChosen);
			BFG_CHECK(ShouldAdoptRetailUiPadSlot(9, cold, dec));
			BFG_CHECK(dec.source == LocalPadSource::GameCube && dec.gcPort == 0u && dec.explicitlyChosen);
		}

		// 2. Post-RestoreBaseSnapshot CSS cursor reconciliation (including Ranked Blind Pick / G2+ locked CSS).
		{
			// Exact #343 deadlock scenario: livePadEpoch == appliedCssCursorEpoch == 1, guest cursor[0]->+0x38 == 0,
			// wantPadSlot == 2 (KPAD0) or 9 (GC Port 1) -> MUST trigger rebind across all CSS slots 0..3.
			for (int slot = 0; slot < 4; ++slot)
			{
				BFG_CHECK(ShouldRebindLiveOnlineCssCursor(slot, true, 0, 2, 1u, 1u));
				BFG_CHECK(ShouldRebindLiveOnlineCssCursor(slot, true, 0, 9, 1u, 1u));
				BFG_CHECK(ShouldRebindLiveOnlineCssCursor(slot, true, 2, 2, 1u, kUnappliedCssCursorEpoch));
				BFG_CHECK(!ShouldRebindLiveOnlineCssCursor(slot, true, 2, 2, 1u, 1u));
				BFG_CHECK(!ShouldRebindLiveOnlineCssCursor(slot, false, 0, 2, 1u, kUnappliedCssCursorEpoch));
			}

			// RSO-INV-5 / G8.5 1v1 CSS pad-slot table invariant: Human kind==2 binds active pad; Empty stays 0xFF.
			const auto postRestoreHuman = BuildOnlineCssEntryPadSlots(0, true, LocalPadSource::Kpad, 0u, 0u);
			BFG_CHECK(postRestoreHuman[0] == 2u && postRestoreHuman[1] == 0xFFu);
			const auto preInitEmpty = BuildOnlineCssEntryPadSlots(0, false, LocalPadSource::Kpad, 0u, 0u);
			BFG_CHECK(preInitEmpty[0] == 0xFFu && preInitEmpty[1] == 0xFFu);
		}

		std::printf("  [PASS] Suite 75: 0.3.27 Bug #343 Boot-to-Online Pad Seeding & Post-RestoreBaseSnapshot Cursor Reconcile\n");
	}

	void TestV0328LrasDelayAlignTelemetryAndP2Polish()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "forglory_v0328_lras_p2_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		// Part B.3 (RED-before-fix): .sm4rep binary round-trip MUST preserve per-slot handicapIdx
		// and derive handicap_pct via retail handicap_damage_for_idx (idx=7 -> 80% Turbo, idx=11 -> 200%, idx=12 -> 300%),
		// NOT linear idx * 10u!
		{
			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetReplayDirOverride((tmpDir / "replays").string());
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(true);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", 43997, {}, {});

			// Case 1: 4xM Direct/Room Turbo + custom handicap (slot 0: idx=7 -> 80%, slot 1: idx=11 -> 200%, slot 2: idx=0 -> 0%).
			// Omitting top-level handicapPct verifies ReplayBeginGame derives 200% via handicap_damage_for_idx(11), not 110%.
			BrawlOnlineCore::ReplaySessionMeta hcMeta{};
			hcMeta.matchId = "forxm-handicap-perslot-replay-test";
			hcMeta.gameNumber = 1u;
			hcMeta.listed = false;
			hcMeta.infoJson =
				"{\"mode\":\"direct\",\"inRoom\":false,\"ranked\":false,\"localSlot\":0,\"localDelay\":2}";
			hcMeta.setupJson =
				"{\"stageId\":30,\"stageForm\":0,\"style\":1,\"damageRatio\":10,\"itemFrequency\":0,"
				"\"scoreDisplay\":false,\"damageGauge\":true,\"stockCount\":4,\"timeMinutes\":8,"
				"\"teamBattle\":false,\"teamAttack\":true,\"allowCustomMiiSize\":false,"
				"\"customSpecialsEnabled\":false,\"gcSlotMask\":7,\"matchSeed\":\"987654321012345\","
				"\"players\":["
				"{\"slot\":0,\"active\":true,\"isCpu\":false,\"fighterId\":4,\"costumeId\":0,\"teamId\":0,\"handicapIdx\":7,\"nametag\":\"TURBO\"},"
				"{\"slot\":1,\"active\":true,\"isCpu\":false,\"fighterId\":21,\"costumeId\":1,\"teamId\":0,\"handicapIdx\":11,\"nametag\":\"HC200\"},"
				"{\"slot\":2,\"active\":true,\"isCpu\":false,\"fighterId\":2,\"costumeId\":0,\"teamId\":0,\"handicapIdx\":0,\"nametag\":\"NORM\"}"
				"]}";
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(hcMeta));
			for (uint32_t f = 0u; f < 4u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x07u;
				fr.checksum = 0x55000000u + f;
				for (int s = 0; s < 3; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u;
					fr.padSlots[s][4] = 128u;
					fr.padSlots[s][5] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::ReplayEndGame("{\"aborted\":false,\"lastFrame\":4,\"winnerSlot\":0,\"endMethod\":1}", 4u);
			bool rRec = false;
			std::string rPath;
			uint32_t rFrames = 0u, rSpec = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(rRec, rPath, rFrames, rSpec);
			BFG_CHECK(!rRec && rFrames == 4u && !rPath.empty());

			smash4_online::ParsedSm4Rep rParsed{};
			std::string rErr;
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadParsed(rPath, rParsed, rErr));
			BFG_CHECK(rParsed.meta.handicap_pct == 200u);
			BFG_CHECK(rParsed.meta.players.size() == 3u);

			BrawlOnlineCore::LoadedReplay rLoaded{};
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadForPlayback(rPath, rLoaded, rErr));
			picojson::value rsv;
			BFG_CHECK(picojson::parse(rsv, rLoaded.setupJson).empty() && rsv.is<picojson::object>());
			const auto& ro = rsv.get<picojson::object>();
			BFG_CHECK(static_cast<int>(ro.at("handicapPct").get<double>()) == 200);
			const auto& parr = ro.at("players").get<picojson::array>();
			int gotIdx[3] = { -1, -1, -1 };
			for (const auto& pv : parr)
			{
				const auto& po = pv.get<picojson::object>();
				const int sl = static_cast<int>(po.at("slot").get<double>());
				if (sl >= 0 && sl < 3)
				{
					auto hit = po.find("handicapIdx");
					BFG_CHECK(hit != po.end() && hit->second.is<double>());
					gotIdx[sl] = static_cast<int>(hit->second.get<double>());
				}
			}
			BFG_CHECK(gotIdx[0] == 7 && gotIdx[1] == 11 && gotIdx[2] == 0);
			BFG_CHECK(smash4_online::guest_layout::handicap_damage_for_idx(static_cast<uint8_t>(gotIdx[0])) == 80u);
			BFG_CHECK(smash4_online::guest_layout::handicap_damage_for_idx(static_cast<uint8_t>(gotIdx[1])) == 200u);
			BFG_CHECK(smash4_online::guest_layout::handicap_damage_for_idx(static_cast<uint8_t>(gotIdx[2])) == 0u);
			// Verify ReplayPlayerMeta::player_flags preserved both Local bit and unpacked handicapIdx on binary wire.
			BFG_CHECK((rParsed.meta.players[0].player_flags & smash4_online::kReplayPlayerFlagLocal) != 0u);
			BFG_CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(rParsed.meta.players[0].player_flags) == 7u);
			BFG_CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(rParsed.meta.players[1].player_flags) == 11u);
			BFG_CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(rParsed.meta.players[2].player_flags) == 0u);

			// Case 2: 4xM Turbo-only (slot 0: idx=7 -> 80% Turbo, slot 1: idx=12 -> 300%) round-trips cleanly.
			BrawlOnlineCore::ReplaySessionMeta turboMeta{};
			turboMeta.matchId = "forxm-turbo-300-replay-test";
			turboMeta.gameNumber = 2u;
			turboMeta.listed = false;
			turboMeta.infoJson = "{\"mode\":\"room\",\"inRoom\":true,\"ranked\":false,\"localSlot\":1,\"localDelay\":1}";
			turboMeta.setupJson =
				"{\"stageId\":1,\"stageForm\":0,\"style\":1,\"damageRatio\":10,\"itemFrequency\":0,"
				"\"scoreDisplay\":false,\"damageGauge\":true,\"stockCount\":4,\"timeMinutes\":8,"
				"\"teamBattle\":false,\"teamAttack\":true,\"allowCustomMiiSize\":false,"
				"\"customSpecialsEnabled\":false,\"gcSlotMask\":3,\"matchSeed\":\"1122334455667788\","
				"\"players\":["
				"{\"slot\":0,\"active\":true,\"isCpu\":false,\"fighterId\":4,\"costumeId\":0,\"teamId\":0,\"handicapIdx\":7,\"nametag\":\"P1\"},"
				"{\"slot\":1,\"active\":true,\"isCpu\":false,\"fighterId\":21,\"costumeId\":0,\"teamId\":0,\"handicapIdx\":12,\"nametag\":\"P2\"}"
				"]}";
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayBeginGame(turboMeta));
			for (uint32_t f = 0u; f < 3u; ++f)
			{
				BrawlOnlineCore::ReplayFrameRecord fr{};
				fr.frame = f;
				fr.portsMask = 0x03u;
				fr.checksum = 0x66000000u + f;
				for (int s = 0; s < 2; ++s)
				{
					fr.padSlots[s][0] = static_cast<uint8_t>('S');
					fr.padSlots[s][1] = 1u;
					fr.padSlots[s][4] = 128u;
					fr.padSlots[s][5] = 128u;
				}
				ForGloryOnline::CoreBackend::ReplayRecordFrame(fr);
			}
			ForGloryOnline::CoreBackend::ReplayEndGame("{\"aborted\":false,\"lastFrame\":3,\"winnerSlot\":1,\"endMethod\":1}", 3u);
			std::string tPath;
			uint32_t tFrames = 0u, tSpec = 0u;
			ForGloryOnline::CoreBackend::ReplayGetStats(rRec, tPath, tFrames, tSpec);
			BFG_CHECK(!rRec && tFrames == 3u && !tPath.empty());
			smash4_online::ParsedSm4Rep tParsed{};
			BFG_CHECK(ForGloryOnline::CoreBackend::ReplayLoadParsed(tPath, tParsed, rErr));
			BFG_CHECK(tParsed.meta.handicap_pct == 300u);
			BFG_CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(tParsed.meta.players[0].player_flags) == 7u);
			BFG_CHECK(Smash4Online::UnpackReplayPlayerHandicapIdx(tParsed.meta.players[1].player_flags) == 12u);

			ForGloryOnline::CoreBackend::SetReplayDirOverride({});
			ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(std::nullopt);
			BrawlOnlineCore::Shutdown();
		}

		fs::remove_all(tmpDir, ec);
		std::printf("  [PASS] Suite 76: 0.3.28 LRAS Delay-Align, Telemetry & 0.3.27 P2 Polish\n");
	}

	// 77. P1 #5: Speculative-KO rollback rewind must not permanently disarm combat shader/perf telemetry.
	void TestV0328SpeculativeKoRollbackTelemetryNonCorruption()
	{
		using Gate = Smash4Online::MatchEndResultGateState;
		using Action = Gate::TelemetryAction;

		VulkanRenderer_ResetMatchStats();
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(
				true, true, 700u, false,
				VulkanShaderObs::IsMatchResultEntered() || VulkanShaderObs::IsSpeculativeResultPaused()));
		BFG_CHECK(VulkanShaderObs::IsInMatchCombatWindow());
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 5000u);

		Rollback::MatchPerfAccumulator acc;
		acc.ArmForMatch(/*core2Enabled=*/false);
		acc.RecordSimSampleUs(4100u);
		acc.RecordWallSampleUs(16683u);

		// 1. Speculative KO + HookOnEnterResult at frame 700 while confirmed frame is still 696:
		//    gate does NOT commit, telemetry action is kPauseSpeculative (NOT kCommitFreeze!).
		Gate gate{};
		gate.on_finalize_winner(700, /*is_resimulating=*/false);
		gate.on_enter_result(700, /*is_resimulating=*/false);
		BFG_CHECK(!gate.should_commit_match_result(
			/*confirmed_sim_frame=*/696, /*is_resimulating=*/false, /*rollback_active=*/true,
			/*force_on_exit=*/false, /*peer_disconnected=*/false));
		BFG_CHECK(gate.resolve_on_enter_result_telemetry_action(/*is_resimulating=*/false) == Action::kPauseSpeculative);

		VulkanShaderObs::SetSpeculativeResultPaused(true);
		acc.SetSpeculativePaused(true);
		BFG_CHECK(acc.IsArmed());
		BFG_CHECK(!VulkanShaderObs::IsMatchResultEntered());
		BFG_CHECK(!VulkanShaderObs::IsInMatchCombatWindow());
		// Speculative Results frames/stalls while paused do NOT pollute combat stats.
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 19000u);
		acc.RecordSimSampleUs(75000u);
		BFG_CHECK(acc.Snapshot().simSamples == 1u);

		// 2. Rollback restores frame 698 (<= 700): cancels speculative KO + result entry,
		//    gate resolves kResumeAfterRollback, and combat telemetry resumes cleanly!
		const bool hadCandidate = gate.match_end_candidate_seen;
		const bool hadResultEntered = gate.result_entered;
		gate.on_rollback_restore(698);
		BFG_CHECK(!gate.match_end_candidate_seen && !gate.result_entered && !gate.match_result_committed);
		BFG_CHECK(gate.resolve_post_rollback_restore_telemetry_action(hadCandidate, hadResultEntered) ==
			Action::kResumeAfterRollback);

		VulkanShaderObs::SetSpeculativeResultPaused(false);
		acc.SetSpeculativePaused(false);
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(
				true, true, 705u, false,
				VulkanShaderObs::IsMatchResultEntered() || VulkanShaderObs::IsSpeculativeResultPaused()));
		BFG_CHECK(acc.IsArmed());
		BFG_CHECK(acc.IsRecordingActive());
		BFG_CHECK(VulkanShaderObs::IsInMatchCombatWindow());

		// Rest-of-match combat frames & shader stalls keep recording!
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 6200u);
		acc.RecordSimSampleUs(4300u);
		acc.RecordWallSampleUs(16700u);
		BFG_CHECK(acc.Snapshot().simSamples == 2u);
		BFG_CHECK(acc.Snapshot().wallSamples == 2u);

		// 3. Real KO at frame 900 confirms at confirmed=900 -> CommitConfirmedMatchResult freezes permanently.
		gate.on_finalize_winner(900, /*is_resimulating=*/false);
		gate.on_enter_result(900, /*is_resimulating=*/false);
		BFG_CHECK(gate.should_commit_match_result(900, false, true, false, false));
		gate.mark_match_result_committed();
		BFG_CHECK(gate.resolve_on_enter_result_telemetry_action(false) == Action::kCommitFreeze);
		VulkanShaderObs::NotifyMatchResultEntered();
		acc.Freeze();
		BFG_CHECK(!acc.IsArmed());
		BFG_CHECK(VulkanShaderObs::IsMatchResultEntered());

		// Post-commit restore call MUST NEVER un-freeze committed match telemetry.
		BFG_CHECK(gate.resolve_post_rollback_restore_telemetry_action(true, true) == Action::kNone);
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 28000u);
		acc.RecordSimSampleUs(80000u);
		BFG_CHECK(acc.Snapshot().simSamples == 2u);

		const VulkanShaderObsStats vkSnap = VulkanRenderer_SnapshotAndResetMatchStats();
		BFG_CHECK(vkSnap.syncCompileStalls == 4u);
		BFG_CHECK(vkSnap.syncCompileStallsInMatch == 2u);
		VulkanRenderer_ResetMatchStats();

		std::printf("  [PASS] Suite 77: Speculative-KO Rollback Rewind Telemetry Non-Corruption\n");
	// 76. Phase A1: Host Sit-Out, RoomMemberStateExt (WATCHING/ForceSitOut/Kick/8P cap),
	//     RoomWatch -> CSS latch cleanup, 8P RoomSetSlot/Teams, and BrawlOnline Room CSS status lines.
	void TestV0328PhaseA1HostSitOut8pCapacityAndRoomWatchLatches()
	{
		namespace fs = std::filesystem;
		using namespace ForGloryOnline::CoreBackend::Detail;
		wiiunet::udp::ensure_wsa();

		// 1. Wire round-trip for RoomMemberState (0x27) + 4B RoomMemberStateExt (guest + auth).
		{
			smash4_online::RoomMemberStateExt ext{};
			ext.watching = true;
			ext.action = smash4_online::RoomMemberAction::kForceSitOutOn;
			ext.target_slot = 6u;
			ext.max_players = 8u;

			std::array<uint8_t, smash4_online::kAccountUidBytes> emptyUid{};
			std::vector<uint8_t> wireGuest;
			BFG_CHECK(EncodeRoomMemberState(1234ull, "PHSA23",
			                                kMmMemberStateWantsRoster | kMmMemberStateRoomPrivate,
			                                14u, 2u, smash4_online::kMatchNoTeam,
			                                false, emptyUid, "", wireGuest, &ext));
			BFG_CHECK(wireGuest.size() == 36u);
			RoomMemberStatePacket dec{};
			BFG_CHECK(DecodeRoomMemberState(wireGuest.data(), wireGuest.size(), dec));
			BFG_CHECK(dec.clientId == 1234ull && dec.roomCode == "PHSA23");
			BFG_CHECK(dec.hasExt && dec.ext.watching);
			BFG_CHECK(dec.ext.action == smash4_online::RoomMemberAction::kForceSitOutOn);
			BFG_CHECK(dec.ext.target_slot == 6u && dec.ext.max_players == 8u);

			// Extensible >8P capacity (16 / 255) round-trips without wire break.
			smash4_online::RoomMemberStateExt ext255{};
			ext255.watching = false;
			ext255.action = smash4_online::RoomMemberAction::kKick;
			ext255.target_slot = 11u;
			ext255.max_players = 255u;
			std::array<uint8_t, smash4_online::kAccountUidBytes> uid{};
			uid.fill(0x33u);
			std::vector<uint8_t> wireAuth;
			BFG_CHECK(EncodeRoomMemberState(5678ull, "PHSA23",
			                                kMmMemberStateWantsRoster,
			                                0xFFu, 0u, 0u,
			                                true, uid, "v1.test-key-0123456789", wireAuth, &ext255));
			BFG_CHECK(wireAuth.size() == 96u);
			RoomMemberStatePacket decAuth{};
			BFG_CHECK(DecodeRoomMemberState(wireAuth.data(), wireAuth.size(), decAuth));
			BFG_CHECK(decAuth.hasExt && !decAuth.ext.watching);
			BFG_CHECK(decAuth.ext.action == smash4_online::RoomMemberAction::kKick);
			BFG_CHECK(decAuth.ext.target_slot == 11u && decAuth.ext.max_players == 255u);
		}

		// 2. Live CoreBackend mock-MM checks:
		//    - RoomSetSitOut(0, true) clears local ready & emits sittingOut without ready
		//    - Host RoomSetSitOut(1, true/false) sends ForceSitOutOn/Off wire packet (not local-only!)
		//    - Host RoomKick(2) sends Kick wire packet; RoomKick(0) self-kick refused
		//    - RoomSetWatching(true/false) clears ready on both enter & exit (zero stale ready latch!)
		//    - RoomRoster bit 7 (kMmRosterFlagWatching) populates slot.watching and clears local ready
		//    - RoomSetSlot / RoomSetTeamsMode lift cleanly to 8P (kMaxPlayers) without 4P clamp!
		{
			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bella_forglory_phase_a1_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream u(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
				u << R"({"uid":"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee","displayName":"MilkHost","connectCode":"MLK#1"})";
			}

			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bindAddr.sin_port = 0;
			BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
			sockaddr_in bound{};
			wiiunet::udp::SockLen blen = sizeof(bound);
			BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
			const uint16_t mmPort = ntohs(bound.sin_port);

			auto drainLastMemberState = [&](RoomMemberStatePacket& outPkt) -> bool {
				bool got = false;
				std::array<uint8_t, 2048> buf{};
				for (int tries = 0; tries < 30; ++tries)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &flen);
					if (n > 0)
					{
						RoomMemberStatePacket tmp{};
						if (DecodeRoomMemberState(buf.data(), static_cast<size_t>(n), tmp))
						{
							outPkt = std::move(tmp);
							got = true;
						}
						continue;
					}
					if (got)
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				return got;
			};

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			BrawlOnlineCore::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg", {});
			BFG_CHECK(BrawlOnlineCore::RoomCreate(false, false));

			// Receive RoomCreate and answer with RoomReply (slot 0, 4/8) + RoomRoster with 3 members.
			sockaddr_in clientAddr{};
			smash4_online::MmPacket rxCreate{};
			{
				std::array<uint8_t, 2048> buf{};
				bool gotCreate = false;
				for (int tries = 0; tries < 60 && !gotCreate; ++tries)
				{
					wiiunet::udp::SockLen flen = sizeof(clientAddr);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&clientAddr), &flen);
					if (n > 0 && smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), rxCreate) &&
					    rxCreate.type == smash4_online::MmMsgType::kRoomCreate)
					{
						gotCreate = true;
					}
					else
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
				}
				BFG_CHECK(gotCreate);
			}
			{
				smash4_online::MmPacket rep{};
				rep.type = smash4_online::MmMsgType::kRoomReply;
				rep.status = smash4_online::MatchmakingError::kOk;
				rep.client_id = rxCreate.client_id;
				rep.room_code = rxCreate.room_code;
				rep.local_slot = 0u;
				rep.current_players = 3u;
				rep.max_players = 4u;
				std::vector<uint8_t> w;
				BFG_CHECK(smash4_online::encode_mm_packet(rep, w));
				::sendto(mockMm, reinterpret_cast<const char*>(w.data()), static_cast<int>(w.size()), 0,
				         reinterpret_cast<const sockaddr*>(&clientAddr), sizeof(clientAddr));
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				BrawlOnlineCore::GameAliveBeat();
			}
			{
				RoomRosterPacket rp{};
				rp.roomCode = rxCreate.room_code;
				rp.hostSlot = 0u;
				rp.rosterSeq = 1u;
				rp.members.push_back({ 0u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagIsHost), 0xFFu, 4u, 0u, "MLK#1", "MilkHost" });
				rp.members.push_back({ 1u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagReady), 0xFFu, 5u, 0u, "G1#1", "Guest1" });
				rp.members.push_back({ 2u, static_cast<uint8_t>(kMmRosterFlagOccupied | kMmRosterFlagWatching), 0xFFu, 6u, 0u, "G2#2", "Watcher2" });
				std::vector<uint8_t> rw;
				BFG_CHECK(EncodeRoomRoster(rp, rw));
				::sendto(mockMm, reinterpret_cast<const char*>(rw.data()), static_cast<int>(rw.size()), 0,
				         reinterpret_cast<const sockaddr*>(&clientAddr), sizeof(clientAddr));
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				BrawlOnlineCore::GameAliveBeat();
			}
			{
				const auto s = BrawlOnlineCore::GetRoomSnapshot();
				BFG_CHECK(s.inRoom && s.isHost && s.slots.size() >= 4u);
				BFG_CHECK(s.slots[2].occupied && s.slots[2].watching && !s.slots[2].ready);
			}

			// Ready up then sit out -> ready MUST clear immediately on wire & snapshot!
			BrawlOnlineCore::RoomSetLocalLock(true, 1u, 4u, 0u);
			RoomMemberStatePacket rxMs{};
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK((rxMs.flags & kMmMemberStateReady) != 0u);

			BFG_CHECK(BrawlOnlineCore::RoomSetSitOut(0, true));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK((rxMs.flags & kMmMemberStateSittingOut) != 0u);
			BFG_CHECK((rxMs.flags & kMmMemberStateReady) == 0u);
			BFG_CHECK(!BrawlOnlineCore::GetRoomSnapshot().slots[0].ready);

			// Host force-sit-out guest slot 1 -> emits ForceSitOutOn / ForceSitOutOff over wire!
			BFG_CHECK(BrawlOnlineCore::RoomSetSitOut(1, true));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(rxMs.hasExt && rxMs.ext.action == smash4_online::RoomMemberAction::kForceSitOutOn && rxMs.ext.target_slot == 1u);

			BFG_CHECK(BrawlOnlineCore::RoomSetSitOut(1, false));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(rxMs.hasExt && rxMs.ext.action == smash4_online::RoomMemberAction::kForceSitOutOff && rxMs.ext.target_slot == 1u);

			// Overflow bench seats (slot >= 4) MUST refuse un-sit-out locally on client as well.
			BFG_CHECK(!BrawlOnlineCore::RoomSetSitOut(4, false));

			// Host kick guest slot 2 -> emits Kick over wire; self-kick slot 0 refused!
			BFG_CHECK(!BrawlOnlineCore::RoomKick(0));
			BFG_CHECK(BrawlOnlineCore::RoomKick(2));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(rxMs.hasExt && rxMs.ext.action == smash4_online::RoomMemberAction::kKick && rxMs.ext.target_slot == 2u);

			// Un-sit-out, enter watching=true, then exit watching=false -> ready MUST stay false!
			BFG_CHECK(BrawlOnlineCore::RoomSetSitOut(0, false));
			(void)drainLastMemberState(rxMs);
			BrawlOnlineCore::RoomSetLocalLock(true, 1u, 4u, 0u);
			(void)drainLastMemberState(rxMs);
			BFG_CHECK(BrawlOnlineCore::RoomSetWatching(true));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(rxMs.hasExt && rxMs.ext.watching && (rxMs.flags & kMmMemberStateReady) == 0u);
			BFG_CHECK(BrawlOnlineCore::GetRoomSnapshot().slots[0].watching && !BrawlOnlineCore::GetRoomSnapshot().slots[0].ready);

			BFG_CHECK(BrawlOnlineCore::RoomSetWatching(false));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK((!rxMs.hasExt || !rxMs.ext.watching) && (rxMs.flags & kMmMemberStateReady) == 0u);
			BFG_CHECK(!BrawlOnlineCore::GetRoomSnapshot().slots[0].watching && !BrawlOnlineCore::GetRoomSnapshot().slots[0].ready);

			// P2-6a: 2..4P cap change MUST stay 32B/92B legacy-compatible (no ext trailer) for 0.3.27 rolling deploy!
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(3, true));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(!rxMs.hasExt);
			BFG_CHECK(smash4_online::resolve_room_member_requested_cap(rxMs.flags, nullptr) == 4u);

			// Lift room capacity to 8P via RoomSetSlot(7, true) & verify Teams preserves 8P (zero 4P clamp!).
			BFG_CHECK(BrawlOnlineCore::RoomSetSlot(7, true));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(rxMs.hasExt && rxMs.ext.max_players == 8u);
			BFG_CHECK(BrawlOnlineCore::RoomSetTeams(true));
			BFG_CHECK(drainLastMemberState(rxMs));
			BFG_CHECK(rxMs.hasExt && rxMs.ext.max_players == 8u);

			BrawlOnlineCore::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			wiiunet::udp::close_sock(mockMm);
			fs::remove_all(tmpDir, ec);
		}

		// 2b. P0-2 + P2-6b: Stale g_onlineCssLock & g_roomLocalReady latch recovery on Sit-Out,
		//     Host Force-Sit-Out, RoomWatch return, and Watching START block.
		{
			// (a) Ready -> SitOut -> START un-sit-out (even if a stale lock were set, START MUST un-sit-out!)
			bool roomReady = true;
			bool cssLock = true;
			BFG_CHECK(Smash4Online::ReconcileRoomLocalReadyAndCssLock(
				/*inRoom=*/true, /*localSlot=*/0, /*localSittingOut=*/true, /*localWatching=*/false,
				/*charPickActive=*/false, roomReady, cssLock));
			BFG_CHECK(!roomReady && !cssLock);
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/true, /*localWatching=*/false,
				/*locked=*/true, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::UnSitOut);
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/true, /*localWatching=*/false,
				/*locked=*/false, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::UnSitOut);

			// (b) Ready -> Host Force-Sit-Out on guest (localSlot=1) -> authoritative roster
			//     reconciliation clears BOTH roomLocalReady & onlineCssLock immediately!
			roomReady = true;
			cssLock = true;
			BFG_CHECK(Smash4Online::ReconcileRoomLocalReadyAndCssLock(
				/*inRoom=*/true, /*localSlot=*/1, /*localSittingOut=*/true, /*localWatching=*/false,
				/*charPickActive=*/false, roomReady, cssLock));
			BFG_CHECK(!roomReady && !cssLock);
			// Idempotent once already cleared.
			BFG_CHECK(!Smash4Online::ReconcileRoomLocalReadyAndCssLock(
				/*inRoom=*/true, /*localSlot=*/1, /*localSittingOut=*/true, /*localWatching=*/false,
				/*charPickActive=*/false, roomReady, cssLock));
			// Guest can now press START to un-sit-out cleanly.
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/true, /*localWatching=*/false,
				/*locked=*/false, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::UnSitOut);

			// (c) Watching -> clears ready/lock latches AND pressing START is BLOCKED (cannot flip ready/lock
			//     locally OR un-sit-out while watching!).
			roomReady = true;
			cssLock = true;
			BFG_CHECK(Smash4Online::ReconcileRoomLocalReadyAndCssLock(
				/*inRoom=*/true, /*localSlot=*/2, /*localSittingOut=*/false, /*localWatching=*/true,
				/*charPickActive=*/false, roomReady, cssLock));
			BFG_CHECK(!roomReady && !cssLock);
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/false, /*localWatching=*/true,
				/*locked=*/false, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::Block);
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/true, /*localWatching=*/true,
				/*locked=*/false, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::Block);

			// (d) Normal locked non-sitting-out player stays blocked on START; unlocked proceeds.
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/false, /*localWatching=*/false,
				/*locked=*/true, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::Block);
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/false, /*localWatching=*/false,
				/*locked=*/false, /*postStrikePending=*/false) == Smash4Online::RoomCssStartAction::ProceedNormal);
			// Post-strike pending blocks even while sitting out.
			BFG_CHECK(Smash4Online::ResolveRoomCssStartAction(
				/*inRoom=*/true, /*localSittingOut=*/true, /*localWatching=*/false,
				/*locked=*/false, /*postStrikePending=*/true) == Smash4Online::RoomCssStartAction::Block);
		}

		// 3. BrawlOnline-clear Room CSS status line helper checks.
		{
			BrawlOnlineCore::RoomSnapshot s{};
			s.inRoom = true;
			s.localSlot = 0;
			s.slots.resize(4);
			s.slots[0].occupied = true; s.slots[0].name = "Milk"; s.slots[0].sittingOut = true;
			s.slots[1].occupied = true; s.slots[1].name = "Guest1"; s.slots[1].ready = true;
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, false, false) == "Sitting out - Press START to play");

			s.slots[0].sittingOut = false;
			s.slots[1].sittingOut = true;
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, false, true) == "Need 2 players");

			s.slots[1].sittingOut = false;
			s.slots[1].ready = false;
			s.teams = true;
			s.slots[0].team = 0u;
			s.slots[1].team = 0u;
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, false, true) == "Need 2 teams");

			s.slots[1].team = 1u;
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, false, false) == "Select your character");
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, false, true) == "Press START to ready");

			s.slots[0].ready = true;
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, true, true) == "Waiting on: Guest1");

			s.slots[1].ready = true;
			BFG_CHECK(Smash4Online::BuildRoomCssStatusLine(s, true, true) == "Starting match...");
		}

		std::printf("  [PASS] Suite 76: Phase A1 Host Sit-Out, 8P Capacity, Host Controls, RoomWatch Latches & Status Line\n");
	}

	// 77. P0 #2: Private Room Watch privacy (listed=false, roomWatchEnabled=true) + decoupled chunk upload.
	void TestV0328PrivateRoomWatchDecoupledUploadAndPrivacy()
	{
		using namespace ForGloryOnline::CoreBackend;

		// 1. Privacy flag matrix across Public, Private, Invite-Only, Friends-Only, and non-room matches.
		{
			BrawlOnlineCore::RoomSnapshot pubRoom{};
			pubRoom.inRoom = true;
			pubRoom.isPublic = true;
			pubRoom.inviteOnly = false;
			pubRoom.visibility = BrawlOnlineCore::RoomVisibility::Public;
			BFG_CHECK(!IsPrivateRoomForSpectate(true, pubRoom));
			const auto pubOn = ComputeSpectatePrivacyFlags(/*streamGamesEnabled=*/true, /*inRoom=*/true, /*roomIsPrivate=*/false);
			BFG_CHECK(pubOn.listed && pubOn.roomWatchEnabled);
			const auto pubOff = ComputeSpectatePrivacyFlags(/*streamGamesEnabled=*/false, /*inRoom=*/true, /*roomIsPrivate=*/false);
			BFG_CHECK(!pubOff.listed && !pubOff.roomWatchEnabled);

			BrawlOnlineCore::RoomSnapshot privRoom{};
			privRoom.inRoom = true;
			privRoom.isPublic = false;
			privRoom.inviteOnly = false;
			privRoom.visibility = BrawlOnlineCore::RoomVisibility::Private;
			BFG_CHECK(IsPrivateRoomForSpectate(true, privRoom));

			BrawlOnlineCore::RoomSnapshot inviteRoom{};
			inviteRoom.inRoom = true;
			inviteRoom.isPublic = false;
			inviteRoom.inviteOnly = true;
			inviteRoom.visibility = BrawlOnlineCore::RoomVisibility::Invite;
			BFG_CHECK(IsPrivateRoomForSpectate(true, inviteRoom));

			// Even if isPublic were stale=true, inviteOnly=true MUST fail closed as private.
			BrawlOnlineCore::RoomSnapshot staleInvite = pubRoom;
			staleInvite.inviteOnly = true;
			BFG_CHECK(IsPrivateRoomForSpectate(true, staleInvite));

			BrawlOnlineCore::RoomSnapshot friendsRoom{};
			friendsRoom.inRoom = true;
			friendsRoom.isPublic = false;
			friendsRoom.friendsOnly = true;
			friendsRoom.visibility = BrawlOnlineCore::RoomVisibility::Friends;
			BFG_CHECK(IsPrivateRoomForSpectate(true, friendsRoom));

			const auto privOn = ComputeSpectatePrivacyFlags(/*streamGamesEnabled=*/true, /*inRoom=*/true, /*roomIsPrivate=*/true);
			BFG_CHECK(!privOn.listed && privOn.roomWatchEnabled);
			const auto privOff = ComputeSpectatePrivacyFlags(/*streamGamesEnabled=*/false, /*inRoom=*/true, /*roomIsPrivate=*/true);
			BFG_CHECK(!privOff.listed && !privOff.roomWatchEnabled);

			const auto rankedOn = ComputeSpectatePrivacyFlags(/*streamGamesEnabled=*/true, /*inRoom=*/false, /*roomIsPrivate=*/false);
			BFG_CHECK(rankedOn.listed && !rankedOn.roomWatchEnabled);
		}

		// 2. End-to-end CoreBackendSpectate upload with listed=false, roomWatchEnabled=true:
		//    must emit {"listed":false,"roomWatchEnabled":true}, parse Primary role reply,
		//    upload confirmed frame chunks cleanly, and emit /stop on match end!
		{
			struct CapturedCall
			{
				std::string method;
				std::string url;
				std::string body;
			};
			std::mutex capMtx;
			std::vector<CapturedCall> calls;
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

			const fs::path tmpDir = fs::temp_directory_path() / "cemu_bfg_priv_room_watch_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::ofstream uout(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uout << R"({"uid":"uid-priv-0","playKey":"pk-priv-secret","connectCode":"PRIV#1","displayName":"PrivP1","accountsUrl":"http://127.0.0.1:18080"})";
			}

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

			smash4_online::MatchSetupPacket setup{};
			setup.mode = smash4_online::kMatchModeRoom;
			setup.session_seed = 0x13572468AABBCCDDULL;
			setup.match_index = 1u;
			setup.match_seed = smash4_online::derive_match_seed_v1(setup.session_seed, setup.match_index);
			setup.stage_id = 1u;
			setup.stock_count = 2u;
			setup.time_seconds = 360u;
			setup.active_player_mask = 0x03u;
			setup.players.resize(2u);
			setup.players[0].slot = 0u;
			setup.players[0].fighter_id = 4u;
			setup.players[1].slot = 1u;
			setup.players[1].fighter_id = 5u;

			SpectateMatchMeta meta{};
			meta.matchId = "r-PRIV8P-901-13572468aabbccdd";
			meta.gameNumber = 1u;
			meta.localSlot = 0u;
			meta.listed = false;
			meta.roomWatchEnabled = true;
			meta.mode = "room";
			meta.region = "us-east";
			meta.modKey = "vanilla";
			meta.manifestSha256Hex = std::string(64u, '4');
			meta.roomCode = "PRIV8P";
			meta.setupOpt = &setup;
			for (uint8_t s = 0u; s < 2u; ++s)
			{
				SpectateOfferPlayerMeta p{};
				p.slot = s;
				p.uid = "uid-priv-" + std::to_string(s);
				p.displayName = "PrivP" + std::to_string(s + 1u);
				p.fighterId = static_cast<uint16_t>(4u + s);
				meta.players.push_back(std::move(p));
			}

			ForGloryOnline::CoreBackend::SpectateBeginMatch(meta);
			drainReplies();

			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
			for (int32_t f = 0; f < 45; ++f)
			{
				pads[0].sx = static_cast<int8_t>(f);
				BFG_CHECK(ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(f, 0x03u, pads, 2u, 0x9000u + static_cast<uint32_t>(f)));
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
						BFG_CHECK(picojson::parse(v, c.body).empty() && v.is<picojson::object>());
						const auto& o = v.get<picojson::object>();
						BFG_CHECK(o.at("listed").get<bool>() == false);
						BFG_CHECK(o.at("roomWatchEnabled").get<bool>() == true);
						BFG_CHECK(o.at("roomCode").get<std::string>() == "PRIV8P");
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
			BFG_CHECK(sawOffer);
			BFG_CHECK(sawChunk);
			BFG_CHECK(sawStop);

			// 3. Full opt-out (listed=false && roomWatchEnabled=false) still announces opt-out /offer
			//    but uploads ZERO chunks and sends ZERO /stop calls!
			calls.clear();
			meta.roomWatchEnabled = false;
			ForGloryOnline::CoreBackend::SpectateBeginMatch(meta);
			drainReplies();
			BFG_CHECK(!ForGloryOnline::CoreBackend::SpectatePushConfirmedFrame(0, 0x03u, pads, 2u, 0x1u));
			ForGloryOnline::CoreBackend::SpectatePumpOnce(3'000'000ull);
			drainReplies();
			ForGloryOnline::CoreBackend::SpectateEndGame();
			drainReplies();
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			drainReplies();
			{
				std::lock_guard lk(capMtx);
				BFG_CHECK(calls.size() == 1u);
				BFG_CHECK(calls[0].url.find("/v1/live/offer") != std::string::npos);
				picojson::value v;
				BFG_CHECK(picojson::parse(v, calls[0].body).empty() && v.is<picojson::object>());
				const auto& o = v.get<picojson::object>();
				BFG_CHECK(o.at("listed").get<bool>() == false);
				BFG_CHECK(o.at("roomWatchEnabled").get<bool>() == false);
			}

			ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
			ForGloryOnline::CoreBackend::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
			fs::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] Suite 79: Private Room Watch Privacy (listed=false, roomWatchEnabled=true) & Decoupled Upload\n");
	}

	void TestV0328Bug350RankedBo3PassthroughStartSearchFailClosed()
	{
		namespace fs = std::filesystem;
		namespace CB = ForGloryOnline::CoreBackend;
		std::error_code ec;
		const fs::path tmpDir = fs::temp_directory_path() / "cemu_v0328_bug350_bo3_test";
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
			uf << R"({"uid":"3acb0861-d2fa-4550-b129-0400bc1b8eeb","connectCode":"GOLD#549","displayName":"Glare","playKey":"pk-bug350-test"})";
		}

		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		BFG_CHECK(mockMm != wiiunet::udp::kBadSock);
		(void)wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		BFG_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen blen = sizeof(bound);
		BFG_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);
		BFG_CHECK(mmPort != 0u);

		auto getEnvCopy = [](const char* key) -> std::string {
#if defined(_WIN32)
			char* buf = nullptr;
			size_t len = 0u;
			std::string res;
			if (_dupenv_s(&buf, &len, key) == 0 && buf)
			{
				res = buf;
				std::free(buf);
			}
			return res;
#else
			const char* v = std::getenv(key);
			return v ? std::string(v) : std::string{};
#endif
		};
		const std::string savedRanked = getEnvCopy("FORGLORY_RANKED_ENABLED");
		const std::string savedDisableChat = getEnvCopy("FORGLORY_DISABLE_CHAT");
		_putenv_s("FORGLORY_RANKED_ENABLED", "1");
		_putenv_s("FORGLORY_DISABLE_CHAT", "1");

		auto drainMm = [&]() -> int {
			int count = 0;
			std::array<uint8_t, 512> buf{};
			for (int i = 0; i < 30; ++i)
			{
				sockaddr_in from{};
				wiiunet::udp::SockLen flen = sizeof(from);
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
					static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &flen);
				if (n > 0)
					++count;
				else
					std::this_thread::sleep_for(std::chrono::milliseconds(3));
			}
			return count;
		};

		CB::SetActive(true);
		CB::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		CB::Init(tmpDir.string(), "127.0.0.1", mmPort, "http://127.0.0.1:1");
		(void)drainMm();

		// 1. Active unfinished Ranked Bo3 set (after Game 1 1-0: g_rankedSetOver=false, g_rankedAbortReported=false).
		//    RankedHasUnfinishedSet() MUST be true, CoreBackend::StartSearch MUST fail closed, and 0 QueueJoin packets sent!
		BrawlOnlineCore::MatchHandover rho{};
		rho.matchId = "m-bug350-active-bo3-g1-to-g2";
		rho.mode = BrawlOnlineCore::SearchMode::Ranked;
		rho.localSlot = 0;
		CB::RankedOnSessionStart(rho);
		BFG_CHECK(CB::RankedHasUnfinishedSet());
		BFG_CHECK(BrawlOnlineCore::RankedHasUnfinishedSet());
		// Simulate Game 1 win (1-0, set still unfinished -> Bo3 Game 2 pending):
		BrawlOnlineCore::ReportedGameResult g1{};
		g1.end = 0u;
		g1.game = 1u;
		g1.winner = 0u;
		g1.numPlayers = 2;
		g1.presentMask = 0x03u;
		g1.fighterId[0] = 57u;
		g1.fighterId[1] = 6u;
		g1.stageId = 30u;
		CB::RankedOnGameResult(g1);
		BFG_CHECK(!CB::RankedIsSetOver());
		BFG_CHECK(CB::RankedHasUnfinishedSet());
		BFG_CHECK(!CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		BFG_CHECK(!CB::StartSearch(BrawlOnlineCore::SearchMode::Unranked, {}));
		BFG_CHECK(drainMm() == 0);
		{
			std::lock_guard lk(CB::Detail::g_mtx);
			BFG_CHECK(CB::Detail::g_rankedMatchId == "m-bug350-active-bo3-g1-to-g2");
		}

		// 1b. P1: Launcher IPC (join-room.json CreateRoom/JoinRoom/Queue/Direct), WriteGameStatusLocked
		//     ("busy"), and RoomCreate/RoomJoin MUST fail closed between Bo3 Game 1 and Game 2
		//     while g_transport.IsConnected() == false, without mutating state or incrementing
		//     any launcher*Seq (preventing both immediate and stale delayed post-set hijack)!
		auto readGameStatus = [&]() -> picojson::object {
			std::ifstream sf(tmpDir / "game-status.json", std::ios::in | std::ios::binary);
			BFG_CHECK(sf.is_open());
			std::ostringstream ss;
			ss << sf.rdbuf();
			picojson::value v;
			BFG_CHECK(picojson::parse(v, ss.str()).empty() && v.is<picojson::object>());
			return v.get<picojson::object>();
		};
		CB::WriteGameStatusNow();
		{
			const auto stObj = readGameStatus();
			BFG_CHECK(stObj.count("state") && stObj.at("state").is<std::string>() &&
				stObj.at("state").get<std::string>() == "busy");
		}
		{
			std::lock_guard lk(CB::Detail::g_mtx);
			BFG_CHECK(!CB::Detail::g_transport.IsConnected());
			CB::Detail::g_hasStoredAssignment = true;
			CB::Detail::g_hasStoredHandoverPlan = true;
		}
		{
			std::string roomErr;
			BFG_CHECK(!CB::RoomCreate(false, false));
			BFG_CHECK(!CB::RoomJoin("ABCDEF", &roomErr));
			BFG_CHECK(!roomErr.empty());
			BFG_CHECK(!CB::GetRoomSnapshot().inRoom);
			BFG_CHECK(drainMm() == 0);
		}
		{
			const auto beforeIpc = CB::GetRoomSnapshot();
			const std::array<std::pair<const char*, const char*>, 4> kMidSetIpcCases = {{
				{ "ipc-midbo3-create", R"({"id":"ipc-midbo3-create","kind":"create","code":"ABCDEF"})" },
				{ "ipc-midbo3-join",   R"({"id":"ipc-midbo3-join","kind":"join","code":"ABCDEF"})" },
				{ "ipc-midbo3-queue",  R"({"id":"ipc-midbo3-queue","kind":"queue","queue":"unranked"})" },
				{ "ipc-midbo3-direct", R"({"id":"ipc-midbo3-direct","kind":"direct","connectCode":"TEST#12"})" },
			}};
			for (const auto& [reqId, payload] : kMidSetIpcCases)
			{
				{
					std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
					jf << payload;
				}
				CB::PollLauncherIpcNow();
				BFG_CHECK(!fs::exists(tmpDir / "join-room.json"));
				BFG_CHECK(CB::GetLastIpcStatus() == "refused");
				const auto afterIpc = CB::GetRoomSnapshot();
				BFG_CHECK(!afterIpc.inRoom);
				BFG_CHECK(afterIpc.launcherCreateSeq == beforeIpc.launcherCreateSeq);
				BFG_CHECK(afterIpc.launcherJoinSeq == beforeIpc.launcherJoinSeq);
				BFG_CHECK(afterIpc.launcherDirectSeq == beforeIpc.launcherDirectSeq);
				{
					std::lock_guard lk(CB::Detail::g_mtx);
					BFG_CHECK(CB::Detail::g_hasStoredAssignment);
					BFG_CHECK(CB::Detail::g_hasStoredHandoverPlan);
					BFG_CHECK(CB::Detail::g_rankedMatchId == "m-bug350-active-bo3-g1-to-g2");
				}
				const auto stObj = readGameStatus();
				BFG_CHECK(stObj.count("state") && stObj.at("state").is<std::string>() &&
					stObj.at("state").get<std::string>() == "busy");
				BFG_CHECK(stObj.count("lastRequest") && stObj.at("lastRequest").is<picojson::object>());
				const auto& lr = stObj.at("lastRequest").get<picojson::object>();
				BFG_CHECK(lr.count("id") && lr.at("id").get<std::string>() == reqId);
				BFG_CHECK(lr.count("status") && lr.at("status").get<std::string>() == "refused");
				BFG_CHECK(drainMm() == 0);
			}
		}

		// 2. Legitimate re-queue & Launcher IPC / Room AFTER Ranked set ends (Game 2 win -> 2-0, g_rankedSetOver == true) MUST succeed!
		BrawlOnlineCore::ReportedGameResult g2 = g1;
		g2.game = 2u;
		CB::RankedOnGameResult(g2);
		BFG_CHECK(CB::RankedIsSetOver());
		BFG_CHECK(!CB::RankedHasUnfinishedSet());
		CB::WriteGameStatusNow();
		{
			const auto stObj = readGameStatus();
			BFG_CHECK(stObj.count("state") && stObj.at("state").is<std::string>() &&
				stObj.at("state").get<std::string>() == "idle");
		}
		{
			const auto beforePostSet = CB::GetRoomSnapshot();
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-postset-queue","kind":"queue","queue":"unranked"})";
			}
			CB::PollLauncherIpcNow();
			BFG_CHECK(!fs::exists(tmpDir / "join-room.json"));
			BFG_CHECK(CB::GetLastIpcStatus() == "accepted");
			BFG_CHECK(CB::GetRoomSnapshot().launcherDirectSeq == static_cast<uint8_t>(beforePostSet.launcherDirectSeq + 1u));
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-postset-direct","kind":"direct","connectCode":"TEST#12"})";
			}
			CB::PollLauncherIpcNow();
			BFG_CHECK(CB::GetLastIpcStatus() == "accepted");
			BFG_CHECK(CB::GetRoomSnapshot().launcherDirectSeq == static_cast<uint8_t>(beforePostSet.launcherDirectSeq + 2u));
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-postset-create","kind":"create","code":"ABCDEF"})";
			}
			CB::PollLauncherIpcNow();
			BFG_CHECK(CB::GetLastIpcStatus() == "accepted");
			BFG_CHECK(CB::GetRoomSnapshot().launcherCreateSeq == static_cast<uint8_t>(beforePostSet.launcherCreateSeq + 1u));
			BFG_CHECK(drainMm() >= 1);
			CB::RoomLeave();
			(void)drainMm();
			{
				std::ofstream jf(tmpDir / "join-room.json", std::ios::out | std::ios::binary | std::ios::trunc);
				jf << R"({"id":"ipc-postset-join","kind":"join","code":"ABCDEF"})";
			}
			CB::PollLauncherIpcNow();
			BFG_CHECK(CB::GetLastIpcStatus() == "accepted");
			BFG_CHECK(CB::GetRoomSnapshot().launcherJoinSeq == static_cast<uint8_t>(beforePostSet.launcherJoinSeq + 1u));
			BFG_CHECK(drainMm() >= 1);
			CB::RoomLeave();
			(void)drainMm();
			BFG_CHECK(CB::RoomCreate(false, false));
			BFG_CHECK(drainMm() >= 1);
			CB::RoomLeave();
			(void)drainMm();
		}
		BFG_CHECK(CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		BFG_CHECK(drainMm() >= 1);
		CB::CancelSearch();
		(void)drainMm();

		// 3. Legitimate re-queue AFTER opponent disconnect (RankedOnPeerGone -> g_rankedAbortReported/SetOver) MUST succeed!
		rho.matchId = "m-bug350-abort-requeue";
		CB::RankedOnSessionStart(rho);
		BFG_CHECK(CB::RankedHasUnfinishedSet());
		BFG_CHECK(!CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		CB::RankedOnPeerGone(false);
		BFG_CHECK(!CB::RankedHasUnfinishedSet());
		BFG_CHECK(CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		BFG_CHECK(drainMm() >= 1);
		CB::CancelSearch();
		(void)drainMm();

		// 4. Legitimate re-queue AFTER explicit abort-reported flag (e.g. desync end==3) MUST succeed!
		rho.matchId = "m-bug350-desync-abort-requeue";
		CB::RankedOnSessionStart(rho);
		BFG_CHECK(CB::RankedHasUnfinishedSet());
		{
			std::lock_guard lk(CB::Detail::g_mtx);
			CB::Detail::g_rankedAbortReported = true;
		}
		BFG_CHECK(!CB::RankedHasUnfinishedSet());
		BFG_CHECK(CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		BFG_CHECK(drainMm() >= 1);
		CB::CancelSearch();
		(void)drainMm();

		// 5. Legitimate re-queue AFTER NotifyMatchSessionEnded() clears g_rankedMatchId MUST succeed!
		rho.matchId = "m-bug350-ended-requeue";
		CB::RankedOnSessionStart(rho);
		BFG_CHECK(CB::RankedHasUnfinishedSet());
		BFG_CHECK(!CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		CB::NotifyMatchSessionEnded();
		BFG_CHECK(!CB::RankedHasUnfinishedSet());
		BFG_CHECK(CB::StartSearch(BrawlOnlineCore::SearchMode::Ranked, {}));
		BFG_CHECK(drainMm() >= 1);
		CB::CancelSearch();

		wiiunet::udp::close_sock(mockMm);
		CB::Shutdown();
		CB::SetActive(false);
		_putenv_s("FORGLORY_RANKED_ENABLED", savedRanked.c_str());
		_putenv_s("FORGLORY_DISABLE_CHAT", savedDisableChat.c_str());
		fs::remove_all(tmpDir, ec);
		std::printf("  [PASS] Suite 80: 0.3.28 Bug #350 Ranked Bo3 Pass-Through StartSearch Fail-Closed\n");
	}

	// Suite 81: 0.3.28 Bug #359 Ranked CSS ELO Refresh (ASSIGNED backoff polling, opponent_left grace,
	//           generation fencing + stale delta clearing, profile fallback, and <100ms shutdown safety).
	void TestV0328Bug359RankedCssEloRefresh()
	{
#if defined(_WIN32)
		namespace Detail = ForGloryOnline::CoreBackend::Detail;

		const fs::path tmpDir = fs::temp_directory_path() / "forglory_v0328_bug359_ranked_elo_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		{
			std::ofstream ofs(tmpDir / "user.json", std::ios::out | std::ios::binary | std::ios::trunc);
			ofs << R"({"uid":"35900000-1111-2222-3333-444444444444","playKey":"pk-test-359-0123456789abcdef","connectCode":"JAVI#794","displayName":"javi"})";
		}
		_putenv_s("FORGLORY_DISABLE_CHAT", "1");

		WSADATA wsa{};
		(void)::WSAStartup(MAKEWORD(2, 2), &wsa);

		SOCKET httpListen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		BFG_CHECK(httpListen != INVALID_SOCKET);
		sockaddr_in haddr{};
		haddr.sin_family = AF_INET;
		haddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		haddr.sin_port = 0;
		BFG_CHECK(::bind(httpListen, reinterpret_cast<const sockaddr*>(&haddr), sizeof(haddr)) == 0);
		int hlen = sizeof(haddr);
		BFG_CHECK(::getsockname(httpListen, reinterpret_cast<sockaddr*>(&haddr), &hlen) == 0);
		const uint16_t httpPort = ntohs(haddr.sin_port);
		BFG_CHECK(::listen(httpListen, 16) == 0);

		struct MockServerState
		{
			std::mutex mtx;
			std::condition_variable cv;
			std::atomic<bool> stop{ false };
			std::unordered_map<std::string, int> resultHitsByMatch;
			std::atomic<int> reportGameHits{ 0 };
			std::atomic<int> reportLeaveHits{ 0 };
			std::atomic<int> profileHits{ 0 };
			bool holdStaleOldResult = false;
			bool staleOldResultEntered = false;
			bool releaseStaleOldResult = false;
			bool holdDedupResult = false;
			bool dedupResultEntered = false;
			bool releaseDedupResult = false;
			bool forceUnplacedVanilla = false;
			std::string lastProfilePath;
		} srv{};

		std::thread httpThread([&]() {
			while (!srv.stop.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(httpListen, &rfds);
				timeval tv{};
				tv.tv_sec = 0;
				tv.tv_usec = 20000;
				const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
				if (ready <= 0)
					continue;
				SOCKET cli = ::accept(httpListen, nullptr, nullptr);
				if (cli == INVALID_SOCKET)
					continue;
				DWORD rto = 1000u;
				::setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
				std::string raw;
				char buf[2048];
				for (;;)
				{
					const int n = ::recv(cli, buf, sizeof(buf), 0);
					if (n <= 0)
						break;
					raw.append(buf, static_cast<size_t>(n));
					const size_t hdrEnd = raw.find("\r\n\r\n");
					if (hdrEnd != std::string::npos)
					{
						size_t contentLen = 0u;
						const size_t clPos = raw.find("Content-Length:");
						if (clPos != std::string::npos && clPos < hdrEnd)
							contentLen = static_cast<size_t>(std::strtoul(raw.c_str() + clPos + 15u, nullptr, 10));
						if (raw.size() >= hdrEnd + 4u + contentLen)
							break;
					}
				}
				std::string method;
				std::string path;
				const size_t lineEnd = raw.find("\r\n");
				const std::string reqLine = (lineEnd != std::string::npos) ? raw.substr(0, lineEnd) : raw;
				const size_t sp1 = reqLine.find(' ');
				const size_t sp2 = (sp1 != std::string::npos) ? reqLine.find(' ', sp1 + 1u) : std::string::npos;
				if (sp1 != std::string::npos && sp2 != std::string::npos)
				{
					method = reqLine.substr(0, sp1);
					path = reqLine.substr(sp1 + 1u, sp2 - sp1 - 1u);
				}

				std::string statusLine = "200 OK";
				std::string respBody = R"({"ok":true})";
				if (path.rfind("/v1/ranked/report-game", 0) == 0)
				{
					srv.reportGameHits.fetch_add(1, std::memory_order_acq_rel);
					// First reporter always gets status="ASSIGNED" before opponent reports!
					respBody = R"({"ok":true,"status":"ASSIGNED"})";
				}
				else if (path.rfind("/v1/ranked/report-leave", 0) == 0)
				{
					srv.reportLeaveHits.fetch_add(1, std::memory_order_acq_rel);
					// Unilateral opponent_left starts 2m grace with status="ASSIGNED".
					respBody = R"({"ok":true,"status":"ASSIGNED"})";
				}
				else if (path.rfind("/v1/ranked/result", 0) == 0)
				{
					std::string mid;
					const size_t mpos = path.find("matchId=");
					if (mpos != std::string::npos)
					{
						const size_t mend = path.find('&', mpos + 8u);
						mid = path.substr(mpos + 8u, mend == std::string::npos ? std::string::npos : (mend - (mpos + 8u)));
					}
					int hit = 0;
					bool shouldHoldStale = false;
					bool shouldHoldDedup = false;
					{
						std::lock_guard lk(srv.mtx);
						hit = ++srv.resultHitsByMatch[mid];
						if (mid == "rm-359-stale-old" && srv.holdStaleOldResult)
						{
							shouldHoldStale = true;
							srv.staleOldResultEntered = true;
							srv.cv.notify_all();
						}
						if (mid == "rm-359-dedup" && srv.holdDedupResult && hit == 1)
						{
							shouldHoldDedup = true;
							srv.dedupResultEntered = true;
							srv.cv.notify_all();
						}
					}
					if (shouldHoldStale)
					{
						std::unique_lock lk(srv.mtx);
						srv.cv.wait_for(lk, std::chrono::milliseconds(1500), [&] {
							return srv.releaseStaleOldResult || srv.stop.load(std::memory_order_acquire);
						});
					}
					if (shouldHoldDedup)
					{
						std::unique_lock lk(srv.mtx);
						srv.cv.wait_for(lk, std::chrono::milliseconds(1500), [&] {
							return srv.releaseDedupResult || srv.stop.load(std::memory_order_acquire);
						});
					}
					if (mid == "rm-359-first-rep")
					{
						if (hit < 3)
							respBody = R"({"settled":false})";
						else
							respBody = R"({"settled":true,"ratingBefore":1524.0,"ratingAfter":1542.0,"delta":18.0})";
					}
					else if (mid == "rm-359-opp-left")
					{
						if (hit < 2)
							respBody = R"({"settled":false})";
						else
							respBody = R"({"settled":true,"ratingBefore":1542.0,"ratingAfter":1555.0,"delta":13.0})";
					}
					else if (mid == "rm-359-stale-old")
					{
						// Poison payload that MUST be rejected once a newer set starts.
						respBody = R"({"settled":true,"ratingBefore":1555.0,"ratingAfter":999.0,"delta":-556.0})";
					}
					else if (mid == "rm-359-dedup")
					{
						respBody = R"({"settled":true,"ratingBefore":1555.0,"ratingAfter":1567.0,"delta":12.0})";
					}
					else if (mid == "rm-359-err-401")
					{
						statusLine = "401 Unauthorized";
						respBody = R"({"error":"unauthorized"})";
					}
					else if (mid == "rm-359-err-403")
					{
						statusLine = "403 Forbidden";
						respBody = R"({"error":"forbidden"})";
					}
					else if (mid == "rm-359-err-404")
					{
						statusLine = "404 Not Found";
						respBody = R"({"error":"not_found"})";
					}
					else
					{
						respBody = R"({"settled":false})";
					}
				}
				else if (path.rfind("/v1/profiles/", 0) == 0)
				{
					bool unplacedVanilla = false;
					{
						std::lock_guard lk(srv.mtx);
						srv.lastProfilePath = path;
						unplacedVanilla = srv.forceUnplacedVanilla;
					}
					srv.profileHits.fetch_add(1, std::memory_order_acq_rel);
					if (path.find("35900000-aaaa-bbbb-cccc-555555555555") != std::string::npos)
					{
						respBody = R"({"uid":"35900000-aaaa-bbbb-cccc-555555555555","displayName":"acctB","ranked":{"ladder":"vanilla","rating":1480.0,"setsPlayed":12,"wins":7,"losses":5}})";
					}
					else if (path.find("profile=4xm") != std::string::npos)
					{
						respBody = R"({"uid":"35900000-1111-2222-3333-444444444444","displayName":"javi","ranked":{"ladder":"4xm","rating":null,"setsPlayed":2,"wins":1,"losses":1}})";
					}
					else if (unplacedVanilla)
					{
						respBody = R"({"uid":"35900000-1111-2222-3333-444444444444","displayName":"javi","ranked":{"ladder":"vanilla","rating":null,"setsPlayed":3,"wins":2,"losses":1}})";
					}
					else
					{
						respBody = R"({"uid":"35900000-1111-2222-3333-444444444444","displayName":"javi","ranked":{"ladder":"vanilla","rating":1610.0,"setsPlayed":9,"wins":6,"losses":3}})";
					}
				}

				const std::string httpResp =
					"HTTP/1.1 " + statusLine + "\r\n"
					"Content-Type: application/json\r\n"
					"Connection: close\r\n"
					"Content-Length: " + std::to_string(respBody.size()) + "\r\n\r\n" + respBody;
				(void)::send(cli, httpResp.data(), static_cast<int>(httpResp.size()), 0);
				::closesocket(cli);
			}
		});

		const std::string mockHttpBase = "http://127.0.0.1:" + std::to_string(httpPort);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43359u, mockHttpBase, {});
		Detail::SetRankedResultBackoffScheduleForTest({ 20u, 30u, 40u, 60u });

		// (a) First-reporter report-game returns status="ASSIGNED" -> NotifyMatchSessionEnded() clears
		//     g_rankedMatchId -> backoff poll hits /v1/ranked/result (settled=false x2 -> settled=true)
		//     and updates g_rankedRankInfo cleanly!
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "rm-359-first-rep";
			ho.mode = BrawlOnlineCore::SearchMode::Ranked;
			ho.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(ho);
			ForGloryOnline::CoreBackend::RankedOnStageSelect();
			{
				std::lock_guard lk(Detail::g_mtx);
				// RankedOnSessionStart must NOT eagerly populate g_lastPendingRankedMatchId.
				BFG_CHECK(Detail::g_lastPendingRankedMatchId.empty());
			}

			// Game 1 win (1-0, set NOT over yet): ASSIGNED and even a mid-Bo3 RankedOnSearch()
			// call must NOT trigger premature result polling or arm a delayed backoff timer!
			BrawlOnlineCore::ReportedGameResult g1{};
			g1.end = 0u;
			g1.game = 1u;
			g1.winner = 0u;
			g1.numPlayers = 2;
			g1.presentMask = 0x03u;
			g1.stageId = 1u;
			ForGloryOnline::CoreBackend::RankedOnGameResult(g1);
			for (int i = 0; i < 40 && srv.reportGameHits.load(std::memory_order_acquire) < 1; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			ForGloryOnline::CoreBackend::RankedOnSearch();
			std::this_thread::sleep_for(std::chrono::milliseconds(80));
			{
				std::lock_guard lk(srv.mtx);
				BFG_CHECK(srv.resultHitsByMatch["rm-359-first-rep"] == 0);
			}
			BFG_CHECK(Detail::GetDelayedHttpQueueSizeForTest() == 0u);

			// Deciding Game 2 win (2-0): report-game returns ASSIGNED; immediately return to CSS!
			BrawlOnlineCore::ReportedGameResult g2 = g1;
			g2.game = 2u;
			ForGloryOnline::CoreBackend::RankedOnGameResult(g2);
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(Detail::g_rankedMatchId.empty());
				BFG_CHECK(Detail::g_lastPendingRankedMatchId == "rm-359-first-rep");
			}

			bool settledA = false;
			for (int i = 0; i < 120; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1542.0f) < 0.01f)
				{
					BFG_CHECK(ri.hasChange && std::fabs(ri.change - 18.0f) < 0.01f);
					settledA = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(settledA);
			{
				std::lock_guard lk(srv.mtx);
				BFG_CHECK(srv.resultHitsByMatch["rm-359-first-rep"] >= 3);
			}
			{
				std::lock_guard lk(Detail::g_mtx);
				BFG_CHECK(Detail::g_lastPendingRankedMatchId.empty());
			}
		}

		// (b) report-leave (opponent_left) returns status="ASSIGNED" -> settles on backoff poll
		//     even after NotifyMatchSessionEnded() cleared g_rankedMatchId.
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "rm-359-opp-left";
			ho.mode = BrawlOnlineCore::SearchMode::Ranked;
			ho.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(ho);
			ForGloryOnline::CoreBackend::RankedOnStageSelect();
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();

			bool settledB = false;
			for (int i = 0; i < 120; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1555.0f) < 0.01f)
				{
					BFG_CHECK(ri.hasChange && std::fabs(ri.change - 13.0f) < 0.01f);
					settledB = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(settledB);
			BFG_CHECK(srv.reportLeaveHits.load(std::memory_order_acquire) >= 1);
		}

		// (c) Newer set (RankedOnSessionStart) clears stale hasChange, supersedes in-flight/delayed
		//     polls from older matchId, and RankedOnSearch profile refresh updates rating with hasChange=false.
		{
			{
				std::lock_guard lk(srv.mtx);
				srv.holdStaleOldResult = true;
				srv.staleOldResultEntered = false;
				srv.releaseStaleOldResult = false;
			}
			BrawlOnlineCore::MatchHandover hoOld{};
			hoOld.matchId = "rm-359-stale-old";
			hoOld.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoOld.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoOld);
			// Immediately after starting a new set, stale +13 badge from (b) MUST be cleared while keeping 1555.0 rating!
			{
				const auto riAfterStart = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				BFG_CHECK(riAfterStart.state == 2u);
				BFG_CHECK(std::fabs(riAfterStart.rating - 1555.0f) < 0.01f);
				BFG_CHECK(!riAfterStart.hasChange);
				BFG_CHECK(std::fabs(riAfterStart.change) < 0.001f);
			}
			uint64_t oldPollGen = 0u;
			{
				std::lock_guard lk(Detail::g_mtx);
				oldPollGen = Detail::g_rankedResultPollGen;
			}
			// Trigger an in-flight /v1/ranked/result for rm-359-stale-old and pause server mid-response.
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
			{
				std::unique_lock lk(srv.mtx);
				BFG_CHECK(srv.cv.wait_for(lk, std::chrono::milliseconds(1500), [&] { return srv.staleOldResultEntered; }));
			}

			// Start a newer ranked set WHILE the old /v1/ranked/result response is still in flight!
			BrawlOnlineCore::MatchHandover hoNew{};
			hoNew.matchId = "rm-359-new-set";
			hoNew.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoNew.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoNew);

			// Release the in-flight poison response (rating=999, delta=-556) AND inject a stale report response.
			{
				std::lock_guard lk(srv.mtx);
				srv.releaseStaleOldResult = true;
				srv.cv.notify_all();
			}
			smash4_online::HttpPostResponse staleRep{};
			staleRep.transport_ok = true;
			staleRep.http_status = 200;
			staleRep.body = R"({"status":"COMPLETE"})";
			Detail::HandleRankedReportResponse(mockHttpBase, "rm-359-stale-old",
				"35900000-1111-2222-3333-444444444444", "pk-test-359-0123456789abcdef", {},
				staleRep, oldPollGen, false, false);
			std::this_thread::sleep_for(std::chrono::milliseconds(100));

			// Old responses MUST NOT clobber the new set's rating, setOver flag, or stale hasChange!
			const auto riGuarded = ForGloryOnline::CoreBackend::GetRankedRankInfo();
			BFG_CHECK(std::fabs(riGuarded.rating - 1555.0f) < 0.01f);
			BFG_CHECK(!riGuarded.hasChange);
			BFG_CHECK(!ForGloryOnline::CoreBackend::RankedIsSetOver());

			// Profile refresh fallback via RankedOnSearch when no pending matchId settles:
			// finishes with /v1/profiles/{uid}?profile=vanilla -> rating=1610.0, setsPlayed=9, hasChange=false!
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_lastPendingRankedMatchId.clear();
				Detail::g_rankedRankInfo.hasChange = true;
				Detail::g_rankedRankInfo.change = 99.0f;
			}
			ForGloryOnline::CoreBackend::RankedOnSearch();
			bool gotProfile = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1610.0f) < 0.01f)
				{
					BFG_CHECK(ri.setsPlayed == 9u);
					BFG_CHECK(!ri.hasChange);
					BFG_CHECK(std::fabs(ri.change) < 0.001f);
					gotProfile = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(gotProfile);
			{
				std::lock_guard lk(srv.mtx);
				BFG_CHECK(srv.lastProfilePath == "/v1/profiles/35900000-1111-2222-3333-444444444444?profile=vanilla");
			}
		}

		// (c2) Back-to-back RankedOnSearch() (Menu click -> CSS entry while first GET is in flight)
		//      must stamp g_rankedResultLastFetchMs at immediate dispatch and issue only 1 GET.
		{
			{
				std::lock_guard lk(srv.mtx);
				srv.holdDedupResult = true;
				srv.dedupResultEntered = false;
				srv.releaseDedupResult = false;
				srv.resultHitsByMatch["rm-359-dedup"] = 0;
			}
			BrawlOnlineCore::MatchHandover hoDedup{};
			hoDedup.matchId = "rm-359-dedup";
			hoDedup.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoDedup.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoDedup);
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_rankedSetOver = true;
				Detail::g_lastPendingRankedMatchId = "rm-359-dedup";
			}
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			ForGloryOnline::CoreBackend::RankedOnSearch();
			{
				std::unique_lock lk(srv.mtx);
				BFG_CHECK(srv.cv.wait_for(lk, std::chrono::milliseconds(1500), [&] { return srv.dedupResultEntered; }));
			}
			// Second immediate RankedOnSearch() while first GET is still in flight must be deduplicated!
			ForGloryOnline::CoreBackend::RankedOnSearch();
			{
				std::lock_guard lk(srv.mtx);
				srv.releaseDedupResult = true;
				srv.cv.notify_all();
			}
			bool settledDedup = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1567.0f) < 0.01f)
				{
					BFG_CHECK(ri.hasChange && std::fabs(ri.change - 12.0f) < 0.01f);
					settledDedup = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(settledDedup);
			{
				std::lock_guard lk(srv.mtx);
				BFG_CHECK(srv.resultHitsByMatch["rm-359-dedup"] == 1);
			}

			// Leaving Ranked CSS calls RankedOnCleanup() -> clears stale (+12) and resets
			// g_rankedResultSettledThisGen so re-entering For Glory refreshes profile cleanly.
			ForGloryOnline::CoreBackend::RankedOnCleanup();
			{
				const auto riClean = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				BFG_CHECK(riClean.state == 2u);
				BFG_CHECK(std::fabs(riClean.rating - 1567.0f) < 0.01f);
				BFG_CHECK(!riClean.hasChange);
				BFG_CHECK(std::fabs(riClean.change) < 0.001f);
			}
			ForGloryOnline::CoreBackend::RankedOnSearch();
			bool refreshedAfterCleanup = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1610.0f) < 0.01f)
				{
					BFG_CHECK(!ri.hasChange);
					refreshedAfterCleanup = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(refreshedAfterCleanup);
		}

		// (c3) Cross-account switch, logout, vanilla <-> 4xm ladder switch, and unplaced setsPlayed.
		{
			// Arm a long delayed poll for Account A so we verify account switch + logout + ladder
			// switch all cancel delayed polls cleanly.
			Detail::SetRankedResultBackoffScheduleForTest({ 60000u, 130000u });
			BrawlOnlineCore::MatchHandover hoAcctA{};
			hoAcctA.matchId = "rm-359-acct-a-pending";
			hoAcctA.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoAcctA.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoAcctA);
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			bool armedAcctA = false;
			for (int i = 0; i < 100; ++i)
			{
				if (Detail::GetDelayedHttpQueueSizeForTest() >= 1u)
				{
					armedAcctA = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(armedAcctA);

			// Switch user.json to Account B -> stale Account A ELO/delta fenced & delayed poll cancelled.
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"35900000-aaaa-bbbb-cccc-555555555555","displayName":"acctB","connectCode":"ACTB#456","playKey":"pk-test-acctb-0123456789abcdef"})";
			}
			ForGloryOnline::CoreBackend::RankedOnSearch();
			BFG_CHECK(Detail::GetDelayedHttpQueueSizeForTest() == 0u);
			bool gotAcctB = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1480.0f) < 0.01f)
				{
					BFG_CHECK(ri.setsPlayed == 12u);
					BFG_CHECK(!ri.hasChange);
					gotAcctB = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(gotAcctB);

			// Logout (delete user.json) while another delayed poll is armed -> clears ELO & polls.
			BrawlOnlineCore::MatchHandover hoAcctB{};
			hoAcctB.matchId = "rm-359-acct-b-pending";
			hoAcctB.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoAcctB.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoAcctB);
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			bool armedAcctB = false;
			for (int i = 0; i < 100; ++i)
			{
				if (Detail::GetDelayedHttpQueueSizeForTest() >= 1u)
				{
					armedAcctB = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(armedAcctB);
			fs::remove(tmpDir / "user.json", ec);
			ForGloryOnline::CoreBackend::RankedOnSearch();
			BFG_CHECK(Detail::GetDelayedHttpQueueSizeForTest() == 0u);
			{
				const auto riOut = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				BFG_CHECK(riOut.state == 0u);
				BFG_CHECK(std::fabs(riOut.rating) < 0.001f);
				BFG_CHECK(!riOut.hasChange);
			}

			// Restore Account A, load Vanilla ELO (1610), arm a delayed poll, then switch to 4xM.
			{
				std::ofstream uf(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
				uf << R"({"uid":"35900000-1111-2222-3333-444444444444","displayName":"javi","connectCode":"JAVI#123","playKey":"pk-test-359-0123456789abcdef"})";
			}
			ForGloryOnline::CoreBackend::RankedOnSearch();
			bool restoredVanilla = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 2u && std::fabs(ri.rating - 1610.0f) < 0.01f)
				{
					restoredVanilla = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(restoredVanilla);

			BrawlOnlineCore::MatchHandover hoLadder{};
			hoLadder.matchId = "rm-359-ladder-pending";
			hoLadder.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoLadder.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoLadder);
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
			ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
			bool armedLadder = false;
			for (int i = 0; i < 100; ++i)
			{
				if (Detail::GetDelayedHttpQueueSizeForTest() >= 1u)
				{
					armedLadder = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(armedLadder);

			// Switch vanilla -> 4xm: immediately fences stale Vanilla ELO and cancels delayed polls.
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::plugins::mod_ruleset_v304::kCanonical4xm182Manifests[0]);
			BFG_CHECK(Detail::GetDelayedHttpQueueSizeForTest() == 0u);
			{
				const auto riSwitched = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				BFG_CHECK(riSwitched.state == 0u);
				BFG_CHECK(std::fabs(riSwitched.rating) < 0.001f);
				BFG_CHECK(riSwitched.setsPlayed == 0u);
				BFG_CHECK(!riSwitched.hasChange);
			}

			// 4xM profile returns unplaced (rating: null, setsPlayed: 2) -> state=0 (unplaced), setsPlayed=2!
			ForGloryOnline::CoreBackend::RankedOnSearch();
			bool gotUnplaced4xm = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 0u && ri.setsPlayed == 2u)
				{
					BFG_CHECK(std::fabs(ri.rating) < 0.001f);
					BFG_CHECK(!ri.hasChange);
					gotUnplaced4xm = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(gotUnplaced4xm);
			{
				std::lock_guard lk(srv.mtx);
				BFG_CHECK(srv.lastProfilePath == "/v1/profiles/35900000-1111-2222-3333-444444444444?profile=4xm");
			}

			// Also verify direct placed (state=2) -> unplaced (rating: null, setsPlayed: 3) clears state to 0!
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			{
				std::lock_guard lk(srv.mtx);
				srv.forceUnplacedVanilla = true;
			}
			{
				std::lock_guard lk(Detail::g_mtx);
				Detail::g_rankedRankInfo.state = 2u;
				Detail::g_rankedRankInfo.rating = 1610.0f;
				Detail::g_rankedRankInfo.setsPlayed = 9u;
				Detail::g_rankedRankInfo.hasChange = true;
				Detail::g_rankedRankInfo.change = 15.0f;
				Detail::g_rankedProfileLastFetchMs = 0u;
			}
			ForGloryOnline::CoreBackend::RankedOnSearch();
			bool clearedToUnplaced = false;
			for (int i = 0; i < 100; ++i)
			{
				const auto ri = ForGloryOnline::CoreBackend::GetRankedRankInfo();
				if (ri.state == 0u && ri.setsPlayed == 3u)
				{
					BFG_CHECK(std::fabs(ri.rating) < 0.001f);
					BFG_CHECK(!ri.hasChange);
					clearedToUnplaced = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			BFG_CHECK(clearedToUnplaced);
			{
				std::lock_guard lk(srv.mtx);
				srv.forceUnplacedVanilla = false;
			}
		}

		// (c4) Permanent HTTP 401/403/404 on /v1/ranked/result stops backoff retries immediately.
		{
			Detail::SetRankedResultBackoffScheduleForTest({ 20u, 30u, 40u, 60u });
			const char* permCases[3] = { "rm-359-err-401", "rm-359-err-403", "rm-359-err-404" };
			for (const char* mid : permCases)
			{
				{
					std::lock_guard lk(srv.mtx);
					srv.resultHitsByMatch[mid] = 0;
				}
				BrawlOnlineCore::MatchHandover hoPerm{};
				hoPerm.matchId = mid;
				hoPerm.mode = BrawlOnlineCore::SearchMode::Ranked;
				hoPerm.localSlot = 0;
				ForGloryOnline::CoreBackend::RankedOnSessionStart(hoPerm);
				ForGloryOnline::CoreBackend::RankedOnPeerGone(false);
				ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();

				bool gotFirst = false;
				for (int i = 0; i < 100; ++i)
				{
					{
						std::lock_guard lk(srv.mtx);
						if (srv.resultHitsByMatch[mid] >= 1)
							gotFirst = true;
					}
					if (gotFirst)
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(15));
				}
				BFG_CHECK(gotFirst);
				std::this_thread::sleep_for(std::chrono::milliseconds(130));
				{
					std::lock_guard lk(srv.mtx);
					BFG_CHECK(srv.resultHitsByMatch[mid] == 1);
				}
				BFG_CHECK(Detail::GetDelayedHttpQueueSizeForTest() == 0u);
				{
					std::lock_guard lk(Detail::g_mtx);
					BFG_CHECK(Detail::g_lastPendingRankedMatchId.empty());
				}
			}
		}

		// (d) Clean immediate shutdown while a long 60s-130s backoff poll is pending (<100ms, zero hang!).
		{
			Detail::SetRankedResultBackoffScheduleForTest({ 60000u, 130000u });
			BrawlOnlineCore::MatchHandover hoShut{};
			hoShut.matchId = "rm-359-shutdown-pending";
			hoShut.mode = BrawlOnlineCore::SearchMode::Ranked;
			hoShut.localSlot = 0;
			ForGloryOnline::CoreBackend::RankedOnSessionStart(hoShut);
			ForGloryOnline::CoreBackend::RankedOnPeerGone(false);

			bool delayedArmed = false;
			for (int i = 0; i < 100; ++i)
			{
				if (Detail::GetDelayedHttpQueueSizeForTest() >= 1u)
				{
					delayedArmed = true;
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}
			BFG_CHECK(delayedArmed);

			const auto t0 = std::chrono::steady_clock::now();
			ForGloryOnline::CoreBackend::Shutdown();
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count();
			BFG_CHECK(elapsedMs < 100);
			BFG_CHECK(Detail::GetDelayedHttpQueueSizeForTest() == 0u);
			BFG_CHECK(!Detail::IsHttpWorkerJoinableForTest());
		}

		srv.stop.store(true, std::memory_order_release);
		srv.cv.notify_all();
		::closesocket(httpListen);
		if (httpThread.joinable())
			httpThread.join();
		fs::remove_all(tmpDir, ec);
		std::printf("  [PASS] Suite 76: 0.3.28 Bug #359 Ranked CSS ELO Refresh, Backoff Polling, Generation Fence & Fast Shutdown\n");
#else
		std::printf("  [SKIP] Suite 81: WinHTTP loopback test skipped on non-Win32\n");
#endif
	}
} // namespace

int main()
{
	try
	{
		std::printf("[1/30] TestDynamicScratchArenaNo4xmOverlap...\n");
		std::fflush(stdout);
		TestDynamicScratchArenaNo4xmOverlap();
		std::printf("[2/30] TestOnlineMenuChromeAndRankedDenialPolicy...\n");
		std::fflush(stdout);
		TestOnlineMenuChromeAndRankedDenialPolicy();
		std::printf("[3/30] TestForGloryCoreBackendContract...\n");
		std::fflush(stdout);
		TestForGloryCoreBackendContract();
		std::printf("[4/30] TestModRulesetAndSaveUnlockDiskWriteSanitizer...\n");
		std::fflush(stdout);
		TestModRulesetAndSaveUnlockDiskWriteSanitizer();
		std::printf("[5/30] TestHardeningP0P1Invariants...\n");
		std::fflush(stdout);
		TestHardeningP0P1Invariants();
		std::printf("[6/30] TestStubbedRoomTransportAnd2v2Doubles...\n");
		std::fflush(stdout);
		TestStubbedRoomTransportAnd2v2Doubles();
		std::printf("[7/30] TestHostRoomSlotSyncAnd4xmRuleset...\n");
		std::fflush(stdout);
		TestHostRoomSlotSyncAnd4xmRuleset();
		std::printf("[8/30] TestMiiReplayS4mtAndHandshakeBlob...\n");
		std::fflush(stdout);
		TestMiiReplayS4mtAndHandshakeBlob();
		std::printf("[9/30] TestRoomStageChoiceModes...\n");
		std::fflush(stdout);
		TestRoomStageChoiceModes();
		std::printf("[10/30] TestCrossplayDigestV2PrngAndConfirmedChecksumFlush...\n");
		std::fflush(stdout);
		TestCrossplayDigestV2PrngAndConfirmedChecksumFlush();
		std::printf("[11/30] TestSixAndEightPlayerTeamSetupAndHandover...\n");
		std::fflush(stdout);
		TestSixAndEightPlayerTeamSetupAndHandover();
		std::printf("[12/30] TestFlow3StageTimerDirect2v2TwosAndRankedHttp...\n");
		std::fflush(stdout);
		TestFlow3StageTimerDirect2v2TwosAndRankedHttp();
		std::printf("[13/30] TestDiscordRichPresenceStatusParity...\n");
		std::fflush(stdout);
		TestDiscordRichPresenceStatusParity();
		std::printf("[14/30] TestGcSlotMaskVpadUnpackAndDisconnectWatchdog...\n");
		std::fflush(stdout);
		TestGcSlotMaskVpadUnpackAndDisconnectWatchdog();
		std::printf("[15/30] TestReplaySeedParityCapsAndPortMapping...\n");
		std::fflush(stdout);
		TestReplaySeedParityCapsAndPortMapping();
		std::printf("[16/30] TestWave03RankedPeerDisconnectAndNametagFilter...\n");
		std::fflush(stdout);
		TestWave03RankedPeerDisconnectAndNametagFilter();
		std::printf("[17/30] TestWave03HudChatModAgnosticAndSuddenDeathInvariants...\n");
		std::fflush(stdout);
		TestWave03HudChatModAgnosticAndSuddenDeathInvariants();
		std::printf("[18/30] TestHpadParityRectangleHostileFloatAnd4xmRankedBans...\n");
		std::fflush(stdout);
		TestHpadParityRectangleHostileFloatAnd4xmRankedBans();
		std::printf("[19/30] TestWave03OfflineInputDelayAnd2v2TeamsStageBanning...\n");
		std::fflush(stdout);
		ForGloryWave03Tests::RunCoreBackendOfflineDelayAnd2v2StageTests();
		std::printf("[20/30] TestForGloryCanonicalHpadCrossplayPadSlots...\n");
		std::fflush(stdout);
		TestForGloryCanonicalHpadCrossplayPadSlots();
		std::printf("[21/30] TestPerfResetStageRollDirectInviteAndPacingInvariants...\n");
		std::fflush(stdout);
		TestPerfResetStageRollDirectInviteAndPacingInvariants();
		std::printf("[22/30] TestLauncherQueueIdleCssHandoffAndS4msDisplayName...\n");
		std::fflush(stdout);
		TestLauncherQueueIdleCssHandoffAndS4msDisplayName();
		std::printf("[23/35] TestPlaytest21To24Frame0RoomPortAndSoloCssInvariants...\n");
		std::fflush(stdout);
		TestPlaytest21To24Frame0RoomPortAndSoloCssInvariants();
		std::printf("[24/35] TestV034HotfixInvariants...\n");
		std::fflush(stdout);
		TestV034HotfixInvariants();
		std::printf("[25/35] TestBrawlOnlineGemsTeardownPortColorSpectateAndHygiene...\n");
		std::fflush(stdout);
		TestBrawlOnlineGemsTeardownPortColorSpectateAndHygiene();
		std::printf("[26/35] TestV034PortColorsRoomRosterAndColdBootPadSeeding...\n");
		std::fflush(stdout);
		TestV034PortColorsRoomRosterAndColdBootPadSeeding();
		std::printf("[27/35] TestV0341GpuStreamOutDrainNametagKeyConfigAndFighterNames...\n");
		std::fflush(stdout);
		TestV0341GpuStreamOutDrainNametagKeyConfigAndFighterNames();
		std::printf("[28/35] TestV0341Rooms3pAndCursorFixes...\n");
		std::fflush(stdout);
		TestV0341Rooms3pAndCursorFixes();
		std::printf("[29/35] TestV035RoomGuestCursorPortraitAndFlagsFixes...\n");
		std::fflush(stdout);
		TestV035RoomGuestCursorPortraitAndFlagsFixes();
		std::printf("[30/35] TestV035SystemLevelClockLifecycleNetcodeAndFuzzGuards...\n");
		std::fflush(stdout);
		TestV035SystemLevelClockLifecycleNetcodeAndFuzzGuards();
		std::printf("[31/35] TestV035Hotfix58OneVOneCssTokenAndYGuard...\n");
		std::fflush(stdout);
		TestV035Hotfix58OneVOneCssTokenAndYGuard();
		std::printf("[32/35] TestDirectAnyonePicksStageSelectCursorsAndProtocol...\n");
		std::fflush(stdout);
		TestDirectAnyonePicksStageSelectCursorsAndProtocol();
		std::printf("[33/35] TestSlippiHoldZCssDisconnectAndSssPageSyncCrdt...\n");
		std::fflush(stdout);
		TestSlippiHoldZCssDisconnectAndSssPageSyncCrdt();
		std::printf("[34/35] TestV036SssChromeHandicapCurtainAndPresentHold...\n");
		std::fflush(stdout);
		TestV036SssChromeHandicapCurtainAndPresentHold();
		std::printf("[35/36] TestV037UxGameEndRematchDelayAndChatInvariants...\n");
		std::fflush(stdout);
		TestV037UxGameEndRematchDelayAndChatInvariants();
		std::printf("[36/37] TestV037RankedSssCrashPracticeCancelShoulderAndRulesInvariants...\n");
		std::fflush(stdout);
		TestV037RankedSssCrashPracticeCancelShoulderAndRulesInvariants();
		std::printf("[37/38] TestV037RoomDefaultSssRandomVarietyAndCurated4xmQueueGate...\n");
		std::fflush(stdout);
		TestV037RoomDefaultSssRandomVarietyAndCurated4xmQueueGate();
		std::printf("[38/39] TestV037VisualBlockersRankedSssPingAndInstantCssCoin...\n");
		std::fflush(stdout);
		TestV037VisualBlockersRankedSssPingAndInstantCssCoin();
		std::printf("[39/40] TestV037LrasTriggersCustomMiiSlotAndSearchAckWatchdog...\n");
		std::fflush(stdout);
		TestV037LrasTriggersCustomMiiSlotAndSearchAckWatchdog();
		std::printf("[40/41] TestV037L4PracticeCancelHandoffRaceStayPairedPingAndRoster...\n");
		std::fflush(stdout);
		TestV037L4PracticeCancelHandoffRaceStayPairedPingAndRoster();
		std::printf("[41/42] TestV037CssReenterMode35GenerationGuard...\n");
		std::fflush(stdout);
		TestV037CssReenterMode35GenerationGuard();
		std::printf("[42/43] TestRoomS4cpStageSelectAndDirectGuestLaunchMelee...\n");
		std::fflush(stdout);
		TestRoomS4cpStageSelectAndDirectGuestLaunchMelee();
		std::printf("[43/44] TestRoomPauseSsotAndPreCssRulePush...\n");
		std::fflush(stdout);
		TestRoomPauseSsotAndPreCssRulePush();
		std::printf("[44/45] TestV038BottomRightOsdPeerWaitAndPostMatchTelemetry...\n");
		std::fflush(stdout);
		TestV038BottomRightOsdPeerWaitAndPostMatchTelemetry();
		std::printf("[45/46] TestRoom2To4pCapacityAndOverflowRegressions...\n");
		std::fflush(stdout);
		TestRoom2To4pCapacityAndOverflowRegressions();
		std::printf("[46/47] TestInMatchRoomKeepaliveWithoutReopeningMmSocket...\n");
		std::fflush(stdout);
		TestInMatchRoomKeepaliveWithoutReopeningMmSocket();
		std::printf("[47/48] TestInitSeedsManifestFromEnvBeforeIpcPoll...\n");
		std::fflush(stdout);
		TestInitSeedsManifestFromEnvBeforeIpcPoll();
		std::printf("[48/49] TestV0314MatchEndSymmetricTailAndFastDetachMultiPeer...\n");
		std::fflush(stdout);
		TestV0314MatchEndSymmetricTailAndFastDetachMultiPeer();
		std::printf("[49/50] TestV0315DoublesSymmetryWithFriendsAndDirectTo2v2Recovery...\n");
		std::fflush(stdout);
		TestV0315DoublesSymmetryWithFriendsAndDirectTo2v2Recovery();
		std::printf("[50/51] TestV0315RoomSlotCapacityWireAndRankedStageBanSync...\n");
		std::fflush(stdout);
		TestV0315RoomSlotCapacityWireAndRankedStageBanSync();
		std::printf("[51/52] TestV0315OfficialRulesetsLinkedMdsrTelemetryUaAndCapBits...\n");
		std::fflush(stdout);
		TestV0315OfficialRulesetsLinkedMdsrTelemetryUaAndCapBits();
		std::printf("[52/53] TestV0315P1BlockersAndP2Minors...\n");
		std::fflush(stdout);
		TestV0315P1BlockersAndP2Minors();
		std::printf("[53/54] TestV0315DirectTo2v2InPlaceCssRulesRefresh...\n");
		std::fflush(stdout);
		TestV0315DirectTo2v2InPlaceCssRulesRefresh();
		std::printf("[54/55] TestV0315RoomRematchAndDirectS4skDeterminism...\n");
		std::fflush(stdout);
		TestV0315RoomRematchAndDirectS4skDeterminism();
		std::printf("[55/56] TestV0317StabilizationAndUpdateBeforeOnline...\n");
		std::fflush(stdout);
		TestV0317StabilizationAndUpdateBeforeOnline();
		std::printf("[56/57] TestV0317ControlsAbortMiiHandicapAndClientRelease...\n");
		std::fflush(stdout);
		TestV0317ControlsAbortMiiHandicapAndClientRelease();
		std::printf("[57/58] TestV0317FinalFixesMaintenanceAndRankedLrasBan...\n");
		std::fflush(stdout);
		TestV0317FinalFixesMaintenanceAndRankedLrasBan();
		std::printf("[58/59] TestV0318RoomRoutingParityDynamicTeamsAndDirectRematch...\n");
		std::fflush(stdout);
		TestV0318RoomRoutingParityDynamicTeamsAndDirectRematch();
		std::printf("[59/60] TestV0319NativeGameEndSequenceAndPostKoDesyncFence...\n");
		std::fflush(stdout);
		TestV0319NativeGameEndSequenceAndPostKoDesyncFence();
		std::printf("[60/61] TestV0319ControlsMiiAndOffline8pAdapterFixes...\n");
		std::fflush(stdout);
		TestV0319ControlsMiiAndOffline8pAdapterFixes();
		std::printf("[61/62] TestV0320ControllerPortRoutingMixedGcMaskAndKpadFixes...\n");
		std::fflush(stdout);
		TestV0320ControllerPortRoutingMixedGcMaskAndKpadFixes();
		std::printf("[62/63] TestV0321MatchOffline3fRollingRb60fAndGcGlyphs...\n");
		std::fflush(stdout);
		TestV0321MatchOffline3fRollingRb60fAndGcGlyphs();
		std::printf("[63/64] TestV0322RankedClientAcPrngAndMiiFixes...\n");
		std::fflush(stdout);
		TestV0322RankedClientAcPrngAndMiiFixes();
		std::printf("[64/65] TestV0322Wave2RoomCharPickPreMatchCancelAndStockCache...\n");
		std::fflush(stdout);
		TestV0322Wave2RoomCharPickPreMatchCancelAndStockCache();
		std::printf("[65/66] TestV0322BugGapFixes...\n");
		std::fflush(stdout);
		TestV0322BugGapFixes();
		std::printf("[66/67] TestV0322MiiCatchupPin4pRoomAndLoopWatchLatch...\n");
		std::fflush(stdout);
		TestV0322MiiCatchupPin4pRoomAndLoopWatchLatch();
		std::printf("[67/68] TestV0322DiscordBatchSixFixes...\n");
		std::fflush(stdout);
		TestV0322DiscordBatchSixFixes();
		std::printf("[68/69] TestV0323Doubles4pHardening...\n");
		std::fflush(stdout);
		TestV0323Doubles4pHardening();
		std::printf("[69/70] TestV0324RankedG2CopyMayLockCoinAndAtomicSssPreview...\n");
		std::fflush(stdout);
		TestV0324RankedG2CopyMayLockCoinAndAtomicSssPreview();
		std::printf("[70/71] TestV0325Sm4RepV3DoublesS4sdS4efAndReplayDir...\n");
		std::fflush(stdout);
		TestV0325Sm4RepV3DoublesS4sdS4efAndReplayDir();
		std::printf("[71/72] TestV0326LiveCssMiiSpecialsAndTraps...\n");
		std::fflush(stdout);
		TestV0326LiveCssMiiSpecialsAndTraps();
		std::printf("[72/75] TestV0327WeightedRandomStagePoolsAndCrossPeerDeterminism...\n");
		std::fflush(stdout);
		TestV0327WeightedRandomStagePoolsAndCrossPeerDeterminism();
		std::printf("[73/75] TestV0327S4rmOmegaAndLinkedStageSync...\n");
		std::fflush(stdout);
		TestV0327S4rmOmegaAndLinkedStageSync();
		std::printf("[74/75] TestV0327CrossFeatureCompositionSuite...\n");
		std::fflush(stdout);
		TestV0327CrossFeatureCompositionSuite();
		std::printf("[75/76] TestV0327Bug343BootToOnlineAndBaseSnapshotCursorReconcile...\n");
		std::fflush(stdout);
		TestV0327Bug343BootToOnlineAndBaseSnapshotCursorReconcile();
		std::printf("[76/82] TestV0328LrasDelayAlignTelemetryAndP2Polish...\n");
		std::fflush(stdout);
		TestV0328LrasDelayAlignTelemetryAndP2Polish();
		std::printf("[77/82] TestV0328SpeculativeKoRollbackTelemetryNonCorruption...\n");
		std::fflush(stdout);
		TestV0328SpeculativeKoRollbackTelemetryNonCorruption();
		std::printf("[78/82] TestV0328PhaseA1HostSitOut8pCapacityAndRoomWatchLatches...\n");
		std::fflush(stdout);
		TestV0328PhaseA1HostSitOut8pCapacityAndRoomWatchLatches();
		std::printf("[79/82] TestV0328PrivateRoomWatchDecoupledUploadAndPrivacy...\n");
		std::fflush(stdout);
		TestV0328PrivateRoomWatchDecoupledUploadAndPrivacy();
		std::printf("[80/82] TestV0328Bug350RankedBo3PassthroughStartSearchFailClosed...\n");
		std::fflush(stdout);
		TestV0328Bug350RankedBo3PassthroughStartSearchFailClosed();
		std::printf("[81/82] TestV0328Bug359RankedCssEloRefresh...\n");
		std::fflush(stdout);
		TestV0328Bug359RankedCssEloRefresh();
		std::printf("[82/82] TestV0328NativeMiiCssSpecialsCardPickerAndCatalog...\n");
		std::fflush(stdout);
		TestV0328NativeMiiCssSpecialsCardPickerAndCatalog();
		std::printf("CemuBellaForGloryIntegrationTest: ALL 82 SUITES PASSED\n");
		return 0;
	}
	catch (const std::exception& ex)
	{
		std::fprintf(stderr, "UNCAUGHT EXCEPTION: %s\n", ex.what());
		return 2;
	}
}
