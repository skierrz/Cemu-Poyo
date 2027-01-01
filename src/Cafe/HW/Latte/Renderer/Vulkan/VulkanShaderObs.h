#pragma once

#include <atomic>
#include <cstdint>

struct VulkanShaderObsStats
{
	// Runtime shaders compiled (GLSL->SPIR-V->VkShaderModule) outside initial startup cache load
	uint64_t runtimeShadersCompiled = 0;
	// Runtime Vulkan graphics pipelines that hit the driver pipeline cache
	uint64_t pipelinesCacheHit = 0;
	// Runtime Vulkan graphics pipelines newly compiled (driver pipeline cache miss)
	uint64_t pipelinesCacheMiss = 0;
	// Runtime async pipeline compiles completed on background worker threads
	uint64_t pipelinesAsyncCompiled = 0;
	// Draw calls skipped while waiting on async pipeline compilation
	uint64_t asyncDrawSkips = 0;
	// Blocking synchronous pipeline compile stalls on the render thread (cache miss)
	uint64_t syncCompileStalls = 0;
	// Blocking synchronous pipeline compile stalls strictly during active post-GO! online combat
	uint64_t syncCompileStallsInMatch = 0;
	// Total blocking synchronous pipeline compile duration in microseconds
	uint64_t syncCompileTotalUs = 0;
	// Peak blocking synchronous pipeline compile duration in microseconds
	uint64_t maxCompileUs = 0;
	// Render-thread non-forcing pipeline probes (FAIL_ON_PIPELINE_COMPILE_REQUIRED)
	// that stalled >= 4 ms due to lock or driver cache contention
	uint64_t renderProbeStalls = 0;
	uint64_t renderProbeMaxUs = 0;
	uint64_t renderProbeLockWaitMaxUs = 0;
	// Driver pipeline cache flush stats (session-level)
	uint64_t pipelineCacheSaves = 0;
	uint64_t pipelineCacheLastBytes = 0;
	uint64_t pipelineCacheLastSaveMs = 0;
	uint64_t pipelineCacheSaveFailures = 0;
	// Stateless GPL stage library compile timings, SPIR-V fallbacks, and vkCreateGraphicsPipelines failures
	uint64_t gplVsLibsCompiled = 0;
	uint64_t gplVsCompileTotalUs = 0;
	uint64_t gplPsLibsCompiled = 0;
	uint64_t gplPsCompileTotalUs = 0;
	uint64_t spirvFallbacks = 0;
	uint64_t pipelineCreateFailures = 0;
};

namespace VulkanShaderObs
{
	struct AtomicCounters
	{
		std::atomic<uint64_t> runtimeShadersCompiled{ 0 };
		std::atomic<uint64_t> pipelinesCacheHit{ 0 };
		std::atomic<uint64_t> pipelinesCacheMiss{ 0 };
		std::atomic<uint64_t> pipelinesAsyncCompiled{ 0 };
		std::atomic<uint64_t> asyncDrawSkips{ 0 };
		std::atomic<uint64_t> syncCompileStalls{ 0 };
		std::atomic<uint64_t> syncCompileStallsInMatch{ 0 };
		std::atomic<uint64_t> syncCompileTotalUs{ 0 };
		std::atomic<uint64_t> maxCompileUs{ 0 };
		std::atomic<uint64_t> renderProbeStalls{ 0 };
		std::atomic<uint64_t> renderProbeMaxUs{ 0 };
		std::atomic<uint64_t> renderProbeLockWaitMaxUs{ 0 };
		std::atomic<uint64_t> pipelineCacheSaves{ 0 };
		std::atomic<uint64_t> pipelineCacheLastBytes{ 0 };
		std::atomic<uint64_t> pipelineCacheLastSaveMs{ 0 };
		std::atomic<uint64_t> pipelineCacheSaveFailures{ 0 };
		std::atomic<uint64_t> gplVsLibsCompiled{ 0 };
		std::atomic<uint64_t> gplVsCompileTotalUs{ 0 };
		std::atomic<uint64_t> gplPsLibsCompiled{ 0 };
		std::atomic<uint64_t> gplPsCompileTotalUs{ 0 };
		std::atomic<uint64_t> spirvFallbacks{ 0 };
		std::atomic<uint64_t> pipelineCreateFailures{ 0 };
	};

	inline AtomicCounters g_matchCounters{};
	inline AtomicCounters g_sessionCounters{};
	inline AtomicCounters g_lastMatchSnapshot{};
	inline std::atomic<bool> g_hasLastMatchSnapshot{ false };
	inline std::atomic<bool> g_inMatchCombatWindow{ false };
	inline std::atomic<bool> g_matchResultEntered{ false };
	inline std::atomic<bool> g_speculativeResultPaused{ false };
	// Retail MeleeScene::State_IntroWait -> State_Battle (GO!) lasts ~206 frames from Frame 0.
	inline constexpr uint64_t kInMatchCombatMinSimFrame = 210u;
	// Unexpected render-thread pipeline probe / lock-wait stall threshold (4 ms).
	inline constexpr uint64_t kRenderProbeStallThresholdUs = 4000u;

	inline constexpr bool ComputeInMatchCombatWindow(
		bool sessionRunning,
		bool netConnected,
		uint64_t simFrame,
		bool forceSyncCompileWindowActive,
		bool matchResultEntered = false) noexcept
	{
		return sessionRunning && netConnected &&
		       simFrame >= kInMatchCombatMinSimFrame &&
		       !forceSyncCompileWindowActive &&
		       !matchResultEntered;
	}

	inline void SetInMatchCombatWindow(bool active) noexcept
	{
		if (active && (g_matchResultEntered.load(std::memory_order_acquire) ||
		               g_speculativeResultPaused.load(std::memory_order_acquire)))
			active = false;
		if (g_inMatchCombatWindow.load(std::memory_order_relaxed) != active)
			g_inMatchCombatWindow.store(active, std::memory_order_release);
	}

	inline void SetSpeculativeResultPaused(bool paused) noexcept
	{
		g_speculativeResultPaused.store(paused, std::memory_order_release);
		if (paused)
			SetInMatchCombatWindow(false);
	}

	inline bool IsSpeculativeResultPaused() noexcept
	{
		return g_speculativeResultPaused.load(std::memory_order_acquire);
	}

	inline void NotifyMatchResultEntered() noexcept
	{
		g_matchResultEntered.store(true, std::memory_order_release);
		g_speculativeResultPaused.store(false, std::memory_order_release);
		SetInMatchCombatWindow(false);
	}

	inline void ClearMatchResultEntered() noexcept
	{
		g_matchResultEntered.store(false, std::memory_order_release);
		g_speculativeResultPaused.store(false, std::memory_order_release);
	}

	inline bool IsMatchResultEntered() noexcept
	{
		return g_matchResultEntered.load(std::memory_order_acquire);
	}

	inline bool IsInMatchCombatWindow() noexcept
	{
		return g_inMatchCombatWindow.load(std::memory_order_acquire);
	}

	inline void AtomicMaxRelaxed(std::atomic<uint64_t>& target, uint64_t value) noexcept
	{
		uint64_t cur = target.load(std::memory_order_relaxed);
		while (cur < value && !target.compare_exchange_weak(cur, value, std::memory_order_relaxed, std::memory_order_relaxed))
		{
		}
	}

	inline void RecordRuntimeShaderCompiled() noexcept
	{
		g_matchCounters.runtimeShadersCompiled.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.runtimeShadersCompiled.fetch_add(1, std::memory_order_relaxed);
	}

	inline void RecordPipelineCacheHit() noexcept
	{
		g_matchCounters.pipelinesCacheHit.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.pipelinesCacheHit.fetch_add(1, std::memory_order_relaxed);
	}

	inline void RecordPipelineCacheMiss(bool isRenderThread, uint64_t elapsedUs) noexcept
	{
		g_matchCounters.pipelinesCacheMiss.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.pipelinesCacheMiss.fetch_add(1, std::memory_order_relaxed);
		if (isRenderThread)
		{
			g_matchCounters.syncCompileStalls.fetch_add(1, std::memory_order_relaxed);
			g_sessionCounters.syncCompileStalls.fetch_add(1, std::memory_order_relaxed);
			if (g_inMatchCombatWindow.load(std::memory_order_acquire))
			{
				g_matchCounters.syncCompileStallsInMatch.fetch_add(1, std::memory_order_relaxed);
				g_sessionCounters.syncCompileStallsInMatch.fetch_add(1, std::memory_order_relaxed);
			}
			g_matchCounters.syncCompileTotalUs.fetch_add(elapsedUs, std::memory_order_relaxed);
			g_sessionCounters.syncCompileTotalUs.fetch_add(elapsedUs, std::memory_order_relaxed);
			AtomicMaxRelaxed(g_matchCounters.maxCompileUs, elapsedUs);
			AtomicMaxRelaxed(g_sessionCounters.maxCompileUs, elapsedUs);
		}
		else
		{
			g_matchCounters.pipelinesAsyncCompiled.fetch_add(1, std::memory_order_relaxed);
			g_sessionCounters.pipelinesAsyncCompiled.fetch_add(1, std::memory_order_relaxed);
		}
	}

	inline void RecordAsyncDrawSkip() noexcept
	{
		g_matchCounters.asyncDrawSkips.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.asyncDrawSkips.fetch_add(1, std::memory_order_relaxed);
	}

	inline bool RecordRenderThreadProbeLatency(uint64_t totalProbeUs, uint64_t lockWaitUs) noexcept
	{
		AtomicMaxRelaxed(g_matchCounters.renderProbeMaxUs, totalProbeUs);
		AtomicMaxRelaxed(g_sessionCounters.renderProbeMaxUs, totalProbeUs);
		AtomicMaxRelaxed(g_matchCounters.renderProbeLockWaitMaxUs, lockWaitUs);
		AtomicMaxRelaxed(g_sessionCounters.renderProbeLockWaitMaxUs, lockWaitUs);

		const bool isStall = (totalProbeUs >= kRenderProbeStallThresholdUs) ||
		                     (lockWaitUs >= kRenderProbeStallThresholdUs);
		if (isStall)
		{
			g_matchCounters.renderProbeStalls.fetch_add(1, std::memory_order_relaxed);
			g_sessionCounters.renderProbeStalls.fetch_add(1, std::memory_order_relaxed);
			const uint64_t peakUs = (totalProbeUs >= lockWaitUs) ? totalProbeUs : lockWaitUs;
			AtomicMaxRelaxed(g_matchCounters.maxCompileUs, peakUs);
			AtomicMaxRelaxed(g_sessionCounters.maxCompileUs, peakUs);
		}
		return isStall;
	}

	// Records a background stateless Vulkan GPL stage library compile (hit vs async miss).
	// Render-thread synchronous waits are recorded once at the GetOrLinkPipeline syncWait
	// site via RecordGplSyncWait so waited and inline compiles are never double-counted.
	inline void RecordGplStageCompile(bool isRenderThread, bool isCacheHit, uint64_t elapsedUs) noexcept
	{
		if (isRenderThread)
			return;
		if (isCacheHit)
			RecordPipelineCacheHit();
		else
			RecordPipelineCacheMiss(/*isRenderThread=*/false, elapsedUs);
	}

	// Records a blocking render-thread GPL stage sync wait (allowAsyncCompile == false).
	// When any waited stage missed the driver pipeline cache, counts a synchronous compile
	// stall (and syncCompileStallsInMatch when inside post-GO! combat). When all waited
	// stages hit the driver cache, counts a cache hit and still flags unexpected >= 4 ms waits.
	inline void RecordGplSyncWait(bool allStagesCacheHit, uint64_t waitUs) noexcept
	{
		if (allStagesCacheHit)
		{
			RecordPipelineCacheHit();
			if (waitUs >= kRenderProbeStallThresholdUs)
				RecordRenderThreadProbeLatency(waitUs, 0u);
		}
		else
		{
			RecordPipelineCacheMiss(/*isRenderThread=*/true, waitUs);
		}
	}

	inline void RecordRenderThreadLockWait(uint64_t lockWaitUs) noexcept
	{
		AtomicMaxRelaxed(g_matchCounters.renderProbeLockWaitMaxUs, lockWaitUs);
		AtomicMaxRelaxed(g_sessionCounters.renderProbeLockWaitMaxUs, lockWaitUs);
	}

	inline void RecordPipelineCacheSave(uint64_t bytesWritten, uint64_t elapsedMs) noexcept
	{
		g_sessionCounters.pipelineCacheSaves.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.pipelineCacheLastBytes.store(bytesWritten, std::memory_order_relaxed);
		g_sessionCounters.pipelineCacheLastSaveMs.store(elapsedMs, std::memory_order_relaxed);
	}

	inline void RecordPipelineCacheSaveFailure() noexcept
	{
		g_sessionCounters.pipelineCacheSaveFailures.fetch_add(1, std::memory_order_relaxed);
	}

	inline void RecordGplStageLibraryCompiled(bool isVertex, uint64_t elapsedUs) noexcept
	{
		if (isVertex)
		{
			g_matchCounters.gplVsLibsCompiled.fetch_add(1, std::memory_order_relaxed);
			g_sessionCounters.gplVsLibsCompiled.fetch_add(1, std::memory_order_relaxed);
			g_matchCounters.gplVsCompileTotalUs.fetch_add(elapsedUs, std::memory_order_relaxed);
			g_sessionCounters.gplVsCompileTotalUs.fetch_add(elapsedUs, std::memory_order_relaxed);
		}
		else
		{
			g_matchCounters.gplPsLibsCompiled.fetch_add(1, std::memory_order_relaxed);
			g_sessionCounters.gplPsLibsCompiled.fetch_add(1, std::memory_order_relaxed);
			g_matchCounters.gplPsCompileTotalUs.fetch_add(elapsedUs, std::memory_order_relaxed);
			g_sessionCounters.gplPsCompileTotalUs.fetch_add(elapsedUs, std::memory_order_relaxed);
		}
	}

	inline void RecordSpirvFallback() noexcept
	{
		g_matchCounters.spirvFallbacks.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.spirvFallbacks.fetch_add(1, std::memory_order_relaxed);
	}

	inline void RecordPipelineCreateFailure() noexcept
	{
		g_matchCounters.pipelineCreateFailures.fetch_add(1, std::memory_order_relaxed);
		g_sessionCounters.pipelineCreateFailures.fetch_add(1, std::memory_order_relaxed);
	}
} // namespace VulkanShaderObs

inline VulkanShaderObsStats VulkanRenderer_SnapshotAndResetMatchStats() noexcept
{
	VulkanShaderObs::SetInMatchCombatWindow(false);
	VulkanShaderObsStats s{};
	s.runtimeShadersCompiled = VulkanShaderObs::g_matchCounters.runtimeShadersCompiled.exchange(0, std::memory_order_relaxed);
	s.pipelinesCacheHit = VulkanShaderObs::g_matchCounters.pipelinesCacheHit.exchange(0, std::memory_order_relaxed);
	s.pipelinesCacheMiss = VulkanShaderObs::g_matchCounters.pipelinesCacheMiss.exchange(0, std::memory_order_relaxed);
	s.pipelinesAsyncCompiled = VulkanShaderObs::g_matchCounters.pipelinesAsyncCompiled.exchange(0, std::memory_order_relaxed);
	s.asyncDrawSkips = VulkanShaderObs::g_matchCounters.asyncDrawSkips.exchange(0, std::memory_order_relaxed);
	s.syncCompileStalls = VulkanShaderObs::g_matchCounters.syncCompileStalls.exchange(0, std::memory_order_relaxed);
	s.syncCompileStallsInMatch = VulkanShaderObs::g_matchCounters.syncCompileStallsInMatch.exchange(0, std::memory_order_relaxed);
	s.syncCompileTotalUs = VulkanShaderObs::g_matchCounters.syncCompileTotalUs.exchange(0, std::memory_order_relaxed);
	s.maxCompileUs = VulkanShaderObs::g_matchCounters.maxCompileUs.exchange(0, std::memory_order_relaxed);
	s.renderProbeStalls = VulkanShaderObs::g_matchCounters.renderProbeStalls.exchange(0, std::memory_order_relaxed);
	s.renderProbeMaxUs = VulkanShaderObs::g_matchCounters.renderProbeMaxUs.exchange(0, std::memory_order_relaxed);
	s.renderProbeLockWaitMaxUs = VulkanShaderObs::g_matchCounters.renderProbeLockWaitMaxUs.exchange(0, std::memory_order_relaxed);
	s.gplVsLibsCompiled = VulkanShaderObs::g_matchCounters.gplVsLibsCompiled.exchange(0, std::memory_order_relaxed);
	s.gplVsCompileTotalUs = VulkanShaderObs::g_matchCounters.gplVsCompileTotalUs.exchange(0, std::memory_order_relaxed);
	s.gplPsLibsCompiled = VulkanShaderObs::g_matchCounters.gplPsLibsCompiled.exchange(0, std::memory_order_relaxed);
	s.gplPsCompileTotalUs = VulkanShaderObs::g_matchCounters.gplPsCompileTotalUs.exchange(0, std::memory_order_relaxed);
	s.spirvFallbacks = VulkanShaderObs::g_matchCounters.spirvFallbacks.exchange(0, std::memory_order_relaxed);
	s.pipelineCreateFailures = VulkanShaderObs::g_matchCounters.pipelineCreateFailures.exchange(0, std::memory_order_relaxed);
	s.pipelineCacheSaves = VulkanShaderObs::g_sessionCounters.pipelineCacheSaves.load(std::memory_order_relaxed);
	s.pipelineCacheLastBytes = VulkanShaderObs::g_sessionCounters.pipelineCacheLastBytes.load(std::memory_order_relaxed);
	s.pipelineCacheLastSaveMs = VulkanShaderObs::g_sessionCounters.pipelineCacheLastSaveMs.load(std::memory_order_relaxed);
	s.pipelineCacheSaveFailures = VulkanShaderObs::g_sessionCounters.pipelineCacheSaveFailures.load(std::memory_order_relaxed);

	VulkanShaderObs::g_lastMatchSnapshot.runtimeShadersCompiled.store(s.runtimeShadersCompiled, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.pipelinesCacheHit.store(s.pipelinesCacheHit, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.pipelinesCacheMiss.store(s.pipelinesCacheMiss, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.pipelinesAsyncCompiled.store(s.pipelinesAsyncCompiled, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.asyncDrawSkips.store(s.asyncDrawSkips, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.syncCompileStalls.store(s.syncCompileStalls, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.syncCompileStallsInMatch.store(s.syncCompileStallsInMatch, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.syncCompileTotalUs.store(s.syncCompileTotalUs, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.maxCompileUs.store(s.maxCompileUs, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.renderProbeStalls.store(s.renderProbeStalls, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.renderProbeMaxUs.store(s.renderProbeMaxUs, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.renderProbeLockWaitMaxUs.store(s.renderProbeLockWaitMaxUs, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.gplVsLibsCompiled.store(s.gplVsLibsCompiled, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.gplVsCompileTotalUs.store(s.gplVsCompileTotalUs, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.gplPsLibsCompiled.store(s.gplPsLibsCompiled, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.gplPsCompileTotalUs.store(s.gplPsCompileTotalUs, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.spirvFallbacks.store(s.spirvFallbacks, std::memory_order_relaxed);
	VulkanShaderObs::g_lastMatchSnapshot.pipelineCreateFailures.store(s.pipelineCreateFailures, std::memory_order_relaxed);
	VulkanShaderObs::g_hasLastMatchSnapshot.store(true, std::memory_order_release);
	return s;
}

inline void VulkanRenderer_ResetMatchStats() noexcept
{
	VulkanShaderObs::ClearMatchResultEntered();
	VulkanShaderObs::SetInMatchCombatWindow(false);
	VulkanShaderObs::g_hasLastMatchSnapshot.store(false, std::memory_order_release);
	VulkanShaderObs::g_matchCounters.runtimeShadersCompiled.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.pipelinesCacheHit.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.pipelinesCacheMiss.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.pipelinesAsyncCompiled.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.asyncDrawSkips.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.syncCompileStalls.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.syncCompileStallsInMatch.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.syncCompileTotalUs.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.maxCompileUs.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.renderProbeStalls.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.renderProbeMaxUs.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.renderProbeLockWaitMaxUs.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.gplVsLibsCompiled.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.gplVsCompileTotalUs.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.gplPsLibsCompiled.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.gplPsCompileTotalUs.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.spirvFallbacks.store(0, std::memory_order_relaxed);
	VulkanShaderObs::g_matchCounters.pipelineCreateFailures.store(0, std::memory_order_relaxed);
}

inline bool VulkanRenderer_GetLastMatchStats(VulkanShaderObsStats& out) noexcept
{
	if (!VulkanShaderObs::g_hasLastMatchSnapshot.load(std::memory_order_acquire))
		return false;
	out = VulkanShaderObsStats{};
	out.runtimeShadersCompiled = VulkanShaderObs::g_lastMatchSnapshot.runtimeShadersCompiled.load(std::memory_order_relaxed);
	out.pipelinesCacheHit = VulkanShaderObs::g_lastMatchSnapshot.pipelinesCacheHit.load(std::memory_order_relaxed);
	out.pipelinesCacheMiss = VulkanShaderObs::g_lastMatchSnapshot.pipelinesCacheMiss.load(std::memory_order_relaxed);
	out.pipelinesAsyncCompiled = VulkanShaderObs::g_lastMatchSnapshot.pipelinesAsyncCompiled.load(std::memory_order_relaxed);
	out.asyncDrawSkips = VulkanShaderObs::g_lastMatchSnapshot.asyncDrawSkips.load(std::memory_order_relaxed);
	out.syncCompileStalls = VulkanShaderObs::g_lastMatchSnapshot.syncCompileStalls.load(std::memory_order_relaxed);
	out.syncCompileStallsInMatch = VulkanShaderObs::g_lastMatchSnapshot.syncCompileStallsInMatch.load(std::memory_order_relaxed);
	out.syncCompileTotalUs = VulkanShaderObs::g_lastMatchSnapshot.syncCompileTotalUs.load(std::memory_order_relaxed);
	out.maxCompileUs = VulkanShaderObs::g_lastMatchSnapshot.maxCompileUs.load(std::memory_order_relaxed);
	out.renderProbeStalls = VulkanShaderObs::g_lastMatchSnapshot.renderProbeStalls.load(std::memory_order_relaxed);
	out.renderProbeMaxUs = VulkanShaderObs::g_lastMatchSnapshot.renderProbeMaxUs.load(std::memory_order_relaxed);
	out.renderProbeLockWaitMaxUs = VulkanShaderObs::g_lastMatchSnapshot.renderProbeLockWaitMaxUs.load(std::memory_order_relaxed);
	out.gplVsLibsCompiled = VulkanShaderObs::g_lastMatchSnapshot.gplVsLibsCompiled.load(std::memory_order_relaxed);
	out.gplVsCompileTotalUs = VulkanShaderObs::g_lastMatchSnapshot.gplVsCompileTotalUs.load(std::memory_order_relaxed);
	out.gplPsLibsCompiled = VulkanShaderObs::g_lastMatchSnapshot.gplPsLibsCompiled.load(std::memory_order_relaxed);
	out.gplPsCompileTotalUs = VulkanShaderObs::g_lastMatchSnapshot.gplPsCompileTotalUs.load(std::memory_order_relaxed);
	out.spirvFallbacks = VulkanShaderObs::g_lastMatchSnapshot.spirvFallbacks.load(std::memory_order_relaxed);
	out.pipelineCreateFailures = VulkanShaderObs::g_lastMatchSnapshot.pipelineCreateFailures.load(std::memory_order_relaxed);
	return true;
}

inline VulkanShaderObsStats VulkanRenderer_GetSessionStats() noexcept
{
	VulkanShaderObsStats s{};
	s.runtimeShadersCompiled = VulkanShaderObs::g_sessionCounters.runtimeShadersCompiled.load(std::memory_order_relaxed);
	s.pipelinesCacheHit = VulkanShaderObs::g_sessionCounters.pipelinesCacheHit.load(std::memory_order_relaxed);
	s.pipelinesCacheMiss = VulkanShaderObs::g_sessionCounters.pipelinesCacheMiss.load(std::memory_order_relaxed);
	s.pipelinesAsyncCompiled = VulkanShaderObs::g_sessionCounters.pipelinesAsyncCompiled.load(std::memory_order_relaxed);
	s.asyncDrawSkips = VulkanShaderObs::g_sessionCounters.asyncDrawSkips.load(std::memory_order_relaxed);
	s.syncCompileStalls = VulkanShaderObs::g_sessionCounters.syncCompileStalls.load(std::memory_order_relaxed);
	s.syncCompileStallsInMatch = VulkanShaderObs::g_sessionCounters.syncCompileStallsInMatch.load(std::memory_order_relaxed);
	s.syncCompileTotalUs = VulkanShaderObs::g_sessionCounters.syncCompileTotalUs.load(std::memory_order_relaxed);
	s.maxCompileUs = VulkanShaderObs::g_sessionCounters.maxCompileUs.load(std::memory_order_relaxed);
	s.renderProbeStalls = VulkanShaderObs::g_sessionCounters.renderProbeStalls.load(std::memory_order_relaxed);
	s.renderProbeMaxUs = VulkanShaderObs::g_sessionCounters.renderProbeMaxUs.load(std::memory_order_relaxed);
	s.renderProbeLockWaitMaxUs = VulkanShaderObs::g_sessionCounters.renderProbeLockWaitMaxUs.load(std::memory_order_relaxed);
	s.gplVsLibsCompiled = VulkanShaderObs::g_sessionCounters.gplVsLibsCompiled.load(std::memory_order_relaxed);
	s.gplVsCompileTotalUs = VulkanShaderObs::g_sessionCounters.gplVsCompileTotalUs.load(std::memory_order_relaxed);
	s.gplPsLibsCompiled = VulkanShaderObs::g_sessionCounters.gplPsLibsCompiled.load(std::memory_order_relaxed);
	s.gplPsCompileTotalUs = VulkanShaderObs::g_sessionCounters.gplPsCompileTotalUs.load(std::memory_order_relaxed);
	s.spirvFallbacks = VulkanShaderObs::g_sessionCounters.spirvFallbacks.load(std::memory_order_relaxed);
	s.pipelineCreateFailures = VulkanShaderObs::g_sessionCounters.pipelineCreateFailures.load(std::memory_order_relaxed);
	s.pipelineCacheSaves = VulkanShaderObs::g_sessionCounters.pipelineCacheSaves.load(std::memory_order_relaxed);
	s.pipelineCacheLastBytes = VulkanShaderObs::g_sessionCounters.pipelineCacheLastBytes.load(std::memory_order_relaxed);
	s.pipelineCacheLastSaveMs = VulkanShaderObs::g_sessionCounters.pipelineCacheLastSaveMs.load(std::memory_order_relaxed);
	s.pipelineCacheSaveFailures = VulkanShaderObs::g_sessionCounters.pipelineCacheSaveFailures.load(std::memory_order_relaxed);
	return s;
}
