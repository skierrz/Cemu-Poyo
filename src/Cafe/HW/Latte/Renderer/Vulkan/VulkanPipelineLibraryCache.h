#pragma once

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineLibrary.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

class VulkanRenderer;

struct GplRenderPassHandle
{
	VkDevice device = VK_NULL_HANDLE;
	VkRenderPass renderPass = VK_NULL_HANDLE;
	uint64_t id = 0;

	GplRenderPassHandle(VkDevice dev, VkRenderPass rp, uint64_t uniqueId) noexcept
		: device(dev), renderPass(rp), id(uniqueId)
	{}
	GplRenderPassHandle(const GplRenderPassHandle&) = delete;
	GplRenderPassHandle& operator=(const GplRenderPassHandle&) = delete;
	~GplRenderPassHandle();
};

struct GplDescriptorSetLayoutHandle
{
	VkDevice device = VK_NULL_HANDLE;
	VkDescriptorSetLayout layout = VK_NULL_HANDLE;
	uint64_t id = 0;

	GplDescriptorSetLayoutHandle(VkDevice dev, VkDescriptorSetLayout dsl, uint64_t uniqueId) noexcept
		: device(dev), layout(dsl), id(uniqueId)
	{}
	GplDescriptorSetLayoutHandle(const GplDescriptorSetLayoutHandle&) = delete;
	GplDescriptorSetLayoutHandle& operator=(const GplDescriptorSetLayoutHandle&) = delete;
	~GplDescriptorSetLayoutHandle();
};

struct GplPipelineLayoutHandle
{
	VkDevice device = VK_NULL_HANDLE;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	uint64_t id = 0;
	// Destroyed after vkDestroyPipelineLayout runs in ~GplPipelineLayoutHandle().
	std::array<std::shared_ptr<GplDescriptorSetLayoutHandle>, 3> dslKeepAlive{};

	GplPipelineLayoutHandle(
		VkDevice dev,
		VkPipelineLayout pl,
		uint64_t uniqueId,
		std::array<std::shared_ptr<GplDescriptorSetLayoutHandle>, 3> dsls) noexcept
		: device(dev), layout(pl), id(uniqueId), dslKeepAlive(std::move(dsls))
	{}
	GplPipelineLayoutHandle(const GplPipelineLayoutHandle&) = delete;
	GplPipelineLayoutHandle& operator=(const GplPipelineLayoutHandle&) = delete;
	~GplPipelineLayoutHandle();
};

struct GplLibraryHandle
{
	VkDevice device = VK_NULL_HANDLE;
	VkPipeline pipeline = VK_NULL_HANDLE;
	// Destroyed in reverse declaration order after vkDestroyPipeline runs in ~GplLibraryHandle().
	std::shared_ptr<GplRenderPassHandle> renderPassKeepAlive{};
	std::shared_ptr<GplPipelineLayoutHandle> layoutKeepAlive{};

	GplLibraryHandle(
		VkDevice dev,
		VkPipeline pipe,
		std::shared_ptr<GplRenderPassHandle> rp = {},
		std::shared_ptr<GplPipelineLayoutHandle> pl = {}) noexcept
		: device(dev), pipeline(pipe), renderPassKeepAlive(std::move(rp)), layoutKeepAlive(std::move(pl))
	{}
	GplLibraryHandle(const GplLibraryHandle&) = delete;
	GplLibraryHandle& operator=(const GplLibraryHandle&) = delete;
	~GplLibraryHandle();
};

class VulkanPipelineLibraryCache
{
public:
	struct AcquisitionResult
	{
		std::shared_ptr<GplLibraryHandle> handle{};
		VkResult vkResult = VK_SUCCESS;
		bool cacheHit = false;
	};

	struct StatsSnapshot
	{
		uint64_t viHits = 0;
		uint64_t viMisses = 0;
		uint64_t preRastHits = 0;
		uint64_t preRastMisses = 0;
		uint64_t fragShaderHits = 0;
		uint64_t fragShaderMisses = 0;
		uint64_t fragOutputHits = 0;
		uint64_t fragOutputMisses = 0;
		uint64_t fastLinks = 0;
		uint64_t ltoCacheHits = 0;
		uint64_t ltoCompiled = 0;
		uint64_t monolithicFallbacks = 0;
		uint64_t evictions = 0;
	};

	VulkanPipelineLibraryCache(
		VkDevice device,
		bool independentInterpolationDecoration,
		bool useAttachmentFeedbackLoop,
		size_t maxVertexInputLibs = VulkanGpl::kDefaultMaxVertexInputLibs,
		size_t maxPreRastLibs = VulkanGpl::kDefaultMaxPreRastLibs,
		size_t maxFragShaderLibs = VulkanGpl::kDefaultMaxFragShaderLibs,
		size_t maxFragOutputLibs = VulkanGpl::kDefaultMaxFragOutputLibs);
	~VulkanPipelineLibraryCache();

	VulkanPipelineLibraryCache(const VulkanPipelineLibraryCache&) = delete;
	VulkanPipelineLibraryCache& operator=(const VulkanPipelineLibraryCache&) = delete;

	void Shutdown();
	bool IsShuttingDown() const noexcept { return m_shuttingDown.load(std::memory_order_acquire); }
	bool HasIndependentInterpolationDecoration() const noexcept { return m_independentInterpolationDecoration; }

	std::shared_ptr<GplRenderPassHandle> GetOrCreateRenderPass(const VulkanGpl::RenderPassKey& key);
	std::shared_ptr<GplDescriptorSetLayoutHandle> GetOrCreateDescriptorSetLayout(const VulkanGpl::DescriptorSetLayoutKey& key);
	std::shared_ptr<GplPipelineLayoutHandle> GetOrCreatePipelineLayout(
		VkPipelineLayoutCreateFlags flags,
		uint32_t setLayoutCount,
		const std::array<std::shared_ptr<GplDescriptorSetLayoutHandle>, 3>& dsls);

	AcquisitionResult GetOrCreateVertexInputLibrary(
		const VulkanGpl::VertexInputKey& key,
		const VkPipelineVertexInputStateCreateInfo& vi,
		const VkPipelineInputAssemblyStateCreateInfo& ia,
		bool failOnCompileRequired,
		VulkanRenderer* vkRenderer);

	AcquisitionResult GetOrCreatePreRasterizationLibrary(
		const VulkanGpl::PreRasterizationKey& key,
		const VkPipelineShaderStageCreateInfo* stages,
		uint32_t stageCount,
		const VkPipelineViewportStateCreateInfo& viewport,
		const VkPipelineRasterizationStateCreateInfo& rast,
		const std::shared_ptr<GplPipelineLayoutHandle>& layout,
		const std::shared_ptr<GplRenderPassHandle>& renderPass,
		bool dynamicDepthBias,
		bool robustBufferAccess,
		bool failOnCompileRequired,
		VulkanRenderer* vkRenderer);

	AcquisitionResult GetOrCreateFragmentShaderLibrary(
		const VulkanGpl::FragmentShaderKey& key,
		const VkPipelineShaderStageCreateInfo& fragStage,
		const VkPipelineDepthStencilStateCreateInfo& depthStencil,
		const VkPipelineMultisampleStateCreateInfo& multisample,
		const std::shared_ptr<GplPipelineLayoutHandle>& layout,
		const std::shared_ptr<GplRenderPassHandle>& renderPass,
		bool robustBufferAccess,
		bool failOnCompileRequired,
		VulkanRenderer* vkRenderer);

	AcquisitionResult GetOrCreateFragmentOutputLibrary(
		const VulkanGpl::FragmentOutputKey& key,
		const VkPipelineColorBlendStateCreateInfo& colorBlend,
		const VkPipelineMultisampleStateCreateInfo& multisample,
		const std::shared_ptr<GplRenderPassHandle>& renderPass,
		bool dynamicBlendConstants,
		bool dynamicAttachmentFeedbackLoop,
		bool failOnCompileRequired,
		VulkanRenderer* vkRenderer);

	VkResult LinkLibraries(
		const std::shared_ptr<GplLibraryHandle>* libs,
		uint32_t libCount,
		VkPipelineLayout layout,
		VkRenderPass renderPass,
		uint32_t subpass,
		bool linkTimeOptimization,
		bool failOnCompileRequired,
		VkPipelineCreationFeedbackCreateInfoEXT* feedbackInfo,
		VulkanRenderer* vkRenderer,
		VkPipeline& outPipeline);

	void RecordFastLink() noexcept { m_fastLinks.fetch_add(1, std::memory_order_relaxed); }
	void RecordLtoCacheHit() noexcept { m_ltoCacheHits.fetch_add(1, std::memory_order_relaxed); }
	void RecordLtoCompiled() noexcept { m_ltoCompiled.fetch_add(1, std::memory_order_relaxed); }
	void RecordMonolithicFallback() noexcept { m_monolithicFallbacks.fetch_add(1, std::memory_order_relaxed); }

	StatsSnapshot GetStats() const noexcept;

private:
	struct ActiveCallGuard
	{
		VulkanPipelineLibraryCache* cache = nullptr;
		bool active = false;

		explicit ActiveCallGuard(VulkanPipelineLibraryCache* c) noexcept
			: cache(c)
		{
			if (cache && !cache->m_shuttingDown.load(std::memory_order_acquire))
			{
				cache->m_activeCalls.fetch_add(1, std::memory_order_acq_rel);
				if (cache->m_shuttingDown.load(std::memory_order_acquire))
				{
					cache->m_activeCalls.fetch_sub(1, std::memory_order_release);
				}
				else
				{
					active = true;
				}
			}
		}

		~ActiveCallGuard()
		{
			if (active && cache)
				cache->m_activeCalls.fetch_sub(1, std::memory_order_release);
		}
	};

	VkResult CreateGraphicsPipelineWithRetry(
		VulkanRenderer* vkRenderer,
		const VkGraphicsPipelineCreateInfo& createInfo,
		VkPipeline& outPipeline);

	VkDevice m_device = VK_NULL_HANDLE;
	bool m_independentInterpolationDecoration = false;
	bool m_useAttachmentFeedbackLoop = false;

	std::atomic<bool> m_shuttingDown{ false };
	std::atomic<bool> m_summaryLogged{ false };
	std::atomic<uint32_t> m_activeCalls{ 0 };
	std::atomic<uint64_t> m_nextObjectId{ 1 };

	// Canonical auxiliary object pools (kept alive via shared_ptr inside libraries).
	mutable std::mutex m_renderPassMutex;
	std::unordered_map<VulkanGpl::RenderPassKey, std::shared_ptr<GplRenderPassHandle>, VulkanGpl::RenderPassKey::Hash> m_renderPasses;

	mutable std::mutex m_dslMutex;
	std::unordered_map<VulkanGpl::DescriptorSetLayoutKey, std::shared_ptr<GplDescriptorSetLayoutHandle>, VulkanGpl::DescriptorSetLayoutKey::Hash> m_descriptorSetLayouts;

	mutable std::mutex m_pipelineLayoutMutex;
	std::unordered_map<VulkanGpl::PipelineLayoutKey, std::shared_ptr<GplPipelineLayoutHandle>, VulkanGpl::PipelineLayoutKey::Hash> m_pipelineLayouts;

	// Four independent sharded bounded LRU caches (one per GPL library subset).
	mutable std::mutex m_viMutex;
	VulkanGpl::BoundedLruCache<VulkanGpl::VertexInputKey, std::shared_ptr<GplLibraryHandle>> m_viCache;

	mutable std::mutex m_preRastMutex;
	VulkanGpl::BoundedLruCache<VulkanGpl::PreRasterizationKey, std::shared_ptr<GplLibraryHandle>> m_preRastCache;

	mutable std::mutex m_fragShaderMutex;
	VulkanGpl::BoundedLruCache<VulkanGpl::FragmentShaderKey, std::shared_ptr<GplLibraryHandle>> m_fragShaderCache;

	mutable std::mutex m_fragOutputMutex;
	VulkanGpl::BoundedLruCache<VulkanGpl::FragmentOutputKey, std::shared_ptr<GplLibraryHandle>> m_fragOutputCache;

	// Session metrics
	std::atomic<uint64_t> m_viHits{ 0 };
	std::atomic<uint64_t> m_viMisses{ 0 };
	std::atomic<uint64_t> m_preRastHits{ 0 };
	std::atomic<uint64_t> m_preRastMisses{ 0 };
	std::atomic<uint64_t> m_fragShaderHits{ 0 };
	std::atomic<uint64_t> m_fragShaderMisses{ 0 };
	std::atomic<uint64_t> m_fragOutputHits{ 0 };
	std::atomic<uint64_t> m_fragOutputMisses{ 0 };
	std::atomic<uint64_t> m_fastLinks{ 0 };
	std::atomic<uint64_t> m_ltoCacheHits{ 0 };
	std::atomic<uint64_t> m_ltoCompiled{ 0 };
	std::atomic<uint64_t> m_monolithicFallbacks{ 0 };
};
