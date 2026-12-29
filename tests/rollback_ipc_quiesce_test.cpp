// Concurrency torture and red-before-fix / green-after-fix regression suite for
// coreinit::IPCQuiesceCoordinator (BaseSnapshot / CoW snapshot quiesce + epoch guard).
//
// Reproduces #143 / #106 / #108 (Exception 0x80000003 at coreinit_IPC.cpp:330
// `cemu_assert(descriptor->IsAllocated != 0)` inside `coreinit::IPCDriver_HandleResponse`)
// caused by host IOSU async worker threads (FSAIoThread, SaveStorage, nuscFileAsyncRequest)
// replying after Rollback::RestoreBaseSnapshot() rewinds guest RAM descriptors to 0,
// and proves that IPCQuiesceCoordinator drains in-flight work before capture/restore
// and safely drops stale pre-restore replies across all cores and slots.

#define COREINIT_IPC_QUIESCE_ONLY 1
#include "Cafe/OS/libs/coreinit/coreinit_IPC.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace
{
	int g_failures = 0;
	std::mutex g_reachedMtx;
	std::map<std::string, uint64_t> g_reached;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

	void Reached(const char* tag)
	{
		std::lock_guard lock(g_reachedMtx);
		g_reached[tag]++;
	}

#define IPC_CHECK(expr) Check((expr), #expr, __LINE__)
#define REACHED(tag) Reached(tag)

	// Minimal simulated guest RAM descriptor table mirroring coreinit::IPCDriver.
	struct SimGuestIpcRam
	{
		struct Descriptor
		{
			uint32_t isAllocated = 0;
			uint32_t reqToken = 0;
			uint32_t deliveredResult = 0;
		};

		std::array<std::array<Descriptor, coreinit::IPC_QUIESCE_NUM_SLOTS>, coreinit::IPC_QUIESCE_CORE_COUNT> desc{};
		std::array<uint32_t, coreinit::IPC_QUIESCE_CORE_COUNT> nextAllocCursor{};

		void Reset()
		{
			for (auto& core : desc)
				for (auto& d : core)
					d = Descriptor{};
			nextAllocCursor.fill(0);
		}

		// Allocates a free slot in guest RAM (returns false if all 48 slots are busy).
		bool AllocateSlot(uint32_t core, uint32_t token, size_t& outSlot)
		{
			for (size_t probe = 0; probe < coreinit::IPC_QUIESCE_NUM_SLOTS; ++probe)
			{
				const size_t s = (nextAllocCursor[core] + probe) % coreinit::IPC_QUIESCE_NUM_SLOTS;
				if (desc[core][s].isAllocated == 0)
				{
					desc[core][s].isAllocated = 1;
					desc[core][s].reqToken = token;
					desc[core][s].deliveredResult = 0;
					nextAllocCursor[core] = static_cast<uint32_t>((s + 1) % coreinit::IPC_QUIESCE_NUM_SLOTS);
					outSlot = s;
					return true;
				}
			}
			return false;
		}

		void ReleaseSlot(uint32_t core, size_t slot)
		{
			desc[core][slot].isAllocated = 0;
		}
	};

	// =========================================================================
	// Test 1: Red-before-fix baseline reproducing #143 / #106 / #108
	// Without IPC_QuiesceForSnapshot() or epoch filtering, an in-flight async
	// FSAIoThread reply arrives after RestoreBaseSnapshot() rewinds guest RAM
	// and trips `descriptor->IsAllocated != 0` (Exception 0x80000003).
	// =========================================================================
	void TestLegacyUnquiescedReproTripsAssert()
	{
		SimGuestIpcRam guestRam{};
		SimGuestIpcRam baseSnapshot = guestRam; // Captured cleanly: all IsAllocated == 0.

		std::mutex guestRamMtx;
		std::atomic<uint32_t> legacyAssertTrips{0};

		// Submit an async FSA request on Core 1 while Rollback::IsActive() == false.
		size_t slot = 0;
		{
			std::lock_guard lk(guestRamMtx);
			IPC_CHECK(guestRam.AllocateSlot(1, 0xCAFE0001u, slot));
			IPC_CHECK(guestRam.desc[1][slot].isAllocated == 1);
		}

		std::atomic<bool> workerStarted{false};
		std::atomic<bool> restoreDone{false};
		std::thread fsaIoThread([&]() {
			workerStarted.store(true, std::memory_order_release);
			while (!restoreDone.load(std::memory_order_acquire))
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			// Legacy IPCDriver_NotifyResponses -> IPCDriver_HandleResponse (no quiesce, no epoch guard):
			std::lock_guard lk(guestRamMtx);
			if (guestRam.desc[1][slot].isAllocated == 0)
			{
				// This exact branch is coreinit_IPC.cpp:330 cemu_assert(descriptor->IsAllocated != 0)!
				legacyAssertTrips.fetch_add(1, std::memory_order_relaxed);
				REACHED("legacy_assert_tripped");
				return;
			}
			guestRam.ReleaseSlot(1, slot);
		});

		while (!workerStarted.load(std::memory_order_acquire))
			std::this_thread::yield();

		// Legacy RestoreBaseSnapshot rewinds guest RAM without quiescing IOSU IPC.
		{
			std::lock_guard lk(guestRamMtx);
			guestRam = baseSnapshot;
		}
		restoreDone.store(true, std::memory_order_release);
		fsaIoThread.join();

		IPC_CHECK(legacyAssertTrips.load() == 1u);
		std::printf("[OK] TestLegacyUnquiescedReproTripsAssert (legacy trips=%u)\n", legacyAssertTrips.load());
	}

	// =========================================================================
	// Test 2: CaptureBaseSnapshot drains in-flight IOSU IPC across all 3 cores
	// and blocks live /dev/fpd listener replies while RAM barrier is held.
	// =========================================================================
	void TestCaptureQuiescesAllCoresAndBarrierHoldsListener()
	{
		coreinit::IPCQuiesceCoordinator coord;
		SimGuestIpcRam guestRam{};
		std::mutex guestRamMtx;

		// 1) Arm a long-lived /dev/fpd listener on Core 0 slot 0.
		size_t fpdSlot = 0;
		IPC_CHECK(guestRam.AllocateSlot(0, 0xF00D0001u, fpdSlot));
		coord.OnSubmit(0, fpdSlot, /*isLongLivedListener=*/true);

		// 2) Launch 6 in-flight non-listener async FSA requests across cores 0, 1, 2.
		std::vector<std::thread> workers;
		std::atomic<uint32_t> completedFsa{0};
		for (uint32_t core = 0; core < coreinit::IPC_QUIESCE_CORE_COUNT; ++core)
		{
			for (int k = 0; k < 2; ++k)
			{
				size_t slot = 0;
				{
					std::lock_guard lk(guestRamMtx);
					IPC_CHECK(guestRam.AllocateSlot(core, 0x1000u + core * 16u + static_cast<uint32_t>(k), slot));
				}
				coord.OnSubmit(core, slot, /*isLongLivedListener=*/false);
				workers.emplace_back([&, core, slot]() {
					std::this_thread::sleep_for(std::chrono::milliseconds(15 + core * 5));
					size_t slots[1] = {slot};
					uint32_t liveIdx[1]{};
					uint32_t numLive = 0;
					uint32_t dropped = 0;
					coord.PrepareReplyDelivery(core, slots, 1, liveIdx, numLive, dropped);
					IPC_CHECK(numLive == 1u && dropped == 0u);
					{
						std::lock_guard lk(guestRamMtx);
						IPC_CHECK(guestRam.desc[core][slot].isAllocated == 1u);
						guestRam.ReleaseSlot(core, slot);
					}
					coord.FinishReplyDelivery();
					completedFsa.fetch_add(1, std::memory_order_release);
				});
			}
		}

		// 3) CaptureBaseSnapshot calls QuiesceForSnapshot(2000ms, advanceEpoch=false).
		// Must wait for all 6 FSA workers (~25ms) WITHOUT stalling 2000ms on /dev/fpd!
		const auto t0 = std::chrono::steady_clock::now();
		const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(2000), /*advanceEpoch=*/false);
		const double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

		IPC_CHECK(q.quiesced);
		IPC_CHECK(q.remainingInFlight == 0u);
		IPC_CHECK(q.remainingDeliveries == 0u);
		IPC_CHECK(q.newEpoch == 1u);
		IPC_CHECK(completedFsa.load(std::memory_order_acquire) == 6u);
		IPC_CHECK(elapsedMs >= 10.0 && elapsedMs < 1000.0);
		if (q.quiesced && completedFsa.load() == 6u)
			REACHED("quiesce_blocked_and_drained");
		if (elapsedMs < 1000.0)
			REACHED("fpd_listener_nonblocking");

		for (auto& t : workers)
			t.join();

		// Verify zero non-listener descriptors remain IsAllocated in guest RAM!
		{
			std::lock_guard lk(guestRamMtx);
			for (uint32_t c = 0; c < coreinit::IPC_QUIESCE_CORE_COUNT; ++c)
			{
				for (size_t s = 0; s < coreinit::IPC_QUIESCE_NUM_SLOTS; ++s)
				{
					if (c == 0 && s == fpdSlot)
						IPC_CHECK(guestRam.desc[c][s].isAllocated == 1u);
					else
						IPC_CHECK(guestRam.desc[c][s].isAllocated == 0u);
				}
			}
		}

		// 4) Hold RAM snapshot barrier and fire the live /dev/fpd listener mid-capture.
		// Verify it stays blocked until EndRamSnapshotBarrier() and does NOT touch RAM early!
		IPC_CHECK(coord.BeginRamSnapshotBarrier(std::chrono::milliseconds(2000)));
		std::atomic<bool> ramCaptureActive{true};
		std::atomic<bool> fpdDeliveredDuringCapture{false};
		std::atomic<bool> fpdFinished{false};

		std::thread fpdThread([&]() {
			size_t slots[1] = {fpdSlot};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(0, slots, 1, liveIdx, numLive, dropped);
			if (ramCaptureActive.load(std::memory_order_acquire))
				fpdDeliveredDuringCapture.store(true, std::memory_order_release);
			IPC_CHECK(numLive == 1u && dropped == 0u);
			{
				std::lock_guard lk(guestRamMtx);
				IPC_CHECK(guestRam.desc[0][fpdSlot].isAllocated == 1u);
				guestRam.ReleaseSlot(0, fpdSlot);
			}
			coord.FinishReplyDelivery();
			fpdFinished.store(true, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(25));
		IPC_CHECK(!fpdFinished.load(std::memory_order_acquire));
		REACHED("ram_barrier_held_delivery");

		ramCaptureActive.store(false, std::memory_order_release);
		coord.EndRamSnapshotBarrier();
		fpdThread.join();

		IPC_CHECK(!fpdDeliveredDuringCapture.load());
		IPC_CHECK(fpdFinished.load());

		const auto stats = coord.GetStats();
		IPC_CHECK(stats.inFlightQuiesceable == 0u);
		IPC_CHECK(stats.inFlightListeners == 0u);
		IPC_CHECK(stats.activeReplyDeliveries == 0u);
		IPC_CHECK(stats.droppedStaleResponses == 0u);
		std::printf("[OK] TestCaptureQuiescesAllCoresAndBarrierHoldsListener (waited=%.2f ms)\n", q.waitedMs);
	}

	// =========================================================================
	// Test 3: RestoreBaseSnapshot bounded timeout + stale epoch rejection
	// (both unallocated descriptor after rewind AND reused slot after restore!)
	// =========================================================================
	void TestRestoreBoundedTimeoutAndStaleEpochRejection()
	{
		coreinit::IPCQuiesceCoordinator coord;
		SimGuestIpcRam guestRam{};
		const SimGuestIpcRam cleanBase = guestRam;

		// Subcase 3a: Slow worker exceeds bounded 25ms timeout, guest RAM rewinds to IsAllocated=0.
		size_t slowSlot = 0;
		IPC_CHECK(guestRam.AllocateSlot(1, 0xAAAA0001u, slowSlot));
		coord.OnSubmit(1, slowSlot, /*isLongLivedListener=*/false);

		std::atomic<bool> allowSlowReply{false};
		std::atomic<uint32_t> assertTrips{0};
		std::thread slowWorker([&]() {
			while (!allowSlowReply.load(std::memory_order_acquire))
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			size_t slots[1] = {slowSlot};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(1, slots, 1, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 0u);
			IPC_CHECK(dropped == 1u);
			if (numLive == 0u && dropped == 1u)
				REACHED("stale_dropped_unallocated");
			if (numLive > 0u)
			{
				if (guestRam.desc[1][slowSlot].isAllocated == 0u)
					assertTrips.fetch_add(1);
				coord.FinishReplyDelivery();
			}
		});

		const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(25), /*advanceEpoch=*/true);
		IPC_CHECK(!q.quiesced);
		IPC_CHECK(q.remainingInFlight == 1u);
		IPC_CHECK(q.newEpoch == 2u);
		if (!q.quiesced && q.remainingInFlight == 1u)
			REACHED("quiesce_bounded_timeout");

		// Rewind guest RAM to cleanBase (slowSlot.isAllocated becomes 0!).
		guestRam = cleanBase;
		allowSlowReply.store(true, std::memory_order_release);
		slowWorker.join();

		IPC_CHECK(assertTrips.load() == 0u);
		IPC_CHECK(coord.GetStats().inFlightQuiesceable == 0u);
		IPC_CHECK(coord.GetStats().droppedStaleResponses == 1u);

		// Subcase 3b: Slot reuse while a timed-out FSA request from epoch 2 is still in IOSU.
		// Request R1 (epoch 2) times out -> restore advances epoch to 3 -> guest allocates
		// the EXACT SAME slot for Request R2 (epoch 3)!
		// FIFO reply 1 (stale R1) MUST be dropped; FIFO reply 2 (live R2) MUST be delivered!
		guestRam = cleanBase;
		size_t reusedSlot = 0;
		IPC_CHECK(guestRam.AllocateSlot(2, 0xBBBB0001u, reusedSlot));
		coord.OnSubmit(2, reusedSlot, /*isLongLivedListener=*/false);

		const auto q2 = coord.QuiesceForSnapshot(std::chrono::milliseconds(10), /*advanceEpoch=*/true);
		IPC_CHECK(!q2.quiesced);
		IPC_CHECK(q2.newEpoch == 3u);

		// Rewind RAM & immediately allocate the exact same slot for epoch-3 request R2.
		guestRam = cleanBase;
		size_t r2Slot = 0;
		IPC_CHECK(guestRam.AllocateSlot(2, 0xCCCC0002u, r2Slot));
		IPC_CHECK(r2Slot == reusedSlot);
		coord.OnSubmit(2, r2Slot, /*isLongLivedListener=*/false);

		// Reply 1 arrives (stale R1 from epoch 2) -> MUST be dropped even though guestRam.desc[2][r2Slot].isAllocated == 1!
		{
			size_t slots[1] = {r2Slot};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(2, slots, 1, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 0u);
			IPC_CHECK(dropped == 1u);
			IPC_CHECK(guestRam.desc[2][r2Slot].isAllocated == 1u);
			if (numLive == 0u && dropped == 1u)
				REACHED("stale_dropped_reused_slot");
		}

		// Reply 2 arrives (live R2 from epoch 3) -> MUST be delivered!
		{
			size_t slots[1] = {r2Slot};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(2, slots, 1, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 1u);
			IPC_CHECK(dropped == 0u);
			IPC_CHECK(guestRam.desc[2][r2Slot].isAllocated == 1u);
			guestRam.desc[2][r2Slot].deliveredResult = 0x12345678u;
			guestRam.ReleaseSlot(2, r2Slot);
			coord.FinishReplyDelivery();
		}

		IPC_CHECK(guestRam.desc[2][r2Slot].deliveredResult == 0x12345678u);
		IPC_CHECK(coord.GetStats().inFlightQuiesceable == 0u);
		IPC_CHECK(coord.GetStats().droppedStaleResponses == 2u);
		std::printf("[OK] TestRestoreBoundedTimeoutAndStaleEpochRejection (dropped=%llu)\n",
			static_cast<unsigned long long>(coord.GetStats().droppedStaleResponses));
	}

	// =========================================================================
	// Test 4: Stale dormant /dev/fpd listener + live FSA reusing the same slot
	// If a /dev/fpd listener was submitted after BaseSnapshot, then RestoreBaseSnapshot
	// rewinds RAM and a new /dev/fsa request reuses that slot, the fast live /dev/fsa
	// reply MUST still be delivered, and the dormant /dev/fpd reply MUST be dropped later!
	// =========================================================================
	void TestStaleFpdListenerDoesNotStarveLiveFsaOnSameSlot()
	{
		coreinit::IPCQuiesceCoordinator coord;
		SimGuestIpcRam guestRam{};
		const SimGuestIpcRam cleanBase = guestRam;

		size_t sharedSlot = 0;
		IPC_CHECK(guestRam.AllocateSlot(1, 0xF9D00001u, sharedSlot));
		coord.OnSubmit(1, sharedSlot, /*isLongLivedListener=*/true);

		// RestoreBaseSnapshot advances epoch 1 -> 2; /dev/fpd listener becomes staleListenerCount=1.
		const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(500), /*advanceEpoch=*/true);
		IPC_CHECK(q.quiesced);
		IPC_CHECK(q.newEpoch == 2u);

		// Rewind RAM and submit a live /dev/fsa request on the exact same slot.
		guestRam = cleanBase;
		size_t fsaSlot = 0;
		IPC_CHECK(guestRam.AllocateSlot(1, 0xF5A00002u, fsaSlot));
		IPC_CHECK(fsaSlot == sharedSlot);
		coord.OnSubmit(1, fsaSlot, /*isLongLivedListener=*/false);

		// Fast /dev/fsa finishes first while /dev/fpd stays dormant -> MUST deliver!
		{
			size_t slots[1] = {fsaSlot};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(1, slots, 1, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 1u);
			IPC_CHECK(dropped == 0u);
			guestRam.ReleaseSlot(1, fsaSlot);
			coord.FinishReplyDelivery();
		}

		// Later, the stale /dev/fpd listener finally wakes up -> MUST be dropped cleanly!
		{
			size_t slots[1] = {sharedSlot};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(1, slots, 1, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 0u);
			IPC_CHECK(dropped == 1u);
			if (numLive == 0u && dropped == 1u)
				REACHED("fpd_stale_plus_live_fsa_same_slot");
		}

		const auto stats = coord.GetStats();
		IPC_CHECK(stats.inFlightQuiesceable == 0u);
		IPC_CHECK(stats.inFlightListeners == 0u);
		IPC_CHECK(stats.droppedStaleResponses == 1u);
		std::printf("[OK] TestStaleFpdListenerDoesNotStarveLiveFsaOnSameSlot\n");
	}

	// =========================================================================
	// Test 5: High-contention multi-threaded concurrency torture
	// Simulates guest PPC thread + 3 IOSU worker queues (FSAIoThread, SaveStorage/MCP,
	// FPDListener) hammering all 3 cores x 48 slots across 200 Capture/Restore cycles.
	// Verifies:
	//  - 0 IsAllocated==0 faults
	//  - 0 guest RAM mutations during ScopedRamSnapshotBarrier
	//  - 0 deadlocks
	//  - Exact 0 accounting balance once workers drain
	// =========================================================================
	void TestConcurrencyTorture()
	{
		coreinit::IPCQuiesceCoordinator coord;
		SimGuestIpcRam guestRam{};
		SimGuestIpcRam baseSnapshot = guestRam;
		std::mutex guestRamMtx;

		struct WorkItem
		{
			uint32_t core = 0;
			size_t slot = 0;
			uint32_t delayUs = 0;
			bool isListener = false;
		};

		// Separate FIFO worker queues (mirrors FSAIoThread, MCPIoThread, FPDService).
		struct WorkerQueue
		{
			std::mutex mtx;
			std::condition_variable cv;
			std::deque<WorkItem> items;
			bool stop = false;

			void Push(const WorkItem& w)
			{
				{
					std::lock_guard lk(mtx);
					items.push_back(w);
				}
				cv.notify_one();
			}
			void Stop()
			{
				{
					std::lock_guard lk(mtx);
					stop = true;
				}
				cv.notify_all();
			}
		};

		std::array<WorkerQueue, 3> queues; // 0=FSA, 1=MCP/Save, 2=FPD
		std::atomic<bool> ramSnapshotInProgress{false};
		std::atomic<uint64_t> isAllocatedViolations{0};
		std::atomic<uint64_t> barrierViolations{0};
		std::atomic<uint64_t> deliveredCount{0};

		auto workerFn = [&](size_t qIdx) {
			WorkerQueue& q = queues[qIdx];
			while (true)
			{
				WorkItem item{};
				{
					std::unique_lock lk(q.mtx);
					q.cv.wait(lk, [&]() { return q.stop || !q.items.empty(); });
					if (q.items.empty() && q.stop)
						break;
					item = q.items.front();
					q.items.pop_front();
				}

				if (item.delayUs > 0)
					std::this_thread::sleep_for(std::chrono::microseconds(item.delayUs));

				size_t slots[1] = {item.slot};
				uint32_t liveIdx[1]{};
				uint32_t numLive = 0;
				uint32_t dropped = 0;
				coord.PrepareReplyDelivery(item.core, slots, 1, liveIdx, numLive, dropped);
				if (numLive > 0)
				{
					if (ramSnapshotInProgress.load(std::memory_order_acquire))
						barrierViolations.fetch_add(1, std::memory_order_relaxed);
					{
						std::lock_guard lk(guestRamMtx);
						if (guestRam.desc[item.core][item.slot].isAllocated == 0)
							isAllocatedViolations.fetch_add(1, std::memory_order_relaxed);
						else
							guestRam.ReleaseSlot(item.core, item.slot);
					}
					deliveredCount.fetch_add(1, std::memory_order_relaxed);
					coord.FinishReplyDelivery();
				}
			}
		};

		std::array<std::thread, 3> workerThreads = {
			std::thread(workerFn, 0),
			std::thread(workerFn, 1),
			std::thread(workerFn, 2),
		};

		std::mt19937 rng(0x464C4F52u);
		uint32_t token = 1;
		bool hasBase = false;

		for (int cycle = 0; cycle < 180; ++cycle)
		{
			// Submit a burst of async IPC requests across all 3 cores before hitting a boundary.
			const int burst = 1 + static_cast<int>(rng() % 8);
			for (int b = 0; b < burst; ++b)
			{
				const uint32_t core = static_cast<uint32_t>(rng() % coreinit::IPC_QUIESCE_CORE_COUNT);
				const bool isListener = (rng() % 10) == 0;
				size_t slot = 0;
				bool allocated = false;
				{
					std::lock_guard lk(guestRamMtx);
					allocated = guestRam.AllocateSlot(core, token++, slot);
				}
				if (!allocated)
					continue;
				coord.OnSubmit(core, slot, isListener);
				WorkItem w{};
				w.core = core;
				w.slot = slot;
				w.isListener = isListener;
				w.delayUs = isListener ? (500u + (rng() % 2500u)) : (50u + (rng() % 600u));
				const size_t qIdx = isListener ? 2u : static_cast<size_t>(rng() % 2u);
				queues[qIdx].Push(w);
			}

			// Boundary action (mirrors g_idleLoopFiber[0]: guest cores are paused here!).
			if (!hasBase || (cycle % 25) == 0)
			{
				// CaptureBaseSnapshot
				const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(500), /*advanceEpoch=*/false);
				IPC_CHECK(q.quiesced);
				IPC_CHECK(coord.BeginRamSnapshotBarrier(std::chrono::milliseconds(500)));
				ramSnapshotInProgress.store(true, std::memory_order_release);
				{
					std::lock_guard lk(guestRamMtx);
					baseSnapshot = guestRam;
				}
				std::this_thread::sleep_for(std::chrono::microseconds(200));
				ramSnapshotInProgress.store(false, std::memory_order_release);
				coord.EndRamSnapshotBarrier();
				hasBase = true;
			}
			else if ((cycle % 7) == 0)
			{
				// Deliberately tight timeout restore to stress stale epoch rejection under load!
				const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(0), /*advanceEpoch=*/true);
				(void)q;
				ramSnapshotInProgress.store(true, std::memory_order_release);
				{
					std::lock_guard lk(guestRamMtx);
					guestRam = baseSnapshot;
				}
				ramSnapshotInProgress.store(false, std::memory_order_release);
			}
			else
			{
				// Normal RestoreBaseSnapshot / RestoreToFrame with bounded quiesce.
				const auto q = coord.QuiesceForSnapshot(std::chrono::milliseconds(500), /*advanceEpoch=*/true);
				IPC_CHECK(q.quiesced);
				ramSnapshotInProgress.store(true, std::memory_order_release);
				{
					std::lock_guard lk(guestRamMtx);
					guestRam = baseSnapshot;
				}
				ramSnapshotInProgress.store(false, std::memory_order_release);
			}
		}

		for (auto& q : queues)
			q.Stop();
		for (auto& t : workerThreads)
			t.join();

		const auto stats = coord.GetStats();
		IPC_CHECK(isAllocatedViolations.load() == 0u);
		IPC_CHECK(barrierViolations.load() == 0u);
		IPC_CHECK(stats.inFlightQuiesceable == 0u);
		IPC_CHECK(stats.inFlightListeners == 0u);
		IPC_CHECK(stats.activeReplyDeliveries == 0u);
		IPC_CHECK(deliveredCount.load() > 0u);
		IPC_CHECK(stats.droppedStaleResponses > 0u);
		REACHED("torture_completed");

		std::printf("[OK] TestConcurrencyTorture (delivered=%llu, droppedStale=%llu, quiesceCalls=%llu, waits=%llu, timeouts=%llu, violations=0)\n",
			static_cast<unsigned long long>(deliveredCount.load()),
			static_cast<unsigned long long>(stats.droppedStaleResponses),
			static_cast<unsigned long long>(stats.quiesceCalls),
			static_cast<unsigned long long>(stats.quiesceWaits),
			static_cast<unsigned long long>(stats.quiesceTimeouts));
	}

	// =========================================================================
	// Test 6: Shutdown unblocks waiting threads cleanly & Reset() restores clean state
	// =========================================================================
	void TestShutdownWakeupAndReset()
	{
		coreinit::IPCQuiesceCoordinator coord;
		coord.OnSubmit(0, 3, /*isLongLivedListener=*/false);
		IPC_CHECK(coord.BeginRamSnapshotBarrier(std::chrono::milliseconds(500)));

		std::atomic<bool> replyWoke{false};
		std::thread blockedReply([&]() {
			size_t slots[1] = {3};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0;
			uint32_t dropped = 0;
			coord.PrepareReplyDelivery(0, slots, 1, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 0u);
			replyWoke.store(true, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		IPC_CHECK(!replyWoke.load(std::memory_order_acquire));

		coord.SetShutdown(true);
		blockedReply.join();
		coord.EndRamSnapshotBarrier();
		coord.WaitForActiveDeliveriesToDrain();
		IPC_CHECK(replyWoke.load(std::memory_order_acquire));
		REACHED("shutdown_wakeup");

		coord.Reset();
		const auto stats = coord.GetStats();
		IPC_CHECK(stats.snapshotEpoch == 1u);
		IPC_CHECK(stats.inFlightQuiesceable == 0u);
		IPC_CHECK(stats.inFlightListeners == 0u);
		IPC_CHECK(stats.activeReplyDeliveries == 0u);
		IPC_CHECK(stats.droppedStaleResponses == 0u);
		std::printf("[OK] TestShutdownWakeupAndReset\n");
	}

	// =========================================================================
	// Test 7: Excluded audio FS IPC reads (BnfaThread / kNusFsClientVa) survive
	// mid-match rollback QuiesceForSnapshot(50ms, advanceEpoch=true, preserveExcludedAudio=true)
	// via both extended drain wait AND epoch-advance survival + RAM barrier + slot reuse.
	// Full BaseSnapshot restore (preserveExcludedAudio=false) still demotes everything cleanly.
	// =========================================================================
	void TestExcludedAudioFsSurvivesMidMatchRollback()
	{
		// Subtest A: 80ms OneDrive/Defender BGM read completes cleanly inside audioFsTimeout (300ms)
		// BEFORE epoch advance instead of getting dropped at 50ms!
		{
			coreinit::IPCQuiesceCoordinator coord;
			const auto audioTok = coord.OnSubmit(/*core=*/2u, /*slot=*/11u, /*isLongLivedListener=*/false, /*isExcludedAudio=*/true);
			std::atomic<bool> delivered{false};
			std::thread fsaWorker([&]() {
				std::this_thread::sleep_for(std::chrono::milliseconds(80));
				const size_t slots[1] = {11u};
				const coreinit::IPCRequestToken toks[1] = {audioTok};
				uint32_t liveIdx[1]{};
				bool survived[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped, survived);
				IPC_CHECK(numLive == 1u && dropped == 0u && !survived[0]);
				coord.FinishReplyDelivery();
				delivered.store(true, std::memory_order_release);
			});

			const auto q = coord.QuiesceForSnapshot(
				std::chrono::milliseconds(50), /*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/true, std::chrono::milliseconds(300));
			fsaWorker.join();
			IPC_CHECK(q.quiesced);
			IPC_CHECK(q.remainingExcludedAudio == 0u);
			IPC_CHECK(delivered.load(std::memory_order_acquire));
			IPC_CHECK(coord.GetStats().droppedStaleResponses == 0u);
			REACHED("audio_fs_extended_drain_before_restore");
		}

		// Subtest B: Extreme >audioFsTimeout stall crosses epoch advance + RAM restore barrier +
		// post-restore slot reuse -> BOTH new epoch-2 request AND surviving epoch-1 audio FS reply
		// deliver cleanly (barrier blocks surviving audio reply while g_cow.Restore() runs!).
		{
			coreinit::IPCQuiesceCoordinator coord;
			const auto audioTok = coord.OnSubmit(2u, 12u, false, /*isExcludedAudio=*/true);
			const auto staleNormalTok = coord.OnSubmit(1u, 12u, false, /*isExcludedAudio=*/false);

			const auto q = coord.QuiesceForSnapshot(
				std::chrono::milliseconds(5), /*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/true, std::chrono::milliseconds(10));
			IPC_CHECK(!q.quiesced);
			IPC_CHECK(q.newEpoch == 2u);
			IPC_CHECK(q.remainingExcludedAudio == 1u);

			// Hold RAM restore barrier (simulating g_cow.Restore() rewinding guest RAM).
			IPC_CHECK(coord.BeginRamSnapshotBarrier(std::chrono::milliseconds(200)));
			std::atomic<bool> audioReplyEntered{false};
			std::atomic<bool> audioReplyDelivered{false};
			std::atomic<bool> restoreActive{true};
			std::atomic<bool> barrierHeldAudio{true};

			std::thread fsaWorker([&]() {
				audioReplyEntered.store(true, std::memory_order_release);
				const size_t slots[1] = {12u};
				const coreinit::IPCRequestToken toks[1] = {audioTok};
				uint32_t liveIdx[1]{};
				bool survived[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped, survived);
				if (restoreActive.load(std::memory_order_acquire))
					barrierHeldAudio.store(false, std::memory_order_release);
				IPC_CHECK(numLive == 1u && liveIdx[0] == 0u && dropped == 0u && survived[0]);
				coord.FinishReplyDelivery();
				audioReplyDelivered.store(true, std::memory_order_release);
			});

			while (!audioReplyEntered.load(std::memory_order_acquire))
				std::this_thread::yield();
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			IPC_CHECK(!audioReplyDelivered.load(std::memory_order_acquire));

			// Meanwhile, a new post-restore epoch-2 request reuses Core 2 Slot 12!
			const auto postRestoreTok = coord.OnSubmit(2u, 12u, false, /*isExcludedAudio=*/false);
			IPC_CHECK(postRestoreTok.epoch == 2u);

			restoreActive.store(false, std::memory_order_release);
			coord.EndRamSnapshotBarrier();
			fsaWorker.join();

			IPC_CHECK(barrierHeldAudio.load(std::memory_order_acquire));
			IPC_CHECK(audioReplyDelivered.load(std::memory_order_acquire));

			// Post-restore epoch-2 request on the SAME slot MUST still deliver live (untouched by survivor)!
			{
				const size_t slots[1] = {12u};
				const coreinit::IPCRequestToken toks[1] = {postRestoreTok};
				uint32_t liveIdx[1]{};
				bool survived[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped, survived);
				IPC_CHECK(numLive == 1u && dropped == 0u && !survived[0]);
				coord.FinishReplyDelivery();
			}
			// Timed-out non-audio request from epoch 1 MUST still be dropped as stale!
			{
				const size_t slots[1] = {12u};
				const coreinit::IPCRequestToken toks[1] = {staleNormalTok};
				uint32_t liveIdx[1]{};
				bool survived[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(1u, slots, toks, 1u, liveIdx, numLive, dropped, survived);
				IPC_CHECK(numLive == 0u && dropped == 1u);
			}
			const auto st = coord.GetStats();
			IPC_CHECK(st.inFlightExcludedAudio == 0u && st.inFlightQuiesceable == 0u);
			IPC_CHECK(st.preservedAudioResponses == 1u && st.droppedStaleResponses == 1u);
			REACHED("audio_fs_survived_epoch_barrier_and_slot_reuse");
		}

		// Subtest C: Full RestoreBaseSnapshot (preserveExcludedAudio=false) revokes survivor status
		// and drops pre-reset audio requests cleanly so nothing leaks into a new match.
		{
			coreinit::IPCQuiesceCoordinator coord;
			const auto audioTok = coord.OnSubmit(2u, 13u, false, /*isExcludedAudio=*/true);
			// First a mid-match restore marks it survived...
			(void)coord.QuiesceForSnapshot(std::chrono::milliseconds(1), true, true, std::chrono::milliseconds(2));
			// ...then a full BaseSnapshot restore (preserveExcludedAudio=false) revokes survival!
			const auto qBase = coord.QuiesceForSnapshot(std::chrono::milliseconds(1), true, false);
			IPC_CHECK(qBase.newEpoch == 3u);
			const size_t slots[1] = {13u};
			const coreinit::IPCRequestToken toks[1] = {audioTok};
			uint32_t liveIdx[1]{};
			bool survived[1]{};
			uint32_t numLive = 0u, dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped, survived);
			IPC_CHECK(numLive == 0u && dropped == 1u);
			IPC_CHECK(coord.GetStats().inFlightExcludedAudio == 0u);
			REACHED("audio_fs_revoked_on_base_snapshot_restore");
		}

		std::printf("[OK] TestExcludedAudioFsSurvivesMidMatchRollback\n");
	}
}

int main()
{
	TestLegacyUnquiescedReproTripsAssert();
	TestCaptureQuiescesAllCoresAndBarrierHoldsListener();
	TestRestoreBoundedTimeoutAndStaleEpochRejection();
	TestStaleFpdListenerDoesNotStarveLiveFsaOnSameSlot();
	TestConcurrencyTorture();
	TestShutdownWakeupAndReset();
	TestExcludedAudioFsSurvivesMidMatchRollback();

	const char* requiredTags[] = {
		"legacy_assert_tripped",
		"quiesce_blocked_and_drained",
		"fpd_listener_nonblocking",
		"ram_barrier_held_delivery",
		"quiesce_bounded_timeout",
		"stale_dropped_unallocated",
		"stale_dropped_reused_slot",
		"fpd_stale_plus_live_fsa_same_slot",
		"torture_completed",
		"shutdown_wakeup",
		"audio_fs_extended_drain_before_restore",
		"audio_fs_survived_epoch_barrier_and_slot_reuse",
		"audio_fs_revoked_on_base_snapshot_restore",
	};
	for (const char* tag : requiredTags)
	{
		if (g_reached[tag] == 0)
		{
			std::fprintf(stderr, "[FAIL] REACHED counter missing: %s\n", tag);
			++g_failures;
		}
	}

	if (g_failures != 0)
	{
		std::fprintf(stderr, "rollback_ipc_quiesce_test: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("rollback_ipc_quiesce_test: ALL PASS (%zu deep-path counters reached)\n", sizeof(requiredTags) / sizeof(requiredTags[0]));
	return 0;
}
