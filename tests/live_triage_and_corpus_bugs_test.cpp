// Red-before-fix / green-after-fix regression tests for Wave F (v0.3.38) live triage & corpus bugs:
//   1. #529: Room Stock-mode More Rules -> Time Limit (offset +0x0A) revert on HookRuleViewExitScene
//   2. #527: Windows NTFS case-insensitive graphic_pack_entries fallback + FORGLORY_MOD_ACTIVE mismatch warning
//   3. #530: XAudio2API::RefreshDevices() balanced RAII COM initialization (no unmatched CoUninitialize)
//   4. Rollback determinism: rollback-free / host-wall-clock audio threads excluded from g_virtualCycles & core LCG
//   5. #464: CanonicalSmash4FighterName boss/Final-Smash IDs 219 (Giga Bowser), 220 (Wario-Man), 221 (Giga Mac)

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "audio/RollbackAudioClockPacer.h"
#include "audio/ScopedComInit.h"
#include "Cafe/HW/Latte/Core/LatteBootSplashTga.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Rollback/RollbackAudioCycleGuard.h"
#include "config/GraphicPackConfigXml.h"

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] live_triage_and_corpus_bugs_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define LT_CHECK(expr) Check((expr), #expr, __LINE__)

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

	struct PathHash
	{
		std::size_t operator()(const std::filesystem::path& p) const
		{
			return std::filesystem::hash_value(p);
		}
	};

	using GpEntryMap = std::unordered_map<std::filesystem::path, std::unordered_map<std::string, std::string>, PathHash>;

	// 1. #529: Room Stock-mode More Rules -> Time Limit (+0x0A) persistence across HookRuleViewExitScene
	void TestBug529StockModeTimerPersistence(const std::filesystem::path& repoRoot)
	{
		// Simulate AppState live + backup rule blocks initialized to 6 min Stock mode:
		// WriteRoomRulesToAppState writes 6 to both +0x01 (Time) and +0x0A (Stock More Rules -> Time Limit).
		std::array<uint8_t, 0x11> liveRule{};
		liveRule[0x00u] = 1u; // Stock
		liveRule[0x01u] = 6u; // Time-mode timer (untouched when user edits Stock More Rules -> Time Limit)
		liveRule[0x0Au] = 8u; // User edited Stock-mode More Rules -> Time Limit from 6 -> 8 min!

		const uint8_t stockResolved = ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(
			liveRule[0x00u], liveRule[0x01u], liveRule[0x0Au]);
		LT_CHECK(stockResolved == 8u);

		// Stock mode infinite time (0 min) must also persist from +0x0A (not revert to +0x01).
		LT_CHECK(ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(1u, 6u, 0u) == 0u);

		// Time mode (0) and Coin mode (2) must continue reading +0x01u.
		LT_CHECK(ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(0u, 5u, 8u) == 5u);
		LT_CHECK(ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(2u, 4u, 8u) == 4u);

		// Clamp >99 -> 99.
		LT_CHECK(ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(1u, 6u, 250u) == 99u);
		LT_CHECK(ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(0u, 120u, 6u) == 99u);

		// Verify HookRuleViewExitScene in Smash4RulesUi.cpp reads both +0x01u/+0x0Au via helper
		// and mirrors cfg.timeMinutes back to both +0x01u and +0x0Au on both live and backup slots.
		const std::string src = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4RulesUi.cpp");
		const std::string fn = ExtractFunctionBody(src, "HookRuleViewExitScene(");
		LT_CHECK(!fn.empty());
		LT_CHECK(fn.find("ResolveTimeMinutesFromNativeRuleBytes") != std::string::npos);
		LT_CHECK(fn.find("ReadU8(r + 0x0Au)") != std::string::npos);
		LT_CHECK(fn.find("WriteU8(kVaAppState + off + 0x01u, cfg.timeMinutes)") != std::string::npos);
		LT_CHECK(fn.find("WriteU8(kVaAppState + off + 0x0Au, cfg.timeMinutes)") != std::string::npos);
	}

	// 2. #527: Windows NTFS case-insensitive graphic_pack_entries fallback + FORGLORY_MOD_ACTIVE mismatch diag
	void TestBug527GraphicPackCaseLookupAndDiag(const std::filesystem::path& repoRoot)
	{
		GpEntryMap entries;
		entries[std::filesystem::path("graphicPacks/Custom-Pack-V1/rules.txt").lexically_normal()] = {};
		entries[std::filesystem::path("graphicPacks/Disabled-Pack/rules.txt").lexically_normal()] = {
			{ "_disabled", "true" }
		};
		entries[std::filesystem::path("C:/UserData/graphicPacks/Legacy-Abs/rules.txt").lexically_normal()] = {
			{ "Quality", "High" }
		};

		// Case-mismatched Windows on-disk directory (`custom-pack-v1` vs settings.xml `Custom-Pack-V1`)
		// MUST resolve when caseInsensitiveFallback=true (Windows default), and miss when false (Linux).
		const std::filesystem::path absLower = std::filesystem::path("C:/DifferentRoot/graphicPacks/custom-pack-v1/rules.txt");
		const std::filesystem::path relLower = std::filesystem::path("graphicPacks/custom-pack-v1/rules.txt");
		auto itWin = CemuConfigGraphicPackXml::FindGraphicPackEntry(entries, absLower, relLower, /*caseInsensitiveFallback=*/true);
		LT_CHECK(itWin != entries.cend());
		LT_CHECK(itWin->second.find("_disabled") == itWin->second.end());

		auto itStrict = CemuConfigGraphicPackXml::FindGraphicPackEntry(entries, absLower, relLower, /*caseInsensitiveFallback=*/false);
		LT_CHECK(itStrict == entries.cend());

		// Backslash vs forward-slash + casing mismatch must also match.
		const std::filesystem::path relMixedSlash = std::filesystem::path("graphicpacks\\CUSTOM-PACK-V1\\RULES.TXT");
		auto itSlash = CemuConfigGraphicPackXml::FindGraphicPackEntry(entries, absLower, relMixedSlash, /*caseInsensitiveFallback=*/true);
		LT_CHECK(itSlash != entries.cend());

		// Disabled flag must be preserved across case-insensitive lookup.
		auto itDis = CemuConfigGraphicPackXml::FindGraphicPackEntry(
			entries,
			std::filesystem::path("C:/Any/graphicPacks/disabled-pack/rules.txt"),
			std::filesystem::path("graphicPacks/disabled-pack/rules.txt"),
			/*caseInsensitiveFallback=*/true);
		LT_CHECK(itDis != entries.cend());
		LT_CHECK(itDis->second.count("_disabled") == 1u);

		// Legacy absolute path case-insensitive fallback.
		auto itAbs = CemuConfigGraphicPackXml::FindGraphicPackEntry(
			entries,
			std::filesystem::path("c:/userdata/graphicpacks/legacy-abs/rules.txt"),
			std::filesystem::path("graphicPacks/other/rules.txt"),
			/*caseInsensitiveFallback=*/true);
		LT_CHECK(itAbs != entries.cend());
		LT_CHECK(itAbs->second.at("Quality") == "High");

		// Exact match must take precedence over case-differing sibling entry.
		entries[std::filesystem::path("graphicPacks/custom-pack-v1/rules.txt").lexically_normal()] = {
			{ "Preset", "ExactLower" }
		};
		auto itExact = CemuConfigGraphicPackXml::FindGraphicPackEntry(entries, absLower, relLower, /*caseInsensitiveFallback=*/true);
		LT_CHECK(itExact != entries.cend());
		LT_CHECK(itExact->second.at("Preset") == "ExactLower");

		// FORGLORY_MOD_ACTIVE diagnostic: built-in display/perf/downloaded-visual packs do NOT count as a mod!
		const std::vector<std::string> builtInOnly = {
			"graphicPacks\\4GloryDisplay\\rules.txt",
			"graphicPacks\\4GloryResolutionScale\\rules.txt",
			"graphicPacks\\4GloryLowSpecVisuals\\rules.txt",
			"graphicPacks\\4GloryCleanFdBackground\\rules.txt",
			"graphicPacks\\4GloryNoBoxingRingScreen\\rules.txt",
			"graphicPacks\\4GloryContrasty\\rules.txt",
			"graphicPacks\\DownloadedGraphicPacks\\SuperSmashBros\\Graphics\\rules.txt",
		};
		const auto diagMismatch = ForGloryOnline::Hygiene::EvaluateActiveModGraphicPackDiagnostic(
			"1", "custom-pack", "Custom Pack", builtInOnly);
		LT_CHECK(diagMismatch.expectedModActive);
		LT_CHECK(diagMismatch.totalActivePacks == 7u);
		LT_CHECK(diagMismatch.activeModPacks == 0u);
		LT_CHECK(diagMismatch.activationMismatch);

		// Adding a real mod pack resolves the mismatch.
		auto withMod = builtInOnly;
		withMod.push_back("graphicPacks\\Custom-Pack-V1\\rules.txt");
		const auto diagOk = ForGloryOnline::Hygiene::EvaluateActiveModGraphicPackDiagnostic(
			"1", "custom-pack", "Custom Pack", withMod);
		LT_CHECK(diagOk.expectedModActive);
		LT_CHECK(diagOk.activeModPacks == 1u);
		LT_CHECK(!diagOk.activationMismatch);

		// Vanilla (FORGLORY_MOD_ACTIVE=0) with 0 mod packs must NEVER trigger mismatch warning.
		const auto diagVanilla = ForGloryOnline::Hygiene::EvaluateActiveModGraphicPackDiagnostic(
			"0", "vanilla", "Vanilla", builtInOnly);
		LT_CHECK(!diagVanilla.expectedModActive);
		LT_CHECK(!diagVanilla.activationMismatch);

		// Source wiring checks.
		const std::string gpSrc = ReadWholeFile(repoRoot / "src/Cafe/GraphicPack/GraphicPack2.cpp");
		const std::string loadFn = ExtractFunctionBody(gpSrc, "bool GraphicPack2::LoadGraphicPack(const fs::path& rulesPath");
		LT_CHECK(!loadFn.empty());
		LT_CHECK(loadFn.find("FindGraphicPackEntry") != std::string::npos);

		const std::string sessSrc = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4Session.cpp");
		LT_CHECK(sessSrc.find("FORGLORY_MOD_ACTIVE") != std::string::npos);
		LT_CHECK(sessSrc.find("mod_activation_mismatch") != std::string::npos);
		LT_CHECK(sessSrc.find("EvaluateActiveModGraphicPackDiagnostic") != std::string::npos);

		const std::string hooksSrc = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4MatchHooks.cpp");
		LT_CHECK(hooksSrc.find("CheckAndLogModGraphicPackActivationOnce") != std::string::npos);
		LT_CHECK(hooksSrc.find("ResetModGraphicPackActivationDiagnostic") != std::string::npos);
	}

	// 3. #530: XAudio2API::RefreshDevices() balanced RAII COM initialization
	void TestBug530XAudio2BalancedCom(const std::filesystem::path& repoRoot)
	{
		// Deterministic RAII state-machine checks:
		// (a) S_OK -> usable=true, calls uninit exactly once AFTER inner COM resources drop.
		{
			std::vector<int> order;
			{
				ScopedComInitBase guard(
					0u,
					[&](uint32_t) -> int32_t { order.push_back(1); return 0; }, // S_OK
					[&]() { order.push_back(3); });
				LT_CHECK(guard.IsComUsable());
				LT_CHECK(guard.ShouldUninitialize());
				struct FakeComResource
				{
					std::vector<int>& log;
					~FakeComResource() { log.push_back(2); }
				} res{ order };
				(void)res;
			}
			LT_CHECK(order.size() == 3u && order[0] == 1 && order[1] == 2 && order[2] == 3);
		}

		// (b) S_FALSE -> usable=true, calls uninit once.
		{
			int uninitCalls = 0;
			{
				ScopedComInitBase guard(0u, [](uint32_t) -> int32_t { return 1; }, [&]() { ++uninitCalls; });
				LT_CHECK(guard.IsComUsable());
				LT_CHECK(guard.ShouldUninitialize());
			}
			LT_CHECK(uninitCalls == 1);
		}

		// (c) RPC_E_CHANGED_MODE (e.g. caller thread already STA via wxWidgets) -> usable=true, 0 uninit calls!
		{
			int uninitCalls = 0;
			{
				ScopedComInitBase guard(
					0u,
					[](uint32_t) -> int32_t { return static_cast<int32_t>(0x80010106u); },
					[&]() { ++uninitCalls; });
				LT_CHECK(guard.IsComUsable());
				LT_CHECK(!guard.ShouldUninitialize());
			}
			LT_CHECK(uninitCalls == 0);
		}

		// (d) Hard failure (E_OUTOFMEMORY) -> usable=false, 0 uninit calls!
		{
			int uninitCalls = 0;
			{
				ScopedComInitBase guard(
					0u,
					[](uint32_t) -> int32_t { return static_cast<int32_t>(0x8007000Eu); },
					[&]() { ++uninitCalls; });
				LT_CHECK(!guard.IsComUsable());
				LT_CHECK(!guard.ShouldUninitialize());
			}
			LT_CHECK(uninitCalls == 0);
		}

#if defined(_WIN32)
		// Real Win32 COM thread test: STA thread running ScopedComInit(COINIT_MULTITHREADED)
		// must observe RPC_E_CHANGED_MODE, NOT call CoUninitialize(), and keep STA apartment alive!
		bool staThreadOk = false;
		std::thread staThread([&]() {
			const HRESULT initHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			if (FAILED(initHr))
				return;
			{
				ScopedComInit guard(COINIT_MULTITHREADED);
				if (guard.Result() != RPC_E_CHANGED_MODE || !guard.IsComUsable() || guard.ShouldUninitialize())
				{
					::CoUninitialize();
					return;
				}
			}
			// Verify COM is still initialized in STA mode on this thread (second STA init returns S_FALSE, not S_OK!).
			const HRESULT checkHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			if (checkHr == S_FALSE)
			{
				staThreadOk = true;
				::CoUninitialize(); // balance checkHr
			}
			else if (SUCCEEDED(checkHr))
			{
				::CoUninitialize();
			}
			::CoUninitialize(); // balance initHr
		});
		staThread.join();
		LT_CHECK(staThreadOk);

		// Fresh worker thread: ScopedComInit(COINIT_MULTITHREADED) returns S_OK and cleanly balances.
		bool mtaThreadOk = false;
		std::thread mtaThread([&]() {
			{
				ScopedComInit guard(COINIT_MULTITHREADED);
				if (guard.Result() != S_OK || !guard.IsComUsable() || !guard.ShouldUninitialize())
					return;
			}
			// After guard exits, COM refcount is back to 0 so fresh STA init returns S_OK (not RPC_E_CHANGED_MODE).
			const HRESULT afterHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			if (afterHr == S_OK)
			{
				mtaThreadOk = true;
				::CoUninitialize();
			}
		});
		mtaThread.join();
		LT_CHECK(mtaThreadOk);
#endif

		// Source wiring check on XAudio2API.cpp.
		const std::string xaSrc = ReadWholeFile(repoRoot / "src/audio/XAudio2API.cpp");
		const std::string fn = ExtractFunctionBody(xaSrc, "XAudio2API::RefreshDevices()");
		LT_CHECK(!fn.empty());
		LT_CHECK(fn.find("ScopedComInit") != std::string::npos);
		LT_CHECK(fn.find("CoUninitialize()") == std::string::npos);
	}

	// 4. Rollback determinism: host-wall-clock audio top-ups cause 0 g_virtualCycles & 0 core-LCG drift
	void TestAudioThreadVirtualCyclesDeterminism(const std::filesystem::path& repoRoot)
	{
		constexpr uint32_t kNusDeviceThreadVa = 0x104913C0u;
		constexpr uint32_t kAxIstThreadVa = 0x10201100u;
		constexpr uint32_t kBnfaThreadVa = 0x12345670u;
		constexpr uint32_t kCore0MainThreadVa = 0x10410000u;
		constexpr uint32_t kCore1BattleThreadVa = 0x10420000u;
		constexpr uint32_t kCore2ResourceThreadVa = 0x10430000u; // deterministic Core 2 non-audio thread

		struct PeerSim
		{
			uint64_t virtualCycles = 1'000'000'000ULL;
			uint64_t nextVsyncCycle = 1'020'720'000ULL;
			uint64_t nextAxCycle = 1'003'729'600ULL;
			std::array<uint32_t, 3> coreLcg = { 12345u, 12345u, 12345u };
			uint32_t audioLcg = 12345u;
			RollbackAudioClockPacer pacer;
			Rollback::ExcludedAudioThreadGuard guard;
			uint64_t audioTimeslicesExecuted = 0u;

			void RunTimeslice(uint32_t coreIdx, uint32_t threadVa, uint64_t executedCycles)
			{
				const bool useAudioLcg = Rollback::ShouldUseAudioTimesliceLcgForTimeslice(
					/*rollbackActive=*/true, /*parallelCore2=*/false, coreIdx, threadVa, guard);
				uint32_t& lcg = useAudioLcg ? audioLcg : coreLcg[coreIdx];
				lcg = static_cast<uint32_t>((static_cast<uint64_t>(lcg) * 279470273ULL) % 0xFFFFFFFBULL);

				if (Rollback::ShouldAdvanceVirtualCyclesForTimeslice(
						/*rollbackActive=*/true, /*parallelCore2=*/false, coreIdx, threadVa, guard))
				{
					virtualCycles += std::max<uint64_t>(100ULL, executedCycles) * 2ULL;
				}
			}
		};

		const std::array<uint32_t, 3> excluded = { kNusDeviceThreadVa, kAxIstThreadVa, kBnfaThreadVa };
		PeerSim peerFastWall;
		PeerSim peerSlowWall;
		peerFastWall.guard.SetExcludedThreads(excluded);
		peerSlowWall.guard.SetExcludedThreads(excluded);
		peerFastWall.pacer.Reset(10'000'000ULL);
		peerSlowWall.pacer.Reset(10'000'000ULL);

		uint64_t fastNowNs = 10'000'000ULL;
		uint64_t slowNowNs = 10'000'000ULL;

		// Simulate 180 frames where Peer A experiences frequent host wall-clock TopUp refills
		// waking AXIst + nus::DeviceUpdateThread + bnfa, while Peer B runs with throttled audio ticks.
		for (int frame = 0; frame < 180; ++frame)
		{
			// Deterministic gameplay work on Core 0, Core 1, and deterministic Core 2 ResourceSystem.
			peerFastWall.RunTimeslice(0u, kCore0MainThreadVa, 42000u + static_cast<uint64_t>(frame % 17) * 512u);
			peerSlowWall.RunTimeslice(0u, kCore0MainThreadVa, 42000u + static_cast<uint64_t>(frame % 17) * 512u);
			peerFastWall.RunTimeslice(1u, kCore1BattleThreadVa, 31000u);
			peerSlowWall.RunTimeslice(1u, kCore1BattleThreadVa, 31000u);
			peerFastWall.RunTimeslice(2u, kCore2ResourceThreadVa, 15000u);
			peerSlowWall.RunTimeslice(2u, kCore2ResourceThreadVa, 15000u);

			// Asymmetric wall-clock AX ticks: Peer A advances wall clock 18ms + needRefill=true;
			// Peer B advances wall clock 2ms + needRefill=false.
			fastNowNs += 18'000'000ULL;
			slowNowNs += 2'000'000ULL;
			for (int axStep = 0; axStep < 6; ++axStep)
			{
				peerFastWall.pacer.TopUp(fastNowNs, /*needRefill=*/true);
				if (peerFastWall.pacer.TryConsumeTick(/*needAdditionalBlocks=*/true, /*fenceFallback=*/false))
				{
					peerFastWall.RunTimeslice(2u, kAxIstThreadVa, 24000u);
					peerFastWall.RunTimeslice(2u, kNusDeviceThreadVa, 95000u);
					if ((frame & 3) == 0)
						peerFastWall.RunTimeslice(2u, kBnfaThreadVa, 18000u);
					++peerFastWall.audioTimeslicesExecuted;
				}

				peerSlowWall.pacer.TopUp(slowNowNs, /*needRefill=*/false);
				if (peerSlowWall.pacer.TryConsumeTick(/*needAdditionalBlocks=*/false, /*fenceFallback=*/false))
				{
					peerSlowWall.RunTimeslice(2u, kAxIstThreadVa, 24000u);
					peerSlowWall.RunTimeslice(2u, kNusDeviceThreadVa, 95000u);
					++peerSlowWall.audioTimeslicesExecuted;
				}
			}

			// Exact zero drift across every single frame!
			LT_CHECK(peerFastWall.virtualCycles == peerSlowWall.virtualCycles);
			LT_CHECK(peerFastWall.coreLcg == peerSlowWall.coreLcg);
		}

		// Confirm asymmetric wall-clock audio execution actually happened (anti-placebo check!).
		LT_CHECK(peerFastWall.audioTimeslicesExecuted > peerSlowWall.audioTimeslicesExecuted + 100u);

		// Confirm normal gameplay threads DID advance g_virtualCycles substantially.
		LT_CHECK(peerFastWall.virtualCycles > 1'000'000'000ULL + 180ULL * 150000ULL);

		// Confirm clearing the guard (e.g. full-RAM verify / replay / post-match) restores normal accounting.
		peerFastWall.guard.Clear();
		LT_CHECK(Rollback::ShouldAdvanceVirtualCyclesForTimeslice(
			true, false, 2u, kNusDeviceThreadVa, peerFastWall.guard));
		LT_CHECK(Rollback::ShouldAdvanceVirtualCyclesForTimeslice(
			true, false, 2u, kAxIstThreadVa, peerFastWall.guard));
		LT_CHECK(!Rollback::ShouldUseAudioTimesliceLcgForTimeslice(
			true, false, 2u, kNusDeviceThreadVa, peerFastWall.guard));

		// Source wiring checks on coreinit_Thread.cpp and Rollback.cpp.
		const std::string thrSrc = ReadWholeFile(repoRoot / "src/Cafe/OS/libs/coreinit/coreinit_Thread.cpp");
		const std::string storeFn = ExtractFunctionBody(thrSrc, "void __OSStoreThread(");
		const std::string startFn = ExtractFunctionBody(thrSrc, "void __OSThreadStartTimeslice(");
		LT_CHECK(!storeFn.empty());
		LT_CHECK(!startFn.empty());
		LT_CHECK(storeFn.find("ShouldAdvanceVirtualCyclesForThread") != std::string::npos);
		LT_CHECK(startFn.find("ShouldUseAudioTimesliceLcg") != std::string::npos);

		const std::string rbSrc = ReadWholeFile(repoRoot / "src/Cafe/Rollback/Rollback.cpp");
		LT_CHECK(rbSrc.find("SyncExcludedAudioThreadsCache") != std::string::npos);
		LT_CHECK(rbSrc.find("ClearExcludedAudioThreadsCache") != std::string::npos);
	}

	// 5. #464 P3: CanonicalSmash4FighterName boss/Final-Smash IDs 219/220/221
	void TestBug464BossFighterNames()
	{
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterName(219u), "Giga Bowser") == 0);
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterName(220u), "Wario-Man") == 0);
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterName(221u), "Giga Mac") == 0);
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterNameWithCostume(219u, 0u), "Giga Bowser") == 0);
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterNameWithCostume(220u, 0u), "Wario-Man") == 0);
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterNameWithCostume(221u, 0u), "Giga Mac") == 0);
		// Sanity: unknown ID still falls back to "Fighter".
		LT_CHECK(std::strcmp(Smash4Online::CanonicalSmash4FighterName(250u), "Fighter") == 0);
	}

	// 6. #572: Boot splash bootTvTex.tga / bootDRCTex.tga size sanity cap + std::bad_alloc guard
	void TestBug572BootSplashTgaOomGuard(const std::filesystem::path& repoRoot)
	{
		using namespace LatteBootSplashTga;

		// File-size bounds checks (reject empty, header-only, oversized > 64 MiB, UINT32_MAX).
		LT_CHECK(!IsValidBootSplashTgaFileSize(0u));
		LT_CHECK(!IsValidBootSplashTgaFileSize(18u));
		LT_CHECK(IsValidBootSplashTgaFileSize(19u));
		LT_CHECK(IsValidBootSplashTgaFileSize(kMaxBootSplashTgaBytes));
		LT_CHECK(!IsValidBootSplashTgaFileSize(kMaxBootSplashTgaBytes + 1u));
		LT_CHECK(!IsValidBootSplashTgaFileSize(0xFFFFFFFFu));

		// Valid 2x1 24-bit uncompressed BGR TGA decodes cleanly to RGB.
		std::vector<uint8_t> goodTga(18u + 6u, 0u);
		goodTga[2] = 2u;  // uncompressed RGB
		goodTga[12] = 2u; // width = 2
		goodTga[14] = 1u; // height = 1
		goodTga[16] = 24u;
		goodTga[18] = 0x10u; goodTga[19] = 0x20u; goodTga[20] = 0x30u; // BGR -> RGB (0x30, 0x20, 0x10)
		goodTga[21] = 0x40u; goodTga[22] = 0x50u; goodTga[23] = 0x60u;
		uint8_t imgType = 0u, bpp = 0u;
		uint16_t w = 0u, h = 0u;
		std::vector<uint8_t> rgb;
		LT_CHECK(DecodeBootSplashTgaSafe(goodTga, imgType, w, h, bpp, rgb));
		LT_CHECK(imgType == 2u && w == 2u && h == 1u && bpp == 24u);
		LT_CHECK(rgb.size() == 6u && rgb[0] == 0x30u && rgb[1] == 0x20u && rgb[2] == 0x10u);

		// Crafted TGA with huge signed-overflow dimensions (0x8000 x 0x8000) MUST fail safely.
		std::vector<uint8_t> craftedTga(64u, 0u);
		craftedTga[2] = 2u;
		craftedTga[12] = 0x00u; craftedTga[13] = 0x80u;
		craftedTga[14] = 0x00u; craftedTga[15] = 0x80u;
		craftedTga[16] = 24u;
		LT_CHECK(!DecodeBootSplashTgaSafe(craftedTga, imgType, w, h, bpp, rgb));
		LT_CHECK(rgb.empty());

		// Simulated std::bad_alloc during optional boot splash read MUST be caught cleanly (no SIGABRT).
		bool sawOom = false;
		const bool oomRes = ReadAndDecodeBootSplashTgaSafe(
			static_cast<uint32_t>(goodTga.size()),
			[](uint8_t*, uint32_t) -> bool { throw std::bad_alloc(); },
			imgType, w, h, bpp, rgb, &sawOom);
		LT_CHECK(!oomRes);
		LT_CHECK(sawOom);
		LT_CHECK(rgb.empty());

		// Oversized file size bypasses readFn completely without allocating.
		bool calledRead = false;
		const bool bigRes = ReadAndDecodeBootSplashTgaSafe(
			kMaxBootSplashTgaBytes + 1024u,
			[&](uint8_t*, uint32_t) -> bool { calledRead = true; return true; },
			imgType, w, h, bpp, rgb, &sawOom);
		LT_CHECK(!bigRes);
		LT_CHECK(!calledRead);
		LT_CHECK(!sawOom);

		// Source wiring check on LatteShaderCache.cpp.
		const std::string src = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Core/LatteShaderCache.cpp");
		const std::string loadFn = ExtractFunctionBody(src, "loadBackgroundTexture = ");
		LT_CHECK(!loadFn.empty());
		LT_CHECK(loadFn.find("std::bad_alloc") != std::string::npos);
		LT_CHECK(loadFn.find("kMaxBootSplashTgaBytes") != std::string::npos);
		LT_CHECK(loadFn.find("fsc_close(fscfile)") != std::string::npos);
	}

	// 7. #549: S4MS/S4SK peer-abort early exit (S4DC), abort burst on failure, shutdown & heard-peer silence exit
	void TestBug549S4msPeerAbortEarlyExit(const std::filesystem::path& repoRoot)
	{
		using namespace Smash4Online;

		constexpr uint32_t kMatchHash = 0x31B8A5C3u;
		const auto pkt = MakePairedCssDisconnectPacket(0u, kMatchHash, kS4dcReasonPreMatchAbort, 0u);
		uint8_t raw[sizeof(pkt)]{};
		std::memcpy(raw, &pkt, sizeof(pkt));

		// Peer slot 0 abort accepted by local slot 1.
		uint8_t peerSlot = 0xFFu;
		uint8_t reason = 0u;
		LT_CHECK(TryParseS4msAbortPacket(raw, static_cast<int>(sizeof(raw)), 1u, kMatchHash, peerSlot, reason));
		LT_CHECK(peerSlot == 0u);
		LT_CHECK(reason == kS4dcReasonPreMatchAbort);

		// Own slot ignored (never self-abort on looped packet).
		LT_CHECK(!TryParseS4msAbortPacket(raw, static_cast<int>(sizeof(raw)), 0u, kMatchHash, peerSlot, reason));
		// Mismatched matchIdHash ignored.
		LT_CHECK(!TryParseS4msAbortPacket(raw, static_cast<int>(sizeof(raw)), 1u, 0xDEADBEEFu, peerSlot, reason));
		// Wildcard matchIdHash=0 accepted.
		const auto wildPkt = MakePairedCssDisconnectPacket(0u, 0u, kS4dcReasonAppShutdown, 1u);
		std::memcpy(raw, &wildPkt, sizeof(wildPkt));
		LT_CHECK(TryParseS4msAbortPacket(raw, static_cast<int>(sizeof(raw)), 1u, kMatchHash, peerSlot, reason));
		LT_CHECK(reason == kS4dcReasonAppShutdown);
		// Invalid reason 0 or 4 rejected.
		const auto badReason = MakePairedCssDisconnectPacket(0u, kMatchHash, 0u, 0u);
		std::memcpy(raw, &badReason, sizeof(badReason));
		LT_CHECK(!TryParseS4msAbortPacket(raw, static_cast<int>(sizeof(raw)), 1u, kMatchHash, peerSlot, reason));

		// State-machine priority: LocalShutdown > PeerAbortPacket > Complete > HeardPeerSilentTimeout > DeadlineExpired > Continue.
		LT_CHECK(EvaluateS4msWaitLoopExit(true, true, true, true, 15000u, 12000u) == S4msWaitExitReason::LocalShutdown);
		LT_CHECK(EvaluateS4msWaitLoopExit(false, true, true, true, 3550u, 12000u) == S4msWaitExitReason::PeerAbortPacket);
		LT_CHECK(EvaluateS4msWaitLoopExit(false, false, true, true, 500u, 12000u) == S4msWaitExitReason::Complete);
		// Cold-boot peer NOT yet heard keeps full 12s grace.
		LT_CHECK(EvaluateS4msWaitLoopExit(false, false, false, false, 8000u, 12000u) == S4msWaitExitReason::Continue);
		// Peer heard then silent >= 3000ms exits early instead of blocking 12s.
		LT_CHECK(EvaluateS4msWaitLoopExit(false, false, false, true, 3550u, 12000u) == S4msWaitExitReason::HeardPeerSilentTimeout);
		LT_CHECK(EvaluateS4msWaitLoopExit(false, false, false, false, 12000u, 12000u) == S4msWaitExitReason::DeadlineExpired);

		// Source wiring check on Smash4PeerTransport.cpp.
		const std::string src = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4PeerTransport.cpp");
		const std::string fn = ExtractFunctionBody(src, "ExchangePreMatchPicks(");
		LT_CHECK(!fn.empty());
		LT_CHECK(fn.find("TryParseS4msAbortPacket(") != std::string::npos);
		LT_CHECK(fn.find("kS4dcReasonPreMatchAbort") != std::string::npos);
		LT_CHECK(fn.find("EvaluateS4msWaitLoopExit(") != std::string::npos);
		LT_CHECK(fn.find("g_shutdownDisconnectSent") != std::string::npos);
		LT_CHECK(fn.find("kS4msHeardPeerSilenceTimeoutMs") != std::string::npos);
	}
} // namespace

int main()
{
	const std::filesystem::path repoRoot(CEMU_REPO_ROOT_DIR);
	TestBug529StockModeTimerPersistence(repoRoot);
	TestBug527GraphicPackCaseLookupAndDiag(repoRoot);
	TestBug530XAudio2BalancedCom(repoRoot);
	TestAudioThreadVirtualCyclesDeterminism(repoRoot);
	TestBug464BossFighterNames();
	TestBug572BootSplashTgaOomGuard(repoRoot);
	TestBug549S4msPeerAbortEarlyExit(repoRoot);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuLiveTriageAndCorpusBugsTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuLiveTriageAndCorpusBugsTest PASSED\n");
	return 0;
}
