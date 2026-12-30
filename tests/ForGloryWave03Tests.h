#pragma once

// Exhaustive headless unit tests for Wave 0.3 Cemu-Poyo ForGlory deliverables:
//   1. OfflineInputDelay ("Match Online Delay", 0..6f, 0f zero-overhead fast path,
//      BrawlOnline bug #638 nearest-neighbor monotonic ring, VPAD/KPAD edge coherence,
//      GC disconnect flush, online suppression, input-delay.json IPC)
//   2. BrawlOnline 2v2 Teams Room stage banning (team-captain resolution, non-captain
//      observer isolation, "S4T2" wire codec, 4-player Bo3 DSR & sync across slots 0..3)
//   3. CemuVfsHost + CemuOverlayHost adapter (VFS path sanitization, GX2 detile param
//      guards & linear/swizzle extraction, strict two-phase Vulkan texture contract,
//      and real ImGui ImDrawList AddImage/AddRectFilled/AddRect/AddText submission)

#include "Cafe/Online/ForGlory/ForGloryOnline.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#if defined(FORGLORY_WAVE03_WITH_HOST_ADAPTER)
#include "Cafe/Online/ForGlory/ForGlorySmash4HostAdapter.h"
#include "smash4_online/plugins/ranked_sss_plugin.h"
#include "smash4_online/vfs_assets.h"
#include <imgui.h>
#endif

#if defined(FORGLORY_WAVE03_WITH_CORE_BACKEND)
#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/DesyncReportWriter.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include <picojson.h>
#endif

namespace ForGloryWave03Tests
{
	inline void FailCheck(const char* expr, const char* file, int line)
	{
		std::fprintf(stderr, "FAIL: %s at %s:%d\n", expr, file, line);
		std::exit(1);
	}

#define W03_CHECK(cond)                                                     \
	do                                                                      \
	{                                                                       \
		if (!(cond))                                                        \
			::ForGloryWave03Tests::FailCheck(#cond, __FILE__, __LINE__);    \
	} while (false)

	inline void RunOfflineInputDelayUnitTests()
	{
		using namespace ForGloryOnline;

		// 1a. Default disabled -> 0f.
		{
			const auto cfg = ResolveOfflineDelayPolicy("", "");
			W03_CHECK(!cfg.enabled);
			W03_CHECK(!cfg.matchOnlineDelay);
			W03_CHECK(cfg.explicitFrames == 0);
			DelayPolicyConfig onPol{ DelayMode::Fixed, AutoDelayProfile::Normal, 3 };
			OfflineDelayRuntimeState rt{};
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, rt) == 0);
		}

		// 1b. Explicit 0..6f clamping (negative -> 0f, >6 -> 6f).
		{
			const auto c0 = ResolveOfflineDelayPolicy("0", "");
			W03_CHECK(!c0.enabled && c0.explicitFrames == 0);
			const auto c3 = ResolveOfflineDelayPolicy("3", "");
			W03_CHECK(c3.enabled && !c3.matchOnlineDelay && c3.explicitFrames == 3);
			const auto c9 = ResolveOfflineDelayPolicy("99", "");
			W03_CHECK(c9.enabled && c9.explicitFrames == 6);
			const auto cNeg = ResolveOfflineDelayPolicy("-4", "");
			W03_CHECK(!cNeg.enabled && cNeg.explicitFrames == 0);
		}

		// 1c. Match Online Delay parity across Fixed 0..6f and Auto profiles + lastOnlineDelay.
		{
			const auto m1 = ResolveOfflineDelayPolicy("match", "");
			W03_CHECK(m1.enabled && m1.matchOnlineDelay);
			const auto m2 = ResolveOfflineDelayPolicy("", "1");
			W03_CHECK(m2.enabled && m2.matchOnlineDelay);
			const auto m3 = ResolveOfflineDelayPolicy("true", "");
			W03_CHECK(m3.enabled && m3.matchOnlineDelay);
			const auto mOff = ResolveOfflineDelayPolicy("off", "1");
			W03_CHECK(!mOff.enabled && !mOff.matchOnlineDelay);

			const auto mZeroAndMatch = ResolveOfflineDelayPolicy("0", "1");
			W03_CHECK(mZeroAndMatch.enabled && mZeroAndMatch.matchOnlineDelay);

			OfflineDelayRuntimeState offlineRt{};
			offlineRt.inOfflineMatch = true;
			for (int f = 0; f <= 6; ++f)
			{
				DelayPolicyConfig fixedPol{ DelayMode::Fixed, AutoDelayProfile::Normal, f };
				W03_CHECK(ComputeEffectiveOfflineDelayFrames(m1, fixedPol, 5, offlineRt) == f);
			}
			// Auto mode without prior online match: ProfileUsualDelayFrames (1f Aggressive/Normal, 2f Smooth; NEVER 3f!).
			W03_CHECK(ProfileUsualDelayFrames(AutoDelayProfile::Normal) == 1);
			W03_CHECK(ProfileUsualDelayFrames(AutoDelayProfile::Aggressive) == 1);
			W03_CHECK(ProfileUsualDelayFrames(AutoDelayProfile::Smooth) == 2);
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(
				m1, DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Normal, 2 }, std::nullopt, offlineRt) == 1);
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(
				m1, DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Aggressive, 2 }, std::nullopt, offlineRt) == 1);
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(
				m1, DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Smooth, 2 }, std::nullopt, offlineRt) == 2);
			// Auto mode with last online match delay -> matches last online delay (clamped 0..6).
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(
				m1, DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Normal, 2 }, 4, offlineRt) == 4);
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(
				m1, DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Normal, 2 }, 9, offlineRt) == 6);
		}

		// 1d. Online & Menu/CSS suppression: drops strictly to 0f outside active offline matches
		//     (Menus/CSS/Title where inOfflineMatch == false) OR under ANY online/rollback/replay state.
		{
			const auto cfg = ResolveOfflineDelayPolicy("4", "");
			DelayPolicyConfig onPol{ DelayMode::Fixed, AutoDelayProfile::Normal, 4 };
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, OfflineDelayRuntimeState{}) == 0);
			W03_CHECK(IsOfflineMatchGameplayScene("MeleeScene"));
			W03_CHECK(IsOfflineMatchGameplayScene("TrainingScene"));
			W03_CHECK(IsOfflineMatchGameplayScene("MeleeTrainingScene"));
			W03_CHECK(!IsOfflineMatchGameplayScene("CharacterSelectNormalScene"));
			W03_CHECK(!IsOfflineMatchGameplayScene("MenuSequenceScene"));
			W03_CHECK(!IsOfflineMatchGameplayScene("StageSelectScene"));
			W03_CHECK(!IsOfflineMatchGameplayScene("Boot"));

			OfflineDelayRuntimeState matchRt{};
			matchRt.inOfflineMatch = true;
			W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, matchRt) == 4);
			{
				OfflineDelayRuntimeState rt = matchRt; rt.rollbackActive = true;
				W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, rt) == 0);
			}
			{
				OfflineDelayRuntimeState rt = matchRt; rt.inOnlineSession = true;
				W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, rt) == 0);
			}
			{
				OfflineDelayRuntimeState rt = matchRt; rt.searching = true;
				W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, rt) == 0);
			}
			{
				OfflineDelayRuntimeState rt = matchRt; rt.inOnlineMenuOrRoom = true;
				W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, rt) == 0);
			}
			{
				OfflineDelayRuntimeState rt = matchRt; rt.replayPlayback = true;
				W03_CHECK(ComputeEffectiveOfflineDelayFrames(cfg, onPol, std::nullopt, rt) == 0);
			}
			// Reported online inputDelay.current for game-status.json: null offline, clamped int online.
			W03_CHECK(!ResolveReportedOnlineInputDelayForStatus(false, 1).has_value());
			W03_CHECK(!ResolveReportedOnlineInputDelayForStatus(false, 2).has_value());
			W03_CHECK(ResolveReportedOnlineInputDelayForStatus(true, 1) == std::optional<int>(1));
			W03_CHECK(ResolveReportedOnlineInputDelayForStatus(true, 9) == std::optional<int>(6));
		}

		// 1e. OfflineInputDelayRing: exact 0f fast-path and exact 1..6f frame determinism.
		{
			OfflineInputDelayRing<uint32_t, 64u> ring;
			for (uint64_t f = 0; f < 10; ++f)
			{
				const auto r = ring.TakeAtFrame(f, 0u, static_cast<uint32_t>(100u + f));
				W03_CHECK(r.sample == static_cast<uint32_t>(100u + f));
				W03_CHECK(ring.Count() == 0u);
			}

			for (uint32_t d = 1u; d <= 6u; ++d)
			{
				ring.Clear();
				for (uint64_t f = 0; f < 20; ++f)
				{
					const uint32_t inVal = static_cast<uint32_t>(1000u + f);
					const auto r = ring.TakeAtFrame(f, d, inVal);
					const uint32_t expected = (f < d) ? 1000u : static_cast<uint32_t>(1000u + (f - d));
					W03_CHECK(r.sample == expected);
				}
			}
		}

		// 1f. BrawlOnline bug #638 jittered-timestamp nearest-neighbor stability:
		// 60 Hz reads with +/-1500 us jitter MUST deliver every frame's input monotonically
		// with zero skipped frames and zero duplicate emissions after warmup.
		{
			OfflineInputDelayRing<uint32_t, 512u> ring;
			constexpr uint64_t kFieldUs = 16667ull;
			constexpr uint64_t kStaleUs = 500000ull;
			constexpr int64_t kJitterUs[8] = { 0, 900, -700, 1200, -1100, 500, -400, 800 };
			constexpr uint32_t kDelay = 3u;
			uint32_t prevOut = 0u;
			for (uint32_t f = 0u; f < 40u; ++f)
			{
				const uint64_t nowUs = 1000000ull + static_cast<uint64_t>(f) * kFieldUs +
				                       static_cast<uint64_t>(kJitterUs[f % 8u]);
				const auto r = ring.TakeAtTick(nowUs, kDelay, kFieldUs, kStaleUs, f + 1u);
				if (f >= kDelay)
				{
					W03_CHECK(r.sample == (f - kDelay + 1u));
					W03_CHECK(r.sample > prevOut);
					if (f == kDelay)
						W03_CHECK(!r.advanced); // Warmup already held frame-0 sample
					else
						W03_CHECK(r.advanced);
					prevOut = r.sample;
				}
			}
			// Clock rewind & stale gap reset cleanly.
			const auto rewindRes = ring.TakeAtTick(500000ull, kDelay, kFieldUs, kStaleUs, 777u);
			W03_CHECK(rewindRes.sample == 777u);
			W03_CHECK(ring.Count() == 1u);
			const auto staleRes = ring.TakeAtTick(500000ull + kStaleUs + 10000ull, kDelay, kFieldUs, kStaleUs, 888u);
			W03_CHECK(staleRes.sample == 888u);
			W03_CHECK(ring.Count() == 1u);
		}

		// 1g. Guest-frame-stepped OfflineInputDelayControllerBank:
		//   - delay == 0 fast path returns false and leaves inputs untouched.
		//   - delay == 2 delays VPAD/KPAD hold/stick by 2 guest frames AND produces coherent edges.
		//   - Same-frame idempotency across 6 repeated VPAD/KPAD polls (zero double-push/double-edge).
		//   - GC port disconnect clears ring immediately (no stale ghost input on reconnect).
		{
			OfflineInputDelayControllerBank bank;
			uint32_t h = 0x8000u, t = 0x8000u, rel = 0u;
			float lx = 0.5f, ly = -0.25f, rx = 0.0f, ry = 0.0f;
			W03_CHECK(!bank.ApplyVpadAtFrame(0, 0u, 0ull, h, t, rel, lx, ly, rx, ry));
			W03_CHECK(h == 0x8000u && t == 0x8000u && rel == 0u && lx == 0.5f && ly == -0.25f);

			// Press A on guestFrame 2, release on guestFrame 3, polling 6x per frame (like vpad.cpp).
			const uint32_t seqHold[7] = { 0u, 0u, 0x8000u, 0u, 0u, 0u, 0u };
			uint32_t outHold[7]{};
			uint32_t outTrig[7]{};
			uint32_t outRel[7]{};
			for (uint64_t f = 0; f < 7u; ++f)
			{
				for (int rep = 0; rep < 6; ++rep)
				{
					uint32_t fh = seqHold[f], ft = 0u, fr = 0u;
					float flx = static_cast<float>(f) * 0.1f, fly = 0.0f, frx = 0.0f, fry = 0.0f;
					W03_CHECK(bank.ApplyVpadAtFrame(0, 2u, f, fh, ft, fr, flx, fly, frx, fry));
					if (rep == 0)
					{
						outHold[f] = fh;
						outTrig[f] = ft;
						outRel[f] = fr;
					}
					else
					{
						// Repeat reads in the same guestFrame stay idempotent with zero duplicate edges.
						W03_CHECK(fh == outHold[f]);
						W03_CHECK(ft == 0u && fr == 0u);
					}
				}
			}
			W03_CHECK(outHold[2] == 0u && outTrig[2] == 0u);
			W03_CHECK(outHold[3] == 0u && outTrig[3] == 0u);
			W03_CHECK(outHold[4] == 0x8000u && outTrig[4] == 0x8000u && outRel[4] == 0u);
			W03_CHECK(outHold[5] == 0u && outTrig[5] == 0u && outRel[5] == 0x8000u);

			// KPAD same-frame idempotency + exact 2f delay.
			for (uint64_t f = 0; f < 7u; ++f)
			{
				for (int rep = 0; rep < 4; ++rep)
				{
					uint32_t kh = seqHold[f], kt = 0u, kr = 0u;
					float klx = 0.0f, kly = 0.0f, krx = 0.0f, kry = 0.0f;
					W03_CHECK(bank.ApplyKpadAtFrame(1, 2u, f, kh, kt, kr, klx, kly, krx, kry));
					if (f == 4u && rep == 0)
						W03_CHECK(kh == 0x8000u && kt == 0x8000u && kr == 0u);
					else if (f == 4u && rep > 0)
						W03_CHECK(kh == 0x8000u && kt == 0u && kr == 0u);
					else if (f == 5u && rep == 0)
						W03_CHECK(kh == 0u && kt == 0u && kr == 0x8000u);
				}
			}

			// GC port disconnect flush test.
			OfflineGcPadSample gp{};
			gp.connected = true;
			gp.buttons = 0x0100u;
			W03_CHECK(bank.ApplyGcPortAtFrame(0, 2u, 10ull, gp));
			gp.connected = false;
			W03_CHECK(!bank.ApplyGcPortAtFrame(0, 2u, 11ull, gp));
			gp.connected = true;
			gp.buttons = 0x0200u;
			W03_CHECK(bank.ApplyGcPortAtFrame(0, 2u, 12ull, gp));
			W03_CHECK(gp.buttons == 0x0200u); // Flushed cleanly, NOT stale 0x0100!
		}

		// 1g-bis. Single-port GC ring isolation: delaying port 0 alone never clobbers port 1's buffered history!
		{
			OfflineInputDelayControllerBank bank;
			OfflineGcPadSample p0a{}; p0a.connected = true; p0a.buttons = 0x0001u;
			OfflineGcPadSample p1a{}; p1a.connected = true; p1a.buttons = 0x0004u;
			W03_CHECK(bank.ApplyGcPortAtFrame(0, 2u, 100ull, p0a));
			W03_CHECK(bank.ApplyGcPortAtFrame(1, 2u, 100ull, p1a));
			OfflineGcPadSample p0b{}; p0b.connected = true; p0b.buttons = 0x0002u;
			W03_CHECK(bank.ApplyGcPortAtFrame(0, 2u, 101ull, p0b));
			OfflineGcPadSample p1b{}; p1b.connected = true; p1b.buttons = 0x0008u;
			W03_CHECK(bank.ApplyGcPortAtFrame(1, 2u, 101ull, p1b));
			// Advancing port 0 without touching port 1 must preserve port 1's 2f delayed sample (0x0004).
			OfflineGcPadSample p0c{}; p0c.connected = true; p0c.buttons = 0x0010u;
			W03_CHECK(bank.ApplyGcPortAtFrame(0, 2u, 102ull, p0c));
			W03_CHECK(p0c.buttons == 0x0001u);
			OfflineGcPadSample p1c{}; p1c.connected = true; p1c.buttons = 0x0020u;
			W03_CHECK(bank.ApplyGcPortAtFrame(1, 2u, 102ull, p1c));
			W03_CHECK(p1c.buttons == 0x0004u);
		}

		// 1g-ter. 1000 Hz 16-sample GC sub-frame burst preservation + 125 Hz TickFunction coexistence
		//         + duplicate HPADRead idempotency + 2000-frame 59.94 Hz zero-drift proof!
		{
			OfflineInputDelayControllerBank bank;
			constexpr uint32_t kDelay = 2u;

			auto makeNeutralBurst = [](uint8_t n, uint8_t stickX = 128u) {
				OfflineGcFramePacket pkt{};
				pkt.connected = true;
				pkt.count = n;
				for (uint8_t i = 0u; i < n; ++i)
				{
					pkt.samples[i].connected = true;
					pkt.samples[i].buttons = 0u;
					pkt.samples[i].stickX = stickX;
				}
				return pkt;
			};

			// Frame 0..1: neutral 16-sample bursts
			for (uint64_t f = 0u; f < 2u; ++f)
			{
				OfflineGcFramePacket pkt = makeNeutralBurst(16u, static_cast<uint8_t>(128u + f));
				W03_CHECK(bank.ApplyGcSubframePacketAtFrame(0, kDelay, f, pkt));
				W03_CHECK(pkt.connected && pkt.count >= 1u);
			}

			// Frame 2: simulate 125 Hz TickFunction single-sample poll BEFORE HPADRead drains the
			// 16-sample 1000 Hz burst containing a 1-ms A-button tap (pressed on samples 3..4, released at 5..15)!
			{
				OfflineGcPadSample tickPoll{};
				tickPoll.connected = true;
				tickPoll.buttons = 0u;
				tickPoll.stickX = 128u;
				W03_CHECK(bank.ApplyGcPortAtFrame(0, kDelay, 2ull, tickPoll));

				OfflineGcFramePacket burst = makeNeutralBurst(16u, 160u);
				burst.samples[3].buttons = 0x0100u; // A pressed at +3ms
				burst.samples[4].buttons = 0x0100u; // A held at +4ms
				burst.samples[5].buttons = 0u;      // A released at +5ms
				burst.samples[15].stickX = 210u;    // Final sub-frame stick pos
				W03_CHECK(bank.ApplyGcSubframePacketAtFrame(0, kDelay, 2ull, burst));
			}

			// Frame 3: neutral burst
			{
				OfflineGcFramePacket pkt = makeNeutralBurst(16u, 128u);
				W03_CHECK(bank.ApplyGcSubframePacketAtFrame(0, kDelay, 3ull, pkt));
				W03_CHECK(pkt.samples[0].buttons == 0u);
			}

			// Frame 4 (2 + kDelay): MUST deliver the ENTIRE intact 16-sample burst from Frame 2!
			{
				OfflineGcFramePacket live = makeNeutralBurst(16u, 128u);
				W03_CHECK(bank.ApplyGcSubframePacketAtFrame(0, kDelay, 4ull, live));
				W03_CHECK(live.connected && live.count == 16u);
				uint16_t prevBtn = 0u;
				uint16_t accumTrig = 0u;
				uint16_t accumRel = 0u;
				for (uint8_t i = 0u; i < live.count; ++i)
				{
					const uint16_t b = live.samples[i].buttons;
					accumTrig |= static_cast<uint16_t>(b & ~prevBtn);
					accumRel |= static_cast<uint16_t>(prevBtn & ~b);
					prevBtn = b;
				}
				W03_CHECK((accumTrig & 0x0100u) != 0u);
				W03_CHECK((accumRel & 0x0100u) != 0u);
				W03_CHECK(live.samples[15].stickX == 210u);

				// A 2nd HPADRead on the SAME guestFrame 4 MUST be idempotent and emit steady tail
				// (count=1, buttons=0, stickX=210) so the 1-ms tap NEVER double-fires!
				OfflineGcFramePacket dup = makeNeutralBurst(4u, 128u);
				W03_CHECK(bank.ApplyGcSubframePacketAtFrame(0, kDelay, 4ull, dup));
				W03_CHECK(dup.connected && dup.count == 1u);
				W03_CHECK(dup.samples[0].buttons == 0u && dup.samples[0].stickX == 210u);
			}

			// 59.94 Hz zero-drift proof across 2,000 consecutive guest frames (~33.37s, well past the
			// old ~17s 60.00 Hz vs 59.94 Hz wall-clock beat): every single frame delivers exact (f - D)!
			bank.ResetAll();
			for (uint64_t f = 0u; f < 2000u; ++f)
			{
				OfflineGcFramePacket pkt = makeNeutralBurst(8u, static_cast<uint8_t>(f & 0xFFu));
				pkt.samples[0].buttons = static_cast<uint16_t>((f + 1u) & 0xFFFFu);
				pkt.samples[7].buttons = static_cast<uint16_t>((f + 1u) & 0xFFFFu);
				W03_CHECK(bank.ApplyGcSubframePacketAtFrame(0, kDelay, f, pkt));
				if (f == kDelay)
				{
					// Frame 0's burst was already delivered on warmup frame 0; frame kDelay holds
					// steady tail (count=1) so frame 0's sub-frame tap edges never double-fire.
					W03_CHECK(pkt.count == 1u);
					W03_CHECK(pkt.samples[0].buttons == 1u);
				}
				else if (f > kDelay)
				{
					const uint16_t expected = static_cast<uint16_t>((f - kDelay + 1u) & 0xFFFFu);
					W03_CHECK(pkt.count == 8u);
					W03_CHECK(pkt.samples[0].buttons == expected);
					W03_CHECK(pkt.samples[7].buttons == expected);
				}
			}
		}

		// 1h. InputDelay IPC payload parser (online + offlineDelay alone + matchOfflineDelay + rejects bad ranges).
		{
			const auto offOnly = ParseInputDelayIpcValues(std::nullopt, 3, std::nullopt);
			W03_CHECK(offOnly.valid && !offOnly.hasOnlineSetting && offOnly.hasOfflineSetting);
			W03_CHECK(offOnly.offlinePolicy.enabled && !offOnly.offlinePolicy.matchOnlineDelay &&
			          offOnly.offlinePolicy.explicitFrames == 3);

			const auto matchOnly = ParseInputDelayIpcValues(std::nullopt, std::nullopt, true);
			W03_CHECK(matchOnly.valid && !matchOnly.hasOnlineSetting && matchOnly.hasOfflineSetting);
			W03_CHECK(matchOnly.offlinePolicy.enabled && matchOnly.offlinePolicy.matchOnlineDelay);

			const auto both = ParseInputDelayIpcValues(-2, 2, std::nullopt);
			W03_CHECK(both.valid && both.hasOnlineSetting && both.hasOfflineSetting);
			W03_CHECK(both.onlinePolicy.mode == DelayMode::Auto && both.onlinePolicy.profile == AutoDelayProfile::Smooth);
			W03_CHECK(both.offlinePolicy.explicitFrames == 2);

			const auto fixedZero = ParseInputDelayIpcValues(-3, 0, std::nullopt);
			W03_CHECK(fixedZero.valid && fixedZero.onlinePolicy.mode == DelayMode::Fixed &&
			          fixedZero.onlinePolicy.fixedFrames == 0 && !fixedZero.offlinePolicy.enabled);

			W03_CHECK(!ParseInputDelayIpcValues(std::nullopt, 10, std::nullopt).valid);
			W03_CHECK(!ParseInputDelayIpcValues(-4, std::nullopt, std::nullopt).valid);
			W03_CHECK(!ParseInputDelayIpcValues(std::nullopt, std::nullopt, std::nullopt).valid);
		}
	}

	inline void RunTeams2v2StageBanningUnitTests()
	{
		using namespace ForGloryOnline;

		// 2a. Valid 2v2 layout: {0, 2} Red vs {1, 3} Blue -> Captains P1 (0) and P2 (1).
		{
			std::array<Teams2v2SeatInput, 4> seats{ {
				{ true, 0u }, { true, 1u }, { true, 0u }, { true, 1u }
			} };
			const auto plan = ResolveTeams2v2StageStrikePlan(seats);
			W03_CHECK(plan.valid);
			W03_CHECK(plan.captainSlot[0] == 0u && plan.captainSlot[1] == 1u);
			W03_CHECK(plan.SideOfSlot(0) == 0 && plan.SideOfSlot(2) == 0);
			W03_CHECK(plan.SideOfSlot(1) == 1 && plan.SideOfSlot(3) == 1);
			W03_CHECK(plan.PartnerSlotOf(0) == 2 && plan.PartnerSlotOf(2) == 0);
			W03_CHECK(plan.PartnerSlotOf(1) == 3 && plan.PartnerSlotOf(3) == 1);
			W03_CHECK(plan.TeamMaskForSide(0u) == 0x05u && plan.TeamMaskForSide(1u) == 0x0Au);

			// Side 0 turn: only Captain 0 acts; teammate 2 is ObserverTeammate; 1 is CaptainWaitingTurn; 3 is ObserverOpponent.
			W03_CHECK(plan.CanSlotActForSide(0, 0u));
			W03_CHECK(!plan.CanSlotActForSide(2, 0u));
			W03_CHECK(!plan.CanSlotActForSide(1, 0u));
			W03_CHECK(!plan.CanSlotActForSide(3, 0u));
			W03_CHECK(plan.RoleForSlot(0, 0u) == Teams2v2Role::CaptainActiveTurn);
			W03_CHECK(plan.RoleForSlot(2, 0u) == Teams2v2Role::ObserverTeammate);
			W03_CHECK(plan.RoleForSlot(1, 0u) == Teams2v2Role::CaptainWaitingTurn);
			W03_CHECK(plan.RoleForSlot(3, 0u) == Teams2v2Role::ObserverOpponent);
			W03_CHECK(plan.FormatStatusPrompt(0, 0u, false, false, 1u) == "Team Red Captain: Strike 1");
			W03_CHECK(plan.FormatStatusPrompt(2, 0u, false, false, 1u) == "Waiting for Team Red Captain to strike 1");
		}

		// 2b. Non-default 2v2 layout: {0, 1} Red vs {2, 3} Blue -> Captains P1 (0) and P3 (2)!
		// Explicitly verifies Team Blue captain at slot 2 (not hardcoded slot 1!).
		{
			std::array<Teams2v2SeatInput, 4> seats{ {
				{ true, 0u }, { true, 0u }, { true, 1u }, { true, 1u }
			} };
			const auto plan = ResolveTeams2v2StageStrikePlan(seats);
			W03_CHECK(plan.valid);
			W03_CHECK(plan.captainSlot[0] == 0u && plan.captainSlot[1] == 2u);
			W03_CHECK(plan.CanSlotActForSide(2, 1u));
			W03_CHECK(!plan.CanSlotActForSide(1, 1u));
			W03_CHECK(!plan.CanSlotActForSide(3, 1u));
			W03_CHECK(plan.TeamMaskForSide(0u) == 0x03u && plan.TeamMaskForSide(1u) == 0x0Cu);

			// Explicit captain override validated against team members (invalid override falls back to lowest slot).
			const auto customCap = ResolveTeams2v2StageStrikePlan(seats, { 1u, 3u });
			W03_CHECK(customCap.valid && customCap.captainSlot[0] == 1u && customCap.captainSlot[1] == 3u);
			const auto badCap = ResolveTeams2v2StageStrikePlan(seats, { 3u, 0u });
			W03_CHECK(badCap.valid && badCap.captainSlot[0] == 0u && badCap.captainSlot[1] == 2u);
		}

		// 2c. Invalid non-2v2 layouts cleanly rejected (3P, 3v1, all-Red, 2P).
		{
			std::array<Teams2v2SeatInput, 4> threeP{ { { true, 0u }, { true, 1u }, { true, 0u }, { false, 1u } } };
			W03_CHECK(!ResolveTeams2v2StageStrikePlan(threeP).valid);
			std::array<Teams2v2SeatInput, 4> threeVsOne{ { { true, 0u }, { true, 0u }, { true, 0u }, { true, 1u } } };
			W03_CHECK(!ResolveTeams2v2StageStrikePlan(threeVsOne).valid);
			std::array<Teams2v2SeatInput, 4> allRed{ { { true, 0u }, { true, 0u }, { true, 0u }, { true, 0u } } };
			W03_CHECK(!ResolveTeams2v2StageStrikePlan(allRed).valid);
		}

		// 2d. "S4T2" 18-byte little-endian sync codec round-trip + hostile input rejection.
		{
			Teams2v2StageSyncPacket in{};
			in.version = 1u;
			in.flags = kTeams2v2SyncFlagIs2v2 | kTeams2v2SyncFlagIsBan | kTeams2v2SyncFlagIsOmega;
			in.gameNumber = 2u;
			in.stepIndex = 1u;
			in.actorSlot = 2u;
			in.actorSide = 1u;
			in.stageId = 41u;
			in.captainSlots = { 0u, 2u };
			in.teamMasks = { 0x03u, 0x0Cu };
			in.actionSequence = 7u;

			std::array<uint8_t, kTeams2v2StageSyncPacketBytes> wire{};
			W03_CHECK(EncodeTeams2v2StageSyncPacket(in, wire));
			Teams2v2StageSyncPacket out{};
			W03_CHECK(DecodeTeams2v2StageSyncPacket(wire.data(), wire.size(), out));
			W03_CHECK(out.version == 1u && out.flags == in.flags && out.gameNumber == 2u &&
			          out.stepIndex == 1u && out.actorSlot == 2u && out.actorSide == 1u &&
			          out.stageId == 41u && out.captainSlots == in.captainSlots &&
			          out.teamMasks == in.teamMasks && out.actionSequence == 7u);

			// Truncated, bad magic, bad version, out-of-range slot rejected fail-closed.
			W03_CHECK(!DecodeTeams2v2StageSyncPacket(wire.data(), wire.size() - 1u, out));
			auto bad = wire;
			bad[0] = 'X';
			W03_CHECK(!DecodeTeams2v2StageSyncPacket(bad.data(), bad.size(), out));
			bad = wire;
			bad[4] = 2u;
			W03_CHECK(!DecodeTeams2v2StageSyncPacket(bad.data(), bad.size(), out));
			bad = wire;
			bad[8] = 4u;
			W03_CHECK(!DecodeTeams2v2StageSyncPacket(bad.data(), bad.size(), out));
		}
	}

#if defined(FORGLORY_WAVE03_WITH_HOST_ADAPTER)
	inline void RunHostAdapterUnitTests()
	{
		using namespace ForGloryOnline::HostAdapter;

		// 3a. VFS path validation & normalization (rejects traversal, NUL, empty; normalizes relative paths).
		{
			std::string norm;
			W03_CHECK(NormalizeAndValidateVfsPath("/vol/content/patch/data/param/ui/ui_stage_db.bin", norm));
			W03_CHECK(norm == "/vol/content/patch/data/param/ui/ui_stage_db.bin");

			W03_CHECK(NormalizeAndValidateVfsPath("patch\\data\\ui\\replace\\chr\\chr_13_mario_01.nut", norm));
			W03_CHECK(norm == "/vol/content/patch/data/ui/replace/chr/chr_13_mario_01.nut");

			W03_CHECK(!NormalizeAndValidateVfsPath("", norm));
			W03_CHECK(!NormalizeAndValidateVfsPath("/vol/content/../save/system_data.bin", norm));
			W03_CHECK(!NormalizeAndValidateVfsPath("patch/../../secret.bin", norm));
			W03_CHECK(!NormalizeAndValidateVfsPath("/etc/passwd", norm));
			const std::string withNul("/vol/content/a\0b", 16u);
			W03_CHECK(!NormalizeAndValidateVfsPath(withNul, norm));
		}

		// 3b. CemuVfsHost injectable backend read_whole / read_slice / linear GX2 detile + hostile guards.
		{
			struct MockVfsState
			{
				std::string lastPath;
				std::vector<uint8_t> blob{ 10u, 20u, 30u, 40u, 50u, 60u, 70u, 80u };
			} mock;

			VfsBackendOps ops{};
			ops.user = &mock;
			ops.readWhole = [](void* u, std::string_view p, std::vector<uint8_t>& out, size_t maxB) -> bool {
				auto* m = static_cast<MockVfsState*>(u);
				m->lastPath = std::string(p);
				if (m->blob.size() > maxB)
					return false;
				out = m->blob;
				return true;
			};
			ops.readSlice = [](void* u, std::string_view p, uint64_t off, uint32_t sz, std::vector<uint8_t>& out) -> bool {
				auto* m = static_cast<MockVfsState*>(u);
				m->lastPath = std::string(p);
				if (off + sz > m->blob.size())
					return false;
				out.assign(m->blob.begin() + static_cast<ptrdiff_t>(off),
				           m->blob.begin() + static_cast<ptrdiff_t>(off + sz));
				return true;
			};

			CemuVfsHost vfs(ops);
			vfs.ConfigurePaths("C:/tmp/online", {}, "C:/tmp/fonts");
			W03_CHECK(vfs.online_dir() == std::filesystem::path("C:/tmp/online"));
			W03_CHECK(vfs.replay_dir() == std::filesystem::path("C:/tmp/online/replays"));
			W03_CHECK(vfs.font_assets_dir() == std::filesystem::path("C:/tmp/fonts"));

			std::vector<uint8_t> data;
			W03_CHECK(vfs.read_whole("patch/data/ui/test.nut", data));
			W03_CHECK(mock.lastPath == "/vol/content/patch/data/ui/test.nut");
			W03_CHECK(data.size() == 8u && data[0] == 10u && data[7] == 80u);
			W03_CHECK(!vfs.read_whole("../evil.bin", data));

			W03_CHECK(vfs.read_slice("/vol/content/dt00", 2u, 4u, data));
			W03_CHECK(data.size() == 4u && data[0] == 30u && data[3] == 60u);
			W03_CHECK(!vfs.read_slice("/vol/content/dt00", UINT64_MAX - 1u, 10u, data)); // overflow guard

			// Linear GX2 detile (pitch > width stride copy) + swizzle extraction + hostile param guards.
			W03_CHECK(ExtractLattePipeSwizzle(0x00000100u) == 1u);
			W03_CHECK(ExtractLatteBankSwizzle(0x00000600u) == 3u);

			smash4_online::Gx2DetileParams dp{};
			dp.width_elems = 2u;
			dp.height_elems = 2u;
			dp.aligned_height_elems = 2u;
			dp.pitch_elems = 4u;
			dp.bpp = 32u;
			dp.tile_mode = 1u; // LINEAR_ALIGNED
			std::vector<uint8_t> src(4u * 2u * 4u, 0u);
			src[0] = 0xAAu; src[4] = 0xBBu; // row 0 pixels 0,1
			src[16] = 0xCCu; src[20] = 0xDDu; // row 1 pixels 0,1
			std::vector<uint8_t> dst(2u * 2u * 4u, 0u);
			W03_CHECK(vfs.detile_gx2_surface(dp, src.data(), src.size(), dst.data(), dst.size()));
			W03_CHECK(dst[0] == 0xAAu && dst[4] == 0xBBu && dst[8] == 0xCCu && dst[12] == 0xDDu);

			// Hostile bpp / dim / tile_mode / undersized buffer rejected fail-closed.
			dp.bpp = 24u;
			W03_CHECK(!vfs.detile_gx2_surface(dp, src.data(), src.size(), dst.data(), dst.size()));
			dp.bpp = 32u;
			dp.tile_mode = 99u;
			W03_CHECK(!vfs.detile_gx2_surface(dp, src.data(), src.size(), dst.data(), dst.size()));
			dp.tile_mode = 1u;
			W03_CHECK(!vfs.detile_gx2_surface(dp, src.data(), src.size(), dst.data(), 4u));
		}

		// 3c. CemuOverlayHost: strict two-phase Vulkan contract + deferred delete + real ImDrawList submission!
		{
			struct MockGpu
			{
				uintptr_t nextId = 1u;
				int creates = 0;
				int destroys = 0;
			} gpu;

			OverlayGpuOps gpuOps{};
			gpuOps.user = &gpu;
			gpuOps.createRgbaTexture = [](void* u, uint32_t, uint32_t, const uint8_t*) -> smash4_online::OverlayTextureId {
				auto* g = static_cast<MockGpu*>(u);
				++g->creates;
				return reinterpret_cast<smash4_online::OverlayTextureId>(g->nextId++);
			};
			gpuOps.destroyTexture = [](void* u, smash4_online::OverlayTextureId) {
				auto* g = static_cast<MockGpu*>(u);
				++g->destroys;
			};

			CemuOverlayHost ov(gpuOps);
			const std::array<uint8_t, 16> px{ 255u, 0u, 0u, 255u };

			// Idle phase: create MUST fail closed!
			W03_CHECK(ov.create_rgba_texture(2u, 2u, px.data()) == nullptr);
			W03_CHECK(ov.RenderPassCreateRejects() == 1u);
			W03_CHECK(gpu.creates == 0);

			// Prepare phase: create succeeds cleanly.
			smash4_online::OverlayTextureId t1 = nullptr;
			smash4_online::OverlayTextureId t2 = nullptr;
			{
				CemuOverlayHost::ScopedPreparePhase prep(ov);
				t1 = ov.create_rgba_texture(2u, 2u, px.data());
				t2 = ov.create_rgba_texture(2u, 2u, px.data());
				W03_CHECK(t1 != nullptr && t2 != nullptr && t1 != t2);
				W03_CHECK(ov.LiveTextureCount() == 2u);
				// Zero-dim or oversized (>4096) rejected cleanly.
				W03_CHECK(ov.create_rgba_texture(0u, 2u, px.data()) == nullptr);
				W03_CHECK(ov.create_rgba_texture(5000u, 2u, px.data()) == nullptr);
			}
			W03_CHECK(gpu.creates == 2 && gpu.destroys == 0);

			// Render phase: create REJECTED, destroy DEFERRED, ImGui AddImage / rect / text submitted cleanly!
			ImGuiContext* ctx = ImGui::CreateContext();
			ImGui::SetCurrentContext(ctx);
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			unsigned char* fontPx = nullptr;
			int fontW = 0, fontH = 0;
			io.Fonts->GetTexDataAsRGBA32(&fontPx, &fontW, &fontH);
			ImGui::NewFrame();

			ImDrawList* bgList = ImGui::GetBackgroundDrawList();
			ImDrawList* fgList = ImGui::GetForegroundDrawList();
			const int fgCmdsBefore = fgList->CmdBuffer.Size;
			const int fgVtxBefore = fgList->VtxBuffer.Size;
			{
				CemuOverlayHost::ScopedRenderPhase ren(ov, bgList, fgList);
				// Vulkan safety: creating inside render pass MUST fail!
				W03_CHECK(ov.create_rgba_texture(2u, 2u, px.data()) == nullptr);
				W03_CHECK(ov.RenderPassCreateRejects() == 2u);

				// Destroying inside render pass MUST defer (0 immediate destroys!).
				ov.destroy_texture(t2);
				W03_CHECK(gpu.destroys == 0);
				W03_CHECK(ov.DeferredDeleteCount() == 1u);

				// Valid draw submissions populate real ImDrawList geometry.
				ov.draw_textured_quad(t1, 40.0f, 120.0f, 360.0f, 640.0f, 0xFFFFFFFFu,
				                      smash4_online::OverlayLayer::kForeground);
				ov.draw_filled_rect(40.0f, 120.0f, 360.0f, 32.0f, 0x14171FD8u, 4.0f,
				                    smash4_online::OverlayLayer::kForeground);
				ov.draw_rect_outline(40.0f, 120.0f, 360.0f, 640.0f, 0xFF3344FFu, 2.0f, 4.0f,
				                     smash4_online::OverlayLayer::kForeground);
				ov.draw_text(52.0f, 126.0f, "Team Red Captain", 20.0f, 0xFFFFFFFFu,
				             smash4_online::OverlayLayer::kForeground);
				W03_CHECK(ov.DrawSubmissionsThisFrame() == 4u);

				// Hostile float (NaN / Inf / negative size) safely ignored without crashing ImGui.
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				const float kInf = std::numeric_limits<float>::infinity();
				ov.draw_textured_quad(t1, kNan, 10.0f, 100.0f, 100.0f);
				ov.draw_textured_quad(t1, 10.0f, 10.0f, -5.0f, 100.0f);
				ov.draw_filled_rect(kInf, 0.0f, 50.0f, 50.0f, 0xFFFFFFFFu);
				W03_CHECK(ov.DrawSubmissionsThisFrame() == 4u);
			}
			W03_CHECK(fgList->VtxBuffer.Size > fgVtxBefore);
			W03_CHECK(fgList->CmdBuffer.Size >= fgCmdsBefore);

			// Drawing outside Render phase rejected safely.
			ov.draw_textured_quad(t1, 0.0f, 0.0f, 64.0f, 64.0f);
			W03_CHECK(ov.OutOfPhaseDrawRejects() == 1u);

			ImGui::EndFrame();
			ImGui::DestroyContext(ctx);

			// Next Prepare phase drains deferred t2 cleanly.
			{
				CemuOverlayHost::ScopedPreparePhase prep2(ov);
				W03_CHECK(gpu.destroys == 1);
				W03_CHECK(ov.DeferredDeleteCount() == 0u);
				W03_CHECK(ov.LiveTextureCount() == 1u);
			}

			// Thread-safe CPU Shutdown defers remaining t1, then ReleaseAllGpuResources cleans it up.
			ov.RequestDeferredReleaseAll();
			W03_CHECK(gpu.destroys == 1);
			W03_CHECK(ov.DeferredDeleteCount() == 1u);
			ov.ReleaseAllGpuResources();
			W03_CHECK(gpu.destroys == 2);
			W03_CHECK(ov.LiveTextureCount() == 0u && ov.DeferredDeleteCount() == 0u);

			// RGBA -> ImU32 color packing sanity (0xRRGGBBAA -> ABGR).
			W03_CHECK(RgbaToImU32(0x11223344u) == 0x44332211u);
		}

		// 3d. End-to-end mount test: CemuVfsHost + CemuOverlayHost plugged directly into
		//     rebuilt smash4_online::plugins::RankedSssPlugin (2v2 Teams + real ImDrawList)!
		{
			struct MiniHost final
				: public smash4_online::ISmash4Host
				, public smash4_online::IGuestMemHost
				, public smash4_online::IHookHost
				, public smash4_online::INetHost
				, public smash4_online::IRollbackHost
			{
				CemuVfsHost vfsHost;
				CemuOverlayHost overlayHost;

				smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
				const char* engine_name() const noexcept override { return "cemu-poyo"; }
				smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
				smash4_online::IHookHost& hooks() noexcept override { return *this; }
				smash4_online::IVfsHost& vfs() noexcept override { return vfsHost; }
				smash4_online::IOverlayHost& overlay() noexcept override { return overlayHost; }
				smash4_online::INetHost& net() noexcept override { return *this; }
				smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
				const char* get_env_4glory(const char*) const noexcept override { return nullptr; }
				void log(smash4_online::LogLevel, std::string_view, std::string_view) const noexcept override {}

				bool is_accessible(uint32_t, size_t) const noexcept override { return false; }
				bool read_bytes(uint32_t, void*, size_t) const noexcept override { return false; }
				bool write_bytes(uint32_t, const void*, size_t) noexcept override { return false; }
				void mark_dirty(uint32_t, size_t) noexcept override {}
				uint32_t alloc_scratch(uint32_t, uint32_t) noexcept override { return 0u; }

				bool verify_sig4(uint32_t, const std::array<uint32_t, 4>&) const noexcept override { return false; }
				uint64_t title_id() const noexcept override { return smash4_online::kSmash4UsaTitleId; }
				uint32_t rpx_hash() const noexcept override { return smash4_online::kSmash4UsaV304RpxHash; }
				uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
				bool requires_guest_nex_bypass() const noexcept override { return false; }
				bool register_hook(uint32_t, smash4_online::GuestHookFn, void*, uint32_t) noexcept override { return true; }
				void unregister_hook(uint32_t) noexcept override {}
				smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext&, uint32_t, const smash4_online::GuestCallArgs&) noexcept override { return {}; }
				void call_original(smash4_online::GuestCallContext&) noexcept override {}

				uint64_t monotonic_now_ms() const noexcept override { return 1000ull; }
				std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return {}; }
				bool is_non_vanilla_mod_active() const noexcept override { return false; }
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
				int effective_input_delay() const noexcept override { return 2; }
				void set_user_input_delay(int) noexcept override {}
				bool get_confirmed_buttons(int32_t, std::array<uint16_t, 8>&) const noexcept override { return false; }
				void record_confirmed_digest(int32_t, uint64_t, const wiiunet::smash4::CrossplayDigestV2&) noexcept override {}
				void rebase_deterministic_timebase(uint64_t) noexcept override {}
				void set_online_start_strip(bool) noexcept override {}
				uint16_t poll_local_hpad_buttons() const noexcept override { return 0u; }
				void set_popup_input_drain_active(bool) noexcept override {}
				smash4_online::LocalPadSource active_local_pad_source() const noexcept override { return smash4_online::LocalPadSource::kVpad; }
				uint32_t active_local_gc_port() const noexcept override { return 0u; }
			} host;

			struct GpuCounter
			{
				uintptr_t nextId = 100u;
				int creates = 0;
				int destroys = 0;
			} gpuCnt;
			OverlayGpuOps gops{};
			gops.user = &gpuCnt;
			gops.createRgbaTexture = [](void* u, uint32_t w, uint32_t h, const uint8_t* rgba) -> smash4_online::OverlayTextureId {
				if (!rgba || w == 0u || h == 0u) return nullptr;
				auto* g = static_cast<GpuCounter*>(u);
				++g->creates;
				return reinterpret_cast<smash4_online::OverlayTextureId>(g->nextId++);
			};
			gops.destroyTexture = [](void* u, smash4_online::OverlayTextureId) {
				auto* g = static_cast<GpuCounter*>(u);
				++g->destroys;
			};
			host.overlayHost.SetGpuOps(gops);

			smash4_online::vfs_assets::VfsAssetCache vfsCache(host.vfsHost);
			smash4_online::plugins::RankedSssPlugin plugin(host, &vfsCache);
			plugin.set_online_engaged(true);
			plugin.set_ranked_set(false);

			smash4_online::stage_strike::RankedSssTeamCardInput teamRed{};
			teamRed.is_2v2 = true;
			teamRed.team_side = 0u;
			teamRed.member_count = 2u;
			teamRed.captain_member_index = 0u;
			teamRed.members[0].port_index = 0u;
			teamRed.members[0].display_name = "RedCap";
			teamRed.members[0].fighter_id = 4u;
			teamRed.members[1].port_index = 1u;
			teamRed.members[1].display_name = "RedMate";
			teamRed.members[1].fighter_id = 6u;

			smash4_online::stage_strike::RankedSssTeamCardInput teamBlue{};
			teamBlue.is_2v2 = true;
			teamBlue.team_side = 1u;
			teamBlue.member_count = 2u;
			teamBlue.captain_member_index = 0u;
			teamBlue.members[0].port_index = 2u;
			teamBlue.members[0].display_name = "BlueCap";
			teamBlue.members[0].fighter_id = 15u;
			teamBlue.members[1].port_index = 3u;
			teamBlue.members[1].display_name = "BlueMate";
			teamBlue.members[1].fighter_id = 20u;

			plugin.set_team_card_inputs(teamRed, teamBlue, smash4_online::stage_strike::RankedOpponentVisibility::kFull);
			auto cfg = smash4_online::stage_strike::RankedStageRulesetConfig::default_smash4_competitive();
			cfg.is_2v2_teams = true;
			cfg.team_captain_slot = { 0u, 2u };
			W03_CHECK(plugin.begin_team_strike_set(cfg, 0x12345678ull, 0u, 0u, 0u, 2u, false));

			// Non-captain teammate (slot 1) rejected by RankedSssPlugin's strike state!
			const auto snap0 = plugin.current_snapshot();
			W03_CHECK(snap0.active && snap0.is_2v2_teams);
			const uint8_t firstSide = snap0.active_turn_side;
			const uint8_t nonCapOnFirst = (firstSide == 0u) ? 1u : 3u;
			W03_CHECK(plugin.strike_state().submit_strike_for_slot(nonCapOnFirst, firstSide, 1u, 1100ull) ==
			          smash4_online::stage_strike::StrikeRejectReason::kNotTeamCaptain);

			smash4_online::OverlayViewport vp{};
			vp.present_w = 1920.0f;
			vp.present_h = 1080.0f;
			vp.window_w = 1920.0f;
			vp.window_h = 1080.0f;
			{
				CemuOverlayHost::ScopedPreparePhase prep(host.overlayHost);
				plugin.prepare_overlay(vp);
			}
			W03_CHECK(gpuCnt.creates == 4 && gpuCnt.destroys == 0);
			W03_CHECK(host.overlayHost.LiveTextureCount() == 4u);
			W03_CHECK(plugin.center_overlay_texture() != nullptr && plugin.set_context_texture() != nullptr);
			W03_CHECK(host.overlayHost.RenderPassCreateRejects() == 0u);

			ImGuiContext* ctx = ImGui::CreateContext();
			ImGui::SetCurrentContext(ctx);
			ImGuiIO& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(1920.0f, 1080.0f);
			unsigned char* fontPx = nullptr;
			int fontW = 0, fontH = 0;
			io.Fonts->GetTexDataAsRGBA32(&fontPx, &fontW, &fontH);
			ImGui::NewFrame();
			ImDrawList* bgList = ImGui::GetBackgroundDrawList();
			ImDrawList* fgList = ImGui::GetForegroundDrawList();
			{
				CemuOverlayHost::ScopedRenderPhase ren(host.overlayHost, bgList, fgList);
				plugin.render_overlay(vp, bgList, fgList);
			}
			W03_CHECK(host.overlayHost.DrawSubmissionsThisFrame() >= 4u);
			W03_CHECK(host.overlayHost.RenderPassCreateRejects() == 0u);
			W03_CHECK(host.overlayHost.OutOfPhaseDrawRejects() == 0u);
			W03_CHECK(gpuCnt.creates == 4 && gpuCnt.destroys == 0);
			ImGui::EndFrame();
			ImGui::DestroyContext(ctx);

			{
				CemuOverlayHost::ScopedPreparePhase cleanupPrep(host.overlayHost);
				plugin.release_overlay_gpu_resources();
			}
			host.overlayHost.ReleaseAllGpuResources();
			W03_CHECK(gpuCnt.destroys == 4 && host.overlayHost.LiveTextureCount() == 0u);

			// 3d. Inactive PrepareOverlay cleanup + Owner-locked Ranked vs Room Omega / button rules:
			//   - Ranked (Vanilla & 4xM): allow_omega_fd_alias = false; 4xM counterpicks {3, 41, 10}
			//     live in Normal slots (form=0, #378/#380) while Vanilla explicit Omega alt-stage
			//     tiles {43, 31, 49} resolve directly to kStageFormOmega on A-commit;
			//     B cancel is blocked; X (0x4000) performs Strike/Ban.
			//   - Disengaging RankedSssPlugin and running PrepareOverlay outside render pass frees all GPU textures!
			{
				auto vanCfg = smash4_online::stage_strike::RankedStageRulesetConfig::default_smash4_competitive();
				W03_CHECK(!vanCfg.allow_omega_fd_alias);
				W03_CHECK(vanCfg.has_explicit_omega_stages());
				W03_CHECK(std::any_of(vanCfg.stages.begin(), vanCfg.stages.end(),
					[](const auto& s) { return s.stage_id == 43u && s.is_omega; }));

				auto fxmCfg = smash4_online::stage_strike::RankedStageRulesetConfig::default_4xm_182_competitive();
				W03_CHECK(!fxmCfg.allow_omega_fd_alias);
				W03_CHECK(!fxmCfg.has_explicit_omega_stages());
				plugin.set_ranked_set(true);
				auto pol = plugin.policy();
				pol.allow_omega_fd_alias = false;
				plugin.set_policy(pol);
				plugin.set_online_engaged(true);
				W03_CHECK(plugin.begin_strike_set(fxmCfg, 0xCAFEBABEull, 0u, false));

				// Prepare textures outside render pass -> 4 textures created (left, right, center, set_context).
				const int prevCreates = gpuCnt.creates;
				const int prevDestroys = gpuCnt.destroys;
				{
					CemuOverlayHost::ScopedPreparePhase p1(host.overlayHost);
					plugin.prepare_overlay(vp);
				}
				W03_CHECK(gpuCnt.creates == prevCreates + 4);
				W03_CHECK(host.overlayHost.LiveTextureCount() == 4u);

				// Disengage plugin -> next PrepareOverlay frees all 4 textures cleanly outside render pass!
				plugin.set_online_engaged(false);
				{
					CemuOverlayHost::ScopedPreparePhase p2(host.overlayHost);
					plugin.prepare_overlay(vp);
				}
				W03_CHECK(gpuCnt.destroys == prevDestroys + 4);
				W03_CHECK(host.overlayHost.LiveTextureCount() == 0u);
				W03_CHECK(host.overlayHost.RenderPassCreateRejects() == 0u);

				// Re-engage on Game 2 Pick phase (after winner bans 3 stages):
				// Verify 4xM counterpick Fountain of Dreams (uiStageId 3) picks in Normal slot (#378/#380)!
				plugin.set_online_engaged(true);
				W03_CHECK(plugin.begin_next_game(1u, 1u, smash4_online::stage_strike::kStageFormNormal));
				W03_CHECK(plugin.strike_state().submit_ban(1u, 19u, 2100ull, false) == smash4_online::stage_strike::StrikeRejectReason::kOk);
				W03_CHECK(plugin.strike_state().submit_ban(1u, 22u, 2200ull, false) == smash4_online::stage_strike::StrikeRejectReason::kOk);
				W03_CHECK(plugin.strike_state().submit_ban(1u, 30u, 2300ull, false) == smash4_online::stage_strike::StrikeRejectReason::kOk);
				const auto pickSnap = plugin.current_snapshot();
				W03_CHECK(pickSnap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick);
				W03_CHECK(!pickSnap.allow_omega_fd_alias);
				// On 4xM Ranked, pressing A on counterpick Fountain of Dreams (3) resolves to kStageFormNormal!
				W03_CHECK(plugin.strike_state().submit_pick(0u, 3u, false, 2400ull) == smash4_online::stage_strike::StrikeRejectReason::kOk);
				W03_CHECK(plugin.strike_state().decided_stage_id() == 3u);
				W03_CHECK(plugin.strike_state().decided_stage_form() == smash4_online::stage_strike::kStageFormNormal);

				// Clean up plugin state.
				plugin.clear_strike_set();
				{
					CemuOverlayHost::ScopedPreparePhase p3(host.overlayHost);
					plugin.prepare_overlay(vp);
				}
				host.overlayHost.ReleaseAllGpuResources();
				W03_CHECK(host.overlayHost.LiveTextureCount() == 0u);
			}

			// 3e. Regression: first-striker alignment parity across odd/even match seeds.
			{
				const uint64_t sampleSeeds[] = {
					0xaf0e2c58395a6e29ULL,
					0x534D345355533330ULL,
					0x0000000000000001ULL,
					0xDEADBEEFCAFEBABEULL
				};
				for (uint64_t rawSeed : sampleSeeds)
				{
					for (uint8_t wantSide = 0u; wantSide < 2u; ++wantSide)
					{
						uint64_t aligned = rawSeed;
						uint32_t iters = 0u;
						while (smash4_online::stage_strike::deterministic_first_striker_side(aligned) != wantSide)
						{
							++aligned;
							++iters;
							W03_CHECK(iters < 64u);
						}
						W03_CHECK(smash4_online::stage_strike::deterministic_first_striker_side(aligned) == wantSide);
					}
				}
			}
		}
	}

	inline void RunPluginAndAdapterTests()
	{
		RunOfflineInputDelayUnitTests();
		RunTeams2v2StageBanningUnitTests();
		RunHostAdapterUnitTests();
	}
#endif

#if defined(FORGLORY_WAVE03_WITH_CORE_BACKEND)
	inline void RunCoreBackendOfflineDelayAnd2v2StageTests()
	{
		using namespace ForGloryOnline;

		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path() / "cemu_forglory_wave03_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		CoreBackend::SetActive(true);
		CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "http://127.0.0.1:18080");

		// 1. OfflineInputDelay IPC: input-delay.json with offlineDelay alone updates offline
		//    delay cleanly WITHOUT altering online delay policy, gated strictly to active offline
		//    matches (MeleeScene/TrainingScene -> non-zero; Boot/CSS -> 0f), and game-status.json
		//    emits inputDelay.current = null outside an active online rollback match.
		{
			CoreBackend::SetCurrentSceneName("CharacterSelectNormalScene");
			CoreBackend::ConfigureDelayPolicy(DelayPolicyConfig{ DelayMode::Fixed, AutoDelayProfile::Normal, 2 });
			CoreBackend::SetOfflineInputDelayFrames(0);
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 0);

			{
				std::ofstream out(tmpDir / "input-delay.json", std::ios::binary | std::ios::trunc);
				out << R"({"version":1,"id":"req-off-1","offlineDelay":4})";
			}
			CoreBackend::PollLauncherIpcNow();
			W03_CHECK(CoreBackend::GetDelayPolicy().mode == DelayMode::Fixed);
			W03_CHECK(CoreBackend::GetDelayPolicy().fixedFrames == 2);
			W03_CHECK(CoreBackend::GetOfflineDelayPolicy().enabled);
			W03_CHECK(CoreBackend::GetOfflineDelayPolicy().explicitFrames == 4);
			// Strictly 0f on CSS/Menus even when configured to 4f!
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 0);

			// Entering active offline match (MeleeScene / TrainingScene) engages configured 4f!
			CoreBackend::SetCurrentSceneName("MeleeScene");
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 4);
			CoreBackend::SetCurrentSceneName("TrainingScene");
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 4);

			// Match Online Delay IPC update: matches Fixed 2f online delay.
			{
				std::ofstream out(tmpDir / "input-delay.json", std::ios::binary | std::ios::trunc);
				out << R"({"version":1,"id":"req-off-2","matchOfflineDelay":true})";
			}
			CoreBackend::PollLauncherIpcNow();
			W03_CHECK(CoreBackend::GetOfflineDelayPolicy().matchOnlineDelay);
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 2);

			// Switch online delay to Auto Normal -> defaults to 1f (ProfileUsualDelayFrames, NEVER 3f!),
			// Auto Smooth -> 2f, then matches last online delay = 4f / 1f once reported!
			CoreBackend::ConfigureDelayPolicy(DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Normal, 2 });
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 1);
			CoreBackend::ConfigureDelayPolicy(DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Smooth, 2 });
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 2);
			CoreBackend::ConfigureDelayPolicy(DelayPolicyConfig{ DelayMode::Auto, AutoDelayProfile::Normal, 2 });
			CoreBackend::NotifyLastOnlineInputDelay(4);
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 4);
			CoreBackend::NotifyLastOnlineInputDelay(1);
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 1);

			// Entering online room screen suppresses effective offline delay to 0f immediately.
			CoreBackend::RoomSetScreen(3u);
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 0);
			CoreBackend::RoomSetScreen(1u);
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 1);

			// Verify game-status.json exports current:null offline + offline:1 + offlineNow:1 + matchOnline + request.
			CoreBackend::WriteGameStatusNow();
			{
				std::ifstream in(tmpDir / "game-status.json", std::ios::binary);
				std::string statusJson((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				W03_CHECK(statusJson.find("\"current\":null") != std::string::npos);
				W03_CHECK(statusJson.find("\"offline\":1") != std::string::npos);
				W03_CHECK(statusJson.find("\"offlineNow\":1") != std::string::npos);
				W03_CHECK(statusJson.find("\"matchOnline\":true") != std::string::npos);
				W03_CHECK(statusJson.find("\"request\":\"req-off-2\"") != std::string::npos);
			}

			// Leaving TrainingScene -> CharacterSelectNormalScene drops offlineNow to 0 while keeping current:null!
			CoreBackend::SetCurrentSceneName("CharacterSelectNormalScene");
			W03_CHECK(CoreBackend::GetEffectiveOfflineDelayFrames() == 0);
			CoreBackend::WriteGameStatusNow();
			{
				std::ifstream in(tmpDir / "game-status.json", std::ios::binary);
				std::string statusJson((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				W03_CHECK(statusJson.find("\"current\":null") != std::string::npos);
				W03_CHECK(statusJson.find("\"offline\":1") != std::string::npos);
				W03_CHECK(statusJson.find("\"offlineNow\":0") != std::string::npos);
			}
		}

		// 2. 2v2 Teams Room stage banning across non-default team slots ({0,1} Red vs {2,3} Blue):
		//    - Red Captain = slot 0, Blue Captain = slot 2, non-captains = slots 1 & 3.
		//    - Verifies Game 1 1-2-1 striking, non-captain rejection, "S4T2" sync packet apply,
		//      AND Game 2 winner-side DSR tracking when slot 3 (Blue non-captain!) scores the win!
		{
			std::array<Teams2v2SeatInput, 4> seats{ {
				{ true, 0u }, { true, 0u }, { true, 1u }, { true, 1u }
			} };
			const auto plan = ResolveTeams2v2StageStrikePlan(seats);
			W03_CHECK(plan.valid && plan.captainSlot[0] == 0u && plan.captainSlot[1] == 2u);

			const std::vector<uint16_t> starters{ 1u, 2u, 20u, 29u, 30u };
			const std::vector<uint16_t> counterpicks{ 1u, 2u, 20u, 29u, 30u, 39u, 48u };

			// Perspective of Blue Captain (localPort = 2):
			CoreBackend::StageSetupBeginCustom(2, 3u, starters, counterpicks, { 1u, 2u, 1u }, 2u, true, false, false);
			CoreBackend::StageSetupConfigureTeams2v2(plan);

			auto v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.active && v.actorSlot == 0 && !v.myTurn);
			W03_CHECK(!CoreBackend::StageSetupAct(1u)); // Blue captain cannot act on Red's turn.
			W03_CHECK(!CoreBackend::StageSetupSyncRemoteAction(1, 1u)); // Red non-captain (slot 1) rejected!

			// Red Captain (slot 0) strikes stage 1 via S4T2 sync packet.
			Teams2v2StageSyncPacket pkt1{};
			pkt1.flags = kTeams2v2SyncFlagIs2v2;
			pkt1.gameNumber = 1u;
			pkt1.actorSlot = 0u;
			pkt1.actorSide = 0u;
			pkt1.stageId = 1u;
			pkt1.captainSlots = plan.captainSlot;
			pkt1.teamMasks = { plan.TeamMaskForSide(0u), plan.TeamMaskForSide(1u) };
			pkt1.actionSequence = 1u;
			W03_CHECK(CoreBackend::StageSetupApplySyncPacket(pkt1));

			// Now Blue Captain (slot 2) has 2 strikes!
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.actorSlot == 2 && v.myTurn && v.count == 2u);
			W03_CHECK(CoreBackend::StageSetupAct(2u));
			W03_CHECK(CoreBackend::StageSetupAct(20u));

			// Back to Red Captain (slot 0) for final strike -> leaves stage 30 decided!
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.actorSlot == 0 && !v.myTurn && v.count == 1u);
			W03_CHECK(CoreBackend::StageSetupSyncRemoteAction(0, 29u));
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.decidedStage == 30u);

			// Game 1 won by slot 3 (Team Blue non-captain!) on stage 30 ->
			// Team Blue (side 1, captain slot 2) bans 2 stages in Game 2, and DSR records stage 30 for Blue!
			CoreBackend::StageSetupOnGameResult(3u, 30u);
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.game == 2u && v.type == BrawlOnlineCore::StageStepType::Ban);
			W03_CHECK(v.actorSlot == 2 && v.myTurn && v.count == 2u);
			W03_CHECK(CoreBackend::StageSetupAct(1u));
			W03_CHECK(CoreBackend::StageSetupAct(2u));

			// Red Captain (slot 0) picks stage 39 cleanly!
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.type == BrawlOnlineCore::StageStepType::Pick && v.actorSlot == 0 && !v.myTurn);
			W03_CHECK(CoreBackend::StageSetupSyncRemoteAction(0, 39u));
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.decidedStage == 39u);

			// Perspective of Red non-captain observer (localPort = 1): NEVER has myTurn during Game 1 or 2!
			CoreBackend::StageSetupBeginCustom(1, 3u, starters, counterpicks, { 1u, 2u, 1u }, 2u, true, false, false);
			CoreBackend::StageSetupConfigureTeams2v2(plan);
			v = CoreBackend::StageSetupCurrent();
			W03_CHECK(v.actorSlot == 0 && !v.myTurn);
			W03_CHECK(!CoreBackend::StageSetupAct(1u));
			CoreBackend::StageSetupEnd();
		}

		// Regression test: Room CSS Lumen bitmask refresh sentinel (0xFFu) must force updates for
		// BOTH 0->1 (OPEN->CLOSED) and 1->0 (CLOSED->OPEN) slot transitions so shrinking 4P->3P
		// never leaves stale "PRESS START TO READY" prompts on Slot 4.
		{
			for (int s = 0; s < 4; ++s)
			{
				W03_CHECK(Smash4Online::ShouldRefreshRoomPanelSlot(false, 0xFFu, 0x0Fu, s));
				W03_CHECK(Smash4Online::ShouldRefreshRoomPanelSlot(false, 0xFFu, 0x00u, s));
				W03_CHECK(Smash4Online::ShouldRefreshRoomPanelSlot(true, 0x08u, 0x08u, s));
			}
			// Steady-state unchanged bit does not spuriously refresh; changed bit refreshes.
			W03_CHECK(!Smash4Online::ShouldRefreshRoomPanelSlot(false, 0x08u, 0x08u, 3));
			W03_CHECK(Smash4Online::ShouldRefreshRoomPanelSlot(false, 0x00u, 0x08u, 3));
			W03_CHECK(Smash4Online::ShouldRefreshRoomPanelSlot(false, 0x08u, 0x00u, 3));
			W03_CHECK(!Smash4Online::ShouldRefreshRoomPanelSlot(false, 0x08u, 0x08u, -1));
			W03_CHECK(!Smash4Online::ShouldRefreshRoomPanelSlot(false, 0x08u, 0x08u, 4));
		}

		// Desync JSON sidecar writer tests: formatting, CrossplayDigestV2 mask parity,
		// zero-PII / mod-agnostic fields, <64 KiB cap, atomic enrichment, and <=10 pruning.
		{
			namespace DR = ForGloryOnline::DesyncReport;
			const std::filesystem::path diagOnlineDir = tmpDir / "desync_online";
			std::filesystem::remove_all(diagOnlineDir, ec);
			std::filesystem::create_directories(diagOnlineDir, ec);

			// 1. Verify exact 1:1 CrossplayDigestV2 bitmask decoding parity with WiiuNetAdapter.
			{
				Rollback::DesyncDigestV2Summary loc{};
				loc.valid = true;
				loc.frame = 720;
				loc.rngCrc = 0x11111111u;
				loc.globalCrc = 0x22222222u;
				loc.f0Crc = 0x33333333u;
				loc.f1Crc = 0x44444444u;

				Rollback::DesyncDigestV2Summary rem = loc;
				W03_CHECK(Rollback::ComputeCrossplayDigestMismatchMask(loc, rem) == 0x00u);
				W03_CHECK(DR::DecodeDigestMismatchFlags(0x00u).empty());

				rem.rngCrc ^= 1u;
				rem.f0Crc ^= 1u;
				const uint32_t m05 = Rollback::ComputeCrossplayDigestMismatchMask(loc, rem);
				W03_CHECK(m05 == 0x05u);
				const auto f05 = DR::DecodeDigestMismatchFlags(m05);
				W03_CHECK(f05.size() == 2u && f05[0] == "rng" && f05[1] == "fighter0");

				rem = loc;
				rem.globalCrc ^= 1u;
				rem.f1Crc ^= 1u;
				const uint32_t m0a = Rollback::ComputeCrossplayDigestMismatchMask(loc, rem);
				W03_CHECK(m0a == 0x0Au);
				const auto f0a = DR::DecodeDigestMismatchFlags(m0a);
				W03_CHECK(f0a.size() == 2u && f0a[0] == "global" && f0a[1] == "fighter1");

				const auto f0f = DR::DecodeDigestMismatchFlags(0x0Fu);
				W03_CHECK(f0f.size() == 4u && f0f[0] == "rng" && f0f[1] == "global" &&
				          f0f[2] == "fighter0" && f0f[3] == "fighter1");
			}

			// 2. Verify filename sanitization blocks traversal and illegal characters.
			W03_CHECK(DR::BuildReportFilename("../../bad:id\\name", 360) == "desync-badidname-f360.json");
			W03_CHECK(DR::BuildReportFilename("", -5) == "desync-unknown-f0.json");

			// 3. Full payload formatting, round-trip JSON parsing, zero-PII & hostile-float safety.
			DR::DesyncReportPayload p{};
			p.cemuBuild = "0512b42a";
			p.timestampUtc = "2026-12-27T06:00:00Z";
			p.matchId = "m_ranked_77_g1";
			p.mode = "ranked_1v1";
			p.modHash = "vanilla";
			p.activeModName = "vanilla";
			p.desyncFrame = 720;
			p.confirmedFrame = 718;
			p.stageId = 1u;
			p.stageForm = 0u;
			p.seed = 0x123456789ABCDEF0ULL;
			p.hasDigestMismatchMask = true;
			p.digestMismatchMask = 0x05u;

			p.localDigest.available = true;
			p.localDigest.frame = 720;
			p.localDigest.hasStateHash = true;
			p.localDigest.stateHash = 0xAAAABBBBCCCCDDDDULL;
			p.localDigest.hasGameplayCrc = true;
			p.localDigest.gameplayCrc = 0x11223344u;
			p.localDigest.hasSubDigests = true;
			p.localDigest.rngCrc = 0x10000001u;
			p.localDigest.globalCrc = 0x20000002u;
			p.localDigest.fighterCrcs = { 0x30000003u, 0x40000004u, 0u, 0u };
			p.localDigest.slotCount = 2u;
			p.localDigest.activeFighterMask = 0x03u;

			p.remoteDigest.available = true;
			p.remoteDigest.frame = 720;
			p.remoteDigest.peerSlot = 1;
			p.remoteDigest.hasStateHash = true;
			p.remoteDigest.stateHash = 0x9999888877776666ULL;
			p.remoteDigest.hasGameplayCrc = true;
			p.remoteDigest.gameplayCrc = 0x55667788u;
			p.remoteDigest.hasSubDigests = true;
			p.remoteDigest.rngCrc = 0x10000099u;
			p.remoteDigest.globalCrc = 0x20000002u;
			p.remoteDigest.fighterCrcs = { 0x30000099u, 0x40000004u, 0u, 0u };

			DR::PlayerSidecarView p0{};
			p0.slot = 0;
			p0.isLocal = true;
			p0.fighterId = 4u;
			p0.costumeId = 2u;
			p0.hasStocks = true;
			p0.stocks = 2;
			p0.hasPercent = true;
			p0.percent = 64.5;
			p.players.push_back(p0);

			DR::PlayerSidecarView p1{};
			p1.slot = 1;
			p1.isLocal = false;
			p1.fighterId = 12u;
			p1.costumeId = 1u;
			p1.hasStocks = true;
			p1.stocks = 1;
			p1.hasPercent = true;
			p1.percent = std::numeric_limits<double>::quiet_NaN(); // Hostile float must become null!
			p.players.push_back(p1);

			p.rollbackStats.rollbacks = 14u;
			p.rollbackStats.maxDepth = 3u;
			p.rollbackStats.avgDepthX100 = 150u;
			p.rollbackStats.stalls = 1u;
			p.rollbackStats.delayFrames = 2;
			p.rollbackStats.rttMs = 34;
			p.rollbackStats.jitterMs = 4;
			p.rollbackStats.route = "direct-v4";
			p.rollbackStats.switchedToDirect = true;
			p.rollbackStats.framesPlayed = 720u;

			for (int32_t f = 661; f <= 720; ++f)
			{
				DR::RecentInputFrameView rf{};
				rf.frame = f;
				rf.hasInputCrc = true;
				rf.inputCrc = static_cast<uint32_t>(0xABCD0000u + static_cast<uint32_t>(f));
				rf.localButtons = static_cast<uint16_t>(f & 0x0FFFu);
				rf.remoteButtons = static_cast<uint16_t>((f ^ 0x55) & 0x0FFFu);
				rf.slotCount = 2u;
				rf.slotButtons[0] = rf.localButtons;
				rf.slotButtons[1] = rf.remoteButtons;
				p.recentInputs.push_back(rf);
			}

			std::filesystem::path writtenPath;
			W03_CHECK(DR::WriteDesyncReportSidecar(diagOnlineDir, p, &writtenPath));
			W03_CHECK(writtenPath.parent_path().filename().string() == "desync-reports");
			W03_CHECK(writtenPath.filename().string() == "desync-m_ranked_77_g1-f720.json");
			W03_CHECK(std::filesystem::exists(writtenPath, ec));

			std::ifstream ifs(writtenPath, std::ios::binary);
			std::string rawJson((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
			ifs.close();
			W03_CHECK(!rawJson.empty() && rawJson.size() < 65536u);
			// Zero PII field keys may appear in the sidecar.
			W03_CHECK(rawJson.find("displayName") == std::string::npos);
			W03_CHECK(rawJson.find("connectCode") == std::string::npos);
			W03_CHECK(rawJson.find("playKey") == std::string::npos);
			W03_CHECK(rawJson.find("email") == std::string::npos);

			picojson::value parsed;
			const std::string parseErr = picojson::parse(parsed, rawJson);
			W03_CHECK(parseErr.empty() && parsed.is<picojson::object>());
			const auto& obj = parsed.get<picojson::object>();
			W03_CHECK(obj.at("schemaVersion").get<double>() == 1.0);
			W03_CHECK(obj.at("engine").get<std::string>() == "cemu-poyo");
			W03_CHECK(obj.at("cemuBuild").get<std::string>() == "0512b42a");
			W03_CHECK(obj.at("matchId").get<std::string>() == "m_ranked_77_g1");
			W03_CHECK(obj.at("mode").get<std::string>() == "ranked_1v1");
			W03_CHECK(obj.at("modHash").get<std::string>() == "vanilla");
			W03_CHECK(obj.at("activeModName").get<std::string>() == "vanilla");
			W03_CHECK(obj.at("desyncFrame").get<double>() == 720.0);
			W03_CHECK(obj.at("confirmedFrame").get<double>() == 718.0);
			W03_CHECK(obj.at("stageId").get<double>() == 1.0);
			W03_CHECK(obj.at("stageForm").get<double>() == 0.0);
			W03_CHECK(obj.at("seed").get<std::string>() == "0x123456789abcdef0");
			W03_CHECK(obj.at("digestMismatchMask").get<double>() == 5.0);
			W03_CHECK(obj.at("digestMismatchFlags").get<picojson::array>().size() == 2u);
			W03_CHECK(obj.at("localDigest").get<picojson::object>().at("rngCrc").get<std::string>() == "0x10000001");
			W03_CHECK(obj.at("remoteDigest").get<picojson::object>().at("rngCrc").get<std::string>() == "0x10000099");
			const auto& playersArr = obj.at("players").get<picojson::array>();
			W03_CHECK(playersArr.size() == 2u);
			W03_CHECK(playersArr[0].get<picojson::object>().at("stocks").get<double>() == 2.0);
			W03_CHECK(playersArr[0].get<picojson::object>().at("percent").get<double>() == 64.5);
			W03_CHECK(playersArr[1].get<picojson::object>().at("percent").is<picojson::null>());
			W03_CHECK(obj.at("recentInputs").get<picojson::array>().size() == 60u);

			// 4. Size cap enforcement: tight cap must trim recentInputs and still yield valid JSON <= cap.
			{
				const std::string capped = DR::SerializeDesyncReportJson(p, 2048u);
				W03_CHECK(!capped.empty() && capped.size() <= 2048u);
				picojson::value cappedVal;
				W03_CHECK(picojson::parse(cappedVal, capped).empty() && cappedVal.is<picojson::object>());
				W03_CHECK(cappedVal.get<picojson::object>().at("recentInputs").get<picojson::array>().size() < 60u);
			}

			// 5. Auto-pruning to <= 10 newest files (preserving unrelated non-desync files).
			{
				const std::filesystem::path pruneOnlineDir = tmpDir / "desync_prune";
				std::filesystem::remove_all(pruneOnlineDir, ec);
				const std::filesystem::path repDir = pruneOnlineDir / "desync-reports";
				std::filesystem::create_directories(repDir, ec);
				{
					std::ofstream keepOther(repDir / "notes.txt", std::ios::binary);
					keepOther << "do-not-delete\n";
				}
				const auto baseTime = std::filesystem::file_time_type::clock::now() - std::chrono::minutes(30);
				for (int i = 0; i < 15; ++i)
				{
					DR::DesyncReportPayload pi = p;
					pi.matchId = "m_prune_" + std::to_string(100 + i);
					pi.modHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
					pi.activeModName = "custom-mod-v2";
					pi.desyncFrame = 100 + i;
					pi.recentInputs.clear();
					std::filesystem::path wp;
					W03_CHECK(DR::WriteDesyncReportSidecar(pruneOnlineDir, pi, &wp));
					std::filesystem::last_write_time(wp, baseTime + std::chrono::seconds(i * 10), ec);
				}
				// One final prune check after setting deterministic mtimes.
				(void)DR::PruneDesyncReportDirectory(repDir, DR::kMaxRetainedFiles);

				size_t desyncCount = 0u;
				for (const auto& entry : std::filesystem::directory_iterator(repDir, ec))
				{
					const std::string fn = entry.path().filename().string();
					if (fn.rfind("desync-", 0) == 0 && fn.size() > 5u && fn.substr(fn.size() - 5u) == ".json")
						++desyncCount;
				}
				W03_CHECK(desyncCount == 10u);
				W03_CHECK(std::filesystem::exists(repDir / "notes.txt", ec));
				for (int i = 0; i < 5; ++i)
				{
					const std::string oldName = "desync-m_prune_" + std::to_string(100 + i) + "-f" + std::to_string(100 + i) + ".json";
					W03_CHECK(!std::filesystem::exists(repDir / oldName, ec));
				}
				for (int i = 5; i < 15; ++i)
				{
					const std::string newName = "desync-m_prune_" + std::to_string(100 + i) + "-f" + std::to_string(100 + i) + ".json";
					W03_CHECK(std::filesystem::exists(repDir / newName, ec));
				}
				std::filesystem::remove_all(pruneOnlineDir, ec);
			}
			std::filesystem::remove_all(diagOnlineDir, ec);
		}

		// Terminate / 0xc0000409 diagnostic formatter, stack backtrace, and file writer tests
		// (verifies everything cleanly without aborting the test runner).
		{
			namespace TD = ForGloryOnline::TerminateDiagnostics;

			// 1. Basename stripping prevents local user-path leaks.
			char baseBuf[64]{};
			TD::StripPathToBasename("C:\\Users\\alice\\AppData\\Local\\Cemu_release.exe", baseBuf, sizeof(baseBuf));
			W03_CHECK(std::string(baseBuf) == "Cemu_release.exe");
			TD::StripPathToBasename("/home/bob/builds/Cemu_release", baseBuf, sizeof(baseBuf));
			W03_CHECK(std::string(baseBuf) == "Cemu_release");

			// 2. Context snapshot updates round-trip lock-free.
			TD::SetCemuBuild("0512b42a");
			TD::UpdatePhase("InMatchActive");
			TD::UpdateScene("MeleeScene", 10u);
			TD::UpdateMatchId("m_term_test_42", 14u);
			const TD::ContextSnapshot snap = TD::GetContextSnapshot();
			W03_CHECK(std::string(snap.cemuBuild) == "0512b42a");
			W03_CHECK(std::string(snap.onlinePhase) == "InMatchActive");
			W03_CHECK(std::string(snap.scene) == "MeleeScene");
			W03_CHECK(std::string(snap.matchId) == "m_term_test_42");

			// 3. Live stack capture on Windows returns real frames with basename-only modules.
			TD::StackFrame liveFrames[TD::kMaxStackFrames]{};
			const size_t capturedCount = TD::CaptureStackFrames(liveFrames, 16u, 0u);
#if defined(_WIN32)
			W03_CHECK(capturedCount > 0u);
			for (size_t i = 0u; i < capturedCount; ++i)
			{
				const std::string mn(liveFrames[i].moduleName);
				W03_CHECK(!mn.empty());
				W03_CHECK(mn.find('\\') == std::string::npos);
				W03_CHECK(mn.find('/') == std::string::npos);
				W03_CHECK(mn.find("Users") == std::string::npos);
			}
#else
			(void)capturedCount;
#endif

			// 4. Formatter + crashdump file writer create terminate_YYYYMMDD_HHMMSS.txt safely.
			TD::TerminateReportData data{};
			data.reason = "invalid_parameter";
			data.exceptionWhat = "std::runtime_error in C:\\Users\\secretuser\\proj\\foo.cpp";
			data.detail = "expr=ptr != nullptr func=memcpy_s file=foo.cpp:42";
			data.processId = 1234u;
			data.threadId = 5678u;
			data.timestampUtc = "2026-12-27T06:00:00Z";
			data.cemuBuild = snap.cemuBuild;
			data.onlinePhase = snap.onlinePhase;
			data.scene = snap.scene;
			data.matchId = snap.matchId;
			TD::StackFrame syntheticFrames[2]{};
			std::snprintf(syntheticFrames[0].moduleName, sizeof(syntheticFrames[0].moduleName), "C:\\Users\\alice\\Cemu_release.exe");
			syntheticFrames[0].hasModule = true;
			syntheticFrames[0].offset = 0x0012ab34ULL;
			syntheticFrames[0].address = 0x00007FF71234AB34ULL;
			std::snprintf(syntheticFrames[1].moduleName, sizeof(syntheticFrames[1].moduleName), "ntdll.dll");
			syntheticFrames[1].hasModule = true;
			syntheticFrames[1].offset = 0x0009abcdULL;
			syntheticFrames[1].address = 0x00007FFA0009ABCDULL;
			data.frames = syntheticFrames;
			data.frameCount = 2u;

			const std::filesystem::path crashDir = tmpDir / "crashdump_test";
			std::filesystem::remove_all(crashDir, ec);
			std::filesystem::path writtenTermPath;
			std::string formatted;
			W03_CHECK(TD::WriteTerminateReportFile(crashDir, data, &writtenTermPath, &formatted));
			W03_CHECK(std::filesystem::exists(writtenTermPath, ec));
			const std::string termName = writtenTermPath.filename().string();
			W03_CHECK(termName.rfind("terminate_", 0) == 0);
			W03_CHECK(termName.size() >= 25u && termName.substr(termName.size() - 4u) == ".txt");

			std::ifstream tifs(writtenTermPath, std::ios::binary);
			const std::string diskText((std::istreambuf_iterator<char>(tifs)), std::istreambuf_iterator<char>());
			tifs.close();
			W03_CHECK(diskText == formatted);
			W03_CHECK(diskText.find("reason: invalid_parameter\n") != std::string::npos);
			W03_CHECK(diskText.find("tid: 5678\n") != std::string::npos);
			W03_CHECK(diskText.find("onlinePhase: InMatchActive\n") != std::string::npos);
			W03_CHECK(diskText.find("scene: MeleeScene\n") != std::string::npos);
			W03_CHECK(diskText.find("matchId: m_term_test_42\n") != std::string::npos);
			W03_CHECK(diskText.find("#00 Cemu_release.exe+0x0012ab34") != std::string::npos);
			W03_CHECK(diskText.find("#01 ntdll.dll+0x0009abcd") != std::string::npos);
			W03_CHECK(diskText.find("secretuser") == std::string::npos);
			W03_CHECK(diskText.find("alice") == std::string::npos);
			W03_CHECK(diskText.find("<user>") != std::string::npos);
			std::filesystem::remove_all(crashDir, ec);
		}

		CoreBackend::Shutdown();
		CoreBackend::SetActive(false);
		std::filesystem::remove_all(tmpDir, ec);
	}
#endif

#undef W03_CHECK
} // namespace ForGloryWave03Tests
