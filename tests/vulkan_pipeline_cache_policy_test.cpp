// Unit & regression tests for Vulkan pipeline cache save scheduling,
// persistent non-zero-filling scratch buffer reuse, decoupled worker
// VkPipelineCache routing, Intel Windows compile-thread capping, and
// render-thread pipeline probe stall observability.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCachePolicy.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_pipeline_cache_policy_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define PC_CHECK(expr) Check((expr), #expr, __LINE__)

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

	void TestSchedulerNeverFlushesDuringActiveMatch()
	{
		VulkanPipelineCachePolicy::PipelineCacheSaveScheduler sched(90'000, 15'000, 2'000);
		uint64_t nowMs = 1'000;

		// Enter match and fire dirty notifications continuously for 10 minutes.
		for (int sec = 0; sec < 600; ++sec)
		{
			nowMs += 1'000;
			if (sec % 5 == 0)
				sched.OnDirtyNotification(nowMs);
			PC_CHECK(!sched.ShouldFlush(nowMs, /*inActiveMatch=*/true, /*shuttingDown=*/false));
		}

		// Match ends at nowMs: wait settle window (2s) before flushing once.
		PC_CHECK(!sched.ShouldFlush(nowMs, /*inActiveMatch=*/false, /*shuttingDown=*/false));
		PC_CHECK(sched.HasPendingMatchEndFlush());
		PC_CHECK(!sched.ShouldFlush(nowMs + 1'500, /*inActiveMatch=*/false, /*shuttingDown=*/false));
		PC_CHECK(sched.ShouldFlush(nowMs + 2'000, /*inActiveMatch=*/false, /*shuttingDown=*/false));

		sched.OnFlushComplete(nowMs + 2'000, /*savedToDisk=*/true);
		PC_CHECK(!sched.IsDirty());
		PC_CHECK(!sched.HasPendingMatchEndFlush());
		PC_CHECK(!sched.ShouldFlush(nowMs + 3'000, /*inActiveMatch=*/false, /*shuttingDown=*/false));
	}

	void TestSchedulerAbortsMatchEndFlushIfNextMatchStarts()
	{
		VulkanPipelineCachePolicy::PipelineCacheSaveScheduler sched(90'000, 15'000, 2'000);
		sched.OnDirtyNotification(10'000);
		PC_CHECK(!sched.ShouldFlush(10'000, /*inActiveMatch=*/true, /*shuttingDown=*/false));
		// Match ends at 20s.
		PC_CHECK(!sched.ShouldFlush(20'000, /*inActiveMatch=*/false, /*shuttingDown=*/false));
		PC_CHECK(sched.HasPendingMatchEndFlush());
		// Next match starts at 21s before settle completes -> must NOT flush!
		PC_CHECK(!sched.ShouldFlush(21'000, /*inActiveMatch=*/true, /*shuttingDown=*/false));
		PC_CHECK(!sched.HasPendingMatchEndFlush());
		PC_CHECK(!sched.ShouldFlush(50'000, /*inActiveMatch=*/true, /*shuttingDown=*/false));
		// Shutdown while still dirty always flushes cleanly.
		PC_CHECK(sched.ShouldFlush(51'000, /*inActiveMatch=*/true, /*shuttingDown=*/true));
	}

	void TestSchedulerMenuBurstCoalescingAndCooldown()
	{
		VulkanPipelineCachePolicy::PipelineCacheSaveScheduler sched(90'000, 15'000, 2'000);
		// Burst of 50 notifications in menus over 10 seconds.
		for (uint64_t i = 0; i < 50; ++i)
		{
			const uint64_t t = 1'000 + i * 200;
			sched.OnDirtyNotification(t);
			PC_CHECK(!sched.ShouldFlush(t, false, false));
		}
		// 14.9s after first dirty notification: still coalescing.
		PC_CHECK(!sched.ShouldFlush(15'900, false, false));
		// 15.0s after first dirty notification: first flush permitted.
		PC_CHECK(sched.ShouldFlush(16'000, false, false));
		sched.OnFlushComplete(16'000, true);

		// Immediately dirty again at 17s: must obey 90s menu cooldown (until 106s).
		sched.OnDirtyNotification(17'000);
		PC_CHECK(!sched.ShouldFlush(35'000, false, false));
		PC_CHECK(!sched.ShouldFlush(60'000, false, false));
		PC_CHECK(!sched.ShouldFlush(105'999, false, false));
		PC_CHECK(sched.ShouldFlush(106'000, false, false));
		sched.OnFlushComplete(106'000, true);

		// Clean state on shutdown does not force a redundant write.
		PC_CHECK(!sched.ShouldFlush(107'000, false, true));

		// P2 regression: when worker pipeline cache merge is deferred (try_to_lock failed),
		// OnFlushComplete(..., keepDirty=true) MUST preserve dirty state so shutdown flushes it.
		sched.OnDirtyNotification(110'000);
		PC_CHECK(sched.ShouldFlush(200'000, false, false));
		sched.OnFlushComplete(200'000, /*savedToDisk=*/true, /*keepDirty=*/true);
		PC_CHECK(sched.IsDirty());
		PC_CHECK(!sched.ShouldFlush(250'000, false, false)); // still respects 90s menu cooldown
		PC_CHECK(sched.ShouldFlush(250'000, false, /*shuttingDown=*/true)); // shutdown MUST flush deferred worker cache!
		sched.OnFlushComplete(250'000, /*savedToDisk=*/true, /*keepDirty=*/false);
		PC_CHECK(!sched.IsDirty());
	}

	void TestPersistentScratchBufferReuse()
	{
		VulkanPipelineCachePolicy::PersistentScratchBuffer buf;
		constexpr size_t kMaxBytes = 1024ull * 1024ull;

		PC_CHECK(buf.Capacity() == 0);
		PC_CHECK(buf.ReallocationCount() == 0);
		PC_CHECK(buf.EnsureCapacity(64 * 1024, kMaxBytes));
		const uint8_t* firstPtr = buf.Data();
		const size_t firstCap = buf.Capacity();
		PC_CHECK(firstPtr != nullptr);
		PC_CHECK(firstCap >= 64 * 1024);
		PC_CHECK(buf.ReallocationCount() == 1);

		// Repeated saves <= capacity must reuse the same buffer with zero reallocations.
		for (int i = 0; i < 20; ++i)
		{
			PC_CHECK(buf.EnsureCapacity(64 * 1024, kMaxBytes));
			PC_CHECK(buf.Data() == firstPtr);
			PC_CHECK(buf.ReallocationCount() == 1);
		}

		// Exceeding capacity grows cleanly with headroom.
		PC_CHECK(buf.EnsureCapacity(firstCap + 4096, kMaxBytes));
		PC_CHECK(buf.Capacity() >= firstCap + 4096);
		PC_CHECK(buf.ReallocationCount() == 2);

		// Exceeding cap fails cleanly without mutating existing buffer.
		const size_t capBeforeFail = buf.Capacity();
		PC_CHECK(!buf.EnsureCapacity(kMaxBytes + 1, kMaxBytes));
		PC_CHECK(buf.Capacity() == capBeforeFail);
	}

	void TestWorkerCacheRoutingAndIntelThreadCap()
	{
		using VulkanPipelineCachePolicy::PipelineCacheTarget;

		// Intel Windows driver detection vs Mesa ANV / NVIDIA / AMD.
		PC_CHECK(VulkanPipelineCachePolicy::IsIntelWindowsVulkanDriver(0x8086u, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS));
		PC_CHECK(VulkanPipelineCachePolicy::IsIntelWindowsVulkanDriver(0x8086u, static_cast<VkDriverId>(0)));
		PC_CHECK(!VulkanPipelineCachePolicy::IsIntelWindowsVulkanDriver(0x8086u, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA));
		PC_CHECK(!VulkanPipelineCachePolicy::IsIntelWindowsVulkanDriver(0x10DEu, VK_DRIVER_ID_NVIDIA_PROPRIETARY));
		PC_CHECK(!VulkanPipelineCachePolicy::IsIntelWindowsVulkanDriver(0x1002u, VK_DRIVER_ID_AMD_PROPRIETARY));

		// Compile thread count cap on Intel Windows (<= 2) vs normal scaling (<= 8).
		PC_CHECK(VulkanPipelineCachePolicy::ComputeCompileThreadCount(2, false) == 1u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeCompileThreadCount(6, false) == 5u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeCompileThreadCount(12, false) == 8u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeCompileThreadCount(2, true) == 1u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeCompileThreadCount(6, true) == 2u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeCompileThreadCount(12, true) == 2u);

		// Worker cache routing: only background async runtime compiles use Worker cache.
		PC_CHECK(VulkanPipelineCachePolicy::SelectPipelineCacheTarget(/*isRenderThread=*/false, /*showInOverlay=*/true, /*hasWorkerCache=*/true) == PipelineCacheTarget::Worker);
		PC_CHECK(VulkanPipelineCachePolicy::SelectPipelineCacheTarget(/*isRenderThread=*/false, /*showInOverlay=*/true, /*hasWorkerCache=*/false) == PipelineCacheTarget::Main);
		PC_CHECK(VulkanPipelineCachePolicy::SelectPipelineCacheTarget(/*isRenderThread=*/true, /*showInOverlay=*/true, /*hasWorkerCache=*/true) == PipelineCacheTarget::Main);
		PC_CHECK(VulkanPipelineCachePolicy::SelectPipelineCacheTarget(/*isRenderThread=*/true, /*showInOverlay=*/false, /*hasWorkerCache=*/true) == PipelineCacheTarget::Main);
		PC_CHECK(VulkanPipelineCachePolicy::SelectPipelineCacheTarget(/*isRenderThread=*/false, /*showInOverlay=*/false, /*hasWorkerCache=*/true) == PipelineCacheTarget::Main);
	}

	void TestRenderThreadProbeStallObservability()
	{
		// Both forceCompile=true and forceCompile=false render-thread runtime ops are measured.
		PC_CHECK(VulkanPipelineCachePolicy::ShouldMeasureRenderThreadPipelineOp(false, true, true));
		PC_CHECK(VulkanPipelineCachePolicy::ShouldMeasureRenderThreadPipelineOp(true, true, true));
		PC_CHECK(!VulkanPipelineCachePolicy::ShouldMeasureRenderThreadPipelineOp(true, false, true));
		PC_CHECK(!VulkanPipelineCachePolicy::ShouldMeasureRenderThreadPipelineOp(true, true, false));

		VulkanRenderer_ResetMatchStats();

		// Sub-threshold fast probe (500 us) updates peak probe time without flagging a stall.
		PC_CHECK(!VulkanShaderObs::RecordRenderThreadProbeLatency(500u, 20u));
		// Unexpected 180 ms probe lock stall on forceCompile=false MUST be flagged and reflected in maxCompileUs.
		PC_CHECK(VulkanShaderObs::RecordRenderThreadProbeLatency(180'000u, 179'500u));

		const VulkanShaderObsStats snap = VulkanRenderer_SnapshotAndResetMatchStats();
		PC_CHECK(snap.renderProbeStalls == 1u);
		PC_CHECK(snap.renderProbeMaxUs == 180'000u);
		PC_CHECK(snap.renderProbeLockWaitMaxUs == 179'500u);
		PC_CHECK(snap.maxCompileUs == 180'000u);
		// Must not falsely inflate syncCompileStallsInMatch.
		PC_CHECK(snap.syncCompileStalls == 0u);
		PC_CHECK(snap.syncCompileStallsInMatch == 0u);
	}

	void TestSourceLevelInvariants(const std::filesystem::path& repoRoot)
	{
		const std::string vkRendererSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp");
		const std::string saveThreadBody = ExtractFunctionBody(vkRendererSrc, "void VulkanRenderer::PipelineCacheSaveThread(");
		PC_CHECK(!saveThreadBody.empty());
		PC_CHECK(saveThreadBody.find("Rollback::IsActive()") != std::string::npos);
		PC_CHECK(saveThreadBody.find("std::vector<uint8_t> cacheData(size)") == std::string::npos);
		PC_CHECK(saveThreadBody.find("vkMergePipelineCaches") != std::string::npos);

		// P0 regression: PipelineCacheSaveThread MUST manage m_pipeline_cache_save_mutex strictly
		// via RAII std::unique_lock<std::shared_mutex> (zero raw lock/try_lock/unlock calls) so
		// attempt==2 VK_INCOMPLETE continue or any early return can NEVER leak the exclusive lock.
		PC_CHECK(saveThreadBody.find("std::unique_lock<std::shared_mutex>") != std::string::npos);
		PC_CHECK(saveThreadBody.find("m_pipeline_cache_save_mutex.try_lock()") == std::string::npos);
		PC_CHECK(saveThreadBody.find("m_pipeline_cache_save_mutex.lock()") == std::string::npos);
		PC_CHECK(saveThreadBody.find("m_pipeline_cache_save_mutex.unlock()") == std::string::npos);

		// P2 regression: deferred non-shutdown worker cache merge MUST keep scheduler dirty and
		// never exit on mid-write shutdown flip while dirty worker/main state remains unflushed.
		PC_CHECK(saveThreadBody.find("workerMergeDeferred") != std::string::npos);

		// P2 regression: ~VulkanRenderer() MUST stop CompileThreadPool_Stop() BEFORE joining
		// m_pipeline_cache_save_thread so late worker compiles are flushed cleanly on exit.
		const std::string dtorBody = ExtractFunctionBody(vkRendererSrc, "VulkanRenderer::~VulkanRenderer()");
		PC_CHECK(!dtorBody.empty());
		const size_t stopWorkersPos = dtorBody.find("PipelineCompiler::CompileThreadPool_Stop()");
		const size_t joinSavePos = dtorBody.find("m_pipeline_cache_save_thread.join()");
		PC_CHECK(stopWorkersPos != std::string::npos && joinSavePos != std::string::npos && stopWorkersPos < joinSavePos);

		const std::string compilerSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.cpp");
		const std::string compileBody = ExtractFunctionBody(compilerSrc, "bool PipelineCompiler::Compile(");
		PC_CHECK(!compileBody.empty());
		PC_CHECK(compileBody.find("const bool measureCompile = (forceCompile && showInOverlay);") == std::string::npos);
		PC_CHECK(compileBody.find("RecordRenderThreadProbeLatency") != std::string::npos);
		PC_CHECK(compileBody.find("m_worker_pipeline_cache") != std::string::npos);
	}
}

int main()
{
	TestSchedulerNeverFlushesDuringActiveMatch();
	TestSchedulerAbortsMatchEndFlushIfNextMatchStarts();
	TestSchedulerMenuBurstCoalescingAndCooldown();
	TestPersistentScratchBufferReuse();
	TestWorkerCacheRoutingAndIntelThreadCap();
	TestRenderThreadProbeStallObservability();
	TestSourceLevelInvariants(CEMU_REPO_ROOT_DIR);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanPipelineCachePolicyTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanPipelineCachePolicyTest: PASS\n");
	return 0;
}
