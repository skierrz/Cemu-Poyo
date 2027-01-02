#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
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
		bool foundDrawSubmitB = false;
		for (const auto& desc : l1)
		{
			HRTT_CHECK(desc.pc != 0x033027b4u); // SceneManager::prepareRender2 (deferred queue UAF)
			HRTT_CHECK(desc.pc != 0x028FA184u); // BattleUiManager::update (Sudden Death TIME! banner)
			HRTT_CHECK(desc.pc != 0x02BF3C68u); // BattleObjectManager::updateVisuals (SwingBone FighterModel+0xF1 rewind #319)
			HRTT_CHECK(desc.pc != 0u);
			HRTT_CHECK(desc.label != nullptr && desc.label[0] != '\0');
			HRTT_CHECK(desc.sig4[0] != 0u || desc.sig4[1] != 0u || desc.sig4[2] != 0u || desc.sig4[3] != 0u);
			if (desc.pc == 0x036DF03Cu)
			{
				foundDrawSubmitB = true;
				// Verified retail USA v304 prologue at 0x036DF03C: stmw r27, 0x1c(r1) = 0xbf61001c
				HRTT_CHECK(desc.sig4[0] == 0x9421ffd0u);
				HRTT_CHECK(desc.sig4[1] == 0xbf61001cu);
				HRTT_CHECK(desc.sig4[2] == 0x7c0802a6u);
				HRTT_CHECK(desc.sig4[3] == 0x7c9f2378u);
			}
		}
		HRTT_CHECK(foundDrawSubmitB);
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

	// Regression #5 (Fix 1A): Pre-Frame-0 HPAD disconnect blackout guard in GameCubeAdapter.
	// Once CompleteHandshake sets IsNetConnected()=true during LaunchingMatch and before
	// StepSession() delivers Frame 0 (!anyRollbackGC), active GC slots must report Connected
	// Neutral() rather than disconnected ports so guest PadManager never unbinds slot 0/1.
	void TestGameCubeAdapterPreFrameZeroConnectedNeutral()
	{
		// 1. Pre-Frame-0 2P GC match: IsNetConnected && IsGameplayRollbackEligible, !IsSessionRunning
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = Rollback::FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/false,
				/*isNetConnected=*/true,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x03u,
				/*gcModeSlotMask=*/0x03u,
				ports);
			HRTT_CHECK(blocked);
			HRTT_CHECK(ports[0].IsConnected() && ports[0] == GameCube::PadStatus::Neutral());
			HRTT_CHECK(ports[1].IsConnected() && ports[1] == GameCube::PadStatus::Neutral());
			HRTT_CHECK(!ports[2].IsConnected());
			HRTT_CHECK(!ports[3].IsConnected());
		}

		// 2. Active 4P GC Room rollback before first net op
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = Rollback::FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/true,
				/*isNetConnected=*/true,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x0Fu,
				/*gcModeSlotMask=*/0x0Fu,
				ports);
			HRTT_CHECK(blocked);
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
				HRTT_CHECK(ports[p].IsConnected() && ports[p] == GameCube::PadStatus::Neutral());
		}

		// 3. Mixed-controller match (P0=VPAD, P1=GC): only slot 1 gets Connected Neutral()
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = Rollback::FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/false,
				/*isNetConnected=*/true,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x03u,
				/*gcModeSlotMask=*/0x02u,
				ports);
			HRTT_CHECK(blocked);
			HRTT_CHECK(!ports[0].IsConnected());
			HRTT_CHECK(ports[1].IsConnected() && ports[1] == GameCube::PadStatus::Neutral());
			HRTT_CHECK(!ports[2].IsConnected());
			HRTT_CHECK(!ports[3].IsConnected());
		}

		// 4. KPAD/VPAD-only online match (gcModeSlotMask=0): all GC ports stay disconnected
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = Rollback::FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/true,
				/*isNetConnected=*/true,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x03u,
				/*gcModeSlotMask=*/0x00u,
				ports);
			HRTT_CHECK(blocked);
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
				HRTT_CHECK(!ports[p].IsConnected());
		}

		// 5. Offline / CSS / Menus (!IsSessionRunning && !IsNetConnected): do NOT short-circuit host USB
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = Rollback::FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/false,
				/*isNetConnected=*/false,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x03u,
				/*gcModeSlotMask=*/0x03u,
				ports);
			HRTT_CHECK(!blocked);
		}

		// 6. Local offline self-test (IsSessionRunning && !IsNetConnected): short-circuit, ports disconnected
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = Rollback::FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/true,
				/*isNetConnected=*/false,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x03u,
				/*gcModeSlotMask=*/0x03u,
				ports);
			HRTT_CHECK(blocked);
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
				HRTT_CHECK(!ports[p].IsConnected());
		}

		std::printf("[OK] TestGameCubeAdapterPreFrameZeroConnectedNeutral\n");
	}

	// Regression #6 (Fix 1B): Live KPAD channels must be suppressed during GC-mode rollback
	// so Pro/Classic pads never leak into guest PadManager, while offline and KPAD-mode online stay untouched.
	void TestKpadSuppressionDuringGcRollback()
	{
		// Pre-Frame-0 GC-mode online LaunchingMatch -> suppress live host KPAD
		HRTT_CHECK(Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/false,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));

		// Active GC-mode online InMatchRollback -> suppress live host KPAD
		HRTT_CHECK(Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));

		// Offline gameplay / CSS / PracticeScene (!isNetConnected) -> NEVER suppress
		HRTT_CHECK(!Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/false,
			/*isNetConnected=*/false,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));
		HRTT_CHECK(!Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/false,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));

		// KPAD-mode online play (!isGcMode) -> NEVER suppress
		HRTT_CHECK(!Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/false,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));

		// Virtual or active rollback KPAD channel (even in mixed GC/KPAD session) -> NEVER suppress
		HRTT_CHECK(!Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/true,
			/*hasRollbackInput=*/false));
		HRTT_CHECK(!Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/true));

		std::printf("[OK] TestKpadSuppressionDuringGcRollback\n");
	}

	// Regression #7 (Fix 2.1 + smooth startup HardTimeSync): HardTimeSync fires ONLY on
	// frame % 15 == 0 in [1..120], caps every single tick to <= 1 extra frame (<= 33.4 ms),
	// deduplicates per frame, and flushes AdvantageWindow so stale 1-RTT feedback cannot
	// trigger back-to-back startup freeze storms.
	void TestHardTimeSyncIntervalDedupAndAdvantageFlush()
	{
		wiiunet::SessionConfig cfg0{};
		cfg0.session_id = 0x77001122u;
		cfg0.num_players = 2;
		cfg0.local_slot = 0;
		cfg0.local_delay = 2;
		cfg0.max_rollback = 8;
		cfg0.input_size = wiiunet::smash4::kSmash4InputSize;
		cfg0.enable_time_sync = true;

		wiiunet::SessionConfig cfg1 = cfg0;
		cfg1.local_slot = 1;

		wiiunet::RollbackSession s0(cfg0);
		wiiunet::RollbackSession s1(cfg1);

		Rollback::PadInput neutralPad{};
		neutralPad.hasRawGC = true;
		neutralPad.rawGC = GameCube::PadStatus::Neutral();
		const wiiunet::InputBlob neutral = Rollback::PackPadInputToWiiuNetBlob(
			neutralPad, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, /*gcMode=*/true);
		std::array<wiiunet::FixedDatagram, 64> wire{};

		auto deliver = [&](wiiunet::RollbackSession& src, wiiunet::RollbackSession& dst, uint64_t nowUs) {
			const size_t n = src.poll_outgoing(wire);
			for (size_t i = 0; i < n; ++i)
			{
				if (wire[i].target_slot == dst.config().local_slot || wire[i].target_slot < 0)
					(void)dst.on_packet_received(std::span<const uint8_t>(wire[i].bytes.data(), wire[i].len), nowUs);
			}
		};

		auto stepOne = [&](wiiunet::RollbackSession& s, uint64_t nowUs) {
			s.submit_local_input(neutral, nowUs);
			(void)s.plan_step(nowUs, /*allow_advance=*/true);
		};

		uint64_t nowUs = 1'000'000ull;
		// Establish 4-frame lead on s0 over s1 right from startup.
		for (int i = 0; i < 4; ++i)
		{
			nowUs += 16683ull;
			stepOne(s0, nowUs);
			deliver(s0, s1, nowUs);
		}

		int firedNonBoundary = 0;
		int firedBoundaryCount = 0;
		int maxStallReturned = 0;
		bool sawFrame15Fire = false;
		bool sawFrame30Fire = false;
		bool sawFrame30DedupZero = false;
		bool sawFrame30AdvFlushed = false;
		bool sawFrame31Zero = false;
		bool sawFrame60Fire = false;
		bool sawPost120Zero = false;

		for (int step = 0; step < 150; ++step)
		{
			nowUs += 16683ull;
			stepOne(s1, nowUs);
			deliver(s1, s0, nowUs);
			stepOne(s0, nowUs);
			deliver(s0, s1, nowUs);

			const int32_t f = s0.current_frame();
			const int stall1 = s0.recommended_hard_sync_stall_frames();
			maxStallReturned = std::max(maxStallReturned, stall1);
			if (f > 0 && f <= 120 && (f % 15) != 0)
			{
				if (stall1 != 0)
					++firedNonBoundary;
				if (f == 31 && stall1 == 0)
					sawFrame31Zero = true;
			}
			else if (f > 0 && f <= 120 && (f % 15) == 0)
			{
				if (stall1 == 1)
				{
					++firedBoundaryCount;
					if (f == 15)
						sawFrame15Fire = true;
					if (f == 30)
					{
						sawFrame30Fire = true;
						// AdvantageWindow must be flushed immediately when HardTimeSync fires!
						if (s0.frames_ahead() == 0.0f && s0.recommended_pace_delta_us() == 0)
							sawFrame30AdvFlushed = true;
						// Per-frame dedup: calling again on the exact same frame must return 0!
						if (s0.recommended_hard_sync_stall_frames() == 0)
							sawFrame30DedupZero = true;
					}
					if (f == 60)
					{
						sawFrame60Fire = true;
						HRTT_CHECK(s0.recommended_hard_sync_stall_frames() == 0);
						HRTT_CHECK(s0.frames_ahead() == 0.0f);
					}
				}
			}
			else if (f == 150)
			{
				if (stall1 == 0)
					sawPost120Zero = true;
			}
		}

		HRTT_CHECK(firedNonBoundary == 0);
		HRTT_CHECK(maxStallReturned == 1);
		HRTT_CHECK(sawFrame15Fire);
		HRTT_CHECK(sawFrame30Fire);
		HRTT_CHECK(sawFrame30DedupZero);
		HRTT_CHECK(sawFrame30AdvFlushed);
		HRTT_CHECK(sawFrame31Zero);
		HRTT_CHECK(sawFrame60Fire);
		HRTT_CHECK(sawPost120Zero);
		HRTT_CHECK(firedBoundaryCount >= 4 && firedBoundaryCount <= 8);

		// Reset must clear last_hard_sync_frame_ so a rematch can sync again at frame 15.
		s0.reset(cfg0);
		s1.reset(cfg1);
		for (int i = 0; i < 4; ++i)
		{
			nowUs += 16683ull;
			stepOne(s0, nowUs);
			deliver(s0, s1, nowUs);
		}
		bool sawRematchFrame15Fire = false;
		for (int step = 0; step < 20; ++step)
		{
			nowUs += 16683ull;
			stepOne(s1, nowUs);
			deliver(s1, s0, nowUs);
			stepOne(s0, nowUs);
			deliver(s0, s1, nowUs);
			if (s0.current_frame() == 15 && s0.recommended_hard_sync_stall_frames() == 1)
				sawRematchFrame15Fire = true;
		}
		HRTT_CHECK(sawRematchFrame15Fire);

		std::printf("[OK] TestHardTimeSyncIntervalDedupAndAdvantageFlush (nonBoundary=%d, boundaries=%d, maxStall=%d)\n",
		            firedNonBoundary, firedBoundaryCount, maxStallReturned);
	}

	// Regression #8 (Fix 2.2): Split true stalled frames (stallWaits) vs 1ms poll iterations (stallPolls).
	void TestStallFramesVsStallPollsSplit()
	{
		Rollback::WiiuNetAdapter p0, p1;
		auto makeCfg = [](int slot) {
			Rollback::WiiuNetConfig cfg{};
			cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = 0x36000008u;
			cfg.localSlot = slot;
			cfg.numPlayers = 2;
			cfg.localDelay = 1;
			cfg.maxRollback = 4;
			cfg.gcMode = true;
			cfg.enableEarlyInputs = false;
			cfg.disconnectTimeoutUs = 5'000'000ull;
			return cfg;
		};
		std::string err0, err1;
		HRTT_CHECK(p0.OpenSocket(makeCfg(0), err0));
		HRTT_CHECK(p1.OpenSocket(makeCfg(1), err1));
		HRTT_CHECK(p0.SetPeer(wiiunet::PeerEndpoint{1, "127.0.0.1", p1.BoundPort()}, err0));
		HRTT_CHECK(p1.SetPeer(wiiunet::PeerEndpoint{0, "127.0.0.1", p0.BoundPort()}, err1));

		bool ok0 = false, ok1 = false;
		std::thread t0([&] { ok0 = p0.CompleteHandshake(err0); });
		std::thread t1([&] { ok1 = p1.CompleteHandshake(err1); });
		t0.join();
		t1.join();
		HRTT_CHECK(ok0 && ok1);

		Rollback::PadInput neutral{};
		neutral.hasRawGC = true;
		neutral.rawGC = GameCube::PadStatus::Neutral();
		std::vector<Rollback::WiiuNetAdvanceOp> ops;

		// Advance both peers through frame 2 so handshake/frame-0 barrier is complete.
		uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
		for (int f = 0; f < 3; ++f)
		{
			nowUs += 16683ull;
			HRTT_CHECK(p0.StepSession(neutral, nowUs, nullptr, ops, true));
			HRTT_CHECK(p1.StepSession(neutral, nowUs, nullptr, ops, true));
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			p0.PollNetwork(nowUs);
			p1.PollNetwork(nowUs);
		}

		// Run P0 right up to the rollback wall (non-blocking) while P1 stays paused.
		while (p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, /*blockingWait=*/false))
		{
		}

		// Now issue ONE blocking StepSession on P0 while P1 waits ~25ms before sending its next frame.
		// P0 will spin multiple 1ms wait_readable(1) polls for this SINGLE stalled frame.
		std::thread unblocker([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			std::vector<Rollback::WiiuNetAdvanceOp> p1Ops;
			for (int k = 0; k < 4; ++k)
			{
				(void)p1.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), nullptr, p1Ops, /*blockingWait=*/false);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		});
		const bool unblocked = p0.StepSession(neutral, Rollback::WiiuNetAdapter::NowUs(), nullptr, ops, /*blockingWait=*/true);
		unblocker.join();
		HRTT_CHECK(unblocked);

		const auto st = p0.AdapterStats();
		HRTT_CHECK(st.stallWaits == 1u);
		HRTT_CHECK(st.stallPolls > st.stallWaits);
		std::printf("[OK] TestStallFramesVsStallPollsSplit (stallWaits=%llu, stallPolls=%llu)\n",
		            static_cast<unsigned long long>(st.stallWaits),
		            static_cast<unsigned long long>(st.stallPolls));
		p0.Shutdown();
		p1.Shutdown();
	}

	// Regression #9 (Fix 2.3 + #616): AutoDelayProfile physics-aligned curve with 3.0ms
	// live-jitter headroom floor (+6ms min margin) and 35ms steps up to kMaxInputDelayFrames (6f).
	void TestAutoDelayHighPingCurve()
	{
		using ForGloryOnline::AutoDelayProfile;
		using ForGloryOnline::ComputeEffectiveLocalDelay;
		using ForGloryOnline::DelayMode;

		// Normal curve (effRtt = rtt + 2*max(jit, 3.0): <50 -> 1f, <85 -> 2f, <120 -> 3f, <155 -> 4f, <190 -> 5f, >=190 -> 6f).
		// With 0ms probe jitter (6ms headroom floor): <44 -> 1f, 44..78.9 -> 2f, 79..113.9 -> 3f, 114..148.9 -> 4f, 149..183.9 -> 5f, >=184 -> 6f.
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 43.9f, 0.0f, 1) == 1);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 44.0f, 0.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 78.9f, 0.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 79.0f, 0.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 113.9f, 0.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 114.0f, 0.0f, 1) == 4);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 148.9f, 0.0f, 1) == 4);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 149.0f, 0.0f, 1) == 5);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 183.9f, 0.0f, 1) == 5);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 184.0f, 0.0f, 1) == 6);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 185.0f, 5.0f, 1) == 6);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 400.0f, 0.0f, 1) == 6);

		// Smooth curve (<35 -> 1f, <70 -> 2f, <105 -> 3f, <140 -> 4f, <175 -> 5f, >=175 -> 6f).
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 28.9f, 0.0f, 1) == 1);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 29.0f, 0.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 63.9f, 0.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 64.0f, 0.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 98.9f, 0.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 99.0f, 0.0f, 1) == 4);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 133.9f, 0.0f, 1) == 4);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 134.0f, 0.0f, 1) == 5);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 168.9f, 0.0f, 1) == 5);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 169.0f, 0.0f, 1) == 6);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 400.0f, 0.0f, 1) == 6);

		// Hostile floats remain safely clamped.
		const float qnan = std::numeric_limits<float>::quiet_NaN();
		const float inf = std::numeric_limits<float>::infinity();
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, qnan, 0.0f, 2) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, inf, 0.0f, 2) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, -inf, 0.0f, 2) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 185.0f, qnan, 1) == 6);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 185.0f, inf, 1) == 6);

		std::printf("[OK] TestAutoDelayHighPingCurve\n");
	}

	// Regression #10 (#669): WiiuNetAdapter::StepSession records local mapped VPAD hold at the
	// exact rollback targetSimFrame = current_frame + local_delay matching remote GC wire delivery
	// across delay = 0, 1, 3, 8 (zero 1..D frame early LRAS divergence).
	void TestDelayedLocalMappedLrasAlignmentAcrossDelays()
	{
		constexpr uint32_t kVpadLras = 0x8000u | 0x0008u | 0x0020u | 0x0010u; // A | START | L | R
		constexpr uint16_t kGcLras =
			GameCube::BTN_A | GameCube::BTN_START | GameCube::BTN_L | GameCube::BTN_R;

		for (int delay : { 0, 1, 3, 8 })
		{
			Rollback::ResetDelayedLocalMappedVpadHold();
			Rollback::WiiuNetAdapter p0, p1;
			auto makeCfg = [delay](int slot) {
				Rollback::WiiuNetConfig cfg{};
				cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				cfg.sessionId = 0x36000100u + static_cast<uint32_t>(delay);
				cfg.localSlot = slot;
				cfg.numPlayers = 2;
				cfg.localDelay = delay;
				cfg.maxRollback = 8;
				cfg.gcMode = true;
				cfg.enableEarlyInputs = false;
				cfg.disconnectTimeoutUs = 5'000'000ull;
				return cfg;
			};
			std::string err0, err1;
			HRTT_CHECK(p0.OpenSocket(makeCfg(0), err0));
			HRTT_CHECK(p1.OpenSocket(makeCfg(1), err1));
			HRTT_CHECK(p0.SetPeer(wiiunet::PeerEndpoint{1, "127.0.0.1", p1.BoundPort()}, err0));
			HRTT_CHECK(p1.SetPeer(wiiunet::PeerEndpoint{0, "127.0.0.1", p0.BoundPort()}, err1));

			bool ok0 = false, ok1 = false;
			std::thread t0([&] { ok0 = p0.CompleteHandshake(err0); });
			std::thread t1([&] { ok1 = p1.CompleteHandshake(err1); });
			t0.join();
			t1.join();
			HRTT_CHECK(ok0 && ok1);

			constexpr int kStartSample = 10;
			const int expectedFirstLrasFrame = kStartSample + delay;
			int firstRingLrasFrame = -1;
			int firstP0WireLrasFrame = -1;
			int firstP1WireLrasFrame = -1;
			std::unordered_map<int, uint32_t> recordedP0Ring;

			Rollback::PadInput neutral{};
			neutral.hasRawGC = true;
			neutral.rawGC = GameCube::PadStatus::Neutral();

			for (int f = 0; f <= expectedFirstLrasFrame + 16; ++f)
			{
				Rollback::PadInput in0 = neutral;
				if (f >= kStartSample)
				{
					in0.rawGC.buttons = kGcLras;
					in0.rawMappedVpadButtons = kVpadLras;
				}
				std::vector<Rollback::WiiuNetAdvanceOp> ops0, ops1;
				const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
				// Step p0 (local mapped controller) and verify the exact delayed ring slot written.
				HRTT_CHECK(p0.StepSession(in0, nowUs, nullptr, ops0, /*blockingWait=*/false));
				const uint64_t targetFrame = static_cast<uint64_t>(f + delay);
				const uint32_t ringAtTarget = Rollback::GetDelayedLocalMappedVpadHold(targetFrame);
				recordedP0Ring[static_cast<int>(targetFrame)] = ringAtTarget;
				HRTT_CHECK(ringAtTarget == in0.rawMappedVpadButtons);
				if (firstRingLrasFrame < 0 && ringAtTarget == kVpadLras)
					firstRingLrasFrame = static_cast<int>(targetFrame);

				for (const auto& op : ops0)
				{
					const uint32_t delayedAtOp = recordedP0Ring.count(op.frame) ? recordedP0Ring[op.frame] : 0u;
					const bool wireHasLras = (op.gcInputs[0].buttons & kGcLras) == kGcLras;
					const bool ringHasLras = (delayedAtOp == kVpadLras);
					HRTT_CHECK(wireHasLras == ringHasLras);
					if (firstP0WireLrasFrame < 0 && wireHasLras)
						firstP0WireLrasFrame = op.frame;
				}

				HRTT_CHECK(p1.StepSession(neutral, nowUs, nullptr, ops1, /*blockingWait=*/false));
				for (const auto& op : ops1)
				{
					if (firstP1WireLrasFrame < 0 && (op.gcInputs[0].buttons & kGcLras) == kGcLras)
						firstP1WireLrasFrame = op.frame;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}

			HRTT_CHECK(firstRingLrasFrame == expectedFirstLrasFrame);
			HRTT_CHECK(firstP0WireLrasFrame == expectedFirstLrasFrame);
			HRTT_CHECK(firstP1WireLrasFrame == expectedFirstLrasFrame);
			p0.Shutdown();
			p1.Shutdown();
		}

		// P1-A regression: stalled retry / stalled resim-only duplicate StepSession at the same
		// current_frame_ MUST NOT overwrite the already-accepted DelayedLocalMappedVpadRing entry
		// (matching submit_local_input's target_frame > last_local_submitted_frame_ rule).
		for (bool firstAcceptedHasLras : { false, true })
		{
			constexpr int kStallDelay = 1;
			constexpr int kStallMaxRollback = 4;
			Rollback::ResetDelayedLocalMappedVpadHold();
			Rollback::WiiuNetAdapter p0, p1;
			auto makeCfg = [&](int slot) {
				Rollback::WiiuNetConfig cfg{};
				cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				cfg.sessionId = firstAcceptedHasLras ? 0x36000202u : 0x36000201u;
				cfg.localSlot = slot;
				cfg.numPlayers = 2;
				cfg.localDelay = kStallDelay;
				cfg.maxRollback = kStallMaxRollback;
				cfg.gcMode = true;
				cfg.enableEarlyInputs = false;
				cfg.disconnectTimeoutUs = 5'000'000ull;
				return cfg;
			};
			std::string err0, err1;
			HRTT_CHECK(p0.OpenSocket(makeCfg(0), err0));
			HRTT_CHECK(p1.OpenSocket(makeCfg(1), err1));
			HRTT_CHECK(p0.SetPeer(wiiunet::PeerEndpoint{1, "127.0.0.1", p1.BoundPort()}, err0));
			HRTT_CHECK(p1.SetPeer(wiiunet::PeerEndpoint{0, "127.0.0.1", p0.BoundPort()}, err1));

			bool ok0 = false, ok1 = false;
			std::thread t0([&] { ok0 = p0.CompleteHandshake(err0); });
			std::thread t1([&] { ok1 = p1.CompleteHandshake(err1); });
			t0.join();
			t1.join();
			HRTT_CHECK(ok0 && ok1);

			Rollback::PadInput neutral{};
			neutral.hasRawGC = true;
			neutral.rawGC = GameCube::PadStatus::Neutral();

			Rollback::PadInput lras = neutral;
			lras.rawGC.buttons = kGcLras;
			lras.rawMappedVpadButtons = kVpadLras;

			std::vector<Rollback::WiiuNetAdvanceOp> ops0, ops1;
			uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			for (int f = 0; f < 3; ++f)
			{
				nowUs += 16683ull;
				HRTT_CHECK(p0.StepSession(neutral, nowUs, nullptr, ops0, /*blockingWait=*/true));
				HRTT_CHECK(p1.StepSession(neutral, nowUs, nullptr, ops1, /*blockingWait=*/true));
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				p0.PollNetwork(nowUs);
				p1.PollNetwork(nowUs);
			}

			// Freeze p1 and run p0 up to the rollback wall using firstInput so the stalled frame
			// accepts firstInput into both RollbackSession and DelayedLocalMappedVpadRing.
			const Rollback::PadInput& firstInput = firstAcceptedHasLras ? lras : neutral;
			const Rollback::PadInput& duplicateInput = firstAcceptedHasLras ? neutral : lras;
			const uint32_t expectedRing = firstInput.rawMappedVpadButtons;

			bool hitStall = false;
			for (int guard = 0; guard < kStallMaxRollback + 8; ++guard)
			{
				nowUs += 16683ull;
				if (!p0.StepSession(firstInput, nowUs, nullptr, ops0, /*blockingWait=*/false))
				{
					hitStall = true;
					break;
				}
			}
			HRTT_CHECK(hitStall);
			const int32_t stalledFrame = p0.CurrentFrame();
			const uint64_t stalledTargetFrame = static_cast<uint64_t>(stalledFrame + kStallDelay);
			HRTT_CHECK(Rollback::GetDelayedLocalMappedVpadHold(stalledTargetFrame) == expectedRing);

			// Duplicate StepSession at the exact same stalledFrame with opposite LRAS state
			// MUST NOT overwrite DelayedLocalMappedVpadRing[stalledTargetFrame].
			nowUs += 16683ull;
			const bool retryAdvanced = p0.StepSession(duplicateInput, nowUs, nullptr, ops0, /*blockingWait=*/false);
			HRTT_CHECK(!retryAdvanced);
			HRTT_CHECK(p0.CurrentFrame() == stalledFrame);
			HRTT_CHECK(Rollback::GetDelayedLocalMappedVpadHold(stalledTargetFrame) == expectedRing);

			// Unblock p1 and verify the wire/local GC input actually executed at stalledTargetFrame
			// matches DelayedLocalMappedVpadRing[stalledTargetFrame].
			bool verifiedExecutedFrame = false;
			for (int iter = 0; iter < 40 && !verifiedExecutedFrame; ++iter)
			{
				nowUs += 16683ull;
				(void)p1.StepSession(neutral, nowUs, nullptr, ops1, /*blockingWait=*/false);
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				p0.PollNetwork(nowUs);
				if (p0.StepSession(neutral, nowUs, nullptr, ops0, /*blockingWait=*/false))
				{
					for (const auto& op : ops0)
					{
						if (static_cast<uint64_t>(op.frame) == stalledTargetFrame)
						{
							const bool wireHasLras = (op.gcInputs[0].buttons & kGcLras) == kGcLras;
							const bool ringHasLras = (Rollback::GetDelayedLocalMappedVpadHold(stalledTargetFrame) == kVpadLras);
							HRTT_CHECK(wireHasLras == firstAcceptedHasLras);
							HRTT_CHECK(ringHasLras == wireHasLras);
							verifiedExecutedFrame = true;
						}
					}
				}
			}
			HRTT_CHECK(verifiedExecutedFrame);
			p0.Shutdown();
			p1.Shutdown();
		}

		Rollback::ResetDelayedLocalMappedVpadHold();
		std::printf("[OK] TestDelayedLocalMappedLrasAlignmentAcrossDelays (delays 0, 1, 3, 8 + stalled duplicate guard)\n");
	}

	// Regression #11 (#616): Auto Input Delay borderline RTT + live-jitter headroom.
	// - Borderline 47ms RTT with quiet 0.8ms pre-match probe MUST pick 2f (not 1f).
	// - Borderline 91ms RTT MUST pick 3f (not 2f).
	// - Crisp LAN / low-ping 15-30ms + low jitter MUST stay 1f.
	// - High-jitter links MUST promote cleanly.
	// - Manual / Fixed 0..6f overrides MUST stay untouched regardless of RTT/jitter.
	// - Exhaustive property invariants: monotonicity in RTT and jitter, strict profile ordering
	//   1 <= Aggressive <= Normal <= Smooth <= 6, and adjacent profile gap <= 1f.
	void TestBug616AutoDelayBorderlineAndJitterHeadroom()
	{
		using ForGloryOnline::AutoDelayProfile;
		using ForGloryOnline::ComputeEffectiveLocalDelay;
		using ForGloryOnline::DelayMode;

		// #616 exact forensic cases:
		// 620225381:g1 (47ms RTT, 0.8ms idle pre-match jitter -> in-match rose to 3.8ms) -> 2f (not 1f)
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 47.0f, 0.8f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 47.0f, 0.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 47.0f, 3.8f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 44.0f, 0.8f, 1) == 2);

		// 620225526:g1/g2 (91ms RTT -> 2f caused 45-48% rollbacks) -> 3f (not 2f)
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 91.0f, 0.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 91.0f, 0.8f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 91.0f, 3.5f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 85.0f, 1.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 79.0f, 0.8f, 1) == 3);

		// Crisp LAN / low-ping 15-30ms + low jitter MUST remain 1f (never sluggish at 2f).
		for (float rtt : { 5.0f, 10.0f, 15.0f, 20.0f, 25.0f, 30.0f, 35.0f, 40.0f })
		{
			HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, rtt, 0.5f, 1) == 1);
			HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, rtt, 2.0f, 1) == 1);
		}
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 30.0f, 3.0f, 1) == 1);

		// High-jitter promotion across tiers.
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 25.0f, 13.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 30.0f, 10.0f, 1) == 2);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 60.0f, 15.0f, 1) == 3);
		HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 95.0f, 15.0f, 1) == 4);

		// Manual / Fixed override (0..6f) completely untouched across all RTTs & jitter.
		for (int fixed = 0; fixed <= 6; ++fixed)
		{
			for (float rtt : { 10.0f, 47.0f, 91.0f, 180.0f, 350.0f })
			{
				HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, fixed, rtt, 0.8f, 2) == fixed);
				HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Aggressive, fixed, rtt, 25.0f, 2) == fixed);
				HRTT_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Smooth, fixed, rtt, 25.0f, 2) == fixed);
			}
		}

		// Property invariants over dense (rtt, jitter, numPlayers) grid:
		// 1) Bounds: 1 <= delay <= 6 for all Auto profiles with valid RTT.
		// 2) Ordering: Aggressive <= Normal <= Smooth, with adjacent spread <= 1f.
		// 3) Monotonicity: non-decreasing in RTT and non-decreasing in jitter.
		int reached[7] = {};
		for (int np : { 2, 3, 4 })
		{
			for (int j = 0; j <= 40; j += 2)
			{
				int prevAgg = 1, prevNorm = 1, prevSmooth = 1;
				for (int r = 1; r <= 260; r += 2)
				{
					const float rtt = static_cast<float>(r);
					const float jit = static_cast<float>(j);
					const int dAgg = ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, rtt, jit, 1, np);
					const int dNorm = ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, rtt, jit, 1, np);
					const int dSmooth = ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, rtt, jit, 1, np);
					HRTT_CHECK(dAgg >= 1 && dAgg <= 6);
					HRTT_CHECK(dNorm >= 1 && dNorm <= 6);
					HRTT_CHECK(dSmooth >= 1 && dSmooth <= 6);
					HRTT_CHECK(dAgg <= dNorm && dNorm <= dSmooth);
					HRTT_CHECK((dNorm - dAgg) <= 1 && (dSmooth - dNorm) <= 1);
					HRTT_CHECK(dAgg >= prevAgg && dNorm >= prevNorm && dSmooth >= prevSmooth);
					prevAgg = dAgg;
					prevNorm = dNorm;
					prevSmooth = dSmooth;
					if (np == 2)
						++reached[dNorm];
				}
			}
			for (int r = 5; r <= 220; r += 5)
			{
				int prevNorm = 1;
				for (int j = 0; j <= 40; j += 1)
				{
					const int dNorm = ComputeEffectiveLocalDelay(
						DelayMode::Auto, AutoDelayProfile::Normal, 2,
						static_cast<float>(r), static_cast<float>(j), 1, np);
					HRTT_CHECK(dNorm >= prevNorm);
					prevNorm = dNorm;
				}
			}
		}
		// Reachability counter: Normal must exercise every delay tier 1..6 across the sweep.
		for (int tier = 1; tier <= 6; ++tier)
			HRTT_CHECK(reached[tier] > 0);

		// ComputeEffectiveRttMs headroom floor verification (quiet idle probe vs live jitter).
		HRTT_CHECK(ForGloryOnline::ComputeEffectiveRttMs(47.0f, 0.8f) == 53.0f);
		HRTT_CHECK(ForGloryOnline::ComputeEffectiveRttMs(47.0f, 3.0f) == 53.0f);
		HRTT_CHECK(ForGloryOnline::ComputeEffectiveRttMs(47.0f, 3.8f) > 54.5f &&
		           ForGloryOnline::ComputeEffectiveRttMs(47.0f, 3.8f) < 54.7f);
		HRTT_CHECK(ForGloryOnline::ComputeEffectiveRttMs(91.0f, 0.0f) == 97.0f);

		std::printf("[OK] TestBug616AutoDelayBorderlineAndJitterHeadroom\n");
	}
}

int main()
{
	TestPrepareRender2ExcludedFromLevel1Hooks();
	TestStepSessionPreservesRollbackWhileStalled();
	Test2P360msRttActiveCombatSoak();
	TestLoopbackAutoBindAndRelayTargetConfig();
	TestGameCubeAdapterPreFrameZeroConnectedNeutral();
	TestKpadSuppressionDuringGcRollback();
	TestHardTimeSyncIntervalDedupAndAdvantageFlush();
	TestStallFramesVsStallPollsSplit();
	TestAutoDelayHighPingCurve();
	TestDelayedLocalMappedLrasAlignmentAcrossDelays();
	TestBug616AutoDelayBorderlineAndJitterHeadroom();
	if (g_failures > 0)
	{
		std::fprintf(stderr, "FAILED (%d assertion failures)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuRollbackHighRttRegressionTest SUITES PASSED!\n");
	return 0;
}
