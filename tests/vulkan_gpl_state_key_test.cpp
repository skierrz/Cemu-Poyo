// Unit tests for VK_EXT_graphics_pipeline_library (GPL) 4-part state keys,
// hash sensitivity (zero aliasing), capability gating / CEMU_VK_GPL toggle
// matrix, compatibility fallback guards, and bounded LRU cache eviction +
// shared_ptr lifetime safety.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineLibrary.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_gpl_state_key_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define GPL_CHECK(expr) Check((expr), #expr, __LINE__)

	template <typename KeyT, typename MutateFn>
	void AssertMutationFlipsKey(const KeyT& base, MutateFn mutate, const char* label, int line)
	{
		KeyT copy = base;
		mutate(copy);
		if (copy == base)
		{
			std::fprintf(stderr, "[FAIL] vulkan_gpl_state_key_test.cpp:%d: mutation '%s' did not change equality\n", line, label);
			++g_failures;
		}
		if (copy.HashValue() == base.HashValue())
		{
			std::fprintf(stderr, "[FAIL] vulkan_gpl_state_key_test.cpp:%d: mutation '%s' aliased HashValue\n", line, label);
			++g_failures;
		}
	}

#define GPL_EXPECT_FLIP(base, fn) AssertMutationFlipsKey((base), (fn), #fn, __LINE__)

	VulkanGpl::RenderPassKey MakeBaseRenderPassKey()
	{
		VulkanGpl::RenderPassKey rp{};
		rp.colorFormats[0] = VK_FORMAT_R8G8B8A8_UNORM;
		rp.colorFormats[1] = VK_FORMAT_R16G16B16A16_SFLOAT;
		rp.depthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
		rp.colorAttachmentCount = 8;
		rp.useAttachmentFeedbackLoop = true;
		return rp;
	}

	void TestRenderPassAndLayoutKeys()
	{
		const auto baseRp = MakeBaseRenderPassKey();
		GPL_CHECK(baseRp == MakeBaseRenderPassKey());
		GPL_CHECK(baseRp.HashValue() == MakeBaseRenderPassKey().HashValue());

		for (size_t i = 0; i < 8; ++i)
		{
			GPL_EXPECT_FLIP(baseRp, [i](auto& k) {
				k.colorFormats[i] = (k.colorFormats[i] == VK_FORMAT_B10G11R11_UFLOAT_PACK32)
					? VK_FORMAT_R32_SFLOAT
					: VK_FORMAT_B10G11R11_UFLOAT_PACK32;
			});
		}
		GPL_EXPECT_FLIP(baseRp, [](auto& k) { k.depthFormat = VK_FORMAT_D32_SFLOAT; });
		GPL_EXPECT_FLIP(baseRp, [](auto& k) { k.colorAttachmentCount = 4; });
		GPL_EXPECT_FLIP(baseRp, [](auto& k) { k.useAttachmentFeedbackLoop = false; });

		VulkanGpl::DescriptorSetLayoutKey baseDsl{};
		baseDsl.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT });
		baseDsl.bindings.push_back({ 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT });

		GPL_EXPECT_FLIP(baseDsl, [](auto& k) { k.bindings[0].binding = 2; });
		GPL_EXPECT_FLIP(baseDsl, [](auto& k) { k.bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; });
		GPL_EXPECT_FLIP(baseDsl, [](auto& k) { k.bindings[0].descriptorCount = 2; });
		GPL_EXPECT_FLIP(baseDsl, [](auto& k) { k.bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT; });
		GPL_EXPECT_FLIP(baseDsl, [](auto& k) { k.bindings.pop_back(); });

		VulkanGpl::PipelineLayoutKey basePl{};
		basePl.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
		basePl.setLayoutCount = 3;
		basePl.setLayoutIds = { 10, 0, 30 };

		GPL_EXPECT_FLIP(basePl, [](auto& k) { k.flags = 0; });
		GPL_EXPECT_FLIP(basePl, [](auto& k) { k.setLayoutCount = 2; });
		GPL_EXPECT_FLIP(basePl, [](auto& k) { k.setLayoutIds[0] = 11; });
		GPL_EXPECT_FLIP(basePl, [](auto& k) { k.setLayoutIds[1] = 20; });
		GPL_EXPECT_FLIP(basePl, [](auto& k) { k.setLayoutIds[2] = 31; });
	}

	void TestVertexInputKeyExhaustive()
	{
		VkVertexInputBindingDescription bindings[2] = {
			{ 0, 32, VK_VERTEX_INPUT_RATE_VERTEX },
			{ 1, 16, VK_VERTEX_INPUT_RATE_INSTANCE },
		};
		VkVertexInputAttributeDescription attrs[2] = {
			{ 0, 0, VK_FORMAT_R32G32B32_UINT, 0 },
			{ 1, 1, VK_FORMAT_R8G8B8A8_UINT, 12 },
		};
		VkVertexInputBindingDivisorDescriptionKHR divisors[1] = {
			{ 1, 4 },
		};
		VkPipelineVertexInputDivisorStateCreateInfoKHR divState{};
		divState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR;
		divState.vertexBindingDivisorCount = 1;
		divState.pVertexBindingDivisors = divisors;

		VkPipelineVertexInputStateCreateInfo vi{};
		vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
		vi.vertexBindingDescriptionCount = 2;
		vi.pVertexBindingDescriptions = bindings;
		vi.vertexAttributeDescriptionCount = 2;
		vi.pVertexAttributeDescriptions = attrs;

		VkPipelineInputAssemblyStateCreateInfo ia{};
		ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
		ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		ia.primitiveRestartEnable = VK_TRUE;

		const auto base = VulkanGpl::VertexInputKey::FromVulkan(vi, ia, &divState);
		GPL_CHECK(base == VulkanGpl::VertexInputKey::FromVulkan(vi, ia, &divState));

		GPL_EXPECT_FLIP(base, [](auto& k) { k.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.primitiveRestartEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.bindings[0].binding = 2; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.bindings[0].stride = 36; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.bindings[0].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.bindings.pop_back(); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attributes[0].location = 5; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attributes[0].binding = 1; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attributes[0].format = VK_FORMAT_R16G16B16A16_UINT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attributes[0].offset = 4; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attributes.pop_back(); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.divisors[0].binding = 0; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.divisors[0].divisor = 8; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.divisors.clear(); });
	}

	void TestPreRasterizationKeyExhaustive()
	{
		VkPipelineViewportStateCreateInfo vp{};
		vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		vp.viewportCount = 1;
		vp.scissorCount = 1;

		VkPipelineRasterizationStateCreateInfo rast{};
		rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rast.depthClampEnable = VK_TRUE;
		rast.rasterizerDiscardEnable = VK_FALSE;
		rast.polygonMode = VK_POLYGON_MODE_FILL;
		rast.cullMode = VK_CULL_MODE_BACK_BIT;
		rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
		rast.depthBiasEnable = VK_TRUE;
		rast.depthBiasConstantFactor = 0.0f;
		rast.depthBiasClamp = 0.0f;
		rast.depthBiasSlopeFactor = 0.0f;
		rast.lineWidth = 1.0f;

		VkPipelineRasterizationDepthClipStateCreateInfoEXT depthClip{};
		depthClip.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
		depthClip.depthClipEnable = VK_TRUE;

		const auto base = VulkanGpl::PreRasterizationKey::FromVulkan(
			101, 202, 303, MakeBaseRenderPassKey(), 0, vp, rast, &depthClip, true, true, true);
		GPL_CHECK(base == VulkanGpl::PreRasterizationKey::FromVulkan(
			101, 202, 303, MakeBaseRenderPassKey(), 0, vp, rast, &depthClip, true, true, true));

		// Verify FromVulkan dynamicAttachmentFeedbackLoop sensitivity directly
		{
			const auto withoutFeedback = VulkanGpl::PreRasterizationKey::FromVulkan(
				101, 202, 303, MakeBaseRenderPassKey(), 0, vp, rast, &depthClip, true, false, true);
			GPL_CHECK(withoutFeedback != base);
			GPL_CHECK(withoutFeedback.HashValue() != base.HashValue());
		}

		GPL_EXPECT_FLIP(base, [](auto& k) { k.vertexShaderId = 102; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.geometryShaderId = 0; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.pipelineLayoutId = 304; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.renderPass.colorFormats[0] = VK_FORMAT_B8G8R8A8_UNORM; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.renderPass.depthFormat = VK_FORMAT_UNDEFINED; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.subpass = 1; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.viewportCount = 2; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.scissorCount = 2; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthClampEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.rasterizerDiscardEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.polygonMode = VK_POLYGON_MODE_FILL_RECTANGLE_NV; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.cullMode = VK_CULL_MODE_FRONT_BIT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.frontFace = VK_FRONT_FACE_CLOCKWISE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthBiasEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthBiasConstantFactorBits = VulkanGpl::FloatBits(1.25f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthBiasClampBits = VulkanGpl::FloatBits(0.5f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthBiasSlopeFactorBits = VulkanGpl::FloatBits(2.0f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.lineWidthBits = VulkanGpl::FloatBits(2.0f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.hasDepthClipExt = false; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthClipEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.dynamicDepthBias = false; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.dynamicAttachmentFeedbackLoop = false; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.robustBufferAccess = false; });
	}

	void TestFragmentShaderKeyExhaustive()
	{
		VkPipelineDepthStencilStateCreateInfo ds{};
		ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
		ds.depthTestEnable = VK_TRUE;
		ds.depthWriteEnable = VK_TRUE;
		ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
		ds.depthBoundsTestEnable = VK_FALSE;
		ds.stencilTestEnable = VK_TRUE;
		ds.minDepthBounds = 0.0f;
		ds.maxDepthBounds = 1.0f;
		ds.front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_ZERO, VK_COMPARE_OP_EQUAL, 0xFF, 0xFF, 1 };
		ds.back = { VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_WRAP, VK_COMPARE_OP_NOT_EQUAL, 0x0F, 0xF0, 2 };

		VkPipelineMultisampleStateCreateInfo ms{};
		ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		ms.sampleShadingEnable = VK_FALSE;
		ms.minSampleShading = 0.0f;
		ms.alphaToCoverageEnable = VK_FALSE;
		ms.alphaToOneEnable = VK_FALSE;

		const auto base = VulkanGpl::FragmentShaderKey::FromVulkan(
			505, 606, MakeBaseRenderPassKey(), 0, ds, ms, true, true);
		GPL_CHECK(base == VulkanGpl::FragmentShaderKey::FromVulkan(
			505, 606, MakeBaseRenderPassKey(), 0, ds, ms, true, true));

		// Verify FromVulkan dynamicAttachmentFeedbackLoop sensitivity directly
		{
			const auto withoutFeedback = VulkanGpl::FragmentShaderKey::FromVulkan(
				505, 606, MakeBaseRenderPassKey(), 0, ds, ms, false, true);
			GPL_CHECK(withoutFeedback != base);
			GPL_CHECK(withoutFeedback.HashValue() != base.HashValue());
		}

		GPL_EXPECT_FLIP(base, [](auto& k) { k.pixelShaderId = 506; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.pipelineLayoutId = 607; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.renderPass.depthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.subpass = 1; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthTestEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthWriteEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthCompareOp = VK_COMPARE_OP_GREATER; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.depthBoundsTestEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.stencilTestEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.minDepthBoundsBits = VulkanGpl::FloatBits(0.1f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.maxDepthBoundsBits = VulkanGpl::FloatBits(0.9f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.failOp = VK_STENCIL_OP_ZERO; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.passOp = VK_STENCIL_OP_KEEP; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.depthFailOp = VK_STENCIL_OP_INVERT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.compareOp = VK_COMPARE_OP_ALWAYS; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.compareMask = 0x7F; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.writeMask = 0x7F; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.front.reference = 7; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.failOp = VK_STENCIL_OP_KEEP; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.passOp = VK_STENCIL_OP_ZERO; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.depthFailOp = VK_STENCIL_OP_REPLACE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.compareOp = VK_COMPARE_OP_LESS; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.compareMask = 0xAA; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.writeMask = 0x55; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.back.reference = 9; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.sampleShadingEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.minSampleShadingBits = VulkanGpl::FloatBits(0.5f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.alphaToCoverageEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.alphaToOneEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.dynamicAttachmentFeedbackLoop = false; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.robustBufferAccess = false; });
	}

	void TestFragmentOutputKeyExhaustive()
	{
		std::array<VkPipelineColorBlendAttachmentState, 8> attachments{};
		attachments[0].blendEnable = VK_TRUE;
		attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
		attachments[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		attachments[0].colorBlendOp = VK_BLEND_OP_ADD;
		attachments[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		attachments[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
		attachments[0].alphaBlendOp = VK_BLEND_OP_ADD;
		attachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		attachments[7].colorWriteMask = VK_COLOR_COMPONENT_R_BIT;

		VkPipelineColorBlendStateCreateInfo cb{};
		cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		cb.logicOpEnable = VK_FALSE;
		cb.logicOp = VK_LOGIC_OP_COPY;
		cb.attachmentCount = static_cast<uint32_t>(attachments.size());
		cb.pAttachments = attachments.data();
		cb.blendConstants[0] = 0.0f;
		cb.blendConstants[1] = 0.25f;
		cb.blendConstants[2] = 0.5f;
		cb.blendConstants[3] = 1.0f;

		VkPipelineMultisampleStateCreateInfo ms{};
		ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

		const auto base = VulkanGpl::FragmentOutputKey::FromVulkan(
			MakeBaseRenderPassKey(), 0, cb, ms, true, true);
		GPL_CHECK(base == VulkanGpl::FragmentOutputKey::FromVulkan(
			MakeBaseRenderPassKey(), 0, cb, ms, true, true));

		GPL_EXPECT_FLIP(base, [](auto& k) { k.renderPass.colorFormats[0] = VK_FORMAT_R8G8B8A8_SRGB; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.renderPass.useAttachmentFeedbackLoop = false; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.subpass = 1; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.logicOpEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.logicOp = VK_LOGIC_OP_OR; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachmentCount = 4; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].blendEnable = VK_FALSE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].dstColorBlendFactor = VK_BLEND_FACTOR_DST_ALPHA; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].colorBlendOp = VK_BLEND_OP_SUBTRACT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].alphaBlendOp = VK_BLEND_OP_MAX; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.attachments[7].colorWriteMask = VK_COLOR_COMPONENT_G_BIT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.blendConstantsBits[0] = VulkanGpl::FloatBits(0.1f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.blendConstantsBits[1] = VulkanGpl::FloatBits(0.3f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.blendConstantsBits[2] = VulkanGpl::FloatBits(0.6f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.blendConstantsBits[3] = VulkanGpl::FloatBits(0.9f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.rasterizationSamples = VK_SAMPLE_COUNT_2_BIT; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.sampleShadingEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.minSampleShadingBits = VulkanGpl::FloatBits(0.75f); });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.alphaToCoverageEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.alphaToOneEnable = VK_TRUE; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.dynamicBlendConstants = false; });
		GPL_EXPECT_FLIP(base, [](auto& k) { k.dynamicAttachmentFeedbackLoop = false; });
	}

	void TestCapabilityAndEnvToggleMatrix()
	{
		// Env parser checks
		GPL_CHECK(VulkanGpl::ParseEnvToggle(nullptr) == VulkanGpl::EnvToggle::Auto);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("") == VulkanGpl::EnvToggle::Auto);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("  auto  ") == VulkanGpl::EnvToggle::Auto);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("AUTO") == VulkanGpl::EnvToggle::Auto);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("1") == VulkanGpl::EnvToggle::ForceOn);
		GPL_CHECK(VulkanGpl::ParseEnvToggle(" true ") == VulkanGpl::EnvToggle::ForceOn);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("ON") == VulkanGpl::EnvToggle::ForceOn);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("yes") == VulkanGpl::EnvToggle::ForceOn);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("0") == VulkanGpl::EnvToggle::ForceOff);
		GPL_CHECK(VulkanGpl::ParseEnvToggle(" false ") == VulkanGpl::EnvToggle::ForceOff);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("OFF") == VulkanGpl::EnvToggle::ForceOff);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("No") == VulkanGpl::EnvToggle::ForceOff);
		GPL_CHECK(VulkanGpl::ParseEnvToggle("unexpected_value") == VulkanGpl::EnvToggle::Auto);

		// Default (auto) requires extensions + feature + fastLinking + allowlisted driver (NVIDIA or Mesa RADV)
		{
			const auto c = VulkanGpl::EvaluateCapability(true, true, true, true, nullptr, VK_DRIVER_ID_NVIDIA_PROPRIETARY);
			GPL_CHECK(c.enabled);
			GPL_CHECK(c.fastLinking);
			GPL_CHECK(c.independentInterpolationDecoration);
			GPL_CHECK(c.driverAllowed);
			GPL_CHECK(c.envToggle == VulkanGpl::EnvToggle::Auto);
		}
		{
			const auto c = VulkanGpl::EvaluateCapability(true, true, true, true, nullptr, VK_DRIVER_ID_MESA_RADV);
			GPL_CHECK(c.enabled);
			GPL_CHECK(c.driverAllowed);
			GPL_CHECK(c.envToggle == VulkanGpl::EnvToggle::Auto);
		}
		// Mesa RADV broken pipeline window [25.3.0, 26.0.4] (< 26.0.5) must be blocked under auto,
		// while versions outside the window (< 25.3.0 or >= 26.0.5) remain allowed.
		GPL_CHECK(!VulkanGpl::IsBrokenMesaRadvVersion(0u));
		GPL_CHECK(!VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(24, 3, 9)));
		GPL_CHECK(!VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(25, 2, 9)));
		GPL_CHECK(VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(25, 3, 0)));
		GPL_CHECK(VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(25, 3, 5)));
		GPL_CHECK(VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(26, 0, 0)));
		GPL_CHECK(VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(26, 0, 4)));
		GPL_CHECK(!VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(26, 0, 5)));
		GPL_CHECK(!VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(26, 1, 0)));
		GPL_CHECK(!VulkanGpl::IsBrokenMesaRadvVersion(VK_MAKE_VERSION(27, 0, 0)));

		for (const uint32_t brokenRadvVer : {
			VK_MAKE_VERSION(25, 3, 0),
			VK_MAKE_VERSION(26, 0, 0),
			VK_MAKE_VERSION(26, 0, 4) })
		{
			const auto autoCap = VulkanGpl::EvaluateCapability(
				true, true, true, true, nullptr, VK_DRIVER_ID_MESA_RADV, nullptr, brokenRadvVer, false);
			GPL_CHECK(!autoCap.enabled);
			GPL_CHECK(!autoCap.driverAllowed);
			GPL_CHECK(!autoCap.ltoEnabled);

			// Explicit CEMU_VK_GPL=1 override remains preserved for testing.
			const auto forceCap = VulkanGpl::EvaluateCapability(
				true, true, true, true, "1", VK_DRIVER_ID_MESA_RADV, nullptr, brokenRadvVer, false);
			GPL_CHECK(forceCap.enabled);
			GPL_CHECK(!forceCap.driverAllowed);
			GPL_CHECK(forceCap.ltoEnabled);
		}
		for (const uint32_t goodRadvVer : {
			VK_MAKE_VERSION(25, 2, 9),
			VK_MAKE_VERSION(26, 0, 5),
			VK_MAKE_VERSION(26, 1, 0) })
		{
			const auto autoCap = VulkanGpl::EvaluateCapability(
				true, true, true, true, nullptr, VK_DRIVER_ID_MESA_RADV, nullptr, goodRadvVer, false);
			GPL_CHECK(autoCap.enabled);
			GPL_CHECK(autoCap.driverAllowed);
			GPL_CHECK(autoCap.ltoEnabled);
		}

		// Windows-under-Wine (wine_get_version detected) must be excluded under CEMU_VK_GPL=auto
		// regardless of underlying driver ID/version, while CEMU_VK_GPL=1 override still works.
		for (const VkDriverId wineDriver : { VK_DRIVER_ID_MESA_RADV, VK_DRIVER_ID_NVIDIA_PROPRIETARY })
		{
			const uint32_t safeVer = VK_MAKE_VERSION(26, 0, 5);
			const auto wineAuto = VulkanGpl::EvaluateCapability(
				true, true, true, true, nullptr, wineDriver, nullptr, safeVer, /*runningUnderWine=*/true);
			GPL_CHECK(!wineAuto.enabled);
			GPL_CHECK(!wineAuto.driverAllowed);
			GPL_CHECK(!wineAuto.ltoEnabled);

			const auto wineForceOn = VulkanGpl::EvaluateCapability(
				true, true, true, true, "1", wineDriver, nullptr, safeVer, /*runningUnderWine=*/true);
			GPL_CHECK(wineForceOn.enabled);
			GPL_CHECK(!wineForceOn.driverAllowed);
			GPL_CHECK(wineForceOn.ltoEnabled);

			const auto wineForceOff = VulkanGpl::EvaluateCapability(
				true, true, true, true, "0", wineDriver, nullptr, safeVer, /*runningUnderWine=*/true);
			GPL_CHECK(!wineForceOff.enabled);
		}
		{
			const auto c = VulkanGpl::EvaluateCapability(true, true, true, false, "1", VK_DRIVER_ID_NVIDIA_PROPRIETARY);
			GPL_CHECK(c.enabled);
			GPL_CHECK(c.fastLinking);
			GPL_CHECK(!c.independentInterpolationDecoration);
			GPL_CHECK(c.driverAllowed);
			GPL_CHECK(c.envToggle == VulkanGpl::EnvToggle::ForceOn);
		}

		// AMD proprietary Windows (VK_ERROR_DEVICE_LOST on fast-linked sparse layouts),
		// AMD open-source AMDVLK, Intel proprietary Windows, and unknown drivers are
		// disabled by default under auto, while CEMU_VK_GPL=1 allows explicit opt-in testing.
		for (const VkDriverId blockedDriver : {
			VK_DRIVER_ID_AMD_PROPRIETARY,
			VK_DRIVER_ID_AMD_OPEN_SOURCE,
			VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
			static_cast<VkDriverId>(0) })
		{
			const auto autoCap = VulkanGpl::EvaluateCapability(true, true, true, true, nullptr, blockedDriver);
			GPL_CHECK(!autoCap.enabled);
			GPL_CHECK(autoCap.fastLinking);
			GPL_CHECK(!autoCap.driverAllowed);
			GPL_CHECK(autoCap.envToggle == VulkanGpl::EnvToggle::Auto);

			const auto forceOnCap = VulkanGpl::EvaluateCapability(true, true, true, true, "1", blockedDriver);
			GPL_CHECK(forceOnCap.enabled);
			GPL_CHECK(!forceOnCap.driverAllowed);
			GPL_CHECK(forceOnCap.envToggle == VulkanGpl::EnvToggle::ForceOn);

			const auto forceOffCap = VulkanGpl::EvaluateCapability(true, true, true, true, "0", blockedDriver);
			GPL_CHECK(!forceOffCap.enabled);
			GPL_CHECK(forceOffCap.envToggle == VulkanGpl::EnvToggle::ForceOff);
		}

		// CEMU_VK_GPL=0 always forces legacy monolithic path even on allowlisted GPU
		{
			const auto c = VulkanGpl::EvaluateCapability(true, true, true, true, "0", VK_DRIVER_ID_NVIDIA_PROPRIETARY);
			GPL_CHECK(!c.enabled);
			GPL_CHECK(c.fastLinking);
			GPL_CHECK(c.independentInterpolationDecoration);
			GPL_CHECK(c.driverAllowed);
			GPL_CHECK(c.envToggle == VulkanGpl::EnvToggle::ForceOff);
		}

		// Missing fastLinking disables GPL under both auto and "1"
		GPL_CHECK(!VulkanGpl::EvaluateCapability(true, true, false, true, nullptr, VK_DRIVER_ID_NVIDIA_PROPRIETARY).enabled);
		GPL_CHECK(!VulkanGpl::EvaluateCapability(true, true, false, true, "1", VK_DRIVER_ID_NVIDIA_PROPRIETARY).enabled);
		GPL_CHECK(!VulkanGpl::EvaluateCapability(true, true, false, true, "0", VK_DRIVER_ID_NVIDIA_PROPRIETARY).enabled);

		// Missing extension or feature always disables GPL
		GPL_CHECK(!VulkanGpl::EvaluateCapability(false, true, true, true, "1", VK_DRIVER_ID_NVIDIA_PROPRIETARY).enabled);
		GPL_CHECK(!VulkanGpl::EvaluateCapability(true, false, true, true, "1", VK_DRIVER_ID_NVIDIA_PROPRIETARY).enabled);
		GPL_CHECK(!VulkanGpl::EvaluateCapability(false, false, false, false, nullptr, VK_DRIVER_ID_NVIDIA_PROPRIETARY).enabled);
	}

	void TestPipelineEligibilityGuards()
	{
		VulkanGpl::PipelineEligibilityInput base{};
		base.gplEnabled = true;
		base.independentInterpolationDecoration = true;
		base.hasVertexShader = true;
		base.hasPixelShader = true;

		GPL_CHECK(VulkanGpl::IsPipelineEligible(base));
		GPL_CHECK(VulkanGpl::ExpectedLibraryCount(base) == 4u);

		// Rasterizer discard (e.g. StreamOut pass) links 2 libraries: VI + PreRast
		{
			auto discard = base;
			discard.rasterizerDiscardEnable = true;
			discard.hasPixelShader = false;
			GPL_CHECK(VulkanGpl::IsPipelineEligible(discard));
			GPL_CHECK(VulkanGpl::ExpectedLibraryCount(discard) == 2u);
		}

		// GPL disabled -> fallback
		{
			auto disabled = base;
			disabled.gplEnabled = false;
			GPL_CHECK(VulkanGpl::CheckPipelineEligibility(disabled) == VulkanGpl::IneligibilityReason::GplDisabled);
			GPL_CHECK(VulkanGpl::ExpectedLibraryCount(disabled) == 0u);
		}

		// Missing VS -> fallback
		{
			auto noVs = base;
			noVs.hasVertexShader = false;
			GPL_CHECK(VulkanGpl::CheckPipelineEligibility(noVs) == VulkanGpl::IneligibilityReason::MissingVertexShader);
		}

		// Rect emulation GS -> fallback
		{
			auto rectGs = base;
			rectGs.hasRectEmulationGS = true;
			GPL_CHECK(VulkanGpl::CheckPipelineEligibility(rectGs) == VulkanGpl::IneligibilityReason::RectEmulationGeometryShader);
		}

		// Geometry shader requires independentInterpolationDecoration
		{
			auto gsNoIndep = base;
			gsNoIndep.hasGeometryShader = true;
			gsNoIndep.independentInterpolationDecoration = false;
			GPL_CHECK(VulkanGpl::CheckPipelineEligibility(gsNoIndep) ==
				VulkanGpl::IneligibilityReason::GeometryShaderNeedsIndependentInterpolation);

			auto gsWithIndep = gsNoIndep;
			gsWithIndep.independentInterpolationDecoration = true;
			GPL_CHECK(VulkanGpl::IsPipelineEligible(gsWithIndep));
			GPL_CHECK(VulkanGpl::ExpectedLibraryCount(gsWithIndep) == 4u);
		}

		// Depth-only without PS and without rasterizerDiscard -> fallback
		{
			auto depthOnlyNoPs = base;
			depthOnlyNoPs.hasPixelShader = false;
			depthOnlyNoPs.rasterizerDiscardEnable = false;
			GPL_CHECK(VulkanGpl::CheckPipelineEligibility(depthOnlyNoPs) ==
				VulkanGpl::IneligibilityReason::MissingPixelShaderWithoutRasterizerDiscard);
		}
	}

	struct LifetimeToken
	{
		uint64_t id = 0;
		int* destroyedCounter = nullptr;

		LifetimeToken(uint64_t i, int* counter) : id(i), destroyedCounter(counter) {}
		~LifetimeToken()
		{
			if (destroyedCounter)
				++(*destroyedCounter);
		}
	};

	struct IntKey
	{
		uint64_t value = 0;
		bool operator==(const IntKey& rhs) const noexcept = default;
		struct Hash
		{
			size_t operator()(const IntKey& k) const noexcept { return static_cast<size_t>(k.value * 0x9e3779b97f4a7c15ULL); }
		};
	};

	void TestBoundedLruEvictionAndLifetimeSafety()
	{
		int destroyed = 0;
		VulkanGpl::BoundedLruCache<IntKey, std::shared_ptr<LifetimeToken>> cache(4);
		GPL_CHECK(cache.Capacity() == 4);

		// Insert 4 items: 1, 2, 3, 4 (LRU order: 4, 3, 2, 1)
		std::shared_ptr<LifetimeToken> pinnedItem1;
		for (uint64_t i = 1; i <= 4; ++i)
		{
			auto tok = std::make_shared<LifetimeToken>(i, &destroyed);
			if (i == 1)
				pinnedItem1 = tok;
			auto res = cache.GetOrInsert({ i }, std::move(tok));
			GPL_CHECK(res.inserted);
			GPL_CHECK(res.evicted.empty());
		}
		GPL_CHECK(cache.Size() == 4);
		GPL_CHECK(destroyed == 0);

		// Promote item 1 to MRU via Find -> LRU order becomes: 1, 4, 3, 2
		auto found1 = cache.Find({ 1 });
		GPL_CHECK(found1.has_value() && (*found1)->id == 1);
		found1.reset();

		// Insert item 5 -> must evict item 2 (not item 1!)
		{
			auto res = cache.GetOrInsert({ 5 }, std::make_shared<LifetimeToken>(5, &destroyed));
			GPL_CHECK(res.inserted);
			GPL_CHECK(res.evicted.size() == 1);
			GPL_CHECK(res.evicted[0]->id == 2);
			GPL_CHECK(destroyed == 0); // still alive inside res.evicted until released outside lock
		}
		GPL_CHECK(destroyed == 1); // item 2 destroyed once res.evicted went out of scope
		GPL_CHECK(cache.Size() == 4);
		GPL_CHECK(cache.EvictionCount() == 1);
		GPL_CHECK(cache.Find({ 1 }).has_value());
		GPL_CHECK(!cache.Find({ 2 }).has_value());

		// Duplicate insert on existing key returns existing stored handle without evicting
		{
			auto dupCandidate = std::make_shared<LifetimeToken>(999, &destroyed);
			auto res = cache.GetOrInsert({ 1 }, dupCandidate);
			GPL_CHECK(!res.inserted);
			GPL_CHECK(res.stored->id == 1);
			GPL_CHECK(res.evicted.empty());
		}
		GPL_CHECK(destroyed == 2); // duplicate candidate destroyed cleanly

		// Evict item 1 while pinnedItem1 is still held (simulating in-flight LTO job)
		for (uint64_t i = 6; i <= 12; ++i)
		{
			auto res = cache.GetOrInsert({ i }, std::make_shared<LifetimeToken>(i, &destroyed));
			GPL_CHECK(res.inserted);
			GPL_CHECK(cache.Size() <= 4);
		}
		GPL_CHECK(!cache.Find({ 1 }).has_value());
		// Item 1 was evicted from the cache, but MUST remain alive while pinned!
		const int destroyedWhilePinned = destroyed;
		GPL_CHECK(pinnedItem1.use_count() == 1);
		pinnedItem1.reset();
		GPL_CHECK(destroyed == destroyedWhilePinned + 1);

		// Clear drains all remaining 4 entries cleanly with zero leaks
		{
			auto drained = cache.Clear();
			GPL_CHECK(drained.size() == 4);
			GPL_CHECK(cache.Size() == 0);
		}
		// Total allocated: 1..12 + 1 duplicate = 13 tokens; all 13 must be destroyed now.
		GPL_CHECK(destroyed == 13);

		// Capacity 0 clamps safely to 1
		VulkanGpl::BoundedLruCache<IntKey, int> minCap(0);
		GPL_CHECK(minCap.Capacity() == 1);
		minCap.GetOrInsert({ 1 }, 10);
		minCap.GetOrInsert({ 2 }, 20);
		GPL_CHECK(minCap.Size() == 1);
		GPL_CHECK(minCap.EvictionCount() == 1);
	}

	void TestRasterizerDiscardLayoutParity()
	{
		using Slot = VulkanGpl::PreRastDslSlotKind;

		// Reference m_pipelineLayout slot plan produced by InitDescriptorSetLayouts
		auto expectedLinkedLayout = [](bool hasPixelDsl, bool hasGeometryDsl) -> VulkanGpl::PreRastLayoutPlan {
			VulkanGpl::PreRastLayoutPlan expected{};
			expected.slots[0] = Slot::Vertex;
			expected.setLayoutCount = 1;
			if (hasPixelDsl)
			{
				expected.slots[1] = Slot::Pixel;
				expected.setLayoutCount = 2;
			}
			else if (hasGeometryDsl)
			{
				expected.slots[1] = Slot::EmptyPlaceholder;
				expected.setLayoutCount = 2;
			}
			if (hasGeometryDsl)
			{
				expected.slots[2] = Slot::Geometry;
				expected.setLayoutCount = 3;
			}
			return expected;
		};

		// P0-1 Case A1: rasterizerDiscard && hasPixelDsl && !hasGeometryDsl
		// StreamOut pass while _activePixelShader is still bound: setLayoutCount=2, [VS, PS].
		{
			const auto plan = VulkanGpl::PlanPreRastPipelineLayout(true, true, false);
			GPL_CHECK(plan.setLayoutCount == 2u);
			GPL_CHECK(plan.slots[0] == Slot::Vertex);
			GPL_CHECK(plan.slots[1] == Slot::Pixel);
			GPL_CHECK(plan.slots[2] == Slot::NullHandle);
			GPL_CHECK(plan == expectedLinkedLayout(true, false));
		}

		// P0-1 Case A2: rasterizerDiscard && hasPixelDsl && hasGeometryDsl
		// StreamOut with GS while _activePixelShader is still bound: setLayoutCount=3, [VS, PS, GS].
		{
			const auto plan = VulkanGpl::PlanPreRastPipelineLayout(true, true, true);
			GPL_CHECK(plan.setLayoutCount == 3u);
			GPL_CHECK(plan.slots[0] == Slot::Vertex);
			GPL_CHECK(plan.slots[1] == Slot::Pixel);
			GPL_CHECK(plan.slots[2] == Slot::Geometry);
			GPL_CHECK(plan == expectedLinkedLayout(true, true));
		}

		// P0-1 Case B: rasterizerDiscard && !hasPixelDsl && hasGeometryDsl
		// StreamOut with GS and no PS: set 1 MUST be a non-null EmptyPlaceholder (NOT NullHandle).
		{
			const auto plan = VulkanGpl::PlanPreRastPipelineLayout(true, false, true);
			GPL_CHECK(plan.setLayoutCount == 3u);
			GPL_CHECK(plan.slots[0] == Slot::Vertex);
			GPL_CHECK(plan.slots[1] == Slot::EmptyPlaceholder);
			GPL_CHECK(plan.slots[1] != Slot::NullHandle);
			GPL_CHECK(plan.slots[2] == Slot::Geometry);
			GPL_CHECK(plan == expectedLinkedLayout(false, true));
		}

		// 2-library rasterizerDiscard with VS only
		{
			const auto plan = VulkanGpl::PlanPreRastPipelineLayout(true, false, false);
			GPL_CHECK(plan.setLayoutCount == 1u);
			GPL_CHECK(plan.slots[0] == Slot::Vertex);
			GPL_CHECK(plan.slots[1] == Slot::NullHandle);
			GPL_CHECK(plan.slots[2] == Slot::NullHandle);
			GPL_CHECK(plan == expectedLinkedLayout(false, false));
		}

		// Normal 4-library VS+PS: PreRast=[VS] union FragShader=[NULL, PS] == [VS, PS]
		{
			const auto plan = VulkanGpl::PlanPreRastPipelineLayout(false, true, false);
			GPL_CHECK(plan.setLayoutCount == 1u);
			GPL_CHECK(plan.slots[0] == Slot::Vertex);
			GPL_CHECK(plan.slots[1] == Slot::NullHandle);

			VulkanGpl::PreRastLayoutPlan merged = plan;
			merged.slots[1] = Slot::Pixel;
			merged.setLayoutCount = std::max<uint32_t>(merged.setLayoutCount, 2u);
			GPL_CHECK(merged == expectedLinkedLayout(true, false));
		}

		// Normal 4-library VS+GS+PS: PreRast=[VS, NULL, GS] union FragShader=[NULL, PS] == [VS, PS, GS]
		{
			const auto plan = VulkanGpl::PlanPreRastPipelineLayout(false, true, true);
			GPL_CHECK(plan.setLayoutCount == 3u);
			GPL_CHECK(plan.slots[0] == Slot::Vertex);
			GPL_CHECK(plan.slots[1] == Slot::NullHandle);
			GPL_CHECK(plan.slots[2] == Slot::Geometry);

			VulkanGpl::PreRastLayoutPlan merged = plan;
			merged.slots[1] = Slot::Pixel;
			GPL_CHECK(merged == expectedLinkedLayout(true, true));
		}

		// PipelineLayoutKey must separate VK_NULL_HANDLE (id=0), non-null empty DSL (id>0), and PS DSL
		{
			VulkanGpl::PipelineLayoutKey nullSlot1{};
			nullSlot1.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
			nullSlot1.setLayoutCount = 3;
			nullSlot1.setLayoutIds = { 10, 0, 30 };

			VulkanGpl::PipelineLayoutKey emptySlot1 = nullSlot1;
			emptySlot1.setLayoutIds[1] = 20; // non-null empty DescriptorSetLayoutKey{} handle id

			VulkanGpl::PipelineLayoutKey psSlot1 = nullSlot1;
			psSlot1.setLayoutIds[1] = 25;

			GPL_CHECK(nullSlot1 != emptySlot1);
			GPL_CHECK(nullSlot1.HashValue() != emptySlot1.HashValue());
			GPL_CHECK(emptySlot1 != psSlot1);
			GPL_CHECK(emptySlot1.HashValue() != psSlot1.HashValue());
		}
	}

	void TestDynamicAttachmentFeedbackLoopParity()
	{
		auto assertUnique = [](const VulkanGpl::DynamicStateList& list) {
			std::unordered_set<uint32_t> seen;
			for (uint32_t i = 0; i < list.count; ++i)
				GPL_CHECK(seen.insert(static_cast<uint32_t>(list.states[i])).second);
		};

		// Enabled: PreRast, FragShader, AND FragOutput must ALL include
		// VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT (VUID 08877 & Vulkan-Docs #2504).
		for (bool depthBias : { false, true })
		{
			const auto preRast = VulkanGpl::BuildPreRastDynamicStates(depthBias, true);
			assertUnique(preRast);
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_VIEWPORT));
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_SCISSOR));
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_DEPTH_BIAS) == depthBias);
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT));
			GPL_CHECK(preRast.count == (depthBias ? 4u : 3u));
		}
		{
			const auto fragShader = VulkanGpl::BuildFragShaderDynamicStates(true);
			assertUnique(fragShader);
			GPL_CHECK(fragShader.count == 1u);
			GPL_CHECK(fragShader.Contains(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT));
		}
		for (bool blendConstants : { false, true })
		{
			const auto fragOutput = VulkanGpl::BuildFragOutputDynamicStates(blendConstants, true);
			assertUnique(fragOutput);
			GPL_CHECK(fragOutput.Contains(VK_DYNAMIC_STATE_BLEND_CONSTANTS) == blendConstants);
			GPL_CHECK(fragOutput.Contains(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT));
			GPL_CHECK(fragOutput.count == (blendConstants ? 2u : 1u));
		}

		// Disabled: NONE of the 3 subsets may include VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT.
		for (bool depthBias : { false, true })
		{
			const auto preRast = VulkanGpl::BuildPreRastDynamicStates(depthBias, false);
			assertUnique(preRast);
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_VIEWPORT));
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_SCISSOR));
			GPL_CHECK(preRast.Contains(VK_DYNAMIC_STATE_DEPTH_BIAS) == depthBias);
			GPL_CHECK(!preRast.Contains(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT));
			GPL_CHECK(preRast.count == (depthBias ? 3u : 2u));
		}
		{
			const auto fragShader = VulkanGpl::BuildFragShaderDynamicStates(false);
			GPL_CHECK(fragShader.count == 0u);
			GPL_CHECK(!fragShader.Contains(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT));
		}
		for (bool blendConstants : { false, true })
		{
			const auto fragOutput = VulkanGpl::BuildFragOutputDynamicStates(blendConstants, false);
			assertUnique(fragOutput);
			GPL_CHECK(fragOutput.Contains(VK_DYNAMIC_STATE_BLEND_CONSTANTS) == blendConstants);
			GPL_CHECK(!fragOutput.Contains(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT));
			GPL_CHECK(fragOutput.count == (blendConstants ? 1u : 0u));
		}
	}

	void TestActiveCallBarrierShutdownDrain()
	{
		// Slow in-flight call exceeding slowWarnInterval must NEVER be abandoned early
		// by BeginShutdownAndWait() (eliminates Race B timeout UAF).
		{
			auto barrier = std::make_shared<VulkanGpl::ActiveCallBarrier>();
			std::atomic<bool> entered{ false };
			std::atomic<bool> releaseWorker{ false };
			std::atomic<bool> finishedWork{ false };
			std::atomic<uint32_t> slowCallbacks{ 0 };

			std::thread worker([barrier, &entered, &releaseWorker, &finishedWork]() {
				VulkanGpl::ActiveCallBarrier::Guard guard(barrier.get());
				GPL_CHECK(guard.IsActive());
				entered.store(true, std::memory_order_release);
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
				while (!releaseWorker.load(std::memory_order_acquire) &&
				       std::chrono::steady_clock::now() < deadline)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				finishedWork.store(true, std::memory_order_release);
			});

			while (!entered.load(std::memory_order_acquire))
				std::this_thread::yield();

			const bool first = barrier->BeginShutdownAndWait(
				std::chrono::milliseconds(20),
				[&slowCallbacks, &releaseWorker](uint32_t remaining) {
					GPL_CHECK(remaining >= 1u);
					slowCallbacks.fetch_add(1, std::memory_order_relaxed);
					releaseWorker.store(true, std::memory_order_release);
				});

			// Must have waited until worker completed and released its Guard.
			GPL_CHECK(first);
			GPL_CHECK(finishedWork.load(std::memory_order_acquire));
			GPL_CHECK(barrier->ActiveCount() == 0u);
			GPL_CHECK(barrier->IsShuttingDown());
			GPL_CHECK(slowCallbacks.load(std::memory_order_relaxed) == 1u);

			// Subsequent Guard attempts must be rejected cleanly.
			{
				VulkanGpl::ActiveCallBarrier::Guard afterShutdown(barrier.get());
				GPL_CHECK(!afterShutdown.IsActive());
				GPL_CHECK(barrier->ActiveCount() == 0u);
			}

			// Second shutdown call is idempotent and returns false.
			GPL_CHECK(!barrier->BeginShutdownAndWait(std::chrono::milliseconds(20), [](uint32_t) {}));
			worker.join();
		}

		// Concurrent shared_ptr Acquire + Guard + Shutdown race stress (eliminates Race A TOCTOU).
		for (int iter = 0; iter < 40; ++iter)
		{
			std::mutex slotMutex;
			auto slot = std::make_shared<VulkanGpl::ActiveCallBarrier>();
			std::atomic<bool> start{ false };
			std::atomic<bool> deviceDestroyed{ false };

			auto acquire = [&]() -> std::shared_ptr<VulkanGpl::ActiveCallBarrier> {
				std::lock_guard lock(slotMutex);
				return slot;
			};

			std::vector<std::thread> workers;
			workers.reserve(4);
			for (int t = 0; t < 4; ++t)
			{
				workers.emplace_back([&]() {
					while (!start.load(std::memory_order_acquire))
						std::this_thread::yield();
					for (int k = 0; k < 25; ++k)
					{
						auto ref = acquire();
						if (!ref)
							break;
						VulkanGpl::ActiveCallBarrier::Guard guard(ref.get());
						if (!guard.IsActive())
							break;
						// While guard is active, device teardown must NOT have proceeded.
						GPL_CHECK(!deviceDestroyed.load(std::memory_order_acquire));
						if ((k & 7) == 0)
							std::this_thread::yield();
					}
				});
			}

			start.store(true, std::memory_order_release);
			std::this_thread::yield();

			std::shared_ptr<VulkanGpl::ActiveCallBarrier> closing;
			{
				std::lock_guard lock(slotMutex);
				closing = std::move(slot);
			}
			closing->BeginShutdownAndWait(std::chrono::milliseconds(50), [](uint32_t) {});
			GPL_CHECK(closing->ActiveCount() == 0u);
			deviceDestroyed.store(true, std::memory_order_release);

			for (auto& w : workers)
				w.join();
		}
	}

	void TestGplFastLinkAndMonolithicCacheAccounting()
	{
		constexpr VkPipelineCreationFeedbackFlagsEXT kValid = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT;
		constexpr VkPipelineCreationFeedbackFlagsEXT kAppHit =
			VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT |
			VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT;

		// Sub-library compile classification:
		// 1. In-memory LRU hit never compiles.
		GPL_CHECK(!VulkanGpl::ClassifySubLibraryCompiledShader(true, false, true, 0));
		GPL_CHECK(!VulkanGpl::ClassifySubLibraryCompiledShader(true, false, false, 0));

		// 2. Cache-control probe (FAIL_ON_PIPELINE_COMPILE_REQUIRED) succeeding means zero shader compile,
		// even when Mesa RADV serves the binary from its internal disk cache (appCacheHit == 0).
		GPL_CHECK(!VulkanGpl::ClassifySubLibraryCompiledShader(false, true, true, 0));
		GPL_CHECK(!VulkanGpl::ClassifySubLibraryCompiledShader(false, true, true, kValid));
		GPL_CHECK(!VulkanGpl::ClassifySubLibraryCompiledShader(false, true, false, 0));

		// 3. Forced creation: app cache hit -> no compile; miss or missing feedback -> compiled.
		GPL_CHECK(!VulkanGpl::ClassifySubLibraryCompiledShader(false, false, true, kAppHit));
		GPL_CHECK(VulkanGpl::ClassifySubLibraryCompiledShader(false, false, true, kValid));
		GPL_CHECK(VulkanGpl::ClassifySubLibraryCompiledShader(false, false, true, 0));
		GPL_CHECK(VulkanGpl::ClassifySubLibraryCompiledShader(false, false, false, kAppHit));

		// GPL fast-link accounting:
		// 1. Zero-compile fast-link (Mesa RADV new 4-part state combo where PreRast + Frag libs
		//    are already cached) must register as a cache hit, NOT a sync compile stall or overlay flash.
		{
			const auto acc = VulkanGpl::ClassifyGplFastLinkOutcome(false, false, false, 0, 0, 310);
			GPL_CHECK(acc.isCacheHit);
			GPL_CHECK(!acc.countInCompileOverlay);
			GPL_CHECK(acc.syncOverlayDurationNs == 0);
		}
		// 2. Rasterizer-discard 2-part fast-link ignores FragShader flag when PreRast is cached.
		{
			const auto acc = VulkanGpl::ClassifyGplFastLinkOutcome(false, true, true, 0, 9'000'000, 200);
			GPL_CHECK(acc.isCacheHit);
			GPL_CHECK(!acc.countInCompileOverlay);
			GPL_CHECK(acc.syncOverlayDurationNs == 0);
		}
		// 3. Genuine PreRast compile must still record as a miss with real compile duration.
		{
			const auto acc = VulkanGpl::ClassifyGplFastLinkOutcome(true, false, false, 9'600'000, 0, 10'000);
			GPL_CHECK(!acc.isCacheHit);
			GPL_CHECK(acc.countInCompileOverlay);
			GPL_CHECK(acc.syncOverlayDurationNs == 9'600'000);
		}
		// 4. Genuine FragShader compile must still record as a miss with real compile duration.
		{
			const auto acc = VulkanGpl::ClassifyGplFastLinkOutcome(false, false, true, 0, 6'400'000, 7'000);
			GPL_CHECK(!acc.isCacheHit);
			GPL_CHECK(acc.countInCompileOverlay);
			GPL_CHECK(acc.syncOverlayDurationNs == 6'400'000);
		}
		// 5. Both PreRast and FragShader compiled: sums driver durations.
		{
			const auto acc = VulkanGpl::ClassifyGplFastLinkOutcome(true, false, true, 4'000'000, 7'500'000, 12'000);
			GPL_CHECK(!acc.isCacheHit);
			GPL_CHECK(acc.countInCompileOverlay);
			GPL_CHECK(acc.syncOverlayDurationNs == 11'500'000);
		}
		// 6. Missing driver duration falls back to wall-clock microseconds * 1000.
		{
			const auto acc = VulkanGpl::ClassifyGplFastLinkOutcome(true, false, false, 0, 0, 14'300);
			GPL_CHECK(!acc.isCacheHit);
			GPL_CHECK(acc.countInCompileOverlay);
			GPL_CHECK(acc.syncOverlayDurationNs == 14'300'000);
		}

		// Monolithic cache classification:
		// 1. Async probe (!forceCompile) returning VK_SUCCESS under FAIL_ON_PIPELINE_COMPILE_REQUIRED
		//    is always a cache hit even if Mesa RADV satisfied it from internal disk cache (appCacheHit == 0).
		GPL_CHECK(VulkanGpl::ClassifyMonolithicPipelineCacheHit(false, true, kValid));
		GPL_CHECK(VulkanGpl::ClassifyMonolithicPipelineCacheHit(false, true, 0));
		GPL_CHECK(VulkanGpl::ClassifyMonolithicPipelineCacheHit(false, false, 0));
		// 2. Forced compile (forceCompile == true): hit only on valid + APPLICATION_PIPELINE_CACHE_HIT_BIT.
		GPL_CHECK(VulkanGpl::ClassifyMonolithicPipelineCacheHit(true, true, kAppHit));
		GPL_CHECK(!VulkanGpl::ClassifyMonolithicPipelineCacheHit(true, true, kValid));
		GPL_CHECK(!VulkanGpl::ClassifyMonolithicPipelineCacheHit(true, true, 0));
		GPL_CHECK(!VulkanGpl::ClassifyMonolithicPipelineCacheHit(true, false, kAppHit));
	}

	void TestGplLtoToggleAndLinkValidation()
	{
		// CEMU_VK_GPL_LTO toggle matrix: default auto enables LTO whenever GPL is enabled,
		// explicit 0/false/off/no isolates fast-link-only mode without disabling GPL,
		// and LTO is always off whenever GPL itself is disabled.
		const auto capAuto = VulkanGpl::EvaluateCapability(
			true, true, true, true, "auto", VK_DRIVER_ID_NVIDIA_PROPRIETARY, nullptr);
		GPL_CHECK(capAuto.enabled);
		GPL_CHECK(capAuto.ltoEnabled);
		GPL_CHECK(capAuto.ltoEnvToggle == VulkanGpl::EnvToggle::Auto);

		const auto capLtoOff = VulkanGpl::EvaluateCapability(
			true, true, true, true, "auto", VK_DRIVER_ID_NVIDIA_PROPRIETARY, "0");
		GPL_CHECK(capLtoOff.enabled);
		GPL_CHECK(!capLtoOff.ltoEnabled);
		GPL_CHECK(capLtoOff.ltoEnvToggle == VulkanGpl::EnvToggle::ForceOff);

		for (const char* offVal : { "0", "false", "FALSE", "off", "no", " 0 " })
		{
			GPL_CHECK(!VulkanGpl::EvaluateLtoEnabled(true, offVal));
		}
		for (const char* onVal : { static_cast<const char*>(nullptr), "", "auto", "1", "true", "on", "yes", "unknown" })
		{
			GPL_CHECK(VulkanGpl::EvaluateLtoEnabled(true, onVal));
		}
		// Never enable LTO when GPL is disabled even if CEMU_VK_GPL_LTO=1.
		const auto capGplOff = VulkanGpl::EvaluateCapability(
			true, true, true, true, "0", VK_DRIVER_ID_NVIDIA_PROPRIETARY, "1");
		GPL_CHECK(!capGplOff.enabled);
		GPL_CHECK(!capGplOff.ltoEnabled);
		GPL_CHECK(!VulkanGpl::EvaluateLtoEnabled(false, "1"));

		// LinkLibraries input validation (VUID-VkGraphicsPipelineCreateInfo-layout-06602 / 06603):
		// Rejects VK_NULL_HANDLE layout or renderPass, 0 or >4 libraries, or any null library handle.
		const VkPipelineLayout validLayout = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(0x1000));
		const VkRenderPass validRp = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(0x2000));
		GPL_CHECK(VulkanGpl::ValidateLinkLibrariesInputs(2, true, validLayout, validRp));
		GPL_CHECK(VulkanGpl::ValidateLinkLibrariesInputs(4, true, validLayout, validRp));
		GPL_CHECK(!VulkanGpl::ValidateLinkLibrariesInputs(0, true, validLayout, validRp));
		GPL_CHECK(!VulkanGpl::ValidateLinkLibrariesInputs(5, true, validLayout, validRp));
		GPL_CHECK(!VulkanGpl::ValidateLinkLibrariesInputs(4, false, validLayout, validRp));
		GPL_CHECK(!VulkanGpl::ValidateLinkLibrariesInputs(4, true, VK_NULL_HANDLE, validRp));
		GPL_CHECK(!VulkanGpl::ValidateLinkLibrariesInputs(4, true, validLayout, VK_NULL_HANDLE));

		// Completed LTO pipeline disposition (mid-LTO orphaning guard):
		const VkPipeline validPipe = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(0x3000));
		GPL_CHECK(VulkanGpl::ClassifyCompletedLtoPipeline(VK_SUCCESS, validPipe, false) ==
			VulkanGpl::CompletedLtoAction::Submit);
		GPL_CHECK(VulkanGpl::ClassifyCompletedLtoPipeline(VK_SUCCESS, validPipe, true) ==
			VulkanGpl::CompletedLtoAction::DestroyImmediately);
		GPL_CHECK(VulkanGpl::ClassifyCompletedLtoPipeline(VK_SUCCESS, VK_NULL_HANDLE, false) ==
			VulkanGpl::CompletedLtoAction::None);
		GPL_CHECK(VulkanGpl::ClassifyCompletedLtoPipeline(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_NULL_HANDLE, false) ==
			VulkanGpl::CompletedLtoAction::None);
		GPL_CHECK(VulkanGpl::ClassifyCompletedLtoPipeline(VK_ERROR_OUT_OF_DEVICE_MEMORY, validPipe, false) ==
			VulkanGpl::CompletedLtoAction::DestroyImmediately);
		GPL_CHECK(VulkanGpl::ClassifyCompletedLtoPipeline(VK_ERROR_OUT_OF_DEVICE_MEMORY, validPipe, true) ==
			VulkanGpl::CompletedLtoAction::DestroyImmediately);
	}
} // namespace

int main()
{
	TestRenderPassAndLayoutKeys();
	TestVertexInputKeyExhaustive();
	TestPreRasterizationKeyExhaustive();
	TestFragmentShaderKeyExhaustive();
	TestFragmentOutputKeyExhaustive();
	TestCapabilityAndEnvToggleMatrix();
	TestPipelineEligibilityGuards();
	TestBoundedLruEvictionAndLifetimeSafety();
	TestRasterizerDiscardLayoutParity();
	TestDynamicAttachmentFeedbackLoopParity();
	TestActiveCallBarrierShutdownDrain();
	TestGplFastLinkAndMonolithicCacheAccounting();
	TestGplLtoToggleAndLinkValidation();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanGplStateKeyTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanGplStateKeyTest PASSED\n");
	return 0;
}
