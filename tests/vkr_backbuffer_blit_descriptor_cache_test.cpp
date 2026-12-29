// Unit tests for Vulkan backbuffer blit descriptor set cache lifetime, eviction,
// and pointer/sampler ABA immunity.
// Verifies that:
// 1. Deleting a texture view evicts its cached backbuffer blit descriptor set(s)
//    and returns them cleanly to the descriptor pool (with deferred GPU fence safety).
// 2. A new texture view allocated at the exact same pointer address with a reused
//    VkSampler handle (pointer/sampler ABA) NEVER aliases an evicted or stale entry.
// 3. Distinct (view, sampler) pairs with equal raw pointer sums never collide.
// 4. 500+ repeated match allocate -> blit-cache -> invalidate cycles stay strictly
//    bounded with zero map leaks and zero descriptor pool exhaustion.

#include "Cafe/HW/Latte/Renderer/Vulkan/VKRBackbufferBlitDescriptorCache.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vkr_backbuffer_blit_descriptor_cache_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VKBB_CHECK(expr) Check((expr), #expr, __LINE__)

	struct FakeTextureViewObj
	{
		uint64_t uniqueId{ 0 };
		int refCount{ 0 };
	};

	struct FakeDescriptorSetObj
	{
		uint64_t id{ 0 };
		uint64_t lastCmdBufferId{ 0 };
		FakeTextureViewObj* referencedView{ nullptr };
		bool freed{ false };
	};

	struct FakeDescriptorPool
	{
		size_t maxSets{ 16 };
		size_t liveSets{ 0 };
		size_t totalAllocated{ 0 };
		size_t totalFreed{ 0 };
		size_t peakLiveSets{ 0 };
		uint64_t nextId{ 1 };
		std::vector<std::unique_ptr<FakeDescriptorSetObj>> storage;

		FakeDescriptorSetObj* Allocate(FakeTextureViewObj* view, uint64_t cmdBufferId)
		{
			if (liveSets >= maxSets)
				return nullptr;
			auto obj = std::make_unique<FakeDescriptorSetObj>();
			obj->id = nextId++;
			obj->lastCmdBufferId = cmdBufferId;
			obj->referencedView = view;
			if (view)
				++view->refCount;
			FakeDescriptorSetObj* ptr = obj.get();
			storage.push_back(std::move(obj));
			++liveSets;
			++totalAllocated;
			if (liveSets > peakLiveSets)
				peakLiveSets = liveSets;
			return ptr;
		}

		void Destroy(FakeDescriptorSetObj* obj)
		{
			if (!obj || obj->freed)
				return;
			obj->freed = true;
			if (obj->referencedView)
				--obj->referencedView->refCount;
			--liveSets;
			++totalFreed;
		}
	};

	struct FakeDestructionQueue
	{
		uint64_t finishedCmdBufferCount{ 0 };
		FakeDescriptorPool* pool{ nullptr };
		std::vector<FakeDescriptorSetObj*> pending;

		bool HasFinished(uint64_t cmdBufferId) const noexcept
		{
			return finishedCmdBufferCount > cmdBufferId;
		}

		void Release(FakeDescriptorSetObj* obj)
		{
			if (!obj)
				return;
			if (HasFinished(obj->lastCmdBufferId))
				pool->Destroy(obj);
			else
				pending.push_back(obj);
		}

		void Process()
		{
			for (auto it = pending.begin(); it != pending.end();)
			{
				if (HasFinished((*it)->lastCmdBufferId))
				{
					pool->Destroy(*it);
					it = pending.erase(it);
				}
				else
				{
					++it;
				}
			}
		}
	};

	void TestDeleteEvictsAndPointerAbaNeverCollides()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;
		FakeDestructionQueue dq;
		dq.pool = &pool;
		dq.finishedCmdBufferCount = 10; // GPU already idle past cmdBuffer 1

		const uintptr_t recycledViewAddress = 0x000001A2B3C40000ull;
		const uint64_t reusedSamplerHandle = 0x00000000CAFE0001ull;
		const uint64_t layoutHandle = 0x00000000BEEF0001ull;

		FakeTextureViewObj viewA{ 101, 0 };
		const auto keyA = VKRBackbufferBlit::MakeDescriptorKey(
			reinterpret_cast<void*>(recycledViewAddress), viewA.uniqueId, reusedSamplerHandle, layoutHandle);

		VKBB_CHECK(cache.Find(keyA) == nullptr);
		FakeDescriptorSetObj* dsA = pool.Allocate(&viewA, 1);
		VKBB_CHECK(dsA != nullptr);
		VKBB_CHECK(cache.Insert(keyA, 1001, dsA));
		VKBB_CHECK(cache.Find(keyA) == dsA);
		VKBB_CHECK(cache.Size() == 1);
		VKBB_CHECK(cache.OwnerCount() == 1);
		VKBB_CHECK(pool.liveSets == 1);

		// Delete LatteTextureViewVk owner 1001 -> must evict & free dsA
		const size_t evicted = cache.EvictByOwner(1001, [&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
		VKBB_CHECK(evicted == 1);
		VKBB_CHECK(cache.Size() == 0);
		VKBB_CHECK(cache.OwnerCount() == 0);
		VKBB_CHECK(dsA->freed);
		VKBB_CHECK(pool.liveSets == 0);
		VKBB_CHECK(viewA.refCount == 0);

		// Allocate new viewB at the EXACT SAME pointer address with the EXACT SAME VkSampler handle (pointer ABA)
		FakeTextureViewObj viewB{ 102, 0 };
		const auto keyB = VKRBackbufferBlit::MakeDescriptorKey(
			reinterpret_cast<void*>(recycledViewAddress), viewB.uniqueId, reusedSamplerHandle, layoutHandle);

		VKBB_CHECK(cache.Find(keyB) == nullptr);
		FakeDescriptorSetObj* dsB = pool.Allocate(&viewB, 2);
		VKBB_CHECK(dsB != nullptr);
		VKBB_CHECK(dsB != dsA);
		VKBB_CHECK(cache.Insert(keyB, 1002, dsB));
		VKBB_CHECK(cache.Find(keyB) == dsB);
		VKBB_CHECK(!dsB->freed);
		VKBB_CHECK(cache.Size() == 1);

		cache.Clear([&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
		VKBB_CHECK(cache.Empty());
		VKBB_CHECK(pool.liveSets == 0);
	}

	void TestMonotonicUniqueIdPreventsAbaEvenWithoutEviction()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;

		const uintptr_t recycledViewAddress = 0x0000020000001000ull;
		const uint64_t reusedSamplerHandle = 0x00000000CAFE0002ull;
		const uint64_t layoutHandle = 0x00000000BEEF0001ull;

		FakeTextureViewObj viewOld{ 500, 0 };
		FakeTextureViewObj viewNew{ 501, 0 };
		const auto keyOld = VKRBackbufferBlit::MakeDescriptorKey(
			reinterpret_cast<void*>(recycledViewAddress), viewOld.uniqueId, reusedSamplerHandle, layoutHandle);
		const auto keyNew = VKRBackbufferBlit::MakeDescriptorKey(
			reinterpret_cast<void*>(recycledViewAddress), viewNew.uniqueId, reusedSamplerHandle, layoutHandle);

		FakeDescriptorSetObj* dsOld = pool.Allocate(&viewOld, 1);
		VKBB_CHECK(cache.Insert(keyOld, 2001, dsOld));
		// Even before evicting keyOld, keyNew at the exact same address + sampler MUST miss.
		VKBB_CHECK(cache.Find(keyNew) == nullptr);

		cache.Clear([&](FakeDescriptorSetObj* ds) { pool.Destroy(ds); });
		VKBB_CHECK(pool.liveSets == 0);
	}

	void TestEqualPointerSumsDoNotCollide()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;
		const uint64_t layoutHandle = 0x00000000BEEF0001ull;

		// (0x1000 + 0x2000) == (0x1500 + 0x1B00) == 0x3000
		FakeTextureViewObj view1{ 701, 0 };
		FakeTextureViewObj view2{ 702, 0 };
		const auto key1 = VKRBackbufferBlit::MakeDescriptorKey(
			reinterpret_cast<void*>(uintptr_t{ 0x1000 }), view1.uniqueId, uint64_t{ 0x2000 }, layoutHandle);
		const auto key2 = VKRBackbufferBlit::MakeDescriptorKey(
			reinterpret_cast<void*>(uintptr_t{ 0x1500 }), view2.uniqueId, uint64_t{ 0x1B00 }, layoutHandle);

		FakeDescriptorSetObj* ds1 = pool.Allocate(&view1, 1);
		FakeDescriptorSetObj* ds2 = pool.Allocate(&view2, 1);
		VKBB_CHECK(cache.Insert(key1, 3001, ds1));
		VKBB_CHECK(cache.Find(key2) == nullptr);
		VKBB_CHECK(cache.Insert(key2, 3002, ds2));
		VKBB_CHECK(cache.Find(key1) == ds1);
		VKBB_CHECK(cache.Find(key2) == ds2);
		VKBB_CHECK(cache.Size() == 2);

		cache.Clear([&](FakeDescriptorSetObj* ds) { pool.Destroy(ds); });
		VKBB_CHECK(pool.liveSets == 0);
	}

	void TestMultiSamplerOwnerEvictionAndInFlightDeferral()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;
		FakeDestructionQueue dq;
		dq.pool = &pool;
		dq.finishedCmdBufferCount = 7; // cmdBuffer 7 is still in flight on GPU!

		const uint64_t layoutHandle = 0x00000000BEEF0001ull;
		FakeTextureViewObj view{ 801, 0 };
		const auto keyNearest = VKRBackbufferBlit::MakeDescriptorKey(&view, view.uniqueId, uint64_t{ 0xAAA0 }, layoutHandle);
		const auto keyLinear = VKRBackbufferBlit::MakeDescriptorKey(&view, view.uniqueId, uint64_t{ 0xAAA1 }, layoutHandle);

		FakeDescriptorSetObj* dsNearest = pool.Allocate(&view, 7);
		FakeDescriptorSetObj* dsLinear = pool.Allocate(&view, 7);
		VKBB_CHECK(cache.Insert(keyNearest, 4001, dsNearest));
		VKBB_CHECK(cache.Insert(keyLinear, 4001, dsLinear));
		VKBB_CHECK(cache.Size() == 2);
		VKBB_CHECK(cache.OwnerCount() == 1);
		VKBB_CHECK(view.refCount == 2);

		// Evict while cmdBuffer 7 is still in flight:
		// cache must drop entries immediately, while GPU resources remain alive until fence signals.
		const size_t evicted = cache.EvictByOwner(4001, [&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
		VKBB_CHECK(evicted == 2);
		VKBB_CHECK(cache.Empty());
		VKBB_CHECK(cache.OwnerCount() == 0);
		VKBB_CHECK(cache.Find(keyNearest) == nullptr);
		VKBB_CHECK(cache.Find(keyLinear) == nullptr);
		VKBB_CHECK(!dsNearest->freed && !dsLinear->freed);
		VKBB_CHECK(view.refCount == 2);
		VKBB_CHECK(dq.pending.size() == 2);

		// GPU finishes cmdBuffer 7 -> ProcessDestructionQueue frees both descriptor sets and drops view refs to 0.
		dq.finishedCmdBufferCount = 8;
		dq.Process();
		VKBB_CHECK(dsNearest->freed && dsLinear->freed);
		VKBB_CHECK(view.refCount == 0);
		VKBB_CHECK(pool.liveSets == 0);
		VKBB_CHECK(dq.pending.empty());
	}

	void Test500MatchesBoundedPoolAndZeroMapLeak()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;
		pool.maxSets = 16; // Deliberately tiny pool: 500 matches * 4 sets = 2000 allocations would exhaust immediately on any leak.
		FakeDestructionQueue dq;
		dq.pool = &pool;

		const uint64_t layoutHandle = 0x00000000BEEF0001ull;
		const uintptr_t recycledSlots[2] = { 0x0000030000010000ull, 0x0000030000010080ull };
		const uint64_t reusedSamplers[2] = { 0x000000005A000001ull, 0x000000005A000002ull };

		uint64_t nextUniqueId = 1;
		uint64_t cmdBufferId = 1;

		for (int match = 0; match < 500; ++match)
		{
			FakeTextureViewObj tvView{ nextUniqueId++, 0 };
			FakeTextureViewObj drcView{ nextUniqueId++, 0 };
			const uint64_t tvOwnerId = nextUniqueId++;
			const uint64_t drcOwnerId = nextUniqueId++;

			// Simulate TV + DRC scanbuffers blitted with both nearest and linear filters across multiple frames
			for (int frame = 0; frame < 3; ++frame)
			{
				for (int target = 0; target < 2; ++target)
				{
					FakeTextureViewObj& viewObj = (target == 0) ? tvView : drcView;
					const uint64_t ownerId = (target == 0) ? tvOwnerId : drcOwnerId;
					for (int filter = 0; filter < 2; ++filter)
					{
						const auto key = VKRBackbufferBlit::MakeDescriptorKey(
							reinterpret_cast<void*>(recycledSlots[target]),
							viewObj.uniqueId,
							reusedSamplers[filter],
							layoutHandle);
						FakeDescriptorSetObj* ds = cache.Find(key);
						if (!ds)
						{
							ds = pool.Allocate(&viewObj, cmdBufferId);
							VKBB_CHECK(ds != nullptr);
							if (!ds)
								return;
							VKBB_CHECK(cache.Insert(key, ownerId, ds));
						}
						else
						{
							VKBB_CHECK(!ds->freed);
							VKBB_CHECK(ds->referencedView == &viewObj);
							ds->lastCmdBufferId = cmdBufferId;
						}
					}
				}
				++cmdBufferId;
			}

			VKBB_CHECK(cache.Size() == 4);
			VKBB_CHECK(cache.OwnerCount() == 2);
			VKBB_CHECK(pool.liveSets == 4);

			// Simulate RestoreBaseSnapshot -> ASYNC_CMD_INVALIDATE_GPU_CACHES:
			// 1. Flush(true) completes all GPU work
			dq.finishedCmdBufferCount = cmdBufferId + 1;
			// 2. LatteTC_UnloadAllTextures() deletes views (alternate between per-view eviction and full clear)
			if ((match & 1) == 0)
			{
				cache.EvictByOwner(tvOwnerId, [&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
				cache.EvictByOwner(drcOwnerId, [&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
			}
			// 3. InvalidateTextureDescriptorCaches() clears any remaining entries + drains destruction queue
			cache.Clear([&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
			dq.Process();

			VKBB_CHECK(cache.Empty());
			VKBB_CHECK(cache.OwnerCount() == 0);
			VKBB_CHECK(pool.liveSets == 0);
			VKBB_CHECK(tvView.refCount == 0);
			VKBB_CHECK(drcView.refCount == 0);
		}

		VKBB_CHECK(pool.totalAllocated == 500u * 4u);
		VKBB_CHECK(pool.totalFreed == 500u * 4u);
		VKBB_CHECK(pool.peakLiveSets == 4u);
		VKBB_CHECK(pool.liveSets == 0u);
	}

	void Test500MatchesUniqueAddressesNeverExhaustPool()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;
		pool.maxSets = 8; // Without eviction, 500 unique addresses * 2 sets = 1000 would fail at match 4.
		FakeDestructionQueue dq;
		dq.pool = &pool;

		const uint64_t layoutHandle = 0x00000000BEEF0001ull;
		uint64_t nextUniqueId = 1;
		uint64_t cmdBufferId = 1;

		for (int match = 0; match < 500; ++match)
		{
			FakeTextureViewObj view{ nextUniqueId++, 0 };
			const uint64_t ownerId = nextUniqueId++;
			const uintptr_t uniqueAddr = 0x0000040000000000ull + static_cast<uintptr_t>(match) * 0x100u;

			for (int filter = 0; filter < 2; ++filter)
			{
				const auto key = VKRBackbufferBlit::MakeDescriptorKey(
					reinterpret_cast<void*>(uniqueAddr),
					view.uniqueId,
					uint64_t{ 0x5B000000ull } + static_cast<uint64_t>(filter),
					layoutHandle);
				FakeDescriptorSetObj* ds = pool.Allocate(&view, cmdBufferId);
				VKBB_CHECK(ds != nullptr);
				if (!ds)
					return;
				VKBB_CHECK(cache.Insert(key, ownerId, ds));
				// Duplicate insert of the same key must be rejected cleanly without overwriting.
				VKBB_CHECK(!cache.Insert(key, ownerId, ds));
			}

			dq.finishedCmdBufferCount = ++cmdBufferId;
			const size_t evicted = cache.EvictByOwner(ownerId, [&](FakeDescriptorSetObj* ds) { dq.Release(ds); });
			VKBB_CHECK(evicted == 2);
			VKBB_CHECK(cache.Empty());
			VKBB_CHECK(pool.liveSets == 0);
		}

		VKBB_CHECK(pool.totalAllocated == 1000u);
		VKBB_CHECK(pool.totalFreed == 1000u);
		VKBB_CHECK(pool.peakLiveSets == 2u);
	}

	void TestEvictByViewUniqueIdCleansOwnerIndex()
	{
		VKRBackbufferBlit::DescriptorCache<FakeDescriptorSetObj*> cache;
		FakeDescriptorPool pool;
		const uint64_t layoutHandle = 0x00000000BEEF0001ull;

		FakeTextureViewObj view{ 901, 0 };
		const auto key0 = VKRBackbufferBlit::MakeDescriptorKey(&view, view.uniqueId, uint64_t{ 1 }, layoutHandle);
		const auto key1 = VKRBackbufferBlit::MakeDescriptorKey(&view, view.uniqueId, uint64_t{ 2 }, layoutHandle);

		FakeDescriptorSetObj* ds0 = pool.Allocate(&view, 1);
		FakeDescriptorSetObj* ds1 = pool.Allocate(&view, 1);
		VKBB_CHECK(cache.Insert(key0, 9001, ds0));
		VKBB_CHECK(cache.Insert(key1, 9001, ds1));
		VKBB_CHECK(cache.Size() == 2);
		VKBB_CHECK(cache.OwnerCount() == 1);

		const size_t evicted = cache.EvictByViewUniqueId(901, [&](FakeDescriptorSetObj* ds) { pool.Destroy(ds); });
		VKBB_CHECK(evicted == 2);
		VKBB_CHECK(cache.Empty());
		VKBB_CHECK(cache.OwnerCount() == 0);
		VKBB_CHECK(pool.liveSets == 0);
	}

	void TestBackbufferBlitPipelineCacheStructuredKeyAndRenderPassEviction()
	{
		VKRBackbufferBlit::PipelineCache<uint64_t> cache;

		void* vsA = reinterpret_cast<void*>(0x0000020000001000ull);
		void* fsA = reinterpret_cast<void*>(0x0000020000002000ull);
		void* vsB = reinterpret_cast<void*>(0x0000020000001002ull);
		void* fsB = reinterpret_cast<void*>(0x0000020000001FFEull); // vsA + fsA == vsB + fsB!

		const uint64_t modVs1 = 0x1001ull;
		const uint64_t modFs1 = 0x2001ull;
		const uint64_t modFs2 = 0x2002ull;
		const uint64_t layout1 = 0x3001ull;
		const uint64_t rpDecoupled = 0x4001ull;
		const uint64_t rpSwapchain = 0x4002ull;
		const uint64_t rpPad = 0x4003ull;
		const uint32_t fmtBgra8 = 44u;
		const uint32_t fmtRgba8 = 37u;

		// 1. Equal pointer sums (and swapped vs/fs) must produce distinct structured keys!
		const auto kBase = VKRBackbufferBlit::MakePipelineKey(vsA, modVs1, fsA, modFs1, layout1, rpDecoupled, fmtBgra8, false);
		const auto kSameSum = VKRBackbufferBlit::MakePipelineKey(vsB, modVs1, fsB, modFs1, layout1, rpDecoupled, fmtBgra8, false);
		const auto kSwapped = VKRBackbufferBlit::MakePipelineKey(fsA, modVs1, vsA, modFs1, layout1, rpDecoupled, fmtBgra8, false);
		const auto kDiffMod = VKRBackbufferBlit::MakePipelineKey(vsA, modVs1, fsA, modFs2, layout1, rpDecoupled, fmtBgra8, false);
		const auto kDiffRp = VKRBackbufferBlit::MakePipelineKey(vsA, modVs1, fsA, modFs1, layout1, rpSwapchain, fmtBgra8, false);
		const auto kDiffFmt = VKRBackbufferBlit::MakePipelineKey(vsA, modVs1, fsA, modFs1, layout1, rpSwapchain, fmtRgba8, false);
		const auto kPadView = VKRBackbufferBlit::MakePipelineKey(vsA, modVs1, fsA, modFs1, layout1, rpPad, fmtBgra8, true);

		VKBB_CHECK(cache.Insert(kBase, 101ull));
		VKBB_CHECK(!cache.Insert(kBase, 999ull)); // duplicate insert rejected cleanly
		VKBB_CHECK(cache.Insert(kSameSum, 102ull));
		VKBB_CHECK(cache.Insert(kSwapped, 103ull));
		VKBB_CHECK(cache.Insert(kDiffMod, 104ull));
		VKBB_CHECK(cache.Insert(kDiffRp, 105ull));
		VKBB_CHECK(cache.Insert(kDiffFmt, 106ull));
		VKBB_CHECK(cache.Insert(kPadView, 107ull));
		VKBB_CHECK(cache.Size() == 7u);

		VKBB_CHECK(cache.Find(kBase) == 101ull);
		VKBB_CHECK(cache.Find(kSameSum) == 102ull);
		VKBB_CHECK(cache.Find(kSwapped) == 103ull);
		VKBB_CHECK(cache.Find(kDiffMod) == 104ull);
		VKBB_CHECK(cache.Find(kDiffRp) == 105ull);
		VKBB_CHECK(cache.Find(kDiffFmt) == 106ull);
		VKBB_CHECK(cache.Find(kPadView) == 107ull);

		// 2. ShutdownDecoupledPresent() / RecreateSwapchain() evicts strictly pipelines bound to
		//    the outgoing VkRenderPass while preserving unrelated renderpasses.
		std::vector<uint64_t> destroyed;
		const size_t evictedDecoupled = cache.EvictByRenderPass(
			rpDecoupled, [&](uint64_t p) { destroyed.push_back(p); });
		VKBB_CHECK(evictedDecoupled == 4u);
		VKBB_CHECK(destroyed.size() == 4u);
		VKBB_CHECK(cache.Find(kBase) == 0ull);
		VKBB_CHECK(cache.Find(kDiffRp) == 105ull);
		VKBB_CHECK(cache.Find(kDiffFmt) == 106ull);
		VKBB_CHECK(cache.Find(kPadView) == 107ull);

		const size_t evictedSwapchain = cache.EvictByRenderPass(
			rpSwapchain, [&](uint64_t p) { destroyed.push_back(p); });
		VKBB_CHECK(evictedSwapchain == 2u);
		VKBB_CHECK(cache.Size() == 1u);
		VKBB_CHECK(cache.Find(kPadView) == 107ull);

		const size_t cleared = cache.Clear([&](uint64_t p) { destroyed.push_back(p); });
		VKBB_CHECK(cleared == 1u);
		VKBB_CHECK(cache.Empty());
		VKBB_CHECK(destroyed.size() == 7u);
	}

	void TestShutdownDestructionQueueForceDrainTerminatesAfterSubmitThrow()
	{
		// Simulate ~VulkanRenderer() after SubmitCommandBuffer()/WaitCommandBufferFinished() throws:
		// WaitDeviceIdle() returned, but m_countCommandBufferFinished did NOT advance past
		// m_numSubmittedCmdBuffers. Previously, canDestroy() stayed permanently false and
		// `while (!m_destructionQueue.empty()) ProcessDestructionQueue();` spun forever at 100% CPU.
		struct MockDestructibleObj
		{
			uint64_t lastCmdBufferId{ 0 };
			MockDestructibleObj* childToReleaseOnDelete{ nullptr };
		};

		uint64_t numSubmittedCmdBuffers = 42ull;
		uint64_t countCommandBufferFinished = 41ull; // stuck behind numSubmittedCmdBuffers after throw!

		auto canDestroy = [&](const MockDestructibleObj* o) noexcept -> bool {
			return countCommandBufferFinished > o->lastCmdBufferId;
		};

		std::vector<MockDestructibleObj*> queue;
		auto* child = new MockDestructibleObj{ 42ull, nullptr };
		auto* parent = new MockDestructibleObj{ 42ull, child };
		auto* retiredPipeline = new MockDestructibleObj{ 42ull, nullptr };
		queue.push_back(parent);
		queue.push_back(retiredPipeline);

		// Confirm precondition: before force-advance, none of these objects are destroyable.
		VKBB_CHECK(!canDestroy(parent));
		VKBB_CHECK(!canDestroy(retiredPipeline));

		bool lockHeld = false;
		size_t destroyedObjs = 0;
		const auto drainResult = VKRBackbufferBlit::ForceDrainDestructionQueueAfterDeviceIdle(
			queue,
			numSubmittedCmdBuffers,
			countCommandBufferFinished,
			[&]() {
				VKBB_CHECK(!lockHeld); // must never recursively deadlock
				lockHeld = true;
			},
			[&]() {
				VKBB_CHECK(lockHeld);
				lockHeld = false;
			},
			[&](const MockDestructibleObj* obj) {
				VKBB_CHECK(lockHeld);
				return canDestroy(obj);
			},
			[&](MockDestructibleObj* obj) {
				VKBB_CHECK(!lockHeld); // destructors must run outside the queue spinlock!
				VKBB_CHECK(canDestroy(obj));
				if (obj->childToReleaseOnDelete)
				{
					// Simulate a destructor cascading a child onto m_destructionQueue.
					VKBB_CHECK(!lockHeld);
					lockHeld = true;
					queue.push_back(obj->childToReleaseOnDelete);
					lockHeld = false;
				}
				delete obj;
				++destroyedObjs;
			});

		VKBB_CHECK(!lockHeld);
		VKBB_CHECK(countCommandBufferFinished == numSubmittedCmdBuffers + 1ull);
		VKBB_CHECK(queue.empty());
		VKBB_CHECK(drainResult.destroyed == 3u);
		VKBB_CHECK(drainResult.remaining == 0u);
		VKBB_CHECK(destroyedObjs == 3u);
	}

	struct MockRefCountedObj
	{
		int id{ 0 };
		uint64_t lastCmdBufferId{ 0 };
		int refCount{ 0 };
		bool destroyed{ false };
		std::vector<MockRefCountedObj*> refs;
		std::vector<MockRefCountedObj*> cascadeOnDelete;

		void AddRef(MockRefCountedObj* child)
		{
			refs.push_back(child);
			++child->refCount;
		}
	};

	void TestShutdownDestructionQueueRespectsRefCountOrderChildBeforeParent()
	{
		uint64_t numSubmittedCmdBuffers = 99ull;
		uint64_t countCommandBufferFinished = 98ull;

		auto canDestroy = [&](const MockRefCountedObj* o) noexcept -> bool {
			return o->refCount == 0 && countCommandBufferFinished > o->lastCmdBufferId;
		};

		MockRefCountedObj child{ 1, 99ull };
		MockRefCountedObj parent{ 2, 99ull };
		parent.AddRef(&child);

		// Child queued strictly BEFORE parent (matches VulkanSurfaceCopy / LatteTextureViewVk).
		std::vector<MockRefCountedObj*> queue{ &child, &parent };
		VKBB_CHECK(!canDestroy(&child));
		VKBB_CHECK(!canDestroy(&parent));

		bool lockHeld = false;
		std::vector<int> destroyOrder;
		const auto drainResult = VKRBackbufferBlit::ForceDrainDestructionQueueAfterDeviceIdle(
			queue,
			numSubmittedCmdBuffers,
			countCommandBufferFinished,
			[&]() {
				VKBB_CHECK(!lockHeld);
				lockHeld = true;
			},
			[&]() {
				VKBB_CHECK(lockHeld);
				lockHeld = false;
			},
			[&](const MockRefCountedObj* obj) {
				VKBB_CHECK(lockHeld);
				return canDestroy(obj);
			},
			[&](MockRefCountedObj* obj) {
				VKBB_CHECK(!lockHeld);
				VKBB_CHECK(obj->refCount == 0);
				VKBB_CHECK(canDestroy(obj));
				VKBB_CHECK(!obj->destroyed);
				for (MockRefCountedObj* ref : obj->refs)
				{
					// Must never touch an already-destroyed child (heap UAF).
					VKBB_CHECK(!ref->destroyed);
					VKBB_CHECK(ref->refCount > 0);
					--ref->refCount;
				}
				obj->refs.clear();
				obj->destroyed = true;
				destroyOrder.push_back(obj->id);
			});

		VKBB_CHECK(!lockHeld);
		VKBB_CHECK(drainResult.destroyed == 2u);
		VKBB_CHECK(drainResult.remaining == 0u);
		VKBB_CHECK(queue.empty());
		VKBB_CHECK(parent.destroyed && child.destroyed);
		VKBB_CHECK(child.refCount == 0);
		VKBB_CHECK(destroyOrder.size() == 2u && destroyOrder[0] == 2 && destroyOrder[1] == 1);
	}

	void TestShutdownDestructionQueueMultiLevelRefChain()
	{
		uint64_t numSubmittedCmdBuffers = 120ull;
		uint64_t countCommandBufferFinished = 119ull;

		auto canDestroy = [&](const MockRefCountedObj* o) noexcept -> bool {
			return o->refCount == 0 && countCommandBufferFinished > o->lastCmdBufferId;
		};

		MockRefCountedObj grandchild{ 1, 120ull };
		MockRefCountedObj child{ 2, 120ull };
		MockRefCountedObj parent{ 3, 120ull };
		MockRefCountedObj sibling{ 4, 120ull };
		MockRefCountedObj cascadedLeaf{ 5, 120ull };

		child.AddRef(&grandchild);
		parent.AddRef(&child);
		child.cascadeOnDelete.push_back(&cascadedLeaf);

		// Worst-case reverse topological order: [grandchild, child, parent, sibling].
		std::vector<MockRefCountedObj*> queue{ &grandchild, &child, &parent, &sibling };

		bool lockHeld = false;
		std::vector<int> destroyOrder;
		const auto drainResult = VKRBackbufferBlit::ForceDrainDestructionQueueAfterDeviceIdle(
			queue,
			numSubmittedCmdBuffers,
			countCommandBufferFinished,
			[&]() {
				VKBB_CHECK(!lockHeld);
				lockHeld = true;
			},
			[&]() {
				VKBB_CHECK(lockHeld);
				lockHeld = false;
			},
			[&](const MockRefCountedObj* obj) {
				VKBB_CHECK(lockHeld);
				return canDestroy(obj);
			},
			[&](MockRefCountedObj* obj) {
				VKBB_CHECK(!lockHeld);
				VKBB_CHECK(obj->refCount == 0);
				VKBB_CHECK(canDestroy(obj));
				VKBB_CHECK(!obj->destroyed);
				for (MockRefCountedObj* ref : obj->refs)
				{
					VKBB_CHECK(!ref->destroyed);
					VKBB_CHECK(ref->refCount > 0);
					--ref->refCount;
				}
				obj->refs.clear();
				for (MockRefCountedObj* cascaded : obj->cascadeOnDelete)
				{
					VKBB_CHECK(!lockHeld);
					lockHeld = true;
					queue.push_back(cascaded);
					lockHeld = false;
				}
				obj->cascadeOnDelete.clear();
				obj->destroyed = true;
				destroyOrder.push_back(obj->id);
			});

		VKBB_CHECK(!lockHeld);
		VKBB_CHECK(drainResult.destroyed == 5u);
		VKBB_CHECK(drainResult.remaining == 0u);
		VKBB_CHECK(queue.empty());
		VKBB_CHECK(grandchild.destroyed && child.destroyed && parent.destroyed && sibling.destroyed && cascadedLeaf.destroyed);
		VKBB_CHECK(destroyOrder.size() == 5u);

		auto indexOf = [&](int id) -> size_t {
			for (size_t i = 0; i < destroyOrder.size(); ++i)
			{
				if (destroyOrder[i] == id)
					return i;
			}
			return destroyOrder.size();
		};
		// Strict topological destruction order: parent -> child -> grandchild, and child -> cascadedLeaf.
		VKBB_CHECK(indexOf(3) < indexOf(2));
		VKBB_CHECK(indexOf(2) < indexOf(1));
		VKBB_CHECK(indexOf(2) < indexOf(5));
	}

	void TestShutdownDestructionQueueLeakedRefCountTerminatesBounded()
	{
		uint64_t numSubmittedCmdBuffers = 77ull;
		uint64_t countCommandBufferFinished = 77ull;

		auto canDestroy = [&](const MockRefCountedObj* o) noexcept -> bool {
			return o->refCount == 0 && countCommandBufferFinished > o->lastCmdBufferId;
		};

		MockRefCountedObj leakedChild{ 1, 77ull };
		leakedChild.refCount = 1; // Leaked refcount with no parent anywhere!
		MockRefCountedObj cycleA{ 2, 77ull };
		MockRefCountedObj cycleB{ 3, 77ull };
		cycleA.AddRef(&cycleB);
		cycleB.AddRef(&cycleA);
		MockRefCountedObj healthyChild{ 4, 77ull };
		MockRefCountedObj healthyParent{ 5, 77ull };
		healthyParent.AddRef(&healthyChild);

		std::vector<MockRefCountedObj*> queue{ &leakedChild, &cycleA, &cycleB, &healthyChild, &healthyParent };

		bool lockHeld = false;
		size_t lockPasses = 0;
		std::vector<int> destroyOrder;
		const auto drainResult = VKRBackbufferBlit::ForceDrainDestructionQueueAfterDeviceIdle(
			queue,
			numSubmittedCmdBuffers,
			countCommandBufferFinished,
			[&]() {
				VKBB_CHECK(!lockHeld);
				lockHeld = true;
				++lockPasses;
			},
			[&]() {
				VKBB_CHECK(lockHeld);
				lockHeld = false;
			},
			[&](const MockRefCountedObj* obj) {
				VKBB_CHECK(lockHeld);
				return canDestroy(obj);
			},
			[&](MockRefCountedObj* obj) {
				VKBB_CHECK(!lockHeld);
				VKBB_CHECK(obj->refCount == 0);
				VKBB_CHECK(canDestroy(obj));
				VKBB_CHECK(!obj->destroyed);
				for (MockRefCountedObj* ref : obj->refs)
				{
					VKBB_CHECK(!ref->destroyed);
					VKBB_CHECK(ref->refCount > 0);
					--ref->refCount;
				}
				obj->refs.clear();
				obj->destroyed = true;
				destroyOrder.push_back(obj->id);
			});

		VKBB_CHECK(!lockHeld);
		VKBB_CHECK(drainResult.destroyed == 2u);
		VKBB_CHECK(drainResult.remaining == 3u);
		VKBB_CHECK(queue.size() == 3u);
		VKBB_CHECK(lockPasses == 3u); // pass 1: healthyParent, pass 2: healthyChild, pass 3: 0 ready -> break
		VKBB_CHECK(healthyParent.destroyed && healthyChild.destroyed);
		VKBB_CHECK(!leakedChild.destroyed && !cycleA.destroyed && !cycleB.destroyed);
		VKBB_CHECK(leakedChild.refCount == 1);
		VKBB_CHECK(destroyOrder.size() == 2u && destroyOrder[0] == 5 && destroyOrder[1] == 4);
	}
} // namespace

int main()
{
	TestDeleteEvictsAndPointerAbaNeverCollides();
	TestMonotonicUniqueIdPreventsAbaEvenWithoutEviction();
	TestEqualPointerSumsDoNotCollide();
	TestMultiSamplerOwnerEvictionAndInFlightDeferral();
	Test500MatchesBoundedPoolAndZeroMapLeak();
	Test500MatchesUniqueAddressesNeverExhaustPool();
	TestEvictByViewUniqueIdCleansOwnerIndex();
	TestBackbufferBlitPipelineCacheStructuredKeyAndRenderPassEviction();
	TestShutdownDestructionQueueForceDrainTerminatesAfterSubmitThrow();
	TestShutdownDestructionQueueRespectsRefCountOrderChildBeforeParent();
	TestShutdownDestructionQueueMultiLevelRefChain();
	TestShutdownDestructionQueueLeakedRefCountTerminatesBounded();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVkrBackbufferBlitDescriptorCacheTest FAILED (%d failure(s))\n", g_failures);
		return 1;
	}
	std::printf("CemuVkrBackbufferBlitDescriptorCacheTest PASSED\n");
	return 0;
}
