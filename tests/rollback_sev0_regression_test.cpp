// Red-before-fix / green-after-fix regression suite for Cemu-Poyo
// Sev-0/Sev-1 rollback runtime fixes, BrawlOnline PacedSleepLead + hold_rx
// wiring, LoopWatch stall attribution, monotonic (epoch, reqId) IPC quiesce,
// cross-OS QoS auto-unmark (#770), SpectateUploader LEDBAT cap, and async DNS.
//
// Strictly loopback-safe: emits ZERO LAN multicast, ZERO WAN packets, and
// ZERO Windows Firewall prompts.

#define COREINIT_IPC_QUIESCE_ONLY 1
#include "Cafe/OS/libs/coreinit/coreinit_IPC.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/DesyncReportWriter.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include "picojson.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/spectate_stream.h"
#include "wiiunet/loop_watch.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/transport.h"
#include "wiiunet/udp_socket.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
	int g_failures = 0;
	std::mutex g_reachedMtx;
	std::map<std::string, uint64_t> g_reached;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] rollback_sev0_regression_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

	void MarkReached(const char* tag)
	{
		std::lock_guard lk(g_reachedMtx);
		g_reached[tag]++;
	}

	uint64_t ReachedCount(const char* tag)
	{
		std::lock_guard lk(g_reachedMtx);
		const auto it = g_reached.find(tag);
		return (it != g_reached.end()) ? it->second : 0ull;
	}

#define SEV0_CHECK(expr) Check((expr), #expr, __LINE__)
#define REACHED(tag) MarkReached(tag)

	std::array<double, 6> HostileDoubles() noexcept
	{
		return {
			std::numeric_limits<double>::quiet_NaN(),
			std::numeric_limits<double>::infinity(),
			-std::numeric_limits<double>::infinity(),
			-1e12,
			1e12,
			-0.0,
		};
	}

	Rollback::PadInput MakeButtonInput(uint16_t gcButtons) noexcept
	{
		Rollback::PadInput in{};
		in.hasRawGC = true;
		in.rawGC = GameCube::PadStatus::Neutral();
		in.rawGC.buttons = gcButtons;
		return in;
	}

	bool PairTwoLoopbackAdapters(Rollback::WiiuNetAdapter& a0,
	                             Rollback::WiiuNetAdapter& a1,
	                             uint32_t sessionId,
	                             int delay = 1,
	                             int maxRollback = 8,
	                             bool publishReady0 = true,
	                             bool publishReady1 = true)
	{
		Rollback::WiiuNetConfig c0{};
		c0.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		c0.sessionId = sessionId;
		c0.localSlot = 0;
		c0.numPlayers = 2;
		c0.localDelay = delay;
		c0.maxRollback = maxRollback;
		c0.gcMode = true;
		c0.enableEarlyInputs = false;
		c0.bindHost = "127.0.0.1";
		c0.disconnectTimeoutUs = 4'000'000ull;

		Rollback::WiiuNetConfig c1 = c0;
		c1.localSlot = 1;

		std::string err0;
		std::string err1;
		if (!a0.OpenSocket(c0, err0) || !a1.OpenSocket(c1, err1))
			return false;

		wiiunet::PeerEndpoint ep0{};
		ep0.slot = 0;
		ep0.host = "127.0.0.1";
		ep0.port = a0.BoundPort();

		wiiunet::PeerEndpoint ep1{};
		ep1.slot = 1;
		ep1.host = "127.0.0.1";
		ep1.port = a1.BoundPort();

		if (!a0.SetPeer(ep1, err0) || !a1.SetPeer(ep0, err1))
			return false;

		bool ok0 = false;
		bool ok1 = false;
		std::thread t0([&]() { ok0 = a0.CompleteHandshake(err0, publishReady0); });
		std::thread t1([&]() { ok1 = a1.CompleteHandshake(err1, publishReady1); });
		t0.join();
		t1.join();
		return ok0 && ok1;
	}

	// =========================================================================
	// Test 1 [SEV-0]: Replay capture & live spectate frame resolution when
	// WiiuNet sets op.saveFrame == op.frame + 1 (and legacy saveFrame == op.frame).
	// =========================================================================
	void TestReplayCaptureSaveFrameOffset()
	{
		// Red-before-fix baseline: legacy condition (op.frame == saveFrame) was ALWAYS false
		// when op.saveFrame == op.frame + 1, yielding 0 recorded frames.
		int legacyRecorded = 0;
		int fixedRecorded = 0;
		for (int32_t f = 0; f < 32; ++f)
		{
			const int32_t saveFrame = f + 1;
			if (f == saveFrame)
				++legacyRecorded;
			const int32_t rf = Rollback::ResolveReplayRecordFrame(
				saveFrame, /*hasActiveOp=*/true, f, /*activeSaveAfter=*/true, saveFrame, /*fromPostAdvanceSave=*/true);
			SEV0_CHECK(rf == f);
			if (rf == f)
				++fixedRecorded;
		}
		SEV0_CHECK(legacyRecorded == 0);
		SEV0_CHECK(fixedRecorded == 32);
		if (legacyRecorded == 0 && fixedRecorded == 32)
			REACHED("replay_wiiunet_saveframe_offset_fixed");

		// Pre-Frame-0 baseline save onSave(0, nullptr) during StepSession MUST NOT record a bogus replay frame.
		SEV0_CHECK(Rollback::ResolveReplayRecordFrame(0, false, 0, false, 0, false) == -1);
		SEV0_CHECK(Rollback::ResolveReplayRecordFrame(0, true, 0, true, 1, false) == -1);
		SEV0_CHECK(Rollback::ResolveReplayRecordFrame(0, true, 5, true, 6, true) == -1);

		// Legacy GekkoNet compatibility: saveFrame == op.frame (both deferred and direct onSave).
		SEV0_CHECK(Rollback::ResolveReplayRecordFrame(7, true, 7, true, 7, true) == 7);
		SEV0_CHECK(Rollback::ResolveReplayRecordFrame(7, true, 7, false, 0, false) == 7);
		REACHED("replay_legacy_gekkonet_compat");

		// End-to-end check against real WiiuNetAdapter::StepSession ops.
		Rollback::WiiuNetAdapter a0;
		Rollback::WiiuNetAdapter a1;
		SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000001u, /*delay=*/1, /*maxRollback=*/8));

		std::vector<Rollback::WiiuNetAdvanceOp> ops0;
		std::vector<Rollback::WiiuNetAdvanceOp> ops1;
		int liveOpsRecorded = 0;
		for (int step = 0; step < 20; ++step)
		{
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			const auto in0 = MakeButtonInput(static_cast<uint16_t>((step & 1) ? GameCube::BTN_A : GameCube::BTN_B));
			const auto in1 = MakeButtonInput(static_cast<uint16_t>((step & 1) ? GameCube::BTN_X : GameCube::BTN_Y));
			SEV0_CHECK(a0.StepSession(in0, nowUs, nullptr, ops0, false));
			SEV0_CHECK(a1.StepSession(in1, nowUs, nullptr, ops1, false));
			for (const auto& op : ops0)
			{
				SEV0_CHECK(op.saveAfter);
				SEV0_CHECK(op.saveFrame == op.frame + 1);
				const int32_t rf = Rollback::ResolveReplayRecordFrame(
					op.saveFrame, true, op.frame, op.saveAfter, op.saveFrame, true);
				SEV0_CHECK(rf == op.frame);
				if (rf == op.frame)
					++liveOpsRecorded;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		SEV0_CHECK(liveOpsRecorded >= 20);
		a0.Shutdown();
		a1.Shutdown();
		std::printf("[OK] TestReplayCaptureSaveFrameOffset (liveOpsRecorded=%d)\n", liveOpsRecorded);
	}

	// =========================================================================
	// Test 2 [SEV-1]: Stalled-rollback g_resimulating preservation (respects
	// op.rollingBack on final op of resim-only burst) + real 3P stalled burst.
	// =========================================================================
	void TestStalledRollbackResimPreservation()
	{
		// Normal single live frame -> not resimulating.
		SEV0_CHECK(!Rollback::ComputeOpIsResimulating(false, 0u, 1u));
		// Normal 3-resim + 1-live burst -> true, true, true, false.
		SEV0_CHECK(Rollback::ComputeOpIsResimulating(true, 0u, 4u));
		SEV0_CHECK(Rollback::ComputeOpIsResimulating(true, 1u, 4u));
		SEV0_CHECK(Rollback::ComputeOpIsResimulating(true, 2u, 4u));
		SEV0_CHECK(!Rollback::ComputeOpIsResimulating(false, 3u, 4u));

		// Stalled 1-op resim-only burst: old `(size > 1)` wrongly returned false!
		SEV0_CHECK(Rollback::ComputeOpIsResimulating(true, 0u, 1u));
		// Stalled 4-op resim-only burst: final op (cursor == 3) MUST stay true!
		SEV0_CHECK(Rollback::ComputeOpIsResimulating(true, 3u, 4u));
		REACHED("stalled_resim_last_op_preserved");

		// Real 3P loopback repro: P0 hits rollback wall waiting on silent P2 while P1 sends
		// a mispredicted input -> StepSession returns a stalled resim-only burst where the
		// last op has op.rollingBack == true and CurrentStallMs() >= 0.
		std::array<Rollback::WiiuNetAdapter, 3> peers;
		std::array<uint16_t, 3> ports{};
		for (int s = 0; s < 3; ++s)
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = 0x51000002u;
			cfg.localSlot = s;
			cfg.numPlayers = 3;
			cfg.localDelay = 1;
			cfg.maxRollback = 4;
			cfg.gcMode = true;
			cfg.enableEarlyInputs = false;
			cfg.bindHost = "127.0.0.1";
			cfg.disconnectTimeoutUs = 5'000'000ull;
			std::string err;
			SEV0_CHECK(peers[s].OpenSocket(cfg, err));
			ports[s] = peers[s].BoundPort();
		}
		for (int s = 0; s < 3; ++s)
		{
			for (int o = 0; o < 3; ++o)
			{
				if (o == s) continue;
				wiiunet::PeerEndpoint ep{ o, "127.0.0.1", ports[o] };
				std::string err;
				SEV0_CHECK(peers[s].SetPeer(ep, err));
			}
		}
		std::array<bool, 3> hsOk{};
		std::array<std::thread, 3> hsThreads;
		for (int s = 0; s < 3; ++s)
		{
			hsThreads[s] = std::thread([&, s]() {
				std::string err;
				hsOk[s] = peers[s].CompleteHandshake(err);
			});
		}
		for (auto& t : hsThreads) t.join();
		SEV0_CHECK(hsOk[0] && hsOk[1] && hsOk[2]);

		std::vector<Rollback::WiiuNetAdvanceOp> ops;
		// Advance all 3 peers on frame 0 so frame 0 is confirmed.
		for (int f = 0; f < 2; ++f)
		{
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			for (int s = 0; s < 3; ++s)
				(void)peers[s].StepSession(MakeButtonInput(0u), nowUs, nullptr, ops, false);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			for (int s = 0; s < 3; ++s)
				peers[s].PollNetwork(Rollback::WiiuNetAdapter::NowUs());
		}

		// Freeze P2 and advance P0 to the rollback wall (maxRollback=4).
		for (int f = 0; f < 6; ++f)
		{
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			(void)peers[0].StepSession(MakeButtonInput(GameCube::BTN_A), nowUs, nullptr, ops, false);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		// Now P1 sends a mispredicted button press while P2 stays silent.
		for (int f = 0; f < 6; ++f)
		{
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			(void)peers[1].StepSession(MakeButtonInput(GameCube::BTN_B), nowUs, nullptr, ops, false);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));

		bool sawLoad = false;
		const bool gotStalledBurst = peers[0].StepSession(
			MakeButtonInput(GameCube::BTN_A),
			Rollback::WiiuNetAdapter::NowUs(),
			[&](int32_t) { sawLoad = true; return true; },
			ops,
			/*blockingWait=*/false);
		SEV0_CHECK(gotStalledBurst);
		SEV0_CHECK(sawLoad);
		SEV0_CHECK(!ops.empty());
		if (!ops.empty())
		{
			// Every op including the last op in a stalled resim-only burst MUST have rollingBack == true!
			SEV0_CHECK(ops.back().rollingBack);
			SEV0_CHECK(Rollback::ComputeOpIsResimulating(ops.back().rollingBack, ops.size() - 1u, ops.size()));
			if (ops.back().rollingBack)
				REACHED("live_3p_stalled_resim_burst_verified");
		}
		for (auto& p : peers) p.Shutdown(false);
		std::printf("[OK] TestStalledRollbackResimPreservation (stalledOps=%zu)\n", ops.size());
	}

	// =========================================================================
	// Test 3 [SEV-0]: Cancelable perform_handshake (<50ms), early cancel preserved
	// across OpenSocket, and m_sessionReady multi-thread race gate.
	// =========================================================================
	void TestCancelableHandshakeAndSessionReadyRaceGate()
	{
		// 3a. Direct RollbackTransport::perform_handshake cancels in <50ms despite 30s timeout.
		wiiunet::RollbackTransport tr;
		std::string err;
		std::vector<wiiunet::PeerEndpoint> peers = { wiiunet::PeerEndpoint{ 1, "127.0.0.1", 59997u } };
		SEV0_CHECK(tr.open("127.0.0.1", 0u, peers, wiiunet::NetImpairmentConfig{}, err));

		std::atomic<bool> stopFlag{ false };
		wiiunet::HandshakeConfig hcfg{};
		hcfg.session_id = 0x51000003u;
		hcfg.local_slot = 0;
		hcfg.num_players = 2;
		hcfg.local_delay = 1;
		hcfg.max_rollback = 8;
		hcfg.timeout_ms = 30000u;
		hcfg.stop_requested = &stopFlag;

		const auto t0 = std::chrono::steady_clock::now();
		std::thread canceler([&]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			stopFlag.store(true, std::memory_order_release);
		});
		const auto hres = tr.perform_handshake(hcfg);
		const double elapsedMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - t0).count();
		canceler.join();
		tr.close();

		SEV0_CHECK(!hres.ok);
		SEV0_CHECK(hres.canceled);
		SEV0_CHECK(!hres.timed_out);
		SEV0_CHECK(elapsedMs < 150.0);
		if (hres.canceled && elapsedMs < 150.0)
			REACHED("handshake_canceled_fast");

		// 3b. Early cancel before OpenSocket is preserved (NOT cleared by OpenSocket!).
		Rollback::WiiuNetAdapter adapter;
		Rollback::WiiuNetConfig cfg{};
		cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		cfg.sessionId = 0x51000004u;
		cfg.localSlot = 0;
		cfg.numPlayers = 2;
		cfg.bindHost = "127.0.0.1";
		cfg.peers = { wiiunet::PeerEndpoint{ 1, "127.0.0.1", 59998u } };

		const uint64_t gen1 = adapter.BeginConnectAttempt();
		adapter.RequestStop();
		SEV0_CHECK(adapter.IsAttemptCanceled(gen1));
		SEV0_CHECK(!adapter.OpenSocket(cfg, err, gen1));
		SEV0_CHECK(adapter.IsStopRequested());
		SEV0_CHECK(adapter.BoundPort() == 0u);
		REACHED("early_cancel_preserved");

		// Subsequent fresh connect attempt succeeds cleanly.
		const uint64_t gen2 = adapter.BeginConnectAttempt();
		SEV0_CHECK(!adapter.IsAttemptCanceled(gen2));
		SEV0_CHECK(adapter.OpenSocket(cfg, err, gen2));
		SEV0_CHECK(adapter.BoundPort() != 0u);
		adapter.Shutdown(false);

		// 3c. m_sessionReady gate: handshake with publishReady=false keeps IsConnected()==false
		// until PublishSessionReady() is explicitly called after pre-match RTT probing.
		Rollback::WiiuNetAdapter p0;
		Rollback::WiiuNetAdapter p1;
		SEV0_CHECK(PairTwoLoopbackAdapters(p0, p1, 0x51000005u, 1, 8, /*publishReady0=*/false, /*publishReady1=*/true));
		SEV0_CHECK(p0.IsHandshakeComplete());
		SEV0_CHECK(!p0.IsSessionReady());
		SEV0_CHECK(!p0.IsConnected());
		SEV0_CHECK(p1.IsSessionReady());
		SEV0_CHECK(p1.IsConnected());

		// Pre-match RTT/jitter probing and delay update work on connect thread before PublishSessionReady.
		float jit = 0.0f;
		std::thread p1Responder([&]() {
			const auto endAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(60);
			while (std::chrono::steady_clock::now() < endAt)
			{
				p1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		});
		const float rtt = p0.MeasurePreMatchRttAndJitterMs(50u, jit);
		p1Responder.join();
		SEV0_CHECK(std::isfinite(rtt) && std::isfinite(jit));
		SEV0_CHECK(p0.UpdateLocalDelayBeforeStart(2));
		SEV0_CHECK(!p0.IsConnected()); // STILL not exposed before PublishSessionReady!

		p0.PublishSessionReady();
		SEV0_CHECK(p0.IsSessionReady());
		SEV0_CHECK(p0.IsConnected());
		REACHED("session_ready_gate_verified");
		p0.Shutdown();
		p1.Shutdown();

		// 3d. WiiuNetCoreTransport::StartPreMatchAsync + concurrent overlay polling + CancelPreMatchAsync < 100ms.
		ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport transport;
		smash4_online::MatchHandoverPlan plan{};
		plan.match_id = 0x51000006u;
		plan.local_slot = 0u;
		plan.num_players = 2u;
		plan.input_delay = 1u;
		plan.max_rollback = 8u;
		plan.session_seed = 0x123456789ABCDEF0ull;
		plan.peers.resize(2u);
		plan.peers[0].slot = 0u;
		plan.peers[0].is_local = true;
		plan.peers[0].display_name = "P1";
		plan.peers[0].connect_code = "P1#0001";
		plan.peers[1].slot = 1u;
		plan.peers[1].is_local = false;
		plan.peers[1].display_name = "P2";
		plan.peers[1].connect_code = "P2#0002";
		plan.peers[1].direct_host = "127.0.0.1";
		plan.peers[1].direct_port = 59999u; // Nobody listening -> would hang 30s without cancel!

		std::string cfgErr;
		SEV0_CHECK(transport.ConfigureFromPlan(plan, 0u, 0u, 0x03u, nullptr, &cfgErr));
		SEV0_CHECK(transport.StartPreMatchAsync(30000u));

		// Hammer overlay/emulation accessors from another thread while connecting.
		std::atomic<bool> stopReaders{ false };
		std::thread overlayReader([&]() {
			while (!stopReaders.load(std::memory_order_acquire))
			{
				const auto hud = transport.BuildNetHudMetrics();
				SEV0_CHECK(!hud.connected);
				const auto st = transport.Stats();
				SEV0_CHECK(st.framesSimulated == 0u);
				transport.PollNetwork();
				(void)transport.CurrentFrame();
				(void)transport.ConfirmedFrame();
				std::this_thread::yield();
			}
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		const auto cancelStart = std::chrono::steady_clock::now();
		transport.CancelPreMatchAsync();
		const double cancelMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - cancelStart).count();
		stopReaders.store(true, std::memory_order_release);
		overlayReader.join();

		SEV0_CHECK(cancelMs < 200.0);
		SEV0_CHECK(!transport.IsConnected());
		if (cancelMs < 200.0)
			REACHED("async_cancel_fast_no_race");
		std::printf("[OK] TestCancelableHandshakeAndSessionReadyRaceGate (hsCancel=%.1fms, asyncCancel=%.1fms)\n",
			elapsedMs, cancelMs);
	}

	// =========================================================================
	// Test 4 [SEV-1]: IPCQuiesceCoordinator monotonic (epoch, reqId) out-of-order
	// replies + RAM snapshot barrier non-blocking for stale + extended listeners.
	// =========================================================================
	void TestIpcQuiesceMonotonicEpochReqIdAndListeners()
	{
		// Extended long-lived listener device path matching.
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/fpd"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/uhs"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/uhs/0"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/uhs/1"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/ccr_cdc"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/ccr_cdc/0"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/nim"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/nim/boss"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/socket"));
		SEV0_CHECK(coreinit::IsLongLivedListenerDevicePath("/dev/socket/0"));

		// Short-lived / non-matching device paths MUST NOT be classified as listeners.
		SEV0_CHECK(!coreinit::IsLongLivedListenerDevicePath("/dev/fsa"));
		SEV0_CHECK(!coreinit::IsLongLivedListenerDevicePath("/dev/mcp"));
		SEV0_CHECK(!coreinit::IsLongLivedListenerDevicePath("/dev/fpd2"));
		SEV0_CHECK(!coreinit::IsLongLivedListenerDevicePath("/dev/uhs_custom"));
		SEV0_CHECK(!coreinit::IsLongLivedListenerDevicePath(""));
		REACHED("extended_listeners_verified");

		// Out-of-order fast /dev/fsa reply on same slot after older slow request timed out:
		coreinit::IPCQuiesceCoordinator coord;
		const auto tokSlow = coord.OnSubmit(/*core=*/1u, /*slot=*/5u, /*isLongLivedListener=*/false);
		SEV0_CHECK(tokSlow.epoch == 1u && tokSlow.reqId == 1u);

		// Snapshot restore quiesce times out on slow R1 and advances epoch 1 -> 2.
		const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(5), /*advanceEpoch=*/true);
		SEV0_CHECK(!q.quiesced);
		SEV0_CHECK(q.newEpoch == 2u);
		SEV0_CHECK(q.remainingInFlight == 1u);

		// Guest RAM rewound; new fast /dev/fsa request R2 reuses Core 1 Slot 5 in epoch 2!
		const auto tokFast = coord.OnSubmit(/*core=*/1u, /*slot=*/5u, /*isLongLivedListener=*/false);
		SEV0_CHECK(tokFast.epoch == 2u && tokFast.reqId == 2u);

		// Hold RAM snapshot barrier: stale slow R1 must drop immediately WITHOUT blocking!
		SEV0_CHECK(coord.BeginRamSnapshotBarrier(std::chrono::milliseconds(200)));
		{
			const size_t slots[1] = { 5u };
			const coreinit::IPCRequestToken toks[1] = { tokSlow };
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u;
			uint32_t dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(1u, slots, toks, 1u, liveIdx, numLive, dropped);
			SEV0_CHECK(numLive == 0u);
			SEV0_CHECK(dropped == 1u);
			REACHED("stale_token_nonblocking_under_barrier");
		}
		coord.EndRamSnapshotBarrier();

		// Now test the exact out-of-order scenario: slow R3 times out in epoch 2, fast R4
		// reuses slot 7 in epoch 3, and fast R4 replies BEFORE slow R3!
		const auto tokSlow3 = coord.OnSubmit(1u, 7u, false);
		const auto q2 = coord.QuiesceForSnapshot(std::chrono::milliseconds(5), /*advanceEpoch=*/true);
		SEV0_CHECK(q2.newEpoch == 3u);
		const auto tokFast4 = coord.OnSubmit(1u, 7u, false);
		SEV0_CHECK(tokFast4.epoch == 3u && tokFast4.reqId > tokSlow3.reqId);

		// Fast R4 arrives FIRST (while slow R3 is still in flight on slot 7!).
		{
			const size_t slots[1] = { 7u };
			const coreinit::IPCRequestToken toks[1] = { tokFast4 };
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u;
			uint32_t dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(1u, slots, toks, 1u, liveIdx, numLive, dropped);
			SEV0_CHECK(numLive == 1u && liveIdx[0] == 0u);
			SEV0_CHECK(dropped == 0u);
			coord.FinishReplyDelivery();
			if (numLive == 1u && dropped == 0u)
				REACHED("ooo_fast_reply_delivered_live");
		}

		// Slow R3 arrives LATER -> MUST be dropped as stale without touching slot 7!
		{
			const size_t slots[1] = { 7u };
			const coreinit::IPCRequestToken toks[1] = { tokSlow3 };
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u;
			uint32_t dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(1u, slots, toks, 1u, liveIdx, numLive, dropped);
			SEV0_CHECK(numLive == 0u);
			SEV0_CHECK(dropped == 1u);
			if (numLive == 0u && dropped == 1u)
				REACHED("ooo_slow_reply_dropped_stale");
		}

		// Deliver fast R2 on slot 5 to drain all in-flight work cleanly.
		{
			const size_t slots[1] = { 5u };
			const coreinit::IPCRequestToken toks[1] = { tokFast };
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u;
			uint32_t dropped = 0u;
			// Note: R2 was submitted in epoch 2 and epoch is now 3 -> dropped as stale cleanly!
			coord.PrepareReplyDeliveryWithTokens(1u, slots, toks, 1u, liveIdx, numLive, dropped);
			SEV0_CHECK(numLive == 0u && dropped == 1u);
		}
		const auto stats = coord.GetStats();
		SEV0_CHECK(stats.inFlightQuiesceable == 0u);
		SEV0_CHECK(stats.activeReplyDeliveries == 0u);
		SEV0_CHECK(stats.droppedStaleResponses == 3u);
		std::printf("[OK] TestIpcQuiesceMonotonicEpochReqIdAndListeners (dropped=%llu)\n",
			static_cast<unsigned long long>(stats.droppedStaleResponses));
	}

	// =========================================================================
	// Test 5 [SEV-1]: PacedSleepLead, hold_rx tail guard + stall wall-guard
	// failsafe, NTSC 16683 alignment, hostile floats, and live FlushPendingRollback.
	// =========================================================================
	void TestPacedSleepLeadHoldRxAndNtscPeriod()
	{
		// NTSC 59.94006 Hz default alignment.
		Rollback::WiiuNetConfig defCfg{};
		SEV0_CHECK(defCfg.nominalFramePeriodUs == 16683u);
		SEV0_CHECK(Rollback::ComputePacedFramePeriodUs(0u, false, 1.0, 0, 0, false) == 16683ull);
		REACHED("ntsc_16683_aligned");

		// hold_rx tail guard engages inside deferral window and stays latched on slight overshoot.
		Rollback::LateRxDeferralInput hri{};
		hri.remNs = 4'000'000LL; // 4ms <= default 6ms defer window
		hri.emaBurstMs = 5.5;
		hri.overrideDeferMs = -1.0;
		hri.currentFrame = 20;
		hri.confirmedFrame = 18;
		hri.maxRollback = 8;
		hri.pendingRollbackFrames = 0;
		SEV0_CHECK(Rollback::ShouldHoldLateRx(hri));
		SEV0_CHECK(Rollback::UpdateHoldRxLatch(false, hri));

		// Overshoot remNs <= 0 stays latched while headroom remains.
		hri.remNs = -300'000LL;
		SEV0_CHECK(!Rollback::ShouldHoldLateRx(hri));
		SEV0_CHECK(Rollback::UpdateHoldRxLatch(true, hri));

		// Stall wall-guard failsafe: releases hold_rx IMMEDIATELY once (cur - confirmed) >= maxRollback - 1.
		hri.remNs = 3'000'000LL;
		hri.confirmedFrame = 13; // 20 - 13 = 7 >= (8 - 1)
		SEV0_CHECK(!Rollback::ShouldHoldLateRx(hri));
		SEV0_CHECK(!Rollback::UpdateHoldRxLatch(true, hri));
		REACHED("hold_rx_wall_guard_released");

		// Pending rollback or disconnect also immediately releases hold_rx.
		hri.confirmedFrame = 18;
		hri.pendingRollbackFrames = 2;
		SEV0_CHECK(!Rollback::UpdateHoldRxLatch(true, hri));
		hri.pendingRollbackFrames = 0;
		hri.anyPeerDisconnected = true;
		SEV0_CHECK(!Rollback::UpdateHoldRxLatch(true, hri));

		// Only kInput and kBundle are deferrable; control packets NEVER deferred.
		std::array<uint8_t, wiiunet::kWireHeaderBytes + 4> pkt{};
		pkt[5] = static_cast<uint8_t>(wiiunet::PacketType::kInput);
		SEV0_CHECK(Rollback::PacketDeferrableUnderHoldRx(pkt.data(), pkt.size()));
		pkt[5] = static_cast<uint8_t>(wiiunet::PacketType::kBundle);
		SEV0_CHECK(Rollback::PacketDeferrableUnderHoldRx(pkt.data(), pkt.size()));
		pkt[5] = static_cast<uint8_t>(wiiunet::PacketType::kPing);
		SEV0_CHECK(!Rollback::PacketDeferrableUnderHoldRx(pkt.data(), pkt.size()));
		pkt[5] = static_cast<uint8_t>(wiiunet::PacketType::kPong);
		SEV0_CHECK(!Rollback::PacketDeferrableUnderHoldRx(pkt.data(), pkt.size()));
		pkt[5] = static_cast<uint8_t>(wiiunet::PacketType::kEarlyInput);
		SEV0_CHECK(!Rollback::PacketDeferrableUnderHoldRx(pkt.data(), pkt.size()));
		pkt[5] = static_cast<uint8_t>(wiiunet::PacketType::kDisconnect);
		SEV0_CHECK(!Rollback::PacketDeferrableUnderHoldRx(pkt.data(), pkt.size()));
		SEV0_CHECK(!Rollback::PacketDeferrableUnderHoldRx(pkt.data(), 4u));

		// Hostile float resilience on PacedSleepLead & hold_rx calculators.
		SEV0_CHECK(Rollback::ComputePacedSleepLeadUs(0, 1500.0) == 0ull);
		SEV0_CHECK(Rollback::ComputePacedSleepLeadUs(-3, 1500.0) == 0ull);
		SEV0_CHECK(Rollback::ComputePacedSleepLeadUs(2, 1500.0) == 4000ull);
		SEV0_CHECK(Rollback::ComputePacedSleepLeadUs(8, 2500.0) == 12000ull); // clamped to 12ms
		for (double hf : HostileDoubles())
		{
			const uint64_t lead = Rollback::ComputePacedSleepLeadUs(3, hf);
			SEV0_CHECK(lead >= 1500ull && lead <= 12000ull);
			const int64_t defer = Rollback::ComputeLateRxDeferWindowNs(hf, -1.0);
			SEV0_CHECK(defer >= 5'500'000LL && defer <= 8'000'000LL);
			const int64_t deferOvr = Rollback::ComputeLateRxDeferWindowNs(5.5, hf);
			SEV0_CHECK(deferOvr >= 0LL && deferOvr <= 14'000'000LL);
		}
		SEV0_CHECK(Rollback::ClampDeferredLiveDueUs(100000ull, 90000ull) == 100000ull);
		SEV0_CHECK(Rollback::ClampDeferredLiveDueUs(100000ull, 105000ull) == 105000ull);
		SEV0_CHECK(Rollback::ClampDeferredLiveDueUs(100000ull, 200000ull) == 117000ull);
		REACHED("paced_sleep_lead_hostile_floats_safe");

		// Live 2P loopback test: create a pending misprediction and verify FlushPendingRollback()
		// executes the rollback ops with rollingBack == true without advancing current_frame.
		Rollback::WiiuNetAdapter a0;
		Rollback::WiiuNetAdapter a1;
		SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000007u, /*delay=*/1, /*maxRollback=*/8));
		std::vector<Rollback::WiiuNetAdvanceOp> ops;
		for (int f = 0; f < 4; ++f)
		{
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			SEV0_CHECK(a0.StepSession(MakeButtonInput(GameCube::BTN_A), nowUs, nullptr, ops, false));
			if (f < 2)
			{
				SEV0_CHECK(a1.StepSession(MakeButtonInput(0u), nowUs, nullptr, ops, false));
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				a0.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				a1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		// Now P1 sends a contrasting input for frames 2..3 -> P0 receives misprediction.
		for (int f = 2; f < 4; ++f)
			SEV0_CHECK(a1.StepSession(MakeButtonInput(GameCube::BTN_B), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, false));
		std::this_thread::sleep_for(std::chrono::milliseconds(5));

		bool loaded = false;
		const int32_t frameBefore = a0.CurrentFrame();
		const bool flushed = a0.FlushPendingRollback(
			Rollback::WiiuNetAdapter::NowUs(),
			[&](int32_t) { loaded = true; return true; },
			ops);
		SEV0_CHECK(flushed);
		SEV0_CHECK(loaded);
		SEV0_CHECK(!ops.empty());
		SEV0_CHECK(a0.CurrentFrame() == frameBefore);
		for (const auto& op : ops)
			SEV0_CHECK(op.rollingBack);
		if (flushed && loaded && !ops.empty())
			REACHED("live_flush_pending_rollback_verified");

		a0.Shutdown();
		a1.Shutdown();
		std::printf("[OK] TestPacedSleepLeadHoldRxAndNtscPeriod (flushedOps=%zu)\n", ops.size());
	}

	// =========================================================================
	// Test 6 [SEV-1]: LoopWatch wiring & >1s stall root-cause classification.
	// =========================================================================
	void TestLoopWatchWiringAndStallClassification()
	{
		// Deterministic classifier covers all 4 root causes cleanly.
		SEV0_CHECK(wiiunet::classify_loop_stall(75.0, 40.0, false) == wiiunet::StallCause::kGameThreadSpin);
		SEV0_CHECK(wiiunet::classify_loop_stall(5.0, 88.0, false) == wiiunet::StallCause::kOsCpuStarvation);
		SEV0_CHECK(wiiunet::classify_loop_stall(3.0, 20.0, true) == wiiunet::StallCause::kNetworkStall);
		SEV0_CHECK(wiiunet::classify_loop_stall(3.0, 20.0, false) == wiiunet::StallCause::kWaitOrLockStall);
		for (double hf : HostileDoubles())
		{
			const auto c = wiiunet::classify_loop_stall(hf, hf, true);
			SEV0_CHECK(c != wiiunet::StallCause::kNone);
		}
		REACHED("loop_watch_causes_verified");

		// Wired inside WiiuNetAdapter: armed after handshake, beats on StepSession,
		// and emits formatted stall log line once >= 1s passes without a beat.
		Rollback::WiiuNetAdapter a0;
		Rollback::WiiuNetAdapter a1;
		SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000008u, 1, 8));
		SEV0_CHECK(a0.LoopWatch().is_armed());

		std::vector<Rollback::WiiuNetAdvanceOp> ops;
		const uint64_t t0 = Rollback::WiiuNetAdapter::NowUs();
		SEV0_CHECK(a0.StepSession(MakeButtonInput(0u), t0, nullptr, ops, false));
		SEV0_CHECK(a1.StepSession(MakeButtonInput(0u), t0, nullptr, ops, false));

		// Simulate a 1.5s stall window with no beats and quiet network -> must fire diagnostic log!
		std::string stallLine;
		SEV0_CHECK(!a0.ConsumeLoopWatchStallLog(t0 + 200'000ull, stallLine));
		SEV0_CHECK(a0.ConsumeLoopWatchStallLog(t0 + 1'500'000ull, stallLine));
		SEV0_CHECK(!stallLine.empty());
		SEV0_CHECK(stallLine.find("LoopWatch") != std::string::npos || stallLine.find("stall") != std::string::npos);
		SEV0_CHECK(a0.LoopWatch().stall_report_count() >= 1u);
		REACHED("loop_watch_stall_logged");

		// Bug #420 regression: DisarmLoopWatch() pauses LoopWatch between preserved-transport
		// rematches (no phantom CSS/SSS stall reports), and PreparePreservedTransportForFrame0()
		// re-arms it cleanly for the next match.
		const uint64_t reportsBeforeCssPause = a0.LoopWatch().stall_report_count();
		a0.DisarmLoopWatch();
		SEV0_CHECK(!a0.LoopWatch().is_armed());
		std::string cssPauseLine;
		SEV0_CHECK(!a0.ConsumeLoopWatchStallLog(t0 + 10'000'000ull, cssPauseLine));
		SEV0_CHECK(a0.LoopWatch().stall_report_count() == reportsBeforeCssPause);
		a0.PreparePreservedTransportForFrame0();
		SEV0_CHECK(a0.LoopWatch().is_armed());
		REACHED("bug420_loop_watch_disarm_between_matches");

		a0.Shutdown();
		a1.Shutdown();
		SEV0_CHECK(!a0.LoopWatch().is_armed());
		std::printf("[OK] TestLoopWatchWiringAndStallClassification (%s)\n", stallLine.c_str());

		// #297 regression: LoopWatchStallLatch preserves non-recovery cause + durationMs
		// across the RelayClient recovery race so ConsumeLoopWatchStallLog never emits
		// misleading cause=none stallMs=0 on a real stall_report.
		{
			Rollback::LoopWatchStallLatch latch{};
			latch.Reset(0u);

			// Stall #1 fires at frame 1465 with network_stall for 1250ms, then recovers
			// (RelayClient clears last_cause_=kNone and StepSession clears stallMs=0)
			// BEFORE ConsumeLoopWatchStallLog runs.
			latch.ObserveLive(1u, wiiunet::StallCause::kNetworkStall, 1250u, 1465);
			std::string relayLine;
			SEV0_CHECK(latch.ConsumeRelayStallLog(
				1u, wiiunet::StallCause::kNone, 0u, 1466, 0u, relayLine));
			SEV0_CHECK(relayLine.find("stall_report=1") != std::string::npos);
			SEV0_CHECK(relayLine.find("cause=network_stall") != std::string::npos);
			SEV0_CHECK(relayLine.find("frame=1465") != std::string::npos);
			SEV0_CHECK(relayLine.find("stallMs=1250") != std::string::npos);
			SEV0_CHECK(relayLine.find("cause=none") == std::string::npos);
			SEV0_CHECK(relayLine.find("stallMs=0") == std::string::npos);

			// Re-consuming unchanged report count must return false (zero duplicate logs).
			SEV0_CHECK(!latch.ConsumeRelayStallLog(
				1u, wiiunet::StallCause::kNone, 0u, 1467, 0u, relayLine));

			// Stall #2 via non-recovery LoopStallReport followed by recovery report:
			// recovery must NEVER clobber the latched cause or durationMs.
			wiiunet::LoopStallReport stallRep{};
			stallRep.recovered = false;
			stallRep.cause = wiiunet::StallCause::kGameThreadSpin;
			stallRep.stall_duration_us = 1'850'000ull;
			stallRep.frame = 1900u;
			latch.ObserveReport(2u, stallRep);

			wiiunet::LoopStallReport recRep{};
			recRep.recovered = true;
			recRep.cause = wiiunet::StallCause::kNone;
			recRep.stall_duration_us = 1'900'000ull;
			recRep.frame = 1901u;
			latch.ObserveReport(2u, recRep);

			SEV0_CHECK(latch.ConsumeRelayStallLog(
				2u, wiiunet::StallCause::kNone, 0u, 1902, 0u, relayLine));
			SEV0_CHECK(relayLine.find("stall_report=2") != std::string::npos);
			SEV0_CHECK(relayLine.find("cause=game_thread_spin") != std::string::npos);
			SEV0_CHECK(relayLine.find("frame=1900") != std::string::npos);
			SEV0_CHECK(relayLine.find("stallMs=1850") != std::string::npos);

			// Stall #3 consumed live while still stalling uses live cause + live duration.
			SEV0_CHECK(latch.ConsumeRelayStallLog(
				3u, wiiunet::StallCause::kWaitOrLockStall, 1050u, 2050, 0u, relayLine));
			SEV0_CHECK(relayLine.find("stall_report=3") != std::string::npos);
			SEV0_CHECK(relayLine.find("cause=wait_or_lock_stall") != std::string::npos);
			SEV0_CHECK(relayLine.find("stallMs=1050") != std::string::npos);

			// Bug #420 regression: recovery beat arrived 1 ms ago (liveDurationMs=1) BEFORE
			// RelayClient's 100 ms watchdog poll cleared last_cause_ back to kNone.
			// Must preserve the latched 4830 ms stall duration instead of shrinking to stallMs=1.
			latch.ObserveLive(11u, wiiunet::StallCause::kWaitOrLockStall, 4830u, 7721);
			SEV0_CHECK(latch.ConsumeRelayStallLog(
				11u, wiiunet::StallCause::kWaitOrLockStall, 1u, 7721, 4830u, relayLine));
			SEV0_CHECK(relayLine.find("stall_report=11") != std::string::npos);
			SEV0_CHECK(relayLine.find("stallMs=4830") != std::string::npos);
			SEV0_CHECK(relayLine.find("stallMs=1 ") == std::string::npos &&
			           relayLine.rfind("stallMs=1") != relayLine.size() - 9u);

			// Reset clears latched state cleanly across match boundaries.
			latch.Reset(11u);
			SEV0_CHECK(latch.latchedCause == wiiunet::StallCause::kNone);
			SEV0_CHECK(latch.latchedDurationMs == 0u);
			SEV0_CHECK(!latch.ConsumeRelayStallLog(
				11u, wiiunet::StallCause::kNone, 0u, 0, 0u, relayLine));
			REACHED("v0322_loop_watch_stall_latch_verified");
		}
	}

	// =========================================================================
	// Test 7 [SEV-1]: Mid-match 500ms QoS auto-unmark (#770) + 3s initial silence
	// + cross-OS clear_dscp_qos + SpectateUploader LEDBAT/concurrency cap.
	// =========================================================================
	void TestMidMatchQosUnmarkAndSpectateLedbat()
	{
		// 7a. Initial 3s silence unmark.
		wiiunet::udp::QosSilenceUnmarkTracker tInit{};
		tInit.arm(10'000ull);
		SEV0_CHECK(tInit.evaluate(3'009'999ull) == wiiunet::udp::QosSilenceUnmarkTracker::Trigger::kNone);
		SEV0_CHECK(tInit.evaluate(3'010'000ull) == wiiunet::udp::QosSilenceUnmarkTracker::Trigger::kInitialSilence);
		SEV0_CHECK(!tInit.active);
		REACHED("qos_initial_3s_unmark");

		// 7b. Mid-match >=500ms wait unmark (#770).
		wiiunet::udp::QosSilenceUnmarkTracker tMid{};
		tMid.arm(0ull);
		tMid.note_rx(100'000ull); // Healthy initial traffic arrived
		tMid.note_tx(200'000ull); // Outbound match packet sent
		// Inbound reply at +200ms clears wait timer -> must NOT unmark!
		SEV0_CHECK(tMid.evaluate(399'000ull) == wiiunet::udp::QosSilenceUnmarkTracker::Trigger::kNone);
		tMid.note_rx(400'000ull);
		SEV0_CHECK(tMid.active);
		// Now ISP starts dropping DSCP EF mid-match: outbound TX at 500ms, silence >= 500ms!
		tMid.note_tx(500'000ull);
		SEV0_CHECK(tMid.evaluate(999'999ull) == wiiunet::udp::QosSilenceUnmarkTracker::Trigger::kNone);
		SEV0_CHECK(tMid.evaluate(1'000'000ull) == wiiunet::udp::QosSilenceUnmarkTracker::Trigger::kMidMatchSilence);
		SEV0_CHECK(!tMid.active);
		REACHED("qos_midmatch_500ms_unmark");

		// 7c. Cross-OS DSCP mark + clear on real UDP socket (TOS cleared to 0, no CS4 fallback).
		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		SEV0_CHECK(sock != wiiunet::udp::kBadSock);
		if (sock != wiiunet::udp::kBadSock)
		{
			(void)wiiunet::udp::set_dscp_qos(sock, false, 46u);
			const bool cleared = wiiunet::udp::clear_dscp_qos(sock, false);
			int tosVal = -1;
			wiiunet::udp::SockLen tosLen = static_cast<wiiunet::udp::SockLen>(sizeof(tosVal));
			if (cleared && ::getsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<char*>(&tosVal), &tosLen) == 0)
			{
				SEV0_CHECK(tosVal == 0);
			}
			wiiunet::udp::close_sock(sock);
			REACHED("dscp_clear_socket_verified");
		}

		// 7d. SpectateUploader LEDBAT + futile-after + 1-packet-in-flight cap.
		smash4_online::SpectateUploader up;
		smash4_online::SpectateUploaderConfig ucfg{};
		ucfg.initial_role = smash4_online::SpectateRole::kPrimary;
		ucfg.num_players = 2u;
		ucfg.chunk_frames = 30u;
		ucfg.max_unacked_bytes = smash4_online::kSpectateMaxUnackedBytes; // 256B = 1 chunk inflight
		ucfg.ledbat_target_delay_ms = smash4_online::kSpectateLedbatTargetDelayMs;
		ucfg.futile_pause_ms = smash4_online::kSpectateFutilePauseMs;
		ucfg.clean_resume_ms = smash4_online::kSpectateCleanResumeMs;

		smash4_online::MatchSetupPacket setup{};
		setup.mode = smash4_online::kMatchModeDirect;
		setup.stage_id = 1u;
		setup.stock_count = 2u;
		setup.time_seconds = 360u;
		setup.launch_rate_x10 = 10u;
		setup.match_index = 1u;
		setup.set_game_number = 1u;
		setup.session_seed = 1ull;
		setup.match_seed = smash4_online::derive_match_seed_v1(setup.session_seed, setup.match_index);
		setup.active_player_mask = 0x03u;
		setup.players.resize(2u);
		setup.players[0].slot = 0u;
		setup.players[1].slot = 1u;
		std::vector<uint8_t> s4ms;
		SEV0_CHECK(smash4_online::encode_match_setup_packet(setup, s4ms));

		smash4_online::SpectateStreamHeader hdr{};
		hdr.match_id = 42u;
		hdr.game_number = 1u;
		hdr.match_setup_bytes = s4ms;

		uint32_t chunksSeen = 0u;
		smash4_online::SpectateUploaderCallbacks cbs{};
		cbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& bytes) -> bool {
			++chunksSeen;
			// Do NOT ack immediately on first chunk to test 1-inflight unacked cap.
			(void)bytes;
			return true;
		};

		const uint64_t baseUs = 10'000'000ull;
		SEV0_CHECK(up.start(ucfg, hdr, std::move(cbs), baseUs));
		std::array<wiiunet::smash4::Smash4Pad, 4> pads{};
		for (int32_t f = 0; f < 60; ++f)
			SEV0_CHECK(up.OnConfirmedReplayFrame(f, pads, 0ull, 0x1234u, true, 2u));

		// Pump at +1s: S4SH header emits; while unacked > max_unacked_bytes, second chunk is held!
		up.pump_once(baseUs + 1'000'000ull);
		const uint32_t afterFirstPump = chunksSeen;
		SEV0_CHECK(afterFirstPump == 1u);
		up.pump_once(baseUs + 2'000'000ull);
		SEV0_CHECK(chunksSeen == 1u); // Blocked by 1-in-flight unacked cap!
		REACHED("spectate_single_inflight_enforced");

		// Ack bytes + establish steady baseline past warmup_ms, then inject HTTPS RTT spike (20ms -> 250ms):
		// LEDBAT MUST smoothly back off effective_rate_bps WITHOUT entering sticky paused_for_congestion!
		up.ack_bytes(65536u);
		smash4_online::SpectateLinkTelemetry tel{};
		tel.ingest_rtt_ms = 20.0f;
		up.update_telemetry(tel);
		up.pump_once(baseUs + 3'000'000ull);
		up.pump_once(baseUs + 12'000'000ull);
		const uint32_t steadyBeforeSpike = up.stats().effective_rate_bps;
		SEV0_CHECK(!up.stats().paused_for_congestion);
		SEV0_CHECK(steadyBeforeSpike == ucfg.steady_rate_bps);

		tel.ingest_rtt_ms = 250.0f; // +230ms queuing delay (> 100ms LEDBAT target)
		up.update_telemetry(tel);
		for (uint64_t step = 0ull; step < 8ull; ++step)
			up.pump_once(baseUs + 12'100'000ull + step * 50'000ull);
		const auto stLedbat = up.stats();
		SEV0_CHECK(!stLedbat.paused_for_congestion);
		SEV0_CHECK(stLedbat.pause_count == 0u);
		SEV0_CHECK(stLedbat.ledbat_backoffs > 0u);
		SEV0_CHECK(stLedbat.effective_rate_bps < steadyBeforeSpike);
		SEV0_CHECK(stLedbat.effective_rate_bps >= ucfg.min_ledbat_rate_bps);
		REACHED("spectate_ledbat_smooth_backoff_verified");

		// Real gameplay impact (kRollback and kLoss) MUST still pause upload immediately!
		tel.ingest_rtt_ms = 20.0f;
		tel.recent_rollback_depth = 5u;
		up.update_telemetry(tel);
		up.pump_once(baseUs + 13'000'000ull);
		const auto stRb = up.stats();
		SEV0_CHECK(stRb.paused_for_congestion);
		SEV0_CHECK(stRb.last_pause_reason == smash4_online::SpectatePauseReason::kRollback);

		smash4_online::SpectateUploader upLoss;
		smash4_online::SpectateUploaderCallbacks lossCbs{};
		lossCbs.on_chunk = [&](smash4_online::SpectateChunkKind, uint32_t, const std::vector<uint8_t>& b) -> bool {
			upLoss.ack_bytes(b.size());
			return true;
		};
		SEV0_CHECK(upLoss.start(ucfg, hdr, std::move(lossCbs), baseUs));
		smash4_online::SpectateLinkTelemetry lossTel{};
		lossTel.ingest_rtt_ms = 20.0f;
		lossTel.packet_loss_pct = 5.0f;
		upLoss.update_telemetry(lossTel);
		upLoss.pump_once(baseUs + 1'000'000ull);
		const auto stLoss = upLoss.stats();
		SEV0_CHECK(stLoss.paused_for_congestion);
		SEV0_CHECK(stLoss.last_pause_reason == smash4_online::SpectatePauseReason::kLoss);
		upLoss.stop(nullptr, baseUs + 2'000'000ull);
		REACHED("spectate_gameplay_pause_verified");

		up.stop(nullptr, baseUs + 8'000'000ull);
		std::printf("[OK] TestMidMatchQosUnmarkAndSpectateLedbat (chunks=%u, ledbatBackoffs=%llu, rate=%u->%u, rbPauses=%llu, lossPauses=%llu)\n",
			chunksSeen,
			static_cast<unsigned long long>(stLedbat.ledbat_backoffs),
			steadyBeforeSpike,
			stLedbat.effective_rate_bps,
			static_cast<unsigned long long>(stRb.pause_count),
			static_cast<unsigned long long>(stLoss.pause_count));
	}

	// =========================================================================
	// Test 8 [SEV-1]: MmUdpSocket::EnsureOpen() non-blocking async DNS & backoff.
	// =========================================================================
	void TestMmUdpSocketAsyncNonBlockingDnsBackoff()
	{
		using ForGloryOnline::CoreBackend::Detail::MmUdpSocket;

		// Fast paths: numeric IPv4, IPv6, and "localhost" resolve synchronously with zero DNS.
		{
			MmUdpSocket s;
			SEV0_CHECK(s.ConfigureEndpoint("127.0.0.1", 43113u));
			SEV0_CHECK(s.EnsureOpen());
			SEV0_CHECK(s.IsOpen());
			s.Close();

			SEV0_CHECK(s.ConfigureEndpoint("localhost", 43113u));
			const auto t0 = std::chrono::steady_clock::now();
			SEV0_CHECK(s.EnsureOpen());
			const double ms = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - t0).count();
			SEV0_CHECK(ms < 25.0);
			SEV0_CHECK(s.IsOpen());
			s.Close();
			REACHED("mm_dns_fast_paths");
		}

		// Non-numeric unresolvable hostname (RFC 2606 .invalid): MUST NEVER block EnsureOpen()!
		{
			MmUdpSocket s;
			SEV0_CHECK(s.ConfigureEndpoint("nonexistent-4glory-sev0-test.invalid", 43113u));
			const auto t0 = std::chrono::steady_clock::now();
			const bool openedFirst = s.EnsureOpen();
			const double firstMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - t0).count();
			SEV0_CHECK(!openedFirst);
			SEV0_CHECK(firstMs < 50.0);

			// Immediate repeated calls while in-flight or in backoff also return in < 10ms.
			const auto t1 = std::chrono::steady_clock::now();
			for (int i = 0; i < 10; ++i)
				SEV0_CHECK(!s.EnsureOpen());
			const double burstMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - t1).count();
			SEV0_CHECK(burstMs < 20.0);
			s.Close();
			if (firstMs < 50.0 && burstMs < 20.0)
				REACHED("mm_dns_nonblocking_backoff");
			std::printf("[OK] TestMmUdpSocketAsyncNonBlockingDnsBackoff (first=%.2fms, 10xBurst=%.2fms)\n",
				firstMs, burstMs);
		}
	}

	// =========================================================================
	// Test 9 [SEV-0 / G8.9]: kSetupActionChatDisabled handled during
	// FlushAndPumpMmLocked() while Detail::g_mtx is held MUST NOT deadlock.
	// =========================================================================
	void TestPeerChatDisabledDrainUnderDetailG_mtxNoDeadlock()
	{
		wiiunet::udp::ensure_wsa();
		auto allocFreeV4Port = []() -> uint16_t {
			wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == wiiunet::udp::kBadSock)
				return 0u;
			sockaddr_in sa{};
			sa.sin_family = AF_INET;
			sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			sa.sin_port = 0u;
			uint16_t port = 0u;
			if (::bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0)
			{
				wiiunet::udp::SockLen sl = static_cast<wiiunet::udp::SockLen>(sizeof(sa));
				if (::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &sl) == 0)
					port = ntohs(sa.sin_port);
			}
			wiiunet::udp::close_sock(s);
			return port;
		};

		const uint16_t portHost = allocFreeV4Port();
		const uint16_t portGuest = allocFreeV4Port();
		SEV0_CHECK(portHost != 0u && portGuest != 0u && portHost != portGuest);

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_sev0_g89_chat_disabled";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg");
		ForGloryOnline::CoreBackend::ResetPeerChatDisabledState();

		Rollback::WiiuNetConfig hostCfg{};
		hostCfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		hostCfg.sessionId = 9052u;
		hostCfg.localSlot = 0;
		hostCfg.numPlayers = 2;
		hostCfg.bindHost = "127.0.0.1";
		hostCfg.listenPort = portHost;
		hostCfg.handshakeTimeoutMs = 4000u;
		hostCfg.peers.push_back(wiiunet::PeerEndpoint{ 1, "127.0.0.1", portGuest });

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "9052";
		ho.localSlot = 1;
		ho.localPort = portGuest;
		ho.isHost = false;
		ho.connectToken = 0x5252112233445566ull;
		BrawlOnlineCore::MatchedPlayer mp0{};
		mp0.slot = 0;
		mp0.isLocal = false;
		mp0.displayName = "HostPeer";
		mp0.endpointIp = "127.0.0.1";
		mp0.endpointPort = portHost;
		mp0.lanIp = "127.0.0.1";
		mp0.lanPort = portHost;
		BrawlOnlineCore::MatchedPlayer mp1{};
		mp1.slot = 1;
		mp1.isLocal = true;
		mp1.displayName = "GuestPeer";
		ho.players = { mp0, mp1 };

		std::string cfgErr;
		SEV0_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		Rollback::WiiuNetAdapter hostAdapter;
		std::string hostErr;
		std::atomic<bool> hostOk{ false };
		std::thread hostThread([&] {
			hostOk.store(hostAdapter.Start(hostCfg, hostErr), std::memory_order_release);
		});
		const bool guestOk = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(4000u);
		hostThread.join();

		SEV0_CHECK(guestOk);
		SEV0_CHECK(hostOk.load());

		// Host sends kSetupActionChatDisabled (disabled=1) to Guest.
		const uint8_t flag[1] = { 1u };
		SEV0_CHECK(hostAdapter.SendGameSetupAction(
			ForGloryOnline::CoreBackend::kSetupActionChatDisabled,
			0xFFu,
			std::span<const uint8_t>(flag, 1u),
			0u,
			Rollback::WiiuNetAdapter::NowUs()));

		// Poll Guest transport until the packet arrives in m_rxSetupActions, then
		// execute FlushAndPumpMmLocked() AND g_transport.DrainSetupActionsLocked()
		// while holding Detail::g_mtx (exact 3-hop G8.9 path: Room/IPC caller ->
		// FlushAndPumpMmLocked -> DrainSetupActionsLocked -> OnPeerChatDisabledSignalLocked).
		// Must intercept kSetupActionChatDisabled without deadlocking or forwarding it!
		bool observed = false;
		size_t forwardedCount = 0u;
		for (int attempt = 0; attempt < 50 && !observed; ++attempt)
		{
			ForGloryOnline::CoreBackend::Detail::g_transport.PollNetwork();
			{
				std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
				ForGloryOnline::CoreBackend::Detail::FlushAndPumpMmLocked();
				std::vector<smash4_online::ReceivedSetupAction> rxActions;
				forwardedCount += ForGloryOnline::CoreBackend::Detail::g_transport.DrainSetupActionsLocked(rxActions);
			}
			observed = ForGloryOnline::CoreBackend::IsPeerChatDisabled(0);
			if (!observed)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}

		SEV0_CHECK(observed);
		SEV0_CHECK(forwardedCount == 0u);
		SEV0_CHECK(ForGloryOnline::CoreBackend::IsPeerChatDisabled(0));
		REACHED("g89_chat_disabled_under_g_mtx_no_deadlock");

		hostAdapter.Shutdown();
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		ForGloryOnline::CoreBackend::Shutdown();
		std::filesystem::remove_all(tmpDir, ec);
		std::printf("[OK] TestPeerChatDisabledDrainUnderDetailG_mtxNoDeadlock\n");
	}

	// =========================================================================
	// Test 10 [0.3.18 P0-1]: Free-Play Room DesyncReplay gating, early/rb==0
	// rejection, 1-retry cap, fresh seed/session_id, game_number preservation,
	// and resimulation-safe abort banner countdown.
	// =========================================================================
	void TestV0318P01DesyncReplayGatingAndResimCountdown()
	{
		using namespace Smash4Online;

		// 1. Free-Play Room (bestOf==0) MUST NEVER replay on desync even with stageSetupActive==true!
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, false, true, 0u, false, 0u, 500u, 4u));
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, false, true, 0u, true, 0u, 500u, 4u));
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, false, true, 0u, true, 1u, 1000u, 10u));
		REACHED("p0_1_free_play_room_never_replays_desync");

		// 2. Deterministic early/Frame-0 desyncs (simFrame <= 120) or zero-rollback desyncs NEVER auto-replay!
		for (uint64_t earlyFrame : { 0ull, 14ull, 30ull, 65ull, 91ull, 120ull })
		{
			SEV0_CHECK(!ShouldReplayStageOnDesync(true, true, false, 0u, true, 1u, earlyFrame, 5u));
			SEV0_CHECK(!ShouldReplayStageOnDesync(true, false, true, 3u, true, 1u, earlyFrame, 5u));
		}
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, true, false, 0u, true, 1u, 600u, 0u));
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, false, true, 5u, true, 1u, 600u, 0u));
		REACHED("p0_1_early_or_zero_rb_desync_never_replays");

		// 3. Genuine mid-match Ranked / Bo3+ Room desync (>120f && rollbacks > 0) caps strictly at 1 retry!
		SEV0_CHECK(ShouldReplayStageOnDesync(true, true, false, 0u, false, 1u, 121u, 1u));
		SEV0_CHECK(ShouldReplayStageOnDesync(true, false, true, 3u, false, 1u, 300u, 3u));
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, true, false, 0u, false, 2u, 300u, 3u));
		SEV0_CHECK(!ShouldReplayStageOnDesync(true, false, true, 3u, false, 2u, 300u, 3u));
		REACHED("p0_1_midmatch_desync_capped_at_one_retry");

		// 4. Fresh deterministic matchSeed & session_id for retry + g_activeGameNumber not inflated!
		const uint64_t seed0 = 0x1122334455667788ULL;
		const uint64_t seed1 = NextDesyncReplaySeed(seed0, 1u);
		SEV0_CHECK(seed1 != seed0);
		SEV0_CHECK(seed1 == NextDesyncReplaySeed(seed0, 1u));
		const std::string sid1 = BuildDesyncReplaySessionMatchId("1648318415", 1u);
		SEV0_CHECK(!sid1.empty() && sid1 != "1648318415");
		SEV0_CHECK(sid1 == BuildDesyncReplaySessionMatchId("1648318415", 1u));
		SEV0_CHECK(ResolveNextActiveGameNumber(0u, false) == 1u);
		SEV0_CHECK(ResolveNextActiveGameNumber(1u, true) == 1u);  // DesyncReplay keeps g1 (no 3x inflation!)
		SEV0_CHECK(ResolveNextActiveGameNumber(3u, true) == 3u);  // Game 3 retry keeps g3
		SEV0_CHECK(ResolveNextActiveGameNumber(1u, false) == 2u); // Normal next game advances g1 -> g2
		REACHED("p0_1_retry_seed_session_and_game_num_invariant");

		// 5. Resimulation-safe abort banner countdown: 200 resim frames MUST NOT decrement countdown!
		int desyncBanner = 90;
		int discBanner = 90;
		for (int i = 0; i < 200; ++i)
		{
			SEV0_CHECK(!StepAbortBannerCountdown(desyncBanner, /*isResimulating=*/true));
			SEV0_CHECK(!StepAbortBannerCountdown(discBanner, /*isResimulating=*/true));
		}
		SEV0_CHECK(desyncBanner == 90);
		SEV0_CHECK(discBanner == 90);
		for (int i = 0; i < 89; ++i)
		{
			SEV0_CHECK(!StepAbortBannerCountdown(desyncBanner, /*isResimulating=*/false));
			SEV0_CHECK(!StepAbortBannerCountdown(discBanner, /*isResimulating=*/false));
		}
		SEV0_CHECK(desyncBanner == 1 && discBanner == 1);
		// One final resim frame at 1 remaining must STILL not fire!
		SEV0_CHECK(!StepAbortBannerCountdown(desyncBanner, /*isResimulating=*/true));
		SEV0_CHECK(desyncBanner == 1);
		// 90th live frame fires cleanly!
		SEV0_CHECK(StepAbortBannerCountdown(desyncBanner, /*isResimulating=*/false));
		SEV0_CHECK(StepAbortBannerCountdown(discBanner, /*isResimulating=*/false));
		SEV0_CHECK(desyncBanner == 0 && discBanner == 0);
		REACHED("p0_1_resim_countdown_gate_verified");

		std::printf("[OK] TestV0318P01DesyncReplayGatingAndResimCountdown\n");
	}

	// =========================================================================
	// Test 11 [0.3.18 P0-1 + P0-5]: Free-Play Room Telemetry Handover Order,
	// Contract A desync diagnostics JSON serialization, and live 2P loopback
	// CrossplayDigestV2 sub-digest mismatch mask exchange.
	// =========================================================================
	void TestV0318P01AndP05TelemetryHandoverAndDesyncDiag()
	{
		using namespace ForGloryOnline::CoreBackend;

		// 1. Free-Play Room completed match MUST emit numeric matchId + real region (not direct-<hex>:g1 + auto).
		{
			MatchTelemetryPayload p{};
			p.matchId = BuildMatchTelemetryMatchId("1648318415", 1u, 0xCAFEBABE12345678ULL);
			p.mode = "with_friends";
			p.modHash = "b2da7140";
			p.region = SanitizeMatchTelemetryRegion("na-east");
			p.clientVersion = "0.3.18";
			p.route = "direct";
			p.endReason = "complete";
			p.stageId = 30u;
			p.stageForm = 0u;
			const std::string json = BuildMatchTelemetryJson(p);
			picojson::value parsed;
			const std::string err = picojson::parse(parsed, json);
			SEV0_CHECK(err.empty() && parsed.is<picojson::object>());
			const auto& obj = parsed.get<picojson::object>();
			SEV0_CHECK(obj.at("matchId").get<std::string>() == "1648318415:g1");
			SEV0_CHECK(obj.at("region").get<std::string>() == "na-east");
			SEV0_CHECK(obj.at("desync_frame").is<picojson::null>());
			SEV0_CHECK(static_cast<uint16_t>(obj.at("stage_id").get<double>()) == 30u);
			SEV0_CHECK(static_cast<uint8_t>(obj.at("stage_form").get<double>()) == 0u);
			SEV0_CHECK(obj.at("digest_mismatch_mask").is<picojson::null>());
			REACHED("p0_1_free_play_telemetry_numeric_match_id_and_region");
		}

		// 2. Desynced match emits Contract A optional fields: desync_frame, stage_id, stage_form, digest_mismatch_mask.
		{
			MatchTelemetryPayload p{};
			p.matchId = BuildMatchTelemetryMatchId("1648318420", 2u, 0xDEADBEEF00000001ULL);
			p.mode = "ranked";
			p.modHash = "b2da7140";
			p.region = "na-east";
			p.clientVersion = "0.3.18";
			p.route = "direct";
			p.endReason = "desync";
			p.desyncFrame = 30u;
			p.stageId = 43u;
			p.stageForm = 1u;
			p.digestMismatchMask = 0x05u; // bit0=rng | bit2=f0
			const std::string json = BuildMatchTelemetryJson(p);
			picojson::value parsed;
			const std::string err = picojson::parse(parsed, json);
			SEV0_CHECK(err.empty() && parsed.is<picojson::object>());
			const auto& obj = parsed.get<picojson::object>();
			SEV0_CHECK(static_cast<uint32_t>(obj.at("desync_frame").get<double>()) == 30u);
			SEV0_CHECK(static_cast<uint16_t>(obj.at("stage_id").get<double>()) == 43u);
			SEV0_CHECK(static_cast<uint8_t>(obj.at("stage_form").get<double>()) == 1u);
			SEV0_CHECK(static_cast<uint32_t>(obj.at("digest_mismatch_mask").get<double>()) == 0x05u);
			REACHED("p0_5_contract_a_desync_json_verified");
		}

		// 3. Exhaustive 16-state CrossplayDigestV2 sub-digest mismatch mask + live loopback exchange.
		for (uint32_t expectedMask = 0u; expectedMask < 16u; ++expectedMask)
		{
			Rollback::DesyncDigestV2Summary a{};
			a.frame = 30;
			a.rngCrc = 0x11111111u;
			a.globalCrc = 0x22222222u;
			a.f0Crc = 0x33333333u;
			a.f1Crc = 0x44444444u;
			a.valid = true;
			Rollback::DesyncDigestV2Summary b = a;
			if (expectedMask & 1u) b.rngCrc ^= 1u;
			if (expectedMask & 2u) b.globalCrc ^= 1u;
			if (expectedMask & 4u) b.f0Crc ^= 1u;
			if (expectedMask & 8u) b.f1Crc ^= 1u;
			SEV0_CHECK(Rollback::ComputeCrossplayDigestMismatchMask(a, b) == expectedMask);
		}
		{
			Rollback::WiiuNetAdapter a0;
			Rollback::WiiuNetAdapter a1;
			SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000318u, /*delay=*/1, /*maxRollback=*/8));
			Rollback::ResetLastWiiuNetDesyncDiagnostics();

			Rollback::DesyncDigestV2Summary p0Dig{};
			p0Dig.frame = 0;
			p0Dig.rngCrc = 0xAAAA0001u;
			p0Dig.globalCrc = 0xBBBB0002u;
			p0Dig.f0Crc = 0xCCCC0003u;
			p0Dig.f1Crc = 0xDDDD0004u;
			p0Dig.valid = true;

			Rollback::DesyncDigestV2Summary p1Dig = p0Dig;
			p1Dig.globalCrc ^= 0xFFu; // bit1=glob
			p1Dig.f1Crc ^= 0x55u;     // bit3=f1 -> mask = 0x0A

			std::array<uint8_t, Rollback::kDesyncDigestV2WireBytes> wire{};
			SEV0_CHECK(Rollback::EncodeDesyncDigestV2Wire(p1Dig, wire));
			SEV0_CHECK(a1.SendGameSetupAction(
				Rollback::kSetupActionDesyncDigestV2, 0xFFu,
				std::span<const uint8_t>(wire.data(), wire.size()),
				0u, Rollback::WiiuNetAdapter::NowUs()));

			Rollback::DesyncDigestV2Summary rxDig{};
			bool received = false;
			for (int i = 0; i < 40 && !received; ++i)
			{
				a0.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				received = Rollback::GetLastWiiuNetRemoteDesyncDigest(rxDig);
				if (!received)
					std::this_thread::sleep_for(std::chrono::milliseconds(2)); // POLL-INTERVAL: loopback UDP drain
			}
			SEV0_CHECK(received && rxDig.valid && rxDig.frame == 0);
			SEV0_CHECK(Rollback::ComputeCrossplayDigestMismatchMask(p0Dig, rxDig) == 0x0Au);
			// Ensure kSetupActionDesyncDigestV2 was intercepted and did NOT pollute general m_rxSetupActions!
			std::vector<Rollback::ReceivedSetupAction> leftover;
			SEV0_CHECK(a0.DrainReceivedSetupActions(leftover) == 0u);
			a0.Shutdown();
			a1.Shutdown();
			REACHED("p0_5_live_loopback_desync_digest_mask_verified");
		}

		// 4. Backward-compatible StageSetupOnGameDesyncRestart(stageId, stageForm = 0u) (Locked Contract D).
		StageSetupOnGameDesyncRestart(43u);
		StageSetupOnGameDesyncRestart(43u, 1u);
		REACHED("p0_3_desync_restart_default_arg_verified");

		std::printf("[OK] TestV0318P01AndP05TelemetryHandoverAndDesyncDiag\n");
	}

	// =========================================================================
	// Test 12 [0.3.18 P0-3]: Post-S4CP / Post-S4SS / DesyncReplay Setup-Key
	// Barrier in WiiuNetAdapter perform_handshake (local_app_blob).
	// =========================================================================
	void TestV0318P03PostS4cpPostS4ssSetupKeyBarrier()
	{
		using namespace Smash4Online;

		auto makeSetup = [](uint8_t stageId, uint8_t stageForm, uint64_t seed) {
			MatchSetup s{};
			s.stageId = stageId;
			s.stageForm = stageForm;
			s.stockCount = 2u;
			s.timeMinutes = 6u;
			s.matchSeed = seed;
			s.players[0].active = true;
			s.players[0].fighterId = 4u; // Mario
			s.players[1].active = true;
			s.players[1].fighterId = 13u; // Fox
			return s;
		};

		const std::array<uint8_t, 32> man = { 0xB2u, 0xDAu, 0x71u, 0x40u };
		const EffectiveHandicapPolicy noHc{};
		const MatchSetup sBfNormal = makeSetup(1u, 0u, 0xABCD0001ULL);
		const MatchSetup sDl64Normal = makeSetup(48u, 0u, 0xABCD0001ULL);
		const MatchSetup sBfOmega = makeSetup(1u, 1u, 0xABCD0001ULL);

		const uint64_t keyBfNormal = ComputeMatchSetupKeyPure(sBfNormal, 0x03u, man, 1u, 10u, 0u, false, true, false, noHc);
		const uint64_t keyDl64Normal = ComputeMatchSetupKeyPure(sDl64Normal, 0x03u, man, 1u, 10u, 0u, false, true, false, noHc);
		const uint64_t keyBfOmega = ComputeMatchSetupKeyPure(sBfOmega, 0x03u, man, 1u, 10u, 0u, false, true, false, noHc);
		SEV0_CHECK(keyBfNormal != keyDl64Normal);
		SEV0_CHECK(keyBfNormal != keyBfOmega);

		// Verify S4SK envelope wraps an inner S4M2 Mii blob losslessly within 256 B limit!
		smash4_online::CustomMiiSyncRecord miiRec{};
		SEV0_CHECK(smash4_online::build_default_custom_mii_sync_record(0u, miiRec));
		std::vector<uint8_t> innerMii;
		SEV0_CHECK(smash4_online::encode_handshake_app_blob(nullptr, &miiRec, innerMii, false));
		std::vector<uint8_t> wrapped;
		SEV0_CHECK(Rollback::EncodeHandshakeSetupKeyBlob(
			keyBfNormal, 1u, 0u, sBfNormal.matchSeed, innerMii.data(), innerMii.size(), wrapped));
		SEV0_CHECK(wrapped.size() == Rollback::kHandshakeSetupKeyHeaderBytes + innerMii.size());
		SEV0_CHECK(wrapped.size() <= wiiunet::kMaxHandshakeAppBlobBytes);
		const uint8_t* unwrappedPtr = nullptr;
		size_t unwrappedLen = 0u;
		Rollback::UnwrapHandshakeSetupKeyBlob(wrapped.data(), wrapped.size(), unwrappedPtr, unwrappedLen);
		SEV0_CHECK(unwrappedLen == innerMii.size());
		smash4_online::DecodedHandshakeAppBlob decMii{};
		SEV0_CHECK(smash4_online::decode_handshake_app_blob(unwrappedPtr, unwrappedLen, decMii, false));
		SEV0_CHECK(decMii.has_custom_mii && decMii.custom_mii.mii_class == 0u);
		REACHED("p0_3_s4sk_mii_envelope_roundtrip");

		auto runHandshakePair = [](const std::vector<uint8_t>& blob0,
		                           const std::vector<uint8_t>& blob1,
		                           uint32_t sid,
		                           std::string& err0Out,
		                           std::string& err1Out) -> std::pair<bool, bool> {
			Rollback::WiiuNetAdapter a0;
			Rollback::WiiuNetAdapter a1;
			Rollback::WiiuNetConfig c0{};
			c0.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			c0.sessionId = sid;
			c0.localSlot = 0;
			c0.numPlayers = 2;
			c0.localDelay = 1;
			c0.maxRollback = 8;
			c0.gcMode = true;
			c0.enableEarlyInputs = false;
			c0.bindHost = "127.0.0.1";
			c0.handshakeTimeoutMs = 3000u;
			if (!blob0.empty())
				(void)c0.localAppBlob.assign(blob0.data(), blob0.size());

			Rollback::WiiuNetConfig c1 = c0;
			c1.localSlot = 1;
			c1.localAppBlob.clear();
			if (!blob1.empty())
				(void)c1.localAppBlob.assign(blob1.data(), blob1.size());

			if (!a0.OpenSocket(c0, err0Out) || !a1.OpenSocket(c1, err1Out))
				return { false, false };
			wiiunet::PeerEndpoint ep0{ 0, "127.0.0.1", a0.BoundPort() };
			wiiunet::PeerEndpoint ep1{ 1, "127.0.0.1", a1.BoundPort() };
			if (!a0.SetPeer(ep1, err0Out) || !a1.SetPeer(ep0, err1Out))
				return { false, false };

			bool ok0 = false;
			bool ok1 = false;
			std::thread t0([&]() { ok0 = a0.CompleteHandshake(err0Out, true); });
			std::thread t1([&]() { ok1 = a1.CompleteHandshake(err1Out, true); });
			t0.join();
			t1.join();
			a0.Shutdown();
			a1.Shutdown();
			return { ok0, ok1 };
		};

		std::vector<uint8_t> bBfNormal;
		std::vector<uint8_t> bDl64Normal;
		std::vector<uint8_t> bBfOmega;
		SEV0_CHECK(Rollback::EncodeHandshakeSetupKeyBlob(keyBfNormal, 1u, 0u, sBfNormal.matchSeed, nullptr, 0u, bBfNormal));
		SEV0_CHECK(Rollback::EncodeHandshakeSetupKeyBlob(keyDl64Normal, 48u, 0u, sDl64Normal.matchSeed, nullptr, 0u, bDl64Normal));
		SEV0_CHECK(Rollback::EncodeHandshakeSetupKeyBlob(keyBfOmega, 1u, 1u, sBfOmega.matchSeed, nullptr, 0u, bBfOmega));

		// Case 1: Matching setup key (with Mii on P0 and plain on P1) -> handshake PASSES!
		{
			std::string e0, e1;
			const auto [ok0, ok1] = runHandshakePair(wrapped, bBfNormal, 0x51000321u, e0, e1);
			SEV0_CHECK(ok0 && ok1);
			REACHED("p0_3_matching_setup_key_passes_handshake");
		}
		// Case 2: Mismatched stageId (BF=1 vs DL64=48, report-186/187) -> BOTH peers abort in handshake BEFORE Frame 0!
		{
			std::string e0, e1;
			const auto [ok0, ok1] = runHandshakePair(bBfNormal, bDl64Normal, 0x51000322u, e0, e1);
			SEV0_CHECK(!ok0 && !ok1);
			SEV0_CHECK(e0.find("mismatch") != std::string::npos);
			SEV0_CHECK(e1.find("mismatch") != std::string::npos);
			REACHED("p0_3_stage_id_mismatch_aborts_before_frame0");
		}
		// Case 3: Mismatched stageForm (Normal=0 vs Omega=1, report-188) -> BOTH peers abort in handshake BEFORE Frame 0!
		{
			std::string e0, e1;
			const auto [ok0, ok1] = runHandshakePair(bBfNormal, bBfOmega, 0x51000323u, e0, e1);
			SEV0_CHECK(!ok0 && !ok1);
			SEV0_CHECK(e0.find("form=0") != std::string::npos && e0.find("form=1") != std::string::npos);
			REACHED("p0_3_stage_form_mismatch_aborts_before_frame0");
		}
		// Case 4: Legacy peer without S4SK (empty blob / raw S4M2) -> backward-compatible handshake PASSES!
		{
			std::string e0, e1;
			const auto [ok0, ok1] = runHandshakePair(bBfNormal, innerMii, 0x51000324u, e0, e1);
			SEV0_CHECK(ok0 && ok1);
			REACHED("p0_3_legacy_peer_without_s4sk_compat");
		}

		std::printf("[OK] TestV0318P03PostS4cpPostS4ssSetupKeyBarrier\n");
	}

	// =========================================================================
	// Test 13 [Report #207 Symptom 2]: Pre-Frame-0 neutral delay kInput suppression,
	// true Frame-0 ready barrier (eliminating 10/10 frame=11 stall under dly=1/dly=2),
	// multi-game matchIndex isolation, legacy peer compat, and stale load-stall
	// kPing/kPong drain filter (eliminating 500-1500 ms match-start ping spikes).
	// =========================================================================
	void TestV0319Frame0ReadyBarrierAndStaleLoadPingFilter()
	{
		// 13a. Asymmetric BattleScene load with fixed dly=1 AND dly=2:
		//      Before fix: MeasurePreMatchRttAndJitterMs() leaked pre-seeded neutral
		//      delay kInput(0..delay-1), causing P0's frame0_barrier to pass in 0 ms
		//      and slam into frame=11 stall for the full opponent load duration.
		//      After fix: pre-Frame-0 kInput is suppressed, P0 genuinely waits in
		//      Frame-0 ready barrier until P1 reaches StepSession(0), and both peers
		//      then simulate 30 frames with ZERO stallWaits.
		for (int testDelay : { 1, 2 })
		{
			Rollback::WiiuNetAdapter a0;
			Rollback::WiiuNetAdapter a1;
			SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000400u + static_cast<uint32_t>(testDelay), testDelay, 10));

			// Run pre-match RTT probe (simulates ConnectPreMatch -> MeasurePreMatchRttAndJitterMs).
			float jit0 = 0.0f;
			float jit1 = 0.0f;
			std::thread p0([&]() { (void)a0.MeasurePreMatchRttAndJitterMs(120u, jit0); });
			std::thread p1([&]() { (void)a1.MeasurePreMatchRttAndJitterMs(120u, jit1); });
			p0.join();
			p1.join();

			// Pre-seeded neutral delay frames MUST have been suppressed before Frame 0!
			SEV0_CHECK(a0.PreFrame0InputSuppressedCount() > 0u);
			SEV0_CHECK(a1.PreFrame0InputSuppressedCount() > 0u);

			// Arm Frame-0 Ready Barrier on both peers (matching RollbackNet::StartSession).
			a0.ArmFrame0ReadyBarrier();
			a1.ArmFrame0ReadyBarrier();

			// P0 finishes BattleScene load immediately and enters StepSession(frame 0).
			// P1 stays in BattleScene load for 240 ms (pumping PollNetwork every 10 ms)
			// before entering StepSession(frame 0).
			bool step0Ok = true;
			bool step1Ok = true;
			std::atomic<bool> p0FinishedFrame0{ false };

			std::thread t0([&]() {
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				step0Ok = a0.StepSession(MakeButtonInput(0u), nowUs, nullptr, ops, true);
				p0FinishedFrame0.store(true, std::memory_order_release);
				for (int f = 1; f < 30 && step0Ok; ++f)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(4));
					step0Ok = a0.StepSession(MakeButtonInput(static_cast<uint16_t>(f & 1)),
						Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
				}
			});

			std::thread t1([&]() {
				const uint64_t loadStartUs = Rollback::WiiuNetAdapter::NowUs();
				while ((Rollback::WiiuNetAdapter::NowUs() - loadStartUs) < 240'000ull)
				{
					(void)a1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
					// While P1 is still loading (before StepSession(0)), P0 MUST stay parked in barrier!
					if ((Rollback::WiiuNetAdapter::NowUs() - loadStartUs) < 180'000ull)
						SEV0_CHECK(!p0FinishedFrame0.load(std::memory_order_acquire));
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				step1Ok = a1.StepSession(MakeButtonInput(0u), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
				for (int f = 1; f < 30 && step1Ok; ++f)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(4));
					step1Ok = a1.StepSession(MakeButtonInput(static_cast<uint16_t>((f + 1) & 1)),
						Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
				}
			});

			t0.join();
			t1.join();

			SEV0_CHECK(step0Ok && step1Ok);
			SEV0_CHECK(a0.Frame0BarrierCompleted());
			SEV0_CHECK(a1.Frame0BarrierCompleted());
			// P0 MUST have waited ~240 ms for P1 instead of blasting past Frame 0 in 0 ms!
			SEV0_CHECK(a0.Frame0BarrierWaitUs() >= 180'000ull);
			// Zero post-barrier rollback wall stalls (no frame=11 freeze)!
			SEV0_CHECK(a0.AdapterStats().stallWaits == 0u);
			SEV0_CHECK(a1.AdapterStats().stallWaits == 0u);

			// Multi-game set reset (Game 2): verify preserved transport re-arms cleanly and
			// stale Game 1 ready tokens cannot bypass Game 2's barrier!
			if (testDelay == 1)
			{
				SEV0_CHECK(a0.ResetForNextMatchPreserveTransport(2u, 0x2222ull, false));
				SEV0_CHECK(a1.ResetForNextMatchPreserveTransport(2u, 0x2222ull, false));
				a0.ArmFrame0ReadyBarrier();
				a1.ArmFrame0ReadyBarrier();
				bool g2Ok0 = false;
				bool g2Ok1 = false;
				std::thread gt0([&]() {
					std::vector<Rollback::WiiuNetAdvanceOp> ops;
					g2Ok0 = a0.StepSession(MakeButtonInput(0u), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
				});
				std::thread gt1([&]() {
					std::this_thread::sleep_for(std::chrono::milliseconds(140));
					std::vector<Rollback::WiiuNetAdvanceOp> ops;
					g2Ok1 = a1.StepSession(MakeButtonInput(0u), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
				});
				gt0.join();
				gt1.join();
				SEV0_CHECK(g2Ok0 && g2Ok1);
				SEV0_CHECK(a0.Frame0BarrierCompleted());
				SEV0_CHECK(a0.Frame0BarrierWaitUs() >= 100'000ull);
				REACHED("v0319_frame0_barrier_multigame_reset_isolated");
			}

			a0.Shutdown();
			a1.Shutdown();
		}
		REACHED("v0319_frame0_barrier_dly1_and_dly2_zero_frame11_stall");

		// 13b. Backward compatibility with legacy peer (never sends kSetupActionFrame0Ready):
		//      Peer 1 skips ArmFrame0ReadyBarrier() and immediately steps Frame 0 -> Frame 2,
		//      emitting live kInput past preMatchSeededMaxFrame so Peer 0 still exits cleanly!
		{
			Rollback::WiiuNetAdapter a0;
			Rollback::WiiuNetAdapter a1;
			SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000405u, 1, 10));
			a0.ArmFrame0ReadyBarrier();

			bool ok0 = false;
			bool ok1 = true;
			const uint64_t tStartUs = Rollback::WiiuNetAdapter::NowUs();
			std::thread t0([&]() {
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				ok0 = a0.StepSession(MakeButtonInput(0u), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
			});
			std::thread t1([&]() {
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				for (int f = 0; f < 4 && ok1; ++f)
				{
					ok1 = a1.StepSession(MakeButtonInput(0u), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, false);
					std::this_thread::sleep_for(std::chrono::milliseconds(16));
				}
			});
			t0.join();
			t1.join();
			const uint64_t elapsedUs = Rollback::WiiuNetAdapter::NowUs() - tStartUs;
			SEV0_CHECK(ok0 && ok1);
			SEV0_CHECK(a0.Frame0BarrierCompleted());
			SEV0_CHECK(elapsedUs < 1'500'000ull);
			a0.Shutdown();
			a1.Shutdown();
			REACHED("v0319_frame0_barrier_legacy_peer_compat");
		}

		// 13c. Stale load-stall kPing/kPong filter:
		//      Peer 0 goes silent for 350 ms (simulating BattleScene load / BaseSnapshot /
		//      RollbackCow::Init / shader sync stall) while Peer 1 actively polls and sends
		//      kPing probes into Peer 0's OS kernel UDP buffer. When Peer 0 wakes up and
		//      drains its socket (> 120 ms gap), stale queued kPing/kPong packets MUST be
		//      dropped so Peer 1's RTT never explodes to ~350 ms!
		{
			Rollback::WiiuNetAdapter a0;
			Rollback::WiiuNetAdapter a1;
			SEV0_CHECK(PairTwoLoopbackAdapters(a0, a1, 0x51000409u, 1, 10));

			// Establish baseline clean RTT (~0-15 ms on loopback).
			float j0 = 0.0f;
			float j1 = 0.0f;
			std::thread p0([&]() { (void)a0.MeasurePreMatchRttAndJitterMs(120u, j0); });
			std::thread p1([&]() { (void)a1.MeasurePreMatchRttAndJitterMs(120u, j1); });
			p0.join();
			p1.join();
			const float baseRtt1 = a1.SampleVerifiedPeerRttMs();
			SEV0_CHECK(baseRtt1 < 60.0f);

			// Peer 0 stalls locally for 350 ms while Peer 1 keeps polling & sending kPing every 20 ms!
			const uint64_t stallStartUs = Rollback::WiiuNetAdapter::NowUs();
			while ((Rollback::WiiuNetAdapter::NowUs() - stallStartUs) < 350'000ull)
			{
				(void)a1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
			}

			// Peer 0 resumes PollNetwork after 350 ms local stall -> must drop stale queued pings!
			(void)a0.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
			for (int i = 0; i < 6; ++i)
			{
				(void)a1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				(void)a0.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			const float afterStallRtt1 = a1.SampleVerifiedPeerRttMs();
			const float afterStallRtt0 = a0.SampleVerifiedPeerRttMs();
			SEV0_CHECK(a0.StalePingPongDroppedCount() > 0u);
			SEV0_CHECK(afterStallRtt1 < 80.0f);
			SEV0_CHECK(afterStallRtt0 < 80.0f);

			// Verify normal mid-match RTT probing continues working cleanly post-drain.
			// Use a 5 ms poll cadence so async loopback delivery (macOS XNU lo0 netisr)
			// completes ping->pong within a couple of ticks without coalescing past 80 ms.
			for (int i = 0; i < 60; ++i)
			{
				(void)a0.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				(void)a1.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			SEV0_CHECK(a1.SampleVerifiedPeerRttMs() < 80.0f);

			a0.Shutdown();
			a1.Shutdown();
			REACHED("v0319_stale_load_stall_ping_filtered");
		}

		// 13d. 3P Room FFA asymmetric BattleScene load (P0=0ms, P1=100ms, P2=240ms, dly=1):
		//      Verifies Frame-0 Ready Barrier scales cleanly to 3P/4P meshes so neither P0
		//      nor P1 breaks out until ALL remote peers enter StepSession(0).
		{
			Rollback::WiiuNetAdapter p[3];
			std::string errs[3];
			for (int s = 0; s < 3; ++s)
			{
				Rollback::WiiuNetConfig cfg{};
				cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				cfg.sessionId = 0x5100040Du;
				cfg.localSlot = s;
				cfg.numPlayers = 3;
				cfg.localDelay = 1;
				cfg.maxRollback = 10;
				cfg.gcMode = true;
				cfg.enableEarlyInputs = false;
				cfg.bindHost = "127.0.0.1";
				cfg.disconnectTimeoutUs = 4'000'000ull;
				SEV0_CHECK(p[s].OpenSocket(cfg, errs[s]));
			}
			for (int s = 0; s < 3; ++s)
			{
				for (int o = 0; o < 3; ++o)
				{
					if (o == s)
						continue;
					wiiunet::PeerEndpoint ep{ o, "127.0.0.1", p[o].BoundPort() };
					SEV0_CHECK(p[s].SetPeer(ep, errs[s]));
				}
			}
			bool hsOk[3] = { false, false, false };
			std::thread hsThreads[3];
			for (int s = 0; s < 3; ++s)
				hsThreads[s] = std::thread([&, s]() { hsOk[s] = p[s].CompleteHandshake(errs[s], true); });
			for (int s = 0; s < 3; ++s)
				hsThreads[s].join();
			SEV0_CHECK(hsOk[0] && hsOk[1] && hsOk[2]);

			for (int s = 0; s < 3; ++s)
				p[s].ArmFrame0ReadyBarrier();

			const uint64_t loadDelayMs[3] = { 0ull, 100ull, 240ull };
			bool runOk[3] = { true, true, true };
			std::thread runThreads[3];
			for (int s = 0; s < 3; ++s)
			{
				runThreads[s] = std::thread([&, s]() {
					const uint64_t startUs = Rollback::WiiuNetAdapter::NowUs();
					while ((Rollback::WiiuNetAdapter::NowUs() - startUs) < (loadDelayMs[s] * 1000ull))
					{
						(void)p[s].PollNetwork(Rollback::WiiuNetAdapter::NowUs());
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
					}
					std::vector<Rollback::WiiuNetAdvanceOp> ops;
					runOk[s] = p[s].StepSession(MakeButtonInput(0u), Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
					for (int f = 1; f < 20 && runOk[s]; ++f)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						runOk[s] = p[s].StepSession(MakeButtonInput(static_cast<uint16_t>((f + s) & 1)),
							Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, true);
					}
				});
			}
			for (int s = 0; s < 3; ++s)
				runThreads[s].join();

			SEV0_CHECK(runOk[0] && runOk[1] && runOk[2]);
			SEV0_CHECK(p[0].Frame0BarrierCompleted() && p[1].Frame0BarrierCompleted() && p[2].Frame0BarrierCompleted());
			SEV0_CHECK(p[0].Frame0BarrierWaitUs() >= 180'000ull);
			SEV0_CHECK(p[1].Frame0BarrierWaitUs() >= 90'000ull);
			SEV0_CHECK(p[0].AdapterStats().stallWaits == 0u);
			SEV0_CHECK(p[1].AdapterStats().stallWaits == 0u);
			SEV0_CHECK(p[2].AdapterStats().stallWaits == 0u);
			for (int s = 0; s < 3; ++s)
				p[s].Shutdown();
			REACHED("v0319_frame0_barrier_3p_room_ffa_verified");
		}

		std::printf("[OK] TestV0319Frame0ReadyBarrierAndStaleLoadPingFilter\n");
	}

	// =========================================================================
	// Test 14 [0.3.19 P0]: Frame-0 CancelModule (+0x12..+0x13) ExpHeap tail
	// padding fix, granular 8-sub-field fighter diff attribution, and 4P Room
	// per-peer_slot CrossplayDigestV2 ('D','3') loopback routing.
	// =========================================================================
	void TestV0319Frame0CancelModulePaddingAnd4PSubFieldAttribution()
	{
		using namespace wiiunet::smash4;

		struct FakeGuestMem
		{
			std::map<uint32_t, uint8_t> bytes;
			void writeU8(uint32_t addr, uint8_t v) { bytes[addr] = v; }
			void writeBE16(uint32_t addr, uint16_t v)
			{
				bytes[addr + 0u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
				bytes[addr + 1u] = static_cast<uint8_t>(v & 0xFFu);
			}
			void writeBE32(uint32_t addr, uint32_t v)
			{
				bytes[addr + 0u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
				bytes[addr + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
				bytes[addr + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
				bytes[addr + 3u] = static_cast<uint8_t>(v & 0xFFu);
			}
			void writeF32(uint32_t addr, float fv)
			{
				uint32_t bits = 0u;
				std::memcpy(&bits, &fv, sizeof(bits));
				writeBE32(addr, bits);
			}
			bool read(uint32_t addr, size_t len, uint8_t* dst) const noexcept
			{
				for (size_t i = 0u; i < len; ++i)
				{
					const auto it = bytes.find(addr + static_cast<uint32_t>(i));
					dst[i] = (it != bytes.end()) ? it->second : 0u;
				}
				return true;
			}
		};

		auto buildFourPlayerMem = [&](uint16_t pad0, uint16_t pad1, uint16_t pad2, uint16_t pad3,
		                              uint32_t heapDelta) {
			FakeGuestMem mem;
			// Master PRNG Slot 0 + Slot 2 + metadata + MatchFrameCounter + MatchResult[0..7] + NoContest
			for (uint32_t i = 0u; i < 4u; ++i)
			{
				mem.writeBE32(kMasterRngAddr + i * 4u, 0x7B4FD997u + i * 0x11111111u);
				mem.writeBE32(kMasterRngAddr + 0x20u + i * 4u, 0x22223333u + i * 0x01010101u);
			}
			mem.writeU8(kMasterRngAddr + 0x40u, 1u);
			mem.writeBE32(kMasterRngAddr + 0x44u, 0u);
			mem.writeBE32(kMatchFrameCounterAddr, 17u);
			for (uint32_t i = 0u; i < 8u; ++i)
			{
				const uint32_t pb = kMatchResultPortsBase + i * kMatchResultPortStride;
				mem.writeU8(pb + kMatchResultStatusOff, i < 4u ? 1u : 0u);
				mem.writeU8(pb + kMatchResultStocksOff, i < 4u ? 3u : 0u);
			}
			mem.writeU8(kMatchResultNoContestAddr, 0u);

			const uint32_t fmPtr = 0x18000000u + heapDelta;
			mem.writeBE32(kFighterManagerPtrAddr, fmPtr);
			mem.writeBE32(fmPtr + kFmSlotCountOff, 4u);

			const std::array<uint16_t, 4> pads = { pad0, pad1, pad2, pad3 };
			for (uint32_t s = 0u; s < 4u; ++s)
			{
				const uint32_t base = 0x19000000u + heapDelta + s * 0x10000u;
				const uint32_t entryPtr = base + 0x0000u;
				const uint32_t ctrlPtr = base + 0x2000u;
				const uint32_t fighterPtr = base + 0x3000u;
				const uint32_t accPtr = base + 0x4000u;
				const uint32_t posturePtr = base + 0x5000u;
				const uint32_t statusPtr = base + 0x6000u;
				const uint32_t kineticPtr = base + 0x7000u;
				const uint32_t groundPtr = base + 0x8000u;
				const uint32_t motionPtr = base + 0x9000u;
				const uint32_t cancelPtr = base + 0xA000u;

				mem.writeBE32(fmPtr + kFmEntriesOff + s * 4u, entryPtr);
				mem.writeU8(entryPtr + kEntryStateOff, 6u);
				mem.writeF32(entryPtr + kEntryDamageOff, 0.0f);
				mem.writeBE32(entryPtr + kEntryCtrlPtrOff, ctrlPtr);
				mem.writeBE32(entryPtr + kEntryFighterPtrOff, fighterPtr);
				mem.writeBE32(fighterPtr + kFighterAccessorOff, accPtr);

				// Ctrl (+0x08..+0x13)
				mem.writeBE32(ctrlPtr + kCtrlButtonsOff, 0u);
				mem.writeF32(ctrlPtr + kCtrlButtonsOff + 4u, 0.0f);
				mem.writeF32(ctrlPtr + kCtrlButtonsOff + 8u, 0.0f);

				// Module pointers on accessor
				mem.writeBE32(accPtr + kAccPostureOff, posturePtr);
				mem.writeBE32(accPtr + kAccStatusOff, statusPtr);
				mem.writeBE32(accPtr + kAccKineticOff, kineticPtr);
				mem.writeBE32(accPtr + kAccGroundOff, groundPtr);
				mem.writeBE32(accPtr + kAccMotionOff, motionPtr);
				mem.writeBE32(accPtr + kAccCancelOff, cancelPtr);

				// Posture (+0x10..+0x23, +0x60)
				const float sx = (s < 2u ? 1.0f : -1.0f) * (20.0f + 20.0f * static_cast<float>(s));
				mem.writeF32(posturePtr + 0x10u, sx);
				mem.writeF32(posturePtr + 0x14u, 24.24f);
				mem.writeF32(posturePtr + 0x18u, 0.0f);
				mem.writeF32(posturePtr + 0x1Cu, sx);
				mem.writeF32(posturePtr + 0x20u, 24.24f);
				mem.writeF32(posturePtr + 0x60u, s < 2u ? -1.0f : 1.0f);

				// Status (+0x3C/+0x44 raw heap ptrs differ across peers; +0x40 count & +0x48..+0x4F kind match)
				mem.writeBE32(statusPtr + 0x3Cu, 0x20000000u + heapDelta + s * 0x100u);
				mem.writeBE32(statusPtr + 0x40u, 0x000001E0u + s);
				mem.writeBE32(statusPtr + 0x44u, 0x21000000u + heapDelta + s * 0x100u);
				mem.writeBE32(statusPtr + 0x48u, 0x000001DFu);
				mem.writeBE32(statusPtr + 0x4Cu, 0xFFFFFFFFu);

				// Kinetic (+0x10..+0x1B)
				mem.writeF32(kineticPtr + 0x10u, 0.0f);
				mem.writeF32(kineticPtr + 0x14u, 0.0f);
				mem.writeF32(kineticPtr + 0x18u, 0.0f);

				// Ground (+0x80..+0x87)
				mem.writeF32(groundPtr + 0x80u, sx);
				mem.writeF32(groundPtr + 0x84u, 24.24f);

				// Motion (+0x38..+0x43, +0x58)
				mem.writeBE32(motionPtr + 0x38u, 0x000001B1u + (s & 1u));
				mem.writeF32(motionPtr + 0x3Cu, 0.0f);
				mem.writeF32(motionPtr + 0x40u, 1.0f);
				mem.writeF32(motionPtr + 0x58u, 0.0f);

				// CancelModule (+0x0C int32=-1, +0x10 u8=0, +0x11 u8=0, +0x12..+0x13 UNINIT ExpHeap tail pad!)
				mem.writeBE32(cancelPtr + 0x0Cu, 0xFFFFFFFFu);
				mem.writeU8(cancelPtr + 0x10u, 0u);
				mem.writeU8(cancelPtr + 0x11u, 0u);
				mem.writeBE16(cancelPtr + 0x12u, pads[s]);
			}
			return mem;
		};

		auto evalDigest = [](const FakeGuestMem& mem) {
			return compute_crossplay_digest_v2(
				[&mem](uint32_t va, size_t len, uint8_t* dst) noexcept -> bool {
					return mem.read(va, len, dst);
				},
				0ull);
		};

		// 1. RED-before-fix / GREEN-after-fix: live-observed CancelModule +0x12..+0x13 ExpHeap garbage
		//    (0x94cd, 0xf130, 0xdc0f from reports #202/#208) MUST produce bit-identical CrossplayDigestV2!
		const FakeGuestMem memClean = buildFourPlayerMem(0x0000u, 0x0000u, 0x0000u, 0x0000u, 0u);
		const FakeGuestMem memDirtyPad = buildFourPlayerMem(0xDC0Fu, 0x94CDu, 0xF130u, 0xBEEFu, 0x00123400u);
		const CrossplayDigestV2 dClean = evalDigest(memClean);
		const CrossplayDigestV2 dDirtyPad = evalDigest(memDirtyPad);
		SEV0_CHECK(dClean == dDirtyPad);
		SEV0_CHECK(dClean.combined_xxh64 == dDirtyPad.combined_xxh64);
		SEV0_CHECK(dClean.gameplay_crc() == dDirtyPad.gameplay_crc());
		SEV0_CHECK(diff_crossplay_digests(dClean, dDirtyPad).identical);
		for (uint8_t s = 0u; s < 4u; ++s)
			SEV0_CHECK(diff_fighter_subfields(dClean, dDirtyPad, s) == 0u);
		REACHED("v0319_cancel_module_tail_padding_immune");

		// 2. Semantic CancelModule fields (+0x0C..+0x11) MUST still trigger mismatch + cancel sub-field bit!
		{
			FakeGuestMem memCancelSemantic = memClean;
			memCancelSemantic.writeU8(0x1900A000u + 0x10u, 1u); // slot 0 m_enable_cancel = 1
			const CrossplayDigestV2 dSem = evalDigest(memCancelSemantic);
			SEV0_CHECK(dSem.combined_xxh64 != dClean.combined_xxh64);
			SEV0_CHECK(dSem.fighters_crc[0] != dClean.fighters_crc[0]);
			SEV0_CHECK(dSem.fighters_crc[1] == dClean.fighters_crc[1]);
			SEV0_CHECK(diff_fighter_subfields(dClean, dSem, 0u) == static_cast<uint8_t>(1u << kFighterSubFieldCancel));
			SEV0_CHECK(Rollback::FormatFighterSubFieldMismatchFlags(diff_fighter_subfields(dClean, dSem, 0u)) == "can");

			FakeGuestMem memCancelDisabled = memClean;
			memCancelDisabled.writeU8(0x1901A000u + 0x11u, 1u); // slot 1 m_is_cancel_disabled = 1
			const CrossplayDigestV2 dDis = evalDigest(memCancelDisabled);
			SEV0_CHECK(dDis.fighters_crc[1] != dClean.fighters_crc[1]);
			SEV0_CHECK(diff_fighter_subfields(dClean, dDis, 1u) == static_cast<uint8_t>(1u << kFighterSubFieldCancel));
		}

		// 3. Exhaustive 8-sub-field attribution test (dmg/ctrl/pos/stat/kin/gnd/mot/can) + 'D','3' & 'D','2' wire!
		struct SubFieldProbe
		{
			uint8_t bitIdx;
			uint32_t addrInSlot0;
			uint8_t xorByte;
			const char* shortName;
			const char* jsonName;
		};
		static constexpr SubFieldProbe kProbes[8] = {
			{ kFighterSubFieldDamage,  0x19000000u + kEntryDamageOff, 0x42u, "dmg",  "damage" },
			{ kFighterSubFieldCtrl,    0x19002000u + kCtrlButtonsOff, 0x01u, "ctrl", "ctrl" },
			{ kFighterSubFieldPosture, 0x19005000u + 0x1Cu,           0x80u, "pos",  "posture" },
			{ kFighterSubFieldStatus,  0x19006000u + 0x48u,           0x01u, "stat", "status" },
			{ kFighterSubFieldKinetic, 0x19007000u + 0x10u,           0x3Fu, "kin",  "kinetic" },
			{ kFighterSubFieldGround,  0x19008000u + 0x80u,           0x80u, "gnd",  "ground" },
			{ kFighterSubFieldMotion,  0x19009000u + 0x3Cu,           0x40u, "mot",  "motion" },
			{ kFighterSubFieldCancel,  0x1900A000u + 0x0Fu,           0x01u, "can",  "cancel" },
		};
		for (const auto& pr : kProbes)
		{
			FakeGuestMem mod = memClean;
			mod.bytes[pr.addrInSlot0] ^= pr.xorByte;
			const CrossplayDigestV2 dMod = evalDigest(mod);
			SEV0_CHECK(dMod.fighters_crc[0] != dClean.fighters_crc[0]);
			SEV0_CHECK(dMod.fighters_crc[1] == dClean.fighters_crc[1]);
			const uint8_t subMask = diff_fighter_subfields(dClean, dMod, 0u);
			SEV0_CHECK(subMask == static_cast<uint8_t>(1u << pr.bitIdx));
			SEV0_CHECK(Rollback::FormatFighterSubFieldMismatchFlags(subMask) == pr.shortName);
			const auto jflags = ForGloryOnline::DesyncReport::DecodeFighterSubFieldMismatchFlags(subMask);
			SEV0_CHECK(jflags.size() == 1u && jflags[0] == pr.jsonName);
		}
		REACHED("v0319_all_8_fighter_subfields_attributed");

		// Verify 'D','3' (175B <= 256B) round-trip + 'D','2' (22B) backward-compatible decode!
		static_assert(Rollback::kDesyncDigestV3WireBytes <= wiiunet::kMaxGameSetupActionPayloadBytes);
		auto toSummary = [](int32_t frame, const CrossplayDigestV2& xv2) {
			Rollback::DesyncDigestV2Summary s{};
			s.frame = frame;
			s.rngCrc = xv2.rng_crc;
			s.globalCrc = xv2.global_crc;
			s.fighterCrcs = xv2.fighters_crc;
			s.f0Crc = xv2.fighters_crc[0];
			s.f1Crc = xv2.fighters_crc[1];
			s.fighterSubCrc16 = xv2.fighter_sub_crc16;
			s.slotCount = xv2.slot_count;
			s.hasExtendedSlots = true;
			s.hasSubFields = true;
			s.valid = true;
			return s;
		};
		{
			const auto sumClean = toSummary(0, dClean);
			std::array<uint8_t, Rollback::kDesyncDigestV3WireBytes> wire3{};
			SEV0_CHECK(Rollback::EncodeDesyncDigestV3Wire(sumClean, wire3));
			Rollback::DesyncDigestV2Summary dec3{};
			SEV0_CHECK(Rollback::DecodeDesyncDigestV2Wire(wire3.data(), wire3.size(), dec3));
			SEV0_CHECK(dec3.valid && dec3.hasExtendedSlots && dec3.hasSubFields && dec3.slotCount == 4u);
			SEV0_CHECK(dec3.fighterCrcs == sumClean.fighterCrcs);
			SEV0_CHECK(dec3.fighterSubCrc16 == sumClean.fighterSubCrc16);

			std::array<uint8_t, Rollback::kDesyncDigestV2WireBytes> wire2{};
			SEV0_CHECK(Rollback::EncodeDesyncDigestV2Wire(sumClean, wire2));
			Rollback::DesyncDigestV2Summary dec2{};
			SEV0_CHECK(Rollback::DecodeDesyncDigestV2Wire(wire2.data(), wire2.size(), dec2));
			SEV0_CHECK(dec2.valid && !dec2.hasExtendedSlots && !dec2.hasSubFields);
			SEV0_CHECK(dec2.f0Crc == sumClean.f0Crc && dec2.f1Crc == sumClean.f1Crc);
		}
		REACHED("v0319_digest_v3_and_v2_wire_roundtrip");

		// 4. Live 4-peer loopback YATCBD M01 repro (#206/#210):
		//    P1/P2/P3 agree; P0 diverges ONLY in f2 (motion) and f3 (posture)!
		//    Matching peers P1 and P3 broadcast their 'D','3' digests to 0xFF FIRST;
		//    P2 MUST ignore matching P1/P3 broadcasts, latch P0 (peer_slot=0), and report
		//    mask = 0x30 (f2=1, f3=1) + sub=[f2:mot f3:pos] (NEVER mask=0x0!).
		{
			FakeGuestMem memP0 = memClean;
			memP0.writeF32(0x19029000u + 0x3Cu, 4.0f);   // slot 2 motion frame diverges
			memP0.writeF32(0x19035000u + 0x1Cu, -99.0f); // slot 3 posture pos_x diverges
			const CrossplayDigestV2 dP0 = evalDigest(memP0);
			const auto sumCommon = toSummary(0, dClean);
			const auto sumP0 = toSummary(0, dP0);

			std::array<Rollback::WiiuNetAdapter, 4> peers;
			std::array<uint16_t, 4> ports{};
			for (int s = 0; s < 4; ++s)
			{
				Rollback::WiiuNetConfig cfg{};
				cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				cfg.sessionId = 0x51000319u;
				cfg.localSlot = s;
				cfg.numPlayers = 4;
				cfg.localDelay = 1;
				cfg.maxRollback = 4;
				cfg.gcMode = true;
				cfg.enableEarlyInputs = false;
				cfg.bindHost = "127.0.0.1";
				cfg.disconnectTimeoutUs = 5'000'000ull;
				std::string err;
				SEV0_CHECK(peers[s].OpenSocket(cfg, err));
				ports[s] = peers[s].BoundPort();
			}
			for (int s = 0; s < 4; ++s)
			{
				for (int o = 0; o < 4; ++o)
				{
					if (o == s) continue;
					wiiunet::PeerEndpoint ep{ o, "127.0.0.1", ports[o] };
					std::string err;
					SEV0_CHECK(peers[s].SetPeer(ep, err));
				}
			}
			std::array<bool, 4> hsOk{};
			std::array<std::thread, 4> hsThreads;
			for (int s = 0; s < 4; ++s)
			{
				hsThreads[s] = std::thread([&, s]() {
					std::string err;
					hsOk[s] = peers[s].CompleteHandshake(err);
				});
			}
			for (auto& t : hsThreads) t.join();
			SEV0_CHECK(hsOk[0] && hsOk[1] && hsOk[2] && hsOk[3]);

			// Advance frame 0 on all 4 peers and submit checksums: P1/P2/P3 identical, P0 divergent!
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			for (int f = 0; f < 2; ++f)
			{
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				for (int s = 0; s < 4; ++s)
					(void)peers[s].StepSession(MakeButtonInput(0u), nowUs, nullptr, ops, false);
				std::this_thread::sleep_for(std::chrono::milliseconds(2)); // POLL-INTERVAL: loopback UDP drain
				for (int s = 0; s < 4; ++s)
					peers[s].PollNetwork(Rollback::WiiuNetAdapter::NowUs());
			}
			const uint64_t csNow = Rollback::WiiuNetAdapter::NowUs();
			peers[0].SubmitFrameChecksum(0, dP0.combined_xxh64, dP0.gameplay_crc(), csNow);
			for (int s = 1; s < 4; ++s)
				peers[s].SubmitFrameChecksum(0, dClean.combined_xxh64, dClean.gameplay_crc(), csNow);

			bool p2Detected = false;
			for (int i = 0; i < 60 && !p2Detected; ++i)
			{
				for (int s = 0; s < 4; ++s)
					peers[s].PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				p2Detected = peers[2].Desync().detected;
				if (!p2Detected)
					std::this_thread::sleep_for(std::chrono::milliseconds(2)); // POLL-INTERVAL: loopback UDP drain
			}
			SEV0_CHECK(p2Detected);
			SEV0_CHECK(peers[2].Desync().frame == 0 && peers[2].Desync().peer_slot == 0);

			// Reset process-wide diagnostic store and latch strictly from P2's AdapterStats()!
			Rollback::ResetLastWiiuNetDesyncDiagnostics();
			const auto p2Stats = peers[2].AdapterStats();
			SEV0_CHECK(p2Stats.desyncsDetected == 1u);
			int32_t latchedFrame = -1;
			int32_t latchedPeer = -1;
			SEV0_CHECK(Rollback::GetLastWiiuNetDesyncFrame(latchedFrame) && latchedFrame == 0);
			SEV0_CHECK(Rollback::GetLastWiiuNetDesyncPeerSlot(latchedPeer) && latchedPeer == 0);

			// Matching peers P1 and P3 broadcast their 'D','3' digests to 0xFF BEFORE P0!
			std::array<uint8_t, Rollback::kDesyncDigestV3WireBytes> wireCommon{};
			SEV0_CHECK(Rollback::EncodeDesyncDigestV3Wire(sumCommon, wireCommon));
			SEV0_CHECK(peers[1].SendGameSetupAction(
				Rollback::kSetupActionDesyncDigestV2, 0xFFu,
				std::span<const uint8_t>(wireCommon.data(), wireCommon.size()),
				0u, Rollback::WiiuNetAdapter::NowUs()));
			SEV0_CHECK(peers[3].SendGameSetupAction(
				Rollback::kSetupActionDesyncDigestV2, 0xFFu,
				std::span<const uint8_t>(wireCommon.data(), wireCommon.size()),
				0u, Rollback::WiiuNetAdapter::NowUs()));

			Rollback::DesyncDigestV2Summary rxP3{};
			bool gotP3 = false;
			for (int i = 0; i < 40 && !gotP3; ++i)
			{
				peers[2].PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				gotP3 = Rollback::GetLastWiiuNetRemoteDesyncDigestForPeer(3, rxP3);
				if (!gotP3)
					std::this_thread::sleep_for(std::chrono::milliseconds(2)); // POLL-INTERVAL: loopback UDP drain
			}
			SEV0_CHECK(gotP3 && rxP3.peerSlot == 3);
			// CRITICAL INVARIANT: Matching P1/P3 broadcasts MUST NOT satisfy GetLastWiiuNetRemoteDesyncDigest
			// or mask divergent peer 0 with mask=0x0!
			Rollback::DesyncDigestV2Summary rxBeforeP0{};
			SEV0_CHECK(!Rollback::GetLastWiiuNetRemoteDesyncDigest(rxBeforeP0));
			SEV0_CHECK(!Rollback::GetLastWiiuNetRemoteDesyncDigestForPeer(0, rxBeforeP0));

			// Now divergent P0 broadcasts its 'D','3' digest to 0xFF!
			std::array<uint8_t, Rollback::kDesyncDigestV3WireBytes> wireP0{};
			SEV0_CHECK(Rollback::EncodeDesyncDigestV3Wire(sumP0, wireP0));
			SEV0_CHECK(peers[0].SendGameSetupAction(
				Rollback::kSetupActionDesyncDigestV2, 0xFFu,
				std::span<const uint8_t>(wireP0.data(), wireP0.size()),
				0u, Rollback::WiiuNetAdapter::NowUs()));

			Rollback::DesyncDigestV2Summary rxP0{};
			bool gotP0 = false;
			for (int i = 0; i < 40 && !gotP0; ++i)
			{
				peers[2].PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				gotP0 = Rollback::GetLastWiiuNetRemoteDesyncDigest(rxP0);
				if (!gotP0)
					std::this_thread::sleep_for(std::chrono::milliseconds(2)); // POLL-INTERVAL: loopback UDP drain
			}
			SEV0_CHECK(gotP0 && rxP0.valid && rxP0.peerSlot == 0 && rxP0.frame == 0);
			const uint32_t mask4p = Rollback::ComputeCrossplayDigestMismatchMask(sumCommon, rxP0);
			SEV0_CHECK(mask4p == ((1u << 4u) | (1u << 5u))); // f2=1 (bit4), f3=1 (bit5), f0=0, f1=0!
			SEV0_CHECK(Rollback::ComputeFighterSubFieldMismatchMask(sumCommon, rxP0, 0u) == 0u);
			SEV0_CHECK(Rollback::ComputeFighterSubFieldMismatchMask(sumCommon, rxP0, 1u) == 0u);
			const uint8_t sm2 = Rollback::ComputeFighterSubFieldMismatchMask(sumCommon, rxP0, 2u);
			const uint8_t sm3 = Rollback::ComputeFighterSubFieldMismatchMask(sumCommon, rxP0, 3u);
			SEV0_CHECK(sm2 == static_cast<uint8_t>(1u << kFighterSubFieldMotion));
			SEV0_CHECK(sm3 == static_cast<uint8_t>(1u << kFighterSubFieldPosture));
			SEV0_CHECK(Rollback::FormatFighterSubFieldMismatchFlags(sm2) == "mot");
			SEV0_CHECK(Rollback::FormatFighterSubFieldMismatchFlags(sm3) == "pos");

			// Verify DesyncReportWriter JSON includes remote fighter2Crc/fighter3Crc + fighterSubFieldDiffs < 64 KiB!
			ForGloryOnline::DesyncReport::DesyncReportPayload rp{};
			rp.matchId = "yatcbd_m01_repro";
			rp.mode = "room_teams";
			rp.desyncFrame = 0;
			rp.hasDigestMismatchMask = true;
			rp.digestMismatchMask = mask4p;
			rp.localDigest.available = true;
			rp.localDigest.frame = 0;
			rp.localDigest.hasSubDigests = true;
			rp.localDigest.hasExtendedSlots = true;
			rp.localDigest.fighterCrcs = sumCommon.fighterCrcs;
			rp.localDigest.slotCount = 4u;
			rp.remoteDigest.available = true;
			rp.remoteDigest.frame = 0;
			rp.remoteDigest.peerSlot = 0;
			rp.remoteDigest.hasSubDigests = true;
			rp.remoteDigest.hasExtendedSlots = true;
			rp.remoteDigest.fighterCrcs = rxP0.fighterCrcs;
			rp.remoteDigest.slotCount = 4u;
			rp.fighterSubFieldDiffs.push_back({ 2, sm2 });
			rp.fighterSubFieldDiffs.push_back({ 3, sm3 });
			const std::string json = ForGloryOnline::DesyncReport::SerializeDesyncReportJson(rp);
			SEV0_CHECK(json.size() < ForGloryOnline::DesyncReport::kMaxReportBytes);
			SEV0_CHECK(json.find("\"fighter2Crc\"") != std::string::npos);
			SEV0_CHECK(json.find("\"fighter3Crc\"") != std::string::npos);
			SEV0_CHECK(json.find("\"fighterSubFieldDiffs\"") != std::string::npos);
			SEV0_CHECK(json.find("\"motion\"") != std::string::npos);
			SEV0_CHECK(json.find("\"posture\"") != std::string::npos);

			for (int s = 0; s < 4; ++s) peers[s].Shutdown();
			REACHED("v0319_4p_peer_slot_attribution_no_mask0_clobber");
		}

		std::printf("[OK] TestV0319Frame0CancelModulePaddingAnd4PSubFieldAttribution\n");
	}

	// =========================================================================
	// Test [0.3.23]: BattleScene::state 0x69 (MiiHudBust) Core-1 async race ->
	// f0:motion Frame-30 desync root-cause fix (Test 4A & 4P Mii matches).
	// Red-before-fix: legacy raw-12 UnpausedArm & unpaused-checked StageManager
	// gate drift BattleScene state phase, real StageManager ticks, and residual
	// Mii MotionModule (0x25A/0x256/0x260) cursors when Core-1 bust capture
	// takes K_p1 != K_p2 frames across peers (or arms mid-MiiHudBust when K>=12).
	// Green-after-fix: state 0x6A (0x02FF27A4) sync barrier + StageManager+0xD0
	// pause guard + pre-6A stage cap + Mii MotionModule canonicalization produce
	// bit-identical post-6A BattleScene phase, real stage ticks (12), and
	// CrossplayDigestV2 f0:motion CRC-32 across 0-Mii, 1-Mii, and 4P/8P Mii runs.
	// =========================================================================
	void TestV0323MiiHudBustPostState6AFrame0Sync()
	{
		using namespace Smash4Online;

		auto makeMotionBuf = [](uint32_t motionKind, float frame, float prevFrame, float savedFrame,
		                        float rate, float subFrame, float prevSubFrame, float endFrame, uint8_t loopFlag) {
			std::array<uint8_t, 0x60u> buf{};
			auto putBe32 = [&](size_t off, uint32_t v) {
				buf[off + 0u] = static_cast<uint8_t>((v >> 24) & 0xFFu);
				buf[off + 1u] = static_cast<uint8_t>((v >> 16) & 0xFFu);
				buf[off + 2u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
				buf[off + 3u] = static_cast<uint8_t>(v & 0xFFu);
			};
			auto putF32 = [&](size_t off, float f) {
				uint32_t bits = 0u;
				std::memcpy(&bits, &f, 4u);
				putBe32(off, bits);
			};
			putBe32(0x38u, motionKind);
			putF32(0x3Cu, frame);
			putF32(0x40u, prevFrame);
			putF32(0x44u, savedFrame);
			putF32(0x48u, rate);
			putF32(0x4Cu, subFrame);
			putF32(0x50u, prevSubFrame);
			putF32(0x58u, endFrame);
			buf[0x5Cu] = loopFlag;
			return buf;
		};

		auto computeMotionSubCrc = [](const std::array<uint8_t, 0x60u>& mot) -> uint32_t {
			uint32_t c = 0u;
			c = wiiunet::smash4::crc_append_span(c, 0x25u, true, mot.data() + 0x38u, 12u);
			c = wiiunet::smash4::crc_append_span(c, 0x26u, true, mot.data() + 0x58u, 4u);
			return c;
		};

		struct SimPeerResult
		{
			bool armed = false;
			bool armedMidMiiHudBust = false;
			uint32_t armFrame = 0u;
			uint32_t armRawUnpausedTicks = 0u;
			uint32_t armPost6ATicks = 0u;
			int32_t battleScenePost6AFramesAtArm = -1;
			uint32_t realStageTicksExecuted = 0u;
			uint32_t stageTicksBefore6A = 0u;
			uint32_t stageTicksFrom6A = 0u;
			uint32_t suppressedStageCalls = 0u;
			uint32_t miiMotionSubCrcAtArm = 0u;
			uint32_t f0MotionSubCrcAtFrame30 = 0u;
		};

		// Exact model of retail USA v304 BattleScene::updateFrame (0x02FF4B18):
		//   Frame 1: state 0x68 (MeleePause transitions 0x02FC5D08->0x02FC5D54, BattleApp runs stageTick 1)
		//   Frames 2..(1 + state69Frames): state 0x69 (MiiHudBust; State2 pauses StageManager+0xD0=1
		//     on frames 3..(1 + state69Frames) for Mii matches and ticks f0 MotionModule 0x25A)
		//   Frame (2 + state69Frames): state 0x6A (0x02FF27A4 -> postMiiHudBustReached=true BEFORE BattleApp)
		//   Subsequent frames: states 0x6B..0x72 (deterministic Core-0 intro; f0 Entry 0x1E0 starts
		//     at post6AFrame == 20, running through simFrame = 30 just like Test 4A / report-298).
		auto runPreFrame0Sim = [&](uint32_t state69Frames, bool hasMii,
		                           bool useState6AGate, bool useMotionCanon) -> SimPeerResult {
			SimPeerResult res{};
			PreFrame0LaunchSyncState sync{};
			sync.hasPostMiiHudBustHook.store(useState6AGate, std::memory_order_relaxed);
			sync.ResetForLaunch();
			uint32_t rawUnpaused = 0u;
			uint32_t post6AUnpaused = 0u;
			uint32_t stageCounter = 0u;
			bool pendingEngage = false;

			auto miiMotion = makeMotionBuf(
				hasMii ? 0x25Au : 0xFFFFFFFFu,
				0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 60.0f, hasMii ? 1u : 0u);
			float miiFrame = 0.0f;

			const uint32_t state6AFrame = 2u + state69Frames;
			for (uint32_t frame = 1u; frame <= 80u && !pendingEngage; ++frame)
			{
				// 1. MeleePause::State_Unpaused runs starting at Frame 2 (after 0x02FC5D08 on Frame 1).
				if (frame >= 2u)
				{
					if (useState6AGate)
					{
						const auto dec = EvaluatePreFrame0UnpausedArmGate(
							/*isNetOrReplay=*/true,
							/*isTestWarmup=*/false,
							pendingEngage,
							sync.hasPostMiiHudBustHook.load(std::memory_order_relaxed),
							sync.postMiiHudBustReached.load(std::memory_order_relaxed),
							/*hasStageUpdateMainHook=*/true,
							stageCounter,
							/*testWarmupTargetTicks=*/300u,
							rawUnpaused,
							post6AUnpaused);
						if (dec.shouldArm)
						{
							pendingEngage = true;
							res.armed = true;
							res.armedMidMiiHudBust = (frame < state6AFrame);
							res.armFrame = frame;
							res.armRawUnpausedTicks = dec.rawUnpausedTicks;
							res.armPost6ATicks = dec.postMiiHudBustTicks;
							res.battleScenePost6AFramesAtArm = static_cast<int32_t>(frame) - static_cast<int32_t>(state6AFrame);
							res.miiMotionSubCrcAtArm = computeMotionSubCrc(miiMotion);
							break;
						}
					}
					else
					{
						// Legacy pre-fix logic: rawUnpaused >= 12 && stageCounter >= 12 without state 0x6A sync.
						++rawUnpaused;
						if (rawUnpaused >= kLegacyUnpausedArmTargetTicks &&
						    stageCounter >= kCanonicalPreFrame0StageUpdateTicks)
						{
							pendingEngage = true;
							res.armed = true;
							res.armedMidMiiHudBust = (frame < state6AFrame);
							res.armFrame = frame;
							res.armRawUnpausedTicks = rawUnpaused;
							res.battleScenePost6AFramesAtArm = static_cast<int32_t>(frame) - static_cast<int32_t>(state6AFrame);
							res.miiMotionSubCrcAtArm = computeMotionSubCrc(miiMotion);
							break;
						}
					}
				}

				// 2. BattleScene state handler (state 0x6A fires BEFORE BattleApp::update on state6AFrame).
				const bool inMiiBustCapture = hasMii && (frame >= 3u && frame < state6AFrame);
				if (frame == state6AFrame)
				{
					if (useState6AGate && sync.TryMarkPostMiiHudBustReached() && useMotionCanon)
					{
						if (CanonicalizeMiiHudBustResidualMotionBuffer(miiMotion.data()))
							miiFrame = 0.0f;
					}
				}

				// 3. BattleApp::update -> StageManager::updateMainStage + BattleObjectManager::update.
				const bool stagePaused = inMiiBustCapture;
				bool allowStage = false;
				if (useState6AGate)
				{
					allowStage = EvaluatePreFrame0StageTickGate(
						true, true, true, stageCounter, kCanonicalPreFrame0StageUpdateTicks,
						stagePaused,
						sync.hasPostMiiHudBustHook.load(std::memory_order_relaxed),
						sync.postMiiHudBustReached.load(std::memory_order_relaxed),
						kCanonicalPreState6AStageUpdateTicks);
				}
				else
				{
					// Legacy pre-fix logic: ignored stagePaused and pre-6A cap.
					allowStage = EvaluatePreFrame0StageTickGate(
						true, true, true, stageCounter, kCanonicalPreFrame0StageUpdateTicks);
				}

				if (!allowStage)
				{
					++res.suppressedStageCalls;
				}
				else if (!stagePaused)
				{
					++res.realStageTicksExecuted;
					if (frame < state6AFrame)
						++res.stageTicksBefore6A;
					else
						++res.stageTicksFrom6A;
				}

				// MiiHudBust sets 0x25A on frame 3 and BattleObjectManager ticks +1.0f/frame thereafter.
				if (hasMii && frame >= 3u)
				{
					const float prev = miiFrame;
					miiFrame = (miiFrame + 1.0f >= 60.0f) ? 0.0f : (miiFrame + 1.0f);
					miiMotion = makeMotionBuf(0x25Au, miiFrame, prev, miiFrame, 1.0f, miiFrame, prev, 60.0f, 1u);
				}
			}

			// Advance 30 rollback frames (simFrame = 0..30) and compute f0:motion at frame=30.
			// f0 begins Entry (0x1E0) at post6AFrame == 20 (deterministic post-state-0x6A trigger).
			if (res.armed)
			{
				auto f0Mot = miiMotion;
				float curF = miiFrame;
				bool inEntry = false;
				for (uint32_t sf = 0u; sf < 30u; ++sf)
				{
					const int32_t post6ANow = res.battleScenePost6AFramesAtArm + static_cast<int32_t>(sf);
					if (!inEntry && post6ANow >= 20)
					{
						inEntry = true;
						curF = 0.0f;
						f0Mot = makeMotionBuf(0x1E0u, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 90.0f, 0u);
					}
					else if (inEntry)
					{
						const float prev = curF;
						curF += 1.0f;
						f0Mot = makeMotionBuf(0x1E0u, curF, prev, curF, 1.0f, curF, prev, 90.0f, 0u);
					}
				}
				res.f0MotionSubCrcAtFrame30 = computeMotionSubCrc(f0Mot);
			}
			return res;
		};

		// 1. Red-before-fix vs ablation vs Green-after-fix on Test 4A asymmetric Core-1 Mii bust (K=4 vs K=7):
		{
			const auto legacyP1 = runPreFrame0Sim(/*state69Frames=*/4u, /*hasMii=*/true, /*useState6AGate=*/false, /*useMotionCanon=*/false);
			const auto legacyP2 = runPreFrame0Sim(/*state69Frames=*/7u, /*hasMii=*/true, /*useState6AGate=*/false, /*useMotionCanon=*/false);
			SEV0_CHECK(legacyP1.armed && legacyP2.armed);
			// Red-before-fix proofs: legacy diverges in BattleScene phase, real stage ticks, AND Frame-30 f0:motion!
			SEV0_CHECK(legacyP1.battleScenePost6AFramesAtArm != legacyP2.battleScenePost6AFramesAtArm);
			SEV0_CHECK(legacyP1.realStageTicksExecuted != legacyP2.realStageTicksExecuted);
			SEV0_CHECK(legacyP1.f0MotionSubCrcAtFrame30 != legacyP2.f0MotionSubCrcAtFrame30);

			// Ablation proof: state-0x6A gate WITHOUT Mii MotionModule canonicalization STILL leaves
			// residual 0x25A frame cursors diverged at simFrame=0 (affecting any Mii slot before Entry)!
			const auto gateOnlyP1 = runPreFrame0Sim(/*state69Frames=*/4u, /*hasMii=*/true, /*useState6AGate=*/true, /*useMotionCanon=*/false);
			const auto gateOnlyP2 = runPreFrame0Sim(/*state69Frames=*/7u, /*hasMii=*/true, /*useState6AGate=*/true, /*useMotionCanon=*/false);
			SEV0_CHECK(gateOnlyP1.battleScenePost6AFramesAtArm == gateOnlyP2.battleScenePost6AFramesAtArm);
			SEV0_CHECK(gateOnlyP1.miiMotionSubCrcAtArm != gateOnlyP2.miiMotionSubCrcAtArm);

			// Full structural fix: BattleScene phase, real stage ticks (12), simFrame=0 Mii 0x25A motion,
			// AND simFrame=30 Entry f0:motion ALL converge bit-identically across P1 and P2!
			const auto fixedP1 = runPreFrame0Sim(/*state69Frames=*/4u, /*hasMii=*/true, /*useState6AGate=*/true, /*useMotionCanon=*/true);
			const auto fixedP2 = runPreFrame0Sim(/*state69Frames=*/7u, /*hasMii=*/true, /*useState6AGate=*/true, /*useMotionCanon=*/true);
			SEV0_CHECK(fixedP1.armed && fixedP2.armed);
			SEV0_CHECK(!fixedP1.armedMidMiiHudBust && !fixedP2.armedMidMiiHudBust);
			SEV0_CHECK(fixedP1.armPost6ATicks == kCanonicalPostMiiHudBustUnpausedTicks);
			SEV0_CHECK(fixedP2.armPost6ATicks == kCanonicalPostMiiHudBustUnpausedTicks);
			SEV0_CHECK(fixedP1.battleScenePost6AFramesAtArm == fixedP2.battleScenePost6AFramesAtArm);
			SEV0_CHECK(fixedP1.battleScenePost6AFramesAtArm == 10);
			SEV0_CHECK(fixedP1.realStageTicksExecuted == kCanonicalPreFrame0StageUpdateTicks);
			SEV0_CHECK(fixedP2.realStageTicksExecuted == kCanonicalPreFrame0StageUpdateTicks);
			SEV0_CHECK(fixedP1.stageTicksBefore6A == kCanonicalPreState6AStageUpdateTicks);
			SEV0_CHECK(fixedP2.stageTicksBefore6A == kCanonicalPreState6AStageUpdateTicks);
			SEV0_CHECK(fixedP1.stageTicksFrom6A == 10u && fixedP2.stageTicksFrom6A == 10u);
			SEV0_CHECK(fixedP1.miiMotionSubCrcAtArm == fixedP2.miiMotionSubCrcAtArm);
			SEV0_CHECK(fixedP1.f0MotionSubCrcAtFrame30 == fixedP2.f0MotionSubCrcAtFrame30);
			REACHED("v0323_mii_hud_bust_asymmetric_k_converges_exact");
		}

		// 2. 0-Mii 4glory-jit crossplay parity: 0 suppressed stage calls, arms at exact raw tick 12!
		{
			const auto nonMii = runPreFrame0Sim(/*state69Frames=*/1u, /*hasMii=*/false, /*useState6AGate=*/true, /*useMotionCanon=*/true);
			SEV0_CHECK(nonMii.armed && !nonMii.armedMidMiiHudBust);
			SEV0_CHECK(nonMii.armRawUnpausedTicks == kLegacyUnpausedArmTargetTicks);
			SEV0_CHECK(nonMii.armPost6ATicks == kCanonicalPostMiiHudBustUnpausedTicks);
			SEV0_CHECK(nonMii.realStageTicksExecuted == kCanonicalPreFrame0StageUpdateTicks);
			SEV0_CHECK(nonMii.stageTicksBefore6A == kCanonicalPreState6AStageUpdateTicks);
			SEV0_CHECK(nonMii.stageTicksFrom6A == 10u);
			SEV0_CHECK(nonMii.suppressedStageCalls == 0u);
			REACHED("v0323_non_mii_crossplay_tick12_parity");
		}

		// 3. Multi-Mii (2P mirror / 4P all-Mii / 8P all-Mii) where state 0x69 exceeds 12 frames (K=24 vs K=31):
		{
			const auto legacy4Mii = runPreFrame0Sim(/*state69Frames=*/24u, /*hasMii=*/true, /*useState6AGate=*/false, /*useMotionCanon=*/false);
			SEV0_CHECK(legacy4Mii.armedMidMiiHudBust); // Red-before-fix: legacy armed mid-bust-capture!

			const auto fixed4MiiP1 = runPreFrame0Sim(/*state69Frames=*/24u, /*hasMii=*/true, /*useState6AGate=*/true, /*useMotionCanon=*/true);
			const auto fixed4MiiP2 = runPreFrame0Sim(/*state69Frames=*/31u, /*hasMii=*/true, /*useState6AGate=*/true, /*useMotionCanon=*/true);
			SEV0_CHECK(fixed4MiiP1.armed && fixed4MiiP2.armed);
			SEV0_CHECK(!fixed4MiiP1.armedMidMiiHudBust && !fixed4MiiP2.armedMidMiiHudBust);
			SEV0_CHECK(fixed4MiiP1.battleScenePost6AFramesAtArm == fixed4MiiP2.battleScenePost6AFramesAtArm);
			SEV0_CHECK(fixed4MiiP1.realStageTicksExecuted == kCanonicalPreFrame0StageUpdateTicks);
			SEV0_CHECK(fixed4MiiP2.realStageTicksExecuted == kCanonicalPreFrame0StageUpdateTicks);
			SEV0_CHECK(fixed4MiiP1.miiMotionSubCrcAtArm == fixed4MiiP2.miiMotionSubCrcAtArm);
			SEV0_CHECK(fixed4MiiP1.f0MotionSubCrcAtFrame30 == fixed4MiiP2.f0MotionSubCrcAtFrame30);
			REACHED("v0323_multi_mii_never_arms_mid_bust");
		}

		// 4. MotionModule buffer canonicalization: all 3 Mii bust poses canonicalize; non-bust poses untouched!
		{
			for (uint32_t bustKind : { 0x25Au, 0x256u, 0x260u })
			{
				auto buf = makeMotionBuf(bustKind, 14.0f, 13.0f, 14.0f, 1.0f, 14.0f, 13.0f, 45.0f, 1u);
				SEV0_CHECK(IsMiiHudBustPoseMotionKind(bustKind));
				SEV0_CHECK(CanonicalizeMiiHudBustResidualMotionBuffer(buf.data()));
				auto expected = makeMotionBuf(bustKind, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 45.0f, 1u);
				SEV0_CHECK(buf == expected);
			}
			for (uint32_t nonBustKind : { 0xFFFFFFFFu, 0x000u, 0x1DFu, 0x255u, 0x25Bu, 0x261u })
			{
				auto buf = makeMotionBuf(nonBustKind, 9.0f, 8.0f, 9.0f, 1.25f, 9.0f, 8.0f, 30.0f, 0u);
				const auto before = buf;
				SEV0_CHECK(!IsMiiHudBustPoseMotionKind(nonBustKind));
				SEV0_CHECK(!CanonicalizeMiiHudBustResidualMotionBuffer(buf.data()));
				SEV0_CHECK(buf == before);
			}
			SEV0_CHECK(!CanonicalizeMiiHudBustResidualMotionBuffer(nullptr));
			REACHED("v0323_mii_motion_canonicalizer_selective");
		}

		// 5. Rematch reset, one-shot state 0x6A latch, testWarmup bypass, offline passthrough, and fallback:
		{
			PreFrame0LaunchSyncState st{};
			st.hasPostMiiHudBustHook.store(true, std::memory_order_relaxed);
			SEV0_CHECK(st.TryMarkPostMiiHudBustReached());
			SEV0_CHECK(!st.TryMarkPostMiiHudBustReached()); // One-shot per launch!
			st.postMiiHudBustUnpausedTicks.store(10u, std::memory_order_relaxed);
			st.canonicalizedMiiMotionCount.store(2u, std::memory_order_relaxed);
			st.ResetForLaunch();
			SEV0_CHECK(st.hasPostMiiHudBustHook.load(std::memory_order_relaxed)); // Hook presence survives reset!
			SEV0_CHECK(!st.postMiiHudBustReached.load(std::memory_order_relaxed));
			SEV0_CHECK(st.postMiiHudBustUnpausedTicks.load(std::memory_order_relaxed) == 0u);
			SEV0_CHECK(st.canonicalizedMiiMotionCount.load(std::memory_order_relaxed) == 0u);
			SEV0_CHECK(st.TryMarkPostMiiHudBustReached()); // Ready for Game 2 rematch!

			// testWarmup ignores postMiiHudBustReached and arms on testWarmupTargetTicks:
			uint32_t rawW = 0u;
			uint32_t postW = 0u;
			for (uint32_t i = 0u; i < 4u; ++i)
			{
				auto d = EvaluatePreFrame0UnpausedArmGate(
					false, true, false, true, false, true, 0u, 5u, rawW, postW);
				SEV0_CHECK(!d.shouldArm);
			}
			auto d5 = EvaluatePreFrame0UnpausedArmGate(
				false, true, false, true, false, true, 0u, 5u, rawW, postW);
			SEV0_CHECK(d5.shouldArm && d5.rawUnpausedTicks == 5u && d5.postMiiHudBustTicks == 0u);

			// Offline passthrough never suppresses StageManager::updateMainStage:
			uint32_t offTicks = 50u;
			SEV0_CHECK(EvaluatePreFrame0StageTickGate(true, false, true, offTicks, 12u, false, true, false, 2u));
			SEV0_CHECK(offTicks == 50u);

			// Hook-unavailable fallback arms cleanly at legacy tick 12:
			uint32_t rawFb = 11u;
			uint32_t postFb = 0u;
			auto dFb = EvaluatePreFrame0UnpausedArmGate(
				true, false, false, /*hasPostMiiHudBustHook=*/false, false, true, 12u, 300u, rawFb, postFb);
			SEV0_CHECK(dFb.shouldArm && dFb.rawUnpausedTicks == 12u);
			REACHED("v0323_mii_hud_bust_reset_and_fallbacks");
		}

		std::printf("[OK] TestV0323MiiHudBustPostState6AFrame0Sync\n");
	}

	// =========================================================================
	// Test 16 [0.3.30]: Bug #396 Spectator Chat active-player isolation &
	// S4RM / S4IM / S4MS non-room security guards.
	// =========================================================================
	void TestV0330SpectatorChatAndNonRoomS4rmGuards()
	{
		using namespace Smash4Online;

		// 1. Bug #396: Active player streaming/uploading their own match MUST NEVER enter
		//    Spectator Chat mode (only standalone Live Spectate clients do).
		SEV0_CHECK(!ResolveOnlineChatIsSpectate(/*spectateClientEnabled=*/false, /*uploading=*/true, /*watching=*/false));
		SEV0_CHECK(!ResolveOnlineChatIsSpectate(/*spectateClientEnabled=*/false, /*uploading=*/false, /*watching=*/false));
		SEV0_CHECK(!ResolveOnlineChatIsSpectate(/*spectateClientEnabled=*/false, /*uploading=*/false, /*watching=*/true));
		SEV0_CHECK(!ResolveOnlineChatIsSpectate(/*spectateClientEnabled=*/false, /*uploading=*/true, /*watching=*/true));
		SEV0_CHECK(ResolveOnlineChatIsSpectate(/*spectateClientEnabled=*/true, /*uploading=*/false, /*watching=*/true));
		SEV0_CHECK(ResolveOnlineChatIsSpectate(/*spectateClientEnabled=*/true, /*uploading=*/false, /*watching=*/false));
		REACHED("v0330_396_active_player_never_spectator_chat");

		// 2. Non-room peers (Ranked/Unranked/2v2/Direct) MUST NEVER inject S4RM / S4IM
		//    or arm expectRoomRules via S4MS flag 0x08!
		for (uint8_t localSlot = 0u; localSlot < 8u; ++localSlot)
		{
			for (uint8_t senderSlot = 0u; senderSlot < 8u; ++senderSlot)
			{
				// Non-room mode: always rejected!
				SEV0_CHECK(!ShouldAcceptInboundRoomPreMatchPacket(false, localSlot, senderSlot));
				SEV0_CHECK(!ShouldExpectHostRoomRulesFromS4ms(false, localSlot, senderSlot, 0xFFu));

				// Room mode: ONLY non-host guest (localSlot != 0) accepts Host (senderSlot == 0).
				const bool expectedAccept = (localSlot != 0u && senderSlot == 0u);
				SEV0_CHECK(ShouldAcceptInboundRoomPreMatchPacket(true, localSlot, senderSlot) == expectedAccept);
				SEV0_CHECK(ShouldExpectHostRoomRulesFromS4ms(true, localSlot, senderSlot, 0x08u) == expectedAccept);
				SEV0_CHECK(!ShouldExpectHostRoomRulesFromS4ms(true, localSlot, senderSlot, 0x00u));
				SEV0_CHECK(!ShouldExpectHostRoomRulesFromS4ms(true, localSlot, senderSlot, 0xF7u));
			}
		}
		REACHED("v0330_s4rm_s4im_non_room_guard_verified");

		std::printf("[OK] TestV0330SpectatorChatAndNonRoomS4rmGuards\n");
	}

	// =========================================================================
	// Suite 17: Rising-edge online pad switching (anti-deadlock for stuck
	//           secondary controllers) + JSON nesting-depth guards on all 8
	//           formerly unguarded picojson::parse sites.
	// =========================================================================
	void TestV0333StuckSecondaryPadRisingEdgeAndJsonNestingGuards()
	{
		// 1. Stuck secondary controller with held A button or tilted/jittering stick MUST NEVER
		//    steal focus from P1 AND MUST NEVER deadlock P1 even if it initially held ownership.
		{
			Smash4Online::OnlinePadEdgeTracker p1{};
			Smash4Online::OnlinePadEdgeTracker stuckP2{};

			// Frame 0: P2 is already sitting upside-down with A held and stick tilted.
			const auto p2f0 = stuckP2.ObserveGc(true, GameCube::BTN_A, 250u, 128u, 128u, 128u, 0u, 0u);
			SEV0_CHECK(p2f0.digitalRisingEdge && p2f0.activeDelta);

			// Frame 1: P1 presses A and claims active pad at frame 1.
			uint64_t activePadLastActiveFrame = 1u;
			const auto p1f1 = p1.ObserveGc(true, GameCube::BTN_A, 128u, 128u, 128u, 128u, 0u, 0u);
			SEV0_CHECK(p1f1.digitalRisingEdge && p1f1.activeDelta);

			// Frames 2..120: P1 sits idle while stuck P2 continuously holds A + stick tilted with +/-3 LSB ADC jitter.
			// P2 MUST NEVER trigger a rising edge or steal ownership!
			for (uint64_t f = 2u; f <= 120u; ++f)
			{
				const uint8_t jitterX = static_cast<uint8_t>(250 + static_cast<int>((f % 5u) - 2u));
				const auto p2f = stuckP2.ObserveGc(true, GameCube::BTN_A, jitterX, 128u, 128u, 128u, 0u, 0u);
				SEV0_CHECK(!p2f.digitalRisingEdge);
				SEV0_CHECK(!p2f.stickMotionDelta);
				SEV0_CHECK(!p2f.activeDelta);
				SEV0_CHECK(!Smash4Online::CanSwitchOnlineActivePad(
					true, false, f, activePadLastActiveFrame, p2f.digitalRisingEdge));
			}
			REACHED("v0333_stuck_secondary_never_steals_focus");

			// Reverse scenario: suppose stuck P2 somehow starts with ownership at frame 0.
			// Frames 1..20: stuck P2 holds A statically -> activeDelta stays false, so activePadLastActiveFrame
			// does NOT advance past frame 0! At frame 16 (>= kOnlinePadSwitchIdleFrames), P1 releases and
			// presses B -> rising edge immediately reclaims ownership (zero deadlock!).
			uint64_t stuckLastActive = 0u;
			for (uint64_t f = 1u; f <= 16u; ++f)
			{
				const auto p2f = stuckP2.ObserveGc(true, GameCube::BTN_A, 250u, 128u, 128u, 128u, 0u, 0u);
				if (p2f.activeDelta)
					stuckLastActive = f;
			}
			SEV0_CHECK(stuckLastActive == 0u);
			(void)p1.ObserveGc(true, 0u, 128u, 128u, 128u, 128u, 0u, 0u);
			const auto p1Reclaim = p1.ObserveGc(true, GameCube::BTN_B, 128u, 128u, 128u, 128u, 0u, 0u);
			SEV0_CHECK(p1Reclaim.digitalRisingEdge);
			SEV0_CHECK(Smash4Online::CanSwitchOnlineActivePad(
				true, false, 16u, stuckLastActive, p1Reclaim.digitalRisingEdge));
			// 6-arg button mask overload also rejects static held button and accepts rising edge.
			SEV0_CHECK(!Smash4Online::CanSwitchOnlineActivePad(true, false, 100u, 1u, GameCube::BTN_A, GameCube::BTN_A));
			SEV0_CHECK(Smash4Online::CanSwitchOnlineActivePad(true, false, 100u, 1u, GameCube::BTN_A | GameCube::BTN_B, GameCube::BTN_A));
			REACHED("v0333_p1_reclaims_from_stuck_secondary_no_deadlock");

			// Canonical tracker: hostile floats safe + slow intentional stick sweep triggers anchor delta.
			Smash4Online::OnlinePadEdgeTracker canon{};
			const float kNan = std::numeric_limits<float>::quiet_NaN();
			const float kInf = std::numeric_limits<float>::infinity();
			const auto bad = canon.ObserveCanonical(0u, kNan, kInf, -kInf, kNan);
			SEV0_CHECK(!bad.digitalRisingEdge && !bad.stickMotionDelta && !bad.activeDelta);
			int sweepHits = 0;
			for (int step = 1; step <= 20; ++step)
			{
				const float v = static_cast<float>(step) * 0.03f; // 0.03..0.60 slow sweep
				if (canon.ObserveCanonical(0u, v, 0.0f, 0.0f, 0.0f).stickMotionDelta)
					++sweepHits;
			}
			SEV0_CHECK(sweepHits >= 4);
		}

		// 2. JSON nesting-depth guard rejects recursive stack-overflow bombs and verifies all
		//    4 previously unguarded source files guard every picojson::parse call.
		{
			const std::string bomb = std::string(128u, '[') + std::string(128u, ']');
			SEV0_CHECK(!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(bomb));
			SEV0_CHECK(ForGloryOnline::Hygiene::ValidateJsonNestingDepth("{\"ok\":true,\"nested\":{\"a\":[1,2,3]}}"));

			const std::filesystem::path repoRoot =
#ifdef CEMU_REPO_ROOT_DIR
				std::filesystem::path(CEMU_REPO_ROOT_DIR);
#else
				std::filesystem::path(__FILE__).parent_path().parent_path();
#endif
			const std::array<std::pair<const char*, bool>, 5> guardedFiles = {{
				{ "src/Cafe/Rollback/BrawlOnlineBridge.cpp", true },
				{ "src/Cafe/Rollback/RollbackNet.cpp", true },
				{ "src/Cafe/Rollback/RollbackHarness.cpp", true },
				{ "src/Cafe/Online/Smash4/Smash4Spectate.cpp", true },
				{ "src/Cafe/Online/Smash4/Smash4Session.cpp", false },
			}};
			for (const auto& [relPath, requireAtLeastOne] : guardedFiles)
			{
				const std::filesystem::path fullPath = repoRoot / relPath;
				std::ifstream in(fullPath);
				SEV0_CHECK(in.is_open());
				std::vector<std::string> lines;
				std::string line;
				while (std::getline(in, line))
					lines.push_back(line);
				size_t parseCalls = 0u;
				for (size_t i = 0u; i < lines.size(); ++i)
				{
					if (lines[i].find("picojson::parse(") == std::string::npos)
						continue;
					++parseCalls;
					bool hasGuard = false;
					const size_t start = (i >= 8u) ? (i - 8u) : 0u;
					for (size_t j = start; j <= i; ++j)
					{
						if (lines[j].find("ValidateJsonNestingDepth") != std::string::npos)
						{
							hasGuard = true;
							break;
						}
					}
					SEV0_CHECK(hasGuard);
				}
				if (requireAtLeastOne)
					SEV0_CHECK(parseCalls >= 1u);
			}
			REACHED("v0333_all_picojson_parse_sites_depth_guarded");
		}

		std::printf("[OK] TestV0333StuckSecondaryPadRisingEdgeAndJsonNestingGuards\n");
	}

	// Defense-in-depth FlushConfirmedChecksums rollback guard:
	// Verify that when a rollback is pending (PendingRollbackTargetFrame() >= 0),
	// FlushConfirmedChecksums strictly caps submission below PendingRollbackTargetFrame()
	// so no PollNetwork() caller can ever flush a speculative digest for frames >= target.
	void TestV0336FlushConfirmedChecksumsPendingRollbackGuard()
	{
		// Probe two free ephemeral loopback UDP ports.
		uint16_t port0 = 0u;
		uint16_t port1 = 0u;
		{
			wiiunet::RollbackTransport probe0;
			wiiunet::RollbackTransport probe1;
			std::string perr;
			SEV0_CHECK(probe0.open("127.0.0.1", 0u, {}, {}, perr));
			SEV0_CHECK(probe1.open("127.0.0.1", 0u, {}, {}, perr));
			port0 = probe0.bound_port();
			port1 = probe1.bound_port();
			probe0.close();
			probe1.close();
		}
		SEV0_CHECK(port0 != 0u && port1 != 0u && port0 != port1);

		auto makeHandover = [&](int localSlot, uint16_t selfPort, uint16_t peerPort) {
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "51003360";
			ho.relayRoomId = 51003360u;
			ho.localSlot = localSlot;
			ho.localPort = selfPort;
			ho.directOnly = true;
			ho.relayOnly = false;
			ho.players.resize(2u);
			ho.players[0].slot = 0;
			ho.players[0].isLocal = (localSlot == 0);
			ho.players[0].displayName = "P1";
			ho.players[0].connectCode = "P1#0001";
			ho.players[0].endpointIp = "127.0.0.1";
			ho.players[0].endpointPort = (localSlot == 0) ? selfPort : peerPort;
			ho.players[1].slot = 1;
			ho.players[1].isLocal = (localSlot == 1);
			ho.players[1].displayName = "P2";
			ho.players[1].connectCode = "P2#0002";
			ho.players[1].endpointIp = "127.0.0.1";
			ho.players[1].endpointPort = (localSlot == 1) ? selfPort : peerPort;
			return ho;
		};

		std::array<uint8_t, 32> manifest{};
		manifest.fill(0x36u);

		ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport t0;
		ForGloryOnline::CoreBackend::Detail::WiiuNetCoreTransport t1;
		t0.SetInputDelay(0);
		t1.SetInputDelay(0);

		std::string err0;
		std::string err1;
		SEV0_CHECK(t0.ConfigureFromHandover(makeHandover(0, port0, port1), manifest, 0x03u, nullptr, &err0));
		SEV0_CHECK(t1.ConfigureFromHandover(makeHandover(1, port1, port0), manifest, 0x03u, nullptr, &err1));

		bool ok0 = false;
		bool ok1 = false;
		std::thread th0([&]() { ok0 = t0.ConnectPreMatch(4000u); });
		std::thread th1([&]() { ok1 = t1.ConnectPreMatch(4000u); });
		th0.join();
		th1.join();
		SEV0_CHECK(ok0 && ok1);
		SEV0_CHECK(t0.IsConnected() && t1.IsConnected());
		if (!ok0 || !ok1)
		{
			t0.Shutdown();
			t1.Shutdown();
			return;
		}

		auto onSaveNoop = [](int32_t, uint32_t* c) {
			if (c)
				*c = 0x12345678u;
		};
		auto onLoadOk = [](int32_t) -> bool { return true; };

		std::vector<Rollback::GekkoAdvanceOp> ops0;
		std::vector<Rollback::GekkoAdvanceOp> ops1;

		// 1. Advance frames 0..2 cleanly in lockstep with neutral inputs so baseline confirmed
		//    checksums flush normally when no rollback is pending.
		for (int f = 0; f <= 2; ++f)
		{
			SEV0_CHECK(t0.StepSession(MakeButtonInput(0u), onSaveNoop, onLoadOk, ops0));
			SEV0_CHECK(t1.StepSession(MakeButtonInput(0u), onSaveNoop, onLoadOk, ops1));
			for (const auto& op : ops0)
				t0.OnFrameChecksum(op.saveFrame, 0xAA00ull + static_cast<uint64_t>(op.frame), 0x100u + static_cast<uint32_t>(op.frame));
			for (const auto& op : ops1)
				t1.OnFrameChecksum(op.saveFrame, 0xAA00ull + static_cast<uint64_t>(op.frame), 0x100u + static_cast<uint32_t>(op.frame));
			for (int p = 0; p < 10; ++p)
			{
				t0.PollNetwork();
				t1.PollNetwork();
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		SEV0_CHECK(t0.PendingRollbackTargetFrame() == -1);
		SEV0_CHECK(t0.ConfirmedFrame() >= 2);
		t0.FlushConfirmedChecksumsForTest(2, Rollback::WiiuNetAdapter::NowUs());
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() == 2);

		// 2. Let t0 advance speculatively across frames 3, 4, 5 while t1 has NOT sent them yet.
		//    t0 predicts neutral (0u) for slot 1 and records speculative digests for frames 3, 4, 5.
		for (int f = 3; f <= 5; ++f)
		{
			SEV0_CHECK(t0.StepSession(MakeButtonInput(0u), onSaveNoop, onLoadOk, ops0));
			for (const auto& op : ops0)
				t0.OnFrameChecksum(op.saveFrame, 0xBAD000ull + static_cast<uint64_t>(op.frame), 0xBAD0u + static_cast<uint32_t>(op.frame));
		}
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() == 2);

		// 3. Now t1 advances frames 3 (neutral - matches prediction), 4 (button A - MISPREDICTION!),
		//    and 5 (button B) and transmits them to t0.
		const uint16_t p1Inputs[3] = { 0u, 0x0100u, 0x0200u };
		for (int i = 0; i < 3; ++i)
		{
			SEV0_CHECK(t1.StepSession(MakeButtonInput(p1Inputs[i]), onSaveNoop, onLoadOk, ops1));
			for (const auto& op : ops1)
				t1.OnFrameChecksum(op.saveFrame, 0x900000ull + static_cast<uint64_t>(op.frame), 0x9000u + static_cast<uint32_t>(op.frame));
		}

		// 4. PollNetwork ONLY on t0 (do NOT call StepSession yet):
		//    ConfirmedFrame() advances to >= 5, while PendingRollbackTargetFrame() becomes 4.
		for (int p = 0; p < 50; ++p)
		{
			t0.PollNetwork();
			if (t0.ConfirmedFrame() >= 5 && t0.PendingRollbackTargetFrame() >= 0)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		const Rollback::CachedSessionFrames rbSnap = t0.SessionFrameSnapshot();
		const int32_t pendingRbTarget = rbSnap.pendingRollbackTargetFrame;
		SEV0_CHECK(rbSnap.confirmedFrame >= 5);
		SEV0_CHECK(t0.ConfirmedFrame() == rbSnap.confirmedFrame);
		SEV0_CHECK(t0.PendingRollbackTargetFrame() == pendingRbTarget);
		SEV0_CHECK(pendingRbTarget == 4);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(5, rbSnap) == 3);

		// 5. RED-BEFORE-FIX / GREEN-AFTER-FIX:
		//    Calling FlushConfirmedChecksums(5, nowUs) while rollback to frame 4 is pending
		//    MUST cap strictly below PendingRollbackTargetFrame() (flushing at most frame 3,
		//    NEVER flushing speculative frames 4 or 5!).
		const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
		t0.FlushConfirmedChecksumsForTest(5, nowUs);
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() < pendingRbTarget);
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() == 3);

		// Calling OnFrameChecksum(6, ...) while rollback is still pending must likewise never flush >= 4.
		t0.OnFrameChecksum(6, 0xBAD005ull, 0xBAD5u);
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() < pendingRbTarget);
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() == 3);
		REACHED("v0336_flush_confirmed_checksums_capped_below_pending_rb");

		// 6. Execute StepSession on t0 to resolve the rollback to frame 4, re-simulate frames 4..6
		//    with authoritative inputs, and confirm frames 4..5 now flush cleanly once rollback clears.
		SEV0_CHECK(t0.StepSession(MakeButtonInput(0u), onSaveNoop, onLoadOk, ops0));
		SEV0_CHECK(!ops0.empty() && ops0.front().rollingBack && ops0.front().frame == 4);
		SEV0_CHECK(t0.PendingRollbackTargetFrame() == -1);
		for (const auto& op : ops0)
			t0.OnFrameChecksum(op.saveFrame, 0x900000ull + static_cast<uint64_t>(op.frame), 0x9000u + static_cast<uint32_t>(op.frame));
		SEV0_CHECK(t0.LastSubmittedChecksumFrameForTest() >= 5);
		REACHED("v0336_flush_confirmed_checksums_resumes_after_rollback");

		t0.Shutdown();
		t1.Shutdown();
		std::printf("[OK] TestV0336FlushConfirmedChecksumsPendingRollbackGuard\n");
	}

	// Verify packed single-atomic (confirmed, pendingRollbackTarget) pair round-trip,
	// INV-S3.6 ComputeSafeChecksumFlushCeiling bounds, and tear-free concurrent snapshots.
	void TestV0337AtomicSessionFramePairAndSafeCeiling()
	{
		// 1. Exact round-trip across negative sentinels, zero, normal frames, and int32 limits.
		const std::pair<int32_t, int32_t> cases[] = {
			{ -1, -1 },
			{ 0, -1 },
			{ 360, -1 },
			{ 360, 359 },
			{ 360, 0 },
			{ -1, 0 },
			{ std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max() },
			{ std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::min() },
		};
		for (const auto& [confirmed, pendingRb] : cases)
		{
			const uint64_t packed = Rollback::PackSessionFramePair(confirmed, pendingRb);
			const Rollback::CachedSessionFrames unpacked = Rollback::UnpackSessionFramePair(packed);
			SEV0_CHECK(unpacked.confirmedFrame == confirmed);
			SEV0_CHECK(unpacked.pendingRollbackTargetFrame == pendingRb);
		}
		REACHED("v0337_session_frame_pair_pack_roundtrip");

		// 2. INV-S3.6 safe checksum flush ceiling across every edge case.
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(-1, { 10, -1 }) == -1);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(10, { -1, -1 }) == -1);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(10, { 8, -1 }) == 8);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(6, { 8, -1 }) == 6);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(10, { 10, 4 }) == 3);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(10, { 2, 4 }) == 2);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(10, { 10, 0 }) == -1);
		SEV0_CHECK(Rollback::ComputeSafeChecksumFlushCeiling(360, { 360, 360 }) == 359);
		REACHED("v0337_safe_checksum_ceiling_invariants");

		// 3. Concurrent tear-resistance stress: writer atomically publishes transitions where
		//    even frames have no pending rollback (confirmed = f, pendingRb = -1) and odd frames
		//    advance confirmed AND arm pendingRb = f in the SAME atomic release store.
		//    A reader doing a single acquire load must NEVER observe an odd confirmed frame paired
		//    with pendingRb == -1 (the torn read possible with 2 separate atomics).
		std::atomic<uint64_t> packedCell{ Rollback::PackSessionFramePair(-1, -1) };
		std::atomic<bool> readerReady{ false };
		std::atomic<bool> stopReader{ false };
		std::atomic<uint64_t> tornReads{ 0u };
		std::atomic<uint64_t> samplesChecked{ 0u };

		std::thread reader([&]() {
			readerReady.store(true, std::memory_order_release);
			while (!stopReader.load(std::memory_order_acquire))
			{
				const Rollback::CachedSessionFrames snap =
					Rollback::UnpackSessionFramePair(packedCell.load(std::memory_order_acquire));
				samplesChecked.fetch_add(1u, std::memory_order_relaxed);
				if (snap.confirmedFrame >= 0 && (snap.confirmedFrame & 1) == 1)
				{
					if (snap.pendingRollbackTargetFrame != snap.confirmedFrame)
						tornReads.fetch_add(1u, std::memory_order_relaxed);
					const int32_t ceiling = Rollback::ComputeSafeChecksumFlushCeiling(snap.confirmedFrame, snap);
					if (ceiling >= snap.confirmedFrame)
						tornReads.fetch_add(1u, std::memory_order_relaxed);
				}
				else if (snap.confirmedFrame >= 0 && (snap.confirmedFrame & 1) == 0)
				{
					if (snap.pendingRollbackTargetFrame != -1)
						tornReads.fetch_add(1u, std::memory_order_relaxed);
				}
			}
		});

		while (!readerReady.load(std::memory_order_acquire))
			std::this_thread::yield();

		for (int32_t step = 0; step < 200000; ++step)
		{
			const int32_t pendingRb = ((step & 1) == 1) ? step : -1;
			packedCell.store(Rollback::PackSessionFramePair(step, pendingRb), std::memory_order_release);
		}
		stopReader.store(true, std::memory_order_release);
		reader.join();

		SEV0_CHECK(tornReads.load(std::memory_order_acquire) == 0u);
		SEV0_CHECK(samplesChecked.load(std::memory_order_acquire) > 0u);
		REACHED("v0337_session_frame_pair_zero_torn_reads");
		std::printf("[OK] TestV0337AtomicSessionFramePairAndSafeCeiling (samples=%llu torn=%llu)\n",
			static_cast<unsigned long long>(samplesChecked.load()),
			static_cast<unsigned long long>(tornReads.load()));
	}
}

int main()
{
	TestReplayCaptureSaveFrameOffset();
	TestStalledRollbackResimPreservation();
	TestCancelableHandshakeAndSessionReadyRaceGate();
	TestIpcQuiesceMonotonicEpochReqIdAndListeners();
	TestPacedSleepLeadHoldRxAndNtscPeriod();
	TestLoopWatchWiringAndStallClassification();
	TestMidMatchQosUnmarkAndSpectateLedbat();
	TestMmUdpSocketAsyncNonBlockingDnsBackoff();
	TestPeerChatDisabledDrainUnderDetailG_mtxNoDeadlock();
	TestV0318P01DesyncReplayGatingAndResimCountdown();
	TestV0318P01AndP05TelemetryHandoverAndDesyncDiag();
	TestV0318P03PostS4cpPostS4ssSetupKeyBarrier();
	TestV0319Frame0ReadyBarrierAndStaleLoadPingFilter();
	TestV0319Frame0CancelModulePaddingAnd4PSubFieldAttribution();
	TestV0323MiiHudBustPostState6AFrame0Sync();
	TestV0330SpectatorChatAndNonRoomS4rmGuards();
	TestV0333StuckSecondaryPadRisingEdgeAndJsonNestingGuards();
	TestV0336FlushConfirmedChecksumsPendingRollbackGuard();
	TestV0337AtomicSessionFramePairAndSafeCeiling();

	// Deep-path reachability gate: ensure every critical fix path actually executed!
	static constexpr const char* kRequiredTags[] = {
		"replay_wiiunet_saveframe_offset_fixed",
		"replay_legacy_gekkonet_compat",
		"stalled_resim_last_op_preserved",
		"live_3p_stalled_resim_burst_verified",
		"handshake_canceled_fast",
		"early_cancel_preserved",
		"session_ready_gate_verified",
		"async_cancel_fast_no_race",
		"extended_listeners_verified",
		"stale_token_nonblocking_under_barrier",
		"ooo_fast_reply_delivered_live",
		"ooo_slow_reply_dropped_stale",
		"ntsc_16683_aligned",
		"hold_rx_wall_guard_released",
		"paced_sleep_lead_hostile_floats_safe",
		"live_flush_pending_rollback_verified",
		"loop_watch_causes_verified",
		"loop_watch_stall_logged",
		"v0322_loop_watch_stall_latch_verified",
		"qos_initial_3s_unmark",
		"qos_midmatch_500ms_unmark",
		"dscp_clear_socket_verified",
		"spectate_single_inflight_enforced",
		"spectate_ledbat_smooth_backoff_verified",
		"spectate_gameplay_pause_verified",
		"mm_dns_fast_paths",
		"mm_dns_nonblocking_backoff",
		"g89_chat_disabled_under_g_mtx_no_deadlock",
		"p0_1_free_play_room_never_replays_desync",
		"p0_1_early_or_zero_rb_desync_never_replays",
		"p0_1_midmatch_desync_capped_at_one_retry",
		"p0_1_retry_seed_session_and_game_num_invariant",
		"p0_1_resim_countdown_gate_verified",
		"p0_1_free_play_telemetry_numeric_match_id_and_region",
		"p0_5_contract_a_desync_json_verified",
		"p0_5_live_loopback_desync_digest_mask_verified",
		"p0_3_desync_restart_default_arg_verified",
		"p0_3_s4sk_mii_envelope_roundtrip",
		"p0_3_matching_setup_key_passes_handshake",
		"p0_3_stage_id_mismatch_aborts_before_frame0",
		"p0_3_stage_form_mismatch_aborts_before_frame0",
		"p0_3_legacy_peer_without_s4sk_compat",
		"v0319_frame0_barrier_dly1_and_dly2_zero_frame11_stall",
		"v0319_frame0_barrier_multigame_reset_isolated",
		"v0319_frame0_barrier_legacy_peer_compat",
		"v0319_stale_load_stall_ping_filtered",
		"v0319_frame0_barrier_3p_room_ffa_verified",
		"v0319_cancel_module_tail_padding_immune",
		"v0319_all_8_fighter_subfields_attributed",
		"v0319_digest_v3_and_v2_wire_roundtrip",
		"v0319_4p_peer_slot_attribution_no_mask0_clobber",
		"v0323_mii_hud_bust_asymmetric_k_converges_exact",
		"v0323_non_mii_crossplay_tick12_parity",
		"v0323_multi_mii_never_arms_mid_bust",
		"v0323_mii_motion_canonicalizer_selective",
		"v0323_mii_hud_bust_reset_and_fallbacks",
		"v0330_396_active_player_never_spectator_chat",
		"v0330_s4rm_s4im_non_room_guard_verified",
		"v0333_stuck_secondary_never_steals_focus",
		"v0333_p1_reclaims_from_stuck_secondary_no_deadlock",
		"v0333_all_picojson_parse_sites_depth_guarded",
		"v0336_flush_confirmed_checksums_capped_below_pending_rb",
		"v0336_flush_confirmed_checksums_resumes_after_rollback",
		"v0337_session_frame_pair_pack_roundtrip",
		"v0337_safe_checksum_ceiling_invariants",
		"v0337_session_frame_pair_zero_torn_reads",
	};
	for (const char* tag : kRequiredTags)
	{
		if (ReachedCount(tag) == 0ull)
		{
			std::fprintf(stderr, "[FAIL] Required deep-path REACHED tag never executed: %s\n", tag);
			++g_failures;
		}
	}

	if (g_failures > 0)
	{
		std::fprintf(stderr, "FAILED (%d assertion failures)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuRollbackSev0RegressionTest SUITES PASSED (%zu reachability tags verified)!\n",
		std::size(kRequiredTags));
	return 0;
}
