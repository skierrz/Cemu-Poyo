#include "Cafe/HW/Latte/Renderer/Vulkan/PresentHold.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/EarlySuggestRules.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/SubframeSelfTestInjector.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/OS/libs/nsyshid/GcNeutralRecalibrator.h"
#include "input/InputPollPacer.h"
#include "wiiunet/rollback_core.h"
#include "wiiunet/smash4/hpad_policy.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define UX_CHECK(expr) Check((expr), #expr, __LINE__)

	void RecenterLikeGameCubeAdapter(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept
	{
		auto recenterStick = [](uint8_t val, uint8_t org) noexcept -> uint8_t {
			return static_cast<uint8_t>(std::clamp(128 + static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		auto recenterTrig = [](uint8_t val, uint8_t org) noexcept -> uint8_t {
			return static_cast<uint8_t>(std::clamp(static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		raw.stickX = recenterStick(raw.stickX, orig.stickX);
		raw.stickY = recenterStick(raw.stickY, orig.stickY);
		raw.cStickX = recenterStick(raw.cStickX, orig.cStickX);
		raw.cStickY = recenterStick(raw.cStickY, orig.cStickY);
		raw.triggerL = recenterTrig(raw.triggerL, orig.triggerL);
		raw.triggerR = recenterTrig(raw.triggerR, orig.triggerR);
	}

	// =========================================================================
	// 1. G2.1-safe X+Y+Start (3.0s) Neutral Recalibration
	// =========================================================================
	void TestGcNeutralRecalibration()
	{
		// Exact bitmask parity between raw WUP-028 GameCube::ButtonBits and Smash 4 HPAD bits.
		UX_CHECK(nsyshid::kGcRecalibrateComboMask == 0x010Cu);
		UX_CHECK(nsyshid::kGcRecalibrateComboMask ==
		         static_cast<uint16_t>(wiiunet::smash4::kBtnX | wiiunet::smash4::kBtnY | wiiunet::smash4::kBtnStart));

		nsyshid::GcNeutralRecalibrator<8> recal;

		// Poisoned connect-time origin (e.g. stick bumped during connect) vs true resting hardware pad.
		GameCube::PadStatus provOrig = GameCube::PadStatus::Neutral();
		provOrig.stickX = 144u;
		provOrig.stickY = 114u;
		provOrig.cStickX = 120u;
		provOrig.cStickY = 136u;
		provOrig.triggerL = 4u;
		provOrig.triggerR = 2u;

		GameCube::PadStatus restingRaw = GameCube::PadStatus::Neutral();
		restingRaw.stickX = 132u;
		restingRaw.stickY = 124u;
		restingRaw.cStickX = 126u;
		restingRaw.cStickY = 130u;
		restingRaw.triggerL = 18u;
		restingRaw.triggerR = 22u;

		// Before recalibration, poisoned origin shifts resting stick off center.
		{
			GameCube::PadStatus effOrig{};
			bool trig = false;
			recal.ObserveAndResolveOrigin(0u, restingRaw, provOrig, 1'000'000'000LL, effOrig, trig);
			UX_CHECK(!trig);
			UX_CHECK(!recal.HasCalibratedOrigin(0u));
			GameCube::PadStatus recentered = restingRaw;
			RecenterLikeGameCubeAdapter(recentered, effOrig);
			UX_CHECK(recentered.stickX == 116u && recentered.stickY == 138u);
		}

		// False-trigger rejection: partial combos (X+Y, X+Start, Y+Start, A+B+Start) NEVER trigger.
		const uint16_t badCombos[] = {
			static_cast<uint16_t>(GameCube::BTN_X | GameCube::BTN_Y),
			static_cast<uint16_t>(GameCube::BTN_X | GameCube::BTN_START),
			static_cast<uint16_t>(GameCube::BTN_Y | GameCube::BTN_START),
			static_cast<uint16_t>(GameCube::BTN_A | GameCube::BTN_B | GameCube::BTN_START),
		};
		int64_t t = 2'000'000'000LL;
		for (uint16_t mask : badCombos)
		{
			GameCube::PadStatus p = restingRaw;
			p.buttons = mask;
			for (int f = 0; f < 220; ++f)
			{
				t += 16'666'667LL;
				GameCube::PadStatus effOrig{};
				bool trig = false;
				recal.ObserveAndResolveOrigin(0u, p, provOrig, t, effOrig, trig);
				UX_CHECK(!trig);
			}
		}
		UX_CHECK(!recal.HasCalibratedOrigin(0u));

		// False-trigger rejection: hold for 2.99s (< 3.0s) then release X -> must NOT trigger.
		{
			GameCube::PadStatus combo = restingRaw;
			combo.buttons = nsyshid::kGcRecalibrateComboMask;
			const int64_t startT = t + 1'000'000LL;
			for (int ms = 0; ms <= 2990; ms += 10)
			{
				GameCube::PadStatus effOrig{};
				bool trig = false;
				recal.ObserveAndResolveOrigin(0u, combo, provOrig, startT + static_cast<int64_t>(ms) * 1'000'000LL, effOrig, trig);
				UX_CHECK(!trig);
			}
			// Release X at 2.995s -> resets hold timer.
			GameCube::PadStatus partial = restingRaw;
			partial.buttons = static_cast<uint16_t>(GameCube::BTN_Y | GameCube::BTN_START);
			GameCube::PadStatus effOrig{};
			bool trig = false;
			recal.ObserveAndResolveOrigin(0u, partial, provOrig, startT + 2'995'000'000LL, effOrig, trig);
			UX_CHECK(!trig);
			// Re-hold for 2.0s -> still must NOT trigger!
			for (int ms = 0; ms <= 2000; ms += 10)
			{
				recal.ObserveAndResolveOrigin(0u, combo, provOrig, startT + 3'000'000'000LL + static_cast<int64_t>(ms) * 1'000'000LL, effOrig, trig);
				UX_CHECK(!trig);
			}
			UX_CHECK(!recal.HasCalibratedOrigin(0u));
			t = startT + 5'100'000'000LL;
			// Release before next test
			recal.ObserveAndResolveOrigin(0u, restingRaw, provOrig, t, effOrig, trig);
		}

		// Positive drift correction: continuous 3.0s hold at 1000 Hz (1 ms steps) triggers ONCE at 3.000s.
		{
			GameCube::PadStatus combo = restingRaw;
			combo.buttons = nsyshid::kGcRecalibrateComboMask;
			const int64_t startT = t + 20'000'000LL;
			int triggerCount = 0;
			int triggerMs = -1;
			for (int ms = 0; ms <= 4000; ++ms)
			{
				GameCube::PadStatus effOrig{};
				bool trig = false;
				recal.ObserveAndResolveOrigin(0u, combo, provOrig, startT + static_cast<int64_t>(ms) * 1'000'000LL, effOrig, trig);
				if (trig)
				{
					++triggerCount;
					triggerMs = ms;
				}
			}
			UX_CHECK(triggerCount == 1);
			UX_CHECK(triggerMs == 3000);
			UX_CHECK(recal.HasCalibratedOrigin(0u));

			// Now resting hardware pad recenters to EXACT neutral (128,128,128,128,0,0)!
			GameCube::PadStatus effOrig{};
			bool trig = false;
			recal.ObserveAndResolveOrigin(0u, restingRaw, provOrig, startT + 4'010'000'000LL, effOrig, trig);
			UX_CHECK(!trig);
			GameCube::PadStatus recentered = restingRaw;
			RecenterLikeGameCubeAdapter(recentered, effOrig);
			UX_CHECK(recentered.stickX == 128u);
			UX_CHECK(recentered.stickY == 128u);
			UX_CHECK(recentered.cStickX == 128u);
			UX_CHECK(recentered.cStickY == 128u);
			UX_CHECK(recentered.triggerL == 0u);
			UX_CHECK(recentered.triggerR == 0u);
			t = startT + 4'020'000'000LL;
		}

		// Port isolation: ports 1..7 remain completely unaffected by Port 0 recalibration.
		for (size_t p = 1u; p < 8u; ++p)
		{
			UX_CHECK(!recal.HasCalibratedOrigin(p));
			GameCube::PadStatus effOrig{};
			bool trig = false;
			recal.ObserveAndResolveOrigin(p, restingRaw, provOrig, t, effOrig, trig);
			UX_CHECK(!trig);
			UX_CHECK(nsyshid::OriginsMatch(effOrig, provOrig));
		}

		// 60 Hz & 125 Hz cadence parity on Port 2 (independent port).
		{
			GameCube::PadStatus p2Raw = GameCube::PadStatus::Neutral();
			p2Raw.stickX = 122u;
			p2Raw.stickY = 135u;
			p2Raw.buttons = nsyshid::kGcRecalibrateComboMask;
			int triggers = 0;
			int64_t p2t = t;
			// 125 Hz = 8 ms step -> 375 steps = 3.000s
			for (int step = 0; step <= 400; ++step)
			{
				GameCube::PadStatus effOrig{};
				bool trig = false;
				recal.ObserveAndResolveOrigin(2u, p2Raw, provOrig, p2t + static_cast<int64_t>(step) * 8'000'000LL, effOrig, trig);
				if (trig)
					++triggers;
			}
			UX_CHECK(triggers == 1);
			UX_CHECK(recal.HasCalibratedOrigin(2u));
			UX_CHECK(recal.GetCalibratedOrigin(2u).stickX == 122u);
			UX_CHECK(recal.GetCalibratedOrigin(2u).stickY == 135u);
		}

		// Upstream PR #41 additive-safe auto-yield: if providerOrigin changes, override clears cleanly.
		{
			GameCube::PadStatus upstreamNewOrig = restingRaw;
			upstreamNewOrig.buttons = 0u;
			GameCube::PadStatus effOrig{};
			bool trig = false;
			recal.ObserveAndResolveOrigin(0u, restingRaw, upstreamNewOrig, t + 5'000'000'000LL, effOrig, trig);
			UX_CHECK(!trig);
			UX_CHECK(!recal.HasCalibratedOrigin(0u));
			UX_CHECK(nsyshid::OriginsMatch(effOrig, upstreamNewOrig));
		}

		// Disconnect clears recalibrated origin on Port 2.
		{
			GameCube::PadStatus disconnected{};
			disconnected.type = GameCube::ControllerType::None;
			GameCube::PadStatus effOrig{};
			bool trig = false;
			recal.ObserveAndResolveOrigin(2u, disconnected, provOrig, t + 6'000'000'000LL, effOrig, trig);
			UX_CHECK(!trig);
			UX_CHECK(!recal.HasCalibratedOrigin(2u));
		}

		std::printf("[OK] TestGcNeutralRecalibration\n");
	}

	// =========================================================================
	// 2. Live WUP-028 Poll-Rate Quantizer & game-status.json IPC Bridge
	// =========================================================================
	void TestPollRateQuantizerAndGameStatusBridge()
	{
		using ForGloryOnline::CoreBackend::QuantizePollRateHzForStatus;

		UX_CHECK(QuantizePollRateHzForStatus(0.0) == 0);
		UX_CHECK(QuantizePollRateHzForStatus(-12.5) == 0);
		UX_CHECK(QuantizePollRateHzForStatus(std::numeric_limits<double>::quiet_NaN()) == 0);
		UX_CHECK(QuantizePollRateHzForStatus(std::numeric_limits<double>::infinity()) == 0);
		// Standard USB bInterval rates snap cleanly across minor OS jitter.
		UX_CHECK(QuantizePollRateHzForStatus(124.7) == 125);
		UX_CHECK(QuantizePollRateHzForStatus(125.4) == 125);
		UX_CHECK(QuantizePollRateHzForStatus(248.2) == 250);
		UX_CHECK(QuantizePollRateHzForStatus(497.5) == 500);
		UX_CHECK(QuantizePollRateHzForStatus(997.4) == 1000);
		UX_CHECK(QuantizePollRateHzForStatus(1002.8) == 1000);
		// Non-standard rates round honestly without snapping.
		UX_CHECK(QuantizePollRateHzForStatus(333.4) == 333);
		UX_CHECK(QuantizePollRateHzForStatus(60.2) == 60);

		// End-to-end game-status.json emission test using an isolated temp Online dir.
		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path() / "cemu_input_pacing_ux_status_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		auto readStatusJson = [&]() -> picojson::object {
			std::ifstream in(tmpDir / "game-status.json", std::ios::in | std::ios::binary);
			UX_CHECK(in.is_open());
			std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			picojson::value v;
			const std::string err = picojson::parse(v, content);
			UX_CHECK(err.empty());
			UX_CHECK(v.is<picojson::object>());
			return v.get<picojson::object>();
		};

		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::g_onlineDir = tmpDir;
		}

		// Case A: Connected 1000 Hz overclocked adapter.
		ForGloryOnline::CoreBackend::RegisterGcAdapterPollStatsProvider([]() {
			ForGloryOnline::CoreBackend::GcAdapterPollStatsSnapshot s{};
			s.available = true;
			s.connected = true;
			s.pollRateHz = 998.6;
			return s;
		});
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::WriteGameStatusLocked(true);
		}
		{
			const auto root = readStatusJson();
			auto it = root.find("gcAdapter");
			UX_CHECK(it != root.end() && it->second.is<picojson::object>());
			const auto& gc = it->second.get<picojson::object>();
			UX_CHECK(gc.at("connected").get<bool>() == true);
			UX_CHECK(gc.at("pollRateHz").get<double>() == 1000.0);
		}

		// Case B: Disconnected adapter reports connected=false and pollRateHz=null.
		ForGloryOnline::CoreBackend::RegisterGcAdapterPollStatsProvider([]() {
			ForGloryOnline::CoreBackend::GcAdapterPollStatsSnapshot s{};
			s.available = true;
			s.connected = false;
			s.pollRateHz = 0.0;
			return s;
		});
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::WriteGameStatusLocked(true);
		}
		{
			const auto root = readStatusJson();
			auto it = root.find("gcAdapter");
			UX_CHECK(it != root.end() && it->second.is<picojson::object>());
			const auto& gc = it->second.get<picojson::object>();
			UX_CHECK(gc.at("connected").get<bool>() == false);
			UX_CHECK(gc.at("pollRateHz").is<picojson::null>());
			UX_CHECK(gc.find("error") == gc.end());
			UX_CHECK(root.find("gcAdapterError") == root.end());
		}

		// Case B2: AdapterStatus::Error with access_denied emits gcAdapterError + gcAdapter.error.
		ForGloryOnline::CoreBackend::RegisterGcAdapterPollStatsProvider([]() {
			ForGloryOnline::CoreBackend::GcAdapterPollStatsSnapshot s{};
			s.available = true;
			s.connected = false;
			s.pollRateHz = 0.0;
			s.errorCode = "access_denied";
			return s;
		});
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::WriteGameStatusLocked(true);
		}
		{
			const auto root = readStatusJson();
			auto it = root.find("gcAdapter");
			UX_CHECK(it != root.end() && it->second.is<picojson::object>());
			const auto& gc = it->second.get<picojson::object>();
			UX_CHECK(gc.at("connected").get<bool>() == false);
			UX_CHECK(gc.at("error").get<std::string>() == "access_denied");
			UX_CHECK(root.at("gcAdapterError").get<std::string>() == "access_denied");
		}

		// Case C: Cleared provider omits gcAdapter cleanly.
		ForGloryOnline::CoreBackend::RegisterGcAdapterPollStatsProvider(nullptr);
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::WriteGameStatusLocked(true);
		}
		{
			const auto root = readStatusJson();
			UX_CHECK(root.find("gcAdapter") == root.end());
		}

		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::g_onlineDir.clear();
		}
		std::filesystem::remove_all(tmpDir, ec);

		std::printf("[OK] TestPollRateQuantizerAndGameStatusBridge\n");
	}

	// =========================================================================
	// 3. BrawlOnline Rules::Cross Parity (EarlySuggestFilter + WiiuNetAdapter)
	// =========================================================================
	void TestBrawlOnlineRulesCrossParity()
	{
		using namespace Rollback;
		using namespace wiiunet::smash4;

		// Default resolution: Smash 4 HPAD -> Cross (BrawlOnline PR #70), generic VPAD -> Follow (PR #67).
		UX_CHECK(ResolveEarlySuggestRuleMode(true, nullptr) == EarlySuggestRuleMode::Cross);
		UX_CHECK(ResolveEarlySuggestRuleMode(false, nullptr) == EarlySuggestRuleMode::Follow);
		UX_CHECK(ResolveEarlySuggestRuleMode(true, "follow") == EarlySuggestRuleMode::Follow);
		UX_CHECK(ResolveEarlySuggestRuleMode(false, "cross") == EarlySuggestRuleMode::Cross);
		UX_CHECK(ResolveEarlySuggestRuleMode(true, "ALL") == EarlySuggestRuleMode::All);
		UX_CHECK(ResolveEarlySuggestRuleMode(true, "invalid") == EarlySuggestRuleMode::Cross);

		const auto vtObj = smash4_hpad_classifier();
		const auto* vt = &vtObj;
		auto packPad = [](uint16_t buttons, int8_t sx, int8_t sy = 0, uint8_t tl = 0) {
			Smash4Pad p{};
			p.buttons = buttons;
			p.sx = sx;
			p.sy = sy;
			p.tl = tl;
			std::array<uint8_t, kSmash4InputSize> buf{};
			pack_smash4_pad(p, buf.data());
			return buf;
		};

		const auto baseNeutral = packPad(0u, 0);
		const auto crossWalk = packPad(0u, 15);    // crosses kMainWalkTilt=11 & kMainTiltMid=13
		const auto jitterSameZone = packPad(0u, 22); // still in (13..42), NO action line crossed!
		const auto jitterSameZone2 = packPad(0u, 30); // still in (13..42), NO action line crossed!
		const auto crossDash = packPad(0u, 45);    // crosses kMainDashSmash=42 & 4xM=43!
		const auto pressA = packPad(kBtnA, 45);    // button edge!

		// Rules::Cross: sends ONLY genuine action crossings, suppresses non-crossing follow-ups even after 10 ms.
		{
			EarlySuggestFilter f;
			f.Configure(kSmash4InputSize, vt, EarlySuggestRuleMode::Cross);
			f.ResetFrame(10, baseNeutral.data());
			bool isFollowUp = false;

			// Non-crossing tiny stick drift inside deadzone -> held back.
			const auto deadzoneDrift = packPad(0u, 5);
			UX_CHECK(!f.ShouldSend(1'000'000LL, deadzoneDrift.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			// Crossing walk/tilt line -> sent!
			UX_CHECK(f.ShouldSend(2'000'000LL, crossWalk.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(!isFollowUp);
			// Later non-crossing analog updates even 5 ms & 10 ms later -> held back under Rules::Cross!
			UX_CHECK(!f.ShouldSend(7'000'000LL, jitterSameZone.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(!f.ShouldSend(12'000'000LL, jitterSameZone2.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			// Crossing dash line -> sent!
			UX_CHECK(f.ShouldSend(13'000'000LL, crossDash.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(isFollowUp);
			// Button press -> sent!
			UX_CHECK(f.ShouldSend(13'500'000LL, pressA.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(f.CrossingsSent() == 3u);
			UX_CHECK(f.FollowUpsSent() == 0u);
			UX_CHECK(f.HeldBack() == 3u);
		}

		// Rules::Follow: sends crossing immediately + throttled non-crossing follow-up after >= 2 ms.
		{
			EarlySuggestFilter f;
			f.Configure(kSmash4InputSize, vt, EarlySuggestRuleMode::Follow);
			f.ResetFrame(10, baseNeutral.data());
			bool isFollowUp = false;

			UX_CHECK(f.ShouldSend(2'000'000LL, crossWalk.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			// 1 ms later -> throttled (< 2 ms).
			UX_CHECK(!f.ShouldSend(3'000'000LL, jitterSameZone.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			// 2.5 ms later -> allowed as follow-up!
			UX_CHECK(f.ShouldSend(4'500'000LL, jitterSameZone2.data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(isFollowUp);
			UX_CHECK(f.FollowUpsSent() == 1u);
		}

		// Rules::All: caps pure-analog updates at 3 per frame, while buttons always pass.
		{
			EarlySuggestFilter f;
			f.Configure(kSmash4InputSize, vt, EarlySuggestRuleMode::All);
			f.ResetFrame(10, baseNeutral.data());
			bool isFollowUp = false;

			UX_CHECK(f.ShouldSend(1'000'000LL, packPad(0u, 1).data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(f.ShouldSend(2'000'000LL, packPad(0u, 2).data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			UX_CHECK(f.ShouldSend(3'000'000LL, packPad(0u, 3).data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			// 4th analog-only update on same frame -> held back!
			UX_CHECK(!f.ShouldSend(4'000'000LL, packPad(0u, 4).data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
			// Button edge still allowed!
			UX_CHECK(f.ShouldSend(5'000'000LL, packPad(kBtnA, 4).data(), wiiunet::EarlyRules::kAllEdges, isFollowUp));
		}

		// Live WiiuNetAdapter defaults to Rules::Cross for Smash4CrossplayHpad.
		{
			WiiuNetAdapter p0;
			WiiuNetAdapter p1;
			std::array<uint8_t, 32> manifest{};
			manifest.fill(0x33u);

			WiiuNetConfig cfg{};
			cfg.mode = WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = 0x55AA0001u;
			cfg.localSlot = 0;
			cfg.numPlayers = 2;
			cfg.localDelay = 1;
			cfg.maxRollback = 8;
			cfg.gcMode = true;
			cfg.contentManifestHash = manifest;
			cfg.bindHost = "127.0.0.1";
			cfg.handshakeTimeoutMs = 3000u;

			WiiuNetConfig cfg1 = cfg;
			cfg1.localSlot = 1;
			std::string err0, err1;
			UX_CHECK(p0.OpenSocket(cfg, err0) && p1.OpenSocket(cfg1, err1));
			UX_CHECK(p0.SetPeer({ 1, "127.0.0.1", p1.BoundPort() }, err0));
			UX_CHECK(p1.SetPeer({ 0, "127.0.0.1", p0.BoundPort() }, err1));
			bool ok0 = false, ok1 = false;
			std::thread t0([&] { ok0 = p0.CompleteHandshake(err0, true); });
			std::thread t1([&] { ok1 = p1.CompleteHandshake(err1, true); });
			t0.join();
			t1.join();
			UX_CHECK(ok0 && ok1);
			UX_CHECK(p0.ActiveEarlyRuleMode() == EarlySuggestRuleMode::Cross);
			UX_CHECK(p1.ActiveEarlyRuleMode() == EarlySuggestRuleMode::Cross);
			p0.Shutdown();
			p1.Shutdown();
		}

		std::printf("[OK] TestBrawlOnlineRulesCrossParity\n");
	}

	// =========================================================================
	// 4. Adaptive PresentHoldUntil <= 8 ms (BrawlOnline Parity + Low-Spec Backoff)
	// =========================================================================
	void TestAdaptivePresentHoldPacingAndBackoff()
	{
		using PH = cafe::host::PresentHold;

		// (a) Safe opt-in default policy (0 and legacy v0.3.32 -1 -> OFF by default on VSync=0
		//     monitors; explicit positive caps 1..8 and explicit env CEMU_PRESENT_HOLD_MS=auto|4|8
		//     enable adaptive <= 8 ms hold), plus zero-overhead bypasses (menu, FIFO, nullPresent).
		{
			const auto pAuto = PH::resolve_cemu_opt_in_policy(true, false, false, -1, nullptr);
			const auto pAutoEnv = PH::resolve_cemu_opt_in_policy(true, false, false, 0, "auto");
			const auto pDef = PH::resolve_cemu_opt_in_policy(true, false, false, 0, nullptr);
			const auto pCap4 = PH::resolve_cemu_opt_in_policy(true, false, false, 4, nullptr);
			const auto pCap8 = PH::resolve_cemu_opt_in_policy(true, false, false, 8, nullptr);
			const auto pMenu = PH::resolve_cemu_opt_in_policy(false, false, false, 8, "auto");
			const auto pFifo = PH::resolve_cemu_opt_in_policy(true, false, true, 8, "auto");
			const auto pNull = PH::resolve_cemu_opt_in_policy(true, true, false, 8, "auto");
			const auto pOff = PH::resolve_cemu_opt_in_policy(true, false, false, 8, "off");
			const auto pZeroEnv = PH::resolve_cemu_opt_in_policy(true, false, false, 8, "0");
			UX_CHECK(!pAuto.enabled && pAuto.cap_ns == 0);
			UX_CHECK(pAutoEnv.enabled && pAutoEnv.cap_ns == PH::kMaxHoldNs);
			UX_CHECK(!pDef.enabled && pDef.cap_ns == 0);
			UX_CHECK(pCap4.enabled && pCap4.cap_ns == PH::kBalancedHoldNs);
			UX_CHECK(pCap8.enabled && pCap8.cap_ns == PH::kMaxHoldNs);
			UX_CHECK(!pMenu.enabled && pMenu.cap_ns == 0);
			UX_CHECK(!pFifo.enabled && pFifo.cap_ns == 0);
			UX_CHECK(!pNull.enabled && pNull.cap_ns == 0);
			UX_CHECK(!pOff.enabled && pOff.cap_ns == 0);
			UX_CHECK(!pZeroEnv.enabled && pZeroEnv.cap_ns == 0);
		}

		// (b) Warmup gate: under 20 samples, hold stays strictly 0 ms (BrawlOnline HOLD_MIN_SAMPLES).
		{
			PH hold;
			hold.set_online(true);
			hold.set_max_hold_ns(PH::kMaxHoldNs);
			for (size_t i = 0; i < PH::kMinSamples - 1u; ++i)
			{
				UX_CHECK(hold.record_render_duration(5'000'000LL, false));
				UX_CHECK(!hold.is_warmed_up());
				UX_CHECK(hold.target_hold_ns() == 0);
				UX_CHECK(hold.compute_present_hold_sleep_ns(100'000'000LL, 102'000'000LL, 5'000'000LL, PH::kMaxHoldNs) == 0);
			}
			UX_CHECK(hold.record_render_duration(5'000'000LL, false));
			UX_CHECK(hold.is_warmed_up());
			UX_CHECK(hold.p95_render_ns() == 5'000'000LL);
			UX_CHECK(hold.target_hold_ns() == 5'000'000LL);
		}

		// (c) BrawlOnline #314 stall exclusion + p95 percentile:
		// 100 fast 3 ms frames + 6 rollback frames at 7 ms + 10 hitch stalls at 35 ms (>= median + 16.683 ms).
		// Stalls must be excluded; p95 of the 106 kept frames catches the 7 ms rollback arrival,
		// and if stalls were the ONLY outliers (100x 3 ms + 10x 35 ms), p95 stays at 3 ms!
		{
			PH hold;
			hold.set_online(true);
			hold.set_max_hold_ns(PH::kMaxHoldNs);
			for (int i = 0; i < 100; ++i)
				UX_CHECK(hold.record_render_duration(3'000'000LL, false));
			for (int i = 0; i < 10; ++i)
				UX_CHECK(hold.record_render_duration(35'000'000LL, false));
			UX_CHECK(hold.kept_sample_count() == 100u);
			UX_CHECK(hold.median_render_ns() == 3'000'000LL);
			UX_CHECK(hold.p95_render_ns() == 3'000'000LL);
			UX_CHECK(hold.target_hold_ns() == 3'000'000LL);

			// Now mix in 8 genuine 7 ms rollback frames (within 1 field of median -> kept!).
			PH holdRb;
			holdRb.set_online(true);
			holdRb.set_max_hold_ns(PH::kMaxHoldNs);
			for (int i = 0; i < 92; ++i)
				holdRb.record_render_duration(3'000'000LL, false);
			for (int i = 0; i < 8; ++i)
				holdRb.record_render_duration(7'000'000LL, false);
			for (int i = 0; i < 5; ++i)
				holdRb.record_render_duration(40'000'000LL, false);
			UX_CHECK(holdRb.kept_sample_count() == 100u);
			UX_CHECK(holdRb.p95_render_ns() == 7'000'000LL);
			// A normal 3 ms frame holds by 4 ms to line up smoothly with 7 ms rollback frames.
			const int64_t sleep = holdRb.compute_present_hold_sleep_ns(
				1'000'000'000LL, 1'003'000'000LL, holdRb.adaptive_deadline_offset_ns(), PH::kMaxHoldNs);
			UX_CHECK(sleep == 4'000'000LL);
		}

		// (d) Hard <= 8 ms clamp invariant across hostile caps and large targets.
		{
			PH hold;
			hold.set_online(true);
			hold.set_max_hold_ns(50'000'000LL); // hostile > 8 ms cap -> clamped to 8 ms
			UX_CHECK(hold.max_hold_ns() == PH::kMaxHoldNs);
			for (int i = 0; i < 40; ++i)
				hold.record_render_duration(14'000'000LL, false);
			UX_CHECK(hold.target_hold_ns() <= PH::kMaxHoldNs);
			UX_CHECK(PH::clamp_hold_to_slack_ns(15'000'000LL, 25'000'000LL, 15'000'000LL) == PH::kMaxHoldNs);
			const auto envClamp = PH::resolve_cemu_opt_in_policy(true, false, false, 99, "25");
			UX_CHECK(envClamp.enabled && envClamp.cap_ns == PH::kMaxHoldNs);
		}

		// (e) Low-spec GPU / slow-sim backoff (Intel Iris profile: 12..16.5 ms frames):
		// NEVER holds past kMaxAdaptiveDeadlineNs (15.683 ms), leaving >= 1.0 ms before 60 Hz vblank!
		{
			PH iris;
			iris.set_online(true);
			iris.set_max_hold_ns(PH::kMaxHoldNs);
			for (int i = 0; i < 80; ++i)
				iris.record_render_duration(13'000'000LL, false);
			for (int i = 0; i < 20; ++i)
				iris.record_render_duration(15'500'000LL, false);

			const int64_t dueNs = 5'000'000'000LL;
			for (int64_t elapsedMs : { 10LL, 12LL, 13LL, 14LL, 15LL, 16LL, 17LL })
			{
				const int64_t elapsedNs = elapsedMs * 1'000'000LL;
				const int64_t sleepNs = iris.compute_present_hold_sleep_ns(
					dueNs, dueNs + elapsedNs, iris.adaptive_deadline_offset_ns(), PH::kMaxHoldNs);
				UX_CHECK(sleepNs >= 0);
				UX_CHECK(sleepNs <= PH::kMaxHoldNs);
				if (elapsedNs <= PH::kMaxAdaptiveDeadlineNs)
				{
					UX_CHECK(elapsedNs + sleepNs <= PH::kMaxAdaptiveDeadlineNs);
				}
				else
				{
					UX_CHECK(sleepNs == 0);
				}
			}

			// Severely overloaded GPU (median 17 ms > 16.683 ms budget) -> strictly 0 ms hold on EVERY frame!
			PH behind;
			behind.set_online(true);
			behind.set_max_hold_ns(PH::kMaxHoldNs);
			for (int i = 0; i < 40; ++i)
				behind.record_render_duration(17'000'000LL, false);
			UX_CHECK(behind.available_cpu_slack_ns(4'000'000LL) == 0);
			UX_CHECK(behind.compute_present_hold_sleep_ns(dueNs, dueNs + 4'000'000LL, behind.adaptive_deadline_offset_ns(), PH::kMaxHoldNs) == 0);
		}

		// (f) BrawlOnline PresentStats.cpp:708-717 compute-before-record sample order:
		//     A frame arriving on frame 20 (before 20 prior samples exist) MUST compute 0 ms
		//     from the 19-sample prior window and THEN record sample #20; and once warmed up,
		//     a sudden 9 ms rollback frame must not bias its own sleep computation.
		{
			PH seqHold;
			seqHold.set_online(true);
			seqHold.set_max_hold_ns(PH::kMaxHoldNs);
			int64_t smoothed = 0;
			bool primed = false;
			const int64_t baseDue = 10'000'000'000LL;
			for (size_t i = 0; i < PH::kMinSamples; ++i)
			{
				const int64_t d = baseDue + static_cast<int64_t>(i) * PH::kStallRejectNs;
				const int64_t s = seqHold.compute_and_record_present_hold_sleep_ns(
					d, d + 4'000'000LL, smoothed, primed, 1u, PH::kMaxHoldNs);
				// Strictly 0 ms on all 20 warmup frames (prior count was 0..19 < 20).
				UX_CHECK(s == 0);
			}
			UX_CHECK(seqHold.is_warmed_up());
			// Inject 4 genuine 8 ms rollback frames into prior history.
			for (size_t i = 0; i < 4u; ++i)
			{
				const int64_t d = baseDue + static_cast<int64_t>(20u + i) * PH::kStallRejectNs;
				const int64_t s = seqHold.compute_and_record_present_hold_sleep_ns(
					d, d + 8'000'000LL, smoothed, primed, 1u, PH::kMaxHoldNs);
				UX_CHECK(s == 0); // already at/past 4 ms / 8 ms target
			}
			// Next normal 4 ms frame sees the prior 8 ms p95 and holds smoothly without exceeding cap.
			const int64_t dNorm = baseDue + 25LL * PH::kStallRejectNs;
			const int64_t sNorm = seqHold.compute_and_record_present_hold_sleep_ns(
				dNorm, dNorm + 4'000'000LL, smoothed, primed, 1u, PH::kMaxHoldNs);
			UX_CHECK(sNorm > 0 && sNorm <= 4'000'000LL);

			// Sudden 45 ms GPU/driver stall is excluded by #314 stall-reject and never pins hold to 8 ms.
			const int64_t dStall = baseDue + 26LL * PH::kStallRejectNs;
			const int64_t sStall = seqHold.compute_and_record_present_hold_sleep_ns(
				dStall, dStall + 45'000'000LL, smoothed, primed, 1u, PH::kMaxHoldNs);
			UX_CHECK(sStall == 0);
			UX_CHECK(seqHold.p95_render_ns() == 8'000'000LL);

			// (f2) Negative elapsed_ns (future frame_due_ns from cross-thread overwrite or clock skew)
			//      MUST return strictly 0 ns sleep instead of clamping slack to 15.68 ms and slamming +8 ms!
			const int64_t dFuture = baseDue + 28LL * PH::kStallRejectNs;
			const int64_t nowBeforeDue = dFuture - 10'000'000LL; // -10 ms elapsed
			UX_CHECK(seqHold.compute_present_hold_sleep_ns(
				dFuture, nowBeforeDue, smoothed, PH::kMaxHoldNs) == 0);
			const int64_t sNeg = seqHold.compute_and_record_present_hold_sleep_ns(
				dFuture, nowBeforeDue, smoothed, primed, 1u, PH::kMaxHoldNs);
			UX_CHECK(sNeg == 0);

			// (f3) BrawlOnline PresentStats.cpp:712 real CPU throttle slack clamp:
			//      When the CPU thread had 0 throttle slack (slow PC, rollback overrun, catch-up),
			//      PresentHold MUST hold strictly 0 ms even when budget slack looks ample; when
			//      CPU slack is bounded (e.g. 2 ms), hold is clamped strictly <= 2 ms.
			const int64_t dZeroSlack = baseDue + 29LL * PH::kStallRejectNs;
			UX_CHECK(seqHold.compute_present_hold_sleep_ns(
				dZeroSlack, dZeroSlack + 4'000'000LL, 8'000'000LL, PH::kMaxHoldNs,
				PH::kStallRejectNs, /*cpu_throttle_slack_ns=*/0LL) == 0);
			const int64_t sBoundedSlack = seqHold.compute_present_hold_sleep_ns(
				dZeroSlack, dZeroSlack + 4'000'000LL, 8'000'000LL, PH::kMaxHoldNs,
				PH::kStallRejectNs, /*cpu_throttle_slack_ns=*/2'000'000LL);
			UX_CHECK(sBoundedSlack == 2'000'000LL);
		}

		// (f4) Per-presented-frame FIFO due-time & CPU-slack queue isolation + live GPU swap guard:
		//      PPCThread overwriting SetCurrentFrameDueNs(D_{N+1}) on an early prepaid wake MUST
		//      NEVER corrupt Frame N's popped due timestamp or CPU throttle slack on LatteThread.
		{
			Rollback::PresentedFrameTimingQueue q;
			const int64_t dueN = 100'000'000'000LL;
			const int64_t dueN1 = dueN + 16'683'333LL;
			q.Push(dueN, 9'500'000LL);
			Rollback::SetCurrentFrameDueNs(dueN1); // Simulates early prepaid wake for Frame N+1
			Rollback::PresentedFrameTiming popped{};
			UX_CHECK(q.Pop(popped));
			UX_CHECK(popped.frameDueNs == dueN);
			UX_CHECK(popped.cpuThrottleSlackNs == 9'500'000LL);
			UX_CHECK(q.Size() == 0u);
			UX_CHECK(!q.Pop(popped));
			Rollback::SetCurrentFrameDueNs(0LL);

			// Live netplay RestoreToFrame MUST NEVER abort committed live Frame N-1 GPU draws/swaps!
			UX_CHECK(!Rollback::ShouldAbortPendingGpuDrawsOnRestore(/*isLiveNetSession=*/true));
			UX_CHECK(Rollback::ShouldAbortPendingGpuDrawsOnRestore(/*isLiveNetSession=*/false));

			// Lock-free live GPU swap pending lifecycle.
			Rollback::ResetLiveFrameGpuSwapTracking();
			UX_CHECK(!Rollback::HasPendingLiveFrameGpuSwap());
			Rollback::MarkLiveFrameGpuSwapped();
			UX_CHECK(Rollback::HasPendingLiveFrameGpuSwap());
			Rollback::NotifyLattePublishedLiveFrame();
			UX_CHECK(!Rollback::HasPendingLiveFrameGpuSwap());
		}

		// (g) Legacy <PresentHoldMs> / v0.3.32 <OnlinePresentHoldMs>-1 -> safe opt-in Off (0) migration:
		//     - Absent / 0 / v0.3.32 auto-written -1 -> 0 (Off, safe default on VSync=0 displays).
		//     - Explicit positive user cap (1..8, or legacy >8 clamped to 8) -> preserved!
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(false, 0, 0) == 0);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(false, -1, -5) == 0);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(false, 0, 4) == 4);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(false, 0, 120) == 8);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(true, 0, 0) == 0);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(true, -1, 0) == 0);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(true, 6, 0) == 6);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(true, 99, 0) == 8);
		UX_CHECK(PH::resolve_config_preset_with_legacy_migration(true, -99, 0) == 0);

		// 11. Fast-GPU ordering regression: BeginLiveNetPresentedFrame() at live-frame begin
		//     (strictly before guest GX2SwapScanBuffers) guarantees that when LatteThread
		//     finishes swapping BEFORE PPCThread reaches saveFrameSlotImpl(), the FIFO never
		//     shifts +1 frame behind or saturates, and HasPendingLiveFrameGpuSwap() returns false.
		{
			Rollback::ResetPresentedFrameTimings();
			Rollback::ResetLiveFrameGpuSwapTracking();
			for (int i = 0; i < 64; ++i)
			{
				const int64_t dueNs = 5'000'000'000LL + static_cast<int64_t>(i) * 16'683'333LL;
				const int64_t slackNs = 4'200'000LL + static_cast<int64_t>(i) * 1'000LL;
				// PPCThread starts live frame i before guest GX2SwapScanBuffers
				Rollback::BeginLiveNetPresentedFrame(dueNs, slackNs);
				UX_CHECK(Rollback::HasPendingLiveFrameGpuSwap());
				// Fast GPU: LatteThread completes SwapBuffers() BEFORE PPCThread finishes saveFrameSlotImpl()
				Rollback::PresentedFrameTiming popped{};
				UX_CHECK(Rollback::PopPresentedFrameTiming(popped));
				UX_CHECK(popped.frameDueNs == dueNs);
				UX_CHECK(popped.cpuThrottleSlackNs == slackNs);
				Rollback::NotifyLattePublishedLiveFrame();
				// PPCThread enters PaceAndSampleSubframe(): zero stale FIFO entries, zero false pending!
				UX_CHECK(!Rollback::HasPendingLiveFrameGpuSwap());
				UX_CHECK(Rollback::PresentedFrameTimingQueueInstance().Size() == 0u);
			}
			// Slow GPU: LatteThread has NOT finished frame N when PPCThread checks pending swap
			Rollback::BeginLiveNetPresentedFrame(9'000'000'000LL, 3'000'000LL);
			UX_CHECK(Rollback::HasPendingLiveFrameGpuSwap());
			Rollback::PresentedFrameTiming slowPop{};
			UX_CHECK(Rollback::PopPresentedFrameTiming(slowPop));
			UX_CHECK(slowPop.frameDueNs == 9'000'000'000LL);
			Rollback::NotifyLattePublishedLiveFrame();
			UX_CHECK(!Rollback::HasPendingLiveFrameGpuSwap());
			Rollback::ResetPresentedFrameTimings();
			Rollback::ResetLiveFrameGpuSwapTracking();
		}

		// 12. InputPollPacer::Reconfigure() MUST preserve shutdown Cancel() state and never
		//     reset m_canceled=false or block WaitUntilSteadyUs() after Cancel().
		{
			InputPollPacer pacer(InputPollTimerMode::ForceStandardWaitable);
			pacer.Cancel();
			pacer.Reconfigure(InputPollTimerMode::Auto);
			std::atomic<bool> shutdownFlag{ false };
			const uint64_t farFutureUs = InputPollPacer::SteadyNowUs() + 5'000'000ull;
			UX_CHECK(!pacer.WaitUntilSteadyUs(farFutureUs, &shutdownFlag));
		}

		// 13. Presented-frame survival & swap-cadence telemetry (Gate #1):
		//     Tracks real liveSimFrames, liveSwapsPublished, liveSwapsPresented, liveSwapsAborted,
		//     presentHoldNegElapsed, and presentIntervalMs(p50/p95/p99/max) in [RollbackPerf].
		{
			Rollback::LivePresentTelemetryTracker tracker;
			int64_t tNs = 10'000'000'000LL;
			for (int i = 0; i < 120; ++i)
			{
				tracker.RecordLiveSimFrame();
				tracker.RecordLiveSwapPublished();
				tracker.RecordLiveSwapPresented(tNs);
				tNs += 16'683'333LL;
			}
			const auto cleanSnap = tracker.Snapshot();
			UX_CHECK(cleanSnap.liveSimFrames == 120ull);
			UX_CHECK(cleanSnap.liveSwapsPublished == 120ull);
			UX_CHECK(cleanSnap.liveSwapsPresented == 120ull);
			UX_CHECK(cleanSnap.liveSwapsAborted == 0ull);
			UX_CHECK(cleanSnap.presentHoldNegElapsed == 0ull);
			UX_CHECK(cleanSnap.presentIntervalSamples == 119u);
			UX_CHECK(cleanSnap.presentIntervalP50Ms >= 16.5 && cleanSnap.presentIntervalP50Ms <= 16.9);
			UX_CHECK(cleanSnap.presentIntervalP99Ms <= 17.5);

			Rollback::RollbackPerfSnapshot perf{};
			perf.frameSamples = 120ull;
			perf.frameWallP50Ms = 16.7;
			perf.frameWallP95Ms = 17.0;
			perf.frameWallP99Ms = 17.2;
			perf.frameWallMaxMs = 17.5;
			perf.liveSimFrames = cleanSnap.liveSimFrames;
			perf.liveSwapsPublished = cleanSnap.liveSwapsPublished;
			perf.liveSwapsPresented = cleanSnap.liveSwapsPresented;
			perf.liveSwapsAborted = cleanSnap.liveSwapsAborted;
			perf.presentHoldNegElapsed = cleanSnap.presentHoldNegElapsed;
			perf.presentIntervalSamples = cleanSnap.presentIntervalSamples;
			perf.presentIntervalP50Ms = cleanSnap.presentIntervalP50Ms;
			perf.presentIntervalP95Ms = cleanSnap.presentIntervalP95Ms;
			perf.presentIntervalP99Ms = cleanSnap.presentIntervalP99Ms;
			perf.presentIntervalMaxMs = cleanSnap.presentIntervalMaxMs;
			const std::string line = Rollback::FormatRollbackPerfLine(0, perf);
			UX_CHECK(line.find("liveSimFrames=120 ") != std::string::npos);
			UX_CHECK(line.find("liveSwapsPublished=120 ") != std::string::npos);
			UX_CHECK(line.find("liveSwapsPresented=120 ") != std::string::npos);
			UX_CHECK(line.find("liveSwapsAborted=0 ") != std::string::npos);
			UX_CHECK(line.find("presentHoldNegElapsed=0 ") != std::string::npos);
			UX_CHECK(line.find("presentIntervalMs(p50=") != std::string::npos);
			UX_CHECK(line.find(" n=119)") != std::string::npos);

			// Reset clears everything cleanly and a simulated v0.3.32 failure (dropped swaps +
			// negative elapsed_ns + alternating 24ms/9ms cadence) surfaces loudly in every field.
			tracker.Reset();
			const auto emptySnap = tracker.Snapshot();
			UX_CHECK(emptySnap.liveSimFrames == 0ull);
			UX_CHECK(emptySnap.liveSwapsPresented == 0ull);
			UX_CHECK(emptySnap.presentIntervalSamples == 0u);

			int64_t badNs = 20'000'000'000LL;
			for (int i = 0; i < 100; ++i)
			{
				tracker.RecordLiveSimFrame();
				if (i % 3 == 0)
				{
					tracker.RecordLiveSwapAborted();
					tracker.RecordPresentHoldNegElapsed();
					continue;
				}
				tracker.RecordLiveSwapPublished();
				tracker.RecordLiveSwapPresented(badNs);
				badNs += (i % 2 == 0) ? 24'600'000LL : 9'000'000LL;
			}
			const auto badSnap = tracker.Snapshot();
			UX_CHECK(badSnap.liveSimFrames == 100ull);
			UX_CHECK(badSnap.liveSwapsAborted == 34ull);
			UX_CHECK(badSnap.presentHoldNegElapsed == 34ull);
			UX_CHECK(badSnap.liveSwapsPresented == 66ull);
			UX_CHECK(badSnap.presentIntervalP99Ms >= 24.0);
		}

		// 14. SubframeSelfTestCore harness LRAS pad_set override exclusion:
		//     External harness pad_set (e.g. L+R+A+START match-end abort) overlapping a synthetic
		//     BTN_B/BTN_X/BTN_Z tap must neither falsify tapsCaptured nor cause a false tapsDropped,
		//     while a genuinely dropped non-overridden tap still increments tapsDropped == 1.
		{
			using Clock = Rollback::SubframeSelfTestCore::Clock;
			Rollback::SubframeSelfTestCore core;
			Rollback::SubframeSelfTestConfig cfg{};
			cfg.mode = Rollback::SubframeSelfTestMode::Gc1000Hz;
			cfg.seed = 0u;
			core.Reset(cfg);
			const int64_t t0Ns = 1'000'000'000LL;
			// Anchor frameSeq=1 at t0Ns, then advance to frameSeq=5 (slot 5 -> BTN_B tap at +8 ms)
			(void)core.Step1000Hz(Clock::time_point(std::chrono::nanoseconds(t0Ns)), t0Ns, true);
			const int64_t f5DueNs = t0Ns + 4LL * 16'683'000LL;
			const int64_t tap1StartNs = f5DueNs + 8'000'000LL;
			(void)core.Step1000Hz(Clock::time_point(std::chrono::nanoseconds(tap1StartNs)), f5DueNs, true);
			// Harness LRAS override straddles the BTN_B tap window (+5 ms inside tap)
			core.NotifyHarnessOverrideFrame(tap1StartNs + 5'000'000LL);
			// Advance to frameSeq=9 (slot 9 -> BTN_X tap at +12 ms) and genuinely drop it
			const int64_t f9DueNs = t0Ns + 8LL * 16'683'000LL;
			const int64_t tap2StartNs = f9DueNs + 12'000'000LL;
			(void)core.Step1000Hz(Clock::time_point(std::chrono::nanoseconds(tap2StartNs)), f9DueNs, true);
			GameCube::PadStatus neutralPad = GameCube::PadStatus::Neutral();
			core.ObserveCommittedLocalInput(tap2StartNs + 5'000'000LL, neutralPad);
			const auto snap = core.FinalizeAndSnapshot();
			UX_CHECK(snap.tapsInjected == 1ull);
			UX_CHECK(snap.tapsCaptured == 0ull);
			UX_CHECK(snap.tapsDropped == 1ull);
		}

		std::printf("[OK] TestAdaptivePresentHoldPacingAndBackoff\n");
	}

	// =========================================================================
	// 5. Post-Mortem Gate #2: Asymmetric Hitching / 58 FPS Peer Wall-Guard Stress Test
	//    Proves that against a remote peer hitching to 58.0 FPS for 5.0 seconds
	//    while local runs 60.0 FPS (40 ms RTT), wiiunet's gentle -1.5% wall-guard
	//    keeps local strictly within the 8-frame rollback window with stalls == 0
	//    and slowPacePct == 0.0%, and over 12.0 seconds of VSync-locked 60 FPS peer
	//    recovery, frames_ahead() recovers cleanly (does NOT stay trapped at maxAhead = 4.00!).
	// =========================================================================
	void TestAsymmetricHitching58FpsPeerWallGuardRecovery()
	{
		using namespace wiiunet;
		using namespace wiiunet::smash4;

		constexpr uint64_t kNominalPeriodUs = 16683ull; // 59.94 FPS
		constexpr uint64_t kHitch58FpsPeriodUs = 17241ull; // 58.00 FPS (~3.34% slower than 60 FPS)
		constexpr uint64_t kOneWayLatencyUs = 20000ull; // 40 ms RTT
		constexpr int32_t kWarmupFrames = 180;          // 3.0 s clean 60 FPS startup
		constexpr int32_t kHitchEndRemoteFrame = 470;   // 5.0 s at 58 FPS (290 frames; without wall-guard drifts >8f & stalls!)
		constexpr int32_t kRecoveryEndRemoteFrame = 1190; // 12.0 s back at VSync-locked 60 FPS

		SessionConfig cfg0{};
		cfg0.session_id = 0x34474C52u;
		cfg0.local_slot = 0;
		cfg0.num_players = 2;
		cfg0.local_delay = 2;
		cfg0.max_rollback = 8;
		cfg0.input_size = kSmash4InputSize;
		cfg0.classifier = &smash4_hpad_classifier();
		cfg0.enable_time_sync = true;
		cfg0.enable_peer_follow = true;
		cfg0.enable_early_inputs = true;
		cfg0.enable_early_piggyback = true;
		cfg0.enable_input_compression = true;
		cfg0.enable_packet_bundling = true;

		SessionConfig cfg1 = cfg0;
		cfg1.local_slot = 1;

		RollbackSession s0(cfg0);
		RollbackSession s1(cfg1);
		s0.set_all_peer_capabilities(kWireCapAll);
		s1.set_all_peer_capabilities(kWireCapAll);

		struct InFlight
		{
			uint64_t deliverUs = 0ull;
			int srcSlot = 0;
			int dstSlot = 0;
			FixedDatagram dgram{};
		};
		std::vector<InFlight> wire;
		wire.reserve(256u);
		std::array<FixedDatagram, 64> outBuf{};

		uint64_t nextTickUs[2] = { kNominalPeriodUs, kNominalPeriodUs };
		uint64_t localFrames = 0ull;
		uint64_t localStalls = 0ull;
		uint64_t localSlowPaceFrames = 0ull;
		uint64_t wallGuardEngagedFrames = 0ull;
		int32_t maxPaceDeltaUs = 0;
		float peakAheadDuringHitch = 0.0f;
		int32_t peakGapDuringHitch = 0;
		float finalWindowMaxAhead = 0.0f;
		float finalAhead = 0.0f;
		int32_t finalWindowMaxPaceDeltaUs = 0;

		auto deliverDue = [&](uint64_t nowUs) {
			size_t writeIdx = 0u;
			for (size_t i = 0u; i < wire.size(); ++i)
			{
				if (wire[i].deliverUs <= nowUs)
				{
					RollbackSession& dst = (wire[i].dstSlot == 0) ? s0 : s1;
					(void)dst.on_packet_received(wire[i].dgram.span(), wire[i].deliverUs, wire[i].srcSlot);
				}
				else
				{
					if (writeIdx != i)
						wire[writeIdx] = wire[i];
					++writeIdx;
				}
			}
			wire.resize(writeIdx);
		};

		auto drainToWire = [&](RollbackSession& src, int srcSlot, uint64_t nowUs) {
			const size_t n = src.poll_outgoing(outBuf);
			for (size_t i = 0u; i < n; ++i)
			{
				InFlight pkt{};
				pkt.deliverUs = nowUs + kOneWayLatencyUs;
				pkt.srcSlot = srcSlot;
				pkt.dstSlot = 1 - srcSlot;
				pkt.dgram = outBuf[i];
				wire.push_back(pkt);
			}
		};

		while (s1.current_frame() < kRecoveryEndRemoteFrame)
		{
			const int peer = (nextTickUs[0] <= nextTickUs[1]) ? 0 : 1;
			const uint64_t nowUs = nextTickUs[peer];
			deliverDue(nowUs);

			RollbackSession& sess = (peer == 0) ? s0 : s1;
			Smash4Pad pad{};
			const int32_t f = sess.current_frame();
			pad.buttons = ((f % 17) == 0) ? kBtnA : 0u;
			pad.sx = static_cast<int8_t>(((f % 24) < 12) ? 40 : -40);
			const InputBlob blob = pack_smash4_blob(pad);

			(void)sess.submit_local_input(blob, nowUs);
			sess.tick_network(nowUs);
			const StepPlan plan = sess.plan_step(nowUs, /*allow_advance=*/true);
			drainToWire(sess, peer, nowUs);

			const int32_t paceDeltaUs = sess.recommended_pace_delta_us();
			const int hardSyncStall = sess.recommended_hard_sync_stall_frames();
			const bool discreteCatchup = sess.consume_discrete_catchup_frame();
			const bool followingNow = sess.following_peer();
			const double speedScaleNow = sess.recommended_speed_scale();

			if (peer == 0)
			{
				++localFrames;
				if (plan.stalled)
					++localStalls;
				const double audioSlowRate = Rollback::ResolveHostAudioSlowPaceRate(
					followingNow, speedScaleNow, sess.local_behind(), sess.local_estimated_fps(), kNominalPeriodUs);
				if ((followingNow && speedScaleNow < 0.999) || audioSlowRate < 0.999)
					++localSlowPaceFrames;
				if (paceDeltaUs > 83)
					++wallGuardEngagedFrames;
				maxPaceDeltaUs = std::max(maxPaceDeltaUs, paceDeltaUs);

				const float aheadNow = sess.frames_ahead();
				const int32_t confNow = sess.confirmed_frame();
				const int32_t gapNow = (confNow >= 0) ? (sess.current_frame() - confNow) : 0;

				if (s1.current_frame() >= kWarmupFrames && s1.current_frame() < kHitchEndRemoteFrame)
				{
					peakAheadDuringHitch = std::max(peakAheadDuringHitch, aheadNow);
					peakGapDuringHitch = std::max(peakGapDuringHitch, gapNow);
				}
				if (s1.current_frame() >= kRecoveryEndRemoteFrame - 120)
				{
					finalWindowMaxAhead = std::max(finalWindowMaxAhead, aheadNow);
					finalWindowMaxPaceDeltaUs = std::max(finalWindowMaxPaceDeltaUs, paceDeltaUs);
					finalAhead = aheadNow;
				}

				const uint64_t periodUs = Rollback::ComputePacedFramePeriodUs(
					kNominalPeriodUs, followingNow, speedScaleNow, paceDeltaUs, hardSyncStall, discreteCatchup);
				nextTickUs[0] = nowUs + std::max<uint64_t>(periodUs, 1000ull);
			}
			else
			{
				const int32_t remFrame = s1.current_frame();
				if (remFrame >= kWarmupFrames && remFrame < kHitchEndRemoteFrame)
				{
					// Remote peer is throttled to 58.0 FPS during the 7.0 s hitch window.
					nextTickUs[1] = nowUs + kHitch58FpsPeriodUs;
				}
				else if (remFrame >= kHitchEndRemoteFrame)
				{
					// Remote peer recovers to VSync-locked 60.0 FPS (cannot run faster than 60 FPS):
					// local's wall-guard + drift pacing MUST drain ahead cleanly rather than staying
					// pinned at maxAhead = 4.00!
					nextTickUs[1] = nowUs + kNominalPeriodUs;
				}
				else
				{
					const uint64_t periodUs = Rollback::ComputePacedFramePeriodUs(
						kNominalPeriodUs, followingNow, speedScaleNow, paceDeltaUs, hardSyncStall, discreteCatchup);
					nextTickUs[1] = nowUs + std::max<uint64_t>(periodUs, 1000ull);
				}
			}
		}

		const double slowPacePct = (localFrames > 0ull)
			? (100.0 * static_cast<double>(localSlowPaceFrames) / static_cast<double>(localFrames))
			: 0.0;

		// Hard Gate #2 invariants:
		// 1) Zero stalls across the entire 7s 58-FPS hitch + 8s recovery window.
		UX_CHECK(localStalls == 0ull);
		// 2) Zero slow-motion audio/video pacing (slowPacePct == 0.0%).
		UX_CHECK(localSlowPaceFrames == 0ull);
		UX_CHECK(slowPacePct == 0.0);
		// 3) Wall-guard actually engaged during the sustained 58 FPS hitch, bounded <= +250 us/f (-1.5%).
		UX_CHECK(wallGuardEngagedFrames > 0ull);
		UX_CHECK(maxPaceDeltaUs <= 250);
		// 4) Stayed strictly within the 8-frame rollback window throughout the hitch (stalls == 0).
		UX_CHECK(peakAheadDuringHitch <= 4.01f);
		UX_CHECK(peakGapDuringHitch <= cfg0.max_rollback);
		// 5) After the remote peer recovered to VSync-locked 60 FPS, local recovered cleanly
		//    and did NOT remain trapped at maxAhead = 4.00!
		UX_CHECK(finalWindowMaxAhead < 2.0f);
		UX_CHECK(finalAhead < 1.5f);
		UX_CHECK(finalWindowMaxPaceDeltaUs <= 83);

		std::printf("[OK] TestAsymmetricHitching58FpsPeerWallGuardRecovery (stalls=%llu slowPacePct=%.1f%% wallGuardFrames=%llu peakAhead=%.2f peakGap=%d finalAhead=%.2f final2sMaxAhead=%.2f)\n",
			static_cast<unsigned long long>(localStalls),
			slowPacePct,
			static_cast<unsigned long long>(wallGuardEngagedFrames),
			peakAheadDuringHitch,
			peakGapDuringHitch,
			finalAhead,
			finalWindowMaxAhead);
	}

	// 6. Deterministic 56-60 ms RTT + 1f fixed + 15 rb/sec + 4.5 ms resim + 100 ms peer hitch
	//    + 5f startup skew pacing simulation:
	//    (a) 0 single-shot >35 ms HardTimeSync freezes (vs 67-84 ms baseline),
	//    (b) dramatic reduction in 20ms/13ms sawtooth, <14.5ms short frames, p2p99, h20, and pp99
	//        at both default OnlinePresentHoldMs=0 and opt-in OnlinePresentHoldMs=4,
	//    (c) 0 added rollback depth and 0 added latency on clean frames.
	void TestFixed1fHighRttPacingSawtoothAndStartupHardSync()
	{
		using namespace wiiunet;
		using namespace wiiunet::smash4;
		using PH = cafe::host::PresentHold;

		constexpr uint64_t kBaseUs = 16'683ull;

		auto percentileMs = [](std::vector<double> vals, double q) -> double {
			if (vals.empty()) return 0.0;
			std::sort(vals.begin(), vals.end());
			const size_t idx = std::min(vals.size() - 1u, static_cast<size_t>(q * static_cast<double>(vals.size() - 1u)));
			return vals[idx];
		};

		// Part A: Startup HardTimeSync 2-peer simulation with 5f initial skew + 110 ms early peer hitch.
		// Verify legacy multi-frame HardTimeSync produces a >= 66 ms freeze while the fixed path
		// caps every single HardTimeSync frame strictly <= 33.4 ms (< 35 ms) and converges cleanly.
		{
			auto runStartup = [&](bool simulateLegacy5fCap) -> std::pair<uint64_t, float> {
				SessionConfig cfg0{};
				cfg0.session_id = 0x70010001u;
				cfg0.num_players = 2;
				cfg0.local_slot = 0;
				cfg0.local_delay = 1;
				cfg0.max_rollback = 8;
				cfg0.input_size = kSmash4InputSize;
				cfg0.enable_time_sync = true;

				SessionConfig cfg1 = cfg0;
				cfg1.local_slot = 1;
				cfg1.local_delay = 2;

				RollbackSession s0(cfg0);
				RollbackSession s1(cfg1);

				struct Pkt { uint64_t deliverUs; int dst; size_t len; std::array<uint8_t, kMaxDatagramBytes> data; };
				std::vector<Pkt> wire;
				std::array<FixedDatagram, 64> outBuf{};
				auto flush = [&](RollbackSession& src, int srcIdx, uint64_t nowUs) {
					const size_t n = src.poll_outgoing(outBuf);
					for (size_t i = 0; i < n; ++i)
					{
						Pkt p{};
						p.deliverUs = nowUs + 29'000ull; // 58 ms RTT
						p.dst = 1 - srcIdx;
						p.len = outBuf[i].len;
						std::memcpy(p.data.data(), outBuf[i].bytes.data(), p.len);
						wire.push_back(p);
					}
				};
				auto deliver = [&](int dst, uint64_t nowUs) {
					RollbackSession& d = (dst == 0) ? s0 : s1;
					size_t w = 0;
					for (size_t i = 0; i < wire.size(); ++i)
					{
						if (wire[i].dst == dst && wire[i].deliverUs <= nowUs)
							(void)d.on_packet_received(std::span<const uint8_t>(wire[i].data.data(), wire[i].len), nowUs);
						else
						{
							if (w != i) wire[w] = wire[i];
							++w;
						}
					}
					wire.resize(w);
				};

				uint64_t nextDue[2]{ 1'000'000ull, 1'000'000ull + 5ull * kBaseUs };
				uint64_t maxSingleHardSyncPeriodUs = 0ull;
				bool injectedEarlyHitch = false;
				for (int iter = 0; iter < 8000 && s0.current_frame() < 150; ++iter)
				{
					const int i = (nextDue[0] <= nextDue[1]) ? 0 : 1;
					const uint64_t now = nextDue[i];
					deliver(i, now);
					RollbackSession& s = (i == 0) ? s0 : s1;
					s.tick_network(now);
					flush(s, i, now);
					Smash4Pad pad{};
					pad.buttons = ((s.current_frame() % 9) == 0) ? kBtnA : 0u;
					(void)s.submit_local_input(pack_smash4_blob(pad), now);
					flush(s, i, now);
					const StepPlan plan = s.plan_step(now, true);
					flush(s, i, now);
					if (plan.stalled)
					{
						nextDue[i] = now + 2'000ull;
						continue;
					}
					const float aheadNow = s.frames_ahead();
					int hardStall = s.recommended_hard_sync_stall_frames();
					const bool disc = (hardStall <= 0) && s.consume_discrete_catchup_frame();
					const int32_t dp = s.recommended_pace_delta_us();
					uint64_t periodUs = Rollback::ComputePacedFramePeriodUs(
						kBaseUs, s.following_peer(), s.recommended_speed_scale(), dp, hardStall, disc);
					if (simulateLegacy5fCap && i == 0 && s.current_frame() == 30 && aheadNow > 1.25f)
					{
						const int legacyExtra = std::clamp(static_cast<int>(std::floor(aheadNow)), 1, 5);
						periodUs = kBaseUs * static_cast<uint64_t>(1 + legacyExtra);
					}
					if (i == 0 && hardStall > 0)
						maxSingleHardSyncPeriodUs = std::max(maxSingleHardSyncPeriodUs, periodUs);
					if (i == 1 && !injectedEarlyHitch && s.current_frame() >= 18)
					{
						injectedEarlyHitch = true;
						nextDue[1] = now + kBaseUs + 110'000ull; // 110 ms peer freeze
					}
					else if (periodUs == 0ull)
					{
						nextDue[i] = now + 4'000ull;
					}
					else
					{
						nextDue[i] += periodUs;
						if (now > nextDue[i] + kBaseUs) nextDue[i] = now;
					}
				}
				return { maxSingleHardSyncPeriodUs, s0.frames_ahead() };
			};

			const auto [legacyMaxUs, legacyAhead] = runStartup(/*simulateLegacy5fCap=*/true);
			const auto [fixedMaxUs, fixedAhead] = runStartup(/*simulateLegacy5fCap=*/false);
			(void)legacyAhead;
			UX_CHECK(legacyMaxUs >= 66'000ull); // Legacy hit 67-84 ms freeze!
			UX_CHECK(fixedMaxUs > 0ull && fixedMaxUs <= 34'000ull); // Fixed strictly <= 33.4 ms (< 35 ms)!
			UX_CHECK(std::abs(fixedAhead) <= 1.0f);
			std::printf("  [pacing-sim-hardsync] legacyMax=%.1fms fixedMax=%.1fms fixedFinalAhead=%.2f\n",
				static_cast<double>(legacyMaxUs) / 1000.0,
				static_cast<double>(fixedMaxUs) / 1000.0,
				static_cast<double>(fixedAhead));
		}

		// Part B: Steady 58 ms RTT + 5 ms jitter + 1f fixed + ~15 rb/sec + 4.5 ms resim
		//         + 100 ms mid-match peer hitch simulation (7200 frames = 2 min).
		struct SawtoothSimMetrics
		{
			double fps = 0.0;
			double pp01 = 0.0;
			double pp95 = 0.0;
			double pp99 = 0.0;
			double p2p99 = 0.0;
			uint64_t h20 = 0;
			uint64_t short145 = 0;
			uint64_t sawtoothPairs = 0;
			uint64_t prepaidOverruns = 0;
			uint64_t nonPrepaidRbs = 0;
			uint64_t totalRbs = 0;
			double avgDepth = 0.0;
			uint64_t negElapsed = 0;
			double avgHoldMs = 0.0;
		};

		auto runSawtoothSim = [&](bool useFixedPacing, double presentHoldCapMs, bool cleanNoRollbacks) -> SawtoothSimMetrics {
			constexpr int kFrames = 7200;
			constexpr double kOwdMeanUs = 29'000.0; // 58 ms RTT
			constexpr double kJitterUs = 5'000.0;
			constexpr double kSimMeanUs = 4'500.0;
			constexpr double kSimStdUs = 550.0;
			constexpr double kResim1fUs = 4'200.0;
			constexpr double kResimExtraUs = 2'200.0;
			constexpr double kGpuUs = 1'000.0;

			uint64_t rng = 0x00000042ABCDEF01ull;
			auto rand01 = [&]() -> double {
				rng ^= rng << 13;
				rng ^= rng >> 7;
				rng ^= rng << 17;
				return static_cast<double>((rng >> 11) & ((1ull << 53) - 1ull)) / static_cast<double>(1ull << 53);
			};
			auto randGauss = [&](double mean, double stddev) -> double {
				double s = 0.0;
				for (int k = 0; k < 12; ++k) s += rand01();
				return mean + (s - 6.0) * stddev;
			};

			std::vector<bool> pktChanged(static_cast<size_t>(kFrames + 16), false);
			std::vector<uint64_t> pktArrivalUs(static_cast<size_t>(kFrames + 16), 0ull);
			for (int k = 0; k < kFrames + 16; ++k)
			{
				pktChanged[static_cast<size_t>(k)] = !cleanNoRollbacks && (rand01() < 0.28);
				const double sendT = static_cast<double>(k) * static_cast<double>(kBaseUs);
				double j = randGauss(0.0, kJitterUs * 0.75);
				j = std::clamp(j, -kOwdMeanUs * 0.35, kJitterUs * 3.5);
				const double arr = std::max(0.0, sendT + kOwdMeanUs + j);
				pktArrivalUs[static_cast<size_t>(k)] = static_cast<uint64_t>(std::llround(arr));
			}

			uint64_t nextWallUs = 0ull;
			uint64_t overrunDebtUs = 0ull;
			uint64_t nonPrepaidLiveStartUs = 0ull;
			uint64_t prevLiveFinishUs = 0ull;
			uint64_t prevGpuDoneUs = 0ull;
			bool hasPrevPresent = false;
			uint64_t prevPresentUs = 0ull;
			int confirmed = -1;
			double emaBurstMs = 4.5;

			PH ph{};
			const int64_t phCapNs = static_cast<int64_t>(std::llround(presentHoldCapMs * 1'000'000.0));
			if (phCapNs > 0)
			{
				ph.set_online(true);
				ph.set_max_hold_ns(phCapNs);
			}
			int64_t smoothedHoldNs = 0;
			bool holdPrimed = false;

			std::vector<double> presentIntervalsMs;
			std::vector<double> p2pJumpsMs;
			presentIntervalsMs.reserve(static_cast<size_t>(kFrames));
			p2pJumpsMs.reserve(static_cast<size_t>(kFrames));
			SawtoothSimMetrics m{};
			uint64_t totalRbDepth = 0ull;
			double totalHoldMs = 0.0;

			auto findEarliestMispredUpTo = [&](int curF, uint64_t tUs) -> int {
				for (int k = confirmed + 1; k < curF; ++k)
				{
					if (pktArrivalUs[static_cast<size_t>(k)] <= tUs)
					{
						if (pktChanged[static_cast<size_t>(k)])
							return k;
					}
					else
					{
						break;
					}
				}
				return -1;
			};
			auto advanceConfirmedUpTo = [&](int curF, uint64_t tUs) {
				while (confirmed + 1 < curF && pktArrivalUs[static_cast<size_t>(confirmed + 1)] <= tUs)
					++confirmed;
			};

			for (int f = 0; f < kFrames; ++f)
			{
				uint64_t periodUs = kBaseUs;
				if (useFixedPacing)
				{
					if (nonPrepaidLiveStartUs > nextWallUs)
					{
						const uint64_t shiftUs = nonPrepaidLiveStartUs - nextWallUs;
						if (shiftUs <= kBaseUs)
						{
							const uint64_t absorbed = Rollback::AbsorbOverrunRecoveryDebtUs(overrunDebtUs, shiftUs, kBaseUs);
							nextWallUs += absorbed;
						}
					}
					nonPrepaidLiveStartUs = 0ull;
					if (overrunDebtUs > 0ull)
						periodUs = Rollback::ApplyOverrunRecoverySlewUs(periodUs, kBaseUs, 0, overrunDebtUs);
				}

				uint64_t dueUs = nextWallUs + periodUs;
				if (prevLiveFinishUs > dueUs + kBaseUs)
				{
					dueUs = prevLiveFinishUs;
					overrunDebtUs = 0ull;
				}

				uint64_t liveStartUs = std::max(dueUs, prevLiveFinishUs);
				uint64_t effectiveDueUs = dueUs;
				uint64_t scheduledDueUs = dueUs;
				bool prepaidRan = false;
				uint64_t resimUs = 0ull;
				uint64_t nonPrepaidRbUs = 0ull;
				const uint64_t simUs = static_cast<uint64_t>(
					std::llround(std::clamp(randGauss(kSimMeanUs, kSimStdUs), 2500.0, 9000.0)));

				// Discrete high-res polling loop matching PaceAndSampleSubframe
				uint64_t tPoll = prevLiveFinishUs;
				uint64_t wakeT = 0ull;
				int trigDepth = 0;
				while (tPoll + 500ull < dueUs)
				{
					if (tPoll >= prevGpuDoneUs)
					{
						const int earliest = findEarliestMispredUpTo(f, tPoll);
						if (earliest >= 0)
						{
							wakeT = tPoll;
							trigDepth = f - earliest;
							break;
						}
					}
					const uint64_t rem = dueUs - tPoll;
					const uint64_t slice = useFixedPacing
						? Rollback::ResolvePacingPollSliceUs(rem, true, emaBurstMs, /*highResTimer=*/true)
						: ((rem > 1000ull) ? std::min<uint64_t>(rem - 500ull, 1000ull) : 0ull);
					if (slice == 0ull)
						break;
					tPoll += slice;
				}

				if (trigDepth > 0 && (dueUs > wakeT + 500ull))
				{
					prepaidRan = true;
					++m.totalRbs;
					totalRbDepth += static_cast<uint64_t>(trigDepth);
					advanceConfirmedUpTo(f, wakeT);
					resimUs = static_cast<uint64_t>(std::llround(std::max(
						1800.0, randGauss(kResim1fUs + static_cast<double>(trigDepth - 1) * kResimExtraUs, 400.0))));
					emaBurstMs = std::clamp(emaBurstMs * 0.85 + (static_cast<double>(resimUs) / 1000.0) * 0.15, 2.0, 15.5);
					const uint64_t resimDoneUs = wakeT + resimUs;
					if (resimDoneUs > dueUs)
					{
						++m.prepaidOverruns;
						if (useFixedPacing)
						{
							const auto rec = Rollback::ResolvePrepaidDeferredDueUs(
								resimDoneUs, dueUs, kBaseUs, 0, 0, overrunDebtUs);
							if (rec.severeClamp)
								overrunDebtUs = 0ull;
							else
								overrunDebtUs += rec.addedOverrunDebtUs;
							effectiveDueUs = rec.nextFrameWallUs;
							scheduledDueUs = rec.scheduledDueUs;
						}
						else
						{
							// Legacy hard-anchored behavior
							effectiveDueUs = ((resimDoneUs - dueUs) > kBaseUs) ? resimDoneUs : dueUs;
							scheduledDueUs = effectiveDueUs;
						}
						liveStartUs = resimDoneUs;
					}
					else
					{
						effectiveDueUs = dueUs;
						scheduledDueUs = dueUs;
						liveStartUs = dueUs;
					}
				}

				const int remEarliest = findEarliestMispredUpTo(f, liveStartUs);
				if (remEarliest >= 0)
				{
					const int depth2 = f - remEarliest;
					++m.nonPrepaidRbs;
					++m.totalRbs;
					totalRbDepth += static_cast<uint64_t>(depth2);
					advanceConfirmedUpTo(f, liveStartUs);
					nonPrepaidRbUs = static_cast<uint64_t>(std::llround(std::max(
						1800.0, randGauss(kResim1fUs + static_cast<double>(depth2 - 1) * kResimExtraUs, 400.0))));
					if (useFixedPacing)
						nonPrepaidLiveStartUs = liveStartUs + nonPrepaidRbUs;
				}
				else
				{
					advanceConfirmedUpTo(f, liveStartUs);
				}

				const uint64_t simStartUs = liveStartUs + nonPrepaidRbUs;
				const uint64_t liveFinishUs = simStartUs + simUs;
				const uint64_t gpuDoneUs = liveFinishUs + static_cast<uint64_t>(kGpuUs);

				if (gpuDoneUs < scheduledDueUs)
					++m.negElapsed;

				uint64_t presentUs = gpuDoneUs;
				if (phCapNs > 0)
				{
					const int64_t dueNs = static_cast<int64_t>(scheduledDueUs) * 1000LL;
					const int64_t nowNs = static_cast<int64_t>(gpuDoneUs) * 1000LL;
					const uint64_t rawSlackUs = (dueUs > prevLiveFinishUs + (prepaidRan ? resimUs : 0ull))
						? (dueUs - prevLiveFinishUs - (prepaidRan ? resimUs : 0ull))
						: 0ull;
					const int64_t sleepNs = ph.compute_and_record_present_hold_sleep_ns(
						dueNs, nowNs, smoothedHoldNs, holdPrimed, /*queue_depth=*/1u, phCapNs,
						PH::kStallRejectNs, static_cast<int64_t>(rawSlackUs) * 1000LL);
					presentUs = gpuDoneUs + static_cast<uint64_t>(std::max<int64_t>(0LL, sleepNs) / 1000LL);
					totalHoldMs += static_cast<double>(std::max<int64_t>(0LL, sleepNs)) / 1'000'000.0;
				}

				if (hasPrevPresent)
				{
					const double dtMs = static_cast<double>(presentUs - prevPresentUs) / 1000.0;
					presentIntervalsMs.push_back(dtMs);
					if (dtMs >= 20.0) ++m.h20;
					if (dtMs <= 14.5) ++m.short145;
					if (presentIntervalsMs.size() >= 2u)
					{
						const double prevDt = presentIntervalsMs[presentIntervalsMs.size() - 2u];
						p2pJumpsMs.push_back(std::abs(dtMs - prevDt));
						if ((prevDt >= 18.8 && dtMs <= 14.8) || (prevDt <= 14.8 && dtMs >= 18.8))
							++m.sawtoothPairs;
					}
				}
				hasPrevPresent = true;
				prevPresentUs = presentUs;
				prevLiveFinishUs = liveFinishUs;
				prevGpuDoneUs = gpuDoneUs;
				nextWallUs = effectiveDueUs;
			}

			m.fps = (static_cast<double>(kFrames) * 1'000'000.0) / static_cast<double>(nextWallUs);
			m.pp01 = percentileMs(presentIntervalsMs, 0.01);
			m.pp95 = percentileMs(presentIntervalsMs, 0.95);
			m.pp99 = percentileMs(presentIntervalsMs, 0.99);
			m.p2p99 = percentileMs(p2pJumpsMs, 0.99);
			m.avgDepth = (m.totalRbs > 0ull) ? (static_cast<double>(totalRbDepth) / static_cast<double>(m.totalRbs)) : 0.0;
			m.avgHoldMs = totalHoldMs / static_cast<double>(kFrames);
			return m;
		};

		const auto base0 = runSawtoothSim(/*useFixed=*/false, /*phMs=*/0.0, /*clean=*/false);
		const auto fixed0 = runSawtoothSim(/*useFixed=*/true, /*phMs=*/0.0, /*clean=*/false);
		const auto fixedPh4 = runSawtoothSim(/*useFixed=*/true, /*phMs=*/4.0, /*clean=*/false);
		const auto cleanFixed = runSawtoothSim(/*useFixed=*/true, /*phMs=*/0.0, /*clean=*/true);

		std::printf("  [pacing-sim-1f-58ms] BASE(PH=0):  fps=%.3f pp01=%.2f pp95=%.2f pp99=%.2f h20=%llu <14.5=%llu saw=%llu p2p99=%.2f ovr=%llu npre=%llu avgD=%.2f neg=%llu\n",
			base0.fps, base0.pp01, base0.pp95, base0.pp99,
			static_cast<unsigned long long>(base0.h20), static_cast<unsigned long long>(base0.short145),
			static_cast<unsigned long long>(base0.sawtoothPairs), base0.p2p99,
			static_cast<unsigned long long>(base0.prepaidOverruns), static_cast<unsigned long long>(base0.nonPrepaidRbs),
			base0.avgDepth, static_cast<unsigned long long>(base0.negElapsed));
		std::printf("  [pacing-sim-1f-58ms] FIXED(PH=0): fps=%.3f pp01=%.2f pp95=%.2f pp99=%.2f h20=%llu <14.5=%llu saw=%llu p2p99=%.2f ovr=%llu npre=%llu avgD=%.2f neg=%llu\n",
			fixed0.fps, fixed0.pp01, fixed0.pp95, fixed0.pp99,
			static_cast<unsigned long long>(fixed0.h20), static_cast<unsigned long long>(fixed0.short145),
			static_cast<unsigned long long>(fixed0.sawtoothPairs), fixed0.p2p99,
			static_cast<unsigned long long>(fixed0.prepaidOverruns), static_cast<unsigned long long>(fixed0.nonPrepaidRbs),
			fixed0.avgDepth, static_cast<unsigned long long>(fixed0.negElapsed));
		std::printf("  [pacing-sim-1f-58ms] FIXED(PH=4): fps=%.3f pp01=%.2f pp95=%.2f pp99=%.2f h20=%llu <14.5=%llu saw=%llu p2p99=%.2f avgHold=%.2fms neg=%llu\n",
			fixedPh4.fps, fixedPh4.pp01, fixedPh4.pp95, fixedPh4.pp99,
			static_cast<unsigned long long>(fixedPh4.h20), static_cast<unsigned long long>(fixedPh4.short145),
			static_cast<unsigned long long>(fixedPh4.sawtoothPairs), fixedPh4.p2p99,
			fixedPh4.avgHoldMs, static_cast<unsigned long long>(fixedPh4.negElapsed));

		// (b) Dramatic sawtooth / short-frame / p2p99 / h20 / pp99 reduction at default PH=0 AND opt-in PH=4:
		UX_CHECK(base0.sawtoothPairs >= 200ull);
		UX_CHECK(fixed0.sawtoothPairs * 5ull <= base0.sawtoothPairs); // >= 80% sawtooth reduction at PH=0!
		UX_CHECK(fixed0.short145 * 4ull <= base0.short145);           // >= 75% <14.5ms reduction at PH=0!
		UX_CHECK(fixed0.pp01 >= base0.pp01 + 1.8);                    // eliminates 12-13ms short-frame cliff!
		UX_CHECK(fixed0.p2p99 <= base0.p2p99 * 0.72);                 // >= 28% peak-to-peak jump reduction!
		UX_CHECK(fixed0.h20 * 100ull <= base0.h20 * 88ull);           // >= 12% h20 reduction even at PH=0!
		UX_CHECK(fixed0.pp99 <= base0.pp99);
		UX_CHECK(fixed0.fps > 59.93 && fixed0.fps < 59.95);
		UX_CHECK(fixed0.negElapsed == 0ull);

		// Opt-in PH=4ms composes cleanly with soft-slew (true pre-slew scheduledDueUs -> 0 negElapsed!):
		UX_CHECK(fixedPh4.sawtoothPairs <= 3ull);
		UX_CHECK(fixedPh4.short145 <= 3ull);
		UX_CHECK(fixedPh4.h20 * 5ull <= base0.h20);                   // >= 80% h20 reduction with PH=4ms!
		UX_CHECK(fixedPh4.pp99 <= base0.pp99 - 1.0);
		UX_CHECK(fixedPh4.negElapsed == 0ull);

		// (c) Zero added rollback depth and zero added latency on clean frames:
		UX_CHECK(fixed0.avgDepth <= base0.avgDepth + 0.01);
		UX_CHECK(cleanFixed.totalRbs == 0ull);
		UX_CHECK(cleanFixed.prepaidOverruns == 0ull);
		UX_CHECK(cleanFixed.h20 == 0ull);
		UX_CHECK(cleanFixed.avgHoldMs == 0.0);
		UX_CHECK(cleanFixed.fps > 59.93 && cleanFixed.fps < 59.95);
		UX_CHECK(cleanFixed.negElapsed == 0ull);

		std::printf("[OK] TestFixed1fHighRttPacingSawtoothAndStartupHardSync\n");
	}
} // namespace

int main()
{
	TestGcNeutralRecalibration();
	TestPollRateQuantizerAndGameStatusBridge();
	TestBrawlOnlineRulesCrossParity();
	TestAdaptivePresentHoldPacingAndBackoff();
	TestAsymmetricHitching58FpsPeerWallGuardRecovery();
	TestFixed1fHighRttPacingSawtoothAndStartupHardSync();
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuInputPacingUxTest FAILED with %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuInputPacingUxTest checks PASSED.\n");
	return 0;
}
