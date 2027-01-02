#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineLibraryCache.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"

#include <chrono>
#include <shared_mutex>
#include <thread>
#include <vector>

GplRenderPassHandle::~GplRenderPassHandle()
{
	if (device != VK_NULL_HANDLE && renderPass != VK_NULL_HANDLE)
		vkDestroyRenderPass(device, renderPass, nullptr);
}

GplDescriptorSetLayoutHandle::~GplDescriptorSetLayoutHandle()
{
	if (device != VK_NULL_HANDLE && layout != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(device, layout, nullptr);
}

GplPipelineLayoutHandle::~GplPipelineLayoutHandle()
{
	if (device != VK_NULL_HANDLE && layout != VK_NULL_HANDLE)
		vkDestroyPipelineLayout(device, layout, nullptr);
}

GplLibraryHandle::~GplLibraryHandle()
{
	if (device != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE)
		vkDestroyPipeline(device, pipeline, nullptr);
}

VulkanPipelineLibraryCache::VulkanPipelineLibraryCache(
	VkDevice device,
	bool independentInterpolationDecoration,
	bool useAttachmentFeedbackLoop,
	size_t maxVertexInputLibs,
	size_t maxPreRastLibs,
	size_t maxFragShaderLibs,
	size_t maxFragOutputLibs)
	: m_device(device)
	, m_independentInterpolationDecoration(independentInterpolationDecoration)
	, m_useAttachmentFeedbackLoop(useAttachmentFeedbackLoop)
	, m_viCache(maxVertexInputLibs)
	, m_preRastCache(maxPreRastLibs)
	, m_fragShaderCache(maxFragShaderLibs)
	, m_fragOutputCache(maxFragOutputLibs)
{}

VulkanPipelineLibraryCache::~VulkanPipelineLibraryCache()
{
	Shutdown();
}

void VulkanPipelineLibraryCache::Shutdown()
{
	// Block until every in-flight library/link call has unwound so cached Vulkan
	// handles and m_device are never destroyed while another thread is inside the driver.
	const bool firstShutdown = m_activeCallBarrier.BeginShutdownAndWait(
		std::chrono::seconds(2),
		[](uint32_t remaining) {
			cemuLog_log(LogType::Force,
				"Vulkan-GPL: Shutdown waiting for {} in-flight pipeline library call(s) to finish",
				remaining);
		});

	if (firstShutdown && !m_summaryLogged.exchange(true, std::memory_order_acq_rel))
	{
		const StatsSnapshot s = GetStats();
		cemuLog_log(LogType::Force,
			"[VulkanGpl] Session summary: fastLinks={} ltoCacheHits={} ltoCompiled={} monFallbacks={} viHit={} viMiss={} preRastHit={} preRastMiss={} fragHit={} fragMiss={} fragOutHit={} fragOutMiss={} evictions={}",
			s.fastLinks,
			s.ltoCacheHits,
			s.ltoCompiled,
			s.monolithicFallbacks,
			s.viHits,
			s.viMisses,
			s.preRastHits,
			s.preRastMisses,
			s.fragShaderHits,
			s.fragShaderMisses,
			s.fragOutputHits,
			s.fragOutputMisses,
			s.evictions);
	}

	// Drain libraries first so all VkPipelines are destroyed before any canonical
	// VkPipelineLayout, VkDescriptorSetLayout, or VkRenderPass.
	std::vector<std::shared_ptr<GplLibraryHandle>> viDrained;
	{
		std::lock_guard lock(m_viMutex);
		viDrained = m_viCache.Clear();
	}
	viDrained.clear();

	std::vector<std::shared_ptr<GplLibraryHandle>> preRastDrained;
	{
		std::lock_guard lock(m_preRastMutex);
		preRastDrained = m_preRastCache.Clear();
	}
	preRastDrained.clear();

	std::vector<std::shared_ptr<GplLibraryHandle>> fragShaderDrained;
	{
		std::lock_guard lock(m_fragShaderMutex);
		fragShaderDrained = m_fragShaderCache.Clear();
	}
	fragShaderDrained.clear();

	std::vector<std::shared_ptr<GplLibraryHandle>> fragOutputDrained;
	{
		std::lock_guard lock(m_fragOutputMutex);
		fragOutputDrained = m_fragOutputCache.Clear();
	}
	fragOutputDrained.clear();

	// Destroy pipeline layouts before descriptor set layouts and render passes.
	{
		std::unordered_map<VulkanGpl::PipelineLayoutKey, std::shared_ptr<GplPipelineLayoutHandle>, VulkanGpl::PipelineLayoutKey::Hash> plDrained;
		{
			std::lock_guard lock(m_pipelineLayoutMutex);
			plDrained.swap(m_pipelineLayouts);
		}
	}
	{
		std::unordered_map<VulkanGpl::DescriptorSetLayoutKey, std::shared_ptr<GplDescriptorSetLayoutHandle>, VulkanGpl::DescriptorSetLayoutKey::Hash> dslDrained;
		{
			std::lock_guard lock(m_dslMutex);
			dslDrained.swap(m_descriptorSetLayouts);
		}
	}
	{
		std::unordered_map<VulkanGpl::RenderPassKey, std::shared_ptr<GplRenderPassHandle>, VulkanGpl::RenderPassKey::Hash> rpDrained;
		{
			std::lock_guard lock(m_renderPassMutex);
			rpDrained.swap(m_renderPasses);
		}
	}
}

VulkanPipelineLibraryCache::StatsSnapshot VulkanPipelineLibraryCache::GetStats() const noexcept
{
	StatsSnapshot s{};
	s.viHits = m_viHits.load(std::memory_order_relaxed);
	s.viMisses = m_viMisses.load(std::memory_order_relaxed);
	s.preRastHits = m_preRastHits.load(std::memory_order_relaxed);
	s.preRastMisses = m_preRastMisses.load(std::memory_order_relaxed);
	s.fragShaderHits = m_fragShaderHits.load(std::memory_order_relaxed);
	s.fragShaderMisses = m_fragShaderMisses.load(std::memory_order_relaxed);
	s.fragOutputHits = m_fragOutputHits.load(std::memory_order_relaxed);
	s.fragOutputMisses = m_fragOutputMisses.load(std::memory_order_relaxed);
	s.fastLinks = m_fastLinks.load(std::memory_order_relaxed);
	s.ltoCacheHits = m_ltoCacheHits.load(std::memory_order_relaxed);
	s.ltoCompiled = m_ltoCompiled.load(std::memory_order_relaxed);
	s.monolithicFallbacks = m_monolithicFallbacks.load(std::memory_order_relaxed);
	{
		std::lock_guard lock(m_viMutex);
		s.evictions += m_viCache.EvictionCount();
	}
	{
		std::lock_guard lock(m_preRastMutex);
		s.evictions += m_preRastCache.EvictionCount();
	}
	{
		std::lock_guard lock(m_fragShaderMutex);
		s.evictions += m_fragShaderCache.EvictionCount();
	}
	{
		std::lock_guard lock(m_fragOutputMutex);
		s.evictions += m_fragOutputCache.EvictionCount();
	}
	return s;
}

VkResult VulkanPipelineLibraryCache::CreateGraphicsPipelineWithRetry(
	VulkanRenderer* vkRenderer,
	const VkGraphicsPipelineCreateInfo& createInfo,
	VkPipeline& outPipeline)
{
	outPipeline = VK_NULL_HANDLE;
	VkResult result = VK_ERROR_UNKNOWN;
	for (uint8_t retryCount = 0; retryCount < 3; ++retryCount)
	{
		std::shared_lock lock(vkRenderer->m_pipeline_cache_save_mutex);
		result = vkCreateGraphicsPipelines(
			m_device,
			vkRenderer->m_pipeline_cache,
			1,
			&createInfo,
			nullptr,
			&outPipeline);
		lock.unlock();
		if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
			break;
	}
	if (result == VK_ERROR_DEVICE_LOST && vkRenderer)
		vkRenderer->NotifyDeviceLost("VulkanPipelineLibraryCache::CreateGraphicsPipelineWithRetry");
	if (result != VK_SUCCESS && result != VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT)
		VulkanShaderObs::RecordPipelineCreateFailure();
	return result;
}

std::shared_ptr<GplRenderPassHandle> VulkanPipelineLibraryCache::GetOrCreateRenderPass(const VulkanGpl::RenderPassKey& key)
{
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE)
		return {};

	{
		std::lock_guard lock(m_renderPassMutex);
		auto it = m_renderPasses.find(key);
		if (it != m_renderPasses.end())
			return it->second;
	}

	const VkImageLayout attachmentLayout = key.useAttachmentFeedbackLoop
		? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
		: VK_IMAGE_LAYOUT_GENERAL;

	std::vector<VkAttachmentDescription> attachments;
	attachments.reserve(9);
	std::array<VkAttachmentReference, 8> colorRefs{};
	for (uint32_t i = 0; i < 8; ++i)
	{
		if (key.colorFormats[i] == VK_FORMAT_UNDEFINED)
		{
			colorRefs[i].attachment = VK_ATTACHMENT_UNUSED;
			colorRefs[i].layout = VK_IMAGE_LAYOUT_UNDEFINED;
			continue;
		}
		colorRefs[i].attachment = static_cast<uint32_t>(attachments.size());
		colorRefs[i].layout = attachmentLayout;

		VkAttachmentDescription desc{};
		desc.format = key.colorFormats[i];
		desc.samples = VK_SAMPLE_COUNT_1_BIT;
		desc.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		desc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		desc.initialLayout = attachmentLayout;
		desc.finalLayout = attachmentLayout;
		attachments.push_back(desc);
	}

	VkAttachmentReference depthRef{};
	if (key.depthFormat == VK_FORMAT_UNDEFINED)
	{
		depthRef.attachment = VK_ATTACHMENT_UNUSED;
		depthRef.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	}
	else
	{
		depthRef.attachment = static_cast<uint32_t>(attachments.size());
		depthRef.layout = attachmentLayout;

		VkAttachmentDescription desc{};
		desc.format = key.depthFormat;
		desc.samples = VK_SAMPLE_COUNT_1_BIT;
		desc.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		desc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		desc.initialLayout = attachmentLayout;
		desc.finalLayout = attachmentLayout;
		attachments.push_back(desc);
	}

	VkSubpassDescription subpass{};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = std::min<uint32_t>(key.colorAttachmentCount, 8u);
	subpass.pColorAttachments = colorRefs.data();
	subpass.inputAttachmentCount = 0;
	subpass.pInputAttachments = nullptr;
	subpass.pDepthStencilAttachment = &depthRef;

	VkRenderPassCreateInfo rpInfo{};
	rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
	rpInfo.pAttachments = attachments.data();
	rpInfo.subpassCount = 1;
	rpInfo.pSubpasses = &subpass;

	VkSubpassDependency feedbackLoopDependency{};
	if (key.useAttachmentFeedbackLoop)
	{
		feedbackLoopDependency.srcSubpass = 0;
		feedbackLoopDependency.dstSubpass = 0;
		feedbackLoopDependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackLoopDependency.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackLoopDependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackLoopDependency.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackLoopDependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT;
		rpInfo.pDependencies = &feedbackLoopDependency;
		rpInfo.dependencyCount = 1;
	}

	VkRenderPass rp = VK_NULL_HANDLE;
	if (vkCreateRenderPass(m_device, &rpInfo, nullptr, &rp) != VK_SUCCESS || rp == VK_NULL_HANDLE)
		return {};

	auto candidate = std::make_shared<GplRenderPassHandle>(
		m_device, rp, m_nextObjectId.fetch_add(1, std::memory_order_relaxed));

	std::lock_guard lock(m_renderPassMutex);
	if (IsShuttingDown())
		return {};
	auto [it, inserted] = m_renderPasses.emplace(key, candidate);
	return it->second;
}

std::shared_ptr<GplDescriptorSetLayoutHandle> VulkanPipelineLibraryCache::GetOrCreateDescriptorSetLayout(
	const VulkanGpl::DescriptorSetLayoutKey& key)
{
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE)
		return {};

	{
		std::lock_guard lock(m_dslMutex);
		auto it = m_descriptorSetLayouts.find(key);
		if (it != m_descriptorSetLayouts.end())
			return it->second;
	}

	std::vector<VkDescriptorSetLayoutBinding> vkBindings;
	vkBindings.reserve(key.bindings.size());
	for (const auto& b : key.bindings)
	{
		VkDescriptorSetLayoutBinding entry{};
		entry.binding = b.binding;
		entry.descriptorType = b.descriptorType;
		entry.descriptorCount = b.descriptorCount;
		entry.stageFlags = b.stageFlags;
		entry.pImmutableSamplers = nullptr;
		vkBindings.push_back(entry);
	}

	VkDescriptorSetLayoutCreateInfo dslInfo{};
	dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	dslInfo.bindingCount = static_cast<uint32_t>(vkBindings.size());
	dslInfo.pBindings = vkBindings.empty() ? nullptr : vkBindings.data();

	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	if (vkCreateDescriptorSetLayout(m_device, &dslInfo, nullptr, &dsl) != VK_SUCCESS || dsl == VK_NULL_HANDLE)
		return {};

	auto candidate = std::make_shared<GplDescriptorSetLayoutHandle>(
		m_device, dsl, m_nextObjectId.fetch_add(1, std::memory_order_relaxed));

	std::lock_guard lock(m_dslMutex);
	if (IsShuttingDown())
		return {};
	auto [it, inserted] = m_descriptorSetLayouts.emplace(key, candidate);
	return it->second;
}

std::shared_ptr<GplPipelineLayoutHandle> VulkanPipelineLibraryCache::GetOrCreatePipelineLayout(
	VkPipelineLayoutCreateFlags flags,
	uint32_t setLayoutCount,
	const std::array<std::shared_ptr<GplDescriptorSetLayoutHandle>, 3>& dsls)
{
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE || setLayoutCount > 3u)
		return {};

	VulkanGpl::PipelineLayoutKey key{};
	key.flags = flags;
	key.setLayoutCount = setLayoutCount;
	std::array<VkDescriptorSetLayout, 3> rawDsls = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
	for (uint32_t i = 0; i < setLayoutCount; ++i)
	{
		if (dsls[i])
		{
			key.setLayoutIds[i] = dsls[i]->id;
			rawDsls[i] = dsls[i]->layout;
		}
	}

	{
		std::lock_guard lock(m_pipelineLayoutMutex);
		auto it = m_pipelineLayouts.find(key);
		if (it != m_pipelineLayouts.end())
			return it->second;
	}

	VkPipelineLayoutCreateInfo plInfo{};
	plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plInfo.flags = flags;
	plInfo.setLayoutCount = setLayoutCount;
	plInfo.pSetLayouts = setLayoutCount > 0 ? rawDsls.data() : nullptr;
	plInfo.pushConstantRangeCount = 0;
	plInfo.pPushConstantRanges = nullptr;

	VkPipelineLayout pl = VK_NULL_HANDLE;
	if (vkCreatePipelineLayout(m_device, &plInfo, nullptr, &pl) != VK_SUCCESS || pl == VK_NULL_HANDLE)
		return {};

	auto candidate = std::make_shared<GplPipelineLayoutHandle>(
		m_device, pl, m_nextObjectId.fetch_add(1, std::memory_order_relaxed), dsls);

	std::lock_guard lock(m_pipelineLayoutMutex);
	if (IsShuttingDown())
		return {};
	auto [it, inserted] = m_pipelineLayouts.emplace(key, candidate);
	return it->second;
}

VulkanPipelineLibraryCache::AcquisitionResult VulkanPipelineLibraryCache::GetOrCreateVertexInputLibrary(
	const VulkanGpl::VertexInputKey& key,
	const VkPipelineVertexInputStateCreateInfo& vi,
	const VkPipelineInputAssemblyStateCreateInfo& ia,
	bool failOnCompileRequired,
	VulkanRenderer* vkRenderer)
{
	AcquisitionResult out{};
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE)
	{
		out.vkResult = VK_ERROR_DEVICE_LOST;
		return out;
	}

	{
		std::lock_guard lock(m_viMutex);
		if (auto hit = m_viCache.Find(key))
		{
			m_viHits.fetch_add(1, std::memory_order_relaxed);
			out.handle = std::move(*hit);
			out.vkResult = VK_SUCCESS;
			out.cacheHit = true;
			return out;
		}
	}

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = &libInfo;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
	if (failOnCompileRequired && vkRenderer->m_featureControl.deviceExtensions.pipeline_creation_cache_control)
		pipeInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	pipeInfo.pVertexInputState = &vi;
	pipeInfo.pInputAssemblyState = &ia;

	VkPipeline pipe = VK_NULL_HANDLE;
	out.vkResult = CreateGraphicsPipelineWithRetry(vkRenderer, pipeInfo, pipe);
	if (out.vkResult != VK_SUCCESS || pipe == VK_NULL_HANDLE)
		return out;

	m_viMisses.fetch_add(1, std::memory_order_relaxed);
	auto candidate = std::make_shared<GplLibraryHandle>(m_device, pipe);

	std::vector<std::shared_ptr<GplLibraryHandle>> evicted;
	{
		std::lock_guard lock(m_viMutex);
		if (IsShuttingDown())
		{
			out.vkResult = VK_ERROR_DEVICE_LOST;
			return out;
		}
		auto inserted = m_viCache.GetOrInsert(key, std::move(candidate));
		out.handle = std::move(inserted.stored);
		evicted = std::move(inserted.evicted);
	}
	// Destroy evicted pipelines outside lock.
	evicted.clear();
	return out;
}

VulkanPipelineLibraryCache::AcquisitionResult VulkanPipelineLibraryCache::GetOrCreatePreRasterizationLibrary(
	const VulkanGpl::PreRasterizationKey& key,
	const VkPipelineShaderStageCreateInfo* stages,
	uint32_t stageCount,
	const VkPipelineViewportStateCreateInfo& viewport,
	const VkPipelineRasterizationStateCreateInfo& rast,
	const std::shared_ptr<GplPipelineLayoutHandle>& layout,
	const std::shared_ptr<GplRenderPassHandle>& renderPass,
	bool dynamicDepthBias,
	bool dynamicAttachmentFeedbackLoop,
	bool robustBufferAccess,
	bool failOnCompileRequired,
	VulkanRenderer* vkRenderer)
{
	AcquisitionResult out{};
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE || !layout || !renderPass || !stages || stageCount == 0)
	{
		out.vkResult = VK_ERROR_INITIALIZATION_FAILED;
		return out;
	}

	{
		std::lock_guard lock(m_preRastMutex);
		if (auto hit = m_preRastCache.Find(key))
		{
			m_preRastHits.fetch_add(1, std::memory_order_relaxed);
			out.handle = std::move(*hit);
			out.vkResult = VK_SUCCESS;
			out.cacheHit = true;
			return out;
		}
	}

	const auto dynStates = VulkanGpl::BuildPreRastDynamicStates(dynamicDepthBias, dynamicAttachmentFeedbackLoop);
	VkPipelineDynamicStateCreateInfo dynStateInfo{};
	dynStateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynStateInfo.dynamicStateCount = dynStates.count;
	dynStateInfo.pDynamicStates = dynStates.states.data();

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;

	const bool appliedFailOnCompile = failOnCompileRequired &&
		vkRenderer->m_featureControl.deviceExtensions.pipeline_creation_cache_control;

	void* nextPtr = &libInfo;
	VkPipelineRobustnessCreateInfoEXT robustnessInfo{};
	if (robustBufferAccess && vkRenderer->m_featureControl.deviceExtensions.pipeline_robustness)
	{
		robustnessInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
		robustnessInfo.storageBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustnessInfo.uniformBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustnessInfo.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT;
		robustnessInfo.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
		robustnessInfo.pNext = nextPtr;
		nextPtr = &robustnessInfo;
	}

	VkPipelineCreationFeedbackCreateInfoEXT feedbackCreateInfo{};
	VkPipelineCreationFeedbackEXT creationFeedback{};
	std::array<VkPipelineCreationFeedbackEXT, 2> stageFeedbacks{};
	const uint32_t feedbackStageCount = std::min<uint32_t>(stageCount, static_cast<uint32_t>(stageFeedbacks.size()));
	const bool feedbackAttached = !appliedFailOnCompile &&
		vkRenderer->m_featureControl.deviceExtensions.pipeline_feedback;
	if (feedbackAttached)
	{
		feedbackCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO_EXT;
		feedbackCreateInfo.pPipelineCreationFeedback = &creationFeedback;
		feedbackCreateInfo.pipelineStageCreationFeedbackCount = feedbackStageCount;
		feedbackCreateInfo.pPipelineStageCreationFeedbacks = feedbackStageCount > 0 ? stageFeedbacks.data() : nullptr;
		feedbackCreateInfo.pNext = nextPtr;
		nextPtr = &feedbackCreateInfo;
	}

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = nextPtr;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
	if (appliedFailOnCompile)
		pipeInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	pipeInfo.stageCount = stageCount;
	pipeInfo.pStages = stages;
	pipeInfo.pViewportState = &viewport;
	pipeInfo.pRasterizationState = &rast;
	pipeInfo.pDynamicState = &dynStateInfo;
	pipeInfo.layout = layout->layout;
	pipeInfo.renderPass = renderPass->renderPass;
	pipeInfo.subpass = key.subpass;

	VkPipeline pipe = VK_NULL_HANDLE;
	out.vkResult = CreateGraphicsPipelineWithRetry(vkRenderer, pipeInfo, pipe);
	if (out.vkResult != VK_SUCCESS || pipe == VK_NULL_HANDLE)
		return out;

	out.compiledShader = VulkanGpl::ClassifySubLibraryCompiledShader(
		false, appliedFailOnCompile, feedbackAttached, creationFeedback.flags);
	if (out.compiledShader && feedbackAttached &&
		(creationFeedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT) != 0)
	{
		out.compileDurationNs = creationFeedback.duration;
	}

	m_preRastMisses.fetch_add(1, std::memory_order_relaxed);
	auto candidate = std::make_shared<GplLibraryHandle>(m_device, pipe, renderPass, layout);

	std::vector<std::shared_ptr<GplLibraryHandle>> evicted;
	{
		std::lock_guard lock(m_preRastMutex);
		if (IsShuttingDown())
		{
			out.vkResult = VK_ERROR_DEVICE_LOST;
			return out;
		}
		auto inserted = m_preRastCache.GetOrInsert(key, std::move(candidate));
		out.handle = std::move(inserted.stored);
		evicted = std::move(inserted.evicted);
	}
	evicted.clear();
	return out;
}

VulkanPipelineLibraryCache::AcquisitionResult VulkanPipelineLibraryCache::GetOrCreateFragmentShaderLibrary(
	const VulkanGpl::FragmentShaderKey& key,
	const VkPipelineShaderStageCreateInfo& fragStage,
	const VkPipelineDepthStencilStateCreateInfo& depthStencil,
	const VkPipelineMultisampleStateCreateInfo& multisample,
	const std::shared_ptr<GplPipelineLayoutHandle>& layout,
	const std::shared_ptr<GplRenderPassHandle>& renderPass,
	bool dynamicAttachmentFeedbackLoop,
	bool robustBufferAccess,
	bool failOnCompileRequired,
	VulkanRenderer* vkRenderer)
{
	AcquisitionResult out{};
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE || !layout || !renderPass)
	{
		out.vkResult = VK_ERROR_INITIALIZATION_FAILED;
		return out;
	}

	{
		std::lock_guard lock(m_fragShaderMutex);
		if (auto hit = m_fragShaderCache.Find(key))
		{
			m_fragShaderHits.fetch_add(1, std::memory_order_relaxed);
			out.handle = std::move(*hit);
			out.vkResult = VK_SUCCESS;
			out.cacheHit = true;
			return out;
		}
	}

	const auto dynStates = VulkanGpl::BuildFragShaderDynamicStates(dynamicAttachmentFeedbackLoop);
	VkPipelineDynamicStateCreateInfo dynStateInfo{};
	dynStateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynStateInfo.dynamicStateCount = dynStates.count;
	dynStateInfo.pDynamicStates = dynStates.count > 0 ? dynStates.states.data() : nullptr;

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;

	const bool appliedFailOnCompile = failOnCompileRequired &&
		vkRenderer->m_featureControl.deviceExtensions.pipeline_creation_cache_control;

	void* nextPtr = &libInfo;
	VkPipelineRobustnessCreateInfoEXT robustnessInfo{};
	if (robustBufferAccess && vkRenderer->m_featureControl.deviceExtensions.pipeline_robustness)
	{
		robustnessInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
		robustnessInfo.storageBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustnessInfo.uniformBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustnessInfo.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT;
		robustnessInfo.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
		robustnessInfo.pNext = nextPtr;
		nextPtr = &robustnessInfo;
	}

	VkPipelineCreationFeedbackCreateInfoEXT feedbackCreateInfo{};
	VkPipelineCreationFeedbackEXT creationFeedback{};
	VkPipelineCreationFeedbackEXT stageFeedback{};
	const bool feedbackAttached = !appliedFailOnCompile &&
		vkRenderer->m_featureControl.deviceExtensions.pipeline_feedback;
	if (feedbackAttached)
	{
		feedbackCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO_EXT;
		feedbackCreateInfo.pPipelineCreationFeedback = &creationFeedback;
		feedbackCreateInfo.pipelineStageCreationFeedbackCount = 1;
		feedbackCreateInfo.pPipelineStageCreationFeedbacks = &stageFeedback;
		feedbackCreateInfo.pNext = nextPtr;
		nextPtr = &feedbackCreateInfo;
	}

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = nextPtr;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
	if (appliedFailOnCompile)
		pipeInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	pipeInfo.stageCount = 1;
	pipeInfo.pStages = &fragStage;
	pipeInfo.pDepthStencilState = &depthStencil;
	pipeInfo.pMultisampleState = &multisample;
	pipeInfo.pDynamicState = dynStates.count > 0 ? &dynStateInfo : nullptr;
	pipeInfo.layout = layout->layout;
	pipeInfo.renderPass = renderPass->renderPass;
	pipeInfo.subpass = key.subpass;

	VkPipeline pipe = VK_NULL_HANDLE;
	out.vkResult = CreateGraphicsPipelineWithRetry(vkRenderer, pipeInfo, pipe);
	if (out.vkResult != VK_SUCCESS || pipe == VK_NULL_HANDLE)
		return out;

	out.compiledShader = VulkanGpl::ClassifySubLibraryCompiledShader(
		false, appliedFailOnCompile, feedbackAttached, creationFeedback.flags);
	if (out.compiledShader && feedbackAttached &&
		(creationFeedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT) != 0)
	{
		out.compileDurationNs = creationFeedback.duration;
	}

	m_fragShaderMisses.fetch_add(1, std::memory_order_relaxed);
	auto candidate = std::make_shared<GplLibraryHandle>(m_device, pipe, renderPass, layout);

	std::vector<std::shared_ptr<GplLibraryHandle>> evicted;
	{
		std::lock_guard lock(m_fragShaderMutex);
		if (IsShuttingDown())
		{
			out.vkResult = VK_ERROR_DEVICE_LOST;
			return out;
		}
		auto inserted = m_fragShaderCache.GetOrInsert(key, std::move(candidate));
		out.handle = std::move(inserted.stored);
		evicted = std::move(inserted.evicted);
	}
	evicted.clear();
	return out;
}

VulkanPipelineLibraryCache::AcquisitionResult VulkanPipelineLibraryCache::GetOrCreateFragmentOutputLibrary(
	const VulkanGpl::FragmentOutputKey& key,
	const VkPipelineColorBlendStateCreateInfo& colorBlend,
	const VkPipelineMultisampleStateCreateInfo& multisample,
	const std::shared_ptr<GplRenderPassHandle>& renderPass,
	bool dynamicBlendConstants,
	bool dynamicAttachmentFeedbackLoop,
	bool failOnCompileRequired,
	VulkanRenderer* vkRenderer)
{
	AcquisitionResult out{};
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE || !renderPass)
	{
		out.vkResult = VK_ERROR_INITIALIZATION_FAILED;
		return out;
	}

	{
		std::lock_guard lock(m_fragOutputMutex);
		if (auto hit = m_fragOutputCache.Find(key))
		{
			m_fragOutputHits.fetch_add(1, std::memory_order_relaxed);
			out.handle = std::move(*hit);
			out.vkResult = VK_SUCCESS;
			out.cacheHit = true;
			return out;
		}
	}

	const auto dynStates = VulkanGpl::BuildFragOutputDynamicStates(dynamicBlendConstants, dynamicAttachmentFeedbackLoop);
	VkPipelineDynamicStateCreateInfo dynStateInfo{};
	dynStateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynStateInfo.dynamicStateCount = dynStates.count;
	dynStateInfo.pDynamicStates = dynStates.count > 0 ? dynStates.states.data() : nullptr;

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = &libInfo;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
	if (failOnCompileRequired && vkRenderer->m_featureControl.deviceExtensions.pipeline_creation_cache_control)
		pipeInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	pipeInfo.pColorBlendState = &colorBlend;
	pipeInfo.pMultisampleState = &multisample;
	pipeInfo.pDynamicState = dynStates.count > 0 ? &dynStateInfo : nullptr;
	pipeInfo.renderPass = renderPass->renderPass;
	pipeInfo.subpass = key.subpass;

	VkPipeline pipe = VK_NULL_HANDLE;
	out.vkResult = CreateGraphicsPipelineWithRetry(vkRenderer, pipeInfo, pipe);
	if (out.vkResult != VK_SUCCESS || pipe == VK_NULL_HANDLE)
		return out;

	m_fragOutputMisses.fetch_add(1, std::memory_order_relaxed);
	auto candidate = std::make_shared<GplLibraryHandle>(m_device, pipe, renderPass);

	std::vector<std::shared_ptr<GplLibraryHandle>> evicted;
	{
		std::lock_guard lock(m_fragOutputMutex);
		if (IsShuttingDown())
		{
			out.vkResult = VK_ERROR_DEVICE_LOST;
			return out;
		}
		auto inserted = m_fragOutputCache.GetOrInsert(key, std::move(candidate));
		out.handle = std::move(inserted.stored);
		evicted = std::move(inserted.evicted);
	}
	evicted.clear();
	return out;
}

VkResult VulkanPipelineLibraryCache::LinkLibraries(
	const std::shared_ptr<GplLibraryHandle>* libs,
	uint32_t libCount,
	VkPipelineLayout layout,
	VkRenderPass renderPass,
	uint32_t subpass,
	bool linkTimeOptimization,
	bool failOnCompileRequired,
	VkPipelineCreationFeedbackCreateInfoEXT* feedbackInfo,
	VulkanRenderer* vkRenderer,
	VkPipeline& outPipeline)
{
	outPipeline = VK_NULL_HANDLE;
	ActiveCallGuard guard(this);
	if (!guard.active || m_device == VK_NULL_HANDLE || !libs)
		return VK_ERROR_INITIALIZATION_FAILED;

	std::array<VkPipeline, 4> rawLibs{};
	bool allLibsNonNull = (libCount > 0u && libCount <= 4u);
	for (uint32_t i = 0; i < libCount && allLibsNonNull; ++i)
	{
		if (!libs[i] || libs[i]->pipeline == VK_NULL_HANDLE)
		{
			allLibsNonNull = false;
			break;
		}
		rawLibs[i] = libs[i]->pipeline;
	}
	if (!VulkanGpl::ValidateLinkLibrariesInputs(libCount, allLibsNonNull, layout, renderPass))
		return VK_ERROR_INITIALIZATION_FAILED;

	VkPipelineLibraryCreateInfoKHR libraryInfo{};
	libraryInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
	libraryInfo.libraryCount = libCount;
	libraryInfo.pLibraries = rawLibs.data();
	libraryInfo.pNext = feedbackInfo;

	VkGraphicsPipelineCreateInfo linkInfo{};
	linkInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	linkInfo.pNext = &libraryInfo;
	linkInfo.flags = 0;
	if (linkTimeOptimization)
		linkInfo.flags |= VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
	if (failOnCompileRequired && vkRenderer->m_featureControl.deviceExtensions.pipeline_creation_cache_control)
		linkInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	linkInfo.layout = layout;
	linkInfo.renderPass = renderPass;
	linkInfo.subpass = subpass;

	return CreateGraphicsPipelineWithRetry(vkRenderer, linkInfo, outPipeline);
}
