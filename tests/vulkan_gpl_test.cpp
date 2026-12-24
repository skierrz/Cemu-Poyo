#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanGplCache.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace
{
	int g_failures = 0;

	void Expect(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
			++g_failures;
		}
	}

#define EXPECT_TRUE(x) Expect((x), #x, __LINE__)
#define EXPECT_EQ(a, b) Expect(((a) == (b)), #a " == " #b, __LINE__)
#define EXPECT_NE(a, b) Expect(((a) != (b)), #a " != " #b, __LINE__)

	// -------------------------------------------------------------------------
	// Mock Vulkan dispatch with strict GPL VUID & handle lifetime verification
	// -------------------------------------------------------------------------
	struct MockVkState
	{
		std::mutex mutex;
		uint64_t nextHandle = 0x1000;
		std::unordered_set<uint64_t> livePipelines;
		std::unordered_set<uint64_t> liveRenderPasses;
		std::unordered_set<uint64_t> liveDsls;
		std::unordered_set<uint64_t> livePipelineLayouts;

		uint64_t vertexInputCreates = 0;
		uint64_t preRastCreates = 0;
		uint64_t fragShaderCreates = 0;
		uint64_t fragOutputCreates = 0;
		uint64_t linkCreates = 0;
		uint64_t probeCalls = 0;
		uint64_t robustnessSeen = 0;
		uint64_t feedbackLoopDynSeen = 0;

		bool driverCacheHasLibraries = false;
		bool forceLinkFailure = false;
		bool validationFailed = false;
		std::string validationError;

		void FailValidation(const std::string& msg)
		{
			if (!validationFailed)
			{
				validationFailed = true;
				validationError = msg;
			}
		}

		template<typename HandleT>
		HandleT AllocHandle(std::unordered_set<uint64_t>& set)
		{
			const uint64_t id = ++nextHandle;
			set.insert(id);
			return reinterpret_cast<HandleT>(id);
		}

		template<typename HandleT>
		void FreeHandle(std::unordered_set<uint64_t>& set, HandleT handle, const char* kind)
		{
			const uint64_t id = reinterpret_cast<uint64_t>(handle);
			if (set.erase(id) != 1)
				FailValidation(std::string("Double-free or unknown ") + kind);
		}
	};

	MockVkState* g_mockVk = nullptr;

	template<typename StructT>
	const StructT* FindPNext(const void* head, VkStructureType sType)
	{
		const auto* cur = static_cast<const VkBaseInStructure*>(head);
		while (cur)
		{
			if (cur->sType == sType)
				return reinterpret_cast<const StructT*>(cur);
			cur = cur->pNext;
		}
		return nullptr;
	}

	VKAPI_ATTR VkResult VKAPI_CALL MockCreateGraphicsPipelines(
		VkDevice,
		VkPipelineCache,
		uint32_t createInfoCount,
		const VkGraphicsPipelineCreateInfo* pCreateInfos,
		const VkAllocationCallbacks*,
		VkPipeline* pPipelines)
	{
		std::lock_guard lock(g_mockVk->mutex);
		if (createInfoCount != 1 || !pCreateInfos || !pPipelines)
		{
			g_mockVk->FailValidation("Expected single pipeline create info");
			return VK_ERROR_UNKNOWN;
		}
		const auto& ci = pCreateInfos[0];
		const auto* libInfo = FindPNext<VkGraphicsPipelineLibraryCreateInfoEXT>(
			ci.pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
		const auto* linkInfo = FindPNext<VkPipelineLibraryCreateInfoKHR>(
			ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
		const auto* robustInfo = FindPNext<VkPipelineRobustnessCreateInfoEXT>(
			ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT);

		if (robustInfo)
			++g_mockVk->robustnessSeen;

		if (ci.pDynamicState)
		{
			for (uint32_t i = 0; i < ci.pDynamicState->dynamicStateCount; ++i)
			{
				if (ci.pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT)
				{
					++g_mockVk->feedbackLoopDynSeen;
					if (libInfo && libInfo->flags != VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)
						g_mockVk->FailValidation("VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT must only be specified on FragmentOutput library");
				}
			}
		}

		if (libInfo)
		{
			if ((ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) == 0)
				g_mockVk->FailValidation("Library create info missing VK_PIPELINE_CREATE_LIBRARY_BIT_KHR");
			if ((ci.flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT) != 0)
			{
				++g_mockVk->probeCalls;
				if (!g_mockVk->driverCacheHasLibraries)
					return VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT;
			}

			switch (libInfo->flags)
			{
			case VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT:
				if (ci.stageCount != 0 || ci.pVertexInputState == nullptr || ci.pInputAssemblyState == nullptr)
					g_mockVk->FailValidation("Invalid VertexInput library create info");
				++g_mockVk->vertexInputCreates;
				break;
			case VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT:
				if (ci.stageCount == 0 || ci.pStages == nullptr || ci.pRasterizationState == nullptr ||
				    ci.layout == VK_NULL_HANDLE || ci.renderPass == VK_NULL_HANDLE)
					g_mockVk->FailValidation("Invalid PreRasterization library create info");
				++g_mockVk->preRastCreates;
				break;
			case VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT:
				if (ci.stageCount != 1 || ci.pStages == nullptr || ci.pDepthStencilState == nullptr ||
				    ci.pMultisampleState == nullptr || ci.layout == VK_NULL_HANDLE || ci.renderPass == VK_NULL_HANDLE)
					g_mockVk->FailValidation("Invalid FragmentShader library create info");
				++g_mockVk->fragShaderCreates;
				break;
			case VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT:
				if (ci.stageCount != 0 || ci.pColorBlendState == nullptr || ci.pMultisampleState == nullptr ||
				    ci.renderPass == VK_NULL_HANDLE)
					g_mockVk->FailValidation("Invalid FragmentOutput library create info");
				++g_mockVk->fragOutputCreates;
				break;
			default:
				g_mockVk->FailValidation("Unexpected GPL library flag combination");
				break;
			}
			pPipelines[0] = g_mockVk->AllocHandle<VkPipeline>(g_mockVk->livePipelines);
			return VK_SUCCESS;
		}

		if (linkInfo)
		{
			if (g_mockVk->forceLinkFailure)
				return VK_ERROR_OUT_OF_HOST_MEMORY;
			if (ci.flags != 0 || ci.stageCount != 0 || ci.pStages != nullptr)
				g_mockVk->FailValidation("Fast-link create info must have flags=0 and stageCount=0");
			if (linkInfo->libraryCount != 4 || linkInfo->pLibraries == nullptr)
				g_mockVk->FailValidation("Expected 4 libraries on fast-link");
			for (uint32_t i = 0; i < linkInfo->libraryCount; ++i)
			{
				const uint64_t libId = reinterpret_cast<uint64_t>(linkInfo->pLibraries[i]);
				if (g_mockVk->livePipelines.find(libId) == g_mockVk->livePipelines.end())
					g_mockVk->FailValidation("Link referenced a destroyed or invalid library handle");
			}
			if (ci.layout == VK_NULL_HANDLE || ci.renderPass == VK_NULL_HANDLE)
				g_mockVk->FailValidation("Link requires valid layout and renderPass");
			++g_mockVk->linkCreates;
			pPipelines[0] = g_mockVk->AllocHandle<VkPipeline>(g_mockVk->livePipelines);
			return VK_SUCCESS;
		}

		g_mockVk->FailValidation("MockCreateGraphicsPipelines called with neither library nor link info");
		return VK_ERROR_UNKNOWN;
	}

	VKAPI_ATTR void VKAPI_CALL MockDestroyPipeline(VkDevice, VkPipeline pipeline, const VkAllocationCallbacks*)
	{
		std::lock_guard lock(g_mockVk->mutex);
		g_mockVk->FreeHandle(g_mockVk->livePipelines, pipeline, "VkPipeline");
	}

	VKAPI_ATTR VkResult VKAPI_CALL MockCreateRenderPass(VkDevice, const VkRenderPassCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkRenderPass* pRenderPass)
	{
		std::lock_guard lock(g_mockVk->mutex);
		if (!pCreateInfo || pCreateInfo->subpassCount != 1)
			g_mockVk->FailValidation("Invalid canonical render pass create info");
		*pRenderPass = g_mockVk->AllocHandle<VkRenderPass>(g_mockVk->liveRenderPasses);
		return VK_SUCCESS;
	}

	VKAPI_ATTR void VKAPI_CALL MockDestroyRenderPass(VkDevice, VkRenderPass renderPass, const VkAllocationCallbacks*)
	{
		std::lock_guard lock(g_mockVk->mutex);
		g_mockVk->FreeHandle(g_mockVk->liveRenderPasses, renderPass, "VkRenderPass");
	}

	VKAPI_ATTR VkResult VKAPI_CALL MockCreateDescriptorSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* pSetLayout)
	{
		std::lock_guard lock(g_mockVk->mutex);
		*pSetLayout = g_mockVk->AllocHandle<VkDescriptorSetLayout>(g_mockVk->liveDsls);
		return VK_SUCCESS;
	}

	VKAPI_ATTR void VKAPI_CALL MockDestroyDescriptorSetLayout(VkDevice, VkDescriptorSetLayout dsl, const VkAllocationCallbacks*)
	{
		std::lock_guard lock(g_mockVk->mutex);
		g_mockVk->FreeHandle(g_mockVk->liveDsls, dsl, "VkDescriptorSetLayout");
	}

	VKAPI_ATTR VkResult VKAPI_CALL MockCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkPipelineLayout* pPipelineLayout)
	{
		std::lock_guard lock(g_mockVk->mutex);
		if (!pCreateInfo || (pCreateInfo->flags & VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT) == 0)
			g_mockVk->FailValidation("Library pipeline layout missing VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT");
		*pPipelineLayout = g_mockVk->AllocHandle<VkPipelineLayout>(g_mockVk->livePipelineLayouts);
		return VK_SUCCESS;
	}

	VKAPI_ATTR void VKAPI_CALL MockDestroyPipelineLayout(VkDevice, VkPipelineLayout layout, const VkAllocationCallbacks*)
	{
		std::lock_guard lock(g_mockVk->mutex);
		g_mockVk->FreeHandle(g_mockVk->livePipelineLayouts, layout, "VkPipelineLayout");
	}

	GplVkDispatch MakeMockDispatch()
	{
		GplVkDispatch d{};
		d.createGraphicsPipelines = &MockCreateGraphicsPipelines;
		d.destroyPipeline = &MockDestroyPipeline;
		d.createRenderPass = &MockCreateRenderPass;
		d.destroyRenderPass = &MockDestroyRenderPass;
		d.createDescriptorSetLayout = &MockCreateDescriptorSetLayout;
		d.destroyDescriptorSetLayout = &MockDestroyDescriptorSetLayout;
		d.createPipelineLayout = &MockCreatePipelineLayout;
		d.destroyPipelineLayout = &MockDestroyPipelineLayout;
		return d;
	}

	GplCompileRequest MakeBaseMockRequest(uint64_t vsId, uint64_t psId, uint32_t viVariant, uint32_t blendVariant)
	{
		GplCompileRequest req{};
		req.vertexShaderModule = reinterpret_cast<VkShaderModule>(0xA000 + vsId);
		req.pixelShaderModule = reinterpret_cast<VkShaderModule>(0xB000 + psId);
		req.finalPipelineLayout = reinterpret_cast<VkPipelineLayout>(0xC001);
		req.finalRenderPass = reinterpret_cast<VkRenderPass>(0xD001);
		req.allowShaderLibraryCompile = true;
		req.usePipelineCacheControl = true;
		req.usePipelineRobustnessExt = true;

		GplRenderPassCompatKey rpKey{};
		rpKey.colorFormats[0] = VK_FORMAT_R8G8B8A8_UNORM;
		rpKey.depthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
		rpKey.colorAttachmentCount = 8;
		rpKey.useAttachmentFeedbackLoop = false;

		req.vertexInputKey.bindings.push_back({ 0, 16u + viVariant * 8u, VK_VERTEX_INPUT_RATE_VERTEX });
		req.vertexInputKey.attributes.push_back({ 0, 0, VK_FORMAT_R32G32B32A32_UINT, 0 });
		req.vertexInputKey.topology = (viVariant % 2 == 0) ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		req.vertexInputKey.primitiveRestartEnable = (viVariant % 2 != 0) ? VK_TRUE : VK_FALSE;

		req.preRastKey.vsBaseHash = 0x11110000ull + vsId;
		req.preRastKey.vsAuxHash = 0x22220000ull + vsId;
		req.preRastKey.vsModuleId = reinterpret_cast<uint64_t>(req.vertexShaderModule);
		req.preRastKey.vsLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT });
		req.preRastKey.cullMode = VK_CULL_MODE_BACK_BIT;
		req.preRastKey.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
		req.preRastKey.renderPassKey = rpKey;

		req.fragShaderKey.psBaseHash = 0x33330000ull + psId;
		req.fragShaderKey.psAuxHash = 0x44440000ull + psId;
		req.fragShaderKey.psModuleId = reinterpret_cast<uint64_t>(req.pixelShaderModule);
		req.fragShaderKey.psLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT });
		req.fragShaderKey.depthTestEnable = VK_TRUE;
		req.fragShaderKey.depthWriteEnable = VK_TRUE;
		req.fragShaderKey.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
		req.fragShaderKey.renderPassKey = rpKey;

		req.fragOutputKey.attachmentCount = 8;
		req.fragOutputKey.attachments[0].colorWriteMask = 0xFu;
		req.fragOutputKey.attachments[0].blendEnable = (blendVariant != 0) ? VK_TRUE : VK_FALSE;
		if (blendVariant != 0)
		{
			req.fragOutputKey.attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
			req.fragOutputKey.attachments[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			req.fragOutputKey.attachments[0].colorBlendOp = VK_BLEND_OP_ADD;
			req.fragOutputKey.attachments[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			req.fragOutputKey.attachments[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			req.fragOutputKey.attachments[0].alphaBlendOp = VK_BLEND_OP_ADD;
		}
		req.fragOutputKey.renderPassKey = rpKey;

		return req;
	}

	// -------------------------------------------------------------------------
	// Suite 1: Capability gating & fallback matrix
	// -------------------------------------------------------------------------
	void TestCapabilityMatrix()
	{
		GplDeviceCapabilities full{};
		full.hasPipelineLibraryExtension = true;
		full.hasGraphicsPipelineLibraryExtension = true;
		full.featureGraphicsPipelineLibrary = true;
		full.fastLinking = true;
		full.independentInterpolation = true;
		full.tracingToolActive = false;
		full.enabledByEnv = true;
		full.disabledByEnv = false;
		EXPECT_TRUE(full.ShouldEnable());

		auto checkDisabled = [&](auto mutator) {
			GplDeviceCapabilities c = full;
			mutator(c);
			EXPECT_TRUE(!c.ShouldEnable());
		};

		checkDisabled([](auto& c) { c.hasPipelineLibraryExtension = false; });
		checkDisabled([](auto& c) { c.hasGraphicsPipelineLibraryExtension = false; });
		checkDisabled([](auto& c) { c.featureGraphicsPipelineLibrary = false; });
		checkDisabled([](auto& c) { c.fastLinking = false; });
		checkDisabled([](auto& c) { c.independentInterpolation = false; });
		checkDisabled([](auto& c) { c.tracingToolActive = true; });
		checkDisabled([](auto& c) { c.enabledByEnv = false; }); // Default opt-in OFF unless CEMU_ENABLE_VK_GPL=1
		checkDisabled([](auto& c) { c.disabledByEnv = true; }); // CEMU_DISABLE_VK_GPL=1 overrides opt-in

		// Pipeline state eligibility: reject rasterizerDiscard, VK_POLYGON_MODE_FILL_RECTANGLE_NV
		// (Smash 4 RECTS post-process/KO bloom passes), and logic-op draws cleanly to monolithic.
		EXPECT_TRUE(IsGplPipelineStateEligible(VK_FALSE, VK_POLYGON_MODE_FILL, VK_FALSE));
		EXPECT_TRUE(IsGplPipelineStateEligible(VK_FALSE, VK_POLYGON_MODE_LINE, VK_FALSE));
		EXPECT_TRUE(!IsGplPipelineStateEligible(VK_TRUE, VK_POLYGON_MODE_FILL, VK_FALSE));
		EXPECT_TRUE(!IsGplPipelineStateEligible(VK_FALSE, VK_POLYGON_MODE_FILL_RECTANGLE_NV, VK_FALSE));
		EXPECT_TRUE(!IsGplPipelineStateEligible(VK_FALSE, VK_POLYGON_MODE_FILL, VK_TRUE));

		std::printf("[PASS] Suite 1: GPL capability gating, opt-in default OFF & pipeline state eligibility\n");
	}

	// -------------------------------------------------------------------------
	// Suite 2: Key differentiation & canonicalization
	// -------------------------------------------------------------------------
	void TestKeysAndCanonicalization()
	{
		// CanonicalizeFragmentShaderKey ignores depthCompareOp when depthTest disabled
		// and ignores front/back stencil ops when stencilTest disabled.
		GplFragmentShaderKey f1{};
		f1.psBaseHash = 0xAA;
		f1.depthTestEnable = VK_FALSE;
		f1.depthCompareOp = VK_COMPARE_OP_GREATER;
		f1.stencilTestEnable = VK_FALSE;
		f1.front.reference = 0x55;
		f1.back.writeMask = 0xFF;

		GplFragmentShaderKey f2 = f1;
		f2.depthCompareOp = VK_COMPARE_OP_LESS;
		f2.front.reference = 0x11;
		f2.back.writeMask = 0x01;
		EXPECT_TRUE(!(f1 == f2));
		CanonicalizeFragmentShaderKey(f1);
		CanonicalizeFragmentShaderKey(f2);
		EXPECT_TRUE(f1 == f2);
		EXPECT_EQ(GplFragmentShaderKeyHash{}(f1), GplFragmentShaderKeyHash{}(f2));

		// When stencil IS enabled, front/back differences must be preserved.
		f1.stencilTestEnable = VK_TRUE;
		f1.front.reference = 0x42;
		f2 = f1;
		f2.front.reference = 0x43;
		CanonicalizeFragmentShaderKey(f1);
		CanonicalizeFragmentShaderKey(f2);
		EXPECT_TRUE(!(f1 == f2));

		// CanonicalizeFragmentOutputKey ignores blend factors when blendEnable == FALSE,
		// but preserves colorWriteMask!
		GplFragmentOutputKey o1{};
		o1.attachmentCount = 8;
		o1.logicOpEnable = VK_FALSE;
		o1.logicOp = VK_LOGIC_OP_OR;
		o1.attachments[0].blendEnable = VK_FALSE;
		o1.attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
		o1.attachments[0].colorWriteMask = 0xFu;

		GplFragmentOutputKey o2 = o1;
		o2.logicOp = VK_LOGIC_OP_SET;
		o2.attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
		CanonicalizeFragmentOutputKey(o1);
		CanonicalizeFragmentOutputKey(o2);
		EXPECT_TRUE(o1 == o2);
		EXPECT_EQ(GplFragmentOutputKeyHash{}(o1), GplFragmentOutputKeyHash{}(o2));

		// Different colorWriteMask must remain distinct even when blendEnable == FALSE.
		o2.attachments[0].colorWriteMask = 0x7u;
		CanonicalizeFragmentOutputKey(o2);
		EXPECT_TRUE(!(o1 == o2));

		// Rect emulation GS 128-bit hash
		const char* gsA = "void main(){ /* rect A */ }";
		const char* gsB = "void main(){ /* rect B */ }";
		uint64_t aLo = 0, aHi = 0, a2Lo = 0, a2Hi = 0, bLo = 0, bHi = 0;
		ComputeRectEmulationGsHash128(gsA, std::strlen(gsA), aLo, aHi);
		ComputeRectEmulationGsHash128(gsA, std::strlen(gsA), a2Lo, a2Hi);
		ComputeRectEmulationGsHash128(gsB, std::strlen(gsB), bLo, bHi);
		EXPECT_EQ(aLo, a2Lo);
		EXPECT_EQ(aHi, a2Hi);
		EXPECT_TRUE(aLo != bLo || aHi != bHi);

		std::printf("[PASS] Suite 2: GPL key differentiation & canonicalization\n");
	}

	// -------------------------------------------------------------------------
	// Suite 3: Combinatorial reuse, non-blocking async probe, feedback loop & robustness
	// -------------------------------------------------------------------------
	void TestMockCombinatorialReuseAndAsyncProbe()
	{
		MockVkState mock{};
		g_mockVk = &mock;
		VulkanGplCache cache(
			reinterpret_cast<VkDevice>(0x1),
			reinterpret_cast<VkPipelineCache>(0x2),
			nullptr,
			MakeMockDispatch());

		std::vector<VkPipeline> linkedPipelines;
		// 2 VI x 3 PreRast (including 1 with GS) x 3 FragShader x 2 FragOutput = 36 pipelines from 10 libraries!
		for (uint32_t vi = 0; vi < 2; ++vi)
		{
			for (uint64_t vs = 0; vs < 3; ++vs)
			{
				for (uint64_t ps = 0; ps < 3; ++ps)
				{
					for (uint32_t bl = 0; bl < 2; ++bl)
					{
						auto req = MakeBaseMockRequest(vs, ps, vi, bl);
						if (vs == 2)
						{
							req.geometryShaderModule = reinterpret_cast<VkShaderModule>(0xE001);
							req.preRastKey.hasGeometryShader = true;
							req.preRastKey.gsBaseHash = 0x55550001ull;
							req.preRastKey.gsModuleId = reinterpret_cast<uint64_t>(req.geometryShaderModule);
							req.preRastKey.hasGsLayout = true;
							req.preRastKey.gsLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_GEOMETRY_BIT });
						}
						if (ps == 2)
						{
							req.preRastKey.robustBufferAccess = true;
							req.fragShaderKey.robustBufferAccess = true;
						}
						auto res = cache.CompileAndLink(req);
						EXPECT_TRUE(res.status == GplLinkStatus::LinkedFast || res.status == GplLinkStatus::LinkedAfterCompile);
						EXPECT_NE(res.pipeline, VK_NULL_HANDLE);
						linkedPipelines.push_back(res.pipeline);
					}
				}
			}
		}

		EXPECT_TRUE(!mock.validationFailed);
		if (mock.validationFailed)
			std::fprintf(stderr, "Mock validation error: %s\n", mock.validationError.c_str());
		EXPECT_EQ(mock.vertexInputCreates, 2ull);
		EXPECT_EQ(mock.preRastCreates, 6ull); // 3 VS x 2 robustness modes (ps==2 flips preRastKey.robustBufferAccess)
		EXPECT_EQ(mock.fragShaderCreates, 3ull);
		EXPECT_EQ(mock.fragOutputCreates, 2ull);
		EXPECT_EQ(mock.linkCreates, 36ull);
		EXPECT_TRUE(mock.robustnessSeen > 0);

		// Async non-blocking probe on an UNSEEN combination of ALREADY-WARM shader libraries
		// with a BRAND-NEW fixed-function VertexInput (vi=99) & FragmentOutput (bl=99):
		// Must fast-link immediately (LinkedFast) with ZERO draw skips!
		{
			auto req = MakeBaseMockRequest(0, 1, 99, 1);
			req.fragOutputKey.usesBlendConstants = true;
			req.allowShaderLibraryCompile = false;
			auto res = cache.CompileAndLink(req);
			EXPECT_TRUE(res.status == GplLinkStatus::LinkedFast);
			EXPECT_TRUE(res.preRastCacheHit);
			EXPECT_TRUE(res.fragShaderCacheHit);
			EXPECT_TRUE(!res.vertexInputCacheHit);
			EXPECT_TRUE(!res.fragOutputCacheHit);
			EXPECT_NE(res.pipeline, VK_NULL_HANDLE);
			linkedPipelines.push_back(res.pipeline);
		}

		// Async non-blocking probe on a COLD shader library (vs=99) when driver cache misses:
		// Must return CompileRequired WITHOUT creating fixed-function libraries!
		{
			const uint64_t viBefore = mock.vertexInputCreates;
			const uint64_t foBefore = mock.fragOutputCreates;
			auto req = MakeBaseMockRequest(99, 1, 123, 0);
			req.allowShaderLibraryCompile = false;
			mock.driverCacheHasLibraries = false;
			auto res = cache.CompileAndLink(req);
			EXPECT_TRUE(res.status == GplLinkStatus::CompileRequired);
			EXPECT_EQ(res.pipeline, VK_NULL_HANDLE);
			EXPECT_EQ(mock.vertexInputCreates, viBefore);
			EXPECT_EQ(mock.fragOutputCreates, foBefore);
			EXPECT_TRUE(mock.probeCalls > 0);
		}

		// Async non-blocking probe when driver VkPipelineCache HAS the cold library:
		// Probe hits driver cache -> returns LinkedFast immediately!
		{
			auto req = MakeBaseMockRequest(99, 1, 0, 0);
			req.allowShaderLibraryCompile = false;
			mock.driverCacheHasLibraries = true;
			auto res = cache.CompileAndLink(req);
			EXPECT_TRUE(res.status == GplLinkStatus::LinkedFast);
			EXPECT_NE(res.pipeline, VK_NULL_HANDLE);
			linkedPipelines.push_back(res.pipeline);
			mock.driverCacheHasLibraries = false;
		}

		// Attachment feedback loop dynamic state propagation test:
		// VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT must ONLY be set on FragmentOutput
		// (never duplicated across PreRast / FragShader, avoiding VUID-06617).
		{
			auto req = MakeBaseMockRequest(10, 10, 0, 0);
			req.preRastKey.useAttachmentFeedbackLoop = true;
			req.preRastKey.renderPassKey.useAttachmentFeedbackLoop = true;
			req.fragShaderKey.useAttachmentFeedbackLoop = true;
			req.fragShaderKey.renderPassKey.useAttachmentFeedbackLoop = true;
			req.fragOutputKey.useAttachmentFeedbackLoop = true;
			req.fragOutputKey.renderPassKey.useAttachmentFeedbackLoop = true;
			const uint64_t fbBefore = mock.feedbackLoopDynSeen;
			auto res = cache.CompileAndLink(req);
			EXPECT_TRUE(res.status == GplLinkStatus::LinkedAfterCompile);
			EXPECT_EQ(mock.feedbackLoopDynSeen - fbBefore, 1ull); // Strictly FragmentOutput only!
			linkedPipelines.push_back(res.pipeline);
		}

		// Driver link failure cleanly falls back to monolithic
		{
			mock.forceLinkFailure = true;
			auto req = MakeBaseMockRequest(0, 0, 0, 0);
			auto res = cache.CompileAndLink(req);
			EXPECT_TRUE(res.status == GplLinkStatus::FallbackMonolithic);
			EXPECT_EQ(res.pipeline, VK_NULL_HANDLE);
			mock.forceLinkFailure = false;
		}

		// Cleanup all returned executable pipelines + shutdown cache -> ZERO leaked handles!
		for (VkPipeline p : linkedPipelines)
			MockDestroyPipeline(reinterpret_cast<VkDevice>(0x1), p, nullptr);
		cache.Shutdown();

		EXPECT_TRUE(!mock.validationFailed);
		EXPECT_EQ(mock.livePipelines.size(), 0u);
		EXPECT_EQ(mock.liveRenderPasses.size(), 0u);
		EXPECT_EQ(mock.liveDsls.size(), 0u);
		EXPECT_EQ(mock.livePipelineLayouts.size(), 0u);
		g_mockVk = nullptr;

		std::printf("[PASS] Suite 3: Combinatorial GPL reuse, async probe, feedback loop & zero-leak cleanup\n");
	}

	// -------------------------------------------------------------------------
	// Suite 4: Bounded LRU eviction & 8-thread concurrent stress
	// -------------------------------------------------------------------------
	void TestBoundedEvictionAndConcurrency()
	{
		MockVkState mock{};
		g_mockVk = &mock;
		GplCacheLimits smallLimits{};
		smallLimits.maxVertexInputLibraries = 8;
		smallLimits.maxPreRasterizationLibraries = 8;
		smallLimits.maxFragmentShaderLibraries = 8;
		smallLimits.maxFragmentOutputLibraries = 8;

		VulkanGplCache cache(
			reinterpret_cast<VkDevice>(0x1),
			reinterpret_cast<VkPipelineCache>(0x2),
			nullptr,
			MakeMockDispatch(),
			smallLimits);

		std::mutex outMutex;
		std::vector<VkPipeline> created;
		std::vector<std::thread> threads;
		constexpr int kThreads = 8;
		constexpr int kItersPerThread = 40;

		for (int t = 0; t < kThreads; ++t)
		{
			threads.emplace_back([&, t]() {
				for (int i = 0; i < kItersPerThread; ++i)
				{
					const uint64_t vs = static_cast<uint64_t>((t * 5 + i) % 18);
					const uint64_t ps = static_cast<uint64_t>((t * 3 + i) % 18);
					const uint32_t vi = static_cast<uint32_t>((t + i) % 12);
					const uint32_t bl = static_cast<uint32_t>((t * 2 + i) % 12);
					auto req = MakeBaseMockRequest(vs, ps, vi, bl);
					req.fragOutputKey.attachments[0].colorWriteMask = static_cast<VkColorComponentFlags>((bl & 0xFu) | 1u);
					auto res = cache.CompileAndLink(req);
					EXPECT_TRUE(res.status == GplLinkStatus::LinkedFast || res.status == GplLinkStatus::LinkedAfterCompile);
					if (res.pipeline != VK_NULL_HANDLE)
					{
						std::lock_guard lk(outMutex);
						created.push_back(res.pipeline);
					}
				}
			});
		}
		for (auto& th : threads)
			th.join();

		const GplCacheStats stats = cache.GetStats();
		EXPECT_TRUE(stats.evictions > 0);
		EXPECT_TRUE(stats.vertexInputCount <= smallLimits.maxVertexInputLibraries);
		EXPECT_TRUE(stats.preRasterizationCount <= smallLimits.maxPreRasterizationLibraries);
		EXPECT_TRUE(stats.fragmentShaderCount <= smallLimits.maxFragmentShaderLibraries);
		EXPECT_TRUE(stats.fragmentOutputCount <= smallLimits.maxFragmentOutputLibraries);
		EXPECT_TRUE(!mock.validationFailed);
		if (mock.validationFailed)
			std::fprintf(stderr, "Concurrency mock validation error: %s\n", mock.validationError.c_str());

		for (VkPipeline p : created)
			MockDestroyPipeline(reinterpret_cast<VkDevice>(0x1), p, nullptr);
		cache.Shutdown();

		EXPECT_EQ(mock.livePipelines.size(), 0u);
		EXPECT_EQ(mock.liveRenderPasses.size(), 0u);
		EXPECT_EQ(mock.liveDsls.size(), 0u);
		EXPECT_EQ(mock.livePipelineLayouts.size(), 0u);
		g_mockVk = nullptr;

		std::printf("[PASS] Suite 4: Bounded LRU eviction (%llu evictions) & 8-thread concurrency stress\n",
			static_cast<unsigned long long>(stats.evictions));
	}

	// -------------------------------------------------------------------------
	// Suite 5: VulkanShaderObs lock-free counters (pipelinesGplFastLinked + existing)
	// -------------------------------------------------------------------------
	void TestVulkanShaderObsCounters()
	{
		VulkanRenderer_ResetMatchStats();
		const VulkanShaderObsStats beforeSession = VulkanRenderer_GetSessionStats();

		VulkanShaderObs::RecordRuntimeShaderCompiled();
		VulkanShaderObs::RecordPipelineCacheHit();
		VulkanShaderObs::RecordPipelineGplFastLinked();
		VulkanShaderObs::RecordPipelineGplFastLinked();
		VulkanShaderObs::RecordPipelineCacheMiss(true, 1250);
		VulkanShaderObs::RecordPipelineCacheMiss(false, 400);
		VulkanShaderObs::RecordAsyncDrawSkip();

		const VulkanShaderObsStats snap = VulkanRenderer_SnapshotAndResetMatchStats();
		EXPECT_EQ(snap.runtimeShadersCompiled, 1ull);
		EXPECT_EQ(snap.pipelinesCacheHit, 1ull);
		EXPECT_EQ(snap.pipelinesGplFastLinked, 2ull);
		EXPECT_EQ(snap.pipelinesCacheMiss, 2ull);
		EXPECT_EQ(snap.pipelinesAsyncCompiled, 1ull);
		EXPECT_EQ(snap.syncCompileStalls, 1ull);
		EXPECT_EQ(snap.syncCompileTotalUs, 1250ull);
		EXPECT_EQ(snap.maxCompileUs, 1250ull);
		EXPECT_EQ(snap.asyncDrawSkips, 1ull);

		VulkanShaderObsStats last{};
		EXPECT_TRUE(VulkanRenderer_GetLastMatchStats(last));
		EXPECT_EQ(last.pipelinesGplFastLinked, 2ull);
		EXPECT_EQ(last.pipelinesCacheHit, 1ull);
		EXPECT_EQ(last.syncCompileStalls, 1ull);

		const VulkanShaderObsStats afterSession = VulkanRenderer_GetSessionStats();
		EXPECT_EQ(afterSession.pipelinesGplFastLinked - beforeSession.pipelinesGplFastLinked, 2ull);
		EXPECT_EQ(afterSession.pipelinesCacheHit - beforeSession.pipelinesCacheHit, 1ull);

		// Match counters must be zeroed after snapshot.
		const VulkanShaderObsStats snap2 = VulkanRenderer_SnapshotAndResetMatchStats();
		EXPECT_EQ(snap2.pipelinesGplFastLinked, 0ull);
		EXPECT_EQ(snap2.pipelinesCacheHit, 0ull);

		std::printf("[PASS] Suite 5: VulkanShaderObs lock-free pipelinesGplFastLinked & existing counters\n");
	}

	// -------------------------------------------------------------------------
	// Minimal SPIR-V 1.0 builder for real headless Vulkan driver tests
	// -------------------------------------------------------------------------
	struct SpirvBuilder
	{
		std::vector<uint32_t> body;
		uint32_t nextId = 1;

		uint32_t Id() { return nextId++; }

		void Op(uint16_t opcode, std::initializer_list<uint32_t> operands)
		{
			const uint32_t count = static_cast<uint32_t>(operands.size() + 1);
			body.push_back((count << 16) | opcode);
			for (uint32_t w : operands)
				body.push_back(w);
		}

		void OpString(uint16_t opcode, std::initializer_list<uint32_t> prefix, const char* str, std::initializer_list<uint32_t> suffix)
		{
			const size_t len = std::strlen(str) + 1;
			const size_t strWords = (len + 3) / 4;
			const uint32_t count = static_cast<uint32_t>(1 + prefix.size() + strWords + suffix.size());
			body.push_back((count << 16) | opcode);
			for (uint32_t w : prefix)
				body.push_back(w);
			for (size_t i = 0; i < strWords; ++i)
			{
				uint32_t w = 0;
				for (size_t b = 0; b < 4; ++b)
				{
					const size_t idx = i * 4 + b;
					if (idx < len)
						w |= (static_cast<uint32_t>(static_cast<uint8_t>(str[idx])) << (8 * b));
				}
				body.push_back(w);
			}
			for (uint32_t w : suffix)
				body.push_back(w);
		}

		std::vector<uint32_t> Finalize() const
		{
			std::vector<uint32_t> out;
			out.reserve(5 + body.size());
			out.push_back(0x07230203u); // Magic
			out.push_back(0x00010000u); // SPIR-V 1.0
			out.push_back(0u);          // Generator
			out.push_back(nextId);      // Bound
			out.push_back(0u);          // Schema
			out.insert(out.end(), body.begin(), body.end());
			return out;
		}
	};

	// SPIR-V opcodes & constants used below
	constexpr uint16_t kOpCapability = 17;
	constexpr uint16_t kOpMemoryModel = 14;
	constexpr uint16_t kOpEntryPoint = 15;
	constexpr uint16_t kOpExecutionMode = 16;
	constexpr uint16_t kOpTypeVoid = 19;
	constexpr uint16_t kOpTypeInt = 21;
	constexpr uint16_t kOpTypeFloat = 22;
	constexpr uint16_t kOpTypeVector = 23;
	constexpr uint16_t kOpTypeStruct = 30;
	constexpr uint16_t kOpTypePointer = 32;
	constexpr uint16_t kOpTypeFunction = 33;
	constexpr uint16_t kOpConstant = 43;
	constexpr uint16_t kOpConstantComposite = 44;
	constexpr uint16_t kOpFunction = 54;
	constexpr uint16_t kOpFunctionEnd = 56;
	constexpr uint16_t kOpVariable = 59;
	constexpr uint16_t kOpLoad = 61;
	constexpr uint16_t kOpStore = 62;
	constexpr uint16_t kOpAccessChain = 65;
	constexpr uint16_t kOpDecorate = 71;
	constexpr uint16_t kOpMemberDecorate = 72;
	constexpr uint16_t kOpFAdd = 129;
	constexpr uint16_t kOpFMul = 133;
	constexpr uint16_t kOpLabel = 248;
	constexpr uint16_t kOpReturn = 253;

	std::vector<uint32_t> BuildTestVertexSpirv(bool withUboAndAttr)
	{
		SpirvBuilder s;
		const uint32_t mainId = s.Id();
		const uint32_t voidT = s.Id();
		const uint32_t fnT = s.Id();
		const uint32_t intT = s.Id();
		const uint32_t floatT = s.Id();
		const uint32_t vec4T = s.Id();
		const uint32_t perVertStruct = s.Id();
		const uint32_t ptrOutPerVert = s.Id();
		const uint32_t ptrOutVec4 = s.Id();
		const uint32_t perVertVar = s.Id();
		const uint32_t outColorVar = s.Id();
		const uint32_t cInt0 = s.Id();
		const uint32_t cF0 = s.Id();
		const uint32_t cF1 = s.Id();
		const uint32_t cPos = s.Id();
		const uint32_t cCol = s.Id();

		const uint32_t ptrInVec4 = withUboAndAttr ? s.Id() : 0;
		const uint32_t inPosVar = withUboAndAttr ? s.Id() : 0;
		const uint32_t uboStruct = withUboAndAttr ? s.Id() : 0;
		const uint32_t ptrUniStruct = withUboAndAttr ? s.Id() : 0;
		const uint32_t ptrUniVec4 = withUboAndAttr ? s.Id() : 0;
		const uint32_t uboVar = withUboAndAttr ? s.Id() : 0;

		s.Op(kOpCapability, { 1 }); // Shader
		s.Op(kOpMemoryModel, { 0, 1 }); // Logical, GLSL450
		if (withUboAndAttr)
			s.OpString(kOpEntryPoint, { 0, mainId }, "main", { perVertVar, outColorVar, inPosVar });
		else
			s.OpString(kOpEntryPoint, { 0, mainId }, "main", { perVertVar, outColorVar });

		// Decorations
		s.Op(kOpDecorate, { perVertStruct, 2 }); // Block
		s.Op(kOpMemberDecorate, { perVertStruct, 0, 11, 0 }); // BuiltIn Position
		s.Op(kOpDecorate, { outColorVar, 30, 0 }); // Location 0
		if (withUboAndAttr)
		{
			s.Op(kOpDecorate, { inPosVar, 30, 0 }); // Location 0
			s.Op(kOpDecorate, { uboStruct, 2 }); // Block
			s.Op(kOpMemberDecorate, { uboStruct, 0, 35, 0 }); // Offset 0
			s.Op(kOpDecorate, { uboVar, 34, 0 }); // DescriptorSet 0
			s.Op(kOpDecorate, { uboVar, 33, 0 }); // Binding 0
		}

		// Types & constants
		s.Op(kOpTypeVoid, { voidT });
		s.Op(kOpTypeFunction, { fnT, voidT });
		s.Op(kOpTypeInt, { intT, 32, 1 });
		s.Op(kOpTypeFloat, { floatT, 32 });
		s.Op(kOpTypeVector, { vec4T, floatT, 4 });
		s.Op(kOpTypeStruct, { perVertStruct, vec4T });
		s.Op(kOpTypePointer, { ptrOutPerVert, 3, perVertStruct }); // Output
		s.Op(kOpTypePointer, { ptrOutVec4, 3, vec4T }); // Output
		s.Op(kOpVariable, { ptrOutPerVert, perVertVar, 3 });
		s.Op(kOpVariable, { ptrOutVec4, outColorVar, 3 });
		s.Op(kOpConstant, { intT, cInt0, 0 });
		s.Op(kOpConstant, { floatT, cF0, std::bit_cast<uint32_t>(0.0f) });
		s.Op(kOpConstant, { floatT, cF1, std::bit_cast<uint32_t>(1.0f) });
		s.Op(kOpConstantComposite, { vec4T, cPos, cF0, cF0, cF0, cF1 });
		s.Op(kOpConstantComposite, { vec4T, cCol, cF1, cF0, cF0, cF1 });

		if (withUboAndAttr)
		{
			s.Op(kOpTypePointer, { ptrInVec4, 1, vec4T }); // Input
			s.Op(kOpVariable, { ptrInVec4, inPosVar, 1 });
			s.Op(kOpTypeStruct, { uboStruct, vec4T });
			s.Op(kOpTypePointer, { ptrUniStruct, 2, uboStruct }); // Uniform
			s.Op(kOpTypePointer, { ptrUniVec4, 2, vec4T }); // Uniform
			s.Op(kOpVariable, { ptrUniStruct, uboVar, 2 });
		}

		// main()
		const uint32_t entryLbl = s.Id();
		const uint32_t posPtr = s.Id();
		s.Op(kOpFunction, { voidT, mainId, 0, fnT });
		s.Op(kOpLabel, { entryLbl });
		s.Op(kOpAccessChain, { ptrOutVec4, posPtr, perVertVar, cInt0 });
		if (withUboAndAttr)
		{
			const uint32_t attrVal = s.Id();
			const uint32_t uboElemPtr = s.Id();
			const uint32_t uboVal = s.Id();
			const uint32_t sumVal = s.Id();
			s.Op(kOpLoad, { vec4T, attrVal, inPosVar });
			s.Op(kOpAccessChain, { ptrUniVec4, uboElemPtr, uboVar, cInt0 });
			s.Op(kOpLoad, { vec4T, uboVal, uboElemPtr });
			s.Op(kOpFAdd, { vec4T, sumVal, attrVal, uboVal });
			s.Op(kOpStore, { posPtr, sumVal });
			s.Op(kOpStore, { outColorVar, uboVal });
		}
		else
		{
			s.Op(kOpStore, { posPtr, cPos });
			s.Op(kOpStore, { outColorVar, cCol });
		}
		s.Op(kOpReturn, {});
		s.Op(kOpFunctionEnd, {});
		return s.Finalize();
	}

	std::vector<uint32_t> BuildTestFragmentSpirv(bool flatAndUbo)
	{
		SpirvBuilder s;
		const uint32_t mainId = s.Id();
		const uint32_t voidT = s.Id();
		const uint32_t fnT = s.Id();
		const uint32_t intT = s.Id();
		const uint32_t floatT = s.Id();
		const uint32_t vec4T = s.Id();
		const uint32_t ptrInVec4 = s.Id();
		const uint32_t ptrOutVec4 = s.Id();
		const uint32_t inColorVar = s.Id();
		const uint32_t outColorVar = s.Id();
		const uint32_t cInt0 = s.Id();

		const uint32_t uboStruct = flatAndUbo ? s.Id() : 0;
		const uint32_t ptrUniStruct = flatAndUbo ? s.Id() : 0;
		const uint32_t ptrUniVec4 = flatAndUbo ? s.Id() : 0;
		const uint32_t uboVar = flatAndUbo ? s.Id() : 0;

		s.Op(kOpCapability, { 1 }); // Shader
		s.Op(kOpMemoryModel, { 0, 1 }); // Logical, GLSL450
		s.OpString(kOpEntryPoint, { 4, mainId }, "main", { inColorVar, outColorVar }); // Fragment = 4
		s.Op(kOpExecutionMode, { mainId, 7 }); // OriginUpperLeft

		s.Op(kOpDecorate, { inColorVar, 30, 0 }); // Location 0
		if (flatAndUbo)
			s.Op(kOpDecorate, { inColorVar, 14 }); // Flat (tests independent interpolation vs smooth VS!)
		s.Op(kOpDecorate, { outColorVar, 30, 0 }); // Location 0
		if (flatAndUbo)
		{
			s.Op(kOpDecorate, { uboStruct, 2 }); // Block
			s.Op(kOpMemberDecorate, { uboStruct, 0, 35, 0 }); // Offset 0
			s.Op(kOpDecorate, { uboVar, 34, 1 }); // DescriptorSet 1 (independent set!)
			s.Op(kOpDecorate, { uboVar, 33, 0 }); // Binding 0
		}

		s.Op(kOpTypeVoid, { voidT });
		s.Op(kOpTypeFunction, { fnT, voidT });
		s.Op(kOpTypeInt, { intT, 32, 1 });
		s.Op(kOpTypeFloat, { floatT, 32 });
		s.Op(kOpTypeVector, { vec4T, floatT, 4 });
		s.Op(kOpTypePointer, { ptrInVec4, 1, vec4T }); // Input
		s.Op(kOpTypePointer, { ptrOutVec4, 3, vec4T }); // Output
		s.Op(kOpVariable, { ptrInVec4, inColorVar, 1 });
		s.Op(kOpVariable, { ptrOutVec4, outColorVar, 3 });
		s.Op(kOpConstant, { intT, cInt0, 0 });

		if (flatAndUbo)
		{
			s.Op(kOpTypeStruct, { uboStruct, vec4T });
			s.Op(kOpTypePointer, { ptrUniStruct, 2, uboStruct });
			s.Op(kOpTypePointer, { ptrUniVec4, 2, vec4T });
			s.Op(kOpVariable, { ptrUniStruct, uboVar, 2 });
		}

		const uint32_t entryLbl = s.Id();
		const uint32_t colVal = s.Id();
		s.Op(kOpFunction, { voidT, mainId, 0, fnT });
		s.Op(kOpLabel, { entryLbl });
		s.Op(kOpLoad, { vec4T, colVal, inColorVar });
		if (flatAndUbo)
		{
			const uint32_t uboElemPtr = s.Id();
			const uint32_t tintVal = s.Id();
			const uint32_t mulVal = s.Id();
			s.Op(kOpAccessChain, { ptrUniVec4, uboElemPtr, uboVar, cInt0 });
			s.Op(kOpLoad, { vec4T, tintVal, uboElemPtr });
			s.Op(kOpFMul, { vec4T, mulVal, colVal, tintVal });
			s.Op(kOpStore, { outColorVar, mulVal });
		}
		else
		{
			s.Op(kOpStore, { outColorVar, colVal });
		}
		s.Op(kOpReturn, {});
		s.Op(kOpFunctionEnd, {});
		return s.Finalize();
	}

	// -------------------------------------------------------------------------
	// Suite 6: Real headless Vulkan hardware test (GPL-enabled + monolithic fallback)
	// -------------------------------------------------------------------------
	void TestRealHeadlessVulkanHardware()
	{
#if defined(_WIN32)
		HMODULE vkMod = LoadLibraryA("vulkan-1.dll");
		if (!vkMod)
		{
			std::printf("[SKIP] Suite 6: vulkan-1.dll not available on this host\n");
			return;
		}
		auto pGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
			GetProcAddress(vkMod, "vkGetInstanceProcAddr"));
#else
		void* vkMod = dlopen("libvulkan.so.1", RTLD_NOW);
		if (!vkMod)
		{
			std::printf("[SKIP] Suite 6: libvulkan.so.1 not available on this host\n");
			return;
		}
		auto pGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
			dlsym(vkMod, "vkGetInstanceProcAddr"));
#endif
		if (!pGetInstanceProcAddr)
		{
			std::printf("[SKIP] Suite 6: vkGetInstanceProcAddr unavailable\n");
			return;
		}

		auto pCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(pGetInstanceProcAddr(nullptr, "vkCreateInstance"));
		if (!pCreateInstance)
			return;

		VkApplicationInfo appInfo{};
		appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		appInfo.pApplicationName = "CemuVulkanGplTest";
		appInfo.apiVersion = VK_API_VERSION_1_2;

		VkInstanceCreateInfo instInfo{};
		instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		instInfo.pApplicationInfo = &appInfo;

		VkInstance instance = VK_NULL_HANDLE;
		if (pCreateInstance(&instInfo, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE)
		{
			std::printf("[SKIP] Suite 6: headless VkInstance creation unavailable on this host\n");
			return;
		}

		auto loadInst = [&](const char* name) { return pGetInstanceProcAddr(instance, name); };
		auto pDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(loadInst("vkDestroyInstance"));
		auto pEnumPhysDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(loadInst("vkEnumeratePhysicalDevices"));
		auto pEnumDevExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(loadInst("vkEnumerateDeviceExtensionProperties"));
		auto pGetPhysProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(loadInst("vkGetPhysicalDeviceProperties2"));
		auto pGetPhysFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(loadInst("vkGetPhysicalDeviceFeatures2"));
		auto pGetQueueProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(loadInst("vkGetPhysicalDeviceQueueFamilyProperties"));
		auto pCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(loadInst("vkCreateDevice"));
		auto pGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(loadInst("vkGetDeviceProcAddr"));

		uint32_t devCount = 0;
		pEnumPhysDevs(instance, &devCount, nullptr);
		std::vector<VkPhysicalDevice> physDevs(devCount);
		if (devCount > 0)
			pEnumPhysDevs(instance, &devCount, physDevs.data());

		const auto vsPlainSpv = BuildTestVertexSpirv(false);
		const auto vsUboSpv = BuildTestVertexSpirv(true);
		const auto fsPlainSpv = BuildTestFragmentSpirv(false);
		const auto fsFlatUboSpv = BuildTestFragmentSpirv(true);

		uint32_t testedGplDevices = 0;
		uint32_t testedFallbackDevices = 0;

		for (VkPhysicalDevice phys : physDevs)
		{
			uint32_t extCount = 0;
			if (pEnumDevExts(phys, nullptr, &extCount, nullptr) != VK_SUCCESS)
				continue;
			std::vector<VkExtensionProperties> exts(extCount);
			pEnumDevExts(phys, nullptr, &extCount, exts.data());

			auto hasExt = [&](const char* name) {
				for (const auto& e : exts)
					if (std::strcmp(e.extensionName, name) == 0)
						return true;
				return false;
			};

			GplDeviceCapabilities caps{};
			caps.hasPipelineLibraryExtension = hasExt(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
			caps.hasGraphicsPipelineLibraryExtension = hasExt(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);

			VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplFeat{};
			gplFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
			VkPhysicalDeviceFeatures2 feats2{};
			feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
			if (caps.hasPipelineLibraryExtension && caps.hasGraphicsPipelineLibraryExtension)
				feats2.pNext = &gplFeat;
			pGetPhysFeats2(phys, &feats2);

			VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gplProps{};
			gplProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT;
			VkPhysicalDeviceProperties2 props2{};
			props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
			if (caps.hasPipelineLibraryExtension && caps.hasGraphicsPipelineLibraryExtension)
				props2.pNext = &gplProps;
			pGetPhysProps2(phys, &props2);

			caps.featureGraphicsPipelineLibrary = (gplFeat.graphicsPipelineLibrary == VK_TRUE);
			caps.fastLinking = (gplProps.graphicsPipelineLibraryFastLinking == VK_TRUE);
			caps.independentInterpolation = (gplProps.graphicsPipelineLibraryIndependentInterpolationDecoration == VK_TRUE);

			uint32_t qCount = 0;
			pGetQueueProps(phys, &qCount, nullptr);
			std::vector<VkQueueFamilyProperties> qProps(qCount);
			pGetQueueProps(phys, &qCount, qProps.data());
			uint32_t gfxFamily = UINT32_MAX;
			for (uint32_t i = 0; i < qCount; ++i)
			{
				if ((qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
				{
					gfxFamily = i;
					break;
				}
			}
			if (gfxFamily == UINT32_MAX)
				continue;

			const float qPrio = 1.0f;
			VkDeviceQueueCreateInfo qInfo{};
			qInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
			qInfo.queueFamilyIndex = gfxFamily;
			qInfo.queueCount = 1;
			qInfo.pQueuePriorities = &qPrio;

			auto runMonolithicFallbackOnDevice = [&](const char* label) {
				VkDeviceCreateInfo devInfo{};
				devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
				devInfo.queueCreateInfoCount = 1;
				devInfo.pQueueCreateInfos = &qInfo;

				VkDevice dev = VK_NULL_HANDLE;
				VkResult res = pCreateDevice(phys, &devInfo, nullptr, &dev);
				EXPECT_EQ(res, VK_SUCCESS);
				if (res != VK_SUCCESS || dev == VK_NULL_HANDLE)
					return;

				auto loadDev = [&](const char* name) { return pGetDeviceProcAddr(dev, name); };
				auto pDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(loadDev("vkDestroyDevice"));
				auto pCreateShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(loadDev("vkCreateShaderModule"));
				auto pDestroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(loadDev("vkDestroyShaderModule"));
				auto pCreateRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(loadDev("vkCreateRenderPass"));
				auto pDestroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(loadDev("vkDestroyRenderPass"));
				auto pCreatePipelineLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(loadDev("vkCreatePipelineLayout"));
				auto pDestroyPipelineLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(loadDev("vkDestroyPipelineLayout"));
				auto pCreateGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(loadDev("vkCreateGraphicsPipelines"));
				auto pDestroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(loadDev("vkDestroyPipeline"));

				auto makeModule = [&](const std::vector<uint32_t>& spv) {
					VkShaderModuleCreateInfo ci{};
					ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
					ci.codeSize = spv.size() * sizeof(uint32_t);
					ci.pCode = spv.data();
					VkShaderModule mod = VK_NULL_HANDLE;
					EXPECT_EQ(pCreateShaderModule(dev, &ci, nullptr, &mod), VK_SUCCESS);
					return mod;
				};

				VkShaderModule vsMod = makeModule(vsPlainSpv);
				VkShaderModule fsMod = makeModule(fsPlainSpv);

				VkAttachmentDescription colorAtt{};
				colorAtt.format = VK_FORMAT_R8G8B8A8_UNORM;
				colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
				colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
				colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
				colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
				colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
				colorAtt.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
				colorAtt.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

				VkAttachmentReference colorRef{ 0, VK_IMAGE_LAYOUT_GENERAL };
				VkSubpassDescription subpass{};
				subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
				subpass.colorAttachmentCount = 1;
				subpass.pColorAttachments = &colorRef;

				VkRenderPassCreateInfo rpCi{};
				rpCi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
				rpCi.attachmentCount = 1;
				rpCi.pAttachments = &colorAtt;
				rpCi.subpassCount = 1;
				rpCi.pSubpasses = &subpass;
				VkRenderPass rp = VK_NULL_HANDLE;
				EXPECT_EQ(pCreateRenderPass(dev, &rpCi, nullptr, &rp), VK_SUCCESS);

				VkPipelineLayoutCreateInfo plCi{};
				plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
				VkPipelineLayout plLayout = VK_NULL_HANDLE;
				EXPECT_EQ(pCreatePipelineLayout(dev, &plCi, nullptr, &plLayout), VK_SUCCESS);

				VkPipelineShaderStageCreateInfo stages[2]{};
				stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
				stages[0].module = vsMod;
				stages[0].pName = "main";
				stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
				stages[1].module = fsMod;
				stages[1].pName = "main";

				VkPipelineVertexInputStateCreateInfo vi{};
				vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
				VkPipelineInputAssemblyStateCreateInfo ia{};
				ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
				ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
				VkPipelineViewportStateCreateInfo vp{};
				vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
				vp.viewportCount = 1;
				vp.scissorCount = 1;
				VkPipelineRasterizationStateCreateInfo rs{};
				rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
				rs.polygonMode = VK_POLYGON_MODE_FILL;
				rs.cullMode = VK_CULL_MODE_NONE;
				rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
				rs.lineWidth = 1.0f;
				VkPipelineMultisampleStateCreateInfo ms{};
				ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
				ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
				VkPipelineColorBlendAttachmentState cba{};
				cba.colorWriteMask = 0xFu;
				VkPipelineColorBlendStateCreateInfo cb{};
				cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
				cb.attachmentCount = 1;
				cb.pAttachments = &cba;
				VkDynamicState dyns[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
				VkPipelineDynamicStateCreateInfo ds{};
				ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
				ds.dynamicStateCount = 2;
				ds.pDynamicStates = dyns;

				VkGraphicsPipelineCreateInfo gpCi{};
				gpCi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
				gpCi.stageCount = 2;
				gpCi.pStages = stages;
				gpCi.pVertexInputState = &vi;
				gpCi.pInputAssemblyState = &ia;
				gpCi.pViewportState = &vp;
				gpCi.pRasterizationState = &rs;
				gpCi.pMultisampleState = &ms;
				gpCi.pColorBlendState = &cb;
				gpCi.pDynamicState = &ds;
				gpCi.layout = plLayout;
				gpCi.renderPass = rp;
				gpCi.subpass = 0;

				VkPipeline monoPipeline = VK_NULL_HANDLE;
				EXPECT_EQ(pCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpCi, nullptr, &monoPipeline), VK_SUCCESS);
				EXPECT_NE(monoPipeline, VK_NULL_HANDLE);

				if (monoPipeline != VK_NULL_HANDLE)
					pDestroyPipeline(dev, monoPipeline, nullptr);
				pDestroyPipelineLayout(dev, plLayout, nullptr);
				pDestroyRenderPass(dev, rp, nullptr);
				pDestroyShaderModule(dev, vsMod, nullptr);
				pDestroyShaderModule(dev, fsMod, nullptr);
				pDestroyDevice(dev, nullptr);
				++testedFallbackDevices;
				std::printf("  [HW-FALLBACK] %s (%s): monolithic VkPipeline OK\n", props2.properties.deviceName, label);
			};

			// Default opt-in safety gate: caps.enabledByEnv defaults to false (monolithic fallback).
			EXPECT_TRUE(!caps.ShouldEnable());

			GplDeviceCapabilities optInCaps = caps;
			optInCaps.enabledByEnv = true;
			if (!optInCaps.ShouldEnable())
			{
				runMonolithicFallbackOnDevice("native no-GPL driver");
				continue;
			}

			// Test BOTH default/forced-disabled fallback AND opt-in GPL fast-linking on GPL-capable hardware!
			{
				GplDeviceCapabilities forcedOff = optInCaps;
				forcedOff.disabledByEnv = true;
				EXPECT_TRUE(!forcedOff.ShouldEnable());
				runMonolithicFallbackOnDevice("forced GPL-off fallback");
			}

			// Real GPL-enabled VkDevice + VulkanGplCache fast-link test (also enabling Cemu's optional extensions when present)
			std::vector<const char*> enabledExts = {
				VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
				VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME
			};
			const bool hasCacheControl = hasExt(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
			const bool hasDepthClip = hasExt(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
			const bool hasRobustness = hasExt(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
			const bool hasFbLayout = hasExt(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
			const bool hasFbDyn = hasFbLayout && hasExt(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);

			VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT qCacheCtrl{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT };
			VkPhysicalDevicePipelineRobustnessFeaturesEXT qRobust{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT };
			VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT qFbLayout{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT };
			VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT qFbDyn{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT };
			VkPhysicalDeviceFeatures2 optFeats2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
			void* qNext = nullptr;
			if (hasCacheControl) { qCacheCtrl.pNext = qNext; qNext = &qCacheCtrl; }
			if (hasRobustness) { qRobust.pNext = qNext; qNext = &qRobust; }
			if (hasFbLayout) { qFbLayout.pNext = qNext; qNext = &qFbLayout; }
			if (hasFbDyn) { qFbDyn.pNext = qNext; qNext = &qFbDyn; }
			optFeats2.pNext = qNext;
			pGetPhysFeats2(phys, &optFeats2);

			const bool useCacheCtrl = hasCacheControl && (qCacheCtrl.pipelineCreationCacheControl == VK_TRUE);
			const bool useRobust = hasRobustness && (qRobust.pipelineRobustness == VK_TRUE);
			const bool useFeedbackLoop = hasFbDyn && (qFbLayout.attachmentFeedbackLoopLayout == VK_TRUE) &&
			                             (qFbDyn.attachmentFeedbackLoopDynamicState == VK_TRUE);

			VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT enableGplFeat{};
			enableGplFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
			enableGplFeat.graphicsPipelineLibrary = VK_TRUE;
			void* devNext = &enableGplFeat;

			VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT enCacheCtrl{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT };
			if (useCacheCtrl)
			{
				enabledExts.push_back(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
				enCacheCtrl.pipelineCreationCacheControl = VK_TRUE;
				enCacheCtrl.pNext = devNext;
				devNext = &enCacheCtrl;
			}
			if (hasDepthClip)
				enabledExts.push_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
			VkPhysicalDevicePipelineRobustnessFeaturesEXT enRobust{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT };
			if (useRobust)
			{
				enabledExts.push_back(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
				enRobust.pipelineRobustness = VK_TRUE;
				enRobust.pNext = devNext;
				devNext = &enRobust;
			}
			VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT enFbLayout{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT };
			VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT enFbDyn{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT };
			if (useFeedbackLoop)
			{
				enabledExts.push_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
				enabledExts.push_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
				enFbLayout.attachmentFeedbackLoopLayout = VK_TRUE;
				enFbLayout.pNext = devNext;
				devNext = &enFbLayout;
				enFbDyn.attachmentFeedbackLoopDynamicState = VK_TRUE;
				enFbDyn.pNext = devNext;
				devNext = &enFbDyn;
			}

			VkDeviceCreateInfo devInfo{};
			devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
			devInfo.pNext = devNext;
			devInfo.queueCreateInfoCount = 1;
			devInfo.pQueueCreateInfos = &qInfo;
			devInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
			devInfo.ppEnabledExtensionNames = enabledExts.data();

			VkDevice dev = VK_NULL_HANDLE;
			VkResult devRes = pCreateDevice(phys, &devInfo, nullptr, &dev);
			EXPECT_EQ(devRes, VK_SUCCESS);
			if (devRes != VK_SUCCESS || dev == VK_NULL_HANDLE)
				continue;

			auto loadDev = [&](const char* name) { return pGetDeviceProcAddr(dev, name); };
			auto pDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(loadDev("vkDestroyDevice"));
			auto pCreateShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(loadDev("vkCreateShaderModule"));
			auto pDestroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(loadDev("vkDestroyShaderModule"));
			auto pCreatePipelineCache = reinterpret_cast<PFN_vkCreatePipelineCache>(loadDev("vkCreatePipelineCache"));
			auto pDestroyPipelineCache = reinterpret_cast<PFN_vkDestroyPipelineCache>(loadDev("vkDestroyPipelineCache"));

			GplVkDispatch realDispatch{};
			realDispatch.createGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(loadDev("vkCreateGraphicsPipelines"));
			realDispatch.destroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(loadDev("vkDestroyPipeline"));
			realDispatch.createRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(loadDev("vkCreateRenderPass"));
			realDispatch.destroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(loadDev("vkDestroyRenderPass"));
			realDispatch.createDescriptorSetLayout = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(loadDev("vkCreateDescriptorSetLayout"));
			realDispatch.destroyDescriptorSetLayout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(loadDev("vkDestroyDescriptorSetLayout"));
			realDispatch.createPipelineLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(loadDev("vkCreatePipelineLayout"));
			realDispatch.destroyPipelineLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(loadDev("vkDestroyPipelineLayout"));
			EXPECT_TRUE(realDispatch.IsComplete());

			VkPipelineCacheCreateInfo pcCi{};
			pcCi.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
			VkPipelineCache plCache = VK_NULL_HANDLE;
			EXPECT_EQ(pCreatePipelineCache(dev, &pcCi, nullptr, &plCache), VK_SUCCESS);

			auto makeModule = [&](const std::vector<uint32_t>& spv) {
				VkShaderModuleCreateInfo ci{};
				ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
				ci.codeSize = spv.size() * sizeof(uint32_t);
				ci.pCode = spv.data();
				VkShaderModule mod = VK_NULL_HANDLE;
				EXPECT_EQ(pCreateShaderModule(dev, &ci, nullptr, &mod), VK_SUCCESS);
				return mod;
			};

			VkShaderModule vsMods[2] = { makeModule(vsPlainSpv), makeModule(vsUboSpv) };
			VkShaderModule fsMods[2] = { makeModule(fsPlainSpv), makeModule(fsFlatUboSpv) };

			// Create compatible render pass matching Cemu's 8-color-slot VKRObjectRenderPass layout (slot 0 active)
			const VkImageLayout rpLayout = useFeedbackLoop
				? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
				: VK_IMAGE_LAYOUT_GENERAL;
			VkAttachmentDescription colorAtt{};
			colorAtt.format = VK_FORMAT_R8G8B8A8_UNORM;
			colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
			colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			colorAtt.initialLayout = rpLayout;
			colorAtt.finalLayout = rpLayout;
			std::array<VkAttachmentReference, 8> colorRefs{};
			colorRefs[0] = { 0, rpLayout };
			for (size_t i = 1; i < 8; ++i)
				colorRefs[i] = { VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
			VkAttachmentReference depthRef{ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };

			VkSubpassDescription subpass{};
			subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
			subpass.colorAttachmentCount = 8;
			subpass.pColorAttachments = colorRefs.data();
			subpass.pDepthStencilAttachment = &depthRef;

			VkSubpassDependency fbDep{};
			fbDep.srcSubpass = 0;
			fbDep.dstSubpass = 0;
			fbDep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			fbDep.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			fbDep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			fbDep.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			fbDep.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT;

			VkRenderPassCreateInfo rpCi{};
			rpCi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
			rpCi.attachmentCount = 1;
			rpCi.pAttachments = &colorAtt;
			rpCi.subpassCount = 1;
			rpCi.pSubpasses = &subpass;
			if (useFeedbackLoop)
			{
				rpCi.dependencyCount = 1;
				rpCi.pDependencies = &fbDep;
			}
			VkRenderPass finalRp = VK_NULL_HANDLE;
			EXPECT_EQ(realDispatch.createRenderPass(dev, &rpCi, nullptr, &finalRp), VK_SUCCESS);

			// Create DSLs & independent-sets union layouts for each (vs, fs) pair
			auto makeDsl = [&](bool hasUbo, VkShaderStageFlags stage) {
				VkDescriptorSetLayoutBinding b{};
				b.binding = 0;
				b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				b.descriptorCount = 1;
				b.stageFlags = stage;
				VkDescriptorSetLayoutCreateInfo ci{};
				ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
				ci.bindingCount = hasUbo ? 1u : 0u;
				ci.pBindings = hasUbo ? &b : nullptr;
				VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
				EXPECT_EQ(realDispatch.createDescriptorSetLayout(dev, &ci, nullptr, &dsl), VK_SUCCESS);
				return dsl;
			};

			VkDescriptorSetLayout vsDsls[2] = {
				makeDsl(false, VK_SHADER_STAGE_VERTEX_BIT),
				makeDsl(true, VK_SHADER_STAGE_VERTEX_BIT)
			};
			VkDescriptorSetLayout fsDsls[2] = {
				makeDsl(false, VK_SHADER_STAGE_FRAGMENT_BIT),
				makeDsl(true, VK_SHADER_STAGE_FRAGMENT_BIT)
			};

			VkPipelineLayout unionLayouts[2][2]{};
			for (int v = 0; v < 2; ++v)
			{
				for (int f = 0; f < 2; ++f)
				{
					VkDescriptorSetLayout sets[2] = { vsDsls[v], fsDsls[f] };
					VkPipelineLayoutCreateInfo plCi{};
					plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
					plCi.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
					plCi.setLayoutCount = 2;
					plCi.pSetLayouts = sets;
					EXPECT_EQ(realDispatch.createPipelineLayout(dev, &plCi, nullptr, &unionLayouts[v][f]), VK_SUCCESS);
				}
			}

			VulkanGplCache gplCache(dev, plCache, nullptr, realDispatch);
			std::vector<VkPipeline> realPipelines;
			uint64_t fastLinkCount = 0;
			uint64_t fastLinkTotalUs = 0;

			GplRenderPassCompatKey rpKey{};
			rpKey.colorFormats[0] = VK_FORMAT_R8G8B8A8_UNORM;
			rpKey.depthFormat = VK_FORMAT_UNDEFINED;
			rpKey.colorAttachmentCount = 8;
			rpKey.useAttachmentFeedbackLoop = useFeedbackLoop;

			// Permute 2 VI x 2 VS x 2 FS (incl. flat interpolation + set=1 UBO!) x 2 Blend = 16 real pipelines
			for (uint32_t vi = 0; vi < 2; ++vi)
			{
				for (int v = 0; v < 2; ++v)
				{
					for (int f = 0; f < 2; ++f)
					{
						for (uint32_t bl = 0; bl < 2; ++bl)
						{
							GplCompileRequest req{};
							req.vertexShaderModule = vsMods[v];
							req.pixelShaderModule = fsMods[f];
							req.finalPipelineLayout = unionLayouts[v][f];
							req.finalRenderPass = finalRp;
							req.allowShaderLibraryCompile = true;
							req.usePipelineCacheControl = useCacheCtrl;
							req.usePipelineRobustnessExt = useRobust;

							if (v == 1)
							{
								req.vertexInputKey.bindings.push_back({ 0, 16u + vi * 16u, VK_VERTEX_INPUT_RATE_VERTEX });
								req.vertexInputKey.attributes.push_back({ 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 });
							}
							req.vertexInputKey.topology = (vi == 0) ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
							req.vertexInputKey.primitiveRestartEnable = VK_FALSE;

							req.preRastKey.vsBaseHash = 0x100u + static_cast<uint64_t>(v);
							req.preRastKey.vsModuleId = reinterpret_cast<uint64_t>(vsMods[v]);
							if (v == 1)
								req.preRastKey.vsLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT });
							req.preRastKey.depthClampEnable = VK_FALSE;
							req.preRastKey.cullMode = (v == 0) ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
							req.preRastKey.frontFace = VK_FRONT_FACE_CLOCKWISE;
							req.preRastKey.hasDepthClipExt = hasDepthClip;
							req.preRastKey.depthClipEnable = VK_TRUE;
							req.preRastKey.useAttachmentFeedbackLoop = useFeedbackLoop;
							req.preRastKey.robustBufferAccess = (v == 1 && useRobust);
							req.preRastKey.renderPassKey = rpKey;

							req.fragShaderKey.psBaseHash = 0x200u + static_cast<uint64_t>(f);
							req.fragShaderKey.psModuleId = reinterpret_cast<uint64_t>(fsMods[f]);
							if (f == 1)
								req.fragShaderKey.psLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT });
							req.fragShaderKey.useAttachmentFeedbackLoop = useFeedbackLoop;
							req.fragShaderKey.robustBufferAccess = (f == 1 && useRobust);
							req.fragShaderKey.renderPassKey = rpKey;

							req.fragOutputKey.attachmentCount = 8;
							req.fragOutputKey.attachments[0].colorWriteMask = 0xFu;
							req.fragOutputKey.attachments[0].blendEnable = (bl != 0) ? VK_TRUE : VK_FALSE;
							if (bl != 0)
							{
								req.fragOutputKey.attachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
								req.fragOutputKey.attachments[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
								req.fragOutputKey.attachments[0].colorBlendOp = VK_BLEND_OP_ADD;
								req.fragOutputKey.attachments[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
								req.fragOutputKey.attachments[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
								req.fragOutputKey.attachments[0].alphaBlendOp = VK_BLEND_OP_ADD;
							}
							req.fragOutputKey.useAttachmentFeedbackLoop = useFeedbackLoop;
							req.fragOutputKey.renderPassKey = rpKey;

							const auto t0 = std::chrono::steady_clock::now();
							const GplLinkResult linkRes = gplCache.CompileAndLink(req);
							const auto us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
								std::chrono::steady_clock::now() - t0).count());

							EXPECT_TRUE(linkRes.status == GplLinkStatus::LinkedFast || linkRes.status == GplLinkStatus::LinkedAfterCompile);
							EXPECT_EQ(linkRes.lastVkResult, VK_SUCCESS);
							EXPECT_NE(linkRes.pipeline, VK_NULL_HANDLE);
							if (linkRes.status == GplLinkStatus::LinkedFast)
							{
								++fastLinkCount;
								fastLinkTotalUs += us;
							}
							if (linkRes.pipeline != VK_NULL_HANDLE)
								realPipelines.push_back(linkRes.pipeline);
						}
					}
				}
			}

			// Verify non-blocking fast-link on an unseen Blend + VI combination of ALREADY-WARM shaders!
			{
				GplCompileRequest req{};
				req.vertexShaderModule = vsMods[1];
				req.pixelShaderModule = fsMods[1];
				req.finalPipelineLayout = unionLayouts[1][1];
				req.finalRenderPass = finalRp;
				req.allowShaderLibraryCompile = false;
				req.usePipelineCacheControl = useCacheCtrl;
				req.usePipelineRobustnessExt = useRobust;
				req.vertexInputKey.bindings.push_back({ 0, 48u, VK_VERTEX_INPUT_RATE_VERTEX });
				req.vertexInputKey.attributes.push_back({ 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 });
				req.vertexInputKey.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
				req.preRastKey.vsBaseHash = 0x101u;
				req.preRastKey.vsModuleId = reinterpret_cast<uint64_t>(vsMods[1]);
				req.preRastKey.vsLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT });
				req.preRastKey.depthClampEnable = VK_FALSE;
				req.preRastKey.cullMode = VK_CULL_MODE_BACK_BIT;
				req.preRastKey.frontFace = VK_FRONT_FACE_CLOCKWISE;
				req.preRastKey.hasDepthClipExt = hasDepthClip;
				req.preRastKey.depthClipEnable = VK_TRUE;
				req.preRastKey.useAttachmentFeedbackLoop = useFeedbackLoop;
				req.preRastKey.robustBufferAccess = useRobust;
				req.preRastKey.renderPassKey = rpKey;
				req.fragShaderKey.psBaseHash = 0x201u;
				req.fragShaderKey.psModuleId = reinterpret_cast<uint64_t>(fsMods[1]);
				req.fragShaderKey.psLayout.bindings.push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT });
				req.fragShaderKey.useAttachmentFeedbackLoop = useFeedbackLoop;
				req.fragShaderKey.robustBufferAccess = useRobust;
				req.fragShaderKey.renderPassKey = rpKey;
				req.fragOutputKey.attachmentCount = 8;
				req.fragOutputKey.attachments[0].colorWriteMask = 0x7u;
				req.fragOutputKey.attachments[0].blendEnable = VK_FALSE;
				req.fragOutputKey.useAttachmentFeedbackLoop = useFeedbackLoop;
				req.fragOutputKey.renderPassKey = rpKey;

				const GplLinkResult fastRes = gplCache.CompileAndLink(req);
				EXPECT_TRUE(fastRes.status == GplLinkStatus::LinkedFast);
				EXPECT_EQ(fastRes.lastVkResult, VK_SUCCESS);
				EXPECT_NE(fastRes.pipeline, VK_NULL_HANDLE);
				if (fastRes.pipeline != VK_NULL_HANDLE)
					realPipelines.push_back(fastRes.pipeline);
			}

			const GplCacheStats hwStats = gplCache.GetStats();
			EXPECT_EQ(hwStats.preRasterizationCount, 2u);
			EXPECT_EQ(hwStats.fragmentShaderCount, 2u);
			EXPECT_EQ(hwStats.linksSucceeded, 17ull);
			EXPECT_EQ(hwStats.linksFailed, 0ull);
			EXPECT_TRUE(fastLinkCount >= 12ull);

			for (VkPipeline p : realPipelines)
				realDispatch.destroyPipeline(dev, p, nullptr);
			gplCache.Shutdown();
			for (int v = 0; v < 2; ++v)
				for (int f = 0; f < 2; ++f)
					realDispatch.destroyPipelineLayout(dev, unionLayouts[v][f], nullptr);
			for (int i = 0; i < 2; ++i)
			{
				realDispatch.destroyDescriptorSetLayout(dev, vsDsls[i], nullptr);
				realDispatch.destroyDescriptorSetLayout(dev, fsDsls[i], nullptr);
				pDestroyShaderModule(dev, vsMods[i], nullptr);
				pDestroyShaderModule(dev, fsMods[i], nullptr);
			}
			realDispatch.destroyRenderPass(dev, finalRp, nullptr);
			pDestroyPipelineCache(dev, plCache, nullptr);
			pDestroyDevice(dev, nullptr);

			++testedGplDevices;
			const uint64_t avgUs = fastLinkCount ? (fastLinkTotalUs / fastLinkCount) : 0ull;
			std::printf("  [HW-GPL] %s: 17 real pipelines linked from 2 PreRast + 2 FragShader libs (avg fast-link=%llu us, cacheCtrl=%d depthClip=%d robust=%d fbLoop=%d)\n",
				props2.properties.deviceName,
				static_cast<unsigned long long>(avgUs),
				useCacheCtrl ? 1 : 0,
				hasDepthClip ? 1 : 0,
				useRobust ? 1 : 0,
				useFeedbackLoop ? 1 : 0);
		}

		pDestroyInstance(instance, nullptr);
#if defined(_WIN32)
		FreeLibrary(vkMod);
#else
		dlclose(vkMod);
#endif
		std::printf("[PASS] Suite 6: Real headless Vulkan hardware tests (gplDevices=%u, fallbackDevices=%u)\n",
			testedGplDevices, testedFallbackDevices);
	}
} // namespace

int main()
{
	TestCapabilityMatrix();
	TestKeysAndCanonicalization();
	TestMockCombinatorialReuseAndAsyncProbe();
	TestBoundedEvictionAndConcurrency();
	TestVulkanShaderObsCounters();
	TestRealHeadlessVulkanHardware();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanGplTest FAILED with %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanGplTest ALL SUITES PASSED\n");
	return 0;
}
