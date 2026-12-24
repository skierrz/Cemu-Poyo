#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanGplCache.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

namespace
{
	inline uint64_t Mix64(uint64_t x) noexcept
	{
		x += 0x9e3779b97f4a7c15ull;
		x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
		x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
		return x ^ (x >> 31);
	}

	inline void HashCombine(uint64_t& seed, uint64_t value) noexcept
	{
		seed ^= Mix64(value) + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
	}

	inline uint64_t HashRenderPassCompatKey(const GplRenderPassCompatKey& k) noexcept
	{
		uint64_t h = 0x517cc1b727220a95ull;
		for (VkFormat fmt : k.colorFormats)
			HashCombine(h, static_cast<uint64_t>(fmt));
		HashCombine(h, static_cast<uint64_t>(k.depthFormat));
		HashCombine(h, static_cast<uint64_t>(k.colorAttachmentCount));
		HashCombine(h, k.useAttachmentFeedbackLoop ? 1ull : 0ull);
		return h;
	}

	inline uint64_t HashDescriptorSetLayoutKey(const GplDescriptorSetLayoutKey& k) noexcept
	{
		uint64_t h = 0x2545f4914f6cdd1dull;
		HashCombine(h, static_cast<uint64_t>(k.bindings.size()));
		for (const auto& b : k.bindings)
		{
			HashCombine(h, static_cast<uint64_t>(b.binding));
			HashCombine(h, static_cast<uint64_t>(b.descriptorType));
			HashCombine(h, static_cast<uint64_t>(b.descriptorCount));
			HashCombine(h, static_cast<uint64_t>(b.stageFlags));
		}
		return h;
	}

	inline void HashStencilOpState(uint64_t& h, const GplStencilOpStateKey& s) noexcept
	{
		HashCombine(h, static_cast<uint64_t>(s.failOp));
		HashCombine(h, static_cast<uint64_t>(s.passOp));
		HashCombine(h, static_cast<uint64_t>(s.depthFailOp));
		HashCombine(h, static_cast<uint64_t>(s.compareOp));
		HashCombine(h, static_cast<uint64_t>(s.compareMask));
		HashCombine(h, static_cast<uint64_t>(s.writeMask));
		HashCombine(h, static_cast<uint64_t>(s.reference));
	}

	inline VkPipelineRobustnessCreateInfoEXT MakeRobustnessCreateInfo(const void* next) noexcept
	{
		VkPipelineRobustnessCreateInfoEXT info{};
		info.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
		info.pNext = next;
		info.storageBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		info.uniformBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		info.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT;
		info.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
		return info;
	}
} // namespace

bool IsGplDisabledByEnvironment() noexcept
{
#if defined(_WIN32)
	char* buf = nullptr;
	size_t len = 0;
	if (_dupenv_s(&buf, &len, "CEMU_DISABLE_VK_GPL") != 0 || !buf)
		return false;
	const bool disabled =
		(buf[0] == '1') ||
		(std::strcmp(buf, "true") == 0) ||
		(std::strcmp(buf, "TRUE") == 0) ||
		(std::strcmp(buf, "yes") == 0) ||
		(std::strcmp(buf, "YES") == 0);
	std::free(buf);
	return disabled;
#else
	const char* val = std::getenv("CEMU_DISABLE_VK_GPL");
	if (!val || val[0] == '\0')
		return false;
	return (val[0] == '1') ||
	       (std::strcmp(val, "true") == 0) ||
	       (std::strcmp(val, "TRUE") == 0) ||
	       (std::strcmp(val, "yes") == 0) ||
	       (std::strcmp(val, "YES") == 0);
#endif
}

void CanonicalizeFragmentShaderKey(GplFragmentShaderKey& key) noexcept
{
	if (key.depthTestEnable == VK_FALSE)
		key.depthCompareOp = VK_COMPARE_OP_ALWAYS;
	if (key.stencilTestEnable == VK_FALSE)
	{
		key.front = GplStencilOpStateKey{};
		key.back = GplStencilOpStateKey{};
	}
}

void CanonicalizeFragmentOutputKey(GplFragmentOutputKey& key) noexcept
{
	if (key.logicOpEnable == VK_FALSE)
		key.logicOp = VK_LOGIC_OP_COPY;
	const uint32_t count = std::min<uint32_t>(key.attachmentCount, static_cast<uint32_t>(key.attachments.size()));
	key.attachmentCount = count;
	for (uint32_t i = 0; i < count; ++i)
	{
		auto& att = key.attachments[i];
		if (att.blendEnable == VK_FALSE)
		{
			att.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
			att.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
			att.colorBlendOp = VK_BLEND_OP_ADD;
			att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			att.alphaBlendOp = VK_BLEND_OP_ADD;
		}
	}
	for (uint32_t i = count; i < static_cast<uint32_t>(key.attachments.size()); ++i)
		key.attachments[i] = GplBlendAttachmentKey{};
}

void ComputeRectEmulationGsHash128(const char* data, size_t size, uint64_t& outLo, uint64_t& outHi) noexcept
{
	uint64_t h1 = 0xcbf29ce484222325ull;
	uint64_t h2 = 0x84222325cbf29ce4ull;
	for (size_t i = 0; i < size; ++i)
	{
		const uint64_t byteVal = static_cast<uint8_t>(data[i]);
		h1 ^= byteVal;
		h1 *= 0x100000001b3ull;
		h2 ^= (byteVal + static_cast<uint64_t>(i & 0xFFu));
		h2 *= 0x00000100000001b3ull;
		h2 = std::rotl(h2, 13);
	}
	outLo = Mix64(h1 ^ static_cast<uint64_t>(size));
	outHi = Mix64(h2 ^ (static_cast<uint64_t>(size) * 0x9e3779b97f4a7c15ull));
}

size_t GplRenderPassCompatKeyHash::operator()(const GplRenderPassCompatKey& k) const noexcept
{
	return static_cast<size_t>(HashRenderPassCompatKey(k));
}

size_t GplDescriptorSetLayoutKeyHash::operator()(const GplDescriptorSetLayoutKey& k) const noexcept
{
	return static_cast<size_t>(HashDescriptorSetLayoutKey(k));
}

size_t GplPipelineLayoutKeyHash::operator()(const GplPipelineLayoutKey& k) const noexcept
{
	uint64_t h = 0x3c6ef372fe94f82bull;
	HashCombine(h, (k.hasSet0 ? 1ull : 0ull) | (k.hasSet1 ? 2ull : 0ull) | (k.hasSet2 ? 4ull : 0ull));
	HashCombine(h, static_cast<uint64_t>(k.setLayoutCount));
	if (k.hasSet0)
		HashCombine(h, HashDescriptorSetLayoutKey(k.set0));
	if (k.hasSet1)
		HashCombine(h, HashDescriptorSetLayoutKey(k.set1));
	if (k.hasSet2)
		HashCombine(h, HashDescriptorSetLayoutKey(k.set2));
	return static_cast<size_t>(h);
}

size_t GplVertexInputKeyHash::operator()(const GplVertexInputKey& k) const noexcept
{
	uint64_t h = 0x6a09e667f3bcc908ull;
	HashCombine(h, static_cast<uint64_t>(k.topology));
	HashCombine(h, static_cast<uint64_t>(k.primitiveRestartEnable));
	HashCombine(h, static_cast<uint64_t>(k.bindings.size()));
	for (const auto& b : k.bindings)
	{
		HashCombine(h, static_cast<uint64_t>(b.binding));
		HashCombine(h, static_cast<uint64_t>(b.stride));
		HashCombine(h, static_cast<uint64_t>(b.inputRate));
	}
	HashCombine(h, static_cast<uint64_t>(k.attributes.size()));
	for (const auto& a : k.attributes)
	{
		HashCombine(h, static_cast<uint64_t>(a.location));
		HashCombine(h, static_cast<uint64_t>(a.binding));
		HashCombine(h, static_cast<uint64_t>(a.format));
		HashCombine(h, static_cast<uint64_t>(a.offset));
	}
	HashCombine(h, static_cast<uint64_t>(k.divisors.size()));
	for (const auto& d : k.divisors)
	{
		HashCombine(h, static_cast<uint64_t>(d.binding));
		HashCombine(h, static_cast<uint64_t>(d.divisor));
	}
	return static_cast<size_t>(h);
}

size_t GplPreRasterizationKeyHash::operator()(const GplPreRasterizationKey& k) const noexcept
{
	uint64_t h = 0xbb67ae8584caa73bull;
	HashCombine(h, k.vsBaseHash);
	HashCombine(h, k.vsAuxHash);
	HashCombine(h, k.vsModuleId);
	HashCombine(h, (k.hasGeometryShader ? 1ull : 0ull) | (k.isRectEmulationGs ? 2ull : 0ull) | (k.hasGsLayout ? 4ull : 0ull));
	if (k.hasGeometryShader)
	{
		HashCombine(h, k.gsBaseHash);
		HashCombine(h, k.gsAuxHash);
		HashCombine(h, k.gsModuleId);
	}
	HashCombine(h, HashDescriptorSetLayoutKey(k.vsLayout));
	if (k.hasGsLayout)
		HashCombine(h, HashDescriptorSetLayoutKey(k.gsLayout));
	HashCombine(h, static_cast<uint64_t>(k.depthClampEnable));
	HashCombine(h, static_cast<uint64_t>(k.polygonMode));
	HashCombine(h, static_cast<uint64_t>(k.cullMode));
	HashCombine(h, static_cast<uint64_t>(k.frontFace));
	HashCombine(h, static_cast<uint64_t>(k.depthBiasEnable));
	HashCombine(h, static_cast<uint64_t>(k.lineWidthBits));
	HashCombine(h, (k.hasDepthClipExt ? 1ull : 0ull) | (k.depthClipEnable ? 2ull : 0ull));
	HashCombine(h, (k.useAttachmentFeedbackLoop ? 1ull : 0ull) | (k.robustBufferAccess ? 2ull : 0ull));
	HashCombine(h, HashRenderPassCompatKey(k.renderPassKey));
	return static_cast<size_t>(h);
}

size_t GplFragmentShaderKeyHash::operator()(const GplFragmentShaderKey& k) const noexcept
{
	uint64_t h = 0xa54ff53a5f1d36f1ull;
	HashCombine(h, k.psBaseHash);
	HashCombine(h, k.psAuxHash);
	HashCombine(h, k.psModuleId);
	HashCombine(h, HashDescriptorSetLayoutKey(k.psLayout));
	HashCombine(h, static_cast<uint64_t>(k.depthTestEnable));
	HashCombine(h, static_cast<uint64_t>(k.depthWriteEnable));
	HashCombine(h, static_cast<uint64_t>(k.depthCompareOp));
	HashCombine(h, static_cast<uint64_t>(k.depthBoundsTestEnable));
	HashCombine(h, static_cast<uint64_t>(k.stencilTestEnable));
	if (k.stencilTestEnable != VK_FALSE)
	{
		HashStencilOpState(h, k.front);
		HashStencilOpState(h, k.back);
	}
	HashCombine(h, static_cast<uint64_t>(k.rasterizationSamples));
	HashCombine(h, static_cast<uint64_t>(k.sampleShadingEnable));
	HashCombine(h, (k.useAttachmentFeedbackLoop ? 1ull : 0ull) | (k.robustBufferAccess ? 2ull : 0ull));
	HashCombine(h, HashRenderPassCompatKey(k.renderPassKey));
	return static_cast<size_t>(h);
}

size_t GplFragmentOutputKeyHash::operator()(const GplFragmentOutputKey& k) const noexcept
{
	uint64_t h = 0x9b05688c2b3e6c1full;
	HashCombine(h, static_cast<uint64_t>(k.logicOpEnable));
	HashCombine(h, static_cast<uint64_t>(k.logicOp));
	HashCombine(h, static_cast<uint64_t>(k.attachmentCount));
	const uint32_t count = std::min<uint32_t>(k.attachmentCount, static_cast<uint32_t>(k.attachments.size()));
	for (uint32_t i = 0; i < count; ++i)
	{
		const auto& a = k.attachments[i];
		HashCombine(h, static_cast<uint64_t>(a.blendEnable));
		HashCombine(h, static_cast<uint64_t>(a.srcColorBlendFactor));
		HashCombine(h, static_cast<uint64_t>(a.dstColorBlendFactor));
		HashCombine(h, static_cast<uint64_t>(a.colorBlendOp));
		HashCombine(h, static_cast<uint64_t>(a.srcAlphaBlendFactor));
		HashCombine(h, static_cast<uint64_t>(a.dstAlphaBlendFactor));
		HashCombine(h, static_cast<uint64_t>(a.alphaBlendOp));
		HashCombine(h, static_cast<uint64_t>(a.colorWriteMask));
	}
	HashCombine(h, static_cast<uint64_t>(k.rasterizationSamples));
	HashCombine(h, static_cast<uint64_t>(k.sampleShadingEnable));
	HashCombine(h, (k.usesBlendConstants ? 1ull : 0ull) | (k.useAttachmentFeedbackLoop ? 2ull : 0ull));
	HashCombine(h, HashRenderPassCompatKey(k.renderPassKey));
	return static_cast<size_t>(h);
}

VulkanGplCache::VulkanGplCache(
	VkDevice device,
	VkPipelineCache pipelineCache,
	std::shared_mutex* pipelineCacheSaveMutex,
	const GplVkDispatch& dispatch,
	GplCacheLimits limits)
	: m_device(device),
	  m_pipelineCache(pipelineCache),
	  m_pipelineCacheSaveMutex(pipelineCacheSaveMutex),
	  m_dispatch(dispatch),
	  m_limits(limits)
{
	m_vertexInputTable.maxEntries = std::max<size_t>(1, m_limits.maxVertexInputLibraries);
	m_preRastTable.maxEntries = std::max<size_t>(1, m_limits.maxPreRasterizationLibraries);
	m_fragShaderTable.maxEntries = std::max<size_t>(1, m_limits.maxFragmentShaderLibraries);
	m_fragOutputTable.maxEntries = std::max<size_t>(1, m_limits.maxFragmentOutputLibraries);
}

VulkanGplCache::~VulkanGplCache()
{
	Shutdown();
}

void VulkanGplCache::SetPipelineCache(VkPipelineCache pipelineCache) noexcept
{
	m_pipelineCache.store(pipelineCache, std::memory_order_release);
}

void VulkanGplCache::Clear()
{
	std::vector<std::shared_ptr<OwnedPipeline>> toDestroy;
	auto drainTable = [&toDestroy](auto& table)
	{
		std::unique_lock lock(table.mutex);
		for (auto& kv : table.entries)
			toDestroy.emplace_back(std::move(kv.second.handle));
		table.entries.clear();
	};
	drainTable(m_vertexInputTable);
	drainTable(m_preRastTable);
	drainTable(m_fragShaderTable);
	drainTable(m_fragOutputTable);
	toDestroy.clear();
}

void VulkanGplCache::Shutdown()
{
	// Destroy libraries first, then pipeline layouts, descriptor set layouts, and render passes.
	Clear();

	if (m_device == VK_NULL_HANDLE)
		return;

	{
		std::unique_lock lock(m_pipelineLayoutMutex);
		if (m_dispatch.destroyPipelineLayout)
		{
			for (auto& kv : m_pipelineLayouts)
			{
				if (kv.second != VK_NULL_HANDLE)
					m_dispatch.destroyPipelineLayout(m_device, kv.second, nullptr);
			}
		}
		m_pipelineLayouts.clear();
	}

	{
		std::unique_lock lock(m_dslMutex);
		if (m_dispatch.destroyDescriptorSetLayout)
		{
			for (auto& kv : m_descriptorSetLayouts)
			{
				if (kv.second != VK_NULL_HANDLE)
					m_dispatch.destroyDescriptorSetLayout(m_device, kv.second, nullptr);
			}
		}
		m_descriptorSetLayouts.clear();
	}

	{
		std::unique_lock lock(m_renderPassMutex);
		if (m_dispatch.destroyRenderPass)
		{
			for (auto& kv : m_renderPasses)
			{
				if (kv.second != VK_NULL_HANDLE)
					m_dispatch.destroyRenderPass(m_device, kv.second, nullptr);
			}
		}
		m_renderPasses.clear();
	}
}

GplCacheStats VulkanGplCache::GetStats() const
{
	GplCacheStats stats{};
	{
		std::shared_lock lock(m_vertexInputTable.mutex);
		stats.vertexInputCount = m_vertexInputTable.entries.size();
	}
	{
		std::shared_lock lock(m_preRastTable.mutex);
		stats.preRasterizationCount = m_preRastTable.entries.size();
	}
	{
		std::shared_lock lock(m_fragShaderTable.mutex);
		stats.fragmentShaderCount = m_fragShaderTable.entries.size();
	}
	{
		std::shared_lock lock(m_fragOutputTable.mutex);
		stats.fragmentOutputCount = m_fragOutputTable.entries.size();
	}
	{
		std::shared_lock lock(m_renderPassMutex);
		stats.renderPassCount = m_renderPasses.size();
	}
	{
		std::shared_lock lock(m_dslMutex);
		stats.descriptorSetLayoutCount = m_descriptorSetLayouts.size();
	}
	{
		std::shared_lock lock(m_pipelineLayoutMutex);
		stats.pipelineLayoutCount = m_pipelineLayouts.size();
	}

	stats.vertexInputHits = m_vertexInputHits.load(std::memory_order_relaxed);
	stats.vertexInputMisses = m_vertexInputMisses.load(std::memory_order_relaxed);
	stats.preRasterizationHits = m_preRastHits.load(std::memory_order_relaxed);
	stats.preRasterizationMisses = m_preRastMisses.load(std::memory_order_relaxed);
	stats.fragmentShaderHits = m_fragShaderHits.load(std::memory_order_relaxed);
	stats.fragmentShaderMisses = m_fragShaderMisses.load(std::memory_order_relaxed);
	stats.fragmentOutputHits = m_fragOutputHits.load(std::memory_order_relaxed);
	stats.fragmentOutputMisses = m_fragOutputMisses.load(std::memory_order_relaxed);
	stats.evictions = m_evictions.load(std::memory_order_relaxed);
	stats.linksSucceeded = m_linksSucceeded.load(std::memory_order_relaxed);
	stats.linksFailed = m_linksFailed.load(std::memory_order_relaxed);
	return stats;
}

VkResult VulkanGplCache::CreateGraphicsPipelineWithRetry(const VkGraphicsPipelineCreateInfo& createInfo, VkPipeline& outPipeline)
{
	outPipeline = VK_NULL_HANDLE;
	if (!m_dispatch.createGraphicsPipelines || m_device == VK_NULL_HANDLE)
		return VK_ERROR_INITIALIZATION_FAILED;

	const VkPipelineCache cache = m_pipelineCache.load(std::memory_order_acquire);
	VkResult result = VK_ERROR_UNKNOWN;
	for (uint8_t retry = 0; retry < 3; ++retry)
	{
		if (m_pipelineCacheSaveMutex)
		{
			std::shared_lock lock(*m_pipelineCacheSaveMutex);
			result = m_dispatch.createGraphicsPipelines(m_device, cache, 1, &createInfo, nullptr, &outPipeline);
		}
		else
		{
			result = m_dispatch.createGraphicsPipelines(m_device, cache, 1, &createInfo, nullptr, &outPipeline);
		}
		if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
			break;
	}
	return result;
}

template<typename Key, typename Hash>
std::shared_ptr<VulkanGplCache::OwnedPipeline> VulkanGplCache::LookupLibrary(LibraryTable<Key, Hash>& table, const Key& key)
{
	std::shared_lock lock(table.mutex);
	auto it = table.entries.find(key);
	if (it == table.entries.end())
		return nullptr;
	it->second.lastUsedEpoch.store(m_epoch.fetch_add(1, std::memory_order_relaxed), std::memory_order_relaxed);
	return it->second.handle;
}

template<typename Key, typename Hash>
std::shared_ptr<VulkanGplCache::OwnedPipeline> VulkanGplCache::InsertOrDedupeLibrary(
	LibraryTable<Key, Hash>& table,
	const Key& key,
	std::shared_ptr<OwnedPipeline> candidate)
{
	std::vector<std::shared_ptr<OwnedPipeline>> evictedHandles;
	std::shared_ptr<OwnedPipeline> winner;
	{
		std::unique_lock lock(table.mutex);
		const uint64_t now = m_epoch.fetch_add(1, std::memory_order_relaxed);
		auto [it, inserted] = table.entries.try_emplace(key, candidate, now);
		if (!inserted)
		{
			it->second.lastUsedEpoch.store(now, std::memory_order_relaxed);
			winner = it->second.handle;
		}
		else
		{
			winner = candidate;
			if (table.entries.size() > table.maxEntries)
			{
				const size_t evictTarget = std::max<size_t>(1, table.maxEntries / 10);
				std::vector<std::pair<uint64_t, const Key*>> ages;
				ages.reserve(table.entries.size());
				for (const auto& kv : table.entries)
				{
					if (kv.first == key)
						continue;
					ages.emplace_back(kv.second.lastUsedEpoch.load(std::memory_order_relaxed), &kv.first);
				}
				const size_t toEvict = std::min(evictTarget, ages.size());
				if (toEvict > 0)
				{
					std::nth_element(
						ages.begin(),
						ages.begin() + static_cast<ptrdiff_t>(toEvict),
						ages.end(),
						[](const auto& a, const auto& b) { return a.first < b.first; });
					evictedHandles.reserve(toEvict);
					std::vector<Key> keysToErase;
					keysToErase.reserve(toEvict);
					for (size_t i = 0; i < toEvict; ++i)
						keysToErase.emplace_back(*ages[i].second);
					for (const auto& ek : keysToErase)
					{
						auto eit = table.entries.find(ek);
						if (eit != table.entries.end())
						{
							evictedHandles.emplace_back(std::move(eit->second.handle));
							table.entries.erase(eit);
						}
					}
					m_evictions.fetch_add(evictedHandles.size(), std::memory_order_relaxed);
				}
			}
		}
	}
	// Destroy duplicate candidate (if we lost a race) and any evicted libraries outside table lock.
	evictedHandles.clear();
	return winner;
}

VkRenderPass VulkanGplCache::GetOrCreateRenderPass(const GplRenderPassCompatKey& key, VkResult& outResult)
{
	outResult = VK_SUCCESS;
	{
		std::shared_lock lock(m_renderPassMutex);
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
	const uint32_t colorCount = std::min<uint32_t>(key.colorAttachmentCount, 8u);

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
		attachments.emplace_back(desc);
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
		attachments.emplace_back(desc);
	}

	VkSubpassDescription subpass{};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = colorCount;
	subpass.pColorAttachments = colorRefs.data();
	subpass.pDepthStencilAttachment = &depthRef;

	VkRenderPassCreateInfo rpInfo{};
	rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
	rpInfo.pAttachments = attachments.data();
	rpInfo.subpassCount = 1;
	rpInfo.pSubpasses = &subpass;

	VkSubpassDependency feedbackDep{};
	if (key.useAttachmentFeedbackLoop)
	{
		feedbackDep.srcSubpass = 0;
		feedbackDep.dstSubpass = 0;
		feedbackDep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
		                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
		                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackDep.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
		                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
		                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
		                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackDep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackDep.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
		                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackDep.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT;
		rpInfo.dependencyCount = 1;
		rpInfo.pDependencies = &feedbackDep;
	}

	VkRenderPass created = VK_NULL_HANDLE;
	outResult = m_dispatch.createRenderPass(m_device, &rpInfo, nullptr, &created);
	if (outResult != VK_SUCCESS || created == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;

	VkRenderPass winner = VK_NULL_HANDLE;
	{
		std::unique_lock lock(m_renderPassMutex);
		auto [it, inserted] = m_renderPasses.try_emplace(key, created);
		winner = it->second;
		if (!inserted)
		{
			lock.unlock();
			m_dispatch.destroyRenderPass(m_device, created, nullptr);
		}
	}
	return winner;
}

VkDescriptorSetLayout VulkanGplCache::GetOrCreateDescriptorSetLayout(const GplDescriptorSetLayoutKey& key, VkResult& outResult)
{
	outResult = VK_SUCCESS;
	{
		std::shared_lock lock(m_dslMutex);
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
		vkBindings.emplace_back(entry);
	}

	VkDescriptorSetLayoutCreateInfo dslInfo{};
	dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	dslInfo.bindingCount = static_cast<uint32_t>(vkBindings.size());
	dslInfo.pBindings = vkBindings.empty() ? nullptr : vkBindings.data();

	VkDescriptorSetLayout created = VK_NULL_HANDLE;
	outResult = m_dispatch.createDescriptorSetLayout(m_device, &dslInfo, nullptr, &created);
	if (outResult != VK_SUCCESS || created == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;

	VkDescriptorSetLayout winner = VK_NULL_HANDLE;
	{
		std::unique_lock lock(m_dslMutex);
		auto [it, inserted] = m_descriptorSetLayouts.try_emplace(key, created);
		winner = it->second;
		if (!inserted)
		{
			lock.unlock();
			m_dispatch.destroyDescriptorSetLayout(m_device, created, nullptr);
		}
	}
	return winner;
}

VkPipelineLayout VulkanGplCache::GetOrCreatePipelineLayout(const GplPipelineLayoutKey& key, VkResult& outResult)
{
	outResult = VK_SUCCESS;
	{
		std::shared_lock lock(m_pipelineLayoutMutex);
		auto it = m_pipelineLayouts.find(key);
		if (it != m_pipelineLayouts.end())
			return it->second;
	}

	std::array<VkDescriptorSetLayout, 3> sets = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
	if (key.hasSet0)
	{
		sets[0] = GetOrCreateDescriptorSetLayout(key.set0, outResult);
		if (outResult != VK_SUCCESS)
			return VK_NULL_HANDLE;
	}
	if (key.hasSet1)
	{
		sets[1] = GetOrCreateDescriptorSetLayout(key.set1, outResult);
		if (outResult != VK_SUCCESS)
			return VK_NULL_HANDLE;
	}
	if (key.hasSet2)
	{
		sets[2] = GetOrCreateDescriptorSetLayout(key.set2, outResult);
		if (outResult != VK_SUCCESS)
			return VK_NULL_HANDLE;
	}

	VkPipelineLayoutCreateInfo plInfo{};
	plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plInfo.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
	plInfo.setLayoutCount = std::min<uint32_t>(key.setLayoutCount, 3u);
	plInfo.pSetLayouts = sets.data();
	plInfo.pushConstantRangeCount = 0;
	plInfo.pPushConstantRanges = nullptr;

	VkPipelineLayout created = VK_NULL_HANDLE;
	outResult = m_dispatch.createPipelineLayout(m_device, &plInfo, nullptr, &created);
	if (outResult != VK_SUCCESS || created == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;

	VkPipelineLayout winner = VK_NULL_HANDLE;
	{
		std::unique_lock lock(m_pipelineLayoutMutex);
		auto [it, inserted] = m_pipelineLayouts.try_emplace(key, created);
		winner = it->second;
		if (!inserted)
		{
			lock.unlock();
			m_dispatch.destroyPipelineLayout(m_device, created, nullptr);
		}
	}
	return winner;
}

std::shared_ptr<VulkanGplCache::OwnedPipeline> VulkanGplCache::GetOrCreateVertexInputLibrary(
	const GplVertexInputKey& key,
	bool& outCacheHit,
	VkResult& outResult)
{
	outResult = VK_SUCCESS;
	if (auto existing = LookupLibrary(m_vertexInputTable, key))
	{
		outCacheHit = true;
		m_vertexInputHits.fetch_add(1, std::memory_order_relaxed);
		return existing;
	}

	outCacheHit = false;
	m_vertexInputMisses.fetch_add(1, std::memory_order_relaxed);

	std::vector<VkVertexInputBindingDescription> vkBindings;
	vkBindings.reserve(key.bindings.size());
	for (const auto& b : key.bindings)
		vkBindings.push_back({ b.binding, b.stride, b.inputRate });

	std::vector<VkVertexInputAttributeDescription> vkAttributes;
	vkAttributes.reserve(key.attributes.size());
	for (const auto& a : key.attributes)
		vkAttributes.push_back({ a.location, a.binding, a.format, a.offset });

	std::vector<VkVertexInputBindingDivisorDescriptionKHR> vkDivisors;
	vkDivisors.reserve(key.divisors.size());
	for (const auto& d : key.divisors)
		vkDivisors.push_back({ d.binding, d.divisor });

	VkPipelineVertexInputDivisorStateCreateInfoKHR divisorState{};
	divisorState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR;
	divisorState.vertexBindingDivisorCount = static_cast<uint32_t>(vkDivisors.size());
	divisorState.pVertexBindingDivisors = vkDivisors.empty() ? nullptr : vkDivisors.data();

	VkPipelineVertexInputStateCreateInfo viState{};
	viState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	viState.pNext = vkDivisors.empty() ? nullptr : &divisorState;
	viState.vertexBindingDescriptionCount = static_cast<uint32_t>(vkBindings.size());
	viState.pVertexBindingDescriptions = vkBindings.empty() ? nullptr : vkBindings.data();
	viState.vertexAttributeDescriptionCount = static_cast<uint32_t>(vkAttributes.size());
	viState.pVertexAttributeDescriptions = vkAttributes.empty() ? nullptr : vkAttributes.data();

	VkPipelineInputAssemblyStateCreateInfo iaState{};
	iaState.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	iaState.topology = key.topology;
	iaState.primitiveRestartEnable = key.primitiveRestartEnable;

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;

	VkGraphicsPipelineCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	createInfo.pNext = &libInfo;
	createInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	createInfo.pVertexInputState = &viState;
	createInfo.pInputAssemblyState = &iaState;

	VkPipeline pipeline = VK_NULL_HANDLE;
	outResult = CreateGraphicsPipelineWithRetry(createInfo, pipeline);
	if (outResult != VK_SUCCESS || pipeline == VK_NULL_HANDLE)
		return nullptr;

	auto candidate = std::make_shared<OwnedPipeline>(m_device, m_dispatch.destroyPipeline, pipeline);
	return InsertOrDedupeLibrary(m_vertexInputTable, key, std::move(candidate));
}

std::shared_ptr<VulkanGplCache::OwnedPipeline> VulkanGplCache::GetOrCreatePreRasterizationLibrary(
	const GplPreRasterizationKey& key,
	VkShaderModule vsModule,
	VkShaderModule gsModule,
	bool allowCompile,
	bool useCacheControl,
	bool useRobustnessExt,
	bool& outCacheHit,
	bool& outCompiled,
	VkResult& outResult)
{
	outResult = VK_SUCCESS;
	outCompiled = false;
	if (auto existing = LookupLibrary(m_preRastTable, key))
	{
		outCacheHit = true;
		m_preRastHits.fetch_add(1, std::memory_order_relaxed);
		return existing;
	}

	outCacheHit = false;
	if (!allowCompile && !useCacheControl)
	{
		outResult = VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT;
		return nullptr;
	}

	if (vsModule == VK_NULL_HANDLE || (key.hasGeometryShader && gsModule == VK_NULL_HANDLE))
	{
		outResult = VK_ERROR_INITIALIZATION_FAILED;
		return nullptr;
	}

	const VkRenderPass canonicalRp = GetOrCreateRenderPass(key.renderPassKey, outResult);
	if (outResult != VK_SUCCESS || canonicalRp == VK_NULL_HANDLE)
		return nullptr;

	GplPipelineLayoutKey layoutKey{};
	layoutKey.hasSet0 = true;
	layoutKey.set0 = key.vsLayout;
	layoutKey.hasSet1 = false;
	layoutKey.hasSet2 = key.hasGsLayout;
	if (key.hasGsLayout)
		layoutKey.set2 = key.gsLayout;
	layoutKey.setLayoutCount = key.hasGsLayout ? 3u : 2u;

	const VkPipelineLayout libLayout = GetOrCreatePipelineLayout(layoutKey, outResult);
	if (outResult != VK_SUCCESS || libLayout == VK_NULL_HANDLE)
		return nullptr;

	std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
	uint32_t stageCount = 0;
	stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[stageCount].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[stageCount].module = vsModule;
	stages[stageCount].pName = "main";
	stageCount++;

	if (key.hasGeometryShader)
	{
		stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[stageCount].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
		stages[stageCount].module = gsModule;
		stages[stageCount].pName = "main";
		stageCount++;
	}

	VkPipelineViewportStateCreateInfo viewportState{};
	viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkPipelineRasterizationDepthClipStateCreateInfoEXT depthClipExt{};
	depthClipExt.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
	depthClipExt.depthClipEnable = key.depthClipEnable;

	VkPipelineRasterizationStateCreateInfo rasterizer{};
	rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.pNext = key.hasDepthClipExt ? &depthClipExt : nullptr;
	rasterizer.depthClampEnable = key.depthClampEnable;
	rasterizer.rasterizerDiscardEnable = VK_FALSE;
	rasterizer.polygonMode = key.polygonMode;
	rasterizer.cullMode = key.cullMode;
	rasterizer.frontFace = key.frontFace;
	rasterizer.depthBiasEnable = key.depthBiasEnable;
	rasterizer.lineWidth = std::bit_cast<float>(key.lineWidthBits);

	std::array<VkDynamicState, 4> dynStates{};
	uint32_t dynCount = 0;
	dynStates[dynCount++] = VK_DYNAMIC_STATE_VIEWPORT;
	dynStates[dynCount++] = VK_DYNAMIC_STATE_SCISSOR;
	if (key.depthBiasEnable != VK_FALSE)
		dynStates[dynCount++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
	if (key.useAttachmentFeedbackLoop)
		dynStates[dynCount++] = VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT;

	VkPipelineDynamicStateCreateInfo dynState{};
	dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynState.dynamicStateCount = dynCount;
	dynState.pDynamicStates = dynStates.data();

	const void* nextChain = nullptr;
	VkPipelineRobustnessCreateInfoEXT robustnessInfo{};
	if (useRobustnessExt && key.robustBufferAccess)
	{
		robustnessInfo = MakeRobustnessCreateInfo(nextChain);
		nextChain = &robustnessInfo;
	}

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.pNext = nextChain;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;

	VkGraphicsPipelineCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	createInfo.pNext = &libInfo;
	createInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	if (!allowCompile)
		createInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	createInfo.stageCount = stageCount;
	createInfo.pStages = stages.data();
	createInfo.pViewportState = &viewportState;
	createInfo.pRasterizationState = &rasterizer;
	createInfo.pDynamicState = &dynState;
	createInfo.layout = libLayout;
	createInfo.renderPass = canonicalRp;
	createInfo.subpass = 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	outResult = CreateGraphicsPipelineWithRetry(createInfo, pipeline);
	if (outResult == VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT)
		return nullptr;
	if (outResult != VK_SUCCESS || pipeline == VK_NULL_HANDLE)
		return nullptr;

	m_preRastMisses.fetch_add(1, std::memory_order_relaxed);
	outCompiled = allowCompile;
	auto candidate = std::make_shared<OwnedPipeline>(m_device, m_dispatch.destroyPipeline, pipeline);
	return InsertOrDedupeLibrary(m_preRastTable, key, std::move(candidate));
}

std::shared_ptr<VulkanGplCache::OwnedPipeline> VulkanGplCache::GetOrCreateFragmentShaderLibrary(
	const GplFragmentShaderKey& key,
	VkShaderModule psModule,
	bool allowCompile,
	bool useCacheControl,
	bool useRobustnessExt,
	bool& outCacheHit,
	bool& outCompiled,
	VkResult& outResult)
{
	outResult = VK_SUCCESS;
	outCompiled = false;
	if (auto existing = LookupLibrary(m_fragShaderTable, key))
	{
		outCacheHit = true;
		m_fragShaderHits.fetch_add(1, std::memory_order_relaxed);
		return existing;
	}

	outCacheHit = false;
	if (!allowCompile && !useCacheControl)
	{
		outResult = VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT;
		return nullptr;
	}

	if (psModule == VK_NULL_HANDLE)
	{
		outResult = VK_ERROR_INITIALIZATION_FAILED;
		return nullptr;
	}

	const VkRenderPass canonicalRp = GetOrCreateRenderPass(key.renderPassKey, outResult);
	if (outResult != VK_SUCCESS || canonicalRp == VK_NULL_HANDLE)
		return nullptr;

	GplPipelineLayoutKey layoutKey{};
	layoutKey.hasSet0 = false;
	layoutKey.hasSet1 = true;
	layoutKey.set1 = key.psLayout;
	layoutKey.hasSet2 = false;
	layoutKey.setLayoutCount = 2u;

	const VkPipelineLayout libLayout = GetOrCreatePipelineLayout(layoutKey, outResult);
	if (outResult != VK_SUCCESS || libLayout == VK_NULL_HANDLE)
		return nullptr;

	VkPipelineShaderStageCreateInfo stage{};
	stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stage.module = psModule;
	stage.pName = "main";

	VkPipelineMultisampleStateCreateInfo multisampling{};
	multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.rasterizationSamples = key.rasterizationSamples;
	multisampling.sampleShadingEnable = key.sampleShadingEnable;

	VkPipelineDepthStencilStateCreateInfo dsState{};
	dsState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	dsState.depthTestEnable = key.depthTestEnable;
	dsState.depthWriteEnable = key.depthWriteEnable;
	dsState.depthCompareOp = key.depthCompareOp;
	dsState.depthBoundsTestEnable = key.depthBoundsTestEnable;
	dsState.minDepthBounds = 0.0f;
	dsState.maxDepthBounds = 1.0f;
	dsState.stencilTestEnable = key.stencilTestEnable;
	dsState.front.failOp = key.front.failOp;
	dsState.front.passOp = key.front.passOp;
	dsState.front.depthFailOp = key.front.depthFailOp;
	dsState.front.compareOp = key.front.compareOp;
	dsState.front.compareMask = key.front.compareMask;
	dsState.front.writeMask = key.front.writeMask;
	dsState.front.reference = key.front.reference;
	dsState.back.failOp = key.back.failOp;
	dsState.back.passOp = key.back.passOp;
	dsState.back.depthFailOp = key.back.depthFailOp;
	dsState.back.compareOp = key.back.compareOp;
	dsState.back.compareMask = key.back.compareMask;
	dsState.back.writeMask = key.back.writeMask;
	dsState.back.reference = key.back.reference;

	VkDynamicState feedbackDyn = VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT;
	VkPipelineDynamicStateCreateInfo dynState{};
	dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	if (key.useAttachmentFeedbackLoop)
	{
		dynState.dynamicStateCount = 1;
		dynState.pDynamicStates = &feedbackDyn;
	}

	const void* nextChain = nullptr;
	VkPipelineRobustnessCreateInfoEXT robustnessInfo{};
	if (useRobustnessExt && key.robustBufferAccess)
	{
		robustnessInfo = MakeRobustnessCreateInfo(nextChain);
		nextChain = &robustnessInfo;
	}

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.pNext = nextChain;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;

	VkGraphicsPipelineCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	createInfo.pNext = &libInfo;
	createInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	if (!allowCompile)
		createInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
	createInfo.stageCount = 1;
	createInfo.pStages = &stage;
	createInfo.pMultisampleState = &multisampling;
	createInfo.pDepthStencilState = &dsState;
	createInfo.pDynamicState = key.useAttachmentFeedbackLoop ? &dynState : nullptr;
	createInfo.layout = libLayout;
	createInfo.renderPass = canonicalRp;
	createInfo.subpass = 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	outResult = CreateGraphicsPipelineWithRetry(createInfo, pipeline);
	if (outResult == VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT)
		return nullptr;
	if (outResult != VK_SUCCESS || pipeline == VK_NULL_HANDLE)
		return nullptr;

	m_fragShaderMisses.fetch_add(1, std::memory_order_relaxed);
	outCompiled = allowCompile;
	auto candidate = std::make_shared<OwnedPipeline>(m_device, m_dispatch.destroyPipeline, pipeline);
	return InsertOrDedupeLibrary(m_fragShaderTable, key, std::move(candidate));
}

std::shared_ptr<VulkanGplCache::OwnedPipeline> VulkanGplCache::GetOrCreateFragmentOutputLibrary(
	const GplFragmentOutputKey& key,
	bool& outCacheHit,
	VkResult& outResult)
{
	outResult = VK_SUCCESS;
	if (auto existing = LookupLibrary(m_fragOutputTable, key))
	{
		outCacheHit = true;
		m_fragOutputHits.fetch_add(1, std::memory_order_relaxed);
		return existing;
	}

	outCacheHit = false;
	m_fragOutputMisses.fetch_add(1, std::memory_order_relaxed);

	const VkRenderPass canonicalRp = GetOrCreateRenderPass(key.renderPassKey, outResult);
	if (outResult != VK_SUCCESS || canonicalRp == VK_NULL_HANDLE)
		return nullptr;

	VkPipelineMultisampleStateCreateInfo multisampling{};
	multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.rasterizationSamples = key.rasterizationSamples;
	multisampling.sampleShadingEnable = key.sampleShadingEnable;

	std::array<VkPipelineColorBlendAttachmentState, 8> vkAttachments{};
	const uint32_t count = std::min<uint32_t>(key.attachmentCount, 8u);
	for (uint32_t i = 0; i < count; ++i)
	{
		const auto& a = key.attachments[i];
		vkAttachments[i].blendEnable = a.blendEnable;
		vkAttachments[i].srcColorBlendFactor = a.srcColorBlendFactor;
		vkAttachments[i].dstColorBlendFactor = a.dstColorBlendFactor;
		vkAttachments[i].colorBlendOp = a.colorBlendOp;
		vkAttachments[i].srcAlphaBlendFactor = a.srcAlphaBlendFactor;
		vkAttachments[i].dstAlphaBlendFactor = a.dstAlphaBlendFactor;
		vkAttachments[i].alphaBlendOp = a.alphaBlendOp;
		vkAttachments[i].colorWriteMask = a.colorWriteMask;
	}

	VkPipelineColorBlendStateCreateInfo blendState{};
	blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	blendState.logicOpEnable = key.logicOpEnable;
	blendState.logicOp = key.logicOp;
	blendState.attachmentCount = count;
	blendState.pAttachments = vkAttachments.data();

	std::array<VkDynamicState, 2> dynStates{};
	uint32_t dynCount = 0;
	if (key.usesBlendConstants)
		dynStates[dynCount++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
	if (key.useAttachmentFeedbackLoop)
		dynStates[dynCount++] = VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT;

	VkPipelineDynamicStateCreateInfo dynState{};
	dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynState.dynamicStateCount = dynCount;
	dynState.pDynamicStates = dynStates.data();

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;

	VkGraphicsPipelineCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	createInfo.pNext = &libInfo;
	createInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	createInfo.pMultisampleState = &multisampling;
	createInfo.pColorBlendState = &blendState;
	createInfo.pDynamicState = (dynCount > 0) ? &dynState : nullptr;
	createInfo.renderPass = canonicalRp;
	createInfo.subpass = 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	outResult = CreateGraphicsPipelineWithRetry(createInfo, pipeline);
	if (outResult != VK_SUCCESS || pipeline == VK_NULL_HANDLE)
		return nullptr;

	auto candidate = std::make_shared<OwnedPipeline>(m_device, m_dispatch.destroyPipeline, pipeline);
	return InsertOrDedupeLibrary(m_fragOutputTable, key, std::move(candidate));
}

GplLinkResult VulkanGplCache::CompileAndLink(const GplCompileRequest& request)
{
	GplLinkResult res{};
	if (!m_dispatch.IsComplete() ||
	    m_device == VK_NULL_HANDLE ||
	    request.vertexShaderModule == VK_NULL_HANDLE ||
	    request.pixelShaderModule == VK_NULL_HANDLE ||
	    request.finalPipelineLayout == VK_NULL_HANDLE ||
	    request.finalRenderPass == VK_NULL_HANDLE)
	{
		res.status = GplLinkStatus::FallbackMonolithic;
		res.lastVkResult = VK_ERROR_INITIALIZATION_FAILED;
		return res;
	}

	GplFragmentShaderKey fragShaderKey = request.fragShaderKey;
	CanonicalizeFragmentShaderKey(fragShaderKey);
	GplFragmentOutputKey fragOutputKey = request.fragOutputKey;
	CanonicalizeFragmentOutputKey(fragOutputKey);

	// Resolve shader-bearing libraries first so non-blocking probes bail before allocating fixed-function libraries.
	bool preRastCompiled = false;
	VkResult vkRes = VK_SUCCESS;
	auto preRastLib = GetOrCreatePreRasterizationLibrary(
		request.preRastKey,
		request.vertexShaderModule,
		request.geometryShaderModule,
		request.allowShaderLibraryCompile,
		request.usePipelineCacheControl,
		request.usePipelineRobustnessExt,
		res.preRastCacheHit,
		preRastCompiled,
		vkRes);
	if (!preRastLib)
	{
		res.lastVkResult = vkRes;
		res.status = (vkRes == VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT)
			? GplLinkStatus::CompileRequired
			: GplLinkStatus::FallbackMonolithic;
		return res;
	}

	bool fragShaderCompiled = false;
	auto fragShaderLib = GetOrCreateFragmentShaderLibrary(
		fragShaderKey,
		request.pixelShaderModule,
		request.allowShaderLibraryCompile,
		request.usePipelineCacheControl,
		request.usePipelineRobustnessExt,
		res.fragShaderCacheHit,
		fragShaderCompiled,
		vkRes);
	if (!fragShaderLib)
	{
		res.lastVkResult = vkRes;
		res.status = (vkRes == VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT)
			? GplLinkStatus::CompileRequired
			: GplLinkStatus::FallbackMonolithic;
		return res;
	}

	auto viLib = GetOrCreateVertexInputLibrary(request.vertexInputKey, res.vertexInputCacheHit, vkRes);
	if (!viLib)
	{
		res.lastVkResult = vkRes;
		res.status = GplLinkStatus::FallbackMonolithic;
		return res;
	}

	auto fragOutLib = GetOrCreateFragmentOutputLibrary(fragOutputKey, res.fragOutputCacheHit, vkRes);
	if (!fragOutLib)
	{
		res.lastVkResult = vkRes;
		res.status = GplLinkStatus::FallbackMonolithic;
		return res;
	}

	std::array<VkPipeline, 4> libraries = {
		viLib->pipeline,
		preRastLib->pipeline,
		fragShaderLib->pipeline,
		fragOutLib->pipeline
	};

	VkPipelineLibraryCreateInfoKHR libLinkInfo{};
	libLinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
	libLinkInfo.libraryCount = static_cast<uint32_t>(libraries.size());
	libLinkInfo.pLibraries = libraries.data();

	VkGraphicsPipelineCreateInfo linkCreateInfo{};
	linkCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	linkCreateInfo.pNext = &libLinkInfo;
	linkCreateInfo.flags = 0; // Fast-link without link-time optimization
	linkCreateInfo.stageCount = 0;
	linkCreateInfo.pStages = nullptr;
	linkCreateInfo.layout = request.finalPipelineLayout;
	linkCreateInfo.renderPass = request.finalRenderPass;
	linkCreateInfo.subpass = 0;

	VkPipeline linkedPipeline = VK_NULL_HANDLE;
	vkRes = CreateGraphicsPipelineWithRetry(linkCreateInfo, linkedPipeline);
	res.lastVkResult = vkRes;
	if (vkRes != VK_SUCCESS || linkedPipeline == VK_NULL_HANDLE)
	{
		m_linksFailed.fetch_add(1, std::memory_order_relaxed);
		res.status = GplLinkStatus::FallbackMonolithic;
		return res;
	}

	m_linksSucceeded.fetch_add(1, std::memory_order_relaxed);
	res.pipeline = linkedPipeline;
	res.status = (preRastCompiled || fragShaderCompiled)
		? GplLinkStatus::LinkedAfterCompile
		: GplLinkStatus::LinkedFast;
	return res;
}
