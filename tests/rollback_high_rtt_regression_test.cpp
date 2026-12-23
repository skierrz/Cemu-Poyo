#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/RollbackGameOpt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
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

#define HRTT_CHECK(expr) Check((expr), #expr, __LINE__)

	uint64_t MixState(uint64_t h, int32_t frame, int numPlayers, const std::array<Rollback::PadInput, wiiunet::kMaxPlayers>& inputs) noexcept
	{
		h ^= static_cast<uint64_t>(frame) * 0x9E3779B97F4A7C15ULL;
		for (int s = 0; s < numPlayers; ++s)
		{
			const auto& p = inputs[static_cast<size_t>(s)];
			uint64_t v = static_cast<uint64_t>(p.buttons) |
			             (static_cast<uint64_t>(p.rawGC.buttons) << 16) |
			             (static_cast<uint64_t>(p.rawGC.stickX) << 32) |
			             (static_cast<uint64_t>(p.rawGC.stickY) << 40) |
			             (static_cast<uint64_t>(p.rawGC.triggerL) << 48) |
			             (static_cast<uint64_t>(p.rawGC.triggerR) << 56);
			v ^= (static_cast<uint64_t>(s) + 1ULL) * 0xBF58476D1CE4E5B9ULL;
			h ^= v;
			h *= 0x94D049BB133111EBULL;
			h ^= (h >> 31);
		}
		return h;
	}

	Rollback::PadInput MakeCombatInput(int slot, int32_t frame) noexcept
	{
		Rollback::PadInput in{};
		in.hasRawGC = true;
		in.rawGC = GameCube::PadStatus::Neutral();
		// Change buttons & stick every 3 frames (faster than 180ms one-way RTT = 11 frames)
		// to trigger relentless max-depth (8f) rollbacks under 360ms RTT.
		const int phase = static_cast<int>((frame / 3 + slot * 3) % 8);
		switch (phase)
		{
		case 0: in.rawGC.buttons = GameCube::BTN_B; in.rawGC.stickX = 128; break;
		case 1: in.rawGC.buttons = GameCube::BTN_A; in.rawGC.stickX = 228; break;
		case 2: in.rawGC.buttons = GameCube::BTN_X | GameCube::BTN_A; in.rawGC.stickX = 28; break;
		case 3: in.rawGC.buttons = GameCube::BTN_B; in.rawGC.stickY = 28; break;
		case 4: in.rawGC.buttons = GameCube::BTN_L; in.rawGC.triggerL = 200; in.rawGC.stickX = 180; break;
		case 5: in.rawGC.buttons = GameCube::BTN_A; in.rawGC.stickX = 32; break;
		case 6: in.rawGC.buttons = GameCube::BTN_X; in.rawGC.stickX = 220; in.rawGC.stickY = 220; break;
		default: in.rawGC.buttons = GameCube::BTN_Z; in.rawGC.stickX = 76; break;
		}
		return in;
	}

	// Regression #1: SceneManager::prepareRender2 (0x033027b4 on USA v304, 0x030792fc on base v16)
	// MUST NEVER be in the Level-1 resim-skip table. Skipping it defers draining/freeing the
	// per-frame 20B scene-registration std::list (0x03340b7c -> 0x03341674), causing a use-after-free
	// 0xC0000005 dereferencing vtable+0x9c in 0x0372faac on the next rendered frame after an 8f resim burst.
	void TestPrepareRender2ExcludedFromLevel1Hooks()
	{
		const auto l1 = RollbackGameOpt::GetSmash4UsaV304Level1Descs();
		HRTT_CHECK(!l1.empty());
		for (const auto& desc : l1)
		{
			HRTT_CHECK(desc.pc != 0x033027b4u); // SceneManager::prepareRender2 (deferred queue UAF)
			HRTT_CHECK(desc.pc != 0x028FA184u); // BattleUiManager::update (Sudden Death TIME! banner)
			HRTT_CHECK(desc.pc != 0u);
			HRTT_CHECK(desc.label != nullptr && desc.label[0] != '\0');
			HRTT_CHECK(desc.sig4[0] != 0u || desc.sig4[1] != 0u || desc.sig4[2] != 0u || desc.sig4[3] != 0u);
		}
		const auto baseL1 = RollbackGameOpt::GetSmash4UsaBaseLevel1Descs();
		HRTT_CHECK(!baseL1.empty());
		for (const auto& desc : baseL1)
		{
			HRTT_CHECK(desc.pc != 0x030792fcu); // USA Base v16 SceneManager::prepareRender2
			HRTT_CHECK(desc.pc != 0u);
			HRTT_CHECK(desc.label != nullptr && desc.label[0] != '\0');
		}
		std::printf("[OK] TestPrepareRender2ExcludedFromLevel1Hooks (v304=%zu, base=%zu L1 hooks verified)\n", l1.size(), baseL1.size());
	}

	// Regression #2: WiiuNetAdapter::StepSession MUST NOT silently drop a rollback plan when
	// plan.stalled == true && plan.need_rollback == true && plan.step_count > 0!
	// Reproduces 3P high-RTT stall (P0 stalled on slow P2 while P1 delivers a mispredicted input).
	void TestStepSessionPreservesRollbackWhileStalled()
	{
		constexpr int kNumPlayers = 3;
		constexpr int kDelay = 1;
		constexpr int kMaxRollback = 8;

		std::array<Rollback::WiiuNetAdapter, kNumPlayers> peers;
		std::array<uint16_t, kNumPlayers> ports{};
		for (int s = 0; s < kNumPlayers; ++s)
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = 0x36000001u;
			cfg.localSlot = s;
			cfg.numPlayers = kNumPlayers;
			cfg.localDelay = kDelay;
			cfg.maxRollback = kMaxRollback;
			cfg.gcMode = true;
			cfg.enableEarlyInputs = false;
			cfg.disconnectTimeoutUs = 5'000'000ull;
			std::string err;
			HRTT_CHECK(peers[s].OpenSocket(cfg, err));
			ports[s] = peers[s].BoundPort();
			HRTT_CHECK(ports[s] != 0u);
		}
		for (int s = 0; s < kNumPlayers; ++s)
		{
			for (int other = 0; other < kNumPlayers; ++other)
			{
				if (other == s) continue;
				wiiunet::PeerEndpoint ep{};
				ep.slot = other;
				ep.host = "127.0.0.1";
				ep.port = ports[other];
				std::string err;
				HRTT_CHECK(peers[s].SetPeer(ep, err));
			}
		}

		std::array<bool, kNumPlayers> hsOk{};
		std::array<std::thread, kNumPlayers> hsThreads;
		for (int s = 0; s < kNumPlayers; ++s)
		{
			hsThreads[s] = std::thread([&, s] {
				std::string err;
				hsOk[s] = peers[s].CompleteHandshake(err);
			});
		}
		for (auto& t : hsThreads) t.join();
		for (int s = 0; s < kNumPlayers; ++s)
			HRTT_CHECK(hsOk[s]);

		struct SimPeer
		{
			uint64_t state = 0x123456789ABCDEF0ULL;
			std::unordered_map<int32_t, uint64_t> history;
			int loadCount = 0;
			int stalledRollbackReturns = 0;

			SimPeer() { history[0] = state; }
		};
		std::array<SimPeer, kNumPlayers> sims;

		auto runStep = [&](int s, const Rollback::PadInput& in, uint64_t nowUs, bool blocking) -> bool {
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			const int32_t frameBefore = peers[s].CurrentFrame();
			const uint64_t simBefore = peers[s].AdapterStats().framesSimulated;
			auto onLoad = [&](int32_t target) -> bool {
				auto it = sims[s].history.find(target);
				if (it == sims[s].history.end())
					return false;
				sims[s].state = it->second;
				sims[s].loadCount++;
				return true;
			};
			const bool ok = peers[s].StepSession(in, nowUs, onLoad, ops, blocking);
			if (!ok)
				return false;
			if (peers[s].CurrentFrame() == frameBefore && !ops.empty() && ops.front().rollingBack)
			{
				sims[s].stalledRollbackReturns++;
				// Critical invariant: pure-resim return while stalled MUST NOT increment framesSimulated!
				HRTT_CHECK(peers[s].AdapterStats().framesSimulated == simBefore);
			}
			for (const auto& op : ops)
			{
				sims[s].state = MixState(sims[s].state, op.frame, kNumPlayers, op.inputs);
				sims[s].history[op.saveFrame] = sims[s].state;
			}
			return true;
		};

		// Phase A: Advance all 3 peers cleanly through frame 5 with neutral inputs so conf >= 4.
		uint64_t tUs = Rollback::WiiuNetAdapter::NowUs();
		for (int f = 0; f < 6; ++f)
		{
			tUs += 16683ull;
			for (int s = 0; s < kNumPlayers; ++s)
			{
				Rollback::PadInput neutral{};
				neutral.hasRawGC = true;
				neutral.rawGC = GameCube::PadStatus::Neutral();
				HRTT_CHECK(runStep(s, neutral, tUs, true));
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			for (int s = 0; s < kNumPlayers; ++s)
				peers[s].PollNetwork(tUs);
		}

		// Phase B: Freeze P2 (simulating 360ms RTT lag spike on P2) while P0 runs ahead to the
		// exact rollback ceiling (current_frame - conf == maxRollback + 1 = 9) predicting P1=neutral!
		const int32_t p2FrozenFrame = peers[2].CurrentFrame();
		int stepsAhead = 0;
		while (stepsAhead < kMaxRollback + 4)
		{
			tUs += 16683ull;
			Rollback::PadInput p0In = MakeCombatInput(0, peers[0].CurrentFrame());
			if (!runStep(0, p0In, tUs, /*blocking=*/false))
				break; // P0 just hit the rollback wall!
			stepsAhead++;
		}
		HRTT_CHECK(peers[0].CurrentFrame() > p2FrozenFrame + 5);

		// Now P1 steps forward with ACTIVE COMBAT INPUTS (mispredicting P0's neutral prediction for P1!)
		// while P2 is STILL frozen so P0 remains stalled at the rollback wall!
		for (int k = 0; k < 4; ++k)
		{
			tUs += 16683ull;
			Rollback::PadInput p1In = MakeCombatInput(1, peers[1].CurrentFrame() + 10);
			(void)runStep(1, p1In, tUs, /*blocking=*/false);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));

		// P0 calls StepSession while STILL stalled on P2: P1's mispredicted inputs arrive!
		// Before fix: StepSession ignored plan.stalled && plan.need_rollback, dropping P1's rollback forever!
		tUs += 16683ull;
		Rollback::PadInput p0Hold = MakeCombatInput(0, peers[0].CurrentFrame());
		const bool returnedDuringStall = runStep(0, p0Hold, tUs, /*blocking=*/false);
		HRTT_CHECK(returnedDuringStall);
		HRTT_CHECK(sims[0].stalledRollbackReturns >= 1);

		// Phase C: Unfreeze P2 with NEUTRAL inputs (so P2 causes zero mispredictions on P0, meaning
		// ONLY P1's rollback-during-stall fix keeps P0 converged with P1/P2!) and advance all 3 to frame 30.
		for (int iter = 0; iter < 600; ++iter)
		{
			tUs += 5000ull;
			bool allDone = true;
			for (int s = 0; s < kNumPlayers; ++s)
			{
				peers[s].PollNetwork(tUs);
				if (peers[s].CurrentFrame() < 30)
				{
					allDone = false;
					Rollback::PadInput in{};
					if (s == 2)
					{
						in.hasRawGC = true;
						in.rawGC = GameCube::PadStatus::Neutral();
					}
					else
					{
						in = MakeCombatInput(s, peers[s].CurrentFrame());
					}
					(void)runStep(s, in, tUs, /*blocking=*/false);
				}
			}
			if (allDone && peers[0].ConfirmedFrame() >= 29 && peers[1].ConfirmedFrame() >= 29 && peers[2].ConfirmedFrame() >= 29)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		// Flush any trailing rollbacks on all 3 peers
		for (int pass = 0; pass < 4; ++pass)
		{
			tUs += 2000ull;
			for (int s = 0; s < kNumPlayers; ++s)
			{
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				auto onLoad = [&](int32_t target) -> bool {
					auto it = sims[s].history.find(target);
					if (it == sims[s].history.end()) return false;
					sims[s].state = it->second;
					return true;
				};
				if (peers[s].FlushPendingRollback(tUs, onLoad, ops))
				{
					for (const auto& op : ops)
					{
						sims[s].state = MixState(sims[s].state, op.frame, kNumPlayers, op.inputs);
						sims[s].history[op.saveFrame] = sims[s].state;
					}
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		const int32_t checkFrame = std::min({peers[0].ConfirmedFrame(), peers[1].ConfirmedFrame(), peers[2].ConfirmedFrame(), 25});
		HRTT_CHECK(checkFrame >= 20);
		HRTT_CHECK(sims[0].history.count(checkFrame) == 1);
		HRTT_CHECK(sims[1].history.count(checkFrame) == 1);
		HRTT_CHECK(sims[2].history.count(checkFrame) == 1);
		if (sims[0].history.count(checkFrame) && sims[1].history.count(checkFrame) && sims[2].history.count(checkFrame))
		{
			const uint64_t h0 = sims[0].history[checkFrame];
			const uint64_t h1 = sims[1].history[checkFrame];
			const uint64_t h2 = sims[2].history[checkFrame];
			if (h0 != h1 || h1 != h2)
			{
				std::fprintf(stderr, "[FAIL] 3P state divergence at frame %d: h0=0x%016llx h1=0x%016llx h2=0x%016llx\n",
				             checkFrame,
				             static_cast<unsigned long long>(h0),
				             static_cast<unsigned long long>(h1),
				             static_cast<unsigned long long>(h2));
			}
			HRTT_CHECK(h0 == h1);
			HRTT_CHECK(h1 == h2);
		}
		for (int s = 0; s < kNumPlayers; ++s)
		{
			HRTT_CHECK(peers[s].AdapterStats().framesSimulated == static_cast<uint64_t>(peers[s].CurrentFrame()));
			peers[s].Shutdown();
		}
		std::printf("[OK] TestStepSessionPreservesRollbackWhileStalled (stalledRollbacks=%d, checkFrame=%d)\n",
		            sims[0].stalledRollbackReturns, checkFrame);
	}

	// Regression #3: 2P 360ms RTT (180ms one-way) + 15ms jitter + 1% loss, inputDelay=1f, maxRollback=8
	// relentless active combat input soak through WiiuNetAdapter.
	void Test2P360msRttActiveCombatSoak()
	{
		constexpr int kDelay = 1;
		constexpr int kMaxRollback = 8;
		constexpr int kTargetFrames = 180;

		Rollback::WiiuNetAdapter p0, p1;
		auto makeCfg = [&](int slot, uint32_t seed) {
			Rollback::WiiuNetConfig cfg{};
			cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = 0x36000002u;
			cfg.localSlot = slot;
			cfg.numPlayers = 2;
			cfg.localDelay = kDelay;
			cfg.maxRollback = kMaxRollback;
			cfg.gcMode = true;
			cfg.enableEarlyInputs = true;
			cfg.disconnectTimeoutUs = 7'000'000ull;
			cfg.impairment.enabled = true;
			cfg.impairment.rtt_ms = 360.0f;
			cfg.impairment.jitter_ms = 15.0f;
			cfg.impairment.loss_pct = 1.0f;
			cfg.impairment.seed = seed;
			return cfg;
		};

		std::string err0, err1;
		HRTT_CHECK(p0.OpenSocket(makeCfg(0, 101u), err0));
		HRTT_CHECK(p1.OpenSocket(makeCfg(1, 202u), err1));
		HRTT_CHECK(p0.SetPeer(wiiunet::PeerEndpoint{1, "127.0.0.1", p1.BoundPort()}, err0));
		HRTT_CHECK(p1.SetPeer(wiiunet::PeerEndpoint{0, "127.0.0.1", p0.BoundPort()}, err1));

		bool ok0 = false, ok1 = false;
		std::thread t0([&] { ok0 = p0.CompleteHandshake(err0); });
		std::thread t1([&] { ok1 = p1.CompleteHandshake(err1); });
		t0.join();
		t1.join();
		HRTT_CHECK(ok0 && ok1);

		struct SimState
		{
			uint64_t val = 0xCAFEBABE13370001ULL;
			std::unordered_map<int32_t, uint64_t> hist;
			int32_t lastSubmittedChk = -1;
			SimState() { hist[0] = val; }
		};
		SimState s0, s1;

		auto flushConfirmedChk = [&](Rollback::WiiuNetAdapter& a, SimState& st, uint64_t nowUs) {
			const int32_t cf = a.ConfirmedFrame();
			while (st.lastSubmittedChk + 1 <= cf)
			{
				const int32_t f = st.lastSubmittedChk + 1;
				auto it = st.hist.find(f + 1);
				if (it == st.hist.end())
					break;
				a.SubmitFrameChecksum(f, it->second, static_cast<uint32_t>(it->second ^ (it->second >> 32)), nowUs);
				st.lastSubmittedChk = f;
			}
		};

		auto stepPeer = [&](Rollback::WiiuNetAdapter& a, SimState& st, int slot, uint64_t nowUs) {
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			auto onLoad = [&](int32_t target) -> bool {
				auto it = st.hist.find(target);
				if (it == st.hist.end()) return false;
				st.val = it->second;
				return true;
			};
			if (a.StepSession(MakeCombatInput(slot, a.CurrentFrame()), nowUs, onLoad, ops, /*blocking=*/false))
			{
				for (const auto& op : ops)
				{
					st.val = MixState(st.val, op.frame, 2, op.inputs);
					st.hist[op.saveFrame] = st.val;
				}
				flushConfirmedChk(a, st, nowUs);
			}
		};

		// Simulate virtual wall clock advancing in 4ms increments so 180 frames at 360ms RTT finishes in <100ms real time!
		uint64_t vNow = Rollback::WiiuNetAdapter::NowUs();
		for (int tick = 0; tick < 6000; ++tick)
		{
			vNow += 4000ull; // +4ms virtual time
			p0.PollNetwork(vNow);
			p1.PollNetwork(vNow);
			if ((tick % 4) == 0)
			{
				if (p0.CurrentFrame() < kTargetFrames) stepPeer(p0, s0, 0, vNow);
				if (p1.CurrentFrame() < kTargetFrames) stepPeer(p1, s1, 1, vNow);
			}
			if (p0.ConfirmedFrame() >= kTargetFrames - 1 && p1.ConfirmedFrame() >= kTargetFrames - 1)
				break;
		}

		// Drain any final rollback on both peers
		for (int k = 0; k < 200; ++k)
		{
			vNow += 4000ull;
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			auto flushPeer = [&](Rollback::WiiuNetAdapter& a, SimState& st) {
				auto onLoad = [&](int32_t target) -> bool {
					auto it = st.hist.find(target);
					if (it == st.hist.end()) return false;
					st.val = it->second;
					return true;
				};
				if (a.FlushPendingRollback(vNow, onLoad, ops))
				{
					for (const auto& op : ops)
					{
						st.val = MixState(st.val, op.frame, 2, op.inputs);
						st.hist[op.saveFrame] = st.val;
					}
				}
			};
			flushPeer(p0, s0);
			flushPeer(p1, s1);
		}

		const auto st0 = p0.AdapterStats();
		const auto st1 = p1.AdapterStats();
		HRTT_CHECK(!p0.IsDisconnected());
		HRTT_CHECK(!p1.IsDisconnected());
		HRTT_CHECK(p0.CurrentFrame() >= kTargetFrames);
		HRTT_CHECK(p1.CurrentFrame() >= kTargetFrames);
		HRTT_CHECK(st0.rollbacksTriggered >= 15u);
		HRTT_CHECK(st0.maxRollbackDepth <= static_cast<uint64_t>(kMaxRollback));
		HRTT_CHECK(st0.desyncsDetected == 0u);
		HRTT_CHECK(st1.desyncsDetected == 0u);
		HRTT_CHECK(st0.framesSimulated == static_cast<uint64_t>(p0.CurrentFrame()));
		HRTT_CHECK(st1.framesSimulated == static_cast<uint64_t>(p1.CurrentFrame()));

		const int32_t cf = std::min({p0.ConfirmedFrame(), p1.ConfirmedFrame(), kTargetFrames - 1});
		HRTT_CHECK(cf >= kTargetFrames - 1);
		HRTT_CHECK(s0.hist[cf] == s1.hist[cf]);

		std::printf("[OK] Test2P360msRttActiveCombatSoak (frames=%d/%d, conf=%d, rb=%llu/%llu, maxD=%llu/%llu, desync=0)\n",
		            p0.CurrentFrame(), p1.CurrentFrame(), cf,
		            static_cast<unsigned long long>(st0.rollbacksTriggered),
		            static_cast<unsigned long long>(st1.rollbacksTriggered),
		            static_cast<unsigned long long>(st0.maxRollbackDepth),
		            static_cast<unsigned long long>(st1.maxRollbackDepth));
		p0.Shutdown();
		p1.Shutdown();
	}

	// Regression #4: Loopback auto-bind & dual-stack/LAN RelayPeerTarget config in WiiuNetAdapter.
	void TestLoopbackAutoBindAndRelayTargetConfig()
	{
		auto setEnv = [](const char* k, const char* v) {
#if defined(_WIN32)
			_putenv_s(k, v ? v : "");
#else
			if (v && v[0]) setenv(k, v, 1);
			else unsetenv(k);
#endif
		};
		auto getEnv = [](const char* k) -> std::string {
#if defined(_WIN32)
			char* raw = nullptr;
			size_t len = 0u;
			if (_dupenv_s(&raw, &len, k) != 0 || !raw) return {};
			std::string out(raw);
			std::free(raw);
			return out;
#else
			const char* raw = std::getenv(k);
			return raw ? std::string(raw) : std::string();
#endif
		};
		const std::string savedFg = getEnv("FORGLORY_LOOPBACK_BIND");
		const std::string savedFour = getEnv("FOURGLORY_LOOPBACK_BIND");
		const std::string savedSm4 = getEnv("SM4SHNET_LOOPBACK_BIND");
		setEnv("FORGLORY_LOOPBACK_BIND", "");
		setEnv("FOURGLORY_LOOPBACK_BIND", "");
		setEnv("SM4SHNET_LOOPBACK_BIND", "");

		// Explicit loopback peers with wildcard bindHost -> auto-binds 127.0.0.1 (zero firewall prompt).
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.bindHost = "0.0.0.0";
			cfg.peers.push_back(wiiunet::PeerEndpoint{1, "127.0.0.1", 40001u});
			HRTT_CHECK(Rollback::ResolveEffectiveBindHost(cfg) == "127.0.0.1");
		}
		// Loopback relay + loopback IPv6 peer -> auto-binds 127.0.0.1.
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.bindHost = "0.0.0.0";
			cfg.relayHost = "localhost";
			cfg.relayPort = 40002u;
			wiiunet::RelayPeerTarget tgt{};
			tgt.slot = 1;
			tgt.external_host = "127.0.0.1";
			tgt.external_port = 40003u;
			tgt.ipv6_host = "::1";
			tgt.ipv6_port = 40004u;
			cfg.relayPeerTargets.push_back(tgt);
			HRTT_CHECK(Rollback::ResolveEffectiveBindHost(cfg) == "127.0.0.1");
		}
		// Any WAN peer or WAN relay -> stays on 0.0.0.0 when FORGLORY_LOOPBACK_BIND is unset.
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.bindHost = "0.0.0.0";
			cfg.relayHost = "45.32.222.10";
			cfg.relayPort = 40010u;
			wiiunet::RelayPeerTarget tgt{};
			tgt.slot = 1;
			tgt.external_host = "203.0.113.5";
			tgt.external_port = 50000u;
			tgt.lan_host = "192.168.1.25";
			tgt.lan_port = 50000u;
			tgt.ipv6_host = "2001:db8::42";
			tgt.ipv6_port = 50001u;
			cfg.relayPeerTargets.push_back(tgt);
			HRTT_CHECK(Rollback::ResolveEffectiveBindHost(cfg) == "0.0.0.0");

			// FORGLORY_LOOPBACK_BIND=1 forces 127.0.0.1 even for WAN targets.
			setEnv("FORGLORY_LOOPBACK_BIND", "1");
			HRTT_CHECK(Rollback::ResolveEffectiveBindHost(cfg) == "127.0.0.1");
			setEnv("FORGLORY_LOOPBACK_BIND", "");
		}
		// Explicit non-wildcard bindHost is always preserved.
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.bindHost = "127.0.0.2";
			cfg.relayHost = "45.32.222.10";
			cfg.relayPort = 40010u;
			HRTT_CHECK(Rollback::ResolveEffectiveBindHost(cfg) == "127.0.0.2");
		}
		// OpenSocket with loopback relayPeerTargets + relayHost binds 127.0.0.1 and starts RelayClient cleanly.
		{
			Rollback::WiiuNetAdapter adapter;
			Rollback::WiiuNetConfig cfg{};
			cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = 0x36000004u;
			cfg.localSlot = 0;
			cfg.numPlayers = 2;
			cfg.bindHost = "0.0.0.0";
			cfg.relayHost = "127.0.0.1";
			cfg.relayPort = 41999u;
			cfg.relayToken = 0x1122334455667788ULL;
			cfg.connectToken = 0x8877665544332211ULL;
			cfg.mmObservedIpv4Be = 0x7F000001u;
			cfg.mmObservedPort = 42000u;
			wiiunet::RelayPeerTarget tgt{};
			tgt.slot = 1;
			tgt.external_host = "127.0.0.1";
			tgt.external_port = 42001u;
			tgt.lan_host = "127.0.0.1";
			tgt.lan_port = 42001u;
			tgt.ipv6_host = "::1";
			tgt.ipv6_port = 42002u;
			cfg.relayPeerTargets.push_back(tgt);
			std::string err;
			HRTT_CHECK(adapter.OpenSocket(cfg, err));
			HRTT_CHECK(adapter.EffectiveBindHost() == "127.0.0.1");
			HRTT_CHECK(adapter.BoundPort() != 0u);
			adapter.Shutdown();
		}

		setEnv("FORGLORY_LOOPBACK_BIND", savedFg.c_str());
		setEnv("FOURGLORY_LOOPBACK_BIND", savedFour.c_str());
		setEnv("SM4SHNET_LOOPBACK_BIND", savedSm4.c_str());
		std::printf("[OK] TestLoopbackAutoBindAndRelayTargetConfig\n");
	}
}

int main()
{
	TestPrepareRender2ExcludedFromLevel1Hooks();
	TestStepSessionPreservesRollbackWhileStalled();
	Test2P360msRttActiveCombatSoak();
	TestLoopbackAutoBindAndRelayTargetConfig();
	if (g_failures > 0)
	{
		std::fprintf(stderr, "FAILED (%d assertion failures)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuRollbackHighRttRegressionTest SUITES PASSED!\n");
	return 0;
}
