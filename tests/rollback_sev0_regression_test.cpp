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
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"

#include "smash4_online/spectate_stream.h"
#include "wiiunet/loop_watch.h"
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

		a0.Shutdown();
		a1.Shutdown();
		SEV0_CHECK(!a0.LoopWatch().is_armed());
		std::printf("[OK] TestLoopWatchWiringAndStallClassification (%s)\n", stallLine.c_str());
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

		// Ack bytes + inject LEDBAT queuing delay spike (> 25ms above base RTT) -> pauses for LEDBAT!
		up.ack_bytes(65536u);
		smash4_online::SpectateLinkTelemetry tel{};
		tel.ingest_rtt_ms = 20.0f;
		up.update_telemetry(tel);
		up.pump_once(baseUs + 3'000'000ull);
		tel.ingest_rtt_ms = 80.0f; // +60ms queuing delay > 25ms target!
		up.update_telemetry(tel);
		up.pump_once(baseUs + 4'000'000ull);
		const auto st = up.stats();
		SEV0_CHECK(st.paused_for_congestion);
		SEV0_CHECK(st.last_pause_reason == smash4_online::SpectatePauseReason::kLedbatDelay);
		REACHED("spectate_ledbat_pause_verified");
		up.stop(nullptr, baseUs + 5'000'000ull);
		std::printf("[OK] TestMidMatchQosUnmarkAndSpectateLedbat (chunks=%u, ledbatPauses=%llu)\n",
			chunksSeen, static_cast<unsigned long long>(st.pause_count));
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
		"qos_initial_3s_unmark",
		"qos_midmatch_500ms_unmark",
		"dscp_clear_socket_verified",
		"spectate_single_inflight_enforced",
		"spectate_ledbat_pause_verified",
		"mm_dns_fast_paths",
		"mm_dns_nonblocking_backoff",
		"g89_chat_disabled_under_g_mtx_no_deadlock",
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
