#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanDeviceConfig.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define EXPECT_TRUE(x) Check((x), #x, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __LINE__)
#define EXPECT_EQ(a, b) Check((a) == (b), #a " == " #b, __LINE__)

	bool HasExtension(const std::vector<const char*>& exts, const char* name)
	{
		return std::any_of(exts.begin(), exts.end(), [name](const char* e) {
			return e != nullptr && std::strcmp(e, name) == 0;
		});
	}

	std::vector<VkStructureType> WalkPNextSTypes(const void* head)
	{
		std::vector<VkStructureType> types;
		const auto* cur = static_cast<const VkBaseInStructure*>(head);
		int guard = 0;
		while (cur != nullptr)
		{
			EXPECT_TRUE(++guard < 64);
			types.push_back(cur->sType);
			cur = cur->pNext;
		}
		return types;
	}

	bool HasSType(const std::vector<VkStructureType>& types, VkStructureType sType)
	{
		return std::find(types.begin(), types.end(), sType) != types.end();
	}

	// Verifies VUID invariants between ResolvedDeviceConfig, used_extensions, and pNext chain.
	void VerifyVuidConsistency(
		const VulkanDeviceConfig::ResolvedDeviceConfig& cfg,
		uint32_t instanceApiVersion,
		uint32_t deviceApiVersion)
	{
		const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);
		VulkanDeviceConfig::DeviceFeatureChain chain;
		const void* pNext = chain.Build(cfg);
		const auto sTypes = WalkPNextSTypes(pNext);

		// Zero duplicate extension names and zero duplicate pNext sTypes.
		std::set<std::string> uniqueExts;
		for (const char* e : exts)
		{
			EXPECT_TRUE(e != nullptr);
			EXPECT_TRUE(uniqueExts.insert(e).second);
		}
		std::set<VkStructureType> uniqueSTypes;
		for (VkStructureType st : sTypes)
		{
			EXPECT_TRUE(uniqueSTypes.insert(st).second);
		}

		// Required extensions always present.
		EXPECT_TRUE(HasExtension(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME));
		EXPECT_TRUE(HasExtension(exts, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME));

		// Unused / physical-device-only extensions never passed to vkCreateDevice.
		EXPECT_FALSE(HasExtension(exts, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_EXT_TOOLING_INFO_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME));

		// Every pNext feature struct has its required extension or core Vulkan version.
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT))
		{
			const bool isCore13 = VulkanDeviceConfig::IsPipelineCreationCacheControlCore(instanceApiVersion, deviceApiVersion);
			EXPECT_TRUE(isCore13 || HasExtension(exts, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME));
			EXPECT_EQ(chain.cacheControlFeature.pipelineCreationCacheControl, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME));
			EXPECT_EQ(chain.customBorderColorFeature.customBorderColors, VK_TRUE);
			EXPECT_EQ(chain.customBorderColorFeature.customBorderColorWithoutFormat, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR) ||
			HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR))
		{
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR));
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR));
			EXPECT_TRUE(HasExtension(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME));
			EXPECT_TRUE(HasExtension(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME));
			EXPECT_EQ(chain.presentIdFeature.presentId, VK_TRUE);
			EXPECT_EQ(chain.presentWaitFeature.presentWait, VK_TRUE);
		}
		if (HasExtension(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME) ||
			HasExtension(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME))
		{
			EXPECT_TRUE(cfg.present_wait);
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR));
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME));
			EXPECT_EQ(chain.pipelineRobustnessFeature.pipelineRobustness, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_DEVICE_FAULT_EXTENSION_NAME));
			EXPECT_EQ(chain.deviceFaultFeature.deviceFault, VK_TRUE);
			EXPECT_EQ(chain.deviceFaultFeature.deviceFaultVendorBinary, VK_FALSE);
		}
		if (HasExtension(exts, VK_EXT_DEVICE_FAULT_EXTENSION_NAME))
		{
			EXPECT_TRUE(cfg.device_fault);
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT));
		}
		if (HasExtension(exts, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME) ||
			HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME));
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT));
			EXPECT_EQ(chain.depthClipEnableFeature.depthClipEnable, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR))
		{
			EXPECT_TRUE(HasExtension(exts, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME));
			EXPECT_EQ(chain.vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME));
			EXPECT_TRUE(HasExtension(exts, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME));
			EXPECT_EQ(chain.gplDeviceFeature.graphicsPipelineLibrary, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR) ||
			HasExtension(exts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME))
		{
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR));
			EXPECT_TRUE(HasExtension(exts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME));
			EXPECT_EQ(chain.dynamicRenderingFeature.dynamicRendering, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT) ||
			HasExtension(exts, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME))
		{
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT));
			EXPECT_TRUE(HasExtension(exts, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME));
			EXPECT_EQ(chain.eds1Feature.extendedDynamicState, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT) ||
			HasExtension(exts, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME))
		{
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT));
			EXPECT_TRUE(HasExtension(exts, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME));
			EXPECT_EQ(chain.eds2Feature.extendedDynamicState2, VK_TRUE);
		}
	}

	void TestBug406IntelIrisXePresentWaitAndGplGating()
	{
		// Matches Bug #406 hardware profile:
		// Intel Iris Xe (0x8086:0x9a49), driver 32.0.101.7095, Vulkan 1.4,
		// VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS (5), GPL ext+feature present
		// but driver not allowlisted under auto, attachment_feedback_loop absent,
		// and present_wait extensions advertised while presentWait feature is VK_FALSE.
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.tooling_info = true;
		ext.pipeline_feedback = true;
		ext.pipeline_creation_cache_control = true;
		ext.custom_border_color = true;
		ext.driver_properties = true;
		ext.external_memory_host = true;
		ext.synchronization2 = true;
		ext.shader_float_controls = true;
		ext.present_wait = true; // extension names exposed by ICD
		ext.depth_clip_enable = true;
		ext.pipeline_robustness = true;
		ext.vertex_attribute_divisor = true;
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;

		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.instanceApiVersion = VK_API_VERSION_1_4;
		q.deviceApiVersion = VK_API_VERSION_1_4;
		q.driverId = VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS; // 5
		q.gplEnvValue = nullptr; // auto
		q.pipelineCreationCacheControlFeature = true;
		q.customBorderColorsFeature = true;
		q.customBorderColorWithoutFormatFeature = true;
		q.presentIdFeature = true;
		q.presentWaitFeature = false; // unsupported feature!
		q.pipelineRobustnessFeature = true;
		q.depthClipEnableFeature = true;
		q.vertexAttributeInstanceRateDivisorFeature = true;
		q.vertexAttributeSupportsNonZeroFirstInstance = true;
		q.maxVertexAttribDivisor = 0xFFFFFFFFu;
		q.graphicsPipelineLibraryFeature = true;
		q.graphicsPipelineLibraryFastLinkingProp = true;
		q.graphicsPipelineLibraryIndependentInterpProp = true;
		q.shaderRoundingModeRTEFloat32Prop = true;

		const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		// Bug 1 regression check: present_wait MUST be disabled when feature bit is false.
		EXPECT_FALSE(cfg.present_wait);
		// Safety ceiling strictly preserved on Intel driverId=5 under auto (even when empiricalProbeActive=true).
		EXPECT_FALSE(cfg.graphics_pipeline_library);
		EXPECT_FALSE(cfg.gplCap.driverAllowed);
		// Core 1.3+ pipeline_creation_cache_control enabled without redundant ext string.
		EXPECT_TRUE(cfg.pipeline_creation_cache_control);
		EXPECT_FALSE(cfg.enable_pipeline_creation_cache_control_ext);
		// Depth clip enable properly enabled with its feature struct.
		EXPECT_TRUE(cfg.depth_clip_enable);
		// Unused synchronization2 disabled.
		EXPECT_FALSE(cfg.synchronization2);

		VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);

		const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);
		EXPECT_FALSE(HasExtension(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME));

		// Legacy static allowlist mode (empiricalProbeActive=false) also gates Intel driverId=5.
		auto qStatic = q;
		qStatic.empiricalProbeActive = false;
		const auto cfgStatic = VulkanDeviceConfig::ResolveDeviceConfig(ext, qStatic);
		EXPECT_FALSE(cfgStatic.graphics_pipeline_library);
		EXPECT_FALSE(cfgStatic.gplCap.driverAllowed);
		VerifyVuidConsistency(cfgStatic, qStatic.instanceApiVersion, qStatic.deviceApiVersion);
	}

	void TestPipelineCreationCacheControlVulkan12Vs13()
	{
		// Case A: Vulkan 1.2 without VK_EXT_pipeline_creation_cache_control.
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			EXPECT_FALSE(VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(ext, VK_API_VERSION_1_2, VK_API_VERSION_1_2));
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_2;
			q.deviceApiVersion = VK_API_VERSION_1_2;
			q.pipelineCreationCacheControlFeature = true; // even if garbage/stale
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.pipeline_creation_cache_control);
			EXPECT_FALSE(cfg.enable_pipeline_creation_cache_control_ext);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
		// Case B: Vulkan 1.2 WITH VK_EXT_pipeline_creation_cache_control.
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			ext.pipeline_creation_cache_control = true;
			EXPECT_TRUE(VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(ext, VK_API_VERSION_1_2, VK_API_VERSION_1_2));
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_2;
			q.deviceApiVersion = VK_API_VERSION_1_2;
			q.pipelineCreationCacheControlFeature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.pipeline_creation_cache_control);
			EXPECT_TRUE(cfg.enable_pipeline_creation_cache_control_ext);
			const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);
			EXPECT_TRUE(HasExtension(exts, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME));
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
		// Case C: Vulkan 1.3+ core without extension listed separately.
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			EXPECT_TRUE(VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(ext, VK_API_VERSION_1_3, VK_API_VERSION_1_3));
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_3;
			q.deviceApiVersion = VK_API_VERSION_1_3;
			q.pipelineCreationCacheControlFeature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.pipeline_creation_cache_control);
			EXPECT_FALSE(cfg.enable_pipeline_creation_cache_control_ext);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestCustomBorderColorAndDepthClipFeatureGating()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.custom_border_color = true;
		ext.depth_clip_enable = true;

		// customBorderColors=false must disable custom_border_color completely.
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.customBorderColorsFeature = false;
			q.customBorderColorWithoutFormatFeature = true;
			q.depthClipEnableFeature = false;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.custom_border_color);
			EXPECT_FALSE(cfg.custom_border_color_without_format);
			EXPECT_FALSE(cfg.depth_clip_enable);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
		// Both true enables both cleanly.
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.customBorderColorsFeature = true;
			q.customBorderColorWithoutFormatFeature = true;
			q.depthClipEnableFeature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.custom_border_color);
			EXPECT_TRUE(cfg.custom_border_color_without_format);
			EXPECT_TRUE(cfg.depth_clip_enable);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestNvidiaAndRadvGplPreserved()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;
		ext.present_wait = true;
		ext.pipeline_robustness = true;
		ext.attachment_feedback_loop_layout = true;
		ext.attachment_feedback_loop_dynamic_state = true;

		for (VkDriverId driver : { VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV })
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_4;
			q.deviceApiVersion = VK_API_VERSION_1_4;
			q.driverId = driver;
			q.pipelineCreationCacheControlFeature = true;
			q.presentIdFeature = true;
			q.presentWaitFeature = true;
			q.pipelineRobustnessFeature = true;
			q.attachmentFeedbackLoopLayoutFeature = true;
			q.attachmentFeedbackLoopDynamicStateFeature = true;
			q.graphicsPipelineLibraryFeature = true;
			q.graphicsPipelineLibraryFastLinkingProp = true;
			q.graphicsPipelineLibraryIndependentInterpProp = true;

			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.graphics_pipeline_library);
			EXPECT_TRUE(cfg.present_wait);
			EXPECT_TRUE(cfg.UseAttachmentFeedbackLoop());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// Steam Deck Wine 11.0 + Mesa RADV 26.0.0-devel disables auto GPL cleanly.
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_4;
			q.deviceApiVersion = VK_API_VERSION_1_4;
			q.driverId = VK_DRIVER_ID_MESA_RADV;
			q.driverVersion = VK_MAKE_VERSION(26, 0, 0);
			q.runningUnderWine = true;
			q.graphicsPipelineLibraryFeature = true;
			q.graphicsPipelineLibraryFastLinkingProp = true;
			q.graphicsPipelineLibraryIndependentInterpProp = true;

			const auto cfgAuto = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(!cfgAuto.graphics_pipeline_library);
			EXPECT_TRUE(!cfgAuto.pipeline_library);
			EXPECT_TRUE(!cfgAuto.gplCap.driverAllowed);
			VerifyVuidConsistency(cfgAuto, q.instanceApiVersion, q.deviceApiVersion);

			q.gplEnvValue = "1";
			const auto cfgForce = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfgForce.graphics_pipeline_library);
			EXPECT_TRUE(cfgForce.pipeline_library);
			VerifyVuidConsistency(cfgForce, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestSafeFallbackStripAndCoreFeatures()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.depth_range_unrestricted = true;
		ext.pipeline_feedback = true;
		ext.pipeline_creation_cache_control = true;
		ext.custom_border_color = true;
		ext.external_memory_host = true;
		ext.shader_float_controls = true;
		ext.present_wait = true;
		ext.depth_clip_enable = true;
		ext.pipeline_robustness = true;
		ext.vertex_attribute_divisor = true;
		ext.attachment_feedback_loop_layout = true;
		ext.attachment_feedback_loop_dynamic_state = true;
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;

		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.instanceApiVersion = VK_API_VERSION_1_4;
		q.deviceApiVersion = VK_API_VERSION_1_4;
		q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
		q.pipelineCreationCacheControlFeature = true;
		q.customBorderColorsFeature = true;
		q.customBorderColorWithoutFormatFeature = true;
		q.presentIdFeature = true;
		q.presentWaitFeature = true;
		q.pipelineRobustnessFeature = true;
		q.depthClipEnableFeature = true;
		q.vertexAttributeInstanceRateDivisorFeature = true;
		q.vertexAttributeSupportsNonZeroFirstInstance = true;
		q.maxVertexAttribDivisor = 0xFFFFu;
		q.attachmentFeedbackLoopLayoutFeature = true;
		q.attachmentFeedbackLoopDynamicStateFeature = true;
		q.graphicsPipelineLibraryFeature = true;
		q.graphicsPipelineLibraryFastLinkingProp = true;
		q.graphicsPipelineLibraryIndependentInterpProp = true;
		q.shaderRoundingModeRTEFloat32Prop = true;

		const auto fullCfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_TRUE(fullCfg.HasAnyOptionalExtensionsOrFeatures());
		const auto safeCfg = VulkanDeviceConfig::StripOptionalFeaturesForSafeFallback(fullCfg);
		EXPECT_FALSE(safeCfg.HasAnyOptionalExtensionsOrFeatures());

		const auto safeExts = VulkanDeviceConfig::BuildDeviceExtensionNames(safeCfg);
		EXPECT_EQ(safeExts.size(), size_t{ 2 });
		EXPECT_TRUE(HasExtension(safeExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME));
		EXPECT_TRUE(HasExtension(safeExts, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME));

		VulkanDeviceConfig::DeviceFeatureChain chain;
		EXPECT_TRUE(chain.Build(safeCfg) == nullptr);
		VerifyVuidConsistency(safeCfg, q.instanceApiVersion, q.deviceApiVersion);

		// Core features strictly gated on physical device support, and robustBufferAccess flips on fallback.
		VkPhysicalDeviceFeatures supported{};
		supported.independentBlend = VK_TRUE;
		supported.samplerAnisotropy = VK_TRUE;
		supported.imageCubeArray = VK_FALSE; // unsupported on hypothetical driver
		supported.logicOp = VK_TRUE;
		supported.geometryShader = VK_TRUE;
		supported.occlusionQueryPrecise = VK_TRUE;
		supported.depthClamp = VK_TRUE;
		supported.depthBiasClamp = VK_TRUE;
		supported.robustBufferAccess = VK_TRUE;
		supported.vertexPipelineStoresAndAtomics = VK_TRUE;

		const auto fullCore = VulkanDeviceConfig::BuildCoreDeviceFeatures(supported, fullCfg.pipeline_robustness);
		EXPECT_EQ(fullCore.imageCubeArray, VK_FALSE);
		EXPECT_EQ(fullCore.robustBufferAccess, VK_FALSE);

		const auto safeCore = VulkanDeviceConfig::BuildCoreDeviceFeatures(supported, safeCfg.pipeline_robustness);
		EXPECT_EQ(safeCore.imageCubeArray, VK_FALSE);
		EXPECT_EQ(safeCore.robustBufferAccess, VK_TRUE);
	}

	void TestStagedRecoveryStateMachineAndLayerDisableEnv()
	{
		using Stage = VulkanDeviceConfig::DeviceCreationStage;

		// Full progression: Stage1 -> Stage2 -> Stage3a -> Stage3b -> Failed.
		Stage s = Stage::Stage1_Full;
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage2_MinimalExtensions);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage3a_NoImplicitLayers_Full);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage3b_NoImplicitLayers_Minimal);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Failed);

		// When no optional extensions are enabled, skip Stage2 and Stage3b cleanly.
		s = VulkanDeviceConfig::NextCreationStage(Stage::Stage1_Full, /*hasOptional=*/false, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage3a_NoImplicitLayers_Full);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/false, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Failed);

		// When implicit layer isolation is not possible (already active + api <= 1.3), stop after Stage2.
		s = VulkanDeviceConfig::NextCreationStage(Stage::Stage1_Full, /*hasOptional=*/true, /*canIsolate=*/false);
		EXPECT_EQ(s, Stage::Stage2_MinimalExtensions);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/false);
		EXPECT_EQ(s, Stage::Failed);

		// BuildImplicitLayerDisableEnvValue cases.
		{
			const auto v1 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue(nullptr);
			EXPECT_TRUE(v1.has_value() && *v1 == "~implicit~");
			const auto v2 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("   ");
			EXPECT_TRUE(v2.has_value() && *v2 == "~implicit~");
			const auto v3 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("VK_LAYER_FOO");
			EXPECT_TRUE(v3.has_value() && *v3 == "VK_LAYER_FOO,~implicit~");
			const auto v4 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("~implicit~");
			EXPECT_FALSE(v4.has_value());
			const auto v5 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("VK_LAYER_FOO, ~implicit~ ,VK_LAYER_BAR");
			EXPECT_FALSE(v5.has_value());
			const auto v6 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("~all~");
			EXPECT_FALSE(v6.has_value());
		}

		// ComputeSafeFallbackInstanceApiVersion clamps 1.4 -> 1.3, preserves 1.1..1.3.
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_4), VK_API_VERSION_1_3);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_3), VK_API_VERSION_1_3);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_2), VK_API_VERSION_1_2);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_1), VK_API_VERSION_1_1);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_0), VK_API_VERSION_1_1);
	}

	void TestExhaustiveFeatureMatrixVuidInvariants()
	{
		// Sweep 2^8 key extension/feature combinations across Vulkan 1.2 and 1.4.
		const uint32_t versions[2] = { VK_API_VERSION_1_2, VK_API_VERSION_1_4 };
		for (uint32_t ver : versions)
		{
			for (uint32_t mask = 0; mask < 256u; ++mask)
			{
				VulkanDeviceConfig::ExtensionAvailability ext{};
				VulkanDeviceConfig::QueriedFeatureSupport q{};
				q.instanceApiVersion = ver;
				q.deviceApiVersion = ver;
				q.driverId = (mask & 1u) ? VK_DRIVER_ID_NVIDIA_PROPRIETARY : VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;

				ext.pipeline_creation_cache_control = (mask & (1u << 1)) != 0;
				q.pipelineCreationCacheControlFeature = (mask & (1u << 2)) != 0;

				ext.custom_border_color = (mask & (1u << 3)) != 0;
				q.customBorderColorsFeature = (mask & (1u << 4)) != 0;
				q.customBorderColorWithoutFormatFeature = (mask & (1u << 5)) != 0;

				ext.present_wait = (mask & (1u << 6)) != 0;
				q.presentIdFeature = (mask & (1u << 7)) != 0;
				q.presentWaitFeature = ((mask & (1u << 6)) != 0) && ((mask & (1u << 1)) != 0);

				ext.depth_clip_enable = (mask & (1u << 2)) != 0;
				q.depthClipEnableFeature = (mask & (1u << 3)) != 0;

				ext.pipeline_robustness = (mask & (1u << 4)) != 0;
				q.pipelineRobustnessFeature = (mask & (1u << 5)) != 0;

				ext.pipeline_library = (mask & (1u << 0)) != 0;
				ext.graphics_pipeline_library = ext.pipeline_library;
				q.graphicsPipelineLibraryFeature = (mask & (1u << 7)) != 0;
				q.graphicsPipelineLibraryFastLinkingProp = true;

				const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
				VerifyVuidConsistency(cfg, ver, ver);
			}
		}
	}

	void TestGplLtoEnvOverrideAndSafeFallback()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;

		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.instanceApiVersion = VK_API_VERSION_1_4;
		q.deviceApiVersion = VK_API_VERSION_1_4;
		q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
		q.graphicsPipelineLibraryFeature = true;
		q.graphicsPipelineLibraryFastLinkingProp = true;
		q.graphicsPipelineLibraryIndependentInterpProp = true;
		q.gplEnvValue = "auto";
		q.gplLtoEnvValue = nullptr;

		const auto cfgDefault = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_TRUE(cfgDefault.graphics_pipeline_library);
		EXPECT_TRUE(cfgDefault.gplCap.enabled);
		EXPECT_TRUE(cfgDefault.gplCap.ltoEnabled);
		EXPECT_EQ(cfgDefault.gplCap.ltoEnvToggle, VulkanGpl::EnvToggle::Auto);

		q.gplLtoEnvValue = "0";
		const auto cfgNoLto = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_TRUE(cfgNoLto.graphics_pipeline_library);
		EXPECT_TRUE(cfgNoLto.gplCap.enabled);
		EXPECT_FALSE(cfgNoLto.gplCap.ltoEnabled);
		EXPECT_EQ(cfgNoLto.gplCap.ltoEnvToggle, VulkanGpl::EnvToggle::ForceOff);

		const auto fallback = VulkanDeviceConfig::StripOptionalFeaturesForSafeFallback(cfgDefault);
		EXPECT_FALSE(fallback.graphics_pipeline_library);
		EXPECT_FALSE(fallback.gplCap.enabled);
		EXPECT_FALSE(fallback.gplCap.ltoEnabled);
		EXPECT_EQ(fallback.gplCap.ltoEnvToggle, VulkanGpl::EnvToggle::Auto);
	}

	void TestStatelessGplDynamicRenderingAndAllowlistReconciliation()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.dynamic_rendering = true;
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;
		ext.extended_dynamic_state = true;
		ext.extended_dynamic_state2 = true;

		VulkanDeviceConfig::QueriedFeatureSupport baseQ{};
		baseQ.instanceApiVersion = VK_API_VERSION_1_4;
		baseQ.deviceApiVersion = VK_API_VERSION_1_4;
		baseQ.requestStatelessGpl = true;
		baseQ.dynamicRenderingFeature = true;
		baseQ.extendedDynamicStateFeature = true;
		baseQ.extendedDynamicState2Feature = true;
		baseQ.maxVertexOutputComponents = 128;
		baseQ.maxFragmentInputComponents = 128;
		baseQ.graphicsPipelineLibraryFeature = true;
		baseQ.graphicsPipelineLibraryFastLinkingProp = true;
		baseQ.graphicsPipelineLibraryIndependentInterpProp = true;

		// NVIDIA Turing+ proprietary native -> stateless GPL + dynamic rendering + EDS1/2 enabled, legacy GPL off.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x2B85u;
			q.shaderFloat16Feature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.pre_turing_nvidia);
			EXPECT_FALSE(cfg.UseLto());
			EXPECT_TRUE(cfg.dynamic_rendering);
			EXPECT_TRUE(cfg.extended_dynamic_state);
			EXPECT_TRUE(cfg.extended_dynamic_state2);
			EXPECT_TRUE(cfg.graphics_pipeline_library);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// Mesa RADV 26.0.5+ native -> stateless GPL enabled.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_MESA_RADV;
			q.driverVersion = VK_MAKE_API_VERSION(0, 26, 0, 5);
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_TRUE(cfg.dynamic_rendering);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// Mesa RADV broken window 25.3.0..26.0.4 -> stateless GPL + legacy GPL blocked, dynamic rendering stripped.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_MESA_RADV;
			q.driverVersion = VK_MAKE_API_VERSION(0, 26, 0, 4);
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.dynamic_rendering);
			EXPECT_FALSE(cfg.extended_dynamic_state);
			EXPECT_FALSE(cfg.extended_dynamic_state2);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// Windows-under-Wine (even with RADV/NVIDIA) -> ceiling is strictly Monolithic under auto;
		// explicit forceStatelessGplEnv still allows opt-in testing.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_MESA_RADV;
			q.driverVersion = VK_MAKE_API_VERSION(0, 26, 0, 5);
			q.runningUnderWine = true;
			const auto cfgAuto = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfgAuto.stateless_gpl);
			EXPECT_FALSE(cfgAuto.legacy_gpl);
			EXPECT_FALSE(cfgAuto.graphics_pipeline_library);
			EXPECT_FALSE(cfgAuto.dynamic_rendering);
			EXPECT_FALSE(cfgAuto.gplCap.driverAllowed);
			EXPECT_FALSE(cfgAuto.gplCap.ltoEnabled);
			VerifyVuidConsistency(cfgAuto, q.instanceApiVersion, q.deviceApiVersion);

			auto qForced = q;
			qForced.forceStatelessGplEnv = true;
			const auto cfgForced = VulkanDeviceConfig::ResolveDeviceConfig(ext, qForced);
			EXPECT_TRUE(cfgForced.stateless_gpl);
			EXPECT_TRUE(cfgForced.dynamic_rendering);
			EXPECT_FALSE(cfgForced.gplCap.ltoEnabled);
			VerifyVuidConsistency(cfgForced, qForced.instanceApiVersion, qForced.deviceApiVersion);
		}

		// CEMU_VK_GPL=0 disables both stateless and legacy GPL even if requestStatelessGpl=true.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.gplEnvValue = "0";
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.graphics_pipeline_library);
			EXPECT_FALSE(cfg.dynamic_rendering);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// Insufficient varying budget (<128) disables stateless GPL cleanly.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.shaderFloat16Feature = true;
			q.maxVertexOutputComponents = 64;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.dynamic_rendering);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestPreTuringNvidiaPascalGateAndMatrix()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.dynamic_rendering = true;
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;
		ext.extended_dynamic_state = true;
		ext.extended_dynamic_state2 = true;
		ext.shader_float16_int8 = true;

		VulkanDeviceConfig::QueriedFeatureSupport baseQ{};
		baseQ.instanceApiVersion = VK_API_VERSION_1_4;
		baseQ.deviceApiVersion = VK_API_VERSION_1_4;
		baseQ.requestStatelessGpl = true;
		baseQ.dynamicRenderingFeature = true;
		baseQ.extendedDynamicStateFeature = true;
		baseQ.extendedDynamicState2Feature = true;
		baseQ.maxVertexOutputComponents = 128;
		baseQ.maxFragmentInputComponents = 128;
		baseQ.graphicsPipelineLibraryFeature = true;
		baseQ.graphicsPipelineLibraryFastLinkingProp = true;
		baseQ.graphicsPipelineLibraryIndependentInterpProp = true;

		// 1. NVIDIA Pascal (GTX 1070 Ti):
		//    Strictly capped at legacy_gpl under auto (even with empiricalProbeActive=true) -
		//    never promoted to stateless_gpl!
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x1B82u;
			q.shaderFloat16Feature = false;
			q.gplEnvValue = "auto";
			const auto cfgProbe = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfgProbe.pre_turing_nvidia);
			EXPECT_FALSE(cfgProbe.stateless_gpl);
			EXPECT_TRUE(cfgProbe.legacy_gpl);
			EXPECT_TRUE(cfgProbe.graphics_pipeline_library);
			EXPECT_TRUE(cfgProbe.pipeline_library);
			EXPECT_FALSE(cfgProbe.dynamic_rendering);
			EXPECT_FALSE(cfgProbe.extended_dynamic_state);
			EXPECT_FALSE(cfgProbe.extended_dynamic_state2);
			EXPECT_TRUE(cfgProbe.UseLto());
			EXPECT_TRUE(cfgProbe.hw_can_legacy_gpl);
			const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfgProbe);
			EXPECT_FALSE(HasExtension(exts, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME));
			VerifyVuidConsistency(cfgProbe, q.instanceApiVersion, q.deviceApiVersion);

			// Demotion from legacy_gpl to monolithic strips GPL cleanly.
			auto cfgMono = cfgProbe;
			VulkanDeviceConfig::DemoteConfigToMonolithic(cfgMono, false);
			EXPECT_FALSE(cfgMono.stateless_gpl);
			EXPECT_FALSE(cfgMono.legacy_gpl);
			EXPECT_FALSE(cfgMono.graphics_pipeline_library);
			EXPECT_FALSE(cfgMono.UseLto());
			VerifyVuidConsistency(cfgMono, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 1b. IsPrePascalNvidia PCI device ID boundary checks (Kepler / Maxwell vs GP100 / Pascal / Turing+).
		{
			// Kepler & Maxwell GM10x/GM20x -> true
			EXPECT_TRUE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1184u)); // GTX 770 (Kepler)
			EXPECT_TRUE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1380u)); // GTX 750 Ti (GM107)
			EXPECT_TRUE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1401u)); // GTX 960 (GM206)
			EXPECT_TRUE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x17C8u)); // GTX 980 Ti (GM200)
			// Vulkan 1.1 fallback (driverId == 0 with NVIDIA vendorId) -> true
			EXPECT_TRUE(VulkanDeviceConfig::IsPrePascalNvidia(static_cast<VkDriverId>(0), 0x10DEu, 0x17C8u));
			// Pascal Tesla GP100 exclusion (0x15F7..0x15F9) -> false
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x15F7u));
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x15F8u));
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x15F9u));
			// Consumer Pascal GP102/104/106/107 (0x1B00..0x1DFF) -> false
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1B00u));
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1B06u)); // GTX 1080 Ti
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1B81u)); // GTX 1070
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1C03u)); // GTX 1060
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x1C81u)); // GTX 1050
			// Turing+ -> false
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x2704u)); // RTX 4080
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0x2B85u)); // RTX 5080
			// Unknown deviceId == 0 or non-NVIDIA proprietary drivers -> false
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x10DEu, 0u));
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_MESA_RADV, 0x1002u, 0x1401u));
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(VK_DRIVER_ID_AMD_PROPRIETARY, 0x1002u, 0x1401u));
			EXPECT_FALSE(VulkanDeviceConfig::IsPrePascalNvidia(static_cast<VkDriverId>(0), 0x8086u, 0x1401u));
		}

		// 2. NVIDIA Pascal fallback when shaderFloat16 query is unavailable (Vulkan 1.1, no ext, deviceId < 0x1E00).
		{
			auto extNoFp16 = ext;
			extNoFp16.shader_float16_int8 = false;
			auto q = baseQ;
			q.instanceApiVersion = VK_API_VERSION_1_1;
			q.deviceApiVersion = VK_API_VERSION_1_1;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x1B82u; // GTX 1070 Ti (< 0x1E00)
			q.shaderFloat16Feature = false;
			q.empiricalProbeActive = false;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(extNoFp16, q);
			EXPECT_TRUE(cfg.pre_turing_nvidia);
			EXPECT_FALSE(cfg.stateless_gpl);
			EXPECT_TRUE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.dynamic_rendering);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 3. NVIDIA Pascal with CEMU_VK_GPL=1 -> stateless_gpl=true (explicit override works).
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x1B82u;
			q.shaderFloat16Feature = false;
			q.gplEnvValue = "1";
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.pre_turing_nvidia);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_TRUE(cfg.dynamic_rendering);
			EXPECT_TRUE(cfg.extended_dynamic_state);
			EXPECT_TRUE(cfg.extended_dynamic_state2);
			EXPECT_FALSE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 4. NVIDIA Pascal with CEMU_VK_STATELESS_GPL=1 / CEMU_VK_PIPELINE_LIBRARIES=1 -> stateless_gpl=true.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x1B82u;
			q.shaderFloat16Feature = false;
			q.forceStatelessGplEnv = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.pre_turing_nvidia);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 5. NVIDIA Pascal with CEMU_VK_GPL=0 -> stateless_gpl=false, legacy_gpl=false (monolithic).
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x1B82u;
			q.shaderFloat16Feature = false;
			q.gplEnvValue = "0";
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.graphics_pipeline_library);
			EXPECT_FALSE(cfg.dynamic_rendering);
			EXPECT_FALSE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 6. NVIDIA Turing+ (GTX 1650/1660, RTX 20xx-50xx: shaderFloat16=true, auto) -> stateless_gpl=true, legacy_gpl=false.
		for (uint32_t devId : { 0x1F82u, 0x21C4u, 0x1F08u, 0x2B85u })
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.vendorId = 0x10DEu;
			q.deviceId = devId;
			q.shaderFloat16Feature = true;
			q.gplEnvValue = "auto";
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.pre_turing_nvidia);
			EXPECT_FALSE(cfg.nvidia_r570_r589_driver);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_TRUE(cfg.dynamic_rendering);
			EXPECT_TRUE(cfg.extended_dynamic_state);
			EXPECT_TRUE(cfg.extended_dynamic_state2);
			EXPECT_FALSE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 7. AMD RADV Linux (auto) -> stateless_gpl=true, legacy_gpl=false.
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_MESA_RADV;
			q.driverVersion = VK_MAKE_API_VERSION(0, 26, 0, 5);
			q.vendorId = 0x1002u;
			q.shaderFloat16Feature = false; // non-NVIDIA unaffected by float16 gate
			q.gplEnvValue = "auto";
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.pre_turing_nvidia);
			EXPECT_FALSE(cfg.nvidia_r570_r589_driver);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_FALSE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}

		// 8. AMD Windows proprietary & open-source (auto):
		//    Strictly capped at monolithic (even with empiricalProbeActive=true) -
		//    NEVER promoted to stateless_gpl or legacy_gpl!
		for (VkDriverId amdDrv : { VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_AMD_OPEN_SOURCE })
		{
			for (uint32_t amdVer : {
				VK_MAKE_API_VERSION(0, 26, 11, 2),
				VK_MAKE_API_VERSION(0, 26, 2, 2),
				VK_MAKE_API_VERSION(0, 2, 0, 353),
				VK_MAKE_API_VERSION(0, 26, 12, 1),
				VK_MAKE_API_VERSION(0, 24, 30, 66) })
			{
				auto q = baseQ;
				q.driverId = amdDrv;
				q.driverVersion = amdVer;
				q.vendorId = 0x1002u;
				q.shaderFloat16Feature = true;
				q.gplEnvValue = "auto";
				q.empiricalProbeActive = true;
				const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
				EXPECT_FALSE(cfg.pre_turing_nvidia);
				EXPECT_FALSE(cfg.nvidia_r570_r589_driver);
				EXPECT_FALSE(cfg.gplCap.driverAllowed);
				EXPECT_FALSE(cfg.stateless_gpl);
				EXPECT_FALSE(cfg.legacy_gpl);
				EXPECT_FALSE(cfg.graphics_pipeline_library);
				EXPECT_FALSE(cfg.pipeline_library);
				EXPECT_FALSE(cfg.dynamic_rendering);
				EXPECT_FALSE(cfg.extended_dynamic_state);
				EXPECT_FALSE(cfg.extended_dynamic_state2);
				EXPECT_FALSE(cfg.UseLto());
				VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
			}
		}

		// 9. NVIDIA Turing+ on R570..R589-branch drivers (e.g. 581.80 RTX 4080 #651, 572.70, 576.76):
		//    Strictly capped at legacy_gpl under auto (even with empiricalProbeActive=true) -
		//    NEVER promoted to stateless_gpl!
		auto makeNvVer = [](uint32_t major, uint32_t minor) -> uint32_t {
			return (major << 22) | (minor << 14);
		};
		for (uint32_t brokenVer : { makeNvVer(570, 0), makeNvVer(572, 70), 0x90130000u /* 576.76 #614 */, makeNvVer(579, 99), makeNvVer(580, 0), 0x914E4000u /* 581.57 #609 */, makeNvVer(581, 80) /* #651 */, makeNvVer(582, 66), 0x91938000u /* 582.78 */, makeNvVer(589, 99) })
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.driverVersion = brokenVer;
			q.vendorId = 0x10DEu;
			q.deviceId = (brokenVer == 0x90130000u) ? 0x2D18u : 0x24A0u;
			q.shaderFloat16Feature = true;
			q.gplEnvValue = "auto";
			q.empiricalProbeActive = true;

			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.pre_turing_nvidia);
			EXPECT_TRUE(cfg.nvidia_r570_r589_driver);
			EXPECT_TRUE(cfg.gplCap.driverAllowed);
			EXPECT_FALSE(cfg.stateless_gpl);
			EXPECT_TRUE(cfg.legacy_gpl);
			EXPECT_TRUE(cfg.graphics_pipeline_library);
			EXPECT_FALSE(cfg.dynamic_rendering);
			EXPECT_FALSE(cfg.extended_dynamic_state);
			EXPECT_FALSE(cfg.extended_dynamic_state2);
			EXPECT_TRUE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);

			// Explicit CEMU_VK_STATELESS_GPL=1 override still allows opt-in stateless_gpl testing on R570..R589.
			auto qForce = q;
			qForce.forceStatelessGplEnv = true;
			const auto cfgForce = VulkanDeviceConfig::ResolveDeviceConfig(ext, qForce);
			EXPECT_TRUE(cfgForce.stateless_gpl);
			EXPECT_FALSE(cfgForce.legacy_gpl);
			VerifyVuidConsistency(cfgForce, qForce.instanceApiVersion, qForce.deviceApiVersion);
		}
		for (uint32_t cleanVer : { makeNvVer(536, 48), makeNvVer(560, 94), makeNvVer(569, 99), makeNvVer(590, 0), makeNvVer(591, 86), makeNvVer(621, 47) })
		{
			auto q = baseQ;
			q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			q.driverVersion = cleanVer;
			q.vendorId = 0x10DEu;
			q.deviceId = 0x24A0u; // Ampere / Turing+
			q.shaderFloat16Feature = true;
			q.gplEnvValue = "auto";
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.pre_turing_nvidia);
			EXPECT_FALSE(cfg.nvidia_r570_r589_driver);
			EXPECT_TRUE(cfg.stateless_gpl);
			EXPECT_FALSE(cfg.legacy_gpl);
			EXPECT_TRUE(cfg.dynamic_rendering);
			EXPECT_TRUE(cfg.extended_dynamic_state);
			EXPECT_TRUE(cfg.extended_dynamic_state2);
			EXPECT_FALSE(cfg.UseLto());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestLiveValidationErrorGuards00904_06894_12384()
	{
		// 1. VUID-VkRenderPassBeginInfo-renderPass-00904: decoupled offscreen present and
		//    ImGui render passes share identical 2-element subpass dependencies, and depIn
		//    includes COLOR_ATTACHMENT_READ_BIT for ImGui LOAD_OP_LOAD visibility.
		const auto offscreenDeps = VulkanDeviceConfig::BuildDecoupledOffscreenSubpassDependencies();
		const auto imguiDeps = VulkanDeviceConfig::BuildDecoupledOffscreenSubpassDependencies();
		EXPECT_TRUE(VulkanDeviceConfig::AreSubpassDependenciesCompatible(
			offscreenDeps.data(), static_cast<uint32_t>(offscreenDeps.size()),
			imguiDeps.data(), static_cast<uint32_t>(imguiDeps.size())));
		EXPECT_FALSE(VulkanDeviceConfig::AreSubpassDependenciesCompatible(
			offscreenDeps.data(), static_cast<uint32_t>(offscreenDeps.size()),
			nullptr, 0u));
		EXPECT_TRUE((offscreenDeps[0].dstAccessMask & VK_ACCESS_COLOR_ATTACHMENT_READ_BIT) != 0);
		EXPECT_TRUE((offscreenDeps[0].dstAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) != 0);
		EXPECT_EQ(offscreenDeps[0].srcSubpass, VK_SUBPASS_EXTERNAL);
		EXPECT_EQ(offscreenDeps[0].dstSubpass, 0u);
		EXPECT_EQ(offscreenDeps[1].srcSubpass, 0u);
		EXPECT_EQ(offscreenDeps[1].dstSubpass, VK_SUBPASS_EXTERNAL);

		// 2. VUID-VkGraphicsPipelineCreateInfo-pStages-06894 & VUID-RuntimeSpirv-OpEntryPoint-08743:
		//    fragment stage is included iff pixel shader is present and static rasterizerDiscardEnable is false.
		EXPECT_TRUE(VulkanDeviceConfig::ShouldIncludeFragmentStage(/*hasPixelShader=*/true, /*staticRasterizerDiscardEnable=*/false));
		EXPECT_FALSE(VulkanDeviceConfig::ShouldIncludeFragmentStage(/*hasPixelShader=*/true, /*staticRasterizerDiscardEnable=*/true));
		EXPECT_FALSE(VulkanDeviceConfig::ShouldIncludeFragmentStage(/*hasPixelShader=*/false, /*staticRasterizerDiscardEnable=*/false));
		EXPECT_FALSE(VulkanDeviceConfig::ShouldIncludeFragmentStage(/*hasPixelShader=*/false, /*staticRasterizerDiscardEnable=*/true));

		// 3. VUID-VkDeviceCreateInfo-enabledLayerCount-12384: device create info must always
		//    leave deprecated enabledLayerCount == 0 and ppEnabledLayerNames == nullptr.
		VkDeviceQueueCreateInfo queueInfo{};
		queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		VkPhysicalDeviceFeatures feats{};
		const char* exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
		const VkDeviceCreateInfo devInfo = VulkanDeviceConfig::BuildDeviceCreateInfoHeader(
			&queueInfo, 1u, &feats, exts, 1u, nullptr);
		EXPECT_EQ(devInfo.sType, VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
		EXPECT_EQ(devInfo.enabledLayerCount, 0u);
		EXPECT_TRUE(devInfo.ppEnabledLayerNames == nullptr);
		EXPECT_EQ(devInfo.enabledExtensionCount, 1u);
		EXPECT_EQ(devInfo.queueCreateInfoCount, 1u);
	}

	void TestFormatVulkanDriverVersionAndShaderPipelineMode()
	{
		// NVIDIA proprietary bit packing: (v >> 22) & 0x3FF, (v >> 14) & 0xFF
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x91938000u),
			std::string("582.78"));
		// NVIDIA minor < 10 zero-pads to 2 digits (e.g. 560.05)
		const uint32_t nv560_05 = (560u << 22) | (5u << 14);
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_NVIDIA_PROPRIETARY, nv560_05),
			std::string("560.05"));
		// NVIDIA fallback when VK_KHR_driver_properties is absent (driverId=0, vendorId=0x10DE)
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(static_cast<VkDriverId>(0), 0x91938000u, 0x10DEu),
			std::string("582.78"));

		// Intel proprietary Windows bit packing: (v >> 14) & 0x3FFFF, v & 0x3FFF
		const uint32_t intelWin = (101u << 14) | 6078u;
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, intelWin),
			std::string("101.6078"));

		// AMD proprietary & Mesa RADV / Intel Mesa use standard VK_API_VERSION_MAJOR/MINOR/PATCH
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_AMD_PROPRIETARY, VK_MAKE_API_VERSION(0, 2, 0, 353)),
			std::string("2.0.353"));
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_MESA_RADV, VK_MAKE_API_VERSION(0, 26, 0, 5)),
			std::string("26.0.5"));
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_MAKE_API_VERSION(0, 24, 3, 1)),
			std::string("24.3.1"));
		EXPECT_EQ(
			VulkanDeviceConfig::FormatVulkanDriverVersion(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0u),
			std::string("0.0.0"));

		// ShaderPipelineMode classification (log + telemetry names)
		{
			const auto m = VulkanDeviceConfig::ClassifyShaderPipelineMode(true, true, false);
			EXPECT_EQ(m, VulkanDeviceConfig::ShaderPipelineMode::StatelessGplSpirv);
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeLogName(m)), std::string("stateless_gpl+spirv"));
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(m)), std::string("stateless_gpl_spirv"));
		}
		{
			const auto m = VulkanDeviceConfig::ClassifyShaderPipelineMode(true, false, false);
			EXPECT_EQ(m, VulkanDeviceConfig::ShaderPipelineMode::StatelessGplGlsl);
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeLogName(m)), std::string("stateless_gpl+glsl"));
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(m)), std::string("stateless_gpl_glsl"));
		}
		{
			const auto m = VulkanDeviceConfig::ClassifyShaderPipelineMode(false, true, true);
			EXPECT_EQ(m, VulkanDeviceConfig::ShaderPipelineMode::LegacyGpl);
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeLogName(m)), std::string("legacy_gpl"));
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(m)), std::string("legacy_gpl"));
		}
		{
			const auto m = VulkanDeviceConfig::ClassifyShaderPipelineMode(false, false, false);
			EXPECT_EQ(m, VulkanDeviceConfig::ShaderPipelineMode::Monolithic);
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeLogName(m)), std::string("monolithic"));
			EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(m)), std::string("monolithic"));
		}
		EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeLogName(VulkanDeviceConfig::ShaderPipelineMode::Unknown)), std::string("unknown"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(VulkanDeviceConfig::ShaderPipelineMode::Unknown)), std::string("unknown"));

		// NVIDIA R570..R589 driver major decoding & gate (570.xx..589.xx only, never non-NVIDIA or 536/560/569/590/591/621)
		EXPECT_EQ(VulkanDeviceConfig::DecodeNvidiaDriverMajor(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x90130000u), 576u);
		EXPECT_EQ(VulkanDeviceConfig::DecodeNvidiaDriverMajor(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x914E4000u), 581u);
		EXPECT_EQ(VulkanDeviceConfig::DecodeNvidiaDriverMajor(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x91938000u), 582u);
		EXPECT_EQ(VulkanDeviceConfig::DecodeNvidiaDriverMajor(static_cast<VkDriverId>(0), 0x914E4000u, 0x10DEu), 581u);
		EXPECT_EQ(VulkanDeviceConfig::DecodeNvidiaDriverMajor(VK_DRIVER_ID_AMD_PROPRIETARY, 0x914E4000u, 0x1002u), 0u);
		EXPECT_EQ(VulkanDeviceConfig::DecodeNvidiaDriverMajor(VK_DRIVER_ID_MESA_RADV, 0x914E4000u, 0x1002u), 0u);
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (570u << 22)));
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x90130000u));
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (579u << 22) | (99u << 14)));
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (580u << 22)));
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x914E4000u));
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x91938000u));
		EXPECT_TRUE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (589u << 22) | (99u << 14)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (536u << 22) | (48u << 14)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (560u << 22) | (94u << 14)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (569u << 22) | (99u << 14)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (590u << 22)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (591u << 22) | (86u << 14)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, (621u << 22) | (47u << 14)));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0u));
		EXPECT_FALSE(VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(VK_DRIVER_ID_MESA_RADV, 0x914E4000u, 0x1002u));

		// Missing Vulkan instance extensions error message MUST never be blank
		{
			const std::string err = VulkanDeviceConfig::FormatMissingInstanceExtensionsError(
				{ VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_win32_surface" });
			EXPECT_EQ(
				err,
				std::string("Missing required Vulkan instance extensions: VK_KHR_surface, VK_KHR_win32_surface. Please update your graphics card driver or verify Vulkan support."));
		}

		// Mode-partitioned shaderCache/driver/vk/ tags
		EXPECT_EQ(std::string(VulkanDeviceConfig::DriverPipelineCacheModeTag(VulkanDeviceConfig::ShaderPipelineMode::StatelessGplSpirv, false)), std::string("stateless_gpl_spirv"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::DriverPipelineCacheModeTag(VulkanDeviceConfig::ShaderPipelineMode::StatelessGplGlsl, false)), std::string("stateless_gpl_glsl"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::DriverPipelineCacheModeTag(VulkanDeviceConfig::ShaderPipelineMode::LegacyGpl, true)), std::string("legacy_gpl"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::DriverPipelineCacheModeTag(VulkanDeviceConfig::ShaderPipelineMode::LegacyGpl, false)), std::string("legacy_gpl_nolto"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::DriverPipelineCacheModeTag(VulkanDeviceConfig::ShaderPipelineMode::Monolithic, false)), std::string("monolithic"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::DriverPipelineCacheModeTag(VulkanDeviceConfig::ShaderPipelineMode::Unknown, false)), std::string("unknown"));

		// Post-init GPL status string honestly distinguishes stateless_gpl, legacy_gpl, and disabled
		EXPECT_EQ(std::string(VulkanDeviceConfig::FormatGplPostInitStatus(true, false)), std::string("enabled (stateless_gpl)"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::FormatGplPostInitStatus(false, true)), std::string("enabled (legacy_gpl)"));
		EXPECT_EQ(std::string(VulkanDeviceConfig::FormatGplPostInitStatus(false, false)), std::string("disabled"));
	}

	void TestDeviceFaultConfigSanitizationAndFormatting()
	{
		// 1. Default-OFF invariant: VK_EXT_device_fault is strictly opt-in across all
		// drivers (on AMD Windows PAL/amdvlk64.dll, default-ON deviceFault=VK_TRUE
		// activates GPUVM page-fault trapping and triggers VK_ERROR_DEVICE_LOST on boot
		// even in monolithic mode with shader probe skipped: #650-#680).
		struct DriverCase
		{
			const char* label;
			uint32_t vendorId;
			uint32_t deviceId;
			VkDriverId driverId;
			uint32_t driverVersion;
			const char* gplEnv;
		};
		const std::array<DriverCase, 6> defaultOffCases = {{
			{ "AMD RX 6800 26.2.2 auto (#678/#680)", 0x1002u, 0x73bfu, VK_DRIVER_ID_AMD_PROPRIETARY, 0x00800161u, nullptr },
			{ "AMD RX 6600 26.12.1 classic (#675/#679)", 0x1002u, 0x73ffu, VK_DRIVER_ID_AMD_PROPRIETARY, 0x00800161u, "0" },
			{ "AMD RX 9070 XT 26.11.2 auto (#655/#670)", 0x1002u, 0x7550u, VK_DRIVER_ID_AMD_PROPRIETARY, 0x008001a0u, nullptr },
			{ "NVIDIA RTX 4080 auto", 0x10deu, 0x2704u, VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0x9b438000u, nullptr },
			{ "Mesa RADV 26.3.3", 0x1002u, 0x1638u, VK_DRIVER_ID_MESA_RADV, 0x06803003u, nullptr },
			{ "Intel Arc Windows", 0x8086u, 0xe20bu, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, 0x00195fc4u, nullptr },
		}};
		for (const auto& tc : defaultOffCases)
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			ext.device_fault = true;
			ext.pipeline_library = true;
			ext.graphics_pipeline_library = true;
			ext.dynamic_rendering = true;
			ext.extended_dynamic_state = true;
			ext.extended_dynamic_state2 = true;

			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_4;
			q.deviceApiVersion = VK_API_VERSION_1_4;
			q.vendorId = tc.vendorId;
			q.deviceId = tc.deviceId;
			q.driverId = tc.driverId;
			q.driverVersion = tc.driverVersion;
			q.gplEnvValue = tc.gplEnv;
			q.requestStatelessGpl = true;
			q.dynamicRenderingFeature = true;
			q.extendedDynamicStateFeature = true;
			q.extendedDynamicState2Feature = true;
			q.maxVertexOutputComponents = 128u;
			q.maxFragmentInputComponents = 128u;
			q.graphicsPipelineLibraryFeature = true;
			q.graphicsPipelineLibraryFastLinkingProp = true;
			q.graphicsPipelineLibraryIndependentInterpProp = true;
			q.deviceFaultFeature = true;
			q.deviceFaultEnvValue = nullptr;

			const auto resolved = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(resolved.device_fault);
			VerifyVuidConsistency(resolved, q.instanceApiVersion, q.deviceApiVersion);
			EXPECT_FALSE(HasExtension(VulkanDeviceConfig::BuildDeviceExtensionNames(resolved), VK_EXT_DEVICE_FAULT_EXTENSION_NAME));
			{
				const auto chainNames = VulkanDeviceConfig::DescribeEnabledFeatureChain(resolved);
				EXPECT_FALSE(std::any_of(chainNames.begin(), chainNames.end(), [](const char* n) {
					return std::strcmp(n, "deviceFault") == 0;
				}));
			}
			VulkanDeviceConfig::DeviceFeatureChain chain;
			const auto sTypes = WalkPNextSTypes(chain.Build(resolved));
			EXPECT_FALSE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT));

			if (tc.driverId == VK_DRIVER_ID_AMD_PROPRIETARY)
			{
				// AMD Windows auto/classic parity with v0.3.42: strictly monolithic, zero GPL/EDS/device_fault.
				EXPECT_FALSE(resolved.stateless_gpl);
				EXPECT_FALSE(resolved.legacy_gpl);
				EXPECT_FALSE(resolved.graphics_pipeline_library);
				EXPECT_FALSE(resolved.dynamic_rendering);
				EXPECT_FALSE(resolved.extended_dynamic_state);
				EXPECT_FALSE(resolved.extended_dynamic_state2);
			}
		}

		// 2. Non-opt-in env values stay disabled; explicit opt-in enables when ext + feature are supported.
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.device_fault = true;
		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.deviceFaultFeature = true;

		for (const char* notOptIn : { "", "   ", "0", "false", "OFF", " no ", "auto", "invalid" })
		{
			q.deviceFaultEnvValue = notOptIn;
			const auto disabled = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(disabled.device_fault);
			VerifyVuidConsistency(disabled, q.instanceApiVersion, q.deviceApiVersion);
		}

		for (const char* optIn : { "1", "true", "TRUE", "on", " yes " })
		{
			q.deviceFaultEnvValue = optIn;
			const auto enabled = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(enabled.device_fault);
			EXPECT_TRUE(enabled.HasAnyOptionalExtensionsOrFeatures());
			VerifyVuidConsistency(enabled, q.instanceApiVersion, q.deviceApiVersion);
			EXPECT_TRUE(HasExtension(VulkanDeviceConfig::BuildDeviceExtensionNames(enabled), VK_EXT_DEVICE_FAULT_EXTENSION_NAME));
			{
				const auto chainNames = VulkanDeviceConfig::DescribeEnabledFeatureChain(enabled);
				EXPECT_TRUE(std::any_of(chainNames.begin(), chainNames.end(), [](const char* n) {
					return std::strcmp(n, "deviceFault") == 0;
				}));
			}
		}

		// Feature bit false -> disabled even when explicitly opted in via CEMU_VK_DEVICE_FAULT=1.
		q.deviceFaultEnvValue = "1";
		q.deviceFaultFeature = false;
		const auto noFeat = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_FALSE(noFeat.device_fault);
		VerifyVuidConsistency(noFeat, q.instanceApiVersion, q.deviceApiVersion);

		// Extension absent -> disabled even when opted in and feature bit forced.
		ext.device_fault = false;
		q.deviceFaultFeature = true;
		const auto noExt = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_FALSE(noExt.device_fault);
		VerifyVuidConsistency(noExt, q.instanceApiVersion, q.deviceApiVersion);

		// Stage 2 minimal fallback strips device_fault cleanly from an opted-in config.
		ext.device_fault = true;
		q.deviceFaultFeature = true;
		q.deviceFaultEnvValue = "1";
		const auto optedIn = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_TRUE(optedIn.device_fault);
		const auto stripped = VulkanDeviceConfig::StripOptionalFeaturesForSafeFallback(optedIn);
		EXPECT_FALSE(stripped.device_fault);
		VerifyVuidConsistency(stripped, q.instanceApiVersion, q.deviceApiVersion);

		// 3. PII & control-character sanitization in fault descriptions.
		const std::array<std::string_view, 2> sensitive = { "AlicePlayer", "WORKSTATION-99" };
		EXPECT_EQ(
			VulkanDeviceFault::SanitizeFaultText("GPU page fault in shader\n\x07", sensitive),
			std::string("GPU page fault in shader??"));
		EXPECT_EQ(
			VulkanDeviceFault::SanitizeFaultText("C:\\Users\\Alice\\shader.spv", sensitive),
			std::string("(redacted: path)"));
		EXPECT_EQ(
			VulkanDeviceFault::SanitizeFaultText("/home/bob/cache/pipeline.bin", sensitive),
			std::string("(redacted: path)"));
		EXPECT_EQ(
			VulkanDeviceFault::SanitizeFaultText("Host aliceplayer timed out", sensitive),
			std::string("(redacted: host/user)"));
		EXPECT_EQ(
			VulkanDeviceFault::SanitizeFaultText("Device workstation-99 reset", sensitive),
			std::string("(redacted: host/user)"));
		EXPECT_EQ(
			VulkanDeviceFault::SanitizeFaultText("", sensitive),
			std::string("(empty)"));

		// 3. Overflow-safe address range computation.
		{
			const auto r0 = VulkanDeviceFault::ComputeFaultAddressRange(0x12345678ULL, 0u);
			EXPECT_EQ(r0.first, 0x12345678ULL);
			EXPECT_EQ(r0.second, 0x12345678ULL);

			const auto r4k = VulkanDeviceFault::ComputeFaultAddressRange(0x10001234ULL, 0x1000ULL);
			EXPECT_EQ(r4k.first, 0x10001000ULL);
			EXPECT_EQ(r4k.second, 0x10001FFFULL);

			const auto rTop = VulkanDeviceFault::ComputeFaultAddressRange(UINT64_MAX - 8u, 100u);
			EXPECT_EQ(rTop.first, UINT64_MAX - 8u);
			EXPECT_EQ(rTop.second, UINT64_MAX);
		}

		// 4. Bounded multi-line report formatting (with truncation summary + vendorBinaryBytes note).
		std::array<VkDeviceFaultAddressInfoEXT, 2> addrs{};
		addrs[0].addressType = VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT;
		addrs[0].reportedAddress = 0x0000700012345678ULL;
		addrs[0].addressPrecision = 0x1000ULL;
		addrs[1].addressType = VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT;
		addrs[1].reportedAddress = 0x00000000DEAD0020ULL;
		addrs[1].addressPrecision = 64ULL;

		std::array<VkDeviceFaultVendorInfoEXT, 1> vends{};
		std::snprintf(vends[0].description, VK_MAX_DESCRIPTION_SIZE, "MMU fault on C:\\Users\\Alice\\file");
		vends[0].vendorFaultCode = 0x42ULL;
		vends[0].vendorFaultData = 0xBEEFULL;

		const auto lines = VulkanDeviceFault::FormatDeviceFaultSummary(
			"SubmitCommandBuffer::vkQueueSubmit",
			"GPU TDR fault",
			4u,
			addrs,
			3u,
			vends,
			8192ULL,
			sensitive);
		EXPECT_TRUE(lines.size() == 6u);
		EXPECT_TRUE(lines[0].find("SubmitCommandBuffer::vkQueueSubmit") != std::string::npos);
		EXPECT_TRUE(lines[0].find("GPU TDR fault") != std::string::npos);
		EXPECT_TRUE(lines[0].find("vendorBinaryBytes=8192") != std::string::npos);
		EXPECT_TRUE(lines[1].find("invalid_write") != std::string::npos);
		EXPECT_TRUE(lines[1].find("0x0000700012345000..0x0000700012345fff") != std::string::npos);
		EXPECT_TRUE(lines[2].find("instruction_pointer_fault") != std::string::npos);
		EXPECT_TRUE(lines[3].find("2 additional fault address entries omitted") != std::string::npos);
		EXPECT_TRUE(lines[4].find("(redacted: path)") != std::string::npos);
		EXPECT_TRUE(lines[4].find("code=0x42") != std::string::npos);
		EXPECT_TRUE(lines[5].find("2 additional vendor fault entries omitted") != std::string::npos);
	}
}

int main()
{
	TestBug406IntelIrisXePresentWaitAndGplGating();
	TestPipelineCreationCacheControlVulkan12Vs13();
	TestCustomBorderColorAndDepthClipFeatureGating();
	TestNvidiaAndRadvGplPreserved();
	TestSafeFallbackStripAndCoreFeatures();
	TestStagedRecoveryStateMachineAndLayerDisableEnv();
	TestExhaustiveFeatureMatrixVuidInvariants();
	TestGplLtoEnvOverrideAndSafeFallback();
	TestStatelessGplDynamicRenderingAndAllowlistReconciliation();
	TestPreTuringNvidiaPascalGateAndMatrix();
	TestLiveValidationErrorGuards00904_06894_12384();
	TestFormatVulkanDriverVersionAndShaderPipelineMode();
	TestDeviceFaultConfigSanitizationAndFormatting();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanDeviceConfigTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanDeviceConfigTest: ALL PASS\n");
	return 0;
}
