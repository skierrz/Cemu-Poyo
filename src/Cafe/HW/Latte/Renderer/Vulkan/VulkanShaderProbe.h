#pragma once

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderProbePolicy.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace VulkanShaderProbe
{
	struct ProbeDeviceContext
	{
		VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
		VkDevice logicalDevice = VK_NULL_HANDLE;
		VkQueue graphicsQueue = VK_NULL_HANDLE;
		uint32_t graphicsQueueFamilyIndex = 0u;
		VkDeviceSize minUniformBufferOffsetAlignment = 256u;
		VkDeviceSize nonCoherentAtomSize = 256u;
		bool hasShaderRoundingModeRte32 = false;
		bool legacyGplLtoEnabled = false;
	};

	struct SingleRungOutcome
	{
		bool passed = false;
		FallbackReason failureReason = FallbackReason::None;
		bool needsDeviceRecreate = false;
		uint64_t elapsedUs = 0u;
		uint64_t secondLinkUs = 0u;
		std::string detail;
	};

	struct PhaseBExecutionInput
	{
		ProbeDeviceContext device{};
		PreDeviceDecision preDecision{};
		DeviceFingerprint fingerprint{};
		std::string fingerprintKey;
		std::string gpuName;
		std::string driverVersion;
		std::string requestedMode = "auto";
		bool userOverride = false;
		bool hwCanStatelessGpl = false;
		bool hwCanLegacyGpl = false;
		ProbeTier maxAllowedTier = ProbeTier::Monolithic;
		bool explicitDynamicRendering = false;
		bool minimalDeviceFallback = false;
		bool directSpirvConfigEnabled = true;
		FaultInjectionSpec faultInjection{};
		ProbeCache cache{};
		std::filesystem::path cacheFilePath;
		std::filesystem::path userDataSidecarPath;
		std::filesystem::path onlineDirSidecarPath;
	};

	struct PhaseBExecutionResult
	{
		ProbeTier finalTier = ProbeTier::Monolithic;
		ProbeResult probeResult = ProbeResult::SkippedUnsupportedHw;
		FallbackReason fallbackReason = FallbackReason::None;
		bool fallbackActive = false;
		uint64_t probeTimeUs = 0u;
		std::string activeModeTelemetry = "monolithic";
		std::string detail;
	};

	// Callback invoked when Phase B must demote VulkanDeviceConfig and optionally
	// destroy + recreate the VkDevice in-place (on VK_ERROR_DEVICE_LOST / fence timeout).
	// Returns true if the logical device is usable after demotion (and updates outDevice).
	using DemoteAndRecreateDeviceFn = std::function<bool(
		ProbeTier nextTier,
		bool recreateLogicalDevice,
		ProbeDeviceContext& inOutDevice)>;

	int64_t CurrentEpochMs() noexcept;

	std::filesystem::path ResolveProbeCachePath();
	std::filesystem::path ResolveUserSidecarPath();
	std::filesystem::path ResolveOnlineDirSidecarPath();

	// Reads bounded <= 32 KiB cache file safely (returns empty cache on missing/corrupt file).
	ProbeCache LoadProbeCacheFromDisk(const std::filesystem::path& path);

	// Atomically writes + flushes (FlushFileBuffers / fsync) content to disk.
	bool WriteFileAtomicFlushed(const std::filesystem::path& path, const std::string& content);

	// Writes gpu-shader-fallback.json atomically to cemu-user/ and <onlineDir>/ (when distinct).
	void WriteGpuShaderFallbackSidecars(
		const std::filesystem::path& userDataSidecarPath,
		const std::filesystem::path& onlineDirSidecarPath,
		const GpuShaderFallbackSidecar& sidecar);

	// Executes a single offscreen 16x16 4-quadrant probe for Rung 0 (stateless_gpl_spirv).
	SingleRungOutcome RunRung0StatelessGplSpirvProbe(
		const ProbeDeviceContext& ctx,
		FallbackReason injectedFailure = FallbackReason::None);

	// Executes a single offscreen 16x16 probe for Rung 1 (legacy_gpl).
	SingleRungOutcome RunRung1LegacyGplProbe(
		const ProbeDeviceContext& ctx,
		FallbackReason injectedFailure = FallbackReason::None);

	// Runs the full Phase B probe/demotion/breadcrumb/sidecar lifecycle immediately
	// after vkCreateDevice + InitializeDeviceVulkan + vkGetDeviceQueue.
	PhaseBExecutionResult ExecutePhaseB(
		PhaseBExecutionInput& in,
		const DemoteAndRecreateDeviceFn& onDemote);

	struct RuntimeDeviceLostPersistInput
	{
		bool userOverride = false;
		ProbeTier activeTier = ProbeTier::Monolithic;
		ProbeTier maxAllowedTier = ProbeTier::Monolithic;
		bool hwCanLegacyGpl = false;
		std::string fingerprintKey;
		std::string gpuName;
		std::string driverVersion;
		std::string requestedMode = "auto";
		std::filesystem::path cacheFilePath;
		std::filesystem::path userDataSidecarPath;
		std::filesystem::path onlineDirSidecarPath;
	};

	// Atomically persists a monotonic demotion to vk_shader_probe_cache.json
	// (schemaVersion: 2) and gpu-shader-fallback.json BEFORE aborting on runtime
	// VK_ERROR_DEVICE_LOST, so Auto mode self-heals on next boot.
	// Returns the demotion decision (shouldDemote == true iff demotion was persisted).
	RuntimeDeviceLostDemotionDecision PersistRuntimeDeviceLostDemotion(
		const RuntimeDeviceLostPersistInput& in);
}
