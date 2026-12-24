#pragma once

#include <vulkan/vulkan_core.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

struct GplDeviceCapabilities
{
	bool hasPipelineLibraryExtension = false;
	bool hasGraphicsPipelineLibraryExtension = false;
	bool featureGraphicsPipelineLibrary = false;
	bool fastLinking = false;
	bool independentInterpolation = false;
	bool tracingToolActive = false;
	bool enabledByEnv = false;
	bool disabledByEnv = false;

	bool ShouldEnable() const noexcept
	{
		return hasPipelineLibraryExtension &&
		       hasGraphicsPipelineLibraryExtension &&
		       featureGraphicsPipelineLibrary &&
		       fastLinking &&
		       independentInterpolation &&
		       !tracingToolActive &&
		       enabledByEnv &&
		       !disabledByEnv;
	}
};

bool IsGplEnabledByEnvironment() noexcept;
bool IsGplDisabledByEnvironment() noexcept;

inline bool IsGplPipelineStateEligible(VkBool32 rasterizerDiscardEnable,
                                       VkPolygonMode polygonMode,
                                       VkBool32 logicOpEnable) noexcept
{
	if (rasterizerDiscardEnable != VK_FALSE)
		return false;
	// Fullscreen RECTS post-process passes on NVIDIA use VK_POLYGON_MODE_FILL_RECTANGLE_NV
	// (VK_NV_fill_rectangle), and logic-op draws interact with blend/output state; route
	// both cleanly to the monolithic VkPipeline path.
	if (polygonMode == VK_POLYGON_MODE_FILL_RECTANGLE_NV)
		return false;
	if (logicOpEnable != VK_FALSE)
		return false;
	return true;
}

struct GplVkDispatch
{
	PFN_vkCreateGraphicsPipelines createGraphicsPipelines = nullptr;
	PFN_vkDestroyPipeline destroyPipeline = nullptr;
	PFN_vkCreateRenderPass createRenderPass = nullptr;
	PFN_vkDestroyRenderPass destroyRenderPass = nullptr;
	PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout = nullptr;
	PFN_vkDestroyDescriptorSetLayout destroyDescriptorSetLayout = nullptr;
	PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
	PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;

	bool IsComplete() const noexcept
	{
		return createGraphicsPipelines != nullptr &&
		       destroyPipeline != nullptr &&
		       createRenderPass != nullptr &&
		       destroyRenderPass != nullptr &&
		       createDescriptorSetLayout != nullptr &&
		       destroyDescriptorSetLayout != nullptr &&
		       createPipelineLayout != nullptr &&
		       destroyPipelineLayout != nullptr;
	}
};

struct GplCacheLimits
{
	size_t maxVertexInputLibraries = 2048;
	size_t maxPreRasterizationLibraries = 4096;
	size_t maxFragmentShaderLibraries = 4096;
	size_t maxFragmentOutputLibraries = 2048;
};

struct GplCacheStats
{
	size_t vertexInputCount = 0;
	size_t preRasterizationCount = 0;
	size_t fragmentShaderCount = 0;
	size_t fragmentOutputCount = 0;
	size_t renderPassCount = 0;
	size_t descriptorSetLayoutCount = 0;
	size_t pipelineLayoutCount = 0;
	uint64_t vertexInputHits = 0;
	uint64_t vertexInputMisses = 0;
	uint64_t preRasterizationHits = 0;
	uint64_t preRasterizationMisses = 0;
	uint64_t fragmentShaderHits = 0;
	uint64_t fragmentShaderMisses = 0;
	uint64_t fragmentOutputHits = 0;
	uint64_t fragmentOutputMisses = 0;
	uint64_t evictions = 0;
	uint64_t linksSucceeded = 0;
	uint64_t linksFailed = 0;
};

struct GplRenderPassCompatKey
{
	std::array<VkFormat, 8> colorFormats = {
		VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
		VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED
	};
	VkFormat depthFormat = VK_FORMAT_UNDEFINED;
	uint32_t colorAttachmentCount = 8;
	bool useAttachmentFeedbackLoop = false;

	bool operator==(const GplRenderPassCompatKey&) const = default;
};

struct GplDescriptorSetLayoutBindingKey
{
	uint32_t binding = 0;
	VkDescriptorType descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
	uint32_t descriptorCount = 0;
	VkShaderStageFlags stageFlags = 0;

	bool operator==(const GplDescriptorSetLayoutBindingKey&) const = default;
};

struct GplDescriptorSetLayoutKey
{
	std::vector<GplDescriptorSetLayoutBindingKey> bindings;

	bool operator==(const GplDescriptorSetLayoutKey&) const = default;
};

struct GplPipelineLayoutKey
{
	bool hasSet0 = false;
	bool hasSet1 = false;
	bool hasSet2 = false;
	uint32_t setLayoutCount = 0;
	GplDescriptorSetLayoutKey set0;
	GplDescriptorSetLayoutKey set1;
	GplDescriptorSetLayoutKey set2;

	bool operator==(const GplPipelineLayoutKey&) const = default;
};

struct GplVertexBindingKey
{
	uint32_t binding = 0;
	uint32_t stride = 0;
	VkVertexInputRate inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

	bool operator==(const GplVertexBindingKey&) const = default;
};

struct GplVertexAttributeKey
{
	uint32_t location = 0;
	uint32_t binding = 0;
	VkFormat format = VK_FORMAT_UNDEFINED;
	uint32_t offset = 0;

	bool operator==(const GplVertexAttributeKey&) const = default;
};

struct GplVertexDivisorKey
{
	uint32_t binding = 0;
	uint32_t divisor = 1;

	bool operator==(const GplVertexDivisorKey&) const = default;
};

struct GplVertexInputKey
{
	std::vector<GplVertexBindingKey> bindings;
	std::vector<GplVertexAttributeKey> attributes;
	std::vector<GplVertexDivisorKey> divisors;
	VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkBool32 primitiveRestartEnable = VK_FALSE;

	bool operator==(const GplVertexInputKey&) const = default;
};

struct GplPreRasterizationKey
{
	uint64_t vsBaseHash = 0;
	uint64_t vsAuxHash = 0;
	uint64_t vsModuleId = 0;
	bool hasGeometryShader = false;
	bool isRectEmulationGs = false;
	uint64_t gsBaseHash = 0;
	uint64_t gsAuxHash = 0;
	uint64_t gsModuleId = 0;

	GplDescriptorSetLayoutKey vsLayout;
	bool hasGsLayout = false;
	GplDescriptorSetLayoutKey gsLayout;

	VkBool32 depthClampEnable = VK_TRUE;
	VkPolygonMode polygonMode = VK_POLYGON_MODE_FILL;
	VkCullModeFlags cullMode = VK_CULL_MODE_NONE;
	VkFrontFace frontFace = VK_FRONT_FACE_CLOCKWISE;
	VkBool32 depthBiasEnable = VK_FALSE;
	uint32_t lineWidthBits = 0x3f800000u; // 1.0f
	bool hasDepthClipExt = false;
	VkBool32 depthClipEnable = VK_TRUE;
	bool useAttachmentFeedbackLoop = false;
	bool robustBufferAccess = false;
	GplRenderPassCompatKey renderPassKey;

	bool operator==(const GplPreRasterizationKey&) const = default;
};

struct GplStencilOpStateKey
{
	VkStencilOp failOp = VK_STENCIL_OP_KEEP;
	VkStencilOp passOp = VK_STENCIL_OP_KEEP;
	VkStencilOp depthFailOp = VK_STENCIL_OP_KEEP;
	VkCompareOp compareOp = VK_COMPARE_OP_ALWAYS;
	uint32_t compareMask = 0;
	uint32_t writeMask = 0;
	uint32_t reference = 0;

	bool operator==(const GplStencilOpStateKey&) const = default;
};

struct GplFragmentShaderKey
{
	uint64_t psBaseHash = 0;
	uint64_t psAuxHash = 0;
	uint64_t psModuleId = 0;

	GplDescriptorSetLayoutKey psLayout;

	VkBool32 depthTestEnable = VK_FALSE;
	VkBool32 depthWriteEnable = VK_FALSE;
	VkCompareOp depthCompareOp = VK_COMPARE_OP_ALWAYS;
	VkBool32 depthBoundsTestEnable = VK_FALSE;
	VkBool32 stencilTestEnable = VK_FALSE;
	GplStencilOpStateKey front;
	GplStencilOpStateKey back;

	VkSampleCountFlagBits rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkBool32 sampleShadingEnable = VK_FALSE;
	bool useAttachmentFeedbackLoop = false;
	bool robustBufferAccess = false;
	GplRenderPassCompatKey renderPassKey;

	bool operator==(const GplFragmentShaderKey&) const = default;
};

struct GplBlendAttachmentKey
{
	VkBool32 blendEnable = VK_FALSE;
	VkBlendFactor srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
	VkBlendFactor dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
	VkBlendOp colorBlendOp = VK_BLEND_OP_ADD;
	VkBlendFactor srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	VkBlendFactor dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	VkBlendOp alphaBlendOp = VK_BLEND_OP_ADD;
	VkColorComponentFlags colorWriteMask = 0;

	bool operator==(const GplBlendAttachmentKey&) const = default;
};

struct GplFragmentOutputKey
{
	VkBool32 logicOpEnable = VK_FALSE;
	VkLogicOp logicOp = VK_LOGIC_OP_COPY;
	uint32_t attachmentCount = 8;
	std::array<GplBlendAttachmentKey, 8> attachments{};
	VkSampleCountFlagBits rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkBool32 sampleShadingEnable = VK_FALSE;
	bool usesBlendConstants = false;
	bool useAttachmentFeedbackLoop = false;
	GplRenderPassCompatKey renderPassKey;

	bool operator==(const GplFragmentOutputKey&) const = default;
};

void CanonicalizeFragmentShaderKey(GplFragmentShaderKey& key) noexcept;
void CanonicalizeFragmentOutputKey(GplFragmentOutputKey& key) noexcept;
void ComputeRectEmulationGsHash128(const char* data, size_t size, uint64_t& outLo, uint64_t& outHi) noexcept;

struct GplRenderPassCompatKeyHash
{
	size_t operator()(const GplRenderPassCompatKey& k) const noexcept;
};

struct GplDescriptorSetLayoutKeyHash
{
	size_t operator()(const GplDescriptorSetLayoutKey& k) const noexcept;
};

struct GplPipelineLayoutKeyHash
{
	size_t operator()(const GplPipelineLayoutKey& k) const noexcept;
};

struct GplVertexInputKeyHash
{
	size_t operator()(const GplVertexInputKey& k) const noexcept;
};

struct GplPreRasterizationKeyHash
{
	size_t operator()(const GplPreRasterizationKey& k) const noexcept;
};

struct GplFragmentShaderKeyHash
{
	size_t operator()(const GplFragmentShaderKey& k) const noexcept;
};

struct GplFragmentOutputKeyHash
{
	size_t operator()(const GplFragmentOutputKey& k) const noexcept;
};

struct GplCompileRequest
{
	GplVertexInputKey vertexInputKey;
	GplPreRasterizationKey preRastKey;
	GplFragmentShaderKey fragShaderKey;
	GplFragmentOutputKey fragOutputKey;

	VkShaderModule vertexShaderModule = VK_NULL_HANDLE;
	VkShaderModule geometryShaderModule = VK_NULL_HANDLE;
	VkShaderModule pixelShaderModule = VK_NULL_HANDLE;

	VkPipelineLayout finalPipelineLayout = VK_NULL_HANDLE;
	VkRenderPass finalRenderPass = VK_NULL_HANDLE;

	bool allowShaderLibraryCompile = true;
	bool usePipelineCacheControl = false;
	bool usePipelineRobustnessExt = false;
};

enum class GplLinkStatus : uint8_t
{
	LinkedFast,
	LinkedAfterCompile,
	CompileRequired,
	FallbackMonolithic
};

struct GplLinkResult
{
	GplLinkStatus status = GplLinkStatus::FallbackMonolithic;
	VkPipeline pipeline = VK_NULL_HANDLE;
	VkResult lastVkResult = VK_SUCCESS;
	bool vertexInputCacheHit = false;
	bool preRastCacheHit = false;
	bool fragShaderCacheHit = false;
	bool fragOutputCacheHit = false;
};

class VulkanGplCache
{
public:
	VulkanGplCache(
		VkDevice device,
		VkPipelineCache pipelineCache,
		std::shared_mutex* pipelineCacheSaveMutex,
		const GplVkDispatch& dispatch,
		GplCacheLimits limits = {});
	~VulkanGplCache();

	VulkanGplCache(const VulkanGplCache&) = delete;
	VulkanGplCache& operator=(const VulkanGplCache&) = delete;

	void SetPipelineCache(VkPipelineCache pipelineCache) noexcept;
	GplLinkResult CompileAndLink(const GplCompileRequest& request);

	// Clears cached pipeline libraries (safe after compile threads stop and device is idle).
	void Clear();
	// Destroys all cached libraries, layouts, and canonical render passes. Idempotent.
	void Shutdown();

	GplCacheStats GetStats() const;

private:
	struct OwnedPipeline
	{
		VkDevice device = VK_NULL_HANDLE;
		PFN_vkDestroyPipeline destroyFn = nullptr;
		VkPipeline pipeline = VK_NULL_HANDLE;

		OwnedPipeline(VkDevice dev, PFN_vkDestroyPipeline fn, VkPipeline pl) noexcept
			: device(dev), destroyFn(fn), pipeline(pl)
		{
		}

		~OwnedPipeline()
		{
			if (pipeline != VK_NULL_HANDLE && destroyFn != nullptr && device != VK_NULL_HANDLE)
				destroyFn(device, pipeline, nullptr);
		}

		OwnedPipeline(const OwnedPipeline&) = delete;
		OwnedPipeline& operator=(const OwnedPipeline&) = delete;
	};

	struct LibraryEntry
	{
		std::shared_ptr<OwnedPipeline> handle;
		mutable std::atomic<uint64_t> lastUsedEpoch{ 0 };

		LibraryEntry() = default;
		LibraryEntry(std::shared_ptr<OwnedPipeline> h, uint64_t epoch) noexcept
			: handle(std::move(h)), lastUsedEpoch(epoch)
		{
		}
		LibraryEntry(LibraryEntry&& other) noexcept
			: handle(std::move(other.handle)),
			  lastUsedEpoch(other.lastUsedEpoch.load(std::memory_order_relaxed))
		{
		}
		LibraryEntry& operator=(LibraryEntry&& other) noexcept
		{
			handle = std::move(other.handle);
			lastUsedEpoch.store(other.lastUsedEpoch.load(std::memory_order_relaxed), std::memory_order_relaxed);
			return *this;
		}
	};

	template<typename Key, typename Hash>
	struct LibraryTable
	{
		mutable std::shared_mutex mutex;
		std::unordered_map<Key, LibraryEntry, Hash> entries;
		size_t maxEntries = 2048;
	};

	VkResult CreateGraphicsPipelineWithRetry(const VkGraphicsPipelineCreateInfo& createInfo, VkPipeline& outPipeline);

	VkRenderPass GetOrCreateRenderPass(const GplRenderPassCompatKey& key, VkResult& outResult);
	VkDescriptorSetLayout GetOrCreateDescriptorSetLayout(const GplDescriptorSetLayoutKey& key, VkResult& outResult);
	VkPipelineLayout GetOrCreatePipelineLayout(const GplPipelineLayoutKey& key, VkResult& outResult);

	std::shared_ptr<OwnedPipeline> GetOrCreateVertexInputLibrary(
		const GplVertexInputKey& key,
		bool& outCacheHit,
		VkResult& outResult);

	std::shared_ptr<OwnedPipeline> GetOrCreatePreRasterizationLibrary(
		const GplPreRasterizationKey& key,
		VkShaderModule vsModule,
		VkShaderModule gsModule,
		bool allowCompile,
		bool useCacheControl,
		bool useRobustnessExt,
		bool& outCacheHit,
		bool& outCompiled,
		VkResult& outResult);

	std::shared_ptr<OwnedPipeline> GetOrCreateFragmentShaderLibrary(
		const GplFragmentShaderKey& key,
		VkShaderModule psModule,
		bool allowCompile,
		bool useCacheControl,
		bool useRobustnessExt,
		bool& outCacheHit,
		bool& outCompiled,
		VkResult& outResult);

	std::shared_ptr<OwnedPipeline> GetOrCreateFragmentOutputLibrary(
		const GplFragmentOutputKey& key,
		bool& outCacheHit,
		VkResult& outResult);

	template<typename Key, typename Hash>
	std::shared_ptr<OwnedPipeline> LookupLibrary(LibraryTable<Key, Hash>& table, const Key& key);

	template<typename Key, typename Hash>
	std::shared_ptr<OwnedPipeline> InsertOrDedupeLibrary(
		LibraryTable<Key, Hash>& table,
		const Key& key,
		std::shared_ptr<OwnedPipeline> candidate);

	VkDevice m_device = VK_NULL_HANDLE;
	std::atomic<VkPipelineCache> m_pipelineCache{ VK_NULL_HANDLE };
	std::shared_mutex* m_pipelineCacheSaveMutex = nullptr;
	GplVkDispatch m_dispatch{};
	GplCacheLimits m_limits{};
	std::atomic<uint64_t> m_epoch{ 1 };

	LibraryTable<GplVertexInputKey, GplVertexInputKeyHash> m_vertexInputTable;
	LibraryTable<GplPreRasterizationKey, GplPreRasterizationKeyHash> m_preRastTable;
	LibraryTable<GplFragmentShaderKey, GplFragmentShaderKeyHash> m_fragShaderTable;
	LibraryTable<GplFragmentOutputKey, GplFragmentOutputKeyHash> m_fragOutputTable;

	mutable std::shared_mutex m_renderPassMutex;
	std::unordered_map<GplRenderPassCompatKey, VkRenderPass, GplRenderPassCompatKeyHash> m_renderPasses;

	mutable std::shared_mutex m_dslMutex;
	std::unordered_map<GplDescriptorSetLayoutKey, VkDescriptorSetLayout, GplDescriptorSetLayoutKeyHash> m_descriptorSetLayouts;

	mutable std::shared_mutex m_pipelineLayoutMutex;
	std::unordered_map<GplPipelineLayoutKey, VkPipelineLayout, GplPipelineLayoutKeyHash> m_pipelineLayouts;

	std::atomic<uint64_t> m_vertexInputHits{ 0 };
	std::atomic<uint64_t> m_vertexInputMisses{ 0 };
	std::atomic<uint64_t> m_preRastHits{ 0 };
	std::atomic<uint64_t> m_preRastMisses{ 0 };
	std::atomic<uint64_t> m_fragShaderHits{ 0 };
	std::atomic<uint64_t> m_fragShaderMisses{ 0 };
	std::atomic<uint64_t> m_fragOutputHits{ 0 };
	std::atomic<uint64_t> m_fragOutputMisses{ 0 };
	std::atomic<uint64_t> m_evictions{ 0 };
	std::atomic<uint64_t> m_linksSucceeded{ 0 };
	std::atomic<uint64_t> m_linksFailed{ 0 };
};
