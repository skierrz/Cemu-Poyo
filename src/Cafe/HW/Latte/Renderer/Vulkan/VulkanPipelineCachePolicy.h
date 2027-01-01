#pragma once

// Pure C++20 policy helpers for Vulkan pipeline cache saving, decoupled worker
// pipeline cache routing, Intel Windows compile thread capping, persistent
// non-zero-filling scratch buffers, and render-thread probe stall detection.
//
// Intentionally free of Cemu runtime dependencies so standalone unit tests can
// verify every scheduling, buffer-reuse, and observability invariant directly.

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace VulkanPipelineCachePolicy
{
	// Menu idle cooldown between non-shutdown pipeline cache disk flushes (90s).
	inline constexpr uint64_t kDefaultMenuCooldownMs = 90'000ull;
	// Burst-coalescing delay after the first dirty notification in menus (15s).
	inline constexpr uint64_t kDefaultDirtyCoalesceDelayMs = 15'000ull;
	// Brief settle window after transitioning out of active gameplay before a
	// single post-match flush so match-end transitions do not collide with saves.
	inline constexpr uint64_t kDefaultMatchEndSettleMs = 2'000ull;
	// Threshold above which a render-thread non-forcing pipeline probe
	// (FAIL_ON_PIPELINE_COMPILE_REQUIRED) is flagged as an unexpected stall.
	inline constexpr uint64_t kRenderProbeStallThresholdUs = 4'000ull;

	enum class PipelineCacheTarget : uint8_t
	{
		Main = 0,
		Worker = 1,
	};

	// Returns true for Intel Windows proprietary Vulkan drivers (igvk64.dll) where
	// oversubscribing compile threads or sharing one VkPipelineCache between
	// background monolithic compiles and render-thread probes causes driver lock stalls.
	inline constexpr bool IsIntelWindowsVulkanDriver(uint32_t vendorId, VkDriverId driverId) noexcept
	{
		if (driverId == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS)
			return true;
		return vendorId == 0x8086u && driverId != VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
	}

	// Computes background compilePl worker thread count, capping Intel Windows
	// drivers at 2 threads to prevent internal driver lock and CPU oversubscription.
	inline constexpr uint32_t ComputeCompileThreadCount(uint32_t cpuCoreCount, bool isIntelWindowsDriver) noexcept
	{
		uint32_t count = (cpuCoreCount <= 2u) ? 1u : (2u + (cpuCoreCount - 3u));
		count = std::min(count, 8u);
		if (isIntelWindowsDriver)
			count = std::min(count, 2u);
		return count;
	}

	// Computes stateless Vulkan GPL stage worker count (half hardware threads clamped
	// to [2, 8], capped at 2 on Intel Windows proprietary drivers, or 1 when disabled).
	inline constexpr uint32_t ComputeGplWorkerThreadCount(
		uint32_t hardwareConcurrency,
		bool disableMultithreadedCompilation,
		bool isIntelWindowsDriver) noexcept
	{
		if (disableMultithreadedCompilation)
			return 1u;
		uint32_t count = std::clamp<uint32_t>(hardwareConcurrency / 2u, 2u, 8u);
		if (isIntelWindowsDriver)
			count = std::min(count, 2u);
		return count;
	}

	// Routes background async pipeline compiles (!isRenderThread && showInOverlay)
	// to a dedicated worker VkPipelineCache so they cannot contend on the driver's
	// internal cache mutex with render-thread FAIL_ON_PIPELINE_COMPILE_REQUIRED probes.
	// Startup transferable preload (!showInOverlay) and render-thread calls use Main
	// so they hit the disk-loaded pipeline cache directly.
	inline constexpr PipelineCacheTarget SelectPipelineCacheTarget(
		bool isRenderThread,
		bool showInOverlay,
		bool hasWorkerCache) noexcept
	{
		if (!isRenderThread && showInOverlay && hasWorkerCache)
			return PipelineCacheTarget::Worker;
		return PipelineCacheTarget::Main;
	}

	// Stateless Vulkan GPL stage library compiles ALWAYS target Main (the disk-loaded
	// VkPipelineCache) so background precompile and async workers hit warm driver blobs
	// immediately on boot instead of compiling every VS/PS cold against an empty worker
	// cache. PipelineCacheSaveThread defers exclusive locks out of active matches and
	// VulkanGplCache::StopWorkers() joins before the final save thread join.
	inline constexpr PipelineCacheTarget SelectGplStageCacheTarget(
		bool /*isRenderThread*/,
		bool /*hasWorkerCache*/) noexcept
	{
		return PipelineCacheTarget::Main;
	}

	// Always measure wall-clock latency (including mutex wait) on render-thread
	// runtime pipeline operations, whether forceCompile is true or false.
	inline constexpr bool ShouldMeasureRenderThreadPipelineOp(
		bool /*forceCompile*/,
		bool isRenderThread,
		bool showInOverlay) noexcept
	{
		return isRenderThread && showInOverlay;
	}

	inline constexpr bool IsRenderThreadProbeStall(
		bool forceCompile,
		uint64_t totalUs,
		uint64_t lockWaitUs,
		uint64_t thresholdUs = kRenderProbeStallThresholdUs) noexcept
	{
		if (forceCompile)
			return false;
		return totalUs >= thresholdUs || lockWaitUs >= thresholdUs;
	}

	// Deterministic scheduler for PipelineCacheSaveThread:
	// - Strictly forbids taking the exclusive lock or calling vkGetPipelineCacheData
	//   while inActiveMatch is true (unless shuttingDown).
	// - Coalesces dirty notifications during menus with a burst delay + cooldown.
	// - Flushes once after transitioning out of an active match when dirty data accumulated.
	// - Always flushes pending dirty state on clean shutdown.
	class PipelineCacheSaveScheduler
	{
	public:
		explicit PipelineCacheSaveScheduler(
			uint64_t menuCooldownMs = kDefaultMenuCooldownMs,
			uint64_t dirtyCoalesceDelayMs = kDefaultDirtyCoalesceDelayMs,
			uint64_t matchEndSettleMs = kDefaultMatchEndSettleMs) noexcept
			: m_menuCooldownMs(menuCooldownMs)
			, m_dirtyCoalesceDelayMs(dirtyCoalesceDelayMs)
			, m_matchEndSettleMs(matchEndSettleMs)
		{
		}

		void OnDirtyNotification(uint64_t nowMs) noexcept
		{
			if (!m_dirty)
			{
				m_dirty = true;
				m_dirtySinceMs = nowMs;
			}
		}

		bool IsDirty() const noexcept { return m_dirty; }
		bool HasPendingMatchEndFlush() const noexcept { return m_pendingMatchEndFlush; }

		bool ShouldFlush(uint64_t nowMs, bool inActiveMatch, bool shuttingDown) noexcept
		{
			if (shuttingDown)
				return m_dirty || m_pendingMatchEndFlush;

			if (inActiveMatch)
			{
				m_wasInMatch = true;
				m_pendingMatchEndFlush = false;
				return false;
			}

			if (m_wasInMatch)
			{
				m_wasInMatch = false;
				if (m_dirty)
				{
					m_pendingMatchEndFlush = true;
					m_matchEndedAtMs = nowMs;
				}
			}

			if (!m_dirty && !m_pendingMatchEndFlush)
				return false;

			if (m_pendingMatchEndFlush)
			{
				const uint64_t sinceMatchEndMs = (nowMs >= m_matchEndedAtMs) ? (nowMs - m_matchEndedAtMs) : 0ull;
				return sinceMatchEndMs >= m_matchEndSettleMs;
			}

			const uint64_t sinceDirtyMs = (nowMs >= m_dirtySinceMs) ? (nowMs - m_dirtySinceMs) : 0ull;
			if (sinceDirtyMs < m_dirtyCoalesceDelayMs)
				return false;

			if (m_hasSavedOnce)
			{
				const uint64_t sinceLastSaveMs = (nowMs >= m_lastSaveMs) ? (nowMs - m_lastSaveMs) : 0ull;
				if (sinceLastSaveMs < m_menuCooldownMs)
					return false;
			}

			return true;
		}

		void OnFlushComplete(uint64_t nowMs, bool savedToDisk, bool keepDirty = false) noexcept
		{
			m_pendingMatchEndFlush = false;
			if (savedToDisk)
			{
				m_hasSavedOnce = true;
				m_lastSaveMs = nowMs;
			}
			if (keepDirty)
			{
				m_dirty = true;
				m_dirtySinceMs = nowMs;
			}
			else
			{
				m_dirty = false;
				m_dirtySinceMs = 0ull;
			}
		}

	private:
		uint64_t m_menuCooldownMs = kDefaultMenuCooldownMs;
		uint64_t m_dirtyCoalesceDelayMs = kDefaultDirtyCoalesceDelayMs;
		uint64_t m_matchEndSettleMs = kDefaultMatchEndSettleMs;
		bool m_dirty = false;
		bool m_hasSavedOnce = false;
		bool m_wasInMatch = false;
		bool m_pendingMatchEndFlush = false;
		uint64_t m_dirtySinceMs = 0ull;
		uint64_t m_lastSaveMs = 0ull;
		uint64_t m_matchEndedAtMs = 0ull;
	};

	// Persistent scratch buffer for vkGetPipelineCacheData that avoids allocating
	// and zero-filling 100-285 MB per save. Allocation uses default-initialized
	// new uint8_t[cap] (no zero-fill) and is intended to run outside the exclusive lock.
	class PersistentScratchBuffer
	{
	public:
		bool EnsureCapacity(size_t requiredBytes, size_t maxBytes)
		{
			if (requiredBytes > maxBytes)
				return false;
			if (requiredBytes <= m_capacity)
				return true;

			size_t grown = requiredBytes;
			const size_t headroom = requiredBytes / 8u; // +12.5% headroom to amortize growth
			if (maxBytes - requiredBytes >= headroom)
				grown = requiredBytes + headroom;
			else
				grown = maxBytes;

			m_data.reset(new uint8_t[grown]);
			m_capacity = grown;
			++m_reallocationCount;
			return true;
		}

		void Reset() noexcept
		{
			m_data.reset();
			m_capacity = 0;
		}

		uint8_t* Data() noexcept { return m_data.get(); }
		const uint8_t* Data() const noexcept { return m_data.get(); }
		size_t Capacity() const noexcept { return m_capacity; }
		uint64_t ReallocationCount() const noexcept { return m_reallocationCount; }

	private:
		std::unique_ptr<uint8_t[]> m_data;
		size_t m_capacity = 0;
		uint64_t m_reallocationCount = 0;
	};
} // namespace VulkanPipelineCachePolicy
