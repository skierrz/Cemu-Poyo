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
	// Total blocking synchronous pipeline compile duration in microseconds
	uint64_t syncCompileTotalUs = 0;
	// Peak blocking synchronous pipeline compile duration in microseconds
	uint64_t maxCompileUs = 0;
	// Driver pipeline cache flush stats (session-level)
	uint64_t pipelineCacheSaves = 0;
	uint64_t pipelineCacheLastBytes = 0;
	uint64_t pipelineCacheLastSaveMs = 0;
	uint64_t pipelineCacheSaveFailures = 0;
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
		std::atomic<uint64_t> syncCompileTotalUs{ 0 };
		std::atomic<uint64_t> maxCompileUs{ 0 };
		std::atomic<uint64_t> pipelineCacheSaves{ 0 };
		std::atomic<uint64_t> pipelineCacheLastBytes{ 0 };
		std::atomic<uint64_t> pipelineCacheLastSaveMs{ 0 };
		std::atomic<uint64_t> pipelineCacheSaveFailures{ 0 };
	};

	inline AtomicCounters g_matchCounters{};
	inline AtomicCounters g_sessionCounters{};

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
} // namespace VulkanShaderObs

inline VulkanShaderObsStats VulkanRenderer_SnapshotAndResetMatchStats() noexcept
{
	VulkanShaderObsStats s{};
	s.runtimeShadersCompiled = VulkanShaderObs::g_matchCounters.runtimeShadersCompiled.exchange(0, std::memory_order_relaxed);
	s.pipelinesCacheHit = VulkanShaderObs::g_matchCounters.pipelinesCacheHit.exchange(0, std::memory_order_relaxed);
	s.pipelinesCacheMiss = VulkanShaderObs::g_matchCounters.pipelinesCacheMiss.exchange(0, std::memory_order_relaxed);
	s.pipelinesAsyncCompiled = VulkanShaderObs::g_matchCounters.pipelinesAsyncCompiled.exchange(0, std::memory_order_relaxed);
	s.asyncDrawSkips = VulkanShaderObs::g_matchCounters.asyncDrawSkips.exchange(0, std::memory_order_relaxed);
	s.syncCompileStalls = VulkanShaderObs::g_matchCounters.syncCompileStalls.exchange(0, std::memory_order_relaxed);
	s.syncCompileTotalUs = VulkanShaderObs::g_matchCounters.syncCompileTotalUs.exchange(0, std::memory_order_relaxed);
	s.maxCompileUs = VulkanShaderObs::g_matchCounters.maxCompileUs.exchange(0, std::memory_order_relaxed);
	s.pipelineCacheSaves = VulkanShaderObs::g_sessionCounters.pipelineCacheSaves.load(std::memory_order_relaxed);
	s.pipelineCacheLastBytes = VulkanShaderObs::g_sessionCounters.pipelineCacheLastBytes.load(std::memory_order_relaxed);
	s.pipelineCacheLastSaveMs = VulkanShaderObs::g_sessionCounters.pipelineCacheLastSaveMs.load(std::memory_order_relaxed);
	s.pipelineCacheSaveFailures = VulkanShaderObs::g_sessionCounters.pipelineCacheSaveFailures.load(std::memory_order_relaxed);
	return s;
}

inline void VulkanRenderer_ResetMatchStats() noexcept
{
	(void)VulkanRenderer_SnapshotAndResetMatchStats();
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
	s.syncCompileTotalUs = VulkanShaderObs::g_sessionCounters.syncCompileTotalUs.load(std::memory_order_relaxed);
	s.maxCompileUs = VulkanShaderObs::g_sessionCounters.maxCompileUs.load(std::memory_order_relaxed);
	s.pipelineCacheSaves = VulkanShaderObs::g_sessionCounters.pipelineCacheSaves.load(std::memory_order_relaxed);
	s.pipelineCacheLastBytes = VulkanShaderObs::g_sessionCounters.pipelineCacheLastBytes.load(std::memory_order_relaxed);
	s.pipelineCacheLastSaveMs = VulkanShaderObs::g_sessionCounters.pipelineCacheLastSaveMs.load(std::memory_order_relaxed);
	s.pipelineCacheSaveFailures = VulkanShaderObs::g_sessionCounters.pipelineCacheSaveFailures.load(std::memory_order_relaxed);
	return s;
}
