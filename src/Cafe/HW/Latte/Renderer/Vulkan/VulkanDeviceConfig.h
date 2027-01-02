#pragma once

// Pure C++20 Vulkan logical device feature/extension policy, pNext chain
// builder, core-feature sanitizer, and staged vkCreateDevice recovery state
// machine.
//
// Intentionally free of Cemu runtime dependencies so standalone unit tests
// can exhaustively verify Vulkan specification compliance (VUID parity) and
// every device-creation fallback transition directly.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanDeviceFault.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineLibrary.h"

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace VulkanDeviceConfig
{
	// Decodes VkPhysicalDeviceProperties::driverVersion using vendor/driver-specific
	// bit packing so NVIDIA (e.g. 0x91938000 -> "582.78") and Intel Windows
	// (18-bit major / 14-bit minor) never display garbled VK_API_VERSION_* triples.
	inline std::string FormatVulkanDriverVersion(
		VkDriverId driverId,
		uint32_t rawVersion,
		uint32_t vendorId = 0u)
	{
		if (rawVersion == 0u)
			return "0.0.0";

		char buf[48]{};
		const bool isNvidia =
			driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY ||
			(driverId == static_cast<VkDriverId>(0) && vendorId == 0x10DEu);
		if (isNvidia)
		{
			const uint32_t major = (rawVersion >> 22) & 0x3FFu;
			const uint32_t minor = (rawVersion >> 14) & 0xFFu;
			std::snprintf(buf, sizeof(buf), "%u.%02u", major, minor);
			return std::string(buf);
		}
		if (driverId == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS)
		{
			const uint32_t major = (rawVersion >> 14) & 0x3FFFFu;
			const uint32_t minor = rawVersion & 0x3FFFu;
			std::snprintf(buf, sizeof(buf), "%u.%u", major, minor);
			return std::string(buf);
		}
		const uint32_t major = VK_API_VERSION_MAJOR(rawVersion);
		const uint32_t minor = VK_API_VERSION_MINOR(rawVersion);
		const uint32_t patch = VK_API_VERSION_PATCH(rawVersion);
		std::snprintf(buf, sizeof(buf), "%u.%u.%u", major, minor, patch);
		return std::string(buf);
	}

	enum class ShaderPipelineMode : uint8_t
	{
		Unknown = 0,
		StatelessGplSpirv = 1,
		StatelessGplGlsl = 2,
		LegacyGpl = 3,
		Monolithic = 4,
	};

	inline constexpr ShaderPipelineMode ClassifyShaderPipelineMode(
		bool statelessGpl,
		bool directSpirvEnabled,
		bool legacyGpl) noexcept
	{
		if (statelessGpl)
			return directSpirvEnabled
				? ShaderPipelineMode::StatelessGplSpirv
				: ShaderPipelineMode::StatelessGplGlsl;
		if (legacyGpl)
			return ShaderPipelineMode::LegacyGpl;
		return ShaderPipelineMode::Monolithic;
	}

	inline constexpr const char* ShaderPipelineModeLogName(ShaderPipelineMode mode) noexcept
	{
		switch (mode)
		{
		case ShaderPipelineMode::StatelessGplSpirv:
			return "stateless_gpl+spirv";
		case ShaderPipelineMode::StatelessGplGlsl:
			return "stateless_gpl+glsl";
		case ShaderPipelineMode::LegacyGpl:
			return "legacy_gpl";
		case ShaderPipelineMode::Monolithic:
			return "monolithic";
		case ShaderPipelineMode::Unknown:
		default:
			return "unknown";
		}
	}

	inline constexpr const char* ShaderPipelineModeTelemetryName(ShaderPipelineMode mode) noexcept
	{
		switch (mode)
		{
		case ShaderPipelineMode::StatelessGplSpirv:
			return "stateless_gpl_spirv";
		case ShaderPipelineMode::StatelessGplGlsl:
			return "stateless_gpl_glsl";
		case ShaderPipelineMode::LegacyGpl:
			return "legacy_gpl";
		case ShaderPipelineMode::Monolithic:
			return "monolithic";
		case ShaderPipelineMode::Unknown:
		default:
			return "unknown";
		}
	}

	// Decodes NVIDIA proprietary major driver version (e.g. 0x914e4000 -> 581,
	// 0x91938000 -> 582). Returns 0 for non-NVIDIA drivers or zero rawVersion.
	inline constexpr uint32_t DecodeNvidiaDriverMajor(
		VkDriverId driverId,
		uint32_t rawVersion,
		uint32_t vendorId = 0u) noexcept
	{
		if (rawVersion == 0u)
			return 0u;
		const bool isNvidia =
			driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY ||
			(driverId == static_cast<VkDriverId>(0) && vendorId == 0x10DEu);
		if (!isNvidia)
			return 0u;
		return (rawVersion >> 22) & 0x3FFu;
	}

	// Returns true for NVIDIA proprietary R570..R589-branch drivers (570.00..589.99,
	// early Vulkan 1.4.303/1.4.312 branches), which exhibit solid-color / blank-CSS
	// corruption under stateless_gpl+spirv across Maxwell, Pascal, Ampere, Ada, and
	// Blackwell GPUs (#596-#599, #604, #609, #613, #614 RTX 5070 Laptop 576.76) while
	// running legacy_gpl cleanly (536..569 and 590+ are unaffected).
	inline constexpr bool IsBrokenNvidiaR570ToR589Driver(
		VkDriverId driverId,
		uint32_t rawVersion,
		uint32_t vendorId = 0u) noexcept
	{
		const uint32_t major = DecodeNvidiaDriverMajor(driverId, rawVersion, vendorId);
		return major >= 570u && major < 590u;
	}

	// Formats a human-readable error message when required Vulkan instance extensions
	// are missing (fixing upstream empty stringstream throw in VulkanRenderer).
	inline std::string FormatMissingInstanceExtensionsError(
		const std::vector<const char*>& missingExtensions)
	{
		std::string msg = "Missing required Vulkan instance extensions: ";
		bool first = true;
		for (const char* ext : missingExtensions)
		{
			if (!ext || ext[0] == '\0')
				continue;
			if (!first)
				msg += ", ";
			msg += ext;
			first = false;
		}
		if (first)
			msg += "(none reported)";
		msg += ". Please update your graphics card driver or verify Vulkan support.";
		return msg;
	}

	// Returns the filesystem-safe mode partition tag for shaderCache/driver/vk/
	// so driver VkPipelineCache blobs are strictly isolated per shader pipeline
	// mode and LTO configuration.
	inline constexpr const char* DriverPipelineCacheModeTag(
		ShaderPipelineMode mode,
		bool gplLtoEnabled) noexcept
	{
		switch (mode)
		{
		case ShaderPipelineMode::StatelessGplSpirv:
			return "stateless_gpl_spirv";
		case ShaderPipelineMode::StatelessGplGlsl:
			return "stateless_gpl_glsl";
		case ShaderPipelineMode::LegacyGpl:
			return gplLtoEnabled ? "legacy_gpl" : "legacy_gpl_nolto";
		case ShaderPipelineMode::Monolithic:
			return "monolithic";
		case ShaderPipelineMode::Unknown:
		default:
			return "unknown";
		}
	}

	// Formats the post-device-init VK_EXT_graphics_pipeline_library log line so
	// stateless_gpl, legacy_gpl, and disabled are reported accurately.
	inline constexpr const char* FormatGplPostInitStatus(
		bool statelessGpl,
		bool legacyGpl) noexcept
	{
		if (statelessGpl)
			return "enabled (stateless_gpl)";
		if (legacyGpl)
			return "enabled (legacy_gpl)";
		return "disabled";
	}
	struct ExtensionAvailability
	{
		bool tooling_info = false;
		bool depth_range_unrestricted = false;
		bool nv_fill_rectangle = false;
		bool pipeline_feedback = false;
		bool pipeline_creation_cache_control = false;
		bool custom_border_color = false;
		bool cubic_filter = false;
		bool driver_properties = false;
		bool external_memory_host = false;
		bool synchronization2 = false;
		bool dynamic_rendering = false;
		bool shader_float_controls = false;
		bool shader_float16_int8 = false;
		bool present_wait = false; // requires both VK_KHR_present_wait and VK_KHR_present_id
		bool depth_clip_enable = false;
		bool pipeline_robustness = false;
		bool vertex_attribute_divisor = false;
		bool attachment_feedback_loop_layout = false;
		bool attachment_feedback_loop_dynamic_state = false;
		bool pipeline_library = false;
		bool graphics_pipeline_library = false;
		bool extended_dynamic_state = false;
		bool extended_dynamic_state2 = false;
		bool device_fault = false;
	};

	struct QueriedFeatureSupport
	{
		uint32_t instanceApiVersion = VK_API_VERSION_1_1;
		uint32_t deviceApiVersion = VK_API_VERSION_1_1;
		VkDriverId driverId = static_cast<VkDriverId>(0);
		uint32_t driverVersion = 0u;
		uint32_t vendorId = 0u;
		uint32_t deviceId = 0u;
		bool runningUnderWine = false;
		const char* gplEnvValue = nullptr;
		const char* gplLtoEnvValue = nullptr;
		const char* deviceFaultEnvValue = nullptr;
		bool requestStatelessGpl = false;
		bool forceStatelessGplEnv = false;
		bool explicitDynamicRendering = false;
		bool empiricalProbeActive = true;

		bool shaderFloat16Feature = false;
		bool pipelineCreationCacheControlFeature = false;
		bool customBorderColorsFeature = false;
		bool customBorderColorWithoutFormatFeature = false;
		bool presentIdFeature = false;
		bool presentWaitFeature = false;
		bool pipelineRobustnessFeature = false;
		bool depthClipEnableFeature = false;
		bool vertexAttributeInstanceRateDivisorFeature = false;
		bool vertexAttributeSupportsNonZeroFirstInstance = false;
		uint32_t maxVertexAttribDivisor = 0;
		bool attachmentFeedbackLoopLayoutFeature = false;
		bool attachmentFeedbackLoopDynamicStateFeature = false;
		bool dynamicRenderingFeature = false;
		bool extendedDynamicStateFeature = false;
		bool extendedDynamicState2Feature = false;
		uint32_t maxVertexOutputComponents = 0;
		uint32_t maxFragmentInputComponents = 0;
		bool graphicsPipelineLibraryFeature = false;
		bool graphicsPipelineLibraryFastLinkingProp = false;
		bool graphicsPipelineLibraryIndependentInterpProp = false;
		bool shaderRoundingModeRTEFloat32Prop = false;
		bool deviceFaultFeature = false;
	};

	struct ResolvedDeviceConfig
	{
		bool depth_range_unrestricted = false;
		bool nv_fill_rectangle = false;
		bool pipeline_feedback = false;
		bool pipeline_creation_cache_control = false;
		bool enable_pipeline_creation_cache_control_ext = false;
		bool custom_border_color = false;
		bool custom_border_color_without_format = false;
		bool cubic_filter = false;
		bool external_memory_host = false;
		bool synchronization2 = false;
		bool dynamic_rendering = false;
		bool shader_float_controls = false;
		bool shader_rounding_mode_rte_float32 = false;
		bool present_wait = false;
		bool depth_clip_enable = false;
		bool pipeline_robustness = false;
		bool vertex_attribute_divisor = false;
		bool attachment_feedback_loop_layout = false;
		bool attachment_feedback_loop_dynamic_state = false;
		bool pipeline_library = false;
		bool graphics_pipeline_library = false;
		bool extended_dynamic_state = false;
		bool extended_dynamic_state2 = false;
		bool device_fault = false;
		bool stateless_gpl = false;
		bool legacy_gpl = false;
		bool pre_turing_nvidia = false;
		bool nvidia_r570_r589_driver = false;
		bool broken_mesa_radv = false;
		bool hw_can_stateless_gpl = false;
		bool hw_can_legacy_gpl = false;
		VulkanGpl::CapabilityResult gplCap{};

		bool UseLto() const noexcept
		{
			return legacy_gpl && gplCap.ltoEnabled;
		}

		bool UseAttachmentFeedbackLoop() const noexcept
		{
			return attachment_feedback_loop_layout && attachment_feedback_loop_dynamic_state;
		}

		bool HasAnyOptionalExtensionsOrFeatures() const noexcept
		{
			return depth_range_unrestricted ||
				nv_fill_rectangle ||
				pipeline_feedback ||
				pipeline_creation_cache_control ||
				enable_pipeline_creation_cache_control_ext ||
				custom_border_color ||
				custom_border_color_without_format ||
				cubic_filter ||
				external_memory_host ||
				synchronization2 ||
				dynamic_rendering ||
				shader_float_controls ||
				present_wait ||
				depth_clip_enable ||
				pipeline_robustness ||
				vertex_attribute_divisor ||
				UseAttachmentFeedbackLoop() ||
				graphics_pipeline_library ||
				extended_dynamic_state ||
				extended_dynamic_state2 ||
				device_fault;
		}
	};

	// Shared subpass dependencies for the decoupled offscreen present render pass
	// and m_imguiRenderPass when decoupled present is active. Keeping both render
	// passes on the exact same dependency array guarantees Vulkan Section 8.2
	// render-pass compatibility (VUID-VkRenderPassBeginInfo-renderPass-00904)
	// while synchronizing prior PresentThread transfer reads, BackbufferQuad
	// color writes, and ImGui LOAD_OP_LOAD + color writes.
	inline std::array<VkSubpassDependency, 2> BuildDecoupledOffscreenSubpassDependencies() noexcept
	{
		VkSubpassDependency depIn{};
		depIn.srcSubpass = VK_SUBPASS_EXTERNAL;
		depIn.dstSubpass = 0;
		depIn.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		depIn.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		depIn.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		depIn.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		VkSubpassDependency depOut{};
		depOut.srcSubpass = 0;
		depOut.dstSubpass = VK_SUBPASS_EXTERNAL;
		depOut.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		depOut.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		depOut.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		depOut.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		return { depIn, depOut };
	}

	inline bool AreSubpassDependenciesCompatible(
		const VkSubpassDependency* a, uint32_t aCount,
		const VkSubpassDependency* b, uint32_t bCount) noexcept
	{
		if (aCount != bCount)
			return false;
		for (uint32_t i = 0; i < aCount; ++i)
		{
			if (a[i].srcSubpass != b[i].srcSubpass ||
				a[i].dstSubpass != b[i].dstSubpass ||
				a[i].srcStageMask != b[i].srcStageMask ||
				a[i].dstStageMask != b[i].dstStageMask ||
				a[i].srcAccessMask != b[i].srcAccessMask ||
				a[i].dstAccessMask != b[i].dstAccessMask ||
				a[i].dependencyFlags != b[i].dependencyFlags)
			{
				return false;
			}
		}
		return true;
	}

	// VUID-VkGraphicsPipelineCreateInfo-pStages-06894: when static
	// rasterizerDiscardEnable == VK_TRUE (no dynamic RASTERIZER_DISCARD_ENABLE),
	// fragment shader state is not required and pStages must omit
	// VK_SHADER_STAGE_FRAGMENT_BIT.
	inline constexpr bool ShouldIncludeFragmentStage(
		bool hasPixelShader,
		bool staticRasterizerDiscardEnable) noexcept
	{
		return hasPixelShader && !staticRasterizerDiscardEnable;
	}

	inline VkDeviceCreateInfo BuildDeviceCreateInfoHeader(
		const VkDeviceQueueCreateInfo* queueCreateInfos,
		uint32_t queueCreateInfoCount,
		const VkPhysicalDeviceFeatures* enabledFeatures,
		const char* const* enabledExtensions,
		uint32_t enabledExtensionCount,
		const void* pNext) noexcept
	{
		VkDeviceCreateInfo createInfo{};
		createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		createInfo.pNext = pNext;
		createInfo.queueCreateInfoCount = queueCreateInfoCount;
		createInfo.pQueueCreateInfos = queueCreateInfos;
		// VUID-VkDeviceCreateInfo-enabledLayerCount-12384: device layers are deprecated;
		// enabledLayerCount must be 0 (validation layers are enabled at VkInstance creation).
		createInfo.enabledLayerCount = 0;
		createInfo.ppEnabledLayerNames = nullptr;
		createInfo.enabledExtensionCount = enabledExtensionCount;
		createInfo.ppEnabledExtensionNames = enabledExtensions;
		createInfo.pEnabledFeatures = enabledFeatures;
		return createInfo;
	}

	inline bool IsPipelineCreationCacheControlCore(uint32_t instanceApiVersion, uint32_t deviceApiVersion) noexcept
	{
		return (instanceApiVersion >= VK_API_VERSION_1_3) && (deviceApiVersion >= VK_API_VERSION_1_3);
	}

	inline bool CanQueryPipelineCreationCacheControl(
		const ExtensionAvailability& ext,
		uint32_t instanceApiVersion,
		uint32_t deviceApiVersion) noexcept
	{
		return IsPipelineCreationCacheControlCore(instanceApiVersion, deviceApiVersion) ||
			ext.pipeline_creation_cache_control;
	}

	inline bool IsShaderFloat16Int8Core(uint32_t instanceApiVersion, uint32_t deviceApiVersion) noexcept
	{
		return (instanceApiVersion >= VK_API_VERSION_1_2) && (deviceApiVersion >= VK_API_VERSION_1_2);
	}

	inline bool CanQueryShaderFloat16Int8(
		const ExtensionAvailability& ext,
		uint32_t instanceApiVersion,
		uint32_t deviceApiVersion) noexcept
	{
		return IsShaderFloat16Int8Core(instanceApiVersion, deviceApiVersion) ||
			ext.shader_float16_int8;
	}

	// Returns true for pre-Pascal NVIDIA GPUs (Kepler GK1xx 0x0FC0..0x12FF and
	// Maxwell GM10x/GM20x 0x1340..0x17FD, e.g. GTX 750 Ti / 960 / 970 / 980 Ti)
	// on the proprietary NVIDIA driver. Excludes Pascal Tesla GP100 (0x15F7..0x15F9)
	// and leaves all consumer Pascal GP102/104/106/107/108 (0x1B00..0x1DFF) and
	// Turing+ GPUs untouched.
	inline constexpr bool IsPrePascalNvidia(
		VkDriverId driverId,
		uint32_t vendorId,
		uint32_t deviceId) noexcept
	{
		const bool isNvidiaProprietary =
			(driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY) ||
			(driverId == static_cast<VkDriverId>(0) && vendorId == 0x10DEu);
		if (!isNvidiaProprietary)
			return false;
		if (deviceId == 0u || deviceId >= 0x1B00u)
			return false;
		if (deviceId >= 0x15F7u && deviceId <= 0x15F9u)
			return false; // Pascal Tesla GP100
		return true;
	}

	// Returns true for pre-Turing NVIDIA GPUs (Kepler / Maxwell / Pascal, GTX 7xx/9xx/10xx)
	// on the proprietary NVIDIA driver. All consumer pre-Turing NVIDIA GPUs report
	// VkPhysicalDeviceShaderFloat16Int8Features::shaderFloat16 == VK_FALSE, whereas all
	// Turing+ GPUs (GTX 1650/1660, RTX 20xx/30xx/40xx/50xx) report VK_TRUE.
	// Falls back to PCI deviceId < 0x1E00 when shaderFloat16 cannot be queried.
	inline bool IsPreTuringNvidia(
		const ExtensionAvailability& ext,
		const QueriedFeatureSupport& q) noexcept
	{
		const bool isNvidiaProprietary =
			(q.driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY) ||
			(q.driverId == static_cast<VkDriverId>(0) && q.vendorId == 0x10DEu);
		if (!isNvidiaProprietary)
			return false;
		if (CanQueryShaderFloat16Int8(ext, q.instanceApiVersion, q.deviceApiVersion))
			return !q.shaderFloat16Feature;
		return (q.deviceId != 0u) && (q.deviceId < 0x1E00u);
	}

	// Resolves final logical-device extension and feature enables with strict
	// Vulkan spec consistency:
	// - No pNext feature struct is enabled unless both the extension (or core
	//   Vulkan version) and the queried VkBool32 feature bit are supported.
	// - VK_KHR_present_wait / VK_KHR_present_id are gated on both extension
	//   presence and presentId && presentWait feature bits.
	// - VK_EXT_pipeline_creation_cache_control enables the extension name on
	//   Vulkan 1.1/1.2 devices and uses core 1.3 on Vulkan 1.3+ devices.
	// - VK_EXT_custom_border_color requires both customBorderColors and
	//   customBorderColorWithoutFormat.
	// - VK_EXT_depth_clip_enable requires depthClipEnable feature support.
	// - Unused extensions (synchronization2, dynamic_rendering) and
	//   physical-device-only query extensions (driver_properties, tooling_info)
	//   are omitted from logical device creation.
	inline ResolvedDeviceConfig ResolveDeviceConfig(
		const ExtensionAvailability& ext,
		const QueriedFeatureSupport& q) noexcept
	{
		ResolvedDeviceConfig out{};

		out.depth_range_unrestricted = ext.depth_range_unrestricted;
		out.nv_fill_rectangle = ext.nv_fill_rectangle;
		out.pipeline_feedback = ext.pipeline_feedback;
		out.cubic_filter = ext.cubic_filter;
		out.external_memory_host = ext.external_memory_host;
		out.synchronization2 = false;
		out.dynamic_rendering = ext.dynamic_rendering && q.dynamicRenderingFeature;
		out.extended_dynamic_state = ext.extended_dynamic_state && q.extendedDynamicStateFeature;
		out.extended_dynamic_state2 = ext.extended_dynamic_state2 && q.extendedDynamicState2Feature;

		const bool pccCore = IsPipelineCreationCacheControlCore(q.instanceApiVersion, q.deviceApiVersion);
		const bool pccQueryable = CanQueryPipelineCreationCacheControl(ext, q.instanceApiVersion, q.deviceApiVersion);
		out.pipeline_creation_cache_control = pccQueryable && q.pipelineCreationCacheControlFeature;
		out.enable_pipeline_creation_cache_control_ext =
			out.pipeline_creation_cache_control && ext.pipeline_creation_cache_control && !pccCore;

		out.custom_border_color_without_format =
			ext.custom_border_color &&
			q.customBorderColorsFeature &&
			q.customBorderColorWithoutFormatFeature;
		out.custom_border_color = out.custom_border_color_without_format;

		out.shader_rounding_mode_rte_float32 =
			ext.shader_float_controls && q.shaderRoundingModeRTEFloat32Prop;
		out.shader_float_controls = out.shader_rounding_mode_rte_float32;

		out.present_wait = ext.present_wait && q.presentIdFeature && q.presentWaitFeature;

		out.depth_clip_enable = ext.depth_clip_enable && q.depthClipEnableFeature;

		out.pipeline_robustness = ext.pipeline_robustness && q.pipelineRobustnessFeature;

		out.vertex_attribute_divisor =
			ext.vertex_attribute_divisor &&
			q.vertexAttributeInstanceRateDivisorFeature &&
			q.vertexAttributeSupportsNonZeroFirstInstance &&
			(q.maxVertexAttribDivisor >= 0xFFFFu);

		out.attachment_feedback_loop_layout =
			ext.attachment_feedback_loop_layout && q.attachmentFeedbackLoopLayoutFeature;
		out.attachment_feedback_loop_dynamic_state =
			out.attachment_feedback_loop_layout &&
			ext.attachment_feedback_loop_dynamic_state &&
			q.attachmentFeedbackLoopDynamicStateFeature;
		if (!out.attachment_feedback_loop_dynamic_state)
			out.attachment_feedback_loop_layout = false;

		const bool gplExtSupported = ext.pipeline_library && ext.graphics_pipeline_library;
		out.gplCap = VulkanGpl::EvaluateCapability(
			gplExtSupported,
			gplExtSupported && q.graphicsPipelineLibraryFeature,
			gplExtSupported && q.graphicsPipelineLibraryFastLinkingProp,
			gplExtSupported && q.graphicsPipelineLibraryIndependentInterpProp,
			q.gplEnvValue,
			q.driverId,
			q.gplLtoEnvValue,
			q.driverVersion,
			q.runningUnderWine);

		const bool preTuringNvidia = IsPreTuringNvidia(ext, q);
		out.pre_turing_nvidia = preTuringNvidia;
		const bool nvidiaR570ToR589Driver = IsBrokenNvidiaR570ToR589Driver(q.driverId, q.driverVersion, q.vendorId);
		out.nvidia_r570_r589_driver = nvidiaR570ToR589Driver;
		const bool isBrokenMesaRadv =
			(q.driverId == VK_DRIVER_ID_MESA_RADV) &&
			VulkanGpl::IsBrokenMesaRadvVersion(q.driverVersion);
		out.broken_mesa_radv = isBrokenMesaRadv;

		// Enforce the proven hardware/driver safety ceiling monotonically even when
		// empirical shader probing is active: the empirical probe may ONLY demote
		// below this ceiling (never promote unverified/blocked drivers above it).
		if (q.runningUnderWine && out.gplCap.ltoEnvToggle != VulkanGpl::EnvToggle::ForceOn)
			out.gplCap.ltoEnabled = false;

		const bool hasVaryingBudget =
			q.maxVertexOutputComponents >= 128u &&
			q.maxFragmentInputComponents >= 128u;
		out.hw_can_legacy_gpl =
			gplExtSupported &&
			q.graphicsPipelineLibraryFeature &&
			q.graphicsPipelineLibraryFastLinkingProp &&
			!isBrokenMesaRadv &&
			(out.gplCap.envToggle != VulkanGpl::EnvToggle::ForceOff) &&
			!q.explicitDynamicRendering;
		out.hw_can_stateless_gpl =
			q.requestStatelessGpl &&
			out.dynamic_rendering &&
			out.extended_dynamic_state &&
			out.extended_dynamic_state2 &&
			gplExtSupported &&
			q.graphicsPipelineLibraryFeature &&
			q.graphicsPipelineLibraryFastLinkingProp &&
			q.graphicsPipelineLibraryIndependentInterpProp &&
			hasVaryingBudget &&
			!isBrokenMesaRadv &&
			(out.gplCap.envToggle != VulkanGpl::EnvToggle::ForceOff);

		const bool statelessGplAutoAllowed =
			out.gplCap.driverAllowed && !preTuringNvidia && !nvidiaR570ToR589Driver;
		const bool statelessGplAllowed =
			(out.gplCap.envToggle != VulkanGpl::EnvToggle::ForceOff) &&
			(q.forceStatelessGplEnv || out.gplCap.envToggle == VulkanGpl::EnvToggle::ForceOn || statelessGplAutoAllowed);
		const bool statelessGplOk =
			q.requestStatelessGpl &&
			out.dynamic_rendering &&
			out.extended_dynamic_state &&
			out.extended_dynamic_state2 &&
			gplExtSupported &&
			q.graphicsPipelineLibraryFeature &&
			q.graphicsPipelineLibraryFastLinkingProp &&
			q.graphicsPipelineLibraryIndependentInterpProp &&
			hasVaryingBudget &&
			statelessGplAllowed;

		out.stateless_gpl = statelessGplOk;
		if (!statelessGplOk)
		{
			if (!q.explicitDynamicRendering)
				out.dynamic_rendering = false;
			out.extended_dynamic_state = false;
			out.extended_dynamic_state2 = false;
		}
		// Legacy 4-part VkRenderPass GPL stays active only when stateless GPL is inactive
		// and VK_KHR_dynamic_rendering is off (e.g. unit tests or older drivers without EDS 1/2).
		out.legacy_gpl = !statelessGplOk && !out.dynamic_rendering && out.gplCap.enabled;
		out.graphics_pipeline_library = out.stateless_gpl || out.legacy_gpl;
		out.pipeline_library = out.graphics_pipeline_library;

		out.device_fault =
			ext.device_fault &&
			q.deviceFaultFeature &&
			VulkanDeviceFault::IsDeviceFaultEnvEnabled(q.deviceFaultEnvValue);

		return out;
	}

	// Strictly monotonic demotion from stateless_gpl -> legacy_gpl (strips dynamic_rendering,
	// EDS1, and EDS2 unless dynamic rendering was explicitly forced).
	inline void DemoteConfigToLegacyGpl(
		ResolvedDeviceConfig& cfg,
		bool explicitDynamicRendering = false) noexcept
	{
		cfg.stateless_gpl = false;
		if (!explicitDynamicRendering)
			cfg.dynamic_rendering = false;
		cfg.extended_dynamic_state = false;
		cfg.extended_dynamic_state2 = false;
		cfg.legacy_gpl = !cfg.dynamic_rendering && cfg.gplCap.enabled;
		cfg.graphics_pipeline_library = cfg.legacy_gpl;
		cfg.pipeline_library = cfg.legacy_gpl;
	}

	// Strictly monotonic demotion to monolithic pipelines (strips all GPL and EDS state).
	inline void DemoteConfigToMonolithic(
		ResolvedDeviceConfig& cfg,
		bool explicitDynamicRendering = false) noexcept
	{
		cfg.stateless_gpl = false;
		cfg.legacy_gpl = false;
		cfg.graphics_pipeline_library = false;
		cfg.pipeline_library = false;
		if (!explicitDynamicRendering)
			cfg.dynamic_rendering = false;
		cfg.extended_dynamic_state = false;
		cfg.extended_dynamic_state2 = false;
		cfg.gplCap.enabled = false;
		cfg.gplCap.ltoEnabled = false;
	}

	// Returns a minimal safe fallback config with all optional extensions and
	// optional pNext feature structs disabled. Only required swapchain /
	// sampler_mirror_clamp_to_edge extensions remain enabled.
	inline ResolvedDeviceConfig StripOptionalFeaturesForSafeFallback(const ResolvedDeviceConfig& cfg) noexcept
	{
		ResolvedDeviceConfig minimal{};
		minimal.gplCap.driverAllowed = cfg.gplCap.driverAllowed;
		minimal.gplCap.envToggle = cfg.gplCap.envToggle;
		minimal.gplCap.ltoEnvToggle = cfg.gplCap.ltoEnvToggle;
		return minimal;
	}

	// Builds core Vulkan 1.0 VkPhysicalDeviceFeatures strictly gated by what
	// the physical device actually reports as supported.
	inline VkPhysicalDeviceFeatures BuildCoreDeviceFeatures(
		const VkPhysicalDeviceFeatures& supported,
		bool usePipelineRobustness) noexcept
	{
		VkPhysicalDeviceFeatures enabled{};
		enabled.independentBlend = supported.independentBlend;
		enabled.samplerAnisotropy = supported.samplerAnisotropy;
		enabled.imageCubeArray = supported.imageCubeArray;
		enabled.logicOp = supported.logicOp;
		enabled.geometryShader = supported.geometryShader;
		enabled.occlusionQueryPrecise = supported.occlusionQueryPrecise;
		enabled.depthClamp = supported.depthClamp;
		enabled.depthBiasClamp = supported.depthBiasClamp;
		enabled.robustBufferAccess = usePipelineRobustness ? VK_FALSE : supported.robustBufferAccess;
		enabled.vertexPipelineStoresAndAtomics = supported.vertexPipelineStoresAndAtomics;
		return enabled;
	}

	inline std::vector<const char*> BuildDeviceExtensionNames(const ResolvedDeviceConfig& cfg)
	{
		std::vector<const char*> extensions;
		extensions.reserve(18);
		extensions.emplace_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
		extensions.emplace_back(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);

		if (cfg.depth_range_unrestricted)
			extensions.emplace_back(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
		if (cfg.nv_fill_rectangle)
			extensions.emplace_back(VK_NV_FILL_RECTANGLE_EXTENSION_NAME);
		if (cfg.pipeline_feedback)
			extensions.emplace_back(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
		if (cfg.enable_pipeline_creation_cache_control_ext)
			extensions.emplace_back(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
		if (cfg.cubic_filter)
			extensions.emplace_back(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
		if (cfg.custom_border_color)
			extensions.emplace_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
		if (cfg.external_memory_host)
			extensions.emplace_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
		if (cfg.shader_float_controls)
			extensions.emplace_back(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
		if (cfg.depth_clip_enable)
			extensions.emplace_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
		if (cfg.present_wait)
		{
			extensions.emplace_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
			extensions.emplace_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
		}
		if (cfg.pipeline_robustness)
			extensions.emplace_back(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
		if (cfg.vertex_attribute_divisor)
			extensions.emplace_back(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
		if (cfg.UseAttachmentFeedbackLoop())
		{
			extensions.emplace_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
			extensions.emplace_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
		}
		if (cfg.dynamic_rendering)
			extensions.emplace_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
		if (cfg.graphics_pipeline_library)
		{
			extensions.emplace_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
			extensions.emplace_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
		}
		if (cfg.extended_dynamic_state)
			extensions.emplace_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
		if (cfg.extended_dynamic_state2)
			extensions.emplace_back(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
		if (cfg.device_fault)
			extensions.emplace_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
		return extensions;
	}

	inline std::vector<const char*> DescribeEnabledFeatureChain(const ResolvedDeviceConfig& cfg)
	{
		std::vector<const char*> names;
		if (cfg.pipeline_creation_cache_control)
			names.emplace_back("pipelineCreationCacheControl");
		if (cfg.custom_border_color_without_format)
			names.emplace_back("customBorderColorWithoutFormat");
		if (cfg.present_wait)
		{
			names.emplace_back("presentId");
			names.emplace_back("presentWait");
		}
		if (cfg.pipeline_robustness)
			names.emplace_back("pipelineRobustness");
		if (cfg.depth_clip_enable)
			names.emplace_back("depthClipEnable");
		if (cfg.UseAttachmentFeedbackLoop())
		{
			names.emplace_back("attachmentFeedbackLoopLayout");
			names.emplace_back("attachmentFeedbackLoopDynamicState");
		}
		if (cfg.vertex_attribute_divisor)
			names.emplace_back("vertexAttributeInstanceRateDivisor");
		if (cfg.dynamic_rendering)
			names.emplace_back("dynamicRendering");
		if (cfg.graphics_pipeline_library)
			names.emplace_back("graphicsPipelineLibrary");
		if (cfg.extended_dynamic_state)
			names.emplace_back("extendedDynamicState");
		if (cfg.extended_dynamic_state2)
			names.emplace_back("extendedDynamicState2");
		if (cfg.device_fault)
			names.emplace_back("deviceFault");
		return names;
	}

	// Non-movable owner for stack-allocated VkDeviceCreateInfo::pNext feature
	// structs so every creation stage uses identical, leak-free pNext wiring.
	struct DeviceFeatureChain
	{
		VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cacheControlFeature{};
		VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderColorFeature{};
		VkPhysicalDevicePresentIdFeaturesKHR presentIdFeature{};
		VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeature{};
		VkPhysicalDevicePipelineRobustnessFeaturesEXT pipelineRobustnessFeature{};
		VkPhysicalDeviceDepthClipEnableFeaturesEXT depthClipEnableFeature{};
		VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT attachmentFeedbackLoopLayoutFeature{};
		VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT attachmentFeedbackLoopDynamicStateFeature{};
		VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR vertexAttributeDivisorFeature{};
		VkPhysicalDeviceDynamicRenderingFeaturesKHR dynamicRenderingFeature{};
		VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplDeviceFeature{};
		VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds1Feature{};
		VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2Feature{};
		VkPhysicalDeviceFaultFeaturesEXT deviceFaultFeature{};

		DeviceFeatureChain() = default;
		DeviceFeatureChain(const DeviceFeatureChain&) = delete;
		DeviceFeatureChain& operator=(const DeviceFeatureChain&) = delete;
		DeviceFeatureChain(DeviceFeatureChain&&) = delete;
		DeviceFeatureChain& operator=(DeviceFeatureChain&&) = delete;

		const void* Build(const ResolvedDeviceConfig& cfg) noexcept
		{
			cacheControlFeature = {};
			customBorderColorFeature = {};
			presentIdFeature = {};
			presentWaitFeature = {};
			pipelineRobustnessFeature = {};
			depthClipEnableFeature = {};
			attachmentFeedbackLoopLayoutFeature = {};
			attachmentFeedbackLoopDynamicStateFeature = {};
			vertexAttributeDivisorFeature = {};
			dynamicRenderingFeature = {};
			gplDeviceFeature = {};
			eds1Feature = {};
			eds2Feature = {};
			deviceFaultFeature = {};

			void* head = nullptr;

			if (cfg.pipeline_creation_cache_control)
			{
				cacheControlFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
				cacheControlFeature.pNext = head;
				cacheControlFeature.pipelineCreationCacheControl = VK_TRUE;
				head = &cacheControlFeature;
			}
			if (cfg.custom_border_color_without_format)
			{
				customBorderColorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
				customBorderColorFeature.pNext = head;
				customBorderColorFeature.customBorderColors = VK_TRUE;
				customBorderColorFeature.customBorderColorWithoutFormat = VK_TRUE;
				head = &customBorderColorFeature;
			}
			if (cfg.present_wait)
			{
				presentIdFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
				presentIdFeature.pNext = head;
				presentIdFeature.presentId = VK_TRUE;
				head = &presentIdFeature;

				presentWaitFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
				presentWaitFeature.pNext = head;
				presentWaitFeature.presentWait = VK_TRUE;
				head = &presentWaitFeature;
			}
			if (cfg.pipeline_robustness)
			{
				pipelineRobustnessFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT;
				pipelineRobustnessFeature.pNext = head;
				pipelineRobustnessFeature.pipelineRobustness = VK_TRUE;
				head = &pipelineRobustnessFeature;
			}
			if (cfg.depth_clip_enable)
			{
				depthClipEnableFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT;
				depthClipEnableFeature.pNext = head;
				depthClipEnableFeature.depthClipEnable = VK_TRUE;
				head = &depthClipEnableFeature;
			}
			if (cfg.UseAttachmentFeedbackLoop())
			{
				attachmentFeedbackLoopLayoutFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT;
				attachmentFeedbackLoopLayoutFeature.pNext = head;
				attachmentFeedbackLoopLayoutFeature.attachmentFeedbackLoopLayout = VK_TRUE;
				head = &attachmentFeedbackLoopLayoutFeature;

				attachmentFeedbackLoopDynamicStateFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT;
				attachmentFeedbackLoopDynamicStateFeature.pNext = head;
				attachmentFeedbackLoopDynamicStateFeature.attachmentFeedbackLoopDynamicState = VK_TRUE;
				head = &attachmentFeedbackLoopDynamicStateFeature;
			}
			if (cfg.vertex_attribute_divisor)
			{
				vertexAttributeDivisorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR;
				vertexAttributeDivisorFeature.pNext = head;
				vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor = VK_TRUE;
				head = &vertexAttributeDivisorFeature;
			}
			if (cfg.dynamic_rendering)
			{
				dynamicRenderingFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR;
				dynamicRenderingFeature.pNext = head;
				dynamicRenderingFeature.dynamicRendering = VK_TRUE;
				head = &dynamicRenderingFeature;
			}
			if (cfg.graphics_pipeline_library)
			{
				gplDeviceFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
				gplDeviceFeature.pNext = head;
				gplDeviceFeature.graphicsPipelineLibrary = VK_TRUE;
				head = &gplDeviceFeature;
			}
			if (cfg.extended_dynamic_state)
			{
				eds1Feature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
				eds1Feature.pNext = head;
				eds1Feature.extendedDynamicState = VK_TRUE;
				head = &eds1Feature;
			}
			if (cfg.extended_dynamic_state2)
			{
				eds2Feature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT;
				eds2Feature.pNext = head;
				eds2Feature.extendedDynamicState2 = VK_TRUE;
				head = &eds2Feature;
			}
			if (cfg.device_fault)
			{
				deviceFaultFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
				deviceFaultFeature.pNext = head;
				deviceFaultFeature.deviceFault = VK_TRUE;
				// Never request raw opaque vendor binary dumps (may contain arbitrary GPU memory/PII).
				deviceFaultFeature.deviceFaultVendorBinary = VK_FALSE;
				head = &deviceFaultFeature;
			}

			return head;
		}
	};

	enum class DeviceCreationStage : uint8_t
	{
		Stage1_Full = 0,
		Stage2_MinimalExtensions = 1,
		Stage3a_NoImplicitLayers_Full = 2,
		Stage3b_NoImplicitLayers_Minimal = 3,
		Failed = 4,
	};

	inline const char* StageName(DeviceCreationStage stage) noexcept
	{
		switch (stage)
		{
		case DeviceCreationStage::Stage1_Full:
			return "Stage1_Full";
		case DeviceCreationStage::Stage2_MinimalExtensions:
			return "Stage2_MinimalExtensions";
		case DeviceCreationStage::Stage3a_NoImplicitLayers_Full:
			return "Stage3a_NoImplicitLayers_Full";
		case DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal:
			return "Stage3b_NoImplicitLayers_Minimal";
		case DeviceCreationStage::Failed:
			return "Failed";
		default:
			return "Unknown";
		}
	}

	inline bool IsMinimalStage(DeviceCreationStage stage) noexcept
	{
		return stage == DeviceCreationStage::Stage2_MinimalExtensions ||
			stage == DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal;
	}

	inline bool RequiresInstanceRebuild(DeviceCreationStage stage) noexcept
	{
		return stage == DeviceCreationStage::Stage3a_NoImplicitLayers_Full;
	}

	// Returns updated VK_LOADER_LAYERS_DISABLE value that appends "~implicit~",
	// or std::nullopt if implicit layers are already disabled by "~implicit~"
	// or "~all~".
	inline std::optional<std::string> BuildImplicitLayerDisableEnvValue(const char* existingValue)
	{
		if (existingValue == nullptr)
			return std::string("~implicit~");

		const std::string_view raw = VulkanGpl::TrimAsciiWhitespace(std::string_view(existingValue));
		if (raw.empty())
			return std::string("~implicit~");

		size_t pos = 0;
		while (pos <= raw.size())
		{
			const size_t comma = raw.find(',', pos);
			const std::string_view token = VulkanGpl::TrimAsciiWhitespace(
				comma == std::string_view::npos ? raw.substr(pos) : raw.substr(pos, comma - pos));
			if (token == "~implicit~" || token == "~all~")
				return std::nullopt;
			if (comma == std::string_view::npos)
				break;
			pos = comma + 1;
		}

		std::string combined(raw);
		if (!combined.empty() && combined.back() != ',')
			combined.push_back(',');
		combined.append("~implicit~");
		return combined;
	}

	// Clamps fallback VkInstance apiVersion to Vulkan 1.3 (minimum 1.1),
	// avoiding Vulkan 1.4 loader/layer mismatches while preserving Vulkan 1.3
	// core support (including pipelineCreationCacheControl).
	inline uint32_t ComputeSafeFallbackInstanceApiVersion(uint32_t originalApiVersion) noexcept
	{
		if (originalApiVersion < VK_API_VERSION_1_1)
			return VK_API_VERSION_1_1;
		return std::min(originalApiVersion, static_cast<uint32_t>(VK_API_VERSION_1_3));
	}

	// Strictly monotonic staged recovery transitions for vkCreateDevice failure.
	inline DeviceCreationStage NextCreationStage(
		DeviceCreationStage current,
		bool hasOptionalExtensionsEnabled,
		bool canRetryWithLayerIsolation) noexcept
	{
		switch (current)
		{
		case DeviceCreationStage::Stage1_Full:
			if (hasOptionalExtensionsEnabled)
				return DeviceCreationStage::Stage2_MinimalExtensions;
			if (canRetryWithLayerIsolation)
				return DeviceCreationStage::Stage3a_NoImplicitLayers_Full;
			return DeviceCreationStage::Failed;
		case DeviceCreationStage::Stage2_MinimalExtensions:
			if (canRetryWithLayerIsolation)
				return DeviceCreationStage::Stage3a_NoImplicitLayers_Full;
			return DeviceCreationStage::Failed;
		case DeviceCreationStage::Stage3a_NoImplicitLayers_Full:
			if (hasOptionalExtensionsEnabled)
				return DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal;
			return DeviceCreationStage::Failed;
		case DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal:
		case DeviceCreationStage::Failed:
		default:
			return DeviceCreationStage::Failed;
		}
	}
}
