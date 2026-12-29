#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace VKRBackbufferBlit
{
	template <typename THandle>
	constexpr uint64_t HandleToU64(THandle handle) noexcept
	{
		if constexpr (std::is_pointer_v<THandle>)
			return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
		else
			return static_cast<uint64_t>(handle);
	}

	struct DescriptorKey
	{
		uint64_t viewPtr{ 0 };
		uint64_t viewUniqueId{ 0 };
		uint64_t samplerHandle{ 0 };
		uint64_t layoutHandle{ 0 };

		bool operator==(const DescriptorKey& other) const noexcept = default;
	};

	struct DescriptorKeyHash
	{
		static constexpr uint64_t Mix64(uint64_t x) noexcept
		{
			x += 0x9e3779b97f4a7c15ull;
			x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
			x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
			return x ^ (x >> 31);
		}

		size_t operator()(const DescriptorKey& k) const noexcept
		{
			uint64_t h = Mix64(k.viewPtr);
			h ^= Mix64(k.viewUniqueId + 0x517cc1b727220a95ull);
			h ^= Mix64(k.samplerHandle + 0x94d049bb133111ebull);
			h ^= Mix64(k.layoutHandle + 0xbf58476d1ce4e5b9ull);
			return static_cast<size_t>(Mix64(h));
		}
	};

	template <typename TViewPtr, typename TSampler, typename TLayout>
	constexpr DescriptorKey MakeDescriptorKey(TViewPtr viewPtr, uint64_t viewUniqueId, TSampler sampler, TLayout layout) noexcept
	{
		return DescriptorKey{
			HandleToU64(viewPtr),
			viewUniqueId,
			HandleToU64(sampler),
			HandleToU64(layout)
		};
	}

	// Descriptor set cache for TV/DRC backbuffer blits.
	// Keys on a structured tuple including a monotonic 64-bit view unique ID so allocator
	// pointer reuse combined with driver VkSampler handle reuse (ABA) can never alias a
	// destroyed image view, and tracks entries by owning LatteTextureViewVk unique ID for
	// O(1) eviction on view deletion.
	template <typename TDescriptorSet>
	class DescriptorCache
	{
	public:
		using Key = DescriptorKey;

		TDescriptorSet Find(const Key& key) const noexcept
		{
			const auto it = m_entries.find(key);
			if (it == m_entries.cend())
				return TDescriptorSet{};
			return it->second.descriptorSet;
		}

		// Inserts a new entry. Returns true if inserted, or false if the key already exists
		// (leaving the existing entry untouched so callers cannot silently overwrite/leak).
		bool Insert(const Key& key, uint64_t ownerTextureViewId, TDescriptorSet descriptorSet)
		{
			auto [it, inserted] = m_entries.try_emplace(key, Entry{ descriptorSet, ownerTextureViewId });
			if (!inserted)
				return false;
			m_keysByOwner[ownerTextureViewId].push_back(key);
			return true;
		}

		// Evicts all cached descriptor sets associated with ownerTextureViewId and invokes
		// onRelease(descriptorSet) for each evicted entry.
		template <typename ReleaseFn>
		size_t EvictByOwner(uint64_t ownerTextureViewId, ReleaseFn&& onRelease)
		{
			if (m_entries.empty())
				return 0;
			const auto ownerIt = m_keysByOwner.find(ownerTextureViewId);
			if (ownerIt == m_keysByOwner.end())
				return 0;

			std::vector<Key> keys = std::move(ownerIt->second);
			m_keysByOwner.erase(ownerIt);

			size_t evicted = 0;
			for (const auto& key : keys)
			{
				const auto entryIt = m_entries.find(key);
				if (entryIt != m_entries.end())
				{
					TDescriptorSet ds = entryIt->second.descriptorSet;
					m_entries.erase(entryIt);
					++evicted;
					onRelease(ds);
				}
			}
			return evicted;
		}

		// Evicts all cached descriptor sets matching a specific VKRObjectTextureView unique ID.
		template <typename ReleaseFn>
		size_t EvictByViewUniqueId(uint64_t viewUniqueId, ReleaseFn&& onRelease)
		{
			if (m_entries.empty())
				return 0;

			std::vector<std::pair<Key, Entry>> removed;
			for (auto it = m_entries.begin(); it != m_entries.end();)
			{
				if (it->first.viewUniqueId == viewUniqueId)
				{
					removed.emplace_back(it->first, it->second);
					it = m_entries.erase(it);
				}
				else
				{
					++it;
				}
			}

			for (const auto& [key, entry] : removed)
			{
				auto ownerIt = m_keysByOwner.find(entry.ownerTextureViewId);
				if (ownerIt != m_keysByOwner.end())
				{
					auto& vec = ownerIt->second;
					for (auto vit = vec.begin(); vit != vec.end(); ++vit)
					{
						if (*vit == key)
						{
							vec.erase(vit);
							break;
						}
					}
					if (vec.empty())
						m_keysByOwner.erase(ownerIt);
				}
			}

			for (const auto& [key, entry] : removed)
				onRelease(entry.descriptorSet);

			return removed.size();
		}

		// Evicts all cached descriptor sets and invokes onRelease(descriptorSet) for each.
		template <typename ReleaseFn>
		size_t Clear(ReleaseFn&& onRelease)
		{
			if (m_entries.empty())
			{
				m_keysByOwner.clear();
				return 0;
			}

			auto entries = std::move(m_entries);
			m_entries.clear();
			m_keysByOwner.clear();

			for (auto& [key, entry] : entries)
				onRelease(entry.descriptorSet);

			return entries.size();
		}

		size_t Size() const noexcept { return m_entries.size(); }
		size_t OwnerCount() const noexcept { return m_keysByOwner.size(); }
		bool Empty() const noexcept { return m_entries.empty(); }

	private:
		struct Entry
		{
			TDescriptorSet descriptorSet{};
			uint64_t ownerTextureViewId{ 0 };
		};

		std::unordered_map<Key, Entry, DescriptorKeyHash> m_entries;
		std::unordered_map<uint64_t, std::vector<Key>> m_keysByOwner;
	};
}
