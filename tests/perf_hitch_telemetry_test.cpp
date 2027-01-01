#include "Cafe/Rollback/RollbackPerfTelemetry.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"

#include <picojson.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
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
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, line, expr);
			++g_failures;
		}
	}

#define CHECK(expr) Check((expr), #expr, __LINE__)

	void TestHistogramPercentilesAndHitches()
	{
		Rollback::MatchPerfAccumulator acc;
		acc.ArmForMatch(/*core2Enabled=*/false);

		// 1. Uniform distribution: exact collapse to single value (clamped to [min, max])
		for (int i = 0; i < 100; ++i)
			acc.RecordSimSampleUs(4123u);
		{
			const auto s = acc.Snapshot();
			CHECK(s.simSamples == 100u);
			CHECK(s.simP50Us == 4123u);
			CHECK(s.simP95Us == 4123u);
			CHECK(s.simP99Us == 4123u);
			CHECK(s.core2Enabled == false);
		}

		// 2. Skewed multi-band distribution across Band 0 (<20ms), Band 1 (20..60ms),
		// Band 2 (60..260ms), Band 3 (260..2260ms), and exact hitch thresholds.
		acc.ArmForMatch(/*core2Enabled=*/true);
		// 90 normal frames at 4000 us, 5 frames at 12000 us, 4 frames at 18000 us, 1 spike at 45000 us
		for (int i = 0; i < 90; ++i)
			acc.RecordSimSampleUs(4000u);
		for (int i = 0; i < 5; ++i)
			acc.RecordSimSampleUs(12000u);
		for (int i = 0; i < 4; ++i)
			acc.RecordSimSampleUs(18000u);
		acc.RecordSimSampleUs(45000u);

		// Wall times:
		// 94 frames at 16683 us (16.7 ms) - below 20 ms
		// 1 frame at exact 20000 us (20.0 ms) - NOT > 20 ms
		// 1 frame at 20001 us - counted in hitches_20ms ONLY
		// 1 frame at exact 33333 us - counted in hitches_20ms ONLY (NOT > 33333 us)
		// 2 frames at 35000 us - counted in BOTH hitches_20ms and hitches_33ms
		// 1 frame at 125400 us (125.4 ms) - counted in BOTH hitches_20ms and hitches_33ms
		for (int i = 0; i < 94; ++i)
			acc.RecordWallSampleUs(16683u);
		acc.RecordWallSampleUs(20000u);
		acc.RecordWallSampleUs(20001u);
		acc.RecordWallSampleUs(33333u);
		acc.RecordWallSampleUs(35000u);
		acc.RecordWallSampleUs(35000u);
		acc.RecordWallSampleUs(125400u);

		acc.RecordResimBurstUs(8200u);
		acc.RecordResimBurstUs(19450u);
		acc.RecordResimBurstUs(11100u);

		const auto s = acc.Snapshot();
		CHECK(s.simSamples == 100u);
		CHECK(s.simP50Us >= 4000u && s.simP50Us <= 4050u);
		CHECK(s.simP95Us >= 12000u && s.simP95Us <= 12050u);
		CHECK(s.simP99Us >= 18000u && s.simP99Us <= 18050u);
		CHECK(s.simP50Us <= s.simP95Us && s.simP95Us <= s.simP99Us);
		CHECK(s.resimBurstCount == 3u);
		CHECK(s.resimMaxUs == 19450u);

		CHECK(s.wallSamples == 100u);
		CHECK(std::fabs(s.frameP50Ms - 16.7) <= 0.11);
		CHECK(std::fabs(s.frameP95Ms - 20.0) <= 0.21);
		CHECK(std::fabs(s.frameP99Ms - 35.1) <= 0.21);
		CHECK(std::fabs(s.frameMaxMs - 125.4) <= 0.01);
		CHECK(s.frameP50Ms <= s.frameP95Ms && s.frameP95Ms <= s.frameP99Ms && s.frameP99Ms <= s.frameMaxMs);
		CHECK(s.hitches20ms == 5u);
		CHECK(s.hitches33ms == 3u);
		CHECK(s.core2Enabled == true);
	}

	void TestFrameLoopSimVsResimVsWallSeparation()
	{
		Rollback::MatchPerfAccumulator acc;
		acc.ArmForMatch(/*core2Enabled=*/false);

		const uint64_t kMs = 1'000'000ull;
		uint64_t t = 1'000'000'000ull;

		// Frame 0 (anchors wall clock, records pure CPU sim + CoW = 4.0ms + 0.5ms = 4500 us)
		acc.MarkGuestFrameStart(t);
		t += 4 * kMs;
		const uint64_t f0Enter = t;
		t += 1 * kMs; // GPU wait (MUST NOT enter sim_us!)
		const uint64_t f0Wall = t;
		acc.OnNetFrameCompleted(f0Enter, 500'000ull, /*wasResim=*/false, /*burstCont=*/false, f0Wall);

		// Pacing sleep of 11.7 ms -> Frame 1 starts at f0Wall + 11.7 ms
		t = f0Wall + 11'700'000ull;
		acc.MarkGuestFrameStart(t);
		t += 3'500'000ull; // guest CPU 3.5 ms
		const uint64_t f1Enter = t;
		t += 1'500'000ull; // GPU wait 1.5 ms -> wall delta = 11.7 + 3.5 + 1.5 = 16.7 ms
		const uint64_t f1Wall = t;
		acc.OnNetFrameCompleted(f1Enter, 400'000ull, /*wasResim=*/false, /*burstCont=*/false, f1Wall);

		// Rollback burst of depth 2: restore 1.2 ms + 2 resim frames (3.0 ms + 0.3 ms each)
		// + final live catch-up frame (4.0 ms + 0.4 ms) -> total resim burst = 12.2 ms (12200 us).
		// Pacing + rollback causes a 24.5 ms wall hitch between f1Wall and f2Wall!
		acc.RecordRollbackRestore(1'200'000ull);
		t = f1Wall + 8'000'000ull;

		// Resim op 0
		acc.MarkGuestFrameStart(t);
		t += 3'000'000ull;
		acc.OnNetFrameCompleted(t, 300'000ull, /*wasResim=*/true, /*burstCont=*/true, /*presentedWallNs=*/0ull);

		// Resim op 1
		acc.MarkGuestFrameStart(t);
		t += 3'000'000ull;
		acc.OnNetFrameCompleted(t, 300'000ull, /*wasResim=*/true, /*burstCont=*/true, /*presentedWallNs=*/0ull);

		// Final live frame of rollback burst (presented!)
		acc.MarkGuestFrameStart(t);
		t += 4'000'000ull;
		const uint64_t f2Enter = t;
		t += 6'500'000ull; // heavy GPU wait -> f2Wall - f1Wall = 8 + 3 + 3 + 4 + 6.5 = 24.5 ms!
		const uint64_t f2Wall = t;
		acc.OnNetFrameCompleted(f2Enter, 400'000ull, /*wasResim=*/false, /*burstCont=*/false, f2Wall);

		const auto s = acc.Snapshot();
		// Only Frame 0 (4500 us) and Frame 1 (3900 us) enter normal sim_us; rollback burst does NOT!
		CHECK(s.simSamples == 2u);
		CHECK(s.simP50Us >= 3900u && s.simP50Us <= 3950u);
		CHECK(s.simP99Us >= 4500u && s.simP99Us <= 4550u);
		// Resim burst = 1200 + 3300 + 3300 + 4400 = 12200 us
		CHECK(s.resimBurstCount == 1u);
		CHECK(s.resimMaxUs == 12200u);
		// Wall samples = 2 (f1 - f0 = 16.7 ms, f2 - f1 = 24.5 ms)
		CHECK(s.wallSamples == 2u);
		CHECK(std::fabs(s.frameP50Ms - 16.7) <= 0.11);
		CHECK(std::fabs(s.frameMaxMs - 24.5) <= 0.05);
		CHECK(s.hitches20ms == 1u);
		CHECK(s.hitches33ms == 0u);
	}

	void TestShaderSyncStallsInMatchSplitAndReset()
	{
		VulkanRenderer_ResetMatchStats();
		CHECK(!VulkanShaderObs::IsInMatchCombatWindow());

		// Stage load / pre-GO! intro wait windows (~206f retail) MUST NOT count as in-match stalls.
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 0u, true));
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 59u, false));
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 209u, false));
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 250u, true));
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(false, true, 250u, false));
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(true, false, 250u, false));
		// Active post-GO! online combat window (simFrame >= 210 && !forceSyncCompileWindowActive && !matchResultEntered)
		CHECK(VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 210u, false));
		CHECK(VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 500u, false));
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 500u, false, true));

		// 1. Load-window render-thread stalls -> total ONLY (in-match stays 0)
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 10u, true));
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 3500u);
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 4100u);
		// Async background compile miss -> neither sync stall counter
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/false, 9000u);

		// 2. Combat-window render-thread stall -> BOTH total and in-match increment!
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 210u, false));
		CHECK(VulkanShaderObs::IsInMatchCombatWindow());
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 18200u);
		// Async miss in combat still does not count as sync stall
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/false, 7000u);

		const VulkanShaderObsStats g1Snap = VulkanRenderer_SnapshotAndResetMatchStats();
		CHECK(g1Snap.syncCompileStalls == 3u);
		CHECK(g1Snap.syncCompileStallsInMatch == 1u);
		CHECK(g1Snap.maxCompileUs == 18200u);
		// SnapshotAndReset MUST close the combat window so post-match Results/CSS compiles never leak!
		CHECK(!VulkanShaderObs::IsInMatchCombatWindow());

		VulkanShaderObsStats g1Last{};
		CHECK(VulkanRenderer_GetLastMatchStats(g1Last));
		CHECK(g1Last.syncCompileStalls == 3u);
		CHECK(g1Last.syncCompileStallsInMatch == 1u);

		// Post-match compile on Results screen MUST NOT count as in-match
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 5000u);

		// Game 2 starts: Reset clears everything cleanly, ZERO Game 1 leakage!
		VulkanRenderer_ResetMatchStats();
		VulkanShaderObsStats g2Before{};
		CHECK(!VulkanRenderer_GetLastMatchStats(g2Before));
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(true, true, 0u, true));
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 1200u);
		const VulkanShaderObsStats g2Snap = VulkanRenderer_SnapshotAndResetMatchStats();
		CHECK(g2Snap.syncCompileStalls == 1u);
		CHECK(g2Snap.syncCompileStallsInMatch == 0u);
		CHECK(g2Snap.maxCompileUs == 1200u);
	}

	void TestAccumulatorResetBetweenGame1AndGame2()
	{
		Rollback::MatchPerfAccumulator acc;

		// Game 1: heavy CPU + hitches + core2=true
		acc.ArmForMatch(/*core2Enabled=*/true);
		acc.RecordSimSampleUs(15000u);
		acc.RecordResimBurstUs(28000u);
		acc.RecordWallSampleUs(45000u);
		const auto g1 = acc.Snapshot();
		CHECK(g1.simSamples == 1u);
		CHECK(g1.resimMaxUs == 28000u);
		CHECK(g1.hitches20ms == 1u);
		CHECK(g1.hitches33ms == 1u);
		CHECK(g1.core2Enabled == true);

		// Game 2: re-armed cleanly -> ZERO Game 1 bleed!
		acc.ArmForMatch(/*core2Enabled=*/false);
		acc.RecordSimSampleUs(3500u);
		acc.RecordWallSampleUs(16683u);
		const auto g2 = acc.Snapshot();
		CHECK(g2.simSamples == 1u);
		CHECK(g2.simP50Us == 3500u);
		CHECK(g2.resimBurstCount == 0u);
		CHECK(g2.resimMaxUs == 0u);
		CHECK(g2.wallSamples == 1u);
		CHECK(std::fabs(g2.frameMaxMs - 16.7) <= 0.05);
		CHECK(g2.hitches20ms == 0u);
		CHECK(g2.hitches33ms == 0u);
		CHECK(g2.core2Enabled == false);

		// Explicit Reset disarms and ignores subsequent stray records
		acc.Reset();
		CHECK(!acc.IsArmed());
		acc.RecordSimSampleUs(99999u);
		acc.RecordWallSampleUs(99999u);
		const auto empty = acc.Snapshot();
		CHECK(empty.simSamples == 0u);
		CHECK(empty.wallSamples == 0u);
		CHECK(empty.resimMaxUs == 0u);
	}

	void TestFreezeOnResultEntryBlocksResultsLeak()
	{
		VulkanRenderer_ResetMatchStats();
		CHECK(!VulkanShaderObs::IsMatchResultEntered());
		CHECK(!VulkanShaderObs::IsInMatchCombatWindow());

		// Enter active combat window and record 1 in-match stall + combat perf frames
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(
				true, true, 300u, false, VulkanShaderObs::IsMatchResultEntered()));
		CHECK(VulkanShaderObs::IsInMatchCombatWindow());
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 11000u);

		Rollback::MatchPerfAccumulator acc;
		acc.ArmForMatch(/*core2Enabled=*/false);
		const uint64_t kMs = 1'000'000ull;
		uint64_t t = 5'000'000'000ull;
		acc.MarkGuestFrameStart(t);
		t += 4 * kMs;
		acc.OnNetFrameCompleted(t, 200'000ull, /*wasResim=*/false, /*burstCont=*/false, t + kMs);
		const uint64_t f0Wall = t + kMs;
		t = f0Wall + 11'700'000ull;
		acc.MarkGuestFrameStart(t);
		t += 3'800'000ull;
		acc.OnNetFrameCompleted(t, 200'000ull, /*wasResim=*/false, /*burstCont=*/false, t + 1'200'000ull);
		const auto combatSnap = acc.Snapshot();
		CHECK(combatSnap.simSamples == 2u);
		CHECK(combatSnap.wallSamples == 1u);
		CHECK(combatSnap.hitches20ms == 0u);

		// HookOnEnterResult (!isResim): close combat window, latch result-entered, freeze perf accumulator
		VulkanShaderObs::NotifyMatchResultEntered();
		acc.Freeze();
		CHECK(VulkanShaderObs::IsMatchResultEntered());
		CHECK(!VulkanShaderObs::IsInMatchCombatWindow());
		CHECK(!acc.IsArmed());

		// Simulated Results-screen HandleBoundary ticks MUST NOT re-open combat window
		CHECK(!VulkanShaderObs::ComputeInMatchCombatWindow(
			true, true, 4000u, false, VulkanShaderObs::IsMatchResultEntered()));
		VulkanShaderObs::SetInMatchCombatWindow(true);
		CHECK(!VulkanShaderObs::IsInMatchCombatWindow());

		// Victory-pose sync compile stalls MUST NOT increment syncCompileStallsInMatch
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 22000u);
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 18000u);

		// Results-screen frames/hitches MUST NOT alter the frozen combat perf snapshot
		acc.MarkGuestFrameStart(t + 50 * kMs);
		acc.RecordRollbackRestore(25 * kMs);
		acc.OnNetFrameCompleted(t + 90 * kMs, 1 * kMs, /*wasResim=*/false, /*burstCont=*/false, t + 120 * kMs);
		acc.RecordSimSampleUs(88000u);
		acc.RecordWallSampleUs(95000u);
		acc.RecordResimBurstUs(77000u);
		const auto afterResultsSnap = acc.Snapshot();
		CHECK(afterResultsSnap.simSamples == combatSnap.simSamples);
		CHECK(afterResultsSnap.simP50Us == combatSnap.simP50Us);
		CHECK(afterResultsSnap.simP99Us == combatSnap.simP99Us);
		CHECK(afterResultsSnap.wallSamples == combatSnap.wallSamples);
		CHECK(std::fabs(afterResultsSnap.frameMaxMs - combatSnap.frameMaxMs) < 1e-6);
		CHECK(afterResultsSnap.hitches20ms == 0u);
		CHECK(afterResultsSnap.hitches33ms == 0u);
		CHECK(afterResultsSnap.resimBurstCount == 0u);
		CHECK(afterResultsSnap.resimMaxUs == 0u);

		const VulkanShaderObsStats vkSnap = VulkanRenderer_SnapshotAndResetMatchStats();
		CHECK(vkSnap.syncCompileStalls == 3u);
		CHECK(vkSnap.syncCompileStallsInMatch == 1u);

		// Next match reset clears the latch so Game 2 opens combat window cleanly
		VulkanRenderer_ResetMatchStats();
		CHECK(!VulkanShaderObs::IsMatchResultEntered());
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(
				true, true, 210u, false, VulkanShaderObs::IsMatchResultEntered()));
		CHECK(VulkanShaderObs::IsInMatchCombatWindow());
		VulkanRenderer_ResetMatchStats();
	}

	void TestSpeculativeKoRollbackRewindKeepsCombatTelemetryArmed()
	{
		VulkanRenderer_ResetMatchStats();
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(
				true, true, 600u, false,
				VulkanShaderObs::IsMatchResultEntered() || VulkanShaderObs::IsSpeculativeResultPaused()));
		CHECK(VulkanShaderObs::IsInMatchCombatWindow());
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 7000u);

		Rollback::MatchPerfAccumulator acc;
		acc.ArmForMatch(/*core2Enabled=*/false);
		const uint64_t kMs = 1'000'000ull;
		uint64_t t = 8'000'000'000ull;
		acc.MarkGuestFrameStart(t);
		t += 4 * kMs;
		acc.OnNetFrameCompleted(t, 200'000ull, /*wasResim=*/false, /*burstCont=*/false, t + kMs);
		const uint64_t f0Wall = t + kMs;
		t = f0Wall + 11'700'000ull;
		acc.MarkGuestFrameStart(t);
		t += 3'900'000ull;
		acc.OnNetFrameCompleted(t, 200'000ull, /*wasResim=*/false, /*burstCont=*/false, t + 1'100'000ull);
		CHECK(acc.Snapshot().simSamples == 2u);
		CHECK(acc.Snapshot().wallSamples == 1u);

		// 1. Unconfirmed speculative KO -> HookOnEnterResult pauses NON-DESTRUCTIVELY:
		//    g_matchPerfArmed stays true, g_matchResultEntered stays false, and speculative
		//    Results frames do not pollute combat stats.
		VulkanShaderObs::SetSpeculativeResultPaused(true);
		acc.SetSpeculativePaused(true);
		CHECK(acc.IsArmed());
		CHECK(acc.IsSpeculativePaused());
		CHECK(!acc.IsRecordingActive());
		CHECK(!VulkanShaderObs::IsMatchResultEntered());
		CHECK(VulkanShaderObs::IsSpeculativeResultPaused());
		CHECK(!VulkanShaderObs::IsInMatchCombatWindow());

		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 25000u); // speculative Results stall
		acc.RecordSimSampleUs(99000u);
		acc.RecordWallSampleUs(99000u);
		CHECK(acc.Snapshot().simSamples == 2u);
		CHECK(acc.Snapshot().wallSamples == 1u);
		CHECK(acc.Snapshot().hitches20ms == 0u);

		// 2. Rollback rewinds past the speculative KO (opponent teched / survived!):
		//    non-destructive pause clears cleanly and combat tracking resumes with all prior
		//    samples preserved and zero artificial wall hitch across the paused gap.
		VulkanShaderObs::SetSpeculativeResultPaused(false);
		acc.SetSpeculativePaused(false);
		CHECK(acc.IsArmed());
		CHECK(!acc.IsSpeculativePaused());
		CHECK(acc.IsRecordingActive());
		VulkanShaderObs::SetInMatchCombatWindow(
			VulkanShaderObs::ComputeInMatchCombatWindow(
				true, true, 602u, false,
				VulkanShaderObs::IsMatchResultEntered() || VulkanShaderObs::IsSpeculativeResultPaused()));
		CHECK(VulkanShaderObs::IsInMatchCombatWindow());

		// Real combat shader stall and frames AFTER rollback rewind MUST be recorded!
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 8000u);
		t += 120 * kMs; // large gap while paused must re-anchor m_lastPresentedWallNs, NOT record a 120ms hitch!
		acc.MarkGuestFrameStart(t);
		t += 4 * kMs;
		acc.OnNetFrameCompleted(t, 200'000ull, /*wasResim=*/false, /*burstCont=*/false, t + kMs);
		const uint64_t fResumeWall = t + kMs;
		t = fResumeWall + 11'700'000ull;
		acc.MarkGuestFrameStart(t);
		t += 4 * kMs;
		acc.OnNetFrameCompleted(t, 200'000ull, /*wasResim=*/false, /*burstCont=*/false, t + kMs);

		const auto postRewind = acc.Snapshot();
		CHECK(postRewind.simSamples == 4u);
		CHECK(postRewind.wallSamples == 2u);
		CHECK(postRewind.hitches20ms == 0u);

		// 3. Real confirmed KO commits -> permanently freezes shader/perf tracking.
		VulkanShaderObs::NotifyMatchResultEntered();
		acc.Freeze();
		CHECK(!acc.IsArmed());
		CHECK(!acc.IsSpeculativePaused());
		CHECK(VulkanShaderObs::IsMatchResultEntered());
		CHECK(!VulkanShaderObs::IsSpeculativeResultPaused());
		VulkanShaderObs::RecordPipelineCacheMiss(/*isRenderThread=*/true, 30000u); // confirmed Results stall

		const VulkanShaderObsStats vkSnap = VulkanRenderer_SnapshotAndResetMatchStats();
		CHECK(vkSnap.syncCompileStalls == 4u);
		CHECK(vkSnap.syncCompileStallsInMatch == 2u); // pre-KO combat + post-rewind combat ONLY!
		VulkanRenderer_ResetMatchStats();
	}

	void TestHardwareSanitizationPerfModeAndJsonPayload()
	{
		using namespace ForGloryOnline::CoreBackend;

		// 1. Hardware label sanitization: whitespace collapse, control/non-ASCII strip, 96-char cap
		CHECK(SanitizeMatchTelemetryHardwareLabel("  AMD   Ryzen 9\t9900X  \r\n") == "AMD Ryzen 9 9900X");
		const std::string dirty = "\x01\x07NVIDIA\xC3\xA9 GeForce RTX 5080   " + std::string(150, 'Z');
		const std::string clean = SanitizeMatchTelemetryHardwareLabel(dirty, 96u);
		CHECK(clean.size() == 96u);
		CHECK(clean.rfind("NVIDIA GeForce RTX 5080 ", 0) == 0);
		for (unsigned char c : clean)
			CHECK(c >= 0x20u && c <= 0x7Eu);

		// 2. Perf mode sanitization & resolution from env and active graphic packs
		CHECK(SanitizeMatchTelemetryPerfMode("  720P!@#\x01  ") == "720p");
		CHECK(SanitizeMatchTelemetryPerfMode(std::string(64, 'a')).size() == 24u);
		CHECK(ResolveMatchTelemetryPerfMode("potato", {}) == "540p");
		CHECK(ResolveMatchTelemetryPerfMode("balanced", {}) == "720p");
		CHECK(ResolveMatchTelemetryPerfMode("1440P", {}) == "1440p");
		CHECK(ResolveMatchTelemetryPerfMode(nullptr, {}) == "1080p");
		CHECK(ResolveMatchTelemetryPerfMode("off", {
			{ "4GloryResolutionScale", "960x540 (540p Potato)" },
			{ "4GloryLowSpecVisuals", "Potato (25% Shadows, Low Effects)" },
		}) == "540p");
		CHECK(ResolveMatchTelemetryPerfMode(nullptr, {
			{ "4GloryResolutionScale", "1280x720 (720p Performance)" },
		}) == "720p");
		CHECK(ResolveMatchTelemetryPerfMode(nullptr, {
			{ "4GloryDisplay", "2560x1440 (1440p)" },
		}) == "1440p");

		// 3. Full JSON payload serialization & hostile clamping
		MatchTelemetryPayload p{};
		p.matchId = "m-perf-test:g1";
		p.mode = "for_glory_1v1";
		p.modHash = "vanilla";
		p.region = "us-east";
		p.clientVersion = "0.3.28-cemu-poyo";
		p.route = "direct-v4";
		p.rttMs = 24;
		p.jitterMs = 2;
		p.delayFrames = 2;
		p.framesPlayed = 7200;
		p.endReason = "complete";
		p.shaderSyncStalls = 4;
		p.shaderSyncStallsInMatch = 1;
		p.simP50Us = 4150;
		p.simP95Us = 6800;
		p.simP99Us = 8900;
		p.resimMaxUs = 14200;
		p.frameP50Ms = 16.68;
		p.frameP95Ms = 17.44;
		p.frameP99Ms = 19.12;
		p.frameMaxMs = 24.85;
		p.hitches20ms = 3;
		p.hitches33ms = 0;
		p.liveSimFrames = 3600u;
		p.liveSwapsPresented = 3598u;
		p.liveSwapsAborted = 2u;
		p.presentHoldNegElapsed = 0u;
		p.presentP50Ms = 16.67;
		p.presentP95Ms = 17.24;
		p.presentP99Ms = 18.88;
		p.cpuModel = "  AMD   Ryzen 9 9900X  ";
		p.cpuCores = 12;
		p.gpuName = "NVIDIA GeForce RTX 5080";
		p.gpuDriver = "582.78";
		p.shaderPipelineMode = "stateless_gpl_spirv";
		p.shaderProbeResult = "demoted_legacy_gpl";
		p.shaderProbeTimeUs = 2450u;
		p.shaderProbeFallbackReason = "q0_tex_uv_varyings";
		p.shaderProbeSchemaVer = 1u;
		p.ramGb = 64;
		p.perfMode = "1080P";
		p.core2Enabled = false;
		p.fighterIds = { 13u, 39u };

		const std::string json = BuildMatchTelemetryJson(p);
		CHECK(!json.empty() && json.size() < kMatchTelemetryMaxJsonBytes);
		picojson::value v;
		const std::string err = picojson::parse(v, json);
		CHECK(err.empty() && v.is<picojson::object>());
		const auto& o = v.get<picojson::object>();
		CHECK(o.at("sim_p50_us").get<double>() == 4150.0);
		CHECK(o.at("sim_p95_us").get<double>() == 6800.0);
		CHECK(o.at("sim_p99_us").get<double>() == 8900.0);
		CHECK(o.at("resim_max_us").get<double>() == 14200.0);
		CHECK(std::fabs(o.at("frame_p50_ms").get<double>() - 16.7) < 1e-6);
		CHECK(std::fabs(o.at("frame_p95_ms").get<double>() - 17.4) < 1e-6);
		CHECK(std::fabs(o.at("frame_p99_ms").get<double>() - 19.1) < 1e-6);
		CHECK(std::fabs(o.at("frame_max_ms").get<double>() - 24.9) < 1e-6);
		CHECK(o.at("hitches_20ms").get<double>() == 3.0);
		CHECK(o.at("hitches_33ms").get<double>() == 0.0);
		CHECK(o.at("live_sim_frames").get<double>() == 3600.0);
		CHECK(o.at("live_swaps_presented").get<double>() == 3598.0);
		CHECK(o.at("live_swaps_aborted").get<double>() == 2.0);
		CHECK(o.at("present_hold_neg_elapsed").get<double>() == 0.0);
		CHECK(std::fabs(o.at("present_p50_ms").get<double>() - 16.7) < 1e-6);
		CHECK(std::fabs(o.at("present_p95_ms").get<double>() - 17.2) < 1e-6);
		CHECK(std::fabs(o.at("present_p99_ms").get<double>() - 18.9) < 1e-6);
		CHECK(o.at("shader_sync_stalls_in_match").get<double>() == 1.0);
		CHECK(o.at("cpu_model").get<std::string>() == "AMD Ryzen 9 9900X");
		CHECK(o.at("cpu_cores").get<double>() == 12.0);
		CHECK(o.at("gpu_name").get<std::string>() == "NVIDIA GeForce RTX 5080");
		CHECK(o.at("gpu_driver").get<std::string>() == "582.78");
		CHECK(o.at("shader_pipeline_mode").get<std::string>() == "stateless_gpl_spirv");
		CHECK(o.at("shader_probe_result").get<std::string>() == "demoted_legacy_gpl");
		CHECK(o.at("shader_probe_time_us").get<double>() == 2450.0);
		CHECK(o.at("shader_probe_fallback_reason").get<std::string>() == "q0_tex_uv_varyings");
		CHECK(o.at("shader_probe_schema_ver").get<double>() == 1.0);
		CHECK(o.at("ram_gb").get<double>() == 64.0);
		CHECK(o.at("perf_mode").get<std::string>() == "1080p");
		CHECK(o.at("core2_enabled").get<bool>() == false);
		CHECK(o.at("fighter_ids").is<picojson::array>());
		{
			const auto& fids = o.at("fighter_ids").get<picojson::array>();
			CHECK(fids.size() == 2u);
			CHECK(fids[0].get<double>() == 13.0);
			CHECK(fids[1].get<double>() == 39.0);
		}

		// 3b. fighter_ids hostile filtering (0xFF / >254 dropped, >8 capped, empty -> null)
		{
			MatchTelemetryPayload fHostile = p;
			fHostile.fighterIds = { 0u, 255u, 14u, 999u, 3u, 52u, 1u, 2u, 4u, 5u, 6u, 7u };
			picojson::value fv;
			CHECK(picojson::parse(fv, BuildMatchTelemetryJson(fHostile)).empty() && fv.is<picojson::object>());
			const auto& fids = fv.get<picojson::object>().at("fighter_ids").get<picojson::array>();
			CHECK(fids.size() == 8u);
			CHECK(fids[0].get<double>() == 0.0);
			CHECK(fids[1].get<double>() == 14.0);
			CHECK(fids[2].get<double>() == 3.0);
			CHECK(fids[3].get<double>() == 52.0);
			CHECK(fids[7].get<double>() == 5.0);

			MatchTelemetryPayload fEmpty = p;
			fEmpty.fighterIds = { 255u, 500u };
			picojson::value ev2;
			CHECK(picojson::parse(ev2, BuildMatchTelemetryJson(fEmpty)).empty() && ev2.is<picojson::object>());
			CHECK(ev2.get<picojson::object>().at("fighter_ids").is<picojson::null>());
		}

		// 4. Hostile float (NaN/Inf/negative) & in-match > total clamping in C++ serializer
		MatchTelemetryPayload hostile = p;
		hostile.frameP50Ms = std::numeric_limits<double>::quiet_NaN();
		hostile.frameP95Ms = std::numeric_limits<double>::infinity();
		hostile.frameP99Ms = -15.0;
		hostile.frameMaxMs = 999999.0;
		hostile.liveSimFrames = 99999999ull;
		hostile.liveSwapsAborted = 99999999ull;
		hostile.presentP50Ms = std::numeric_limits<double>::quiet_NaN();
		hostile.presentP95Ms = -4.0;
		hostile.presentP99Ms = 999999.0;
		hostile.shaderSyncStalls = 2;
		hostile.shaderSyncStallsInMatch = 99;
		hostile.cpuCores = 0;
		hostile.ramGb = 0;
		hostile.gpuDriver = "  582.78<script>/../\x01  ";
		hostile.shaderPipelineMode = "invalid_driver_mode";
		hostile.shaderProbeResult = "bogus_probe_result";
		hostile.shaderProbeTimeUs = 999999999ull;
		hostile.shaderProbeFallbackReason = "bogus_reason";
		hostile.shaderProbeSchemaVer = 0u;
		const std::string hJson = BuildMatchTelemetryJson(hostile);
		picojson::value hv;
		CHECK(picojson::parse(hv, hJson).empty() && hv.is<picojson::object>());
		const auto& ho = hv.get<picojson::object>();
		CHECK(ho.at("frame_p50_ms").is<picojson::null>());
		CHECK(ho.at("frame_p95_ms").is<picojson::null>());
		CHECK(ho.at("frame_p99_ms").get<double>() == 0.0);
		CHECK(ho.at("frame_max_ms").get<double>() == 60000.0);
		CHECK(ho.at("live_sim_frames").get<double>() == 10000000.0);
		CHECK(ho.at("live_swaps_aborted").get<double>() == 10000000.0);
		CHECK(ho.at("present_p50_ms").is<picojson::null>());
		CHECK(ho.at("present_p95_ms").get<double>() == 0.0);
		CHECK(ho.at("present_p99_ms").get<double>() == 60000.0);
		CHECK(ho.at("shader_sync_stalls_in_match").get<double>() == 2.0);
		CHECK(ho.at("cpu_cores").is<picojson::null>());
		CHECK(ho.at("ram_gb").is<picojson::null>());
		CHECK(ho.at("gpu_driver").get<std::string>() == "582.78script..");
		CHECK(ho.at("shader_pipeline_mode").get<std::string>() == "unknown");
		CHECK(ho.at("shader_probe_result").is<picojson::null>());
		CHECK(ho.at("shader_probe_time_us").get<double>() == 60000000.0);
		CHECK(ho.at("shader_probe_fallback_reason").is<picojson::null>());
		CHECK(ho.at("shader_probe_schema_ver").is<picojson::null>());

		// 4b. Legacy-absent presented-frame & shader-probe fields serialize cleanly as null
		{
			MatchTelemetryPayload noPresent = p;
			noPresent.liveSimFrames.reset();
			noPresent.liveSwapsPresented.reset();
			noPresent.liveSwapsAborted.reset();
			noPresent.presentHoldNegElapsed.reset();
			noPresent.presentP50Ms.reset();
			noPresent.presentP95Ms.reset();
			noPresent.presentP99Ms.reset();
			noPresent.shaderProbeResult.reset();
			noPresent.shaderProbeTimeUs.reset();
			noPresent.shaderProbeFallbackReason.reset();
			noPresent.shaderProbeSchemaVer.reset();
			picojson::value npv;
			CHECK(picojson::parse(npv, BuildMatchTelemetryJson(noPresent)).empty() && npv.is<picojson::object>());
			const auto& npo = npv.get<picojson::object>();
			CHECK(npo.at("live_sim_frames").is<picojson::null>());
			CHECK(npo.at("live_swaps_presented").is<picojson::null>());
			CHECK(npo.at("live_swaps_aborted").is<picojson::null>());
			CHECK(npo.at("present_hold_neg_elapsed").is<picojson::null>());
			CHECK(npo.at("present_p50_ms").is<picojson::null>());
			CHECK(npo.at("present_p95_ms").is<picojson::null>());
			CHECK(npo.at("present_p99_ms").is<picojson::null>());
			CHECK(npo.at("shader_probe_result").is<picojson::null>());
			CHECK(npo.at("shader_probe_time_us").is<picojson::null>());
			CHECK(npo.at("shader_probe_fallback_reason").is<picojson::null>());
			CHECK(npo.at("shader_probe_schema_ver").is<picojson::null>());
		}

		// 5. JSON escaping round-trip with '"' and '\' in cpuModel and gpuName
		MatchTelemetryPayload escaped = p;
		escaped.cpuModel = "AMD \"Zen 5\" \\ Ryzen 9";
		escaped.gpuName = "NVIDIA \\ \"RTX\" 5080";
		const std::string escJson = BuildMatchTelemetryJson(escaped);
		picojson::value ev;
		CHECK(picojson::parse(ev, escJson).empty() && ev.is<picojson::object>());
		const auto& eo = ev.get<picojson::object>();
		CHECK(eo.at("cpu_model").get<std::string>() == "AMD \"Zen 5\" \\ Ryzen 9");
		CHECK(eo.at("gpu_name").get<std::string>() == "NVIDIA \\ \"RTX\" 5080");
	}

	void TestAtomicGameStatusFileWrite()
	{
		using namespace ForGloryOnline::CoreBackend;
		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path() / "forglory_atomic_status_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);
		const std::filesystem::path statusPath = tmpDir / "game-status.json";

		// Initial atomic write must succeed and produce valid JSON.
		CHECK(AtomicWriteFileBytes(statusPath, R"({"state":"idle","seq":0})"));

		// Concurrent reader stress: while writer performs 200 atomic replacements,
		// reader (using Node.js/libuv FILE_SHARE_READ|WRITE|DELETE semantics on Windows)
		// must NEVER see missing/empty/corrupt/partial JSON!
		std::atomic<bool> done{ false };
		std::atomic<uint64_t> readsOk{ 0u };
		std::atomic<uint64_t> readsCorrupt{ 0u };
		std::atomic<uint64_t> readsMissing{ 0u };
		std::thread reader([&]() {
			while (!done.load(std::memory_order_acquire))
			{
				std::string raw;
				bool opened = false;
#if defined(_WIN32)
				HANDLE h = ::CreateFileW(
					statusPath.c_str(),
					GENERIC_READ,
					FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
					nullptr,
					OPEN_EXISTING,
					FILE_ATTRIBUTE_NORMAL,
					nullptr);
				if (h != INVALID_HANDLE_VALUE)
				{
					opened = true;
					char buf[4096];
					DWORD nRead = 0;
					while (::ReadFile(h, buf, sizeof(buf), &nRead, nullptr) && nRead > 0)
						raw.append(buf, nRead);
					::CloseHandle(h);
				}
				else
				{
					const DWORD err = ::GetLastError();
					if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
						readsMissing.fetch_add(1u, std::memory_order_relaxed);
					continue;
				}
#else
				std::ifstream in(statusPath, std::ios::in | std::ios::binary);
				if (!in.is_open())
				{
					std::error_code exEc;
					if (!std::filesystem::exists(statusPath, exEc))
						readsMissing.fetch_add(1u, std::memory_order_relaxed);
					continue;
				}
				opened = true;
				std::ostringstream ss;
				ss << in.rdbuf();
				raw = ss.str();
#endif
				if (!opened)
					continue;
				picojson::value v;
				if (raw.empty() || !picojson::parse(v, raw).empty() || !v.is<picojson::object>())
				{
					readsCorrupt.fetch_add(1u, std::memory_order_relaxed);
				}
				else
				{
					readsOk.fetch_add(1u, std::memory_order_relaxed);
				}
			}
		});

		for (int i = 1; i <= 200; ++i)
		{
			const std::string body = "{\"state\":\"" + std::string((i & 1) ? "busy" : "idle") +
			                         "\",\"seq\":" + std::to_string(i) + ",\"pad\":\"" +
			                         std::string(static_cast<size_t>((i % 32) * 16 + 16), 'x') + "\"}";
			CHECK(AtomicWriteFileBytes(statusPath, body));
		}
		done.store(true, std::memory_order_release);
		reader.join();

		CHECK(readsMissing.load() == 0u);
		CHECK(readsCorrupt.load() == 0u);
		CHECK(readsOk.load() > 0u);

#if defined(_WIN32)
		// Non-deletable lock failure MUST leave existing game-status.json completely intact
		// (NEVER delete destination before rename) and clean up temp file.
		{
			HANDLE lockH = ::CreateFileW(
				statusPath.c_str(),
				GENERIC_READ,
				FILE_SHARE_READ,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			CHECK(lockH != INVALID_HANDLE_VALUE);
			if (lockH != INVALID_HANDLE_VALUE)
			{
				CHECK(!AtomicWriteFileBytes(statusPath, R"({"state":"corrupted_if_replaced"})"));
				::CloseHandle(lockH);
			}
		}
#endif

		// Final contents must match last write and zero temp files should remain.
		{
			std::ifstream in(statusPath, std::ios::in | std::ios::binary);
			CHECK(in.is_open());
			std::ostringstream ss;
			ss << in.rdbuf();
			picojson::value v;
			CHECK(picojson::parse(v, ss.str()).empty() && v.is<picojson::object>());
			CHECK(v.get<picojson::object>().at("seq").get<double>() == 200.0);
		}
		size_t leftoverTmp = 0u;
		for (const auto& entry : std::filesystem::directory_iterator(tmpDir, ec))
		{
			const std::string fn = entry.path().filename().string();
			if (fn.find(".tmp.") != std::string::npos)
				++leftoverTmp;
		}
		CHECK(leftoverTmp == 0u);

		std::filesystem::remove_all(tmpDir, ec);
	}

	void TestParallelCore2AudioActiveAndReplayExitWiring()
	{
		const std::filesystem::path rollbackCppPath =
			std::filesystem::path(CEMU_REPO_ROOT_DIR) / "src/Cafe/Rollback/Rollback.cpp";
		std::ifstream ifs(rollbackCppPath, std::ios::binary);
		CHECK(ifs.is_open());
		std::ostringstream oss;
		oss << ifs.rdbuf();
		const std::string src = oss.str();

		// P2 regression: SetParallelCore2AudioActive(...) MUST actually be called (not dead code)
		// when engaging/disengaging rollback so g_matchPerf.ArmForMatch observes the live Core 2 state.
		const size_t defPos = src.find("void SetParallelCore2AudioActive(");
		CHECK(defPos != std::string::npos);
		const bool calledBeforeDef = (src.find("SetParallelCore2AudioActive(") < defPos);
		const bool calledAfterDef = (src.find("SetParallelCore2AudioActive(", defPos + 40) != std::string::npos);
		CHECK(calledBeforeDef || calledAfterDef);

		// P2 regression: replay exit (doCleanExit / doReturnToCss) MUST rebuild Core 2 run-queue
		// counts under ScopedParallelCore2Pause when clearing g_replayPlaybackActiveAtomic while
		// g_sessionRunning may still be true.
		const size_t exitPos = src.find("if (doCleanExit");
		CHECK(exitPos != std::string::npos);
		const std::string exitBlock = src.substr(exitPos, std::min<size_t>(1200u, src.size() - exitPos));
		CHECK(exitBlock.find("Rollback_RebuildCoreRunQueueCounts()") != std::string::npos);
		CHECK(exitBlock.find("ScopedParallelCore2Pause") != std::string::npos);
	}
} // namespace

int main()
{
	TestHistogramPercentilesAndHitches();
	TestFrameLoopSimVsResimVsWallSeparation();
	TestShaderSyncStallsInMatchSplitAndReset();
	TestAccumulatorResetBetweenGame1AndGame2();
	TestFreezeOnResultEntryBlocksResultsLeak();
	TestSpeculativeKoRollbackRewindKeepsCombatTelemetryArmed();
	TestHardwareSanitizationPerfModeAndJsonPayload();
	TestAtomicGameStatusFileWrite();
	TestParallelCore2AudioActiveAndReplayExitWiring();

	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuPerfHitchTelemetryTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuPerfHitchTelemetryTest PASSED (all assertions green)\n");
	return 0;
}
