#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
#include "Cafe/Online/ForGlory/SubframeSelfTestInjector.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/Rollback/SubframeInputHistory.h"
#include "audio/AudioLatencyRing.h"
#include "input/InputPollPacer.h"
#include "wiiunet/smash4/hpad_policy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
namespace fs = std::filesystem;
#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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

#define W1_CHECK(expr) Check((expr), #expr, __LINE__)

	Rollback::PadInput MakeGcPadInput(uint16_t buttons, uint8_t sx = 128u, uint8_t sy = 128u) noexcept
	{
		Rollback::PadInput in{};
		in.hasRawGC = true;
		in.rawGC = GameCube::PadStatus::Neutral();
		in.rawGC.buttons = buttons;
		in.rawGC.stickX = sx;
		in.rawGC.stickY = sy;
		return in;
	}

	bool OpenAndHandshakePair(Rollback::WiiuNetAdapter& p0,
	                          Rollback::WiiuNetAdapter& p1,
	                          int localDelay,
	                          bool enableEarlyInputs = true,
	                          uint32_t periodUs = 16683u)
	{
		std::array<uint8_t, 32> manifest{};
		manifest.fill(0x5Au);

		Rollback::WiiuNetConfig cfg0{};
		cfg0.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		cfg0.sessionId = 0x57310001u;
		cfg0.localSlot = 0;
		cfg0.numPlayers = 2;
		cfg0.localDelay = localDelay;
		cfg0.maxRollback = 8;
		cfg0.enableEarlyInputs = enableEarlyInputs;
		cfg0.gcMode = true;
		cfg0.nominalFramePeriodUs = periodUs;
		cfg0.handshakeTimeoutMs = 4000u;
		cfg0.disconnectTimeoutUs = 4'000'000ull;
		cfg0.contentManifestHash = manifest;
		cfg0.bindHost = "127.0.0.1";
		cfg0.listenPort = 0u;

		Rollback::WiiuNetConfig cfg1 = cfg0;
		cfg1.localSlot = 1;

		std::string err0;
		std::string err1;
		if (!p0.OpenSocket(cfg0, err0) || !p1.OpenSocket(cfg1, err1))
		{
			std::fprintf(stderr, "OpenSocket failed: %s / %s\n", err0.c_str(), err1.c_str());
			return false;
		}

		const uint16_t port0 = p0.BoundPort();
		const uint16_t port1 = p1.BoundPort();
		if (port0 == 0u || port1 == 0u)
			return false;

		if (!p0.SetPeer({ 1, "127.0.0.1", port1 }, err0) ||
		    !p1.SetPeer({ 0, "127.0.0.1", port0 }, err1))
		{
			std::fprintf(stderr, "SetPeer failed: %s / %s\n", err0.c_str(), err1.c_str());
			return false;
		}

		bool ok0 = false;
		bool ok1 = false;
		std::thread t0([&]() { ok0 = p0.CompleteHandshake(err0, true); });
		std::thread t1([&]() { ok1 = p1.CompleteHandshake(err1, true); });
		t0.join();
		t1.join();
		if (!ok0 || !ok1)
		{
			std::fprintf(stderr, "CompleteHandshake failed: %s / %s\n", err0.c_str(), err1.c_str());
			return false;
		}
		return true;
	}

	// =========================================================================
	// W1.1: ComputeAsyncEarlyTargetFrame properties & 1000 Hz hook delivery
	// =========================================================================
	void TestW1_1_ComputeAsyncEarlyTargetFrameProperties()
	{
		int32_t target = -1;

		// Before first live submit timestamp, maps directly to currentFrame + localDelay.
		W1_CHECK(Rollback::ComputeAsyncEarlyTargetFrame(5, 2, 100000ull, 0ull, 16683ull, target));
		W1_CHECK(target == 7);

		// Normal CPU/sleep window within 1 period (k = 1) -> baseTarget.
		for (uint64_t dt : { 0ull, 1ull, 1000ull, 8000ull, 16683ull })
		{
			W1_CHECK(Rollback::ComputeAsyncEarlyTargetFrame(10, 2, 500000ull + dt, 500000ull, 16683ull, target));
			W1_CHECK(target == 12);
		}

		// Single-frame hitch (period < elapsed <= 2 * period, k = 2) -> baseTarget + 1.
		for (uint64_t dt : { 16684ull, 22000ull, 33366ull })
		{
			W1_CHECK(Rollback::ComputeAsyncEarlyTargetFrame(10, 2, 500000ull + dt, 500000ull, 16683ull, target));
			W1_CHECK(target == 13);
		}

		// Stall / freeze (elapsed > 2 * period, k >= 3) -> rejected (false).
		for (uint64_t dt : { 33367ull, 50000ull, 500000ull })
		{
			W1_CHECK(!Rollback::ComputeAsyncEarlyTargetFrame(10, 2, 500000ull + dt, 500000ull, 16683ull, target));
		}

		// Hostile inputs: backwards timestamp, zero period, INT32_MAX overflow clamp.
		W1_CHECK(Rollback::ComputeAsyncEarlyTargetFrame(10, 2, 400000ull, 500000ull, 16683ull, target));
		W1_CHECK(target == 12);
		W1_CHECK(Rollback::ComputeAsyncEarlyTargetFrame(10, 2, 600000ull, 500000ull, 0ull, target));
		W1_CHECK(target == 12);
		W1_CHECK(Rollback::ComputeAsyncEarlyTargetFrame(std::numeric_limits<int32_t>::max(), 2, 520000ull, 500000ull, 16683ull, target));
		W1_CHECK(target == std::numeric_limits<int32_t>::max());

		std::printf("[OK] TestW1_1_ComputeAsyncEarlyTargetFrameProperties\n");
	}

	void TestW1_1_HardwareHookToWiiuNetDeliveryAndConcurrency()
	{
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/2, /*enableEarlyInputs=*/true));
		if (g_failures > 0)
			return;

		// Pre-Frame-0 firewall: hook is NOT armed before Frame 0 live input is submitted.
		W1_CHECK(!p0.IsEarlyHookArmed());
		W1_CHECK(!p0.SubmitAsyncEarlyInput(MakeGcPadInput(GameCube::BTN_A), Rollback::WiiuNetAdapter::NowUs()));
		W1_CHECK(p0.AsyncEarlyInputsSent() == 0u);

		auto noLoad = [](int32_t) -> bool { return true; };
		std::vector<Rollback::WiiuNetAdvanceOp> ops0;
		std::vector<Rollback::WiiuNetAdvanceOp> ops1;

		// Step Frame 0 on both peers so hook arms cleanly.
		const Rollback::PadInput neutral = MakeGcPadInput(0u);
		const uint64_t t0 = Rollback::WiiuNetAdapter::NowUs();
		W1_CHECK(p0.StepSession(neutral, t0, noLoad, ops0, false));
		W1_CHECK(p1.StepSession(neutral, t0, noLoad, ops1, false));
		W1_CHECK(p0.IsEarlyHookArmed());
		W1_CHECK(p1.IsEarlyHookArmed());

		// Simulate a 6 ms CPU-frame window where P0 is NOT calling PaceAndSampleSubframe(),
		// while a 1000 Hz hardware USB reader thread delivers button crossings via SubmitAsyncEarlyInput().
		std::atomic<uint64_t> hwAccepted{ 0u };
		std::thread usbThread([&]() {
			Rollback::HighResPacingTimer hwTimer(Rollback::PacingTimerMode::Auto);
			const uint16_t pattern[6] = {
				GameCube::BTN_A,
				GameCube::BTN_A,
				GameCube::BTN_A | GameCube::BTN_X,
				GameCube::BTN_B,
				GameCube::BTN_L,
				GameCube::BTN_Z,
			};
			for (int i = 0; i < 6; ++i)
			{
				const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
				if (p0.SubmitAsyncEarlyInput(MakeGcPadInput(pattern[i], static_cast<uint8_t>(128 + i * 16)), now))
					hwAccepted.fetch_add(1u, std::memory_order_relaxed);
				(void)hwTimer.WaitUntilSteadyUs(now + 1000ull, 0ull, nullptr);
			}
		});
		usbThread.join();

		W1_CHECK(hwAccepted.load(std::memory_order_acquire) >= 3u);
		W1_CHECK(p0.AsyncEarlyInputsSent() == hwAccepted.load(std::memory_order_acquire));
		W1_CHECK(p0.AdapterStats().suggestionsSent >= hwAccepted.load(std::memory_order_acquire));

		// Advance P1 past P0's confirmed delay window (frames 1..3) without stepping P0 so P1
		// MUST predict P0's frame 3 using the kEarlyInput sent from the 1000 Hz USB thread!
		for (int f = 1; f <= 3; ++f)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p1.PollNetwork(now, false);
			(void)p1.StepSession(neutral, now, noLoad, ops1, false);
		}
		const auto p1Stats = p1.SessionStats();
		W1_CHECK(p1Stats.peers[0].early_predictions_used > 0u);

		// Concurrent teardown stress: 1000 Hz producer hammers SubmitAsyncEarlyInput while game
		// thread steps frames and calls RequestStop() + Shutdown() -> zero deadlock / race.
		std::atomic<bool> stopStress{ false };
		std::thread stressUsb([&]() {
			uint16_t mask = GameCube::BTN_A;
			while (!stopStress.load(std::memory_order_acquire))
			{
				mask = (mask == GameCube::BTN_A) ? GameCube::BTN_B : GameCube::BTN_A;
				(void)p0.SubmitAsyncEarlyInput(MakeGcPadInput(mask), Rollback::WiiuNetAdapter::NowUs());
				std::this_thread::yield();
			}
		});
		for (int f = 1; f <= 8; ++f)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p0.PollNetwork(now, false);
			p1.PollNetwork(now, false);
			(void)p0.StepSession(MakeGcPadInput(static_cast<uint16_t>((f & 1) ? GameCube::BTN_X : 0u)), now, noLoad, ops0, false);
			(void)p1.StepSession(neutral, now, noLoad, ops1, false);
		}
		p0.RequestStop();
		p0.Shutdown(true);
		p1.RequestStop();
		p1.Shutdown(true);
		stopStress.store(true, std::memory_order_release);
		stressUsb.join();
		W1_CHECK(!p0.IsEarlyHookArmed());

		// Also verify WiiuNetCoreTransport::OnHardwareGcReport port filtering & OnMappedSubframeReport
		// on a real connected 2P loopback WiiuNetCoreTransport pair!
		{
			ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport tr0;
			ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport tr1;
			tr0.SetLocalGcPort(2u); // Adapter 0, port 2
			tr1.SetLocalGcPort(0u);

			// Unconnected / unarmed transport rejects hardware & mapped reports cleanly.
			W1_CHECK(!tr0.OnHardwareGcReport(0u, 2u, GameCube::PadStatus::Neutral(), GameCube::Clock::now()));
			W1_CHECK(!tr0.OnMappedSubframeReport(neutral, GameCube::Clock::now()));
			W1_CHECK(!tr0.IsPrepaidRollbackPending());

			auto pickFreeLoopbackPort = []() -> uint16_t {
				wiiunet::RollbackTransport probe;
				std::string probeErr;
				if (!probe.open("127.0.0.1", 0u, {}, {}, probeErr))
					return 0u;
				const uint16_t port = probe.bound_port();
				probe.close();
				return port;
			};
			const uint16_t trPort0 = pickFreeLoopbackPort();
			const uint16_t trPort1 = pickFreeLoopbackPort();
			W1_CHECK(trPort0 != 0u && trPort1 != 0u && trPort0 != trPort1);

			std::array<uint8_t, 32> manifest{};
			manifest.fill(0x3Cu);

			auto makeHo = [&](int localSlot, uint16_t localPort, uint16_t remotePort) {
				BrawlOnlineCore::MatchHandover ho{};
				ho.matchId = "w1-subframe-transport-test";
				ho.localSlot = localSlot;
				ho.localPort = localPort;
				BrawlOnlineCore::MatchedPlayer mp0{};
				mp0.slot = 0; mp0.isLocal = (localSlot == 0);
				mp0.displayName = "P0"; mp0.connectCode = "P0#000";
				if (!mp0.isLocal) { mp0.endpointIp = "127.0.0.1"; mp0.endpointPort = remotePort; }
				BrawlOnlineCore::MatchedPlayer mp1{};
				mp1.slot = 1; mp1.isLocal = (localSlot == 1);
				mp1.displayName = "P1"; mp1.connectCode = "P1#001";
				if (!mp1.isLocal) { mp1.endpointIp = "127.0.0.1"; mp1.endpointPort = remotePort; }
				ho.players = { mp0, mp1 };
				return ho;
			};

			std::string err0;
			std::string err1;
			W1_CHECK(tr0.ConfigureFromHandover(makeHo(0, trPort0, trPort1), manifest, 0x03u, nullptr, &err0));
			W1_CHECK(tr1.ConfigureFromHandover(makeHo(1, trPort1, trPort0), manifest, 0x03u, nullptr, &err1));

			bool conn0 = false;
			bool conn1 = false;
			std::thread ct0([&]() { conn0 = tr0.StartSession(0u, 0u, 4000u); });
			std::thread ct1([&]() { conn1 = tr1.StartSession(0u, 0u, 4000u); });
			ct0.join();
			ct1.join();
			W1_CHECK(conn0 && conn1);

			if (conn0 && conn1)
			{
				std::vector<Rollback::GekkoAdvanceOp> gops0;
				std::vector<Rollback::GekkoAdvanceOp> gops1;
				auto onSave = [](int32_t, uint32_t*) {};
				auto onLoad = [](int32_t) -> bool { return true; };
				bool step0Ok = false;
				bool step1Ok = false;
				std::thread st0([&]() { step0Ok = tr0.StepSession(neutral, onSave, onLoad, gops0); });
				std::thread st1([&]() { step1Ok = tr1.StepSession(neutral, onSave, onLoad, gops1); });
				st0.join();
				st1.join();
				W1_CHECK(step0Ok && step1Ok);

				// Wrong port (port 0 != GcLocalPort() == 2) MUST be rejected!
				GameCube::PadStatus pressA = GameCube::PadStatus::Neutral();
				pressA.buttons = GameCube::BTN_A;
				const auto nowTp = GameCube::Clock::now();
				W1_CHECK(!tr0.OnHardwareGcReport(0u, 0u, pressA, nowTp));
				W1_CHECK(!tr0.OnHardwareGcReport(1u, 2u, pressA, nowTp)); // Adapter 1 port 2 = chan 6 != 2

				// Exact local WUP-028 port (adapter 0, port 2) MUST deliver kEarlyInput!
				W1_CHECK(tr0.OnHardwareGcReport(0u, 2u, pressA, nowTp));
				W1_CHECK(tr0.Stats().suggestionsSent >= 1u);

				// Mapped subframe report with a new button crossing (BTN_B) MUST also deliver!
				W1_CHECK(tr0.OnMappedSubframeReport(MakeGcPadInput(GameCube::BTN_B), GameCube::Clock::now()));
				W1_CHECK(tr0.Stats().suggestionsSent >= 2u);
			}
			tr0.Shutdown();
			tr1.Shutdown();
		}

		std::printf("[OK] TestW1_1_HardwareHookToWiiuNetDeliveryAndConcurrency (hwAccepted=%llu, p1EarlyUsed=%llu)\n",
			static_cast<unsigned long long>(hwAccepted.load()),
			static_cast<unsigned long long>(p1Stats.peers[0].early_predictions_used));
	}

	// =========================================================================
	// W1.2: HighResPacingTimer precision, CPU-idle cancel, & graceful fallbacks
	// =========================================================================
	void TestW1_2_HighResPacingTimerPrecisionAndFallbacks()
	{
		// 1. High-resolution Windows waitable timer precision & zero early wakeups.
		Rollback::HighResPacingTimer hrTimer(Rollback::PacingTimerMode::Auto);
#if defined(_WIN32)
		W1_CHECK(hrTimer.HasWaitableTimer());
		W1_CHECK(hrTimer.IsHighResolution());
#endif
		std::vector<uint64_t> overshootsUs;
		overshootsUs.reserve(16u);
		for (int i = 0; i < 16; ++i)
		{
			const uint64_t startUs = Rollback::HighResPacingTimer::SteadyNowUs();
			const uint64_t targetUs = startUs + 3000ull; // 3 ms
			const bool reached = hrTimer.WaitUntilSteadyUs(
				targetUs, Rollback::HighResPacingTimer::kDefaultPacingSpinTailUs, nullptr);
			const uint64_t endUs = Rollback::HighResPacingTimer::SteadyNowUs();
			W1_CHECK(reached);
			W1_CHECK(endUs >= targetUs);
			overshootsUs.push_back((endUs >= targetUs) ? (endUs - targetUs) : 0ull);
		}
		std::sort(overshootsUs.begin(), overshootsUs.end());
		const uint64_t medianUs = overshootsUs[overshootsUs.size() / 2u];
		// Sub-millisecond spin tail on CREATE_WAITABLE_TIMER_HIGH_RESOLUTION lands well under 150 us
		// median (typically 1-30 us) even on shared CI hosts.
		W1_CHECK(medianUs <= 150ull);

		// 2. Instant cancel from a long 500 ms idle wait (proves kernel wait is interruptible in <50 ms).
		Rollback::HighResPacingTimer cancelTimer(Rollback::PacingTimerMode::Auto);
		const uint64_t cancelTestStart = Rollback::HighResPacingTimer::SteadyNowUs();
		std::atomic<bool> waitResult{ true };
		std::thread sleeper([&]() {
			const uint64_t farTarget = cancelTestStart + 500'000ull;
			waitResult.store(cancelTimer.WaitUntilSteadyUs(farTarget, 0ull, nullptr), std::memory_order_release);
		});
		// Let sleeper enter kernel wait, then cancel immediately.
		Rollback::HighResPacingTimer shortTimer(Rollback::PacingTimerMode::Auto);
		(void)shortTimer.WaitUntilSteadyUs(Rollback::HighResPacingTimer::SteadyNowUs() + 5000ull, 0ull, nullptr);
		const uint64_t cancelIssuedUs = Rollback::HighResPacingTimer::SteadyNowUs();
		cancelTimer.Cancel();
		sleeper.join();
		const uint64_t cancelDoneUs = Rollback::HighResPacingTimer::SteadyNowUs();
		W1_CHECK(!waitResult.load(std::memory_order_acquire));
		W1_CHECK((cancelDoneUs - cancelIssuedUs) < 50'000ull);

		// 3. Graceful fallback #1: Standard CreateWaitableTimerW (pre-Win10-1803 fallback).
		{
			Rollback::HighResPacingTimer stdTimer(Rollback::PacingTimerMode::ForceStandardWaitable);
			W1_CHECK(!stdTimer.IsHighResolution());
#if defined(_WIN32)
			W1_CHECK(stdTimer.HasWaitableTimer());
#endif
			const uint64_t tStart = Rollback::HighResPacingTimer::SteadyNowUs();
			const uint64_t tTarget = tStart + 4000ull;
			W1_CHECK(stdTimer.WaitUntilSteadyUs(tTarget, Rollback::HighResPacingTimer::kDefaultPacingSpinTailUs, nullptr));
			W1_CHECK(Rollback::HighResPacingTimer::SteadyNowUs() >= tTarget);
		}

		// 4. Graceful fallback #2: std::this_thread::sleep_until fallback.
		{
			Rollback::HighResPacingTimer sleepTimer(Rollback::PacingTimerMode::ForceSleepUntil);
			W1_CHECK(!sleepTimer.IsHighResolution());
			W1_CHECK(!sleepTimer.HasWaitableTimer());
			const uint64_t tStart = Rollback::HighResPacingTimer::SteadyNowUs();
			const uint64_t tTarget = tStart + 3000ull;
			W1_CHECK(sleepTimer.WaitUntilSteadyUs(tTarget, Rollback::HighResPacingTimer::kDefaultPacingSpinTailUs, nullptr));
			W1_CHECK(Rollback::HighResPacingTimer::SteadyNowUs() >= tTarget);
		}

		// 5. Live WiiuNetAdapter::PaceAndSampleSubframe with HighResPacingTimer (Auto + Standard fallback).
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/true, /*periodUs=*/6000u));
		if (g_failures == 0)
		{
#if defined(_WIN32)
			W1_CHECK(p0.IsPacingTimerHighResolution());
#endif
			auto noLoad = [](int32_t) -> bool { return true; };
			std::vector<Rollback::WiiuNetAdvanceOp> ops0;
			std::vector<Rollback::WiiuNetAdvanceOp> ops1;
			const Rollback::PadInput neutral = MakeGcPadInput(0u);
			const uint64_t t0 = Rollback::WiiuNetAdapter::NowUs();
			W1_CHECK(p0.StepSession(neutral, t0, noLoad, ops0, false));
			W1_CHECK(p1.StepSession(neutral, t0, noLoad, ops1, false));

			for (int f = 1; f <= 3; ++f)
			{
				if (f == 3)
					p0.SetPacingTimerModeForTest(Rollback::PacingTimerMode::ForceStandardWaitable);
				const uint64_t paceStart = Rollback::WiiuNetAdapter::NowUs();
				p0.PaceAndSampleSubframe(f, [&](double) { return neutral; });
				const uint64_t paceEnd = Rollback::WiiuNetAdapter::NowUs();
				W1_CHECK(Rollback::GetCurrentFrameDueNs() > 0LL);
				W1_CHECK(paceEnd >= paceStart);
				const uint64_t stepNow = Rollback::WiiuNetAdapter::NowUs();
				W1_CHECK(p0.StepSession(neutral, stepNow, noLoad, ops0, false));
				W1_CHECK(p1.StepSession(neutral, stepNow, noLoad, ops1, false));
			}
			p0.Shutdown(true);
			p1.Shutdown(true);
		}

		std::printf("[OK] TestW1_2_HighResPacingTimerPrecisionAndFallbacks (medianOvershoot=%lluus, cancelWake=%lluus)\n",
			static_cast<unsigned long long>(medianUs),
			static_cast<unsigned long long>(cancelDoneUs - cancelIssuedUs));
	}

	// =========================================================================
	// W1.3: TimedHistory::At (input_at) + PadMonotonic + m_prepaidRollbackPending
	// =========================================================================
	void TestW1_3_PadMonotonicInputAtAndPrepaidRollbackGuard()
	{
		using Clock = GameCube::Clock;
		const auto base = Clock::time_point(std::chrono::milliseconds(10000));

		// 1. BrawlOnline bug #399 regression: 4 ms short-hop tap [15..19 ms] released by now=23 ms.
		GameCube::TimedHistory<GameCube::PadStatus, 128> hist{};
		for (int ms = 0; ms <= 40; ++ms)
		{
			GameCube::PadStatus st = GameCube::PadStatus::Neutral();
			if (ms >= 15 && ms <= 19)
				st.buttons = GameCube::BTN_X;
			hist.Push(base + std::chrono::milliseconds(ms), st);
		}

		auto readAt = [&](Clock::time_point t) noexcept -> std::optional<GameCube::PadStatus> {
			if (const GameCube::PadStatus* p = hist.At(t))
				return *p;
			return std::nullopt;
		};
		auto readLiveNeutral = []() noexcept -> std::optional<GameCube::PadStatus> {
			return GameCube::PadStatus::Neutral();
		};

		Rollback::PadMonotonicTracker<GameCube::PadStatus, 8> tracker{};

		// On-time read (behind = 0.5 ms <= 1 ms threshold): takes live state (not history).
		{
			const auto due = base + std::chrono::milliseconds(17);
			const auto now = due + std::chrono::microseconds(500);
			auto res = tracker.ResolveScheduledRead(0u, due, now, true, readAt, readLiveNeutral);
			W1_CHECK(res.has_value());
			W1_CHECK(!res->fromHistory);
			W1_CHECK(!res->clampedMonotonic);
			W1_CHECK(res->status.buttons == 0u);
		}

		tracker.Reset();

		// Late read after rollback burst (due = 17 ms, now = 23 ms -> behind = 6 ms in (1 ms, 100 ms]):
		// MUST query input_at(due) and recover the BTN_X short-hop tap!
		{
			const auto due = base + std::chrono::milliseconds(17);
			const auto now = base + std::chrono::milliseconds(23);
			auto res = tracker.ResolveScheduledRead(0u, due, now, true, readAt, readLiveNeutral);
			W1_CHECK(res.has_value());
			W1_CHECK(res->fromHistory);
			W1_CHECK(!res->clampedMonotonic);
			W1_CHECK(res->dataAt == due);
			W1_CHECK(res->status.buttons == GameCube::BTN_X);
		}

		// PadMonotonic guard: if channel already consumed dataAt = 30 ms (BTN_A), a subsequent
		// late historical lookup at due = 25 ms MUST clamp to dataAt = 30 ms and hold BTN_A!
		{
			GameCube::PadStatus liveA = GameCube::PadStatus::Neutral();
			liveA.buttons = GameCube::BTN_A;
			auto readLiveA = [&]() noexcept -> std::optional<GameCube::PadStatus> { return liveA; };
			const auto t30 = base + std::chrono::milliseconds(30);
			auto r1 = tracker.ResolveScheduledRead(0u, t30, t30, true, readAt, readLiveA);
			W1_CHECK(r1.has_value() && r1->dataAt == t30 && r1->status.buttons == GameCube::BTN_A);

			const auto staleDue = base + std::chrono::milliseconds(25);
			const auto nowLate = base + std::chrono::milliseconds(35);
			auto r2 = tracker.ResolveScheduledRead(0u, staleDue, nowLate, true, readAt, readLiveNeutral);
			W1_CHECK(r2.has_value());
			W1_CHECK(r2->clampedMonotonic);
			W1_CHECK(r2->dataAt == t30);
			W1_CHECK(r2->status.buttons == GameCube::BTN_A);
		}

		// Far-late read (behind = 120 ms > 100 ms bound): falls back to live read.
		tracker.Reset();
		{
			const auto due = base + std::chrono::milliseconds(17);
			const auto farNow = base + std::chrono::milliseconds(137);
			auto res = tracker.ResolveScheduledRead(0u, due, farNow, true, readAt, readLiveNeutral);
			W1_CHECK(res.has_value());
			W1_CHECK(!res->fromHistory);
			W1_CHECK(res->dataAt == farNow);
			W1_CHECK(res->status.buttons == 0u);
		}

		// Deterministic property sweep: 200 random-walk timelines verify monotonic dataAt never regresses.
		tracker.Reset();
		uint32_t rng = 0x12345678u;
		auto nextRng = [&]() -> uint32_t {
			rng ^= rng << 13;
			rng ^= rng >> 17;
			rng ^= rng << 5;
			return rng;
		};
		Clock::time_point maxSeenDataAt{};
		for (int iter = 0; iter < 200; ++iter)
		{
			const int dueMs = static_cast<int>(nextRng() % 40u);
			const int lagMs = static_cast<int>(nextRng() % 130u);
			const auto due = base + std::chrono::milliseconds(dueMs);
			const auto now = due + std::chrono::milliseconds(lagMs);
			auto res = tracker.ResolveScheduledRead(1u, due, now, true, readAt, readLiveNeutral);
			W1_CHECK(res.has_value());
			W1_CHECK(res->dataAt >= maxSeenDataAt);
			maxSeenDataAt = res->dataAt;
		}

		// 2. Live 2P WiiuNetAdapter m_prepaidRollbackPending guard verification:
		// Ensure PacedSleepLead triggers IsPrepaidRollbackPending() == true, and skipping
		// SampleLocalNetInput() on that wake executes ONLY the rollback resim burst while
		// preserving the live input for the subsequent frame!
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/false, /*periodUs=*/16683u));
		if (g_failures == 0)
		{
			p0.SetDeferLateRxMsOverride(0.0); // Disable hold_rx so PacedSleepLead can trigger immediately on pendingRb
			auto noLoad = [](int32_t) -> bool { return true; };
			std::vector<Rollback::WiiuNetAdvanceOp> ops0;
			std::vector<Rollback::WiiuNetAdvanceOp> ops1;
			const Rollback::PadInput neutral = MakeGcPadInput(0u);
			const uint64_t tStart = Rollback::WiiuNetAdapter::NowUs();

			// Sync frames 0..1 on both peers.
			for (int f = 0; f <= 1; ++f)
			{
				const uint64_t now = tStart + static_cast<uint64_t>(f) * 1000ull;
				W1_CHECK(p0.StepSession(neutral, now, noLoad, ops0, false));
				W1_CHECK(p1.StepSession(neutral, now, noLoad, ops1, false));
			}
			// Advance P0 to frames 2..4 predicting P1 neutral while P1 has not stepped frames 2..4 yet.
			for (int f = 2; f <= 4; ++f)
			{
				const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
				W1_CHECK(p0.StepSession(neutral, now, noLoad, ops0, false));
			}
			const uint64_t simBeforePrepay = p0.AdapterStats().framesSimulated;

			// Now P1 submits a DIFFERENT input (BTN_B) on frames 2..3 so P0 has pending rollbacks!
			for (int f = 2; f <= 3; ++f)
			{
				const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
				p1.PollNetwork(now, false);
				W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_B), now, noLoad, ops1, false));
			}

			// Pace P0: PaceAndSampleSubframe sees pendingRb > 0 and triggers PacedSleepLead!
			p0.PaceAndSampleSubframe(5, nullptr);
			W1_CHECK(p0.IsPrepaidRollbackPending());

			// Mirror Rollback.cpp guard: attempt TryFlushPrepaidRollback FIRST without calling
			// SampleLocalNetInput(), and only sample real live input when no prepaid rollback ran.
			int liveSamplerCalls = 0;
			bool stepped = false;
			if (p0.IsPrepaidRollbackPending())
				stepped = p0.TryFlushPrepaidRollback(Rollback::WiiuNetAdapter::NowUs(), noLoad, ops0);
			if (!stepped && !p0.IsDisconnected())
			{
				const Rollback::PadInput fallbackLive = (++liveSamplerCalls, MakeGcPadInput(GameCube::BTN_Y));
				stepped = p0.StepSession(fallbackLive, Rollback::WiiuNetAdapter::NowUs(), noLoad, ops0, false);
			}
			W1_CHECK(stepped);
			W1_CHECK(liveSamplerCalls == 0);
			W1_CHECK(!p0.IsPrepaidRollbackPending());
			W1_CHECK(!ops0.empty());
			for (const auto& op : ops0)
				W1_CHECK(op.rollingBack);
			// Pre-pay MUST NOT advance framesSimulated!
			W1_CHECK(p0.AdapterStats().framesSimulated == simBeforePrepay);

			// Next PaceAndSampleSubframe finishes waiting the tail, then live StepSession samples BTN_Y!
			p0.PaceAndSampleSubframe(5, nullptr);
			W1_CHECK(!p0.IsPrepaidRollbackPending());
			const Rollback::PadInput liveY = (++liveSamplerCalls, MakeGcPadInput(GameCube::BTN_Y));
			W1_CHECK(liveSamplerCalls == 1);
			W1_CHECK(p0.StepSession(liveY, Rollback::WiiuNetAdapter::NowUs(), noLoad, ops0, false));
			W1_CHECK(p0.AdapterStats().framesSimulated == simBeforePrepay + 1u);
			const auto livePerf = p0.PerfSnapshot();
			W1_CHECK(livePerf.prepaidBursts >= 1u);
			W1_CHECK(livePerf.frameSamples >= 1u);

			p0.Shutdown(true);
			p1.Shutdown(true);
		}

		// 3. P1 Regression: Prepaid-pending fallthrough MUST sample & submit REAL live input
		//    (NEVER dummy all-zero PadInput{}), and onLoad failure MUST fail closed (IsDisconnected() == true)!
		{
			Rollback::WiiuNetAdapter p0;
			Rollback::WiiuNetAdapter p1;
			W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/false, /*periodUs=*/16683u));
			if (g_failures == 0)
			{
				p0.SetDeferLateRxMsOverride(0.0);
				auto okLoad = [](int32_t) -> bool { return true; };
				auto failLoad = [](int32_t) -> bool { return false; };
				std::vector<Rollback::WiiuNetAdvanceOp> ops0;
				std::vector<Rollback::WiiuNetAdvanceOp> ops1;
				const Rollback::PadInput neutral = MakeGcPadInput(0u);
				const uint64_t tStart = Rollback::WiiuNetAdapter::NowUs();
				for (int f = 0; f <= 1; ++f)
				{
					const uint64_t now = tStart + static_cast<uint64_t>(f) * 1000ull;
					W1_CHECK(p0.StepSession(neutral, now, okLoad, ops0, false));
					W1_CHECK(p1.StepSession(neutral, now, okLoad, ops1, false));
				}
				for (int f = 2; f <= 4; ++f)
					W1_CHECK(p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
				for (int f = 2; f <= 3; ++f)
				{
					const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
					p1.PollNetwork(now, false);
					W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_A), now, okLoad, ops1, false));
				}

				// Case A: Arm prepaid rollback, then drain pending rollback BEFORE TryFlushPrepaidRollback
				// so TryFlushPrepaidRollback returns false (simulating already-resolved misprediction).
				// Caller MUST fall through to sample real live BTN_Z (never dummy 0)!
				p0.PaceAndSampleSubframe(5, nullptr);
				W1_CHECK(p0.IsPrepaidRollbackPending());
				W1_CHECK(p0.FlushPendingRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0));
				W1_CHECK(p0.IsPrepaidRollbackPending()); // Still armed until TryFlushPrepaidRollback consumes it

				int fallbackSampleCount = 0;
				bool steppedA = false;
				if (p0.IsPrepaidRollbackPending())
					steppedA = p0.TryFlushPrepaidRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0);
				W1_CHECK(!steppedA);
				W1_CHECK(!p0.IsPrepaidRollbackPending());
				W1_CHECK(!p0.IsDisconnected());
				if (!steppedA && !p0.IsDisconnected())
				{
					const Rollback::PadInput realLiveZ = (++fallbackSampleCount, MakeGcPadInput(GameCube::BTN_Z));
					steppedA = p0.StepSession(realLiveZ, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false);
				}
				W1_CHECK(steppedA);
				W1_CHECK(fallbackSampleCount == 1);
				// Confirm P0 submitted real BTN_Z (target frame = 5 + delay 1 = 6), NOT dummy 0!
				std::array<uint16_t, 8> confirmedBtns{};
				// Advance 2 more frames so frame 6 is confirmed on P0.
				for (int f = 0; f < 2; ++f)
				{
					const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
					p1.PollNetwork(now, false);
					(void)p1.StepSession(neutral, now, okLoad, ops1, false);
					p0.PollNetwork(now, false);
					(void)p0.StepSession(neutral, now, okLoad, ops0, false);
				}
				bool gotF6 = p0.GetConfirmedFrameButtons(6, confirmedBtns);
				for (int retry = 0; retry < 40 && !gotF6; ++retry)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
					const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
					p1.PollNetwork(now, false);
					p0.PollNetwork(now, false);
					gotF6 = p0.GetConfirmedFrameButtons(6, confirmedBtns);
				}
				W1_CHECK(gotF6 && confirmedBtns[0] == GameCube::BTN_Z);

				// Case B: Arm prepaid rollback and fail onLoad -> MUST fail closed (IsDisconnected() == true)
				// and MUST NOT fall through to live StepSession!
				for (int f = 0; f < 2; ++f)
					(void)p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false);
				for (int f = 0; f < 3; ++f)
				{
					const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
					p1.PollNetwork(now, false);
					(void)p1.StepSession(MakeGcPadInput(GameCube::BTN_L), now, okLoad, ops1, false);
				}
				p0.PaceAndSampleSubframe(10, nullptr);
				W1_CHECK(p0.IsPrepaidRollbackPending());
				const bool flushedFail = p0.TryFlushPrepaidRollback(Rollback::WiiuNetAdapter::NowUs(), failLoad, ops0);
				W1_CHECK(!flushedFail);
				W1_CHECK(!p0.IsPrepaidRollbackPending());
				W1_CHECK(p0.IsDisconnected());

				p0.Shutdown(true);
				p1.Shutdown(true);
			}
		}

		std::printf("[OK] TestW1_3_PadMonotonicInputAtAndPrepaidRollbackGuard\n");
	}

	// =========================================================================
	// W1.4: MappedHistory<512> + SAMPLE_IDLE_PER_BUSY = 3 + 1000 Hz sampler
	// =========================================================================
	void TestW1_4_MappedHistory512AndSamplerCadence()
	{
		using Clock = GameCube::Clock;
		const auto base = Clock::time_point(std::chrono::milliseconds(20000));

		// 1. MappedHistory<512>: capacity wraparound, bracketing, and MAX_GAP = 16 ms.
		Rollback::MappedHistory<Rollback::PadInput, 512> hist{};
		W1_CHECK(hist.Empty());
		for (int i = 0; i < 600; ++i)
		{
			hist.Push(base + std::chrono::milliseconds(i), MakeGcPadInput(static_cast<uint16_t>(i & 0x0FFFu)));
		}
		W1_CHECK(hist.Size() == 512u);

		// Evicted oldest entries [0..87] must not exist; entry 88..598 bracketed -> exact match.
		W1_CHECK(!hist.At(base + std::chrono::milliseconds(50)).has_value());
		auto hit500 = hist.At(base + std::chrono::milliseconds(500) + std::chrono::microseconds(400));
		W1_CHECK(hit500.has_value());
		W1_CHECK(hit500->rawGC.buttons == static_cast<uint16_t>(500u & 0x0FFFu));

		// Future-of-newest (no `later` bracket sample after t=599 ms) -> std::nullopt!
		W1_CHECK(!hist.At(base + std::chrono::milliseconds(599)).has_value());
		W1_CHECK(!hist.At(base + std::chrono::milliseconds(605)).has_value());

		// MAX_GAP = 16 ms boundary check.
		hist.Clear();
		hist.Push(base + std::chrono::milliseconds(100), MakeGcPadInput(GameCube::BTN_A));
		hist.Push(base + std::chrono::milliseconds(116), MakeGcPadInput(GameCube::BTN_B)); // gap = 16 ms (allowed)
		hist.Push(base + std::chrono::milliseconds(133), MakeGcPadInput(GameCube::BTN_X)); // gap = 17 ms (rejected)
		auto okGap = hist.At(base + std::chrono::milliseconds(108));
		W1_CHECK(okGap.has_value() && okGap->rawGC.buttons == GameCube::BTN_A);
		auto badGap = hist.At(base + std::chrono::milliseconds(120));
		W1_CHECK(!badGap.has_value());

		// 2. MappedSamplerCadenceState: exact SAMPLE_IDLE_PER_BUSY = 3 & missed-period skip.
		Rollback::MappedSamplerCadenceState cad{};
		cad.Reset(100000ull, 1000ull, Rollback::kMappedSamplerIdlePerBusy);
		W1_CHECK(Rollback::kMappedSamplerIdlePerBusy == 3u);

		// Fast sample (100 us busy -> earliest = end + 300 us < nextDue): grid stays at 1000 Hz.
		const uint64_t w1 = cad.ComputeNextWakeUs();
		W1_CHECK(w1 == 101000ull);
		cad.OnSampleStart(101000ull);
		cad.OnSampleComplete(101000ull, 101100ull);
		W1_CHECK(cad.earliestUs == 101400ull);
		const uint64_t w2 = cad.ComputeNextWakeUs();
		W1_CHECK(w2 == 102000ull);
		W1_CHECK(cad.idleEnforcedCount == 0u);

		// Heavy sample (600 us busy -> earliest = end + 1800 us > nextDue): idle budget enforced (<= 25% busy)!
		cad.OnSampleStart(102000ull);
		cad.OnSampleComplete(102000ull, 102600ull);
		W1_CHECK(cad.earliestUs == 102600ull + 3ull * 600ull);
		const uint64_t w3 = cad.ComputeNextWakeUs();
		W1_CHECK(w3 == 104400ull);
		W1_CHECK(cad.idleEnforcedCount == 1u);

		// Hitch/suspend jump (45 ms late): skips missed periods cleanly without burst catch-up.
		cad.OnSampleStart(148400ull);
		W1_CHECK(cad.missedPeriodsSkipped == 45u);

		// 3. Live 1000 Hz MappedInputSamplerT<PadInput> feeding MappedHistory<512> + WiiuNetAdapter!
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/2, /*enableEarlyInputs=*/true));
		if (g_failures == 0)
		{
			auto noLoad = [](int32_t) -> bool { return true; };
			std::vector<Rollback::WiiuNetAdvanceOp> ops0;
			std::vector<Rollback::WiiuNetAdvanceOp> ops1;
			const Rollback::PadInput neutral = MakeGcPadInput(0u);
			const uint64_t t0 = Rollback::WiiuNetAdapter::NowUs();
			W1_CHECK(p0.StepSession(neutral, t0, noLoad, ops0, false));
			W1_CHECK(p1.StepSession(neutral, t0, noLoad, ops1, false));

			std::atomic<uint16_t> liveMappedButtons{ 0u };
			std::atomic<bool> mappedActive{ true };
			Rollback::MappedInputSamplerT<Rollback::PadInput> sampler;
			W1_CHECK(sampler.Start(
				[&](Rollback::PadInput& out) -> bool {
					if (!mappedActive.load(std::memory_order_acquire))
						return false;
					out = MakeGcPadInput(liveMappedButtons.load(std::memory_order_acquire));
					return true;
				},
				[&](const Rollback::PadInput& sample, Clock::time_point at) noexcept -> bool {
					const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
						at.time_since_epoch()).count();
					return p0.SubmitAsyncEarlyInput(sample, static_cast<uint64_t>(us));
				},
				Rollback::kMappedSamplerDefaultPeriodUs,
				Rollback::kMappedSamplerIdlePerBusy,
				50'000ull));

			Rollback::HighResPacingTimer waitTimer(Rollback::PacingTimerMode::Auto);
			// Warm up 5 ms at neutral, press BTN_A for 6 ms, release back to neutral for 10 ms.
			(void)waitTimer.WaitUntilSteadyUs(Rollback::HighResPacingTimer::SteadyNowUs() + 5000ull, 0ull, nullptr);
			liveMappedButtons.store(GameCube::BTN_A, std::memory_order_release);
			(void)waitTimer.WaitUntilSteadyUs(Rollback::HighResPacingTimer::SteadyNowUs() + 3000ull, 0ull, nullptr);
			const auto tapMidpoint = Clock::now();
			(void)waitTimer.WaitUntilSteadyUs(Rollback::HighResPacingTimer::SteadyNowUs() + 3000ull, 0ull, nullptr);
			liveMappedButtons.store(0u, std::memory_order_release);
			(void)waitTimer.WaitUntilSteadyUs(Rollback::HighResPacingTimer::SteadyNowUs() + 10000ull, 0ull, nullptr);

			// Late-frame MappedAt(tapMidpoint) lookup 10 ms after release MUST recover BTN_A!
			auto recovered = sampler.MappedAt(tapMidpoint);
			W1_CHECK(recovered.has_value());
			if (recovered.has_value())
				W1_CHECK(recovered->rawGC.buttons == GameCube::BTN_A);

			// And event-driven kEarlyInput MUST have fired from the mapped sampler thread!
			const auto stats = sampler.Stats();
			W1_CHECK(stats.samples >= 8u);
			W1_CHECK(stats.reportsForwarded >= 1u);
			W1_CHECK(p0.AsyncEarlyInputsSent() >= 1u);

			// Switch mapped controller inactive (e.g. WUP-028 active) -> clears history & enters
			// idle backoff, then Stop() cancels 50 ms backoff and joins in < 30 ms!
			mappedActive.store(false, std::memory_order_release);
			(void)waitTimer.WaitUntilSteadyUs(Rollback::HighResPacingTimer::SteadyNowUs() + 5000ull, 0ull, nullptr);
			W1_CHECK(sampler.HistorySize() == 0u);
			const uint64_t stopStart = Rollback::HighResPacingTimer::SteadyNowUs();
			sampler.Stop();
			const uint64_t stopDurUs = Rollback::HighResPacingTimer::SteadyNowUs() - stopStart;
			W1_CHECK(!sampler.IsRunning());
			W1_CHECK(stopDurUs < 30'000ull);

			p0.Shutdown(true);
			p1.Shutdown(true);
			std::printf("[OK] TestW1_4_MappedHistory512AndSamplerCadence (samples=%llu, forwarded=%llu, stopMs=%.2f)\n",
				static_cast<unsigned long long>(stats.samples),
				static_cast<unsigned long long>(stats.reportsForwarded),
				static_cast<double>(stopDurUs) / 1000.0);
		}
	}

	// =========================================================================
	// #324 Fold-In: Steady 59.941 FPS anchor under 40% prepaid rollback bursts
	//               + compact [RollbackPerf] end-of-match summary telemetry
	// =========================================================================
	void Test324_PrepaidAnchorSteady5994CadenceAndRollbackPerf()
	{
		constexpr uint64_t kBaseUs = 16683ull; // 59.941 FPS
		constexpr int kFrames = 300;

		// 1. Steady 59.941 FPS soft-slew simulation across 300 frames with 40% prepaid rollback
		//    overruns (0.8..4.5 ms past pendingLiveDueUs) followed by clean bleed-off frames:
		//    - Cumulative phase debt stays strictly bounded <= kMaxOverrunRecoveryDebtUs (8000 us)
		//      so long-term cadence never slips like old ClampDeferredLiveDueUs (< 57.5 FPS).
		//    - On clean follow-up frames, ApplyOverrunRecoverySlewUs bleeds debt smoothly at
		//      <= 500 us/f (16.183 ms/f, zero 12-13 ms snapback!) back to 0.00 us total slip.
		const uint64_t tStart = 1'000'000ull;
		uint64_t anchoredNextWallUs = tStart;
		uint64_t legacyNextWallUs = tStart;
		uint64_t softSlewDebtUs = 0ull;
		uint64_t maxDebtSeenUs = 0ull;
		int prepaidOverrunCount = 0;
		for (int f = 0; f < kFrames; ++f)
		{
			const uint64_t slewPeriodUs = Rollback::ApplyOverrunRecoverySlewUs(
				kBaseUs, kBaseUs, 0, softSlewDebtUs);
			W1_CHECK(slewPeriodUs >= kBaseUs - Rollback::kMaxOverrunSlewPerFrameUs && slewPeriodUs <= kBaseUs);
			const uint64_t anchoredDue = anchoredNextWallUs + slewPeriodUs;
			const uint64_t legacyDue = legacyNextWallUs + kBaseUs;
			const bool isPrepaidBurst = ((f % 5) == 1) || ((f % 5) == 3); // 40% of frames!
			if (isPrepaidBurst)
			{
				const uint64_t overrunUs = 800ull + static_cast<uint64_t>((f % 4) * 1200ull); // 0.8..4.4 ms
				const uint64_t actualResimDoneUs = anchoredDue + overrunUs;
				const auto rec = Rollback::ResolvePrepaidDeferredDueUs(
					actualResimDoneUs, anchoredDue, kBaseUs, 0, 0, softSlewDebtUs);
				W1_CHECK(rec.overran);
				W1_CHECK(!rec.severeClamp);
				W1_CHECK(rec.scheduledDueUs == anchoredDue);
				W1_CHECK(rec.nextFrameWallUs == anchoredDue + rec.addedOverrunDebtUs);
				softSlewDebtUs += rec.addedOverrunDebtUs;
				W1_CHECK(softSlewDebtUs <= Rollback::kMaxOverrunRecoveryDebtUs);
				maxDebtSeenUs = std::max(maxDebtSeenUs, softSlewDebtUs);
				anchoredNextWallUs = rec.nextFrameWallUs;
				++prepaidOverrunCount;

				// Contrast with old ClampDeferredLiveDueUs: slips permanently on every overrun!
				legacyNextWallUs = Rollback::ClampDeferredLiveDueUs(legacyDue + overrunUs, legacyDue);
			}
			else
			{
				anchoredNextWallUs = anchoredDue;
				legacyNextWallUs = legacyDue;
			}
		}
		W1_CHECK(prepaidOverrunCount == 120);
		W1_CHECK(maxDebtSeenUs > 0ull && maxDebtSeenUs <= Rollback::kMaxOverrunRecoveryDebtUs);
		// Bleed off any remaining bounded debt over 20 clean frames -> exact 0.00 us total slip!
		constexpr int kDrainFrames = 20;
		for (int f = 0; f < kDrainFrames; ++f)
		{
			const uint64_t slewPeriodUs = Rollback::ApplyOverrunRecoverySlewUs(
				kBaseUs, kBaseUs, 0, softSlewDebtUs);
			W1_CHECK(slewPeriodUs >= kBaseUs - Rollback::kMaxOverrunSlewPerFrameUs && slewPeriodUs <= kBaseUs);
			anchoredNextWallUs += slewPeriodUs;
			legacyNextWallUs += kBaseUs;
		}
		W1_CHECK(softSlewDebtUs == 0ull);
		const uint64_t anchoredTotalUs = anchoredNextWallUs - tStart;
		const uint64_t legacyTotalUs = legacyNextWallUs - tStart;
		const double anchoredFps = (static_cast<double>(kFrames + kDrainFrames) * 1'000'000.0) / static_cast<double>(anchoredTotalUs);
		const double legacyFps = (static_cast<double>(kFrames + kDrainFrames) * 1'000'000.0) / static_cast<double>(legacyTotalUs);
		W1_CHECK(anchoredTotalUs == static_cast<uint64_t>(kFrames + kDrainFrames) * kBaseUs);
		W1_CHECK(anchoredFps > 59.93 && anchoredFps < 59.95);
		W1_CHECK(legacyFps < 57.6); // Old bug slipped >2.3 FPS under identical 40% overruns!

		// 1b. Soft-slew coordination with wiiunet drift pacing & critical-zone poll slice:
		{
			// Negative paceDeltaUs (-167 us) must NOT stack an extra -500 us on top (total speedup <= 500 us).
			uint64_t d = 2000ull;
			const uint64_t pNeg = Rollback::ApplyOverrunRecoverySlewUs(kBaseUs - 167ull, kBaseUs, -167, d);
			W1_CHECK(pNeg == kBaseUs - Rollback::kMaxOverrunSlewPerFrameUs);
			W1_CHECK(d == 1500ull);
			// Positive paceDeltaUs (+83 us slowdown) forgives debt instead of fighting wiiunet slowdown.
			const uint64_t pPos = Rollback::ApplyOverrunRecoverySlewUs(kBaseUs + 83ull, kBaseUs, 83, d);
			W1_CHECK(pPos == kBaseUs + 83ull);
			W1_CHECK(d == 1417ull);
			// Critical-zone poll slice drops to <= 500 us on high-res timers when prepaid is armed,
			// stays 1000 us on fallback timers, and survives hostile NaN/Inf burst EMA.
			W1_CHECK(Rollback::ResolvePacingPollSliceUs(6000ull, true, 5.0, true) == 500ull);
			W1_CHECK(Rollback::ResolvePacingPollSliceUs(12000ull, true, 5.0, true) == 1000ull);
			W1_CHECK(Rollback::ResolvePacingPollSliceUs(6000ull, true, 5.0, false) == 1000ull);
			W1_CHECK(Rollback::ResolvePacingPollSliceUs(500ull, true, 5.0, true) == 0ull);
			W1_CHECK(Rollback::ResolvePacingPollSliceUs(6000ull, true, std::numeric_limits<double>::quiet_NaN(), true) == 500ull);
			W1_CHECK(Rollback::ResolvePacingPollSliceUs(6000ull, true, std::numeric_limits<double>::infinity(), true) == 500ull);
		}

		// 2. On-time prepaid recovery folds incremental drift delta without double-applying,
		//    and never pulls the target earlier than nowUs.
		{
			const uint64_t nowUs = 200'000ull;
			const uint64_t pendingDue = 203'000ull;
			const auto recNeg = Rollback::ResolvePrepaidDeferredDueUs(nowUs, pendingDue, kBaseUs, 0, -400);
			W1_CHECK(!recNeg.overran && !recNeg.severeClamp);
			W1_CHECK(recNeg.nextFrameWallUs == 202'600ull);
			W1_CHECK(recNeg.scheduledDueUs == 202'600ull);
			W1_CHECK(recNeg.addedOverrunDebtUs == 0ull);

			// Unchanged drift delta (prior == live) -> zero double-application!
			const auto recSame = Rollback::ResolvePrepaidDeferredDueUs(nowUs, pendingDue, kBaseUs, -400, -400);
			W1_CHECK(!recSame.overran && recSame.nextFrameWallUs == pendingDue);

			// Severe > 1 frame stall (25 ms overrun > 16.683 ms) snaps anchor to nowUs cleanly.
			const auto recSevere = Rollback::ResolvePrepaidDeferredDueUs(pendingDue + 25'000ull, pendingDue, kBaseUs, 0, 0);
			W1_CHECK(recSevere.overran && recSevere.severeClamp);
			W1_CHECK(recSevere.nextFrameWallUs == pendingDue + 25'000ull);
			W1_CHECK(recSevere.scheduledDueUs == pendingDue + 25'000ull);
			W1_CHECK(recSevere.addedOverrunDebtUs == 0ull);
		}

		// 3. RollbackPerfTracker percentiles + compact 1-line [RollbackPerf] formatting (plain ASCII).
		Rollback::RollbackPerfTracker tracker{};
		for (int i = 0; i < 185; ++i)
			tracker.RecordFrameWallUs(16683ull);
		for (int i = 0; i < 12; ++i)
			tracker.RecordFrameWallUs(18200ull);
		for (int i = 0; i < 3; ++i)
			tracker.RecordFrameWallUs(24500ull);
		for (int i = 0; i < 36; ++i)
			tracker.RecordResimUs(2100ull);
		for (int i = 0; i < 4; ++i)
			tracker.RecordResimUs(6400ull);
		for (int i = 0; i < 5; ++i)
			tracker.NotePrepaidBurst(true, false);
		for (int i = 0; i < 12; ++i)
			tracker.NoteHoldRxDefer();
		tracker.NoteDiscreteCatchup();
		tracker.NoteDiscreteCatchup();
		tracker.ObserveFramesAhead(-0.62f);
		tracker.ObserveFramesAhead(0.41f);
		tracker.NoteStallMs(42ull);
		tracker.NoteSlowPaceFrame();
		tracker.NoteSlowPaceFrame();

		const auto snap = tracker.Snapshot();
		W1_CHECK(snap.frameSamples == 200u);
		W1_CHECK(snap.frameWallP50Ms <= snap.frameWallP95Ms);
		W1_CHECK(snap.frameWallP95Ms <= snap.frameWallP99Ms);
		W1_CHECK(snap.frameWallP99Ms <= snap.frameWallMaxMs);
		W1_CHECK(snap.frameWallP50Ms >= 16.5 && snap.frameWallP50Ms <= 17.5);
		W1_CHECK(snap.frameWallP95Ms >= 18.0 && snap.frameWallP95Ms <= 19.0);
		W1_CHECK(snap.frameWallP99Ms >= 24.0 && snap.frameWallP99Ms <= 25.0);
		W1_CHECK(snap.frameWallMaxMs >= 24.4 && snap.frameWallMaxMs <= 24.6);
		W1_CHECK(snap.resimSamples == 40u);
		W1_CHECK(snap.resimP95Ms >= 6.0 && snap.resimP95Ms <= snap.resimMaxMs);
		W1_CHECK(snap.prepaidOverruns == 5u);
		W1_CHECK(snap.holdRxDefers == 12u);
		W1_CHECK(snap.discreteCatchups == 2u);
		W1_CHECK(snap.maxAbsFramesAhead > 0.61 && snap.maxAbsFramesAhead < 0.63);
		W1_CHECK(snap.stallMaxMs == 42u);

		const std::string line = Rollback::FormatRollbackPerfLine(0, snap);
		W1_CHECK(line.find("[RollbackPerf] P0 frameWallMs(") == 0u);
		W1_CHECK(line.find("resimMs(") != std::string::npos);
		W1_CHECK(line.find("prepaidBursts=") != std::string::npos);
		W1_CHECK(line.find("prepaidOverruns=5") != std::string::npos);
		W1_CHECK(line.find("holdRxDefers=12") != std::string::npos);
		W1_CHECK(line.find("discreteCatchups=2") != std::string::npos);
		W1_CHECK(line.find("maxAhead=0.62") != std::string::npos);
		W1_CHECK(line.find("stallMaxMs=42") != std::string::npos);
		W1_CHECK(line.find("slowPacePct=1.0%") != std::string::npos);
		W1_CHECK(line.find("trigChatter=0/0") != std::string::npos);
		for (unsigned char ch : line)
			W1_CHECK(ch < 0x80u && ch != '\n' && ch != '\r');

		std::printf("[OK] Test324_PrepaidAnchorSteady5994CadenceAndRollbackPerf (anchored=%.3ffps vs legacy=%.2ffps; %s)\n",
			anchoredFps, legacyFps, line.c_str());
	}

	// =========================================================================
	// #397 Regression 1: Stale g_currentFrameDueNs across stall-bypass & session reset
	// =========================================================================
	void Test397_StaleFrameDueClearedAcrossStallBypassAndSessionReset()
	{
		std::array<uint8_t, 32> manifest{};
		manifest.fill(0x97u);

		Rollback::WiiuNetConfig cfg0{};
		cfg0.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		cfg0.sessionId = 0x57397001u;
		cfg0.localSlot = 0;
		cfg0.numPlayers = 3;
		cfg0.localDelay = 1;
		cfg0.maxRollback = 4;
		cfg0.enableEarlyInputs = false;
		cfg0.gcMode = true;
		cfg0.nominalFramePeriodUs = 16683u;
		cfg0.handshakeTimeoutMs = 4000u;
		cfg0.disconnectTimeoutUs = 4'000'000ull;
		cfg0.contentManifestHash = manifest;
		cfg0.bindHost = "127.0.0.1";
		cfg0.listenPort = 0u;

		Rollback::WiiuNetConfig cfg1 = cfg0;
		cfg1.localSlot = 1;
		Rollback::WiiuNetConfig cfg2 = cfg0;
		cfg2.localSlot = 2;

		const int startFail = g_failures;
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		Rollback::WiiuNetAdapter p2;
		std::string err0;
		std::string err1;
		std::string err2;
		W1_CHECK(p0.OpenSocket(cfg0, err0) && p1.OpenSocket(cfg1, err1) && p2.OpenSocket(cfg2, err2));
		if (g_failures > startFail)
			return;
		W1_CHECK(p0.SetPeer({ 1, "127.0.0.1", p1.BoundPort() }, err0));
		W1_CHECK(p0.SetPeer({ 2, "127.0.0.1", p2.BoundPort() }, err0));
		W1_CHECK(p1.SetPeer({ 0, "127.0.0.1", p0.BoundPort() }, err1));
		W1_CHECK(p1.SetPeer({ 2, "127.0.0.1", p2.BoundPort() }, err1));
		W1_CHECK(p2.SetPeer({ 0, "127.0.0.1", p0.BoundPort() }, err2));
		W1_CHECK(p2.SetPeer({ 1, "127.0.0.1", p1.BoundPort() }, err2));
		bool ok0 = false;
		bool ok1 = false;
		bool ok2 = false;
		std::thread t0([&]() { ok0 = p0.CompleteHandshake(err0, true); });
		std::thread t1([&]() { ok1 = p1.CompleteHandshake(err1, true); });
		std::thread t2([&]() { ok2 = p2.CompleteHandshake(err2, true); });
		t0.join();
		t1.join();
		t2.join();
		W1_CHECK(ok0 && ok1 && ok2);
		if (g_failures > startFail)
			return;

		// Handshake reset must clear any stale frame due timestamp from prior matches.
		W1_CHECK(Rollback::GetCurrentFrameDueNs() == 0LL);

		auto okLoad = [](int32_t) -> bool { return true; };
		std::vector<Rollback::WiiuNetAdvanceOp> ops0;
		std::vector<Rollback::WiiuNetAdvanceOp> ops1;
		std::vector<Rollback::WiiuNetAdvanceOp> ops2;
		const Rollback::PadInput neutral = MakeGcPadInput(0u);
		const uint64_t tStart = Rollback::WiiuNetAdapter::NowUs();

		// Sync frame 0 on all 3 peers (confirmed up to frame 1 via localDelay=1),
		// then push P0 to the maxRollback=4 wall (current_frame=6, 6 - 1 > 4) while P2 stops.
		W1_CHECK(p0.StepSession(neutral, tStart, okLoad, ops0, false));
		W1_CHECK(p1.StepSession(neutral, tStart, okLoad, ops1, false));
		W1_CHECK(p2.StepSession(neutral, tStart, okLoad, ops2, false));
		for (int f = 1; f <= 5; ++f)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p0.PollNetwork(now, false);
			W1_CHECK(p0.StepSession(neutral, now, okLoad, ops0, false));
		}

		// P1 sends a confirmed misprediction (BTN_X) for frame 2 while P2 remains stalled at frame 1,
		// so P0 hits a stalled resim-only plan (plan.step_count > 0 && plan.stalled == true) and
		// latches m_stallStartUs != 0.
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p1.PollNetwork(now, false);
			W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_X), now, okLoad, ops1, false));
		}
		bool enteredStalledResim = false;
		for (int attempt = 0; attempt < 20 && !enteredStalledResim; ++attempt)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p0.PollNetwork(now, false);
			if (p0.StepSession(neutral, now, okLoad, ops0, false))
			{
				if (!ops0.empty() && ops0.back().rollingBack)
					enteredStalledResim = true;
			}
			else
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		W1_CHECK(enteredStalledResim);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		W1_CHECK(p0.CurrentStallMs() >= 1u);

		// Simulate g_currentFrameDueNs still pointing to a pre-stall frame 35 ms in the past.
		// Without clearing it on the m_stallStartUs != 0 stall-bypass early return, the next
		// SampleLocalNetInput() sees ShouldQueryHistoricalAt() == true and replays stale pre-stall
		// controller state instead of live buttons!
		const uint64_t nowBeforeBypass = Rollback::WiiuNetAdapter::NowUs();
		const int64_t stalePreStallDueNs = static_cast<int64_t>(nowBeforeBypass - 35'000ull) * 1000LL;
		Rollback::SetCurrentFrameDueNs(stalePreStallDueNs);

		p0.PaceAndSampleSubframe(6, nullptr);
		const int64_t afterBypassDueNs = Rollback::GetCurrentFrameDueNs();
		W1_CHECK(afterBypassDueNs == 0LL);

		// Verify PadMonotonicTracker::ResolveScheduledRead with cleared due=0 samples live
		// released state (0) rather than rewinding to stale pre-stall BTN_X.
		using Clock = GameCube::Clock;
		const auto staleTp = Clock::time_point(std::chrono::nanoseconds(stalePreStallDueNs));
		const auto clearedTp = Clock::time_point(std::chrono::nanoseconds(afterBypassDueNs));
		const auto nowTp = Clock::now();
		GameCube::TimedHistory<GameCube::PadStatus, 16> hist{};
		GameCube::PadStatus preStallJump = GameCube::PadStatus::Neutral();
		preStallJump.buttons = GameCube::BTN_X;
		hist.Push(staleTp - std::chrono::milliseconds(2), preStallJump);
		hist.Push(staleTp, preStallJump);
		hist.Push(nowTp, GameCube::PadStatus::Neutral());

		auto readAt = [&](Clock::time_point t) noexcept -> std::optional<GameCube::PadStatus> {
			if (const GameCube::PadStatus* p = hist.At(t))
				return *p;
			return std::nullopt;
		};
		auto readLiveNeutral = []() noexcept -> std::optional<GameCube::PadStatus> {
			return GameCube::PadStatus::Neutral();
		};
		Rollback::PadMonotonicTracker<GameCube::PadStatus, 8> tracker{};
		auto liveRes = tracker.ResolveScheduledRead(0u, clearedTp, nowTp, true, readAt, readLiveNeutral);
		W1_CHECK(liveRes.has_value());
		W1_CHECK(!liveRes->fromHistory);
		W1_CHECK(liveRes->status.buttons == 0u);

		// Shutdown must also clear g_currentFrameDueNs so next match never inherits a stale anchor.
		Rollback::SetCurrentFrameDueNs(stalePreStallDueNs);
		p0.Shutdown(true);
		p1.Shutdown(true);
		p2.Shutdown(true);
		W1_CHECK(Rollback::GetCurrentFrameDueNs() == 0LL);

		std::printf("[OK] Test397_StaleFrameDueClearedAcrossStallBypassAndSessionReset\n");
	}

	// =========================================================================
	// #397 Regression 2: PacedSleepLead false-alarm wake finishes remaining slack
	// =========================================================================
	void Test397_PrepaidFalseAlarmFinishesPendingLiveWait()
	{
		// Pure helper boundary checks.
		W1_CHECK(Rollback::ShouldFinishPendingPrepaidLiveWait(false, false, false, 200'000ull, 195'000ull));
		W1_CHECK(!Rollback::ShouldFinishPendingPrepaidLiveWait(true, false, false, 200'000ull, 195'000ull));
		W1_CHECK(!Rollback::ShouldFinishPendingPrepaidLiveWait(false, true, false, 200'000ull, 195'000ull));
		W1_CHECK(!Rollback::ShouldFinishPendingPrepaidLiveWait(false, false, true, 200'000ull, 195'000ull));
		W1_CHECK(!Rollback::ShouldFinishPendingPrepaidLiveWait(false, false, false, 200'000ull, 200'000ull));
		W1_CHECK(!Rollback::ShouldFinishPendingPrepaidLiveWait(false, false, false, 200'000ull, 205'000ull));
		W1_CHECK(!Rollback::ShouldFinishPendingPrepaidLiveWait(false, false, false, 0ull, 195'000ull));

		const int startFail = g_failures;
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/false, /*periodUs=*/16683u));
		if (g_failures > startFail)
			return;

		p0.SetDeferLateRxMsOverride(0.0);
		auto okLoad = [](int32_t) -> bool { return true; };
		std::vector<Rollback::WiiuNetAdvanceOp> ops0;
		std::vector<Rollback::WiiuNetAdvanceOp> ops1;
		const Rollback::PadInput neutral = MakeGcPadInput(0u);
		const uint64_t tStart = Rollback::WiiuNetAdapter::NowUs();

		for (int f = 0; f <= 1; ++f)
		{
			const uint64_t now = tStart + static_cast<uint64_t>(f) * 1000ull;
			W1_CHECK(p0.StepSession(neutral, now, okLoad, ops0, false));
			W1_CHECK(p1.StepSession(neutral, now, okLoad, ops1, false));
		}
		for (int f = 2; f <= 4; ++f)
			W1_CHECK(p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
		for (int f = 2; f <= 3; ++f)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p1.PollNetwork(now, false);
			W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_B), now, okLoad, ops1, false));
		}

		// Arm PacedSleepLead early wake (several ms before scheduled live frame due).
		p0.PaceAndSampleSubframe(5, nullptr);
		W1_CHECK(p0.IsPrepaidRollbackPending());
		const uint64_t scheduledDueUs = static_cast<uint64_t>(Rollback::GetCurrentFrameDueNs() / 1000LL);
		const uint64_t wokeEarlyUs = Rollback::WiiuNetAdapter::NowUs();
		W1_CHECK(scheduledDueUs > wokeEarlyUs + 1000ull);

		// Drain pending rollback before TryFlushPrepaidRollback (simulating misprediction
		// resolved right as TryFlushPrepaidRollback polls the network).
		W1_CHECK(p0.FlushPendingRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0));
		const bool flushed = p0.TryFlushPrepaidRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0);
		W1_CHECK(!flushed);
		W1_CHECK(!p0.IsPrepaidRollbackPending());
		W1_CHECK(!p0.IsDisconnected());
		W1_CHECK(p0.HasPendingPrepaidLiveWait());

		// Finishing the remaining sleep slack via PaceAndSampleSubframe must wake right at
		// scheduledDueUs (NOT advance by another full 16.683 ms period!), clear
		// HasPendingPrepaidLiveWait(), and NOT inflate prepaidBursts telemetry.
		p0.PaceAndSampleSubframe(5, nullptr);
		W1_CHECK(!p0.HasPendingPrepaidLiveWait());
		const uint64_t afterWaitUs = Rollback::WiiuNetAdapter::NowUs();
		const uint64_t afterDueUs = static_cast<uint64_t>(Rollback::GetCurrentFrameDueNs() / 1000LL);
		W1_CHECK(afterWaitUs >= scheduledDueUs);
		W1_CHECK(afterDueUs == scheduledDueUs);
		W1_CHECK(afterWaitUs < scheduledDueUs + 10'000ull);
		W1_CHECK(p0.PerfSnapshot().prepaidBursts == 0u);

		// Live frame step submits cleanly on schedule.
		W1_CHECK(p0.StepSession(MakeGcPadInput(GameCube::BTN_Y), afterWaitUs, okLoad, ops0, false));

		// Direct-StepSession leak guard: if a direct caller skips PaceAndSampleSubframe after
		// a false-alarm TryFlushPrepaidRollback, StepSession must clear HasPendingPrepaidLiveWait().
		for (int f = 0; f < 3; ++f)
			W1_CHECK(p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
		for (int f = 0; f < 2; ++f)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p1.PollNetwork(now, false);
			W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_A), now, okLoad, ops1, false));
		}
		p0.PaceAndSampleSubframe(9, nullptr);
		W1_CHECK(p0.IsPrepaidRollbackPending());
		W1_CHECK(p0.FlushPendingRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0));
		W1_CHECK(!p0.TryFlushPrepaidRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0));
		W1_CHECK(p0.HasPendingPrepaidLiveWait());
		W1_CHECK(p0.StepSession(MakeGcPadInput(GameCube::BTN_Z), Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
		W1_CHECK(!p0.HasPendingPrepaidLiveWait());

		p0.Shutdown(true);
		p1.Shutdown(true);
		std::printf("[OK] Test397_PrepaidFalseAlarmFinishesPendingLiveWait\n");
	}

	// =========================================================================
	// #421: Default zero blind holdRx deferral, prepaid rollback own_late
	//       exclusion, inherited rollback overrun immunity, and audio slow-pace
	//       threshold gating.
	// =========================================================================
	void Test421_NoBlindHoldRxDeferralAndPrepaidOwnLateIsolation()
	{
		constexpr uint64_t kBaseUs = 16683ull;

		// 1. Inherited prior-frame rollback overrun debt must NOT mark a healthy 7 ms
		//    follow-up live frame as own_late, whereas BOTH a 49 FPS (20.4 ms/f) and a
		//    55 FPS (18.2 ms/f) genuine slow PC MUST still be detected as own_late.
		{
			const uint64_t scheduledDueUs = 1'000'000ull;
			const uint64_t actualStartLateUs = scheduledDueUs + 12'000ull; // Started 12 ms late from prior rollback overrun
			const uint64_t fastFinishUs = actualStartLateUs + 7'000ull;    // Healthy 7 ms live frame work
			const uint64_t effectiveDue =
				Rollback::ComputeEffectiveOwnLateDueUs(scheduledDueUs, actualStartLateUs, /*inheritedRollbackDebt=*/true);
			W1_CHECK(effectiveDue == actualStartLateUs);
			W1_CHECK(!Rollback::IsLocalFrameOwnLateUs(fastFinishUs, effectiveDue, kBaseUs, kBaseUs, false));

			// Genuine 55 FPS slow PC (18.2 ms/f with NO prior rollback): frame 2 starts 1.5 ms past
			// scheduledDueUs, so without rollback debt it accumulates against scheduledDueUs and flags ownLate!
			const uint64_t slow55Due = scheduledDueUs + kBaseUs;
			const uint64_t slow55Start = scheduledDueUs + 18'200ull;
			const uint64_t slow55Finish = slow55Start + 18'200ull;
			const uint64_t slow55EffDue =
				Rollback::ComputeEffectiveOwnLateDueUs(slow55Due, slow55Start, /*inheritedRollbackDebt=*/false);
			W1_CHECK(slow55EffDue == slow55Due);
			W1_CHECK(Rollback::IsLocalFrameOwnLateUs(slow55Finish, slow55EffDue, kBaseUs, kBaseUs, false));

			// Genuine 49 FPS slow PC (20.4 ms live work starting on schedule) MUST still flag ownLate!
			const uint64_t slowStartUs = scheduledDueUs;
			const uint64_t slowFinishUs = slowStartUs + 20'408ull;
			const uint64_t slowEffDue =
				Rollback::ComputeEffectiveOwnLateDueUs(scheduledDueUs, slowStartUs, /*inheritedRollbackDebt=*/false);
			W1_CHECK(Rollback::IsLocalFrameOwnLateUs(slowFinishUs, slowEffDue, kBaseUs, kBaseUs, false));

			// On-time prepaid rollback (prepaidResimFrames > 0, overran == false) MUST be excluded
			// from own_late (BrawlOnline late_after_rollback parity), while false-alarm early wake
			// (prepaidResimFrames == 0, overran == false) preserves normal own_late detection.
			W1_CHECK(Rollback::ShouldExcludePrepaidFromOwnLate(/*overran=*/false, /*prepaidResimFrames=*/2u));
			W1_CHECK(Rollback::ShouldExcludePrepaidFromOwnLate(/*overran=*/true, /*prepaidResimFrames=*/0u));
			W1_CHECK(!Rollback::ShouldExcludePrepaidFromOwnLate(/*overran=*/false, /*prepaidResimFrames=*/0u));
		}

		// 2. Host audio slow-pace rate gating: stays strictly 1.0x for fast-vs-fast or mild
		//    55-58 FPS VFX/hitstun peer_follow dips (>= 0.88x), and tracks confirmed deep
		//    slow-PC follow or slow local PC (< 0.88x).
		{
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(false, 1.0, false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(true, 0.985, false, 59.94, kBaseUs) == 1.0);
			// Bug #465 (JAVI#794): first peer_follow step (0.96) and mild 55-58 FPS dips (0.92, 0.89)
			// MUST stay strictly at 1.0x (zero BGM pitch shift).
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(true, 0.96, false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(true, 0.92, false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(true, 0.89, false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(false, 1.0, true, 55.0, kBaseUs) == 1.0);
			W1_CHECK(std::fabs(Rollback::ResolveHostAudioSlowPaceRate(true, 0.82, false, 59.94, kBaseUs) - 0.82) < 1e-9);
			const double local49 = Rollback::ResolveHostAudioSlowPaceRate(false, 1.0, true, 49.0, kBaseUs);
			W1_CHECK(local49 >= 0.80 && local49 <= 0.84);
			// Hostile NaN/negative inputs safely resolve to 1.0.
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(true, std::numeric_limits<double>::quiet_NaN(), false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(Rollback::ResolveHostAudioSlowPaceRate(true, -1.0, false, 59.94, kBaseUs) == 1.0);
		}

		// 3. Default WiiuNetAdapter (WITHOUT calling SetDeferLateRxMsOverride(0.0)) must NOT
		//    engage blind holdRx deferral: late packets must arrive immediately for PacedSleepLead
		//    with holdRxDefers == 0!
		const int startFail = g_failures;
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/false, /*periodUs=*/16683u));
		if (g_failures == startFail)
		{
			auto okLoad = [](int32_t) -> bool { return true; };
			std::vector<Rollback::WiiuNetAdvanceOp> ops0;
			std::vector<Rollback::WiiuNetAdvanceOp> ops1;
			const Rollback::PadInput neutral = MakeGcPadInput(0u);
			const uint64_t tStart = Rollback::WiiuNetAdapter::NowUs();
			for (int f = 0; f <= 1; ++f)
			{
				const uint64_t now = tStart + static_cast<uint64_t>(f) * 1000ull;
				W1_CHECK(p0.StepSession(neutral, now, okLoad, ops0, false));
				W1_CHECK(p1.StepSession(neutral, now, okLoad, ops1, false));
			}
			for (int f = 2; f <= 4; ++f)
				W1_CHECK(p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
			for (int f = 2; f <= 3; ++f)
			{
				const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
				p1.PollNetwork(now, false);
				W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_B), now, okLoad, ops1, false));
			}

			// Default configuration: PaceAndSampleSubframe must trigger PacedSleepLead directly
			// without deferring incoming packets into holdRx!
			p0.PaceAndSampleSubframe(5, nullptr);
			W1_CHECK(p0.IsPrepaidRollbackPending());
			W1_CHECK(!p0.HoldRxActive());
			W1_CHECK(p0.DeferredRxCount() == 0u);
			W1_CHECK(p0.PerfSnapshot().holdRxDefers == 0u);

			p0.Shutdown(true);
			p1.Shutdown(true);
		}
		std::printf("[OK] Test421_NoBlindHoldRxDeferralAndPrepaidOwnLateIsolation\n");
	}

	// =========================================================================
	// W2.1: DeferredLocalInputState pure invariants
	// =========================================================================
	void TestW2_1_DeferredLocalInputStateMachineAndInvariants()
	{
		Rollback::DeferredLocalInputState st{};
		W1_CHECK(!st.armed);
		W1_CHECK(!st.captured);
		W1_CHECK(!st.ShouldCaptureInRerun(500'000ull));

		// Arming with dueUs == 0 clears cleanly instead of triggering immediately.
		st.Arm(10ull, 0ull);
		W1_CHECK(!st.armed);
		W1_CHECK(!st.ShouldCaptureInRerun(500'000ull));

		// Arm for frame 10 at due = 200'000 us.
		st.Arm(10ull, 200'000ull);
		W1_CHECK(st.armed);
		W1_CHECK(!st.captured);
		W1_CHECK(!st.ShouldCaptureInRerun(199'999ull));
		W1_CHECK(st.ShouldCaptureInRerun(200'000ull));
		W1_CHECK(st.ShouldCaptureInRerun(205'000ull));

		// First capture latches due-time input; second capture is idempotently rejected.
		const Rollback::PadInput firstPad = MakeGcPadInput(GameCube::BTN_X, 180u, 96u);
		const Rollback::PadInput secondPad = MakeGcPadInput(GameCube::BTN_Y, 64u, 200u);
		W1_CHECK(st.Capture(firstPad, 200'100ull));
		W1_CHECK(st.captured);
		W1_CHECK(!st.ShouldCaptureInRerun(201'000ull));
		W1_CHECK(!st.Capture(secondPad, 201'000ull));

		// Mismatched expectedFrame rejects stale capture and clears state.
		Rollback::PadInput taken{};
		W1_CHECK(!st.TakeCaptured(11ull, taken));
		W1_CHECK(!st.armed);
		W1_CHECK(!st.captured);

		// Matching expectedFrame returns exact captured input and clears state.
		st.Arm(12ull, 300'000ull);
		W1_CHECK(st.Capture(firstPad, 300'050ull));
		W1_CHECK(st.TakeCaptured(12ull, taken));
		W1_CHECK(taken.hasRawGC);
		W1_CHECK(taken.rawGC.buttons == GameCube::BTN_X);
		W1_CHECK(taken.rawGC.stickX == 180u);
		W1_CHECK(taken.rawGC.stickY == 96u);
		W1_CHECK(!st.armed);
		W1_CHECK(!st.TakeCaptured(12ull, taken));

		// Armed but uncaptured clears cleanly on TakeCaptured.
		st.Arm(13ull, 400'000ull);
		W1_CHECK(!st.TakeCaptured(13ull, taken));
		W1_CHECK(!st.armed);

		std::printf("[OK] TestW2_1_DeferredLocalInputStateMachineAndInvariants\n");
	}

	// =========================================================================
	// W2.2: PacedSleepLead + ArmDeferredLocalInput mid-rerun capture & determinism
	// =========================================================================
	void TestW2_2_PacedSleepLeadDeferredMidRerunCaptureAndReplayDeterminism()
	{
		const int startFail = g_failures;
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/true, /*periodUs=*/16683u));
		if (g_failures > startFail)
			return;

		p0.SetDeferLateRxMsOverride(0.0);
		p1.SetDeferLateRxMsOverride(0.0);
		auto okLoad = [](int32_t) -> bool { return true; };
		std::vector<Rollback::WiiuNetAdvanceOp> ops0;
		std::vector<Rollback::WiiuNetAdvanceOp> ops1;
		const Rollback::PadInput neutral = MakeGcPadInput(0u);
		const uint64_t tStart = Rollback::WiiuNetAdapter::NowUs();

		for (int f = 0; f <= 1; ++f)
		{
			const uint64_t now = tStart + static_cast<uint64_t>(f) * 1000ull;
			W1_CHECK(p0.StepSession(neutral, now, okLoad, ops0, false));
			W1_CHECK(p1.StepSession(neutral, now, okLoad, ops1, false));
		}
		for (int f = 2; f <= 4; ++f)
			W1_CHECK(p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
		for (int f = 2; f <= 3; ++f)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p1.PollNetwork(now, false);
			W1_CHECK(p1.StepSession(MakeGcPadInput(GameCube::BTN_B), now, okLoad, ops1, false));
		}

		// 1) Arm PacedSleepLead early wake for live frame 5 -> arms DeferredLocalInput(5, due).
		p0.PaceAndSampleSubframe(5, nullptr);
		W1_CHECK(p0.IsPrepaidRollbackPending());
		W1_CHECK(p0.IsDeferredLocalInputArmed());
		W1_CHECK(!p0.HasCapturedDeferredLocalInput());
		const uint64_t scheduledDueUs = static_cast<uint64_t>(Rollback::GetCurrentFrameDueNs() / 1000LL);
		W1_CHECK(scheduledDueUs > 0ull);

		// Flush prepaid rollback ops; deferred local input stays armed across the resim burst.
		W1_CHECK(p0.TryFlushPrepaidRollback(Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0));
		W1_CHECK(!ops0.empty());
		W1_CHECK(p0.IsDeferredLocalInputArmed());

		// Before scheduledDueUs: ShouldCaptureDeferredLocalInputNow must remain false.
		if (const uint64_t beforeDue = Rollback::WiiuNetAdapter::NowUs(); beforeDue < scheduledDueUs)
		{
			W1_CHECK(!p0.ShouldCaptureDeferredLocalInputNow(beforeDue));
		}

		// Simulate prepaid resim burst crossing scheduledDueUs mid-rerun:
		// Wait until steady_clock >= scheduledDueUs and capture immediately at the rerun boundary.
		Rollback::HighResPacingTimer waitTimer(Rollback::PacingTimerMode::Auto);
		(void)waitTimer.WaitUntilSteadyUs(scheduledDueUs + 200ull, 0ull, nullptr);
		const uint64_t rerunCrossUs = Rollback::WiiuNetAdapter::NowUs();
		uint64_t deferredFrame = 0ull;
		W1_CHECK(p0.ShouldCaptureDeferredLocalInputNow(rerunCrossUs, &deferredFrame));
		W1_CHECK(deferredFrame == 5ull);

		const Rollback::PadInput dueButtonX = MakeGcPadInput(GameCube::BTN_X, 192u, 128u);
		W1_CHECK(p0.CaptureDeferredLocalInput(dueButtonX, rerunCrossUs));
		W1_CHECK(p0.HasCapturedDeferredLocalInput());
		W1_CHECK(!p0.ShouldCaptureDeferredLocalInputNow(rerunCrossUs + 500ull));
		W1_CHECK(p0.PerfSnapshot().deferredMidRerunCaptures == 1u);

		// Finishing PaceAndSampleSubframe after overrun must NOT invoke sampleLocal for stale early
		// suggestions and must preserve the captured deferred input until TakeDeferredLocalInput.
		bool earlyCallbackHit = false;
		p0.PaceAndSampleSubframe(5, [&](double) -> Rollback::PadInput {
			earlyCallbackHit = true;
			return neutral;
		});
		W1_CHECK(!earlyCallbackHit);
		W1_CHECK(p0.HasCapturedDeferredLocalInput());

		// TakeDeferredLocalInput commits exact captured BTN_X input before StepSession.
		Rollback::PadInput taken{};
		W1_CHECK(p0.TakeDeferredLocalInput(5ull, taken));
		W1_CHECK(taken.hasRawGC);
		W1_CHECK(taken.rawGC.buttons == GameCube::BTN_X);
		W1_CHECK(!p0.IsDeferredLocalInputArmed());

		// Step both peers through frame 6 (frame 5 + localDelay 1) and verify deterministic confirmed
		// inputs match bit-for-bit across both peers (.sm4rep parity, 0 desyncs).
		W1_CHECK(p0.StepSession(taken, Rollback::WiiuNetAdapter::NowUs(), okLoad, ops0, false));
		for (int i = 0; i < 6; ++i)
		{
			const uint64_t now = Rollback::WiiuNetAdapter::NowUs();
			p0.PollNetwork(now, false);
			p1.PollNetwork(now, false);
			(void)p1.StepSession(MakeGcPadInput(GameCube::BTN_A), now, okLoad, ops1, false);
			if (i >= 1)
				(void)p0.StepSession(neutral, now, okLoad, ops0, false);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		// Target frame submitted by frame 5 (local_delay=1) is confirmed frame 6.
		std::array<uint16_t, 8> btns0{};
		std::array<uint16_t, 8> btns1{};
		bool foundConfirmed = false;
		for (int32_t cf = 4; cf <= 7; ++cf)
		{
			if (p0.GetConfirmedFrameButtons(cf, btns0) && p1.GetConfirmedFrameButtons(cf, btns1))
			{
				W1_CHECK(btns0[0] == btns1[0]);
				W1_CHECK(btns0[1] == btns1[1]);
				if (btns0[0] == GameCube::BTN_X)
					foundConfirmed = true;
			}
		}
		W1_CHECK(foundConfirmed);

		// 2) ResetForNextMatchPreserveTransport and Shutdown must clear any armed deferred input.
		p0.ArmDeferredLocalInput(99ull, Rollback::WiiuNetAdapter::NowUs() + 50'000ull);
		W1_CHECK(p0.IsDeferredLocalInputArmed());
		W1_CHECK(p0.ResetForNextMatchPreserveTransport(1u, 0xCAFEBABEull, true));
		W1_CHECK(!p0.IsDeferredLocalInputArmed());

		p0.ArmDeferredLocalInput(100ull, Rollback::WiiuNetAdapter::NowUs() + 50'000ull);
		W1_CHECK(p0.IsDeferredLocalInputArmed());
		p0.Shutdown(true);
		p1.Shutdown(true);
		W1_CHECK(!p0.IsDeferredLocalInputArmed());

		std::printf("[OK] TestW2_2_PacedSleepLeadDeferredMidRerunCaptureAndReplayDeterminism\n");
	}

	// =========================================================================
	// W2.3: Non-G2.1 InputManager::update_thread 1000 Hz InputPollPacer tests
	// =========================================================================
	void TestW2_3_InputPollPacer1000HzCadenceAndLockFairness()
	{
		// Pure InputPollCadence determinism & lock-fairness verification.
		InputPollCadence c{};
		c.Reset(100'000ull);

		// Fast 50 us poll with active mapped pad -> exact 1000 us grid, no idle penalty.
		c.OnPollStart(100'000ull);
		W1_CHECK(c.ComputeNextWakeUs(100'000ull, 100'050ull, /*hadActivePad=*/true) == 101'000ull);
		W1_CHECK(c.idleEnforcedCount == 0u);
		W1_CHECK(c.missedPeriodsSkipped == 0u);

		// Slow 500 us poll -> idlePerBusy = 3 enforces earliest = end + 1500 us (<= 25% busy duty).
		c.OnPollStart(101'000ull);
		W1_CHECK(c.ComputeNextWakeUs(101'000ull, 101'500ull, /*hadActivePad=*/true) == 103'000ull);
		W1_CHECK(c.idleEnforcedCount == 1u);

		// OS stall skipping 6 periods -> skips missed grid slots cleanly with zero burst catch-up.
		c.OnPollStart(109'100ull);
		W1_CHECK(c.missedPeriodsSkipped >= 6u);
		const uint64_t afterStallWake = c.ComputeNextWakeUs(109'100ull, 109'140ull, /*hadActivePad=*/true);
		W1_CHECK(afterStallWake > 109'140ull && afterStallWake <= 111'000ull);

		// Idle backoff when no mapped VPAD/WPAD is attached (GC-only / idle saves wakeups).
		const uint64_t backoffWake = c.ComputeNextWakeUs(110'000ull, 110'010ull, /*hadActivePad=*/false);
		W1_CHECK(backoffWake == 114'010ull);
		W1_CHECK(c.inactiveBackoffCount == 1u);

		// Snaps straight back to 1000 us grid once a mapped pad attaches.
		c.OnPollStart(114'010ull);
		W1_CHECK(c.ComputeNextWakeUs(114'010ull, 114'050ull, /*hadActivePad=*/true) == 115'010ull);

		// Live timer precision & instant shutdown cancel verification.
		InputPollPacer pacer(InputPollTimerMode::Auto);
#if defined(_WIN32)
		W1_CHECK(pacer.IsHighResolution());
#endif
		const uint64_t t0 = InputPollPacer::SteadyNowUs();
		for (int i = 1; i <= 8; ++i)
			W1_CHECK(pacer.WaitUntilSteadyUs(t0 + static_cast<uint64_t>(i) * 1000ull));
		const uint64_t elapsed8Ms = InputPollPacer::SteadyNowUs() - t0;
		W1_CHECK(elapsed8Ms >= 7'000ull && elapsed8Ms < 25'000ull);

		// Cancel wakes a 500 ms wait immediately (< 30 ms).
		std::atomic<bool> waiterDone{ false };
		const uint64_t cancelTarget = InputPollPacer::SteadyNowUs() + 500'000ull;
		std::thread waiter([&]() {
			const bool completed = pacer.WaitUntilSteadyUs(cancelTarget);
			W1_CHECK(!completed);
			waiterDone.store(true, std::memory_order_release);
		});
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		const uint64_t cancelT0 = InputPollPacer::SteadyNowUs();
		pacer.Cancel();
		waiter.join();
		const uint64_t cancelElapsed = InputPollPacer::SteadyNowUs() - cancelT0;
		W1_CHECK(waiterDone.load(std::memory_order_acquire));
		W1_CHECK(cancelElapsed < 30'000ull);

		std::printf("[OK] TestW2_3_InputPollPacer1000HzCadenceAndLockFairness\n");
	}

	// =========================================================================
	// W2.4: Live input-delay.json parsing & Offline 0%-interference invariant
	// =========================================================================
	void TestW2_4_OfflineDelayIpcAndZeroInterference()
	{
		using namespace ForGloryOnline;

		// Offline-only update toggles explicit offline delay without disturbing online delay.
		const auto off2 = ParseInputDelayIpcValues(std::nullopt, 2, std::nullopt);
		W1_CHECK(off2.valid);
		W1_CHECK(!off2.hasOnlineSetting);
		W1_CHECK(off2.hasOfflineSetting);
		W1_CHECK(off2.offlinePolicy.enabled);
		W1_CHECK(!off2.offlinePolicy.matchOnlineDelay);
		W1_CHECK(off2.offlinePolicy.explicitFrames == 2);

		// Offline delay 0 disables offline delay cleanly (0% interference).
		const auto off0 = ParseInputDelayIpcValues(std::nullopt, 0, std::nullopt);
		W1_CHECK(off0.valid);
		W1_CHECK(off0.hasOfflineSetting);
		W1_CHECK(!off0.offlinePolicy.enabled);
		W1_CHECK(off0.offlinePolicy.explicitFrames == 0);

		// High explicit offline frames (7..9) clamp cleanly to kMaxInputDelayFrames (6).
		const auto off8 = ParseInputDelayIpcValues(8, 8, std::nullopt);
		W1_CHECK(off8.valid);
		W1_CHECK(off8.hasOnlineSetting && off8.onlinePolicy.mode == DelayMode::Fixed && off8.onlinePolicy.fixedFrames == 6);
		W1_CHECK(off8.hasOfflineSetting && off8.offlinePolicy.enabled && off8.offlinePolicy.explicitFrames == 6);

		// Invalid values rejected fail-closed.
		W1_CHECK(!ParseInputDelayIpcValues(std::nullopt, -1, std::nullopt).valid);
		W1_CHECK(!ParseInputDelayIpcValues(std::nullopt, 10, std::nullopt).valid);
		W1_CHECK(!ParseInputDelayIpcValues(-4, std::nullopt, std::nullopt).valid);

		// Runtime suppression gate: strictly 0 in Menus, Online, Rollback, and Replay playback.
		DelayPolicyConfig onlineAuto{};
		onlineAuto.mode = DelayMode::Auto;
		onlineAuto.profile = AutoDelayProfile::Normal;
		OfflineDelayRuntimeState rt{};
		rt.inOfflineMatch = true;
		W1_CHECK(ComputeEffectiveOfflineDelayFrames(off2.offlinePolicy, onlineAuto, 2, rt) == 2);
		W1_CHECK(ComputeEffectiveOfflineDelayFrames(off0.offlinePolicy, onlineAuto, 2, rt) == 0);

		rt.rollbackActive = true;
		W1_CHECK(ComputeEffectiveOfflineDelayFrames(off2.offlinePolicy, onlineAuto, 2, rt) == 0);
		rt.rollbackActive = false;
		rt.replayPlayback = true;
		W1_CHECK(ComputeEffectiveOfflineDelayFrames(off2.offlinePolicy, onlineAuto, 2, rt) == 0);
		rt.replayPlayback = false;
		rt.inOnlineMenuOrRoom = true;
		W1_CHECK(ComputeEffectiveOfflineDelayFrames(off2.offlinePolicy, onlineAuto, 2, rt) == 0);
		rt.inOnlineMenuOrRoom = false;
		rt.inOfflineMatch = false;
		W1_CHECK(ComputeEffectiveOfflineDelayFrames(off2.offlinePolicy, onlineAuto, 2, rt) == 0);

		// OfflineInputDelayControllerBank: 0-frame pass-through & smooth live 0 -> 2 -> 1 -> 0 transition.
		OfflineInputDelayControllerBank bank{};
		for (uint64_t f = 1u; f <= 5u; ++f)
		{
			OfflineGcPadSample s{};
			s.connected = true;
			s.buttons = static_cast<uint16_t>(f);
			W1_CHECK(!bank.ApplyGcPortAtFrame(0, 0u, f, s));
			W1_CHECK(s.buttons == static_cast<uint16_t>(f)); // 0% interference bypass
		}
		// Switch live to 2f delay on frames 6..9, then shrink live to 1f on frames 10..11, then 0f on frame 12.
		for (uint64_t f = 6u; f <= 9u; ++f)
		{
			OfflineGcPadSample s{};
			s.connected = true;
			s.buttons = static_cast<uint16_t>(100u + f);
			W1_CHECK(bank.ApplyGcPortAtFrame(0, 2u, f, s));
			if (f >= 8u)
				W1_CHECK(s.buttons == static_cast<uint16_t>(100u + f - 2u));
		}
		{
			OfflineGcPadSample s{};
			s.connected = true;
			s.buttons = 110u;
			W1_CHECK(bank.ApplyGcPortAtFrame(0, 1u, 10u, s));
			W1_CHECK(s.buttons == 109u);
		}
		{
			OfflineGcPadSample s{};
			s.connected = true;
			s.buttons = 111u;
			W1_CHECK(!bank.ApplyGcPortAtFrame(0, 0u, 11u, s));
			W1_CHECK(s.buttons == 111u);
		}

		std::printf("[OK] TestW2_4_OfflineDelayIpcAndZeroInterference\n");
	}

	// =========================================================================
	// W3.1: Red-Before-Fix BrawlOnline Subframe Parity & Live Delay Regression
	//   - Piggybacked kEarlyInput deferred under holdRx (while non-piggybacked passes through)
	//   - Stale pre-read async hardware/mapped report (nowUs < m_lastLiveSubmitUs) rejected
	//   - Mid-match live input delay change via WiiuNetCoreTransport::SetInputDelay shifts
	//     effective delay cleanly mid-match with 0 desyncs and byte-identical confirmed frames
	// =========================================================================
	void TestW3_1_LiveDelayAndPiggybackHoldRxParity()
	{
		// 1) PacketDeferrableUnderHoldRx must defer piggybacked kEarlyInput (confirmed piggyback
		//    frames cannot trigger a tail rollback inside hold_rx!) while passing non-piggybacked
		//    pure early suggestions straight through.
		{
			wiiunet::WirePacket pureEarly{};
			pureEarly.type = wiiunet::PacketType::kEarlyInput;
			pureEarly.session_id = 0x57330001u;
			pureEarly.sender_slot = 0u;
			pureEarly.early.frame = 20;
			pureEarly.early.port = 0u;
			pureEarly.early.flags = 0u;
			pureEarly.early.seq = 1u;
			std::array<uint8_t, wiiunet::kMaxDatagramBytes> pureBuf{};
			size_t pureLen = 0u;
			W1_CHECK(wiiunet::encode_wire_packet(pureEarly, pureBuf, pureLen, wiiunet::smash4::kSmash4InputSize));
			W1_CHECK(!Rollback::PacketDeferrableUnderHoldRx(pureBuf.data(), pureLen));

			wiiunet::WirePacket piggyEarly = pureEarly;
			piggyEarly.has_early_piggyback = true;
			piggyEarly.early.flags = wiiunet::kEarlyFlagHasPiggyback;
			piggyEarly.piggy_latest_frame = 19;
			piggyEarly.piggy_ack_frame = 18;
			piggyEarly.piggy_count = 1u;
			std::array<uint8_t, wiiunet::kMaxDatagramBytes> piggyBuf{};
			size_t piggyLen = 0u;
			W1_CHECK(wiiunet::encode_wire_packet(piggyEarly, piggyBuf, piggyLen, wiiunet::smash4::kSmash4InputSize));
			W1_CHECK(Rollback::PacketDeferrableUnderHoldRx(piggyBuf.data(), piggyLen));
		}

		// 2) Stale pre-read hardware/mapped report (timestamp strictly before m_lastLiveSubmitUs)
		//    MUST be rejected by SubmitAsyncEarlyInput (BrawlOnline InputSuggest.cpp:147).
		{
			Rollback::WiiuNetAdapter p0;
			Rollback::WiiuNetAdapter p1;
			const bool pairOk = OpenAndHandshakePair(p0, p1, /*localDelay=*/2, /*enableEarlyInputs=*/true);
			W1_CHECK(pairOk);
			if (pairOk)
			{
				auto noLoad = [](int32_t) -> bool { return true; };
				std::vector<Rollback::WiiuNetAdvanceOp> ops0;
				std::vector<Rollback::WiiuNetAdvanceOp> ops1;
				const Rollback::PadInput neutral = MakeGcPadInput(0u);
				const uint64_t t0 = Rollback::WiiuNetAdapter::NowUs();
				W1_CHECK(p0.StepSession(neutral, t0, noLoad, ops0, false));
				W1_CHECK(p1.StepSession(neutral, t0, noLoad, ops1, false));

				// Timestamp 500 us BEFORE t0 (stale pre-read report) MUST be rejected!
				W1_CHECK(!p0.SubmitAsyncEarlyInput(MakeGcPadInput(GameCube::BTN_A), t0 - 500ull));
				W1_CHECK(p0.AsyncEarlyInputsSent() == 0u);

				// Timestamp AFTER t0 MUST be accepted!
				W1_CHECK(p0.SubmitAsyncEarlyInput(MakeGcPadInput(GameCube::BTN_A), t0 + 2000ull));
				W1_CHECK(p0.AsyncEarlyInputsSent() == 1u);

				// 2b) Real 2P piggybacked kEarlyInput arriving while P1 is under holdRx=true:
				//     - P0 submits frame 1 live input (so P0 has unacked confirmed frame 3),
				//       then sends a 1000 Hz async early press (BTN_B) -> piggybacks confirmed frames!
				//     - P1 polls with holdRx=true: MUST peek the future early suggestion immediately
				//       (DeferredEarlyPeeks >= 1) while deferring confirmed piggyback frames
				//       (DeferredRxCount >= 1, P1's confirmed_frame does not advance yet)!
				//     - When P1 subsequently polls with holdRx=false, deferred confirmed frames drain!
				const uint64_t t1 = t0 + 16683ull;
				W1_CHECK(p0.StepSession(MakeGcPadInput(GameCube::BTN_X), t1, noLoad, ops0, false));
				W1_CHECK(p0.SubmitAsyncEarlyInput(MakeGcPadInput(GameCube::BTN_B), t1 + 3000ull));
				const int32_t p1Peer0ConfirmedBeforeHold = p1.SessionStats().peers[0].last_confirmed_frame;
				for (int tries = 0; tries < 20 && p1.DeferredEarlyPeeks() == 0u; ++tries)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
					p1.PollNetwork(t1 + 4000ull + static_cast<uint64_t>(tries) * 1000ull, /*holdRx=*/true);
				}
				W1_CHECK(p1.DeferredEarlyPeeks() >= 1u);
				W1_CHECK(p1.DeferredRxCount() >= 1u);
				W1_CHECK(p1.SessionStats().peers[0].last_confirmed_frame == p1Peer0ConfirmedBeforeHold);

				// Draining with holdRx=false commits P0's deferred piggybacked confirmed frame 3!
				p1.PollNetwork(t1 + 25000ull, /*holdRx=*/false);
				W1_CHECK(p1.DeferredRxCount() == 0u);
				W1_CHECK(p1.SessionStats().peers[0].last_confirmed_frame > p1Peer0ConfirmedBeforeHold);
			}
			p0.RequestStop();
			p0.Shutdown(true);
			p1.RequestStop();
			p1.Shutdown(true);
		}

		// 3) Mid-match live delay switching via WiiuNetCoreTransport::SetInputDelay (UP 1 -> 3,
		//    then DOWN 3 -> 0) MUST take effect on the live session (not stay frozen at 1f)
		//    while keeping both peers' confirmed frame streams 100% bit-identical (0 desyncs)!
		{
			ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport tr0;
			ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport tr1;
			auto pickPort = []() -> uint16_t {
				wiiunet::RollbackTransport probe;
				std::string e;
				if (!probe.open("127.0.0.1", 0u, {}, {}, e)) return 0u;
				const uint16_t p = probe.bound_port();
				probe.close();
				return p;
			};
			const uint16_t port0 = pickPort();
			const uint16_t port1 = pickPort();
			W1_CHECK(port0 != 0u && port1 != 0u && port0 != port1);

			ForGloryOnline::DelayPolicyConfig fixed1{};
			fixed1.mode = ForGloryOnline::DelayMode::Fixed;
			fixed1.fixedFrames = 1;
			tr0.ConfigureDelayPolicy(fixed1);
			tr1.ConfigureDelayPolicy(fixed1);

			std::array<uint8_t, 32> manifest{};
			manifest.fill(0x7Bu);
			auto makeHo = [&](int localSlot, uint16_t lp, uint16_t rp) {
				BrawlOnlineCore::MatchHandover ho{};
				ho.matchId = "w3-live-delay-test";
				ho.localSlot = localSlot;
				ho.localPort = lp;
				BrawlOnlineCore::MatchedPlayer mp0{};
				mp0.slot = 0; mp0.isLocal = (localSlot == 0);
				mp0.displayName = "P0"; mp0.connectCode = "P0#000";
				if (!mp0.isLocal) { mp0.endpointIp = "127.0.0.1"; mp0.endpointPort = rp; }
				BrawlOnlineCore::MatchedPlayer mp1{};
				mp1.slot = 1; mp1.isLocal = (localSlot == 1);
				mp1.displayName = "P1"; mp1.connectCode = "P1#001";
				if (!mp1.isLocal) { mp1.endpointIp = "127.0.0.1"; mp1.endpointPort = rp; }
				ho.players = { mp0, mp1 };
				return ho;
			};
			std::string err0;
			std::string err1;
			W1_CHECK(tr0.ConfigureFromHandover(makeHo(0, port0, port1), manifest, 0x03u, nullptr, &err0));
			W1_CHECK(tr1.ConfigureFromHandover(makeHo(1, port1, port0), manifest, 0x03u, nullptr, &err1));
			bool c0 = false;
			bool c1 = false;
			std::thread ct0([&]() { c0 = tr0.StartSession(0u, 0u, 4000u); });
			std::thread ct1([&]() { c1 = tr1.StartSession(0u, 0u, 4000u); });
			ct0.join();
			ct1.join();
			W1_CHECK(c0 && c1);

			if (c0 && c1)
			{
				auto onSave = [](int32_t, uint32_t*) {};
				auto onLoad = [](int32_t) -> bool { return true; };
				std::vector<std::array<uint16_t, 2>> log0;
				std::vector<std::array<uint16_t, 2>> log1;
				auto recordOps = [](const std::vector<Rollback::GekkoAdvanceOp>& ops, std::vector<std::array<uint16_t, 2>>& log) {
					for (const auto& op : ops)
					{
						if (op.frame < 0) continue;
						const size_t idx = static_cast<size_t>(op.frame);
						if (log.size() <= idx) log.resize(idx + 1u);
						log[idx][0] = op.gcInputs[0].buttons;
						log[idx][1] = op.gcInputs[1].buttons;
					}
				};
				auto stepBoth = [&](const Rollback::PadInput& in0, const Rollback::PadInput& in1) {
					std::vector<Rollback::GekkoAdvanceOp> ops0;
					std::vector<Rollback::GekkoAdvanceOp> ops1;
					bool ok0 = false;
					bool ok1 = false;
					std::thread s0([&]() { ok0 = tr0.StepSession(in0, onSave, onLoad, ops0); });
					std::thread s1([&]() { ok1 = tr1.StepSession(in1, onSave, onLoad, ops1); });
					s0.join();
					s1.join();
					W1_CHECK(ok0 && ok1);
					recordOps(ops0, log0);
					recordOps(ops1, log1);
					tr0.PollNetwork();
					tr1.PollNetwork();
				};

				// Frames 0..9 at 1f delay (marker BTN_A on frame 5 -> executed at frame 6;
				// frame 9 carries mapped VPAD hold 0x0000ABCD -> committed to frame 10).
				Rollback::ResetDelayedLocalMappedVpadHold();
				for (int f = 0; f < 10; ++f)
				{
					Rollback::PadInput p0In = MakeGcPadInput(f == 5 ? GameCube::BTN_A : 0u);
					if (f == 9) p0In.rawMappedVpadButtons = 0x0000ABCDu;
					stepBoth(p0In, MakeGcPadInput(0u));
				}
				W1_CHECK(log0.size() > 6u && log0[6][0] == GameCube::BTN_A);

				// Mid-match switch UP: 1f -> 3f before frame 10!
				// Frame 10 submits to target 13 (10 + 3) and fills intermediate repeated frames 11 & 12
				// with frame 9's carried hold (0x0000ABCD), while placing 0x00001234 at frame 13.
				tr0.SetInputDelay(3);
				W1_CHECK(tr0.InputDelay() == 3);
				for (int f = 10; f < 22; ++f)
				{
					Rollback::PadInput p0In = MakeGcPadInput(f == 10 ? GameCube::BTN_X : 0u);
					p0In.rawMappedVpadButtons = (f == 10) ? 0x00001234u : 0u;
					stepBoth(p0In, MakeGcPadInput(0u));
					if (f == 10)
					{
						// Check immediately after frame 10 (before in-process tr1 advances to target 13).
						W1_CHECK(Rollback::GetDelayedLocalMappedVpadHold(12u) == 0x0000ABCDu);
						W1_CHECK(Rollback::GetDelayedLocalMappedVpadHold(13u) == 0x00001234u);
					}
				}
				W1_CHECK(log0.size() > 13u);
				if (log0.size() > 13u)
				{
					W1_CHECK(log0[11][0] == 0u);
					W1_CHECK(log0[12][0] == 0u);
					W1_CHECK(log0[13][0] == GameCube::BTN_X);
				}

				// Mid-match ConfigureDelayPolicy(Auto Smooth) also takes effect live!
				ForGloryOnline::DelayPolicyConfig fixed4{};
				fixed4.mode = ForGloryOnline::DelayMode::Fixed;
				fixed4.fixedFrames = 4;
				tr0.ConfigureDelayPolicy(fixed4);
				W1_CHECK(tr0.InputDelay() == 4);
				W1_CHECK(tr0.BuildNetHudMetrics().inputDelay == 4);

				// Mid-match switch DOWN: 4f -> 0f before frame 22!
				// Frames 22, 23, 24 are already committed (from frames 19, 20, 21 + 3f);
				// frame 25 is the first live frame at 0f delay -> BTN_Y on frame 25 executes at frame 25!
				tr0.SetInputDelay(0);
				W1_CHECK(tr0.InputDelay() == 0);
				W1_CHECK(tr0.BuildNetHudMetrics().inputDelay == 0);
				for (int f = 22; f < 34; ++f)
					stepBoth(MakeGcPadInput(f == 25 ? GameCube::BTN_Y : 0u), MakeGcPadInput(0u));
				W1_CHECK(log0.size() > 25u);
				if (log0.size() > 25u)
					W1_CHECK(log0[25][0] == GameCube::BTN_Y);

				// Verify post-switch 1000 Hz early input suggestion still fires cleanly at 0f delay!
				const uint64_t earlyBefore = tr0.Stats().suggestionsSent;
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				W1_CHECK(tr0.OnMappedSubframeReport(MakeGcPadInput(GameCube::BTN_A), GameCube::Clock::now()));
				W1_CHECK(tr0.Stats().suggestionsSent > earlyBefore);

				// Drain tail frames so both peers have identical confirmed history.
				for (int f = 34; f < 46; ++f)
					stepBoth(MakeGcPadInput(0u), MakeGcPadInput(0u));

				const size_t checkN = std::min<size_t>({ log0.size(), log1.size(), 36u });
				W1_CHECK(checkN >= 30u);
				for (size_t f = 0u; f < checkN; ++f)
				{
					W1_CHECK(log0[f][0] == log1[f][0]);
					W1_CHECK(log0[f][1] == log1[f][1]);
				}
				W1_CHECK(tr0.Stats().desyncsDetected == 0u);
				W1_CHECK(tr1.Stats().desyncsDetected == 0u);
			}
			tr0.Shutdown();
			tr1.Shutdown();
		}

		// 4) Non-late PresentHold decoupling check: IsLocalFrameOwnLateUs never false-triggers
		//    from vkPresentThread holding a frame (PPC cadence stays at 16.683 ms).
		{
			const uint64_t baseUs = 16683ull;
			const uint64_t prevDue = 1'000'000ull;
			W1_CHECK(!Rollback::IsLocalFrameOwnLateUs(prevDue + baseUs + 1500ull, prevDue, baseUs, baseUs, false));
			W1_CHECK(Rollback::IsLocalFrameOwnLateUs(prevDue + baseUs + 2500ull, prevDue, baseUs, baseUs, false));
		}

		// 5) Real file-based online/input-delay.json -> PollInputDelayIpcLocked -> game-status.json
		//    live update verification (both Fixed and Auto profiles + offline delay handoff).
		{
			namespace fs = std::filesystem;
			const fs::path tmpDir = fs::temp_directory_path() / "forglory_w3_live_delay_ipc_test";
			std::error_code ec;
			fs::remove_all(tmpDir, ec);
			fs::create_directories(tmpDir, ec);
			{
				std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
				const fs::path prevOnlineDir = ForGloryOnline::CoreBackend::Detail::g_onlineDir;
				const std::string prevReqId = ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId;
				const auto prevOffPol = ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy;
				const auto prevOnPol = ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy();
				const auto prevLastOn = ForGloryOnline::CoreBackend::Detail::g_lastOnlineDelayFrames;

				ForGloryOnline::CoreBackend::Detail::g_onlineDir = tmpDir;
				ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId.clear();

				// Write Fixed 4f + offlineDelay 4f into online/input-delay.json
				{
					std::ofstream out(tmpDir / "input-delay.json", std::ios::binary | std::ios::trunc);
					out << R"({"version":1,"id":"req-live-4f","inputDelay":4,"offlineDelay":4})";
				}
				ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().mode == ForGloryOnline::DelayMode::Fixed);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().fixedFrames == 4);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy.enabled);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy.explicitFrames == 4);
				W1_CHECK(!fs::exists(tmpDir / "input-delay.json", ec));

				// Duplicate request ID MUST be ignored cleanly (idempotent)
				{
					std::ofstream out(tmpDir / "input-delay.json", std::ios::binary | std::ios::trunc);
					out << R"({"version":1,"id":"req-live-4f","inputDelay":1,"offlineDelay":1})";
				}
				ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().fixedFrames == 4);

				// Switch live to Auto Smooth (-2) + offlineDelay 0 (off)
				{
					std::ofstream out(tmpDir / "input-delay.json", std::ios::binary | std::ios::trunc);
					out << R"({"version":1,"id":"req-live-auto-smooth","inputDelay":-2,"offlineDelay":0})";
				}
				ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().mode == ForGloryOnline::DelayMode::Auto);
				W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().profile == ForGloryOnline::AutoDelayProfile::Smooth);
				W1_CHECK(!ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy.enabled);

				// Verify game-status.json recorded the latest request ID cleanly
				{
					std::ifstream in(tmpDir / "game-status.json", std::ios::binary);
					std::string statusJson((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
					W1_CHECK(statusJson.find("\"req-live-auto-smooth\"") != std::string::npos);
				}

				// Restore global CoreBackend state
				ForGloryOnline::CoreBackend::Detail::g_onlineDir = prevOnlineDir;
				ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId = prevReqId;
				ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy = prevOffPol;
				ForGloryOnline::CoreBackend::Detail::g_transport.ConfigureDelayPolicy(prevOnPol);
				ForGloryOnline::CoreBackend::Detail::g_lastOnlineDelayFrames = prevLastOn;
			}
			fs::remove_all(tmpDir, ec);
		}

		std::printf("[OK] TestW3_1_LiveDelayAndPiggybackHoldRxParity\n");
	}

	// =========================================================================
	// Subframe GC (nn_hpad / OnHardwareGCReport + TimedHistory) & Mapped
	// (InputPollPacer + MappedHistory) 1000 Hz Self-Test Injector + Auditor
	// =========================================================================
	void TestSubframeGcAndMappedSelfTestInjectorAndTapAuditor()
	{
		static_assert(Rollback::kSubframeTriggerShieldLine == wiiunet::smash4::kTriggerLine,
			"Trigger shield threshold must match retail Smash 4 hpad_policy");
		static_assert(Rollback::kSubframeTriggerMax == wiiunet::smash4::kTriggerMax,
			"Trigger max must match retail nn_hpad HPAD_TRIGGER_MAX");

		// 1. Env parsing: strictly inert when unset / off / invalid; deterministic mode & modifier resolution.
		W1_CHECK(!Rollback::ParseSubframeSelfTestEnv(nullptr, 1u).Enabled());
		W1_CHECK(!Rollback::ParseSubframeSelfTestEnv("", 1u).Enabled());
		W1_CHECK(!Rollback::ParseSubframeSelfTestEnv("0", 1u).Enabled());
		W1_CHECK(!Rollback::ParseSubframeSelfTestEnv("off", 2u).Enabled());
		W1_CHECK(!Rollback::ParseSubframeSelfTestEnv("bogus_mode", 1u).Enabled());
		W1_CHECK(!Rollback::ParseSubframeSelfTestEnv("auto", 0u).Enabled());

		{
			const auto cGc = Rollback::ParseSubframeSelfTestEnv("gc_subframe,seed=3,period_us=1000", 0u);
			W1_CHECK(cGc.mode == Rollback::SubframeSelfTestMode::Gc1000Hz);
			W1_CHECK(cGc.seed == 3u);
			W1_CHECK(cGc.periodUs == 1000u);

			const auto cMp = Rollback::ParseSubframeSelfTestEnv("mapped_subframe;seed=7", 0u);
			W1_CHECK(cMp.mode == Rollback::SubframeSelfTestMode::Mapped1000Hz);
			W1_CHECK(cMp.seed == 7u);

			const auto cAutoGc = Rollback::ParseSubframeSelfTestEnv("auto", 1u);
			W1_CHECK(cAutoGc.mode == Rollback::SubframeSelfTestMode::Gc1000Hz);
			const auto cAutoMp = Rollback::ParseSubframeSelfTestEnv("1", 2u);
			W1_CHECK(cAutoMp.mode == Rollback::SubframeSelfTestMode::Mapped1000Hz);
		}

		// 2. 1000 Hz Virtual GC simulation over 144 frames with simulated 8 ms late frame reads:
		//    TimedHistory::At(due) MUST recover 100% of 1-frame short taps (0 dropped) and deliver
		//    analog stick zone crossings + half-press & full-press GC triggers without LRAS chords.
		{
			Rollback::SubframeSelfTestCore core{};
			Rollback::SubframeSelfTestConfig cfg{};
			cfg.mode = Rollback::SubframeSelfTestMode::Gc1000Hz;
			cfg.seed = 1u;
			core.Reset(cfg);

			const auto t0 = GameCube::Clock::now();
			constexpr int64_t kPeriodNs = 16'683'000LL;
			constexpr int64_t kStepNs = 1'000'000LL; // 1000 Hz
			int64_t currentDueNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
				t0.time_since_epoch()).count();
			uint64_t midFrameEarlyCrossings = 0ull;
			GameCube::PadStatus prevReport = GameCube::PadStatus::Neutral();

			for (int frame = 0; frame < 144; ++frame)
			{
				const int64_t frameStartNs = currentDueNs;
				const int64_t nextDueNs = frameStartNs + kPeriodNs;
				// Simulate 1000 Hz ticks across this frame + 8 ms late overhang into next frame
				for (int ms = 0; ms < 17; ++ms)
				{
					const int64_t tickNs = frameStartNs + static_cast<int64_t>(ms) * kStepNs;
					const auto tickTp = GameCube::Clock::time_point(std::chrono::nanoseconds(tickNs));
					const auto step = core.Step1000Hz(tickTp, frameStartNs, /*sessionActive=*/true);
					W1_CHECK(step.active);
					// Never emit accidental LRAS chord (L+R+A+START)
					constexpr uint16_t kLras = GameCube::BTN_L | GameCube::BTN_R | GameCube::BTN_A | GameCube::BTN_START;
					W1_CHECK((step.gcPad.buttons & kLras) != kLras);
					W1_CHECK((step.gcPad.buttons & GameCube::BTN_START) == 0u);

					// Verify mid-frame changes cross Smash4HpadClassifier Rules::Cross!
					if (ms >= 3 && ms <= 15)
					{
						Rollback::PadInput pCur{}, pPrev{};
						pCur.hasRawGC = true; pCur.rawGC = step.gcPad;
						pPrev.hasRawGC = true; pPrev.rawGC = prevReport;
						const auto bCur = Rollback::PackPadInputToWiiuNetBlob(pCur, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
						const auto bPrev = Rollback::PackPadInputToWiiuNetBlob(pPrev, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
						if (wiiunet::smash4::smash4_hpad_classifier().meaningful_change(
						        bCur.data.data(), bPrev.data.data(), static_cast<uint8_t>(wiiunet::EarlyRules::kAllEdges)))
						{
							++midFrameEarlyCrossings;
						}
					}
					prevReport = step.gcPad;
				}
				// Advance 8 ms past nextDueNs (simulating a late read after a rollback burst that
				// occurs AFTER +4 ms short taps already released!)
				for (int lateMs = 1; lateMs <= 8; ++lateMs)
				{
					const int64_t tickNs = nextDueNs + static_cast<int64_t>(lateMs) * kStepNs;
					const auto tickTp = GameCube::Clock::time_point(std::chrono::nanoseconds(tickNs));
					(void)core.Step1000Hz(tickTp, nextDueNs, /*sessionActive=*/true);
				}

				// Now read at scheduled due(frame + 1) using TimedHistory::At(nextDueTp)!
				GameCube::PadStatus sampled{};
				const auto nextDueTp = GameCube::Clock::time_point(std::chrono::nanoseconds(nextDueNs));
				W1_CHECK(core.TrySampleGcAt(nextDueTp, sampled));
				core.ObserveCommittedLocalInput(nextDueNs, sampled);
				core.ObserveHpadRead(
					sampled.buttons,
					Rollback::ClampSubframeTrigger(sampled.triggerL),
					Rollback::ClampSubframeTrigger(sampled.triggerR));
				currentDueNs = nextDueNs;
			}

			const auto snap = core.FinalizeAndSnapshot();
			W1_CHECK(midFrameEarlyCrossings >= 40u);
			W1_CHECK(snap.reportsInjected >= 2000u);
			W1_CHECK(snap.timedHistoryHits == 144u);
			W1_CHECK(snap.tapsInjected >= 20u);
			W1_CHECK(snap.tapsCaptured == snap.tapsInjected);
			W1_CHECK(snap.tapsDropped == 0u);
			W1_CHECK(snap.stickCrossings >= 12u);
			W1_CHECK(snap.halfTriggers >= 6u);
			W1_CHECK(snap.analogOnlyHalfTriggers >= 6u);
			W1_CHECK(snap.fullTriggers >= 6u);
			W1_CHECK(snap.hpadHalfTriggers >= 6u);
			W1_CHECK(snap.hpadFullTriggers >= 6u);
			W1_CHECK(snap.confirmedFramesAudited == 144u);

			// Verify formatting of [SubframeAudit] and [InputSuggest] summary lines (plain ASCII).
			const std::string auditLine = Rollback::FormatSubframeAuditLine(0, snap);
			W1_CHECK(auditLine.find("[SubframeAudit] P0 mode=gc_1000hz ") == 0u);
			W1_CHECK(auditLine.find("tapsDropped=0 ") != std::string::npos);
			W1_CHECK(auditLine.find("hpadHalfTriggers=") != std::string::npos);
			for (unsigned char ch : auditLine)
				W1_CHECK(ch < 0x80u && ch != '\n' && ch != '\r');

			Rollback::InputSuggestSummarySnapshot isSnap{};
			isSnap.ruleMode = "cross";
			isSnap.earlyInputsSent = 75u;
			isSnap.asyncEarlyInputsSent = 60u;
			isSnap.earlyInputHits = 32u;
			isSnap.earlyPiggybackTx = 44u;
			isSnap.earlyPiggybackRx = 41u;
			isSnap.earlyPiggybackConfirmed = 28u;
			const std::string isLine = Rollback::FormatInputSuggestSummaryLine(0, isSnap);
			W1_CHECK(isLine.find("[InputSuggest] P0 rule=cross earlyInputsSent=75 asyncEarlySent=60 earlyInputHits=32") == 0u);
			for (unsigned char ch : isLine)
				W1_CHECK(ch < 0x80u && ch != '\n' && ch != '\r');
		}

		// 3. Red-before-fix negative test: reading latest (post-release) instead of TimedHistory::At(due)
		//    when running 8 ms late MUST register tapsDropped > 0!
		{
			Rollback::SubframeSelfTestCore core{};
			Rollback::SubframeSelfTestConfig cfg{};
			cfg.mode = Rollback::SubframeSelfTestMode::Gc1000Hz;
			cfg.seed = 1u;
			core.Reset(cfg);

			const auto t0 = GameCube::Clock::now();
			constexpr int64_t kPeriodNs = 16'683'000LL;
			int64_t currentDueNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
				t0.time_since_epoch()).count();

			for (int frame = 0; frame < 72; ++frame)
			{
				const int64_t frameStartNs = currentDueNs;
				const int64_t nextDueNs = frameStartNs + kPeriodNs;
				for (int ms = 0; ms < 17; ++ms)
				{
					const auto tp = GameCube::Clock::time_point(std::chrono::nanoseconds(frameStartNs + ms * 1'000'000LL));
					(void)core.Step1000Hz(tp, frameStartNs, true);
				}
				// Advance 10 ms past nextDueNs so +4 ms and +8 ms short taps ALREADY released!
				for (int lateMs = 1; lateMs <= 10; ++lateMs)
				{
					const auto tp = GameCube::Clock::time_point(std::chrono::nanoseconds(nextDueNs + lateMs * 1'000'000LL));
					(void)core.Step1000Hz(tp, nextDueNs, true);
				}
				// Deliberately buggy late live read instead of TimedHistory::At(nextDueNs):
				GameCube::PadStatus buggyLatest{};
				W1_CHECK(core.TrySampleGcLatest(buggyLatest));
				core.ObserveCommittedLocalInput(nextDueNs, buggyLatest);
				currentDueNs = nextDueNs;
			}
			const auto badSnap = core.FinalizeAndSnapshot();
			W1_CHECK(badSnap.tapsInjected >= 10u);
			W1_CHECK(badSnap.tapsDropped > 0u);
		}

		// 4. Live 1000 Hz VirtualGc1000HzFeeder + WiiuNetAdapter loopback proof:
		//    Verifies real 1000 Hz feeder pushes async kEarlyInput + InputSuggest v2 piggyback packets.
		{
			Rollback::WiiuNetAdapter p0{};
			Rollback::WiiuNetAdapter p1{};
			W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/2, /*enableEarlyInputs=*/true));
			if (g_failures > 0)
				return;

			Rollback::SubframeSelfTestCore gcCore{};
			Rollback::SubframeSelfTestConfig gcCfg{};
			gcCfg.mode = Rollback::SubframeSelfTestMode::Gc1000Hz;
			gcCfg.seed = 1u;
			gcCore.Reset(gcCfg);

			std::atomic<int64_t> anchorDueNs{
				std::chrono::duration_cast<std::chrono::nanoseconds>(
					GameCube::Clock::now().time_since_epoch()).count()
			};
			std::atomic<uint64_t> hwReports{ 0ull };

			Rollback::VirtualGc1000HzFeeder feeder{};
			W1_CHECK(feeder.Start(
				&gcCore,
				/*gcChan=*/0u,
				/*periodUs=*/1000u,
				[&]() noexcept -> int64_t { return anchorDueNs.load(std::memory_order_acquire); },
				[]() noexcept -> bool { return true; },
				[&](uint32_t, uint32_t, const GameCube::PadStatus& pad, GameCube::Clock::time_point at) {
					hwReports.fetch_add(1ull, std::memory_order_relaxed);
					Rollback::PadInput in{};
					in.hasRawGC = true;
					in.rawGC = pad;
					const int64_t tsUs = std::chrono::duration_cast<std::chrono::microseconds>(
						at.time_since_epoch()).count();
					(void)p0.SubmitAsyncEarlyInput(in, static_cast<uint64_t>(std::max<int64_t>(1LL, tsUs)));
				}));

			std::vector<Rollback::WiiuNetAdvanceOp> ops0, ops1;
			auto noopLoad = [](int32_t) { return true; };
			for (int f = 0; f < 36; ++f)
			{
				const auto nowTp = GameCube::Clock::now();
				anchorDueNs.store(
					std::chrono::duration_cast<std::chrono::nanoseconds>(nowTp.time_since_epoch()).count(),
					std::memory_order_release);
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				GameCube::PadStatus gc0 = GameCube::PadStatus::Neutral();
				(void)gcCore.TrySampleGcLatest(gc0);
				Rollback::PadInput in0{};
				in0.hasRawGC = true;
				in0.rawGC = gc0;
				Rollback::PadInput in1{};
				in1.hasRawGC = true;
				in1.rawGC = GameCube::PadStatus::Neutral();
				if ((f % 4) == 1) in1.rawGC.buttons = GameCube::BTN_B;

				(void)p0.StepSession(in0, nowUs, noopLoad, ops0, false);
				(void)p1.StepSession(in1, nowUs, noopLoad, ops1, false);
				std::this_thread::sleep_for(std::chrono::milliseconds(16));
				(void)p0.PollNetwork(Rollback::WiiuNetAdapter::NowUs(), false);
				(void)p1.PollNetwork(Rollback::WiiuNetAdapter::NowUs(), false);
			}

			feeder.Stop();
			const auto st0 = p0.AdapterStats();
			const auto ss0 = p0.SessionStats();
			W1_CHECK(hwReports.load(std::memory_order_acquire) >= 100u);
			W1_CHECK(st0.suggestionsSent > 0u);
			W1_CHECK(p0.AsyncEarlyInputsSent() > 0u);
			W1_CHECK(ss0.early_piggyback_packets_tx > 0u);
			W1_CHECK(st0.desyncsDetected == 0u);

			p0.RequestStop();
			p0.Shutdown(true);
			p1.RequestStop();
			p1.Shutdown(true);
		}

		// 5. Regression (#447): Uncommitted/stalled StepSession audit guard & prepaid-overrun dueNs skew.
		{
			// 5a. ShouldAuditCommittedSubframeStep MUST reject uncommitted / empty / resim-only bursts.
			W1_CHECK(!Rollback::ShouldAuditCommittedSubframeStep(/*stepped=*/false, /*hasOps=*/true, /*lastOpRollingBack=*/false));
			W1_CHECK(!Rollback::ShouldAuditCommittedSubframeStep(/*stepped=*/true, /*hasOps=*/false, /*lastOpRollingBack=*/false));
			W1_CHECK(!Rollback::ShouldAuditCommittedSubframeStep(/*stepped=*/true, /*hasOps=*/true, /*lastOpRollingBack=*/true));
			W1_CHECK(Rollback::ShouldAuditCommittedSubframeStep(/*stepped=*/true, /*hasOps=*/true, /*lastOpRollingBack=*/false));

			// 5b. DeferredLocalInputState::TakeCaptured preserves exact original dueUs even after
			//     ResolvePrepaidDeferredDueUs shifts GetCurrentFrameDueNs() forward on prepaid overrun.
			Rollback::SubframeSelfTestCore coreBad{};
			Rollback::SubframeSelfTestCore coreGood{};
			Rollback::SubframeSelfTestConfig cfg{};
			cfg.mode = Rollback::SubframeSelfTestMode::Gc1000Hz;
			cfg.seed = 1u;
			coreBad.Reset(cfg);
			coreGood.Reset(cfg);

			// Seed 1..20 frames cleanly, stopping right on slot 1 where BTN_A tap starts at +4 ms
			// after due(F) (i.e. T_press = T_due + 4 ms, T_release = T_due + 20.683 ms).
			// Suppose frame F ran a prepaid overrun that captured localIn mid-rerun at T_due
			// (BEFORE the +4 ms tap started, so BTN_A == 0), while ResolvePrepaidDeferredDueUs
			// shifted GetCurrentFrameDueNs() forward to T_overrun = T_due + 8 ms (INSIDE the tap!).
			constexpr int64_t kPeriodNs = 16'683'000LL;
			int64_t dueNs = 1'000'000'000LL;
			bool exercisedOverrunTap = false;
			for (int frame = 0; frame < 30; ++frame)
			{
				const int64_t nextDueNs = dueNs + kPeriodNs;
				for (int ms = 0; ms < 17; ++ms)
				{
					const auto tp = GameCube::Clock::time_point(std::chrono::nanoseconds(dueNs + ms * 1'000'000LL));
					(void)coreBad.Step1000Hz(tp, dueNs, true);
					(void)coreGood.Step1000Hz(tp, dueNs, true);
				}

				// At frame 0, m_frameSeq starts at 1; stepping with nextDueNs advances m_frameSeq to (frame + 2).
				const uint64_t targetSlot = (static_cast<uint64_t>(frame) + 2ull + 7ull) % 24ull;
				if (!exercisedOverrunTap && targetSlot == 1ull)
				{
					// Advance +9 ms past nextDueNs so slot 1's +4 ms BTN_A tap is active at T_overrun = nextDueNs + 8 ms!
					GameCube::PadStatus padAt8ms{};
					for (int extraMs = 1; extraMs <= 9; ++extraMs)
					{
						const auto tp = GameCube::Clock::time_point(std::chrono::nanoseconds(nextDueNs + extraMs * 1'000'000LL));
						const auto sb = coreBad.Step1000Hz(tp, nextDueNs, true);
						(void)coreGood.Step1000Hz(tp, nextDueNs, true);
						if (extraMs == 8)
							padAt8ms = sb.gcPad;
					}
					// Deferred mid-rerun capture occurred at exact `nextDueNs` (before the +4 ms BTN_A tap!).
					GameCube::PadStatus capturedAtDue{};
					const auto nextDueTp = GameCube::Clock::time_point(std::chrono::nanoseconds(nextDueNs));
					W1_CHECK(coreGood.TrySampleGcAt(nextDueTp, capturedAtDue));
					W1_CHECK(coreBad.TrySampleGcAt(nextDueTp, capturedAtDue));
					W1_CHECK((capturedAtDue.buttons & GameCube::BTN_A) == 0u);
					W1_CHECK((padAt8ms.buttons & GameCube::BTN_A) != 0u);

					Rollback::PadInput deferredPad{};
					deferredPad.hasRawGC = true;
					deferredPad.rawGC = capturedAtDue;

					Rollback::DeferredLocalInputState defState{};
					const uint64_t origDueUs = static_cast<uint64_t>(nextDueNs / 1000LL);
					defState.Arm(static_cast<uint64_t>(frame), origDueUs);
					W1_CHECK(defState.Capture(deferredPad, origDueUs + 500ull));

					Rollback::PadInput takenPad{};
					uint64_t preservedDueUs = 0ull;
					W1_CHECK(defState.TakeCaptured(static_cast<uint64_t>(frame), takenPad, &preservedDueUs));
					W1_CHECK(preservedDueUs == origDueUs);

					// Shifted dueNs after prepaid overrun: T_overrun = nextDueNs + 8 ms (inside the +4 ms tap window!).
					// In production, ResolvePrepaidDeferredDueUs also shifts subsequent frame due anchors
					// forward to `shiftedOverrunDueNs + kPeriodNs`, so frame F+1 lands after tap release.
					const int64_t shiftedOverrunDueNs = nextDueNs + 8'000'000LL;
					// Buggy path (auditing T_due capture against shifted T_overrun): FALSELY drops the tap!
					coreBad.ObserveCommittedLocalInput(shiftedOverrunDueNs, takenPad.rawGC);
					// Fixed path (auditing T_due capture against preservedDueUs * 1000LL): ZERO false drop!
					coreGood.ObserveCommittedLocalInput(static_cast<int64_t>(preservedDueUs) * 1000LL, takenPad.rawGC);
					exercisedOverrunTap = true;
					dueNs = shiftedOverrunDueNs;
					continue;
				}
				else
				{
					GameCube::PadStatus padGood{}, padBad{};
					const auto nextDueTp = GameCube::Clock::time_point(std::chrono::nanoseconds(nextDueNs));
					if (coreGood.TrySampleGcAt(nextDueTp, padGood))
						coreGood.ObserveCommittedLocalInput(nextDueNs, padGood);
					if (coreBad.TrySampleGcAt(nextDueTp, padBad))
						coreBad.ObserveCommittedLocalInput(nextDueNs, padBad);
				}
				dueNs = nextDueNs;
			}
			W1_CHECK(exercisedOverrunTap);
			const auto badOverrunSnap = coreBad.FinalizeAndSnapshot();
			const auto goodOverrunSnap = coreGood.FinalizeAndSnapshot();
			W1_CHECK(badOverrunSnap.tapsDropped > 0u);
			W1_CHECK(goodOverrunSnap.tapsDropped == 0u);
		}

		std::printf("[OK] TestSubframeGcAndMappedSelfTestInjectorAndTapAuditor\n");
	}

	void TestGateB_ShutdownSummaryFlushAndSelfTestMappedKpad()
	{
		// 1. ShouldFlushRollbackSummaryOnTeardown truth table (Root Cause #1: mid-match shutdown flush).
		W1_CHECK(!Rollback::ShouldFlushRollbackSummaryOnTeardown(false, 0ull, false));
		W1_CHECK(Rollback::ShouldFlushRollbackSummaryOnTeardown(true, 0ull, false));
		W1_CHECK(Rollback::ShouldFlushRollbackSummaryOnTeardown(false, 1ull, false));
		W1_CHECK(Rollback::ShouldFlushRollbackSummaryOnTeardown(true, 416ull, false));
		W1_CHECK(!Rollback::ShouldFlushRollbackSummaryOnTeardown(true, 416ull, true));
		W1_CHECK(!Rollback::ShouldFlushRollbackSummaryOnTeardown(false, 416ull, true));

		// 2. Live WiiuNetAdapter RequestStop() during active match (simulating ShutdownAll /
		//    OnTitleStopped mid-match while activeOnline=1): MUST keep IsSessionReady()==true
		//    and preserve framesSimulated/PerfSnapshot so LogSummary() emits [RollbackNet],
		//    [RollbackPerf], [InputSuggest], and [SubframeAudit] cleanly before Shutdown().
		{
			Rollback::WiiuNetAdapter p0;
			Rollback::WiiuNetAdapter p1;
			W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/2, /*enableEarlyInputs=*/true));
			std::vector<Rollback::WiiuNetAdvanceOp> ops0;
			std::vector<Rollback::WiiuNetAdvanceOp> ops1;
			auto noLoad = [](int32_t) -> bool { return true; };
			const auto in0 = MakeGcPadInput(GameCube::BTN_A);
			const auto in1 = MakeGcPadInput(GameCube::BTN_B);
			for (int step = 0; step < 30; ++step)
			{
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				p0.PollNetwork(nowUs, false);
				p1.PollNetwork(nowUs, false);
				ops0.clear();
				ops1.clear();
				(void)p0.StepSession(in0, nowUs, noLoad, ops0, false);
				(void)p1.StepSession(in1, nowUs, noLoad, ops1, false);
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			W1_CHECK(p1.IsSessionReady());
			W1_CHECK(p1.AdapterStats().framesSimulated > 0u);

			// RequestStop() (as called by PrepareShutdownBeforeTitleStop / ShutdownAll) MUST NOT
			// clear IsSessionReady() before LogSummary() captures final telemetry.
			p1.RequestStop();
			W1_CHECK(p1.IsSessionReady());
			W1_CHECK(Rollback::ShouldFlushRollbackSummaryOnTeardown(
				p1.IsConnected(), p1.AdapterStats().framesSimulated, /*alreadyLoggedForMatch=*/false));
			const auto perfLine = Rollback::FormatRollbackPerfLine(1, p1.PerfSnapshot());
			W1_CHECK(perfLine.find("[RollbackPerf] P1") != std::string::npos);

			p0.Shutdown();
			p1.Shutdown();
		}

		// 3. ShouldExposeSelfTestMappedKpadChannel + padscore state-machine integration
		//    (Root Cause #2: FORGLORY_SELFTEST_PAD=mapped_kpad MUST connect virtual URCC on KPAD ch 0).
		{
			// Strictly inert for Off (0) and GcPort (1), and for non-zero KPAD channels.
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(0u, 0, false, false, false, false));
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(1u, 0, false, false, false, false));
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 1, false, false, false, false));
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 6, false, false, false, false));
			// Yields cleanly to higher-priority rollback Pro, live-host suppression, vctrl KPAD, or host WPAD.
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 0, true, false, false, false));
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 0, false, true, false, false));
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 0, false, false, true, false));
			W1_CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 0, false, false, false, true));
			// Armed strictly for MappedKpad (2) on channel 0 when idle/unconfigured.
			W1_CHECK(Rollback::ShouldExposeSelfTestMappedKpadChannel(2u, 0, false, false, false, false));

			// Drive ResolvePadscoreChannelConnectStep + ExtStep across 2 ticks: proves guest KPAD ch 0
			// connects as URCC (Wii U Pro) with extension reported (making IsGuestWpadChannelConnected(0)==true).
			Rollback::PadscoreGuestChannelState guest{};
			Rollback::PadscoreChannelSyncInput in{};
			in.hasConnectCallback = true;
			in.hasExtensionCallback = true;
			in.disconnectCalled = false;
			const bool exposed = Rollback::ShouldExposeSelfTestMappedKpadChannel(
				Rollback::kSelfTestPadModeMappedKpad, 0, false, false, false, false);
			in.hasHostController = exposed;
			in.hostDevType = exposed ? Rollback::kPadscoreWpadDevUrcc : Rollback::kPadscoreWpadDevNotFound;

			const auto act1 = Rollback::ResolvePadscoreChannelConnectStep(in, guest);
			W1_CHECK(act1.setDisconnectCalled && act1.fireConnectCallback && act1.connectErr == Rollback::kPadscoreWpadErrNoController);
			W1_CHECK(!guest.connected);
			in.disconnectCalled = true;

			const auto act2 = Rollback::ResolvePadscoreChannelConnectStep(in, guest);
			W1_CHECK(act2.fireConnectCallback && act2.connectErr == Rollback::kPadscoreWpadErrNone);
			W1_CHECK(guest.connected && guest.devType == Rollback::kPadscoreWpadDevUrcc);

			const auto ext2 = Rollback::ResolvePadscoreChannelExtStep(in, guest);
			W1_CHECK(ext2.fireExtensionCallback && ext2.extensionDevType == Rollback::kPadscoreWpadDevUrcc);
			W1_CHECK(guest.extReported);
		}

		std::printf("[OK] TestGateB_ShutdownSummaryFlushAndSelfTestMappedKpad\n");
	}

	// Gate B v2 regression: transient Windows sharing lock on online/input-delay.json or
	// online/music-off.json MUST retry on the next poll instead of silently deleting the file.
	void TestGateB2_WindowsLockedIpcRetryNoSilentDrop()
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "forglory_gateb2_locked_ipc_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);

		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			const fs::path prevOnlineDir = ForGloryOnline::CoreBackend::Detail::g_onlineDir;
			const std::string prevDelayReqId = ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId;
			const std::string prevMusicReqId = ForGloryOnline::CoreBackend::Detail::g_lastMusicOffIpcReqId;
			const auto prevOnPol = ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy();
			const auto prevOffPol = ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy;
			const auto prevLastOn = ForGloryOnline::CoreBackend::Detail::g_lastOnlineDelayFrames;

			ForGloryOnline::CoreBackend::Detail::g_onlineDir = tmpDir;
			ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId.clear();
			ForGloryOnline::CoreBackend::Detail::g_lastMusicOffIpcReqId.clear();

			ForGloryOnline::DelayPolicyConfig initPol{};
			initPol.mode = ForGloryOnline::DelayMode::Fixed;
			initPol.fixedFrames = 2;
			ForGloryOnline::CoreBackend::Detail::g_transport.ConfigureDelayPolicy(initPol);

			const fs::path delayPath = tmpDir / "input-delay.json";
			{
				std::ofstream out(delayPath, std::ios::binary | std::ios::trunc);
				out << R"({"version":1,"id":"req-locked-retry-3f","inputDelay":3})";
			}

#if defined(_WIN32)
			// Hold an exclusive handle (dwShareMode = 0) simulating a transient AV/writer lock.
			HANDLE hLock = ::CreateFileW(
				delayPath.c_str(),
				GENERIC_READ,
				0u, // no share -> rename & ifstream open fail with ERROR_SHARING_VIOLATION
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			W1_CHECK(hLock != INVALID_HANDLE_VALUE);
			ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
			// File MUST remain intact for retry (never deleted while unreadable/unrenamable).
			W1_CHECK(fs::exists(delayPath, ec));
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().fixedFrames == 2);
			::CloseHandle(hLock);

			// Also test FILE_SHARE_DELETE only: rename succeeds, then ifstream open fails ->
			// claimed file MUST be restored back to input-delay.json and retried cleanly!
			HANDLE hDelOnly = ::CreateFileW(
				delayPath.c_str(),
				GENERIC_READ,
				FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			W1_CHECK(hDelOnly != INVALID_HANDLE_VALUE);
			ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
			W1_CHECK(fs::exists(delayPath, ec));
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().fixedFrames == 2);
			::CloseHandle(hDelOnly);
#endif
			// Once unlocked, next poll MUST claim, apply Fixed 3f, remove file, and record reqId in game-status.json.
			ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
			W1_CHECK(!fs::exists(delayPath, ec));
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().mode == ForGloryOnline::DelayMode::Fixed);
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().fixedFrames == 3);
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId == "req-locked-retry-3f");
			{
				std::ifstream in(tmpDir / "game-status.json", std::ios::binary);
				std::string statusJson((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				W1_CHECK(statusJson.find("\"req-locked-retry-3f\"") != std::string::npos);
			}

			// Repeat transient lock retry check for music-off.json!
			const fs::path musicPath = tmpDir / "music-off.json";
			{
				std::ofstream out(musicPath, std::ios::binary | std::ios::trunc);
				out << R"({"version":1,"id":"req-music-locked-1","musicOff":true})";
			}
#if defined(_WIN32)
			HANDLE hMusicLock = ::CreateFileW(
				musicPath.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			W1_CHECK(hMusicLock != INVALID_HANDLE_VALUE);
			ForGloryOnline::CoreBackend::Detail::PollMusicOffIpcLocked(true);
			W1_CHECK(fs::exists(musicPath, ec));
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_lastMusicOffIpcReqId.empty());
			::CloseHandle(hMusicLock);
#endif
			ForGloryOnline::CoreBackend::Detail::PollMusicOffIpcLocked(true);
			W1_CHECK(!fs::exists(musicPath, ec));
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_lastMusicOffIpcReqId == "req-music-locked-1");

			// Malformed input-delay.json MUST be removed cleanly without altering active delay policy.
			{
				std::ofstream out(delayPath, std::ios::binary | std::ios::trunc);
				out << R"({"version":1,"id":"req-malformed-1","badKey":99})";
			}
			ForGloryOnline::CoreBackend::Detail::PollInputDelayIpcLocked(true);
			W1_CHECK(!fs::exists(delayPath, ec));
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_transport.ActiveDelayPolicy().fixedFrames == 3);
			W1_CHECK(ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId == "req-locked-retry-3f");

			// Legacy BrawlOnlineBridge MUST NEVER consume input-delay.json unless legacy --mods-room
			// is active AND 4Glory CoreBackend is inactive!
			W1_CHECK(!BrawlOnline::ShouldBridgeConsumeInputDelayIpc(/*modsRoomActive=*/false, /*forGloryActive=*/false));
			W1_CHECK(!BrawlOnline::ShouldBridgeConsumeInputDelayIpc(/*modsRoomActive=*/false, /*forGloryActive=*/true));
			W1_CHECK(!BrawlOnline::ShouldBridgeConsumeInputDelayIpc(/*modsRoomActive=*/true, /*forGloryActive=*/true));
			W1_CHECK(BrawlOnline::ShouldBridgeConsumeInputDelayIpc(/*modsRoomActive=*/true, /*forGloryActive=*/false));

			// Prepaid rollback wake-lead policy:
			// - 2P immediately prepays once LatteThread finished publishing live Frame N-1
			//   (!prevLiveGpuSwapPending) whenever pendingRollbackFrames > 0 and remUs > 500 us.
			// - While LatteThread is STILL drawing live Frame N-1 (prevLiveGpuSwapPending == true),
			//   2P waits until remUs <= leadUs so Frame N-1 renders cleanly with zero dropped swap.
			// - 3P-8P accounts for fixed restore + burst EMA up to 15.5 ms while surviving hostile floats.
			{
				uint64_t leadUs = 0ull;
				W1_CHECK(!Rollback::ResolvePrepaidRollbackWakeUs(2, 0, 14000ull, 1500.0, 5.0, leadUs));
				W1_CHECK(!Rollback::ResolvePrepaidRollbackWakeUs(2, 3, 500ull, 1500.0, 5.0, leadUs));
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(2, 3, 14500ull, 1500.0, 12.0, leadUs));
				W1_CHECK(leadUs == 14500ull);
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(2, 6, 800ull, 1500.0, 14.0, leadUs));
				W1_CHECK(leadUs == 800ull);

				// 2P while Frame N-1 GPU swap is still pending on LatteThread: defer when remUs > leadUs,
				// wake promptly once remUs <= leadUs OR once LatteThread finishes (prevLiveGpuSwapPending=false).
				W1_CHECK(!Rollback::ResolvePrepaidRollbackWakeUs(2, 1, 12000ull, 1500.0, 2.0, leadUs, /*prevLiveGpuSwapPending=*/true));
				W1_CHECK(leadUs == 4000ull);
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(2, 1, 4000ull, 1500.0, 2.0, leadUs, /*prevLiveGpuSwapPending=*/true));
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(2, 1, 12000ull, 1500.0, 2.0, leadUs, /*prevLiveGpuSwapPending=*/false));

				// InputManager::update_thread() cadence policy: 125 Hz (8 ms) normal / 62.5 Hz (16 ms) idle,
				// reserving 1000 Hz high-res kernel timer strictly for opt-in self-test hooks.
				W1_CHECK(InputPollCadence::ResolveUpdateThreadPeriodUs(/*hasSelfTestHook=*/false, /*hasActivePad=*/true) == 8000ull);
				W1_CHECK(InputPollCadence::ResolveUpdateThreadPeriodUs(/*hasSelfTestHook=*/false, /*hasActivePad=*/false) == 16000ull);
				W1_CHECK(InputPollCadence::ResolveUpdateThreadPeriodUs(/*hasSelfTestHook=*/true, /*hasActivePad=*/true) == 1000ull);
				W1_CHECK(InputPollCadence::ResolveUpdateThreadPeriodUs(/*hasSelfTestHook=*/true, /*hasActivePad=*/false) == 1000ull);

				// 4P: 1f rollback with low burst waits briefly while > 5ms slack remains,
				// but 4f rollback or high emaBurstMs (12ms -> 13.5ms lead) wakes early!
				W1_CHECK(!Rollback::ResolvePrepaidRollbackWakeUs(4, 1, 14000ull, 1500.0, 2.0, leadUs));
				W1_CHECK(leadUs == 4000ull);
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(4, 4, 13000ull, 1500.0, 12.0, leadUs));
				W1_CHECK(leadUs == 13500ull);

				// Hostile floats must never produce NaN/0/overflow.
				const double kNan = std::numeric_limits<double>::quiet_NaN();
				const double kInf = std::numeric_limits<double>::infinity();
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(4, 3, 6000ull, kNan, kInf, leadUs));
				W1_CHECK(leadUs >= 2500ull && leadUs <= 15500ull);
				W1_CHECK(Rollback::ResolvePrepaidRollbackWakeUs(4, 3, 6000ull, -kInf, -5.0, leadUs));
				W1_CHECK(leadUs >= 2500ull && leadUs <= 15500ull);
			}

			ForGloryOnline::CoreBackend::Detail::g_onlineDir = prevOnlineDir;
			ForGloryOnline::CoreBackend::Detail::g_lastDelayIpcReqId = prevDelayReqId;
			ForGloryOnline::CoreBackend::Detail::g_lastMusicOffIpcReqId = prevMusicReqId;
			ForGloryOnline::CoreBackend::Detail::g_transport.ConfigureDelayPolicy(prevOnPol);
			ForGloryOnline::CoreBackend::Detail::g_offlineDelayPolicy = prevOffPol;
			ForGloryOnline::CoreBackend::Detail::g_lastOnlineDelayFrames = prevLastOn;
		}

		fs::remove_all(tmpDir, ec);
		std::printf("[OK] TestGateB2_WindowsLockedIpcRetryNoSilentDrop\n");
	}

	// =========================================================================
	// Ref-Audit P1: Read-only trigChatter=L/R counter in [RollbackPerf] +
	//               atomic SetGcLocalPort switch for 1000 Hz early inputs
	// =========================================================================
	void TestRefAuditP1_TriggerChatterDiagnosticAndAtomicGcLocalPort()
	{
		// 1. RollbackPerfTracker::ObserveTriggerChatter: rapid 1->0->1 (<= 6f without digital click)
		//    increments L/R independently; slow (> 6f) and digital clicks never increment.
		{
			Rollback::RollbackPerfTracker tr{};
			// Steady hold -> 0/0.
			for (int i = 0; i < 10; ++i)
				tr.ObserveTriggerChatter(true, false, true, false);
			W1_CHECK(tr.Snapshot().trigChatterL == 0ull && tr.Snapshot().trigChatterR == 0ull);

			// L: rapid 1->0(1f)->1 without digital click -> +1.
			tr.ObserveTriggerChatter(false, false, false, false);
			tr.ObserveTriggerChatter(true, false, false, false);
			W1_CHECK(tr.Snapshot().trigChatterL == 1ull && tr.Snapshot().trigChatterR == 0ull);

			// L: exact 6f boundary gap 1->0(6f)->1 without digital click -> +1 (total 2).
			for (int i = 0; i < 6; ++i)
				tr.ObserveTriggerChatter(false, false, false, false);
			tr.ObserveTriggerChatter(true, false, false, false);
			W1_CHECK(tr.Snapshot().trigChatterL == 2ull);

			// L: 7f gap (> 6f) -> NOT chatter (stays 2).
			for (int i = 0; i < 7; ++i)
				tr.ObserveTriggerChatter(false, false, false, false);
			tr.ObserveTriggerChatter(true, false, false, false);
			W1_CHECK(tr.Snapshot().trigChatterL == 2ull);

			// L: digital click during return -> NOT chatter (stays 2).
			tr.ObserveTriggerChatter(false, false, false, false);
			tr.ObserveTriggerChatter(true, true, false, false);
			W1_CHECK(tr.Snapshot().trigChatterL == 2ull);

			// R: rapid 1->0(2f)->1 without digital click -> +1.
			tr.ObserveTriggerChatter(false, false, true, false);
			tr.ObserveTriggerChatter(false, false, false, false);
			tr.ObserveTriggerChatter(false, false, false, false);
			tr.ObserveTriggerChatter(false, false, true, false);
			W1_CHECK(tr.Snapshot().trigChatterR == 1ull);

			const std::string line = Rollback::FormatRollbackPerfLine(0, tr.Snapshot());
			W1_CHECK(line.find("trigChatter=2/1") != std::string::npos);
		}

		// 2. Live WiiuNetAdapter::StepSession read-only parity: rapid analog L trigger 1->0->1
		//    increments PerfSnapshot().trigChatterL while leaving wire trigger bytes UNMODIFIED!
		{
			Rollback::WiiuNetAdapter p0{};
			Rollback::WiiuNetAdapter p1{};
			W1_CHECK(OpenAndHandshakePair(p0, p1, /*localDelay=*/1, /*enableEarlyInputs=*/false));
			// Sequence of raw GC triggerL values (kTriggerDeadzone=30, kTriggerLine=48 -> raw >= 78 is active):
			// f0=0, f1=90 (high), f2=60 (low), f3=95 (high -> chatter #1!), f4=95, f5=0.
			const std::array<uint8_t, 6> rawL = { 0u, 90u, 60u, 95u, 95u, 0u };
			std::array<uint8_t, 8> deliveredByFrame{};
			auto noopLoad = [](int32_t) -> bool { return true; };
			for (size_t i = 0u; i < rawL.size() + 2u; ++i)
			{
				Rollback::PadInput in0 = MakeGcPadInput(0u);
				in0.rawGC.triggerL = (i < rawL.size()) ? rawL[i] : 0u;
				Rollback::PadInput in1 = MakeGcPadInput(0u);
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				p0.PollNetwork(nowUs, false);
				p1.PollNetwork(nowUs, false);
				std::vector<Rollback::WiiuNetAdvanceOp> ops0, ops1;
				W1_CHECK(p0.StepSession(in0, nowUs, noopLoad, ops0, false));
				W1_CHECK(p1.StepSession(in1, nowUs, noopLoad, ops1, false));
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				p1.PollNetwork(Rollback::WiiuNetAdapter::NowUs(), false);
				for (const auto& op : ops0)
				{
					if (op.frame >= 1 && op.frame <= 6)
						deliveredByFrame[static_cast<size_t>(op.frame)] = op.gcInputs[0].triggerL;
				}
			}
			W1_CHECK(p0.PerfSnapshot().trigChatterL == 1ull);
			W1_CHECK(p0.PerfSnapshot().trigChatterR == 0ull);
			// Verify ZERO modification of raw trigger values across wire (exact retail round-trip,
			// localDelay=1 -> submitted input i lands on frame i+1).
			W1_CHECK(deliveredByFrame[1] == 0u);
			W1_CHECK(deliveredByFrame[2] == 90u);
			W1_CHECK(deliveredByFrame[3] == 60u);
			W1_CHECK(deliveredByFrame[4] == 95u);
			p0.Shutdown(false);
			p1.Shutdown(false);
		}

		// 3. Atomic WiiuNetCoreTransport::SetGcLocalPort updates GcLocalPort() lock-free.
		{
			ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport tr{};
			tr.SetLocalGcPortResolver(nullptr);
			tr.SetGcLocalPort(0u);
			W1_CHECK(tr.GcLocalPort() == 0u);
			tr.SetGcLocalPort(3u);
			W1_CHECK(tr.GcLocalPort() == 3u);
			tr.SetGcLocalPort(7u);
			W1_CHECK(tr.GcLocalPort() == 7u);
		}

		std::printf("[OK] TestRefAuditP1_TriggerChatterDiagnosticAndAtomicGcLocalPort\n");
	}

	void TestBug465_OnlineHostAudioSlowPaceGateAndRingEndToEnd()
	{
		// Bug #465 (JAVI#794): End-to-end HostAudioSlowPaceGate + AudioLatencyRing verification.
		constexpr uint64_t kBaseUs = 16683ull;
		constexpr uint32_t kRate = 48000u;
		constexpr uint32_t kChannels = 2u;
		constexpr uint32_t kBlockFrames = 576u; // 12 ms @ 48 kHz
		constexpr uint32_t kDelayBlocks = 2u;
		constexpr uint32_t kPullFrames = 480u;  // 10 ms @ 48 kHz
		std::vector<int16_t> blockBuf(kBlockFrames * kChannels, 0);
		std::vector<int16_t> pullBuf(kPullFrames * kChannels, 0);
		auto fillTone = [&](uint64_t blkIdx) {
			for (size_t f = 0; f < kBlockFrames; ++f)
			{
				const double t = static_cast<double>(blkIdx * kBlockFrames + f) / static_cast<double>(kRate);
				const int16_t s = static_cast<int16_t>(std::lround(10000.0 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * t)));
				blockBuf[f * kChannels + 0] = s;
				blockBuf[f * kChannels + 1] = s;
			}
		};

		// 1. JAVI M01/M02 exact scenario: peer_follow dipping to 0.96 (plus mild 0.92 dips and
		//    a brief 0.8s dip to 0.85 < 1.5s persistence) with +/-15 ms rollback ring jitter,
		//    underruns, and catch-up overflows -> audio MUST remain strictly pitch-locked inside
		//    [0.995, 1.005] (zero slow-pace engage, zero audible warble).
		{
			Rollback::HostAudioSlowPaceGate gate;
			AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16u, 24u);
			ring.SetOnlineRollbackMode(true);
			uint64_t blk = 0;
			for (int i = 0; i < 2; ++i)
			{
				fillTone(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}

			double minSkew = 10.0;
			double maxSkew = 0.0;
			bool anySlowPace = false;
			uint64_t nowUs = 1'000'000ull;
			double nextPushMs = 12.0;
			double nextPullMs = 10.0;
			double nextFrameMs = 16.683;
			double nextJitterMs = 400.0;
			bool dip = true;
			for (double tMs = 0.0; tMs <= 10000.0; tMs += 0.2)
			{
				if (tMs >= nextFrameMs)
				{
					nextFrameMs += 16.683;
					nowUs = 1'000'000ull + static_cast<uint64_t>(std::llround(tMs * 1000.0));
					bool following = false;
					double scale = 1.0;
					if (tMs >= 1000.0 && tMs < 3500.0)
					{
						following = true;
						scale = 0.96; // First peer_follow step (JAVI M01/M02)
					}
					else if (tMs >= 4500.0 && tMs < 6500.0)
					{
						following = true;
						scale = 0.92; // Mild 55 FPS VFX dip
					}
					else if (tMs >= 7500.0 && tMs < 8300.0)
					{
						following = true;
						scale = 0.85; // Brief 0.8s dip (< 1.5s persistence gate)
					}
					const double gatedRate = gate.Update(nowUs, following, scale, false, 59.94, kBaseUs);
					W1_CHECK(gatedRate == 1.0);
					W1_CHECK(!gate.IsEngaged());
					ring.SetSlowPaceRate(gatedRate);
				}
				if (tMs >= nextJitterMs)
				{
					nextJitterMs += 600.0;
					ring.NoteRollback(5u);
					if (dip)
					{
						nextPushMs = std::max(nextPushMs, tMs + 15.0); // 15 ms starvation dip
					}
					else
					{
						for (int b = 0; b < 2; ++b)
						{
							fillTone(blk++);
							ring.PushBlock(blockBuf.data(), kDelayBlocks);
						}
					}
					dip = !dip;
				}
				while (tMs >= nextPushMs)
				{
					nextPushMs += 12.0;
					fillTone(blk++);
					ring.PushBlock(blockBuf.data(), kDelayBlocks);
				}
				while (tMs >= nextPullMs)
				{
					nextPullMs += 10.0;
					ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
					if (ring.IsSlowPaceActive())
						anySlowPace = true;
					const double r = ring.GetSkewRate();
					minSkew = std::min(minSkew, r);
					maxSkew = std::max(maxSkew, r);
				}
			}
			std::printf("  [Bug465 M01/M02 E2E @ 0.96/0.92/brief-0.85 + +/-15ms jitter] skew=[%.5f, %.5f] slowPace=%d\n",
				minSkew, maxSkew, anySlowPace ? 1 : 0);
			W1_CHECK(!anySlowPace);
			W1_CHECK(minSkew >= 0.995 - 1e-6);
			W1_CHECK(maxSkew <= 1.005 + 1e-6);
		}

		// 2. Genuine sustained 45 FPS (0.75x for >= 2s) slow-PC playback smoothly engages
		//    SetSlowPaceRate after 1.5s, stays tightly bounded within +/-1.5% of 0.75 under
		//    +/-15 ms fill jitter, honors 0.88..0.93 hysteresis, and cleanly recovers to unity.
		{
			Rollback::HostAudioSlowPaceGate gate;
			AudioLatencyRing ring(kRate, kChannels, kBlockFrames, 16u, 24u);
			ring.SetOnlineRollbackMode(true);
			uint64_t blk = 0;
			for (int i = 0; i < 2; ++i)
			{
				fillTone(blk++);
				ring.PushBlock(blockBuf.data(), kDelayBlocks);
			}

			bool engagedBefore1400ms = false;
			bool engagedBy1700ms = false;
			double settledMin = 10.0;
			double settledMax = 0.0;
			double nextPushMs = 12.0 / 0.75;
			double nextPullMs = 10.0;
			double nextFrameMs = 22.222;
			double nextJitterMs = 2600.0;
			bool dip = true;
			for (double tMs = 0.0; tMs <= 8000.0; tMs += 0.2)
			{
				if (tMs >= nextFrameMs)
				{
					nextFrameMs += 22.222;
					const uint64_t nowUs = 1'000'000ull + static_cast<uint64_t>(std::llround(tMs * 1000.0));
					const double gatedRate = gate.Update(nowUs, true, 0.75, false, 59.94, kBaseUs);
					if (tMs < 1400.0 && gate.IsEngaged())
						engagedBefore1400ms = true;
					if (tMs >= 1700.0 && gate.IsEngaged())
						engagedBy1700ms = true;
					ring.SetSlowPaceRate(gatedRate);
				}
				if (tMs >= 2500.0 && tMs >= nextJitterMs)
				{
					nextJitterMs += 700.0;
					ring.NoteRollback(4u);
					if (dip)
						nextPushMs = std::max(nextPushMs, tMs + 15.0);
					else
					{
						for (int b = 0; b < 2; ++b)
						{
							fillTone(blk++);
							ring.PushBlock(blockBuf.data(), kDelayBlocks);
						}
					}
					dip = !dip;
				}
				while (tMs >= nextPushMs)
				{
					nextPushMs += 12.0 / 0.75;
					fillTone(blk++);
					ring.PushBlock(blockBuf.data(), kDelayBlocks);
				}
				while (tMs >= nextPullMs)
				{
					nextPullMs += 10.0;
					ring.Pull(pullBuf.data(), kPullFrames, kDelayBlocks);
					if (tMs >= 3000.0)
					{
						const double r = ring.GetSkewRate();
						settledMin = std::min(settledMin, r);
						settledMax = std::max(settledMax, r);
					}
				}
			}
			std::printf("  [Bug465 45FPS E2E @ 0.75 + +/-15ms jitter] settledSkew=[%.5f, %.5f] (maxDev=%.2f%%)\n",
				settledMin, settledMax,
				100.0 * std::max(std::abs(settledMin - 0.75), std::abs(settledMax - 0.75)) / 0.75);
			W1_CHECK(!engagedBefore1400ms);
			W1_CHECK(engagedBy1700ms);
			W1_CHECK(ring.IsSlowPaceActive());
			W1_CHECK(settledMin >= 0.75 * (1.0 - 0.015) - 1e-4);
			W1_CHECK(settledMax <= 0.75 * (1.0 + 0.015) + 1e-4);

			// Hysteresis: dipping into [0.88, 0.93) stays smoothly engaged; recovering >= 0.93
			// for >= 0.5 s releases cleanly to 1.0.
			uint64_t tUs = 10'000'000ull;
			for (int i = 0; i < 60; ++i)
			{
				tUs += kBaseUs;
				const double r = gate.Update(tUs, true, 0.90, false, 59.94, kBaseUs);
				W1_CHECK(gate.IsEngaged());
				W1_CHECK(std::fabs(r - 0.90) < 1e-9);
			}
			for (int i = 0; i < 40; ++i)
			{
				tUs += kBaseUs;
				(void)gate.Update(tUs, true, 0.96, false, 59.94, kBaseUs);
			}
			W1_CHECK(!gate.IsEngaged());
			W1_CHECK(gate.Update(tUs + kBaseUs, true, 0.96, false, 59.94, kBaseUs) == 1.0);
		}

		// 3. Single 2.5s shader/OS freeze stall & hostile floats MUST NOT spoof 1.5s persistence.
		{
			Rollback::HostAudioSlowPaceGate gate;
			W1_CHECK(gate.Update(1'000'000ull, true, 0.75, false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(gate.Update(3'500'000ull, true, 0.75, false, 59.94, kBaseUs) == 1.0); // 2.5s single stall clamped to 100ms
			W1_CHECK(!gate.IsEngaged());
			W1_CHECK(gate.SlowAccumUs() <= Rollback::kHostAudioSlowPaceMaxStepDtUs);
			W1_CHECK(gate.Update(3'516'683ull, true, std::numeric_limits<double>::quiet_NaN(), false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(gate.Update(3'533'366ull, true, std::numeric_limits<double>::infinity(), false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(gate.Update(3'550'049ull, true, -0.5, false, 59.94, kBaseUs) == 1.0);
			W1_CHECK(!gate.IsEngaged());
		}

		std::printf("[OK] TestBug465_OnlineHostAudioSlowPaceGateAndRingEndToEnd\n");
	}
} // namespace

int main()
{
	TestW1_1_ComputeAsyncEarlyTargetFrameProperties();
	TestW1_1_HardwareHookToWiiuNetDeliveryAndConcurrency();
	TestW1_2_HighResPacingTimerPrecisionAndFallbacks();
	TestW1_3_PadMonotonicInputAtAndPrepaidRollbackGuard();
	TestW1_4_MappedHistory512AndSamplerCadence();
	Test324_PrepaidAnchorSteady5994CadenceAndRollbackPerf();
	Test397_StaleFrameDueClearedAcrossStallBypassAndSessionReset();
	Test397_PrepaidFalseAlarmFinishesPendingLiveWait();
	Test421_NoBlindHoldRxDeferralAndPrepaidOwnLateIsolation();
	TestW2_1_DeferredLocalInputStateMachineAndInvariants();
	TestW2_2_PacedSleepLeadDeferredMidRerunCaptureAndReplayDeterminism();
	TestW2_3_InputPollPacer1000HzCadenceAndLockFairness();
	TestW2_4_OfflineDelayIpcAndZeroInterference();
	TestW3_1_LiveDelayAndPiggybackHoldRxParity();
	TestSubframeGcAndMappedSelfTestInjectorAndTapAuditor();
	TestGateB_ShutdownSummaryFlushAndSelfTestMappedKpad();
	TestGateB2_WindowsLockedIpcRetryNoSilentDrop();
	TestRefAuditP1_TriggerChatterDiagnosticAndAtomicGcLocalPort();
	TestBug465_OnlineHostAudioSlowPaceGateAndRingEndToEnd();

	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuSubframeW1ParityTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuSubframeW1ParityTest CHECKS PASSED!\n");
	return 0;
}
