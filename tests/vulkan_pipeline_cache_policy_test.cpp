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
#include <set>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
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

		// Stateless Vulkan GPL stage workers MUST target Main (disk-loaded VkPipelineCache)
		// so warm boots hit cached driver stage libraries immediately instead of recompiling
		// every VS/PS cold against an unseeded empty worker cache.
		PC_CHECK(VulkanPipelineCachePolicy::SelectGplStageCacheTarget(/*isRenderThread=*/false, /*hasWorkerCache=*/true) == PipelineCacheTarget::Main);
		PC_CHECK(VulkanPipelineCachePolicy::SelectGplStageCacheTarget(/*isRenderThread=*/false, /*hasWorkerCache=*/false) == PipelineCacheTarget::Main);
		PC_CHECK(VulkanPipelineCachePolicy::SelectGplStageCacheTarget(/*isRenderThread=*/true, /*hasWorkerCache=*/true) == PipelineCacheTarget::Main);

		// GPL worker thread scaling and Intel Windows cap.
		PC_CHECK(VulkanPipelineCachePolicy::ComputeGplWorkerThreadCount(24, false, false) == 8u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeGplWorkerThreadCount(12, false, false) == 6u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeGplWorkerThreadCount(4, false, false) == 2u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeGplWorkerThreadCount(2, false, false) == 2u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeGplWorkerThreadCount(24, false, true) == 2u);
		PC_CHECK(VulkanPipelineCachePolicy::ComputeGplWorkerThreadCount(24, true, false) == 1u);
	}

	void TestGplShaderObservabilityMatchSummary()
	{
		VulkanRenderer_ResetMatchStats();

		// Background worker warm cache hit -> increments pipelinesCacheHit, NOT misses/stalls.
		VulkanShaderObs::RecordGplStageCompile(/*isRenderThread=*/false, /*isCacheHit=*/true, 350u);
		// Background worker cold compile -> increments pipelinesCacheMiss + pipelinesAsyncCompiled.
		VulkanShaderObs::RecordGplStageCompile(/*isRenderThread=*/false, /*isCacheHit=*/false, 12'000u);
		// Render-thread inline compile inside CompileStageInternal is a no-op (accounted once by RecordGplSyncWait).
		VulkanShaderObs::RecordGplStageCompile(/*isRenderThread=*/true, /*isCacheHit=*/false, 25'000u);
		// Async draw skip during in-flight stage compile.
		VulkanShaderObs::RecordAsyncDrawSkip();
		VulkanShaderObs::RecordAsyncDrawSkip();

		// Blocking render-thread syncWait BEFORE GO! (combat window false): counts syncCompileStalls, NOT syncCompileStallsInMatch.
		VulkanShaderObs::SetInMatchCombatWindow(false);
		VulkanShaderObs::RecordGplSyncWait(/*allStagesCacheHit=*/false, 18'000u);

		// Blocking render-thread syncWait DURING post-GO! combat (combat window true): counts syncCompileStallsInMatch!
		VulkanShaderObs::SetInMatchCombatWindow(true);
		VulkanShaderObs::RecordGplSyncWait(/*allStagesCacheHit=*/false, 42'000u);

		// Fast syncWait where all stages hit disk cache: counts hit, zero sync stalls.
		VulkanShaderObs::RecordGplSyncWait(/*allStagesCacheHit=*/true, 400u);

		// Unexpected >= 4 ms wait even on cache hit still trips renderProbeStalls / maxCompileUs.
		VulkanShaderObs::RecordGplSyncWait(/*allStagesCacheHit=*/true, 55'000u);

		const VulkanShaderObsStats snap = VulkanRenderer_SnapshotAndResetMatchStats();
		PC_CHECK(snap.pipelinesCacheHit == 3u);
		PC_CHECK(snap.pipelinesCacheMiss == 3u);
		PC_CHECK(snap.pipelinesAsyncCompiled == 1u);
		PC_CHECK(snap.asyncDrawSkips == 2u);
		PC_CHECK(snap.syncCompileStalls == 2u);
		PC_CHECK(snap.syncCompileStallsInMatch == 1u);
		PC_CHECK(snap.syncCompileTotalUs == 60'000u);
		PC_CHECK(snap.renderProbeStalls == 1u);
		PC_CHECK(snap.maxCompileUs == 55'000u);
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

	void TestModePartitionedDriverPipelineCacheIsolation()
	{
		constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144F00ull;

		// All shader pipeline modes produce strictly distinct driver cache filenames and
		// never collide with the legacy unpartitioned "{titleId:016x}.bin" blob.
		const std::string legacyName =
			VulkanPipelineCachePolicy::BuildLegacyUnpartitionedDriverPipelineCacheFilename(kSmash4UsaTitleId);
		const std::string legacyTmp =
			VulkanPipelineCachePolicy::BuildLegacyUnpartitionedDriverPipelineCacheTempFilename(kSmash4UsaTitleId);
		PC_CHECK(legacyName == "0005000010144f00.bin");
		PC_CHECK(legacyTmp == "0005000010144f00.bin.tmp");

		const char* kModes[] = {
			"stateless_gpl_spirv",
			"stateless_gpl_glsl",
			"legacy_gpl",
			"legacy_gpl_nolto",
			"monolithic",
		};
		std::set<std::string> seen;
		seen.insert(legacyName);
		for (const char* mode : kModes)
		{
			const std::string name =
				VulkanPipelineCachePolicy::BuildDriverPipelineCacheFilename(kSmash4UsaTitleId, mode);
			const std::string tmp =
				VulkanPipelineCachePolicy::BuildDriverPipelineCacheTempFilename(kSmash4UsaTitleId, mode);
			PC_CHECK(name == std::string("0005000010144f00_") + mode + ".bin");
			PC_CHECK(tmp == name + ".tmp");
			PC_CHECK(seen.insert(name).second);
		}

		// Sanitization strips path traversal / punctuation and falls back to "unknown".
		PC_CHECK(VulkanPipelineCachePolicy::SanitizePipelineCacheModeTag("Stateless_GPL+SPIRV") == "stateless_gplspirv");
		PC_CHECK(VulkanPipelineCachePolicy::SanitizePipelineCacheModeTag("../evil/mode") == "evilmode");
		PC_CHECK(VulkanPipelineCachePolicy::SanitizePipelineCacheModeTag("") == "unknown");
		PC_CHECK(VulkanPipelineCachePolicy::SanitizePipelineCacheModeTag("///...") == "unknown");

		// VkPipelineCacheHeaderVersionOne validation: accepts exact match, rejects mismatches/truncation.
		const uint8_t uuidA[VK_UUID_SIZE] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
		const uint8_t uuidB[VK_UUID_SIZE] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,99 };
		VkPipelineCacheHeaderVersionOne hdr{};
		hdr.headerSize = sizeof(VkPipelineCacheHeaderVersionOne);
		hdr.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
		hdr.vendorID = 0x10DEu;
		hdr.deviceID = 0x1401u;
		std::memcpy(hdr.pipelineCacheUUID, uuidA, VK_UUID_SIZE);

		std::vector<uint8_t> blob(sizeof(hdr) + 64u, 0xABu);
		std::memcpy(blob.data(), &hdr, sizeof(hdr));
		PC_CHECK(VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), blob.size(), 0x10DEu, 0x1401u, uuidA));
		// Truncated / null
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(nullptr, blob.size(), 0x10DEu, 0x1401u, uuidA));
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), sizeof(hdr) - 1u, 0x10DEu, 0x1401u, uuidA));
		// Mismatched vendor / device / UUID
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), blob.size(), 0x1002u, 0x1401u, uuidA));
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), blob.size(), 0x10DEu, 0x24A0u, uuidA));
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), blob.size(), 0x10DEu, 0x1401u, uuidB));
		// Invalid headerSize / headerVersion
		VkPipelineCacheHeaderVersionOne badHdr = hdr;
		badHdr.headerSize = static_cast<uint32_t>(blob.size() + 1u);
		std::memcpy(blob.data(), &badHdr, sizeof(badHdr));
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), blob.size(), 0x10DEu, 0x1401u, uuidA));
		badHdr = hdr;
		badHdr.headerVersion = static_cast<VkPipelineCacheHeaderVersion>(99);
		std::memcpy(blob.data(), &badHdr, sizeof(badHdr));
		PC_CHECK(!VulkanPipelineCachePolicy::ValidateDriverPipelineCacheHeader(blob.data(), blob.size(), 0x10DEu, 0x1401u, uuidA));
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

		// P0 regression (#605/#606): shaderCache/driver/vk/ MUST be partitioned per shader
		// pipeline mode on BOTH load (CreatePipelineCache) and save (PipelineCacheSaveThread),
		// never loading or writing unpartitioned "{:016x}.bin" blobs across modes, and must
		// purge legacy unpartitioned blobs cleanly on open.
		PC_CHECK(saveThreadBody.find("BuildDriverPipelineCacheFilename") != std::string::npos);
		PC_CHECK(saveThreadBody.find("BuildDriverPipelineCacheTempFilename") != std::string::npos);
		PC_CHECK(saveThreadBody.find(R"(L"{:016x}.bin")") == std::string::npos);

		const std::string createCacheBody = ExtractFunctionBody(vkRendererSrc, "void VulkanRenderer::CreatePipelineCache(");
		PC_CHECK(!createCacheBody.empty());
		PC_CHECK(createCacheBody.find("BuildDriverPipelineCacheFilename") != std::string::npos);
		PC_CHECK(createCacheBody.find("BuildDriverPipelineCacheTempFilename") != std::string::npos);
		PC_CHECK(createCacheBody.find("BuildLegacyUnpartitionedDriverPipelineCacheFilename") != std::string::npos);
		PC_CHECK(createCacheBody.find("ValidateDriverPipelineCacheHeader") != std::string::npos);
		PC_CHECK(createCacheBody.find(R"("{:016x}.bin")") == std::string::npos);

		// Post-init GPL log line must report stateless_gpl vs legacy_gpl honestly (never "disabled"
		// when legacy_graphics_pipeline_library is active).
		const std::string ctorBody = ExtractFunctionBody(vkRendererSrc, "VulkanRenderer::VulkanRenderer()");
		PC_CHECK(!ctorBody.empty());
		PC_CHECK(ctorBody.find("FormatGplPostInitStatus") != std::string::npos);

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

		// P1 regression: VulkanGplCache must route stage compiles through SelectGplStageCacheTarget
		// (hitting disk-loaded m_pipeline_cache on boot), stop workers before pipeline save thread
		// join in ~VulkanRenderer(), lower non-urgent worker priority on Windows, and feed
		// VulkanShaderObs match-summary telemetry (RecordAsyncDrawSkip / RecordGplSyncWait /
		// RecordGplStageCompile / RecordPipelineCacheHit).
		const size_t stopGplPos = dtorBody.find("m_gplCache->StopWorkers()");
		PC_CHECK(stopGplPos != std::string::npos && stopGplPos < joinSavePos);

		const std::string gplSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanGplCache.cpp");
		const std::string gplCompileBody = ExtractFunctionBody(gplSrc, "void VulkanGplCache::CompileStageInternal(");
		PC_CHECK(!gplCompileBody.empty());
		PC_CHECK(gplCompileBody.find("SelectGplStageCacheTarget") != std::string::npos);
		PC_CHECK(gplCompileBody.find("RecordGplStageCompile") != std::string::npos);
		PC_CHECK(gplCompileBody.find("VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO_EXT") != std::string::npos);

		const std::string gplLinkBody = ExtractFunctionBody(gplSrc, "PipelineInfo* VulkanGplCache::GetOrLinkPipeline(");
		PC_CHECK(!gplLinkBody.empty());
		PC_CHECK(gplLinkBody.find("RecordAsyncDrawSkip") != std::string::npos);
		PC_CHECK(gplLinkBody.find("RecordGplSyncWait") != std::string::npos);
		PC_CHECK(gplLinkBody.find("RecordPipelineCacheHit") != std::string::npos);

		const std::string gplWorkerBody = ExtractFunctionBody(gplSrc, "void VulkanGplCache::WorkerThreadFunc(");
		PC_CHECK(!gplWorkerBody.empty());
		PC_CHECK(gplWorkerBody.find("THREAD_PRIORITY_BELOW_NORMAL") != std::string::npos);

		const std::string shaderVkSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.cpp");
		const std::string spirvCtorBody = ExtractFunctionBody(shaderVkSrc, "std::span<const uint32> spirvBinary)");
		PC_CHECK(!spirvCtorBody.empty());
		PC_CHECK(spirvCtorBody.find("RecordRuntimeShaderCompiled") != std::string::npos);

		// AMD Windows VkCache (*.parc) cross-mode poisoning isolation invariants:
		// main.cpp must set AMD_VK_ENABLE_INTERNAL_PIPELINECACHING_TO_DISK=0 via
		// SetEnvironmentVariableA in wWinMain, main, and reconfigureVkDrivers strictly
		// before CemuApp::OnInit invokes InitializeGlobalVulkan() / LoadLibraryA("vulkan-1.dll").
		const std::string mainSrc = ReadWholeFile(repoRoot / "src/main.cpp");
		PC_CHECK(mainSrc.find("SetEnvironmentVariableA") != std::string::npos);
		PC_CHECK(mainSrc.find("ApplyAmdInternalPipelineDiskCacheIsolation") != std::string::npos);
		const std::string reconfVkBody = ExtractFunctionBody(mainSrc, "void reconfigureVkDrivers()");
		PC_CHECK(!reconfVkBody.empty());
		PC_CHECK(reconfVkBody.find("EnsureAmdVulkanDiskCacheIsolatedAtStartup") != std::string::npos);
		PC_CHECK(reconfVkBody.find("AMD_VK_ENABLE_INTERNAL_PIPELINECACHING_TO_DISK=0") != std::string::npos);
		const std::string wWinMainBody = ExtractFunctionBody(mainSrc, "int wWinMain(");
		PC_CHECK(!wWinMainBody.empty());
		const size_t wWinIsoPos = wWinMainBody.find("EnsureAmdVulkanDiskCacheIsolatedAtStartup()");
		const size_t wWinCreatePos = wWinMainBody.find("WindowSystem::Create()");
		PC_CHECK(wWinIsoPos != std::string::npos && wWinCreatePos != std::string::npos && wWinIsoPos < wWinCreatePos);
		const std::string cemuAppSrc = ReadWholeFile(repoRoot / "src/gui/wxgui/CemuApp.cpp");
		const size_t commonInitPos = cemuAppSrc.find("CemuCommonInit()");
		const size_t initVkPos = cemuAppSrc.find("InitializeGlobalVulkan()");
		PC_CHECK(commonInitPos != std::string::npos && initVkPos != std::string::npos && commonInitPos < initVkPos);
	}

	void TestAmdInternalPipelineDiskCacheIsolation()
	{
		PC_CHECK(std::strcmp(
			VulkanPipelineCachePolicy::kAmdVkInternalDiskCacheEnvVar,
			"AMD_VK_ENABLE_INTERNAL_PIPELINECACHING_TO_DISK") == 0);
		PC_CHECK(std::strcmp(
			VulkanPipelineCachePolicy::kAmdVkInternalDiskCacheDisabledValue,
			"0") == 0);

		// Unset or whitespace-only -> must apply default "0".
		PC_CHECK(VulkanPipelineCachePolicy::ShouldDisableAmdInternalPipelineDiskCache(nullptr));
		PC_CHECK(VulkanPipelineCachePolicy::ShouldDisableAmdInternalPipelineDiskCache(""));
		PC_CHECK(VulkanPipelineCachePolicy::ShouldDisableAmdInternalPipelineDiskCache("   \t "));
		// Explicit user override ("0" or "1") -> preserve untouched.
		PC_CHECK(!VulkanPipelineCachePolicy::ShouldDisableAmdInternalPipelineDiskCache("0"));
		PC_CHECK(!VulkanPipelineCachePolicy::ShouldDisableAmdInternalPipelineDiskCache("1"));
		PC_CHECK(!VulkanPipelineCachePolicy::ShouldDisableAmdInternalPipelineDiskCache(" 1 "));

		// Case 1: unset -> setter called with ("AMD_VK_ENABLE_INTERNAL_PIPELINECACHING_TO_DISK", "0").
		{
			std::string setKey;
			std::string setVal;
			int setCalls = 0;
			const auto res = VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(
				[](const char*, std::string&) { return false; },
				[&](const char* k, const char* v) {
					++setCalls;
					setKey = k;
					setVal = v;
					return true;
				});
			PC_CHECK(res == VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::AppliedDefaultDisabled);
			PC_CHECK(setCalls == 1);
			PC_CHECK(setKey == "AMD_VK_ENABLE_INTERNAL_PIPELINECACHING_TO_DISK");
			PC_CHECK(setVal == "0");
		}

		// Case 2: explicit "1" override -> setter NOT called, override preserved.
		{
			int setCalls = 0;
			const auto res = VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(
				[](const char*, std::string& out) {
					out = "1";
					return true;
				},
				[&](const char*, const char*) {
					++setCalls;
					return true;
				});
			PC_CHECK(res == VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::PreservedExistingOverride);
			PC_CHECK(setCalls == 0);
		}

		// Case 3: explicit "0" override -> setter NOT called, override preserved.
		{
			int setCalls = 0;
			const auto res = VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(
				[](const char*, std::string& out) {
					out = "0";
					return true;
				},
				[&](const char*, const char*) {
					++setCalls;
					return true;
				});
			PC_CHECK(res == VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::PreservedExistingOverride);
			PC_CHECK(setCalls == 0);
		}

		// Case 4: setter fails -> returns SetFailed.
		{
			const auto res = VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(
				[](const char*, std::string&) { return false; },
				[](const char*, const char*) { return false; });
			PC_CHECK(res == VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::SetFailed);
		}

#if defined(_WIN32)
		// Live Win32 PEB environment round-trip (GetEnvironmentVariableA + SetEnvironmentVariableA).
		struct EnvRestoreGuard
		{
			const char* name;
			bool hadOrig = false;
			std::string origValue;
			explicit EnvRestoreGuard(const char* n) : name(n)
			{
				char buf[256]{};
				SetLastError(ERROR_SUCCESS);
				const DWORD len = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
				if (len > 0 && len < sizeof(buf))
				{
					hadOrig = true;
					origValue.assign(buf, len);
				}
				else if (len == 0 && GetLastError() != ERROR_ENVVAR_NOT_FOUND)
				{
					hadOrig = true;
					origValue.clear();
				}
			}
			~EnvRestoreGuard()
			{
				if (hadOrig)
					SetEnvironmentVariableA(name, origValue.c_str());
				else
					SetEnvironmentVariableA(name, nullptr);
			}
		};

		const char* kVar = VulkanPipelineCachePolicy::kAmdVkInternalDiskCacheEnvVar;
		EnvRestoreGuard guard(kVar);
		auto winGet = [](const char* name, std::string& out) -> bool {
			char buf[256]{};
			SetLastError(ERROR_SUCCESS);
			const DWORD len = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
			if (len == 0)
			{
				if (GetLastError() == ERROR_ENVVAR_NOT_FOUND)
					return false;
				out.clear();
				return true;
			}
			out.assign(buf, len);
			return true;
		};
		auto winSet = [](const char* name, const char* value) -> bool {
			return SetEnvironmentVariableA(name, value) != 0;
		};

		// Unset -> sets "0" in Win32 process environment.
		SetEnvironmentVariableA(kVar, nullptr);
		PC_CHECK(
			VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(winGet, winSet) ==
			VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::AppliedDefaultDisabled);
		std::string observed;
		PC_CHECK(winGet(kVar, observed) && observed == "0");

		// Explicit "1" -> preserved as "1".
		SetEnvironmentVariableA(kVar, "1");
		PC_CHECK(
			VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(winGet, winSet) ==
			VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::PreservedExistingOverride);
		PC_CHECK(winGet(kVar, observed) && observed == "1");

		// Explicit "0" -> preserved as "0".
		SetEnvironmentVariableA(kVar, "0");
		PC_CHECK(
			VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(winGet, winSet) ==
			VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::PreservedExistingOverride);
		PC_CHECK(winGet(kVar, observed) && observed == "0");
#endif
	}
}

int main()
{
	TestSchedulerNeverFlushesDuringActiveMatch();
	TestSchedulerAbortsMatchEndFlushIfNextMatchStarts();
	TestSchedulerMenuBurstCoalescingAndCooldown();
	TestPersistentScratchBufferReuse();
	TestWorkerCacheRoutingAndIntelThreadCap();
	TestGplShaderObservabilityMatchSummary();
	TestRenderThreadProbeStallObservability();
	TestModePartitionedDriverPipelineCacheIsolation();
	TestAmdInternalPipelineDiskCacheIsolation();
	TestSourceLevelInvariants(CEMU_REPO_ROOT_DIR);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanPipelineCachePolicyTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanPipelineCachePolicyTest: PASS\n");
	return 0;
}
