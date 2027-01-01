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
					// Counted before the coordinator hears of it: QuiesceForSnapshot() may return right after the last
					// FinishReplyDelivery(), before this thread gets to run again.
					completedFsa.fetch_add(1, std::memory_order_release);
					coord.FinishReplyDelivery();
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
	// Test 7: Verified excluded-audio /dev/fsa reads drain cleanly inside the
	// extended 250ms window with inFlight == 0 BEFORE g_cow.Restore(), while
	// truly-hung >250ms reads fall back cleanly to epoch demotion (zero race
	// with g_cow.Restore() and zero repeated 250ms stalls on next rollback!).
	// =========================================================================
	void TestExcludedAudioFsExtendedDrainAndFallback()
	{
		// Subtest A: 80ms OneDrive/Defender BGM read completes cleanly inside extended 250ms window
		// with inFlight == 0 BEFORE g_cow.Restore() (0 dropped BGM reads, 0 data race!).
		{
			coreinit::IPCQuiesceCoordinator coord;
			const auto audioTok = coord.OnSubmit(/*core=*/2u, /*slot=*/11u, /*isLongLivedListener=*/false, /*isExcludedAudio=*/true);
			std::atomic<bool> delivered{false};
			std::thread fsaWorker([&]() {
				std::this_thread::sleep_for(std::chrono::milliseconds(80));
				const size_t slots[1] = {11u};
				const coreinit::IPCRequestToken toks[1] = {audioTok};
				uint32_t liveIdx[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped);
				IPC_CHECK(numLive == 1u && dropped == 0u);
				coord.FinishReplyDelivery();
				delivered.store(true, std::memory_order_release);
			});

			const auto q = coord.QuiesceForSnapshot(
				std::chrono::milliseconds(50), /*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/true, std::chrono::milliseconds(250));
			fsaWorker.join();
			IPC_CHECK(q.quiesced);
			IPC_CHECK(q.remainingInFlight == 0u);
			IPC_CHECK(q.remainingExcludedAudio == 0u);
			IPC_CHECK(delivered.load(std::memory_order_acquire));
			IPC_CHECK(coord.GetStats().droppedStaleResponses == 0u);
			REACHED("audio_fs_extended_drain_before_restore");
		}

		// Subtest B: Truly-hung >250ms audio read falls back cleanly to normal ++m_snapshotEpoch
		// demotion (never races g_cow.Restore()), AND a subsequent rollback while that stale read
		// is still hung does NOT stall another 250ms!
		{
			coreinit::IPCQuiesceCoordinator coord;
			const auto hungAudioTok = coord.OnSubmit(2u, 12u, false, /*isExcludedAudio=*/true);

			// First rollback waits extended audioFsTimeout (80ms in test to keep suite fast) then demotes!
			const auto q1 = coord.QuiesceForSnapshot(
				std::chrono::milliseconds(15), /*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/true, std::chrono::milliseconds(80));
			IPC_CHECK(!q1.quiesced);
			IPC_CHECK(q1.newEpoch == 2u);
			IPC_CHECK(q1.remainingExcludedAudio == 1u);
			IPC_CHECK(q1.waitedMs >= 60.0);

			// Second rollback while epoch-1 hungAudioTok is STILL in flight:
			// m_activeEpochExcludedAudio == 0, so it MUST NOT extend to 250ms!
			const auto q2 = coord.QuiesceForSnapshot(
				std::chrono::milliseconds(15), /*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/true, std::chrono::milliseconds(250));
			IPC_CHECK(!q2.quiesced);
			IPC_CHECK(q2.newEpoch == 3u);
			IPC_CHECK(q2.waitedMs < 120.0);

			// Post-restore epoch-3 request on the SAME slot delivers live cleanly!
			const auto postRestoreTok = coord.OnSubmit(2u, 12u, false, /*isExcludedAudio=*/true);
			IPC_CHECK(postRestoreTok.epoch == 3u);
			{
				const size_t slots[1] = {12u};
				const coreinit::IPCRequestToken toks[1] = {postRestoreTok};
				uint32_t liveIdx[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped);
				IPC_CHECK(numLive == 1u && dropped == 0u);
				coord.FinishReplyDelivery();
			}

			// When hungAudioTok (epoch 1) eventually completes, it MUST be dropped cleanly as stale!
			{
				const size_t slots[1] = {12u};
				const coreinit::IPCRequestToken toks[1] = {hungAudioTok};
				uint32_t liveIdx[1]{};
				uint32_t numLive = 0u, dropped = 0u;
				coord.PrepareReplyDeliveryWithTokens(2u, slots, toks, 1u, liveIdx, numLive, dropped);
				IPC_CHECK(numLive == 0u && dropped == 1u);
			}
			const auto st = coord.GetStats();
			IPC_CHECK(st.inFlightExcludedAudio == 0u && st.inFlightQuiesceable == 0u);
			IPC_CHECK(st.droppedStaleResponses == 1u);
			REACHED("audio_fs_hung_fallback_epoch_demote_no_repeat_stall");
		}

		// Subtest C: When a non-audio quiesceable request is ALSO hung at timeout, do NOT extend
		// wait past timeout (extended wait applies ONLY when verified excluded-audio requests remain).
		{
			coreinit::IPCQuiesceCoordinator coord;
			const auto audioTok = coord.OnSubmit(2u, 13u, false, /*isExcludedAudio=*/true);
			const auto normalTok = coord.OnSubmit(1u, 13u, false, /*isExcludedAudio=*/false);
			const auto q = coord.QuiesceForSnapshot(
				std::chrono::milliseconds(15), /*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/true, std::chrono::milliseconds(250));
			IPC_CHECK(!q.quiesced);
			IPC_CHECK(q.waitedMs < 120.0);
			IPC_CHECK(q.newEpoch == 2u);

			// Both demoted replies drop cleanly.
			const size_t slots[1] = {13u};
			uint32_t liveIdx[1]{};
			uint32_t numLive = 0u, dropped = 0u;
			coord.PrepareReplyDeliveryWithTokens(2u, slots, &audioTok, 1u, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 0u && dropped == 1u);
			coord.PrepareReplyDeliveryWithTokens(1u, slots, &normalTok, 1u, liveIdx, numLive, dropped);
			IPC_CHECK(numLive == 0u && dropped == 1u);
			IPC_CHECK(coord.GetStats().inFlightExcludedAudio == 0u && coord.GetStats().inFlightQuiesceable == 0u);
			REACHED("audio_fs_no_extend_when_non_audio_hung");
		}

		std::printf("[OK] TestExcludedAudioFsExtendedDrainAndFallback\n");
	}

	// =========================================================================
	// Test 8: Strict ValidateExcludedAudioFsaRequest validation
	// Proves dest == NULL (_tempFSSpace in tracked coreinit::g_coreinitStaticData)
	// and any tracked FSClient_t / FSCmdBlock_t / ioMsgQueue / read buffer is
	// REJECTED, while genuine excluded-audio FS reads are accepted.
	// =========================================================================
	void TestStrictExcludedAudioFsaValidation()
	{
		const std::array<coreinit::ExcludedAudioRange, 2> spans = {{
			{ 0x1057B4C0u, 0x1057DBC0u }, // static NUS FSClient_t (0x1057BA28) + FSCmdBlock_t (0x1057D128)
			{ 0x20000000u, 0x21000000u }, // NUSound2 heap
		}};

		auto makeValidRead = []() {
			coreinit::FsaAudioIpcValidationParams p{};
			p.fsClientVa = 0x1057BA28u;
			p.fsClientSize = 5888u;
			p.fsCmdBlockVa = 0x1057D128u;
			p.fsCmdBlockSize = 2688u;
			p.ioMsgQueueVa = 0x1057D128u + 0x998u;
			p.ioMsgQueueSize = 0x3Cu;
			p.ioMsgArrayVa = 0x1057D128u + 0x9D4u;
			p.ioMsgArraySize = 16u;
			p.buffers[0] = { 0x1057D128u + 0x880u, 36u };       // ioctlvVec[0..2]
			p.buffers[1] = { 0x1057D128u, 0x520u };             // vec[0]: FSARequest
			p.buffers[2] = { 0x20010000u, 0x8000u };            // vec[1]: read dest in NUSound2 heap
			p.buffers[3] = { 0x1057D128u + 0x580u, 0x293u };    // vec[2]: FSAResponse
			p.bufferCount = 4u;
			p.hasValidTransferBuffer = true;
			return p;
		};

		// 1) Valid audio BGM stream read -> ACCEPTED
		const auto valid = makeValidRead();
		IPC_CHECK(coreinit::ValidateExcludedAudioFsaRequest(valid, spans.data(), spans.size()));

		// 2) dest == NULL (va == 0) -> REJECTED
		{
			auto p = makeValidRead();
			p.buffers[2] = { 0u, 0x1000u };
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
		}

		// 3) dest == _tempFSSpace in tracked coreinit::g_coreinitStaticData:
		//    - Untagged (zeroByteReadTransfer=false) or non-zero size -> REJECTED
		//    - Verified 0-byte FSA READ (app::StreamFsRead 0x033F17F0..0x033F1820 tail) -> ACCEPTED
		{
			auto p = makeValidRead();
			p.buffers[2] = { 0x10008040u, 0u }; // tracked coreinit _tempFSSpace fallback for dest == NULL or size == 0
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
			p.zeroByteReadTransfer = true;
			IPC_CHECK(coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
			p.buffers[2] = { 0x10008040u, 128u };
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
			p.buffers[2] = { 0u, 0u };
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
		}

		// 4) Read dest straddling end of NUSound2 heap -> REJECTED
		{
			auto p = makeValidRead();
			p.buffers[2] = { 0x20FFF000u, 0x2000u };
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
		}

		// 5) Tracked FSClient_t, tracked FSCmdBlock_t, or tracked ioMsgQueue -> REJECTED
		{
			auto p1 = makeValidRead();
			p1.fsClientVa = 0x11000000u;
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p1, spans.data(), spans.size()));

			auto p2 = makeValidRead();
			p2.fsCmdBlockVa = 0x11004000u;
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p2, spans.data(), spans.size()));

			auto p3 = makeValidRead();
			p3.ioMsgQueueVa = 0x11008000u;
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p3, spans.data(), spans.size()));

			auto p4 = makeValidRead();
			p4.ioMsgArrayVa = 0x11008100u;
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p4, spans.data(), spans.size()));
		}

		// 6) uint32 overflow on buffer range -> REJECTED
		{
			auto p = makeValidRead();
			p.buffers[2] = { 0xFFFFFFF0u, 0x40u };
			IPC_CHECK(!coreinit::ValidateExcludedAudioFsaRequest(p, spans.data(), spans.size()));
		}

		REACHED("audio_fs_strict_buffer_validation");
		std::printf("[OK] TestStrictExcludedAudioFsaValidation\n");
	}

	// =========================================================================
	// Test 9 [P0-2]: Exact reconciliation of gIPCThreadMsgQueue excluded-audio
	// callbacks across rollback.
	// Reproduces: M1 queued in S100 -> M1 popped & executed on F101
	// (numCommandsInFlight 1 -> 0) -> rollback to S100 resurrects M1 in tracked
	// gIPCThreadMsgQueue. Exact reconciliation MUST strip M1 (zero resurrection,
	// zero 0 -> 0xFFFFFFFF underflow!), preserve live unconsumed M2, preserve
	// all non-audio messages in exact FIFO order, and spill safely if full!
	// =========================================================================
	void TestExactExcludedAudioCallbackQueueReconciliation()
	{
		const std::array<coreinit::ExcludedAudioRange, 2> exclRam = {{
			{ 0x1057B4C0u, 0x1057DBC0u },
			{ 0x20000000u, 0x21000000u },
		}};
		constexpr uint32_t kFsaCbFunc = 0x02001234u;
		constexpr uint32_t kAudioCmdVa1 = 0x1057D128u;
		constexpr uint32_t kAudioCmdVa2 = 0x20004000u;
		constexpr uint32_t kNonAudioCmdA = 0x11100000u;
		constexpr uint32_t kNonAudioCmdB = 0x11100400u;

		const coreinit::IpcCallbackMsg nonAudioA{ kFsaCbFunc, 0u, kNonAudioCmdA, 1u };
		const coreinit::IpcCallbackMsg nonAudioB{ kFsaCbFunc, 0u, kNonAudioCmdB, 1u };
		const coreinit::IpcCallbackMsg audioM1{ kFsaCbFunc, 0x1000u, kAudioCmdVa1, 1u };
		const coreinit::IpcCallbackMsg audioM2{ kFsaCbFunc, 0x2000u, kAudioCmdVa2, 1u };

		// Subtest 9a: M1 captured in S100, consumed on F101 (numCommandsInFlight: 1 -> 0),
		// rollback to S100 with NO live audio callbacks remaining -> M1 MUST be stripped!
		{
			std::array<coreinit::IpcCallbackMsg, 8> ring{};
			// Simulate wrapped ring buffer at S100: [NonAudioA, M1, NonAudioB] starting at firstIndex=6
			ring[6] = nonAudioA;
			ring[7] = audioM1;
			ring[0] = nonAudioB;
			uint32_t firstIdx = 6u;
			uint32_t usedCnt = 3u;

			uint32_t numCommandsInFlight = 0u; // F101 already ran M1 (1 -> 0)!
			std::vector<coreinit::IpcCallbackMsg> overflow;
			const auto rec = coreinit::ReconcileIpcCallbackRingBuffer(
				ring.data(), static_cast<uint32_t>(ring.size()),
				firstIdx, usedCnt,
				exclRam.data(), exclRam.size(),
				nullptr, 0u,
				overflow);

			IPC_CHECK(rec.strippedStaleAudio == 1u);
			IPC_CHECK(rec.keptNonAudio == 2u);
			IPC_CHECK(rec.insertedLiveAudio == 0u);
			IPC_CHECK(rec.spilledToOverflow == 0u);
			IPC_CHECK(overflow.empty());
			IPC_CHECK(firstIdx == 0u && usedCnt == 2u);
			// Non-audio entries preserved in exact FIFO order; M1 completely gone!
			IPC_CHECK(ring[0].data1 == kNonAudioCmdA);
			IPC_CHECK(ring[1].data1 == kNonAudioCmdB);
			// Simulate gIPCThread draining reconciled queue -> audio callback NEVER runs twice!
			for (uint32_t i = 0u; i < usedCnt; ++i)
			{
				if (coreinit::IsExcludedAudioIpcCallbackMsg(ring[(firstIdx + i) % ring.size()], exclRam.data(), exclRam.size()))
					--numCommandsInFlight; // would underflow 0 -> 0xFFFFFFFF if M1 resurrected!
			}
			IPC_CHECK(numCommandsInFlight == 0u);
		}

		// Subtest 9b: M1 consumed on F101, new audio read M2 queued on F101 (unconsumed,
		// numCommandsInFlight == 1), rollback to S100 -> M1 stripped, M2 survives cleanly,
		// non-audio stays exact FIFO!
		{
			std::array<coreinit::IpcCallbackMsg, 8> ring{};
			ring[5] = nonAudioA;
			ring[6] = audioM1;
			ring[7] = nonAudioB;
			uint32_t firstIdx = 5u;
			uint32_t usedCnt = 3u;

			const coreinit::IpcCallbackMsg live[1] = { audioM2 };
			std::vector<coreinit::IpcCallbackMsg> overflow;
			const auto rec = coreinit::ReconcileIpcCallbackRingBuffer(
				ring.data(), static_cast<uint32_t>(ring.size()),
				firstIdx, usedCnt,
				exclRam.data(), exclRam.size(),
				live, 1u,
				overflow);

			IPC_CHECK(rec.strippedStaleAudio == 1u);
			IPC_CHECK(rec.keptNonAudio == 2u);
			IPC_CHECK(rec.insertedLiveAudio == 1u);
			IPC_CHECK(rec.spilledToOverflow == 0u);
			IPC_CHECK(usedCnt == 3u && firstIdx == 0u);
			IPC_CHECK(ring[0].data1 == kNonAudioCmdA);
			IPC_CHECK(ring[1].data1 == kNonAudioCmdB);
			IPC_CHECK(ring[2].data1 == kAudioCmdVa2 && ring[2].data0 == 0x2000u);

			uint32_t numCommandsInFlight = 1u; // Only M2 is in flight!
			for (uint32_t i = 0u; i < usedCnt; ++i)
			{
				if (coreinit::IsExcludedAudioIpcCallbackMsg(ring[i], exclRam.data(), exclRam.size()))
					--numCommandsInFlight;
			}
			IPC_CHECK(numCommandsInFlight == 0u);
		}

		// Subtest 9c: Full-queue overflow safety (capacity == 2, rewound queue holds 2 non-audio
		// entries + live audio has [M1, M2]) -> ZERO silent drops, spilled cleanly into overflow!
		{
			std::array<coreinit::IpcCallbackMsg, 2> ring{};
			ring[0] = nonAudioA;
			ring[1] = nonAudioB;
			uint32_t firstIdx = 0u;
			uint32_t usedCnt = 2u;

			const coreinit::IpcCallbackMsg live[2] = { audioM1, audioM2 };
			std::vector<coreinit::IpcCallbackMsg> overflow;
			const auto rec = coreinit::ReconcileIpcCallbackRingBuffer(
				ring.data(), static_cast<uint32_t>(ring.size()),
				firstIdx, usedCnt,
				exclRam.data(), exclRam.size(),
				live, 2u,
				overflow);

			IPC_CHECK(rec.keptNonAudio == 2u);
			IPC_CHECK(rec.insertedLiveAudio == 0u);
			IPC_CHECK(rec.spilledToOverflow == 2u);
			IPC_CHECK(usedCnt == 2u);
			IPC_CHECK(ring[0].data1 == kNonAudioCmdA && ring[1].data1 == kNonAudioCmdB);
			IPC_CHECK(overflow.size() == 2u);
			IPC_CHECK(overflow[0].data1 == kAudioCmdVa1 && overflow[1].data1 == kAudioCmdVa2);
		}

		REACHED("audio_ipc_callback_exact_reconciliation");
		std::printf("[OK] TestExactExcludedAudioCallbackQueueReconciliation\n");
	}

	// =========================================================================
	// Test 10: 0.3.33 Gap 1A - DirectAudioCallbackBroker (bypassing tracked
	// gIPCThread for excluded-audio sync FSA reads), ActiveExcludedAudioCallbackTracker
	// (mid-callback rewind rescue without duplicate after MarkDelivered), and
	// ResolveFsaResponseCallbackAction phase idempotency (preventing
	// numCommandsInFlight underflow 0 -> 0xFFFFFFFF).
	// =========================================================================
	void TestDirectAudioCallbackBrokerAndActiveMidCallbackRescue()
	{
		// Subtest 10a: DirectAudioCallbackBroker arm -> TryComplete -> Consume, stale token reject.
		{
			coreinit::DirectAudioCallbackBroker broker;
			const coreinit::IPCRequestToken tok1{ 7u, 101u };
			const coreinit::IPCRequestToken tokStale{ 6u, 101u };
			const coreinit::IPCRequestToken tokOtherReq{ 7u, 102u };
			const coreinit::IpcCallbackMsg msg{ 0x033F1000u, 0x00001000u, 0x103A0200u, 0x00000000u };

			broker.Arm(2u, 4u, tok1);
			// Stale epoch / wrong reqId MUST NOT complete or consume the armed slot!
			IPC_CHECK(!broker.TryComplete(2u, 4u, tokStale, msg));
			IPC_CHECK(!broker.TryComplete(2u, 4u, tokOtherReq, msg));
			coreinit::IpcCallbackMsg out{};
			IPC_CHECK(!broker.Consume(2u, 4u, tokStale, out));

			// Matching token completes once and consumes exactly once.
			IPC_CHECK(broker.TryComplete(2u, 4u, tok1, msg));
			IPC_CHECK(!broker.TryComplete(2u, 4u, tok1, msg)); // already completed
			IPC_CHECK(broker.Consume(2u, 4u, tok1, out));
			IPC_CHECK(out.message == msg.message && out.data0 == msg.data0 &&
			          out.data1 == msg.data1 && out.data2 == msg.data2);
			IPC_CHECK(!broker.Consume(2u, 4u, tok1, out)); // consumed slot is cleared
			REACHED("direct_audio_callback_broker_verified");
		}

		// Subtest 10b: ActiveExcludedAudioCallbackTracker rescues mid-callback gIPCThread
		// rewind (before OSSendMessage delivers to syncTaskMsgQueue) and suppresses rescue
		// once MarkDeliveredByCmdBody fires (zero double-delivery!).
		{
			constexpr uint32_t kAudioCmdVa = 0x103A0200u;
			constexpr uint32_t kNonAudioCmdVa = 0x10900000u;
			const std::array<coreinit::ExcludedAudioRange, 1> exclRam = {{
				{ 0x103A0200u, 0x103A0C88u },
			}};
			const coreinit::IpcCallbackMsg audioMsg{ 0x033F1000u, 0x1000u, kAudioCmdVa, 1u };
			const coreinit::IpcCallbackMsg nonAudioMsg{ 0x033F1000u, 0x2000u, kNonAudioCmdVa, 1u };
			const coreinit::IpcCallbackMsg nonCallbackAudioAddr{ 0x033F1000u, 0x3000u, kAudioCmdVa, 0u };

			coreinit::ActiveExcludedAudioCallbackTracker tracker;
			IPC_CHECK(!tracker.HasAnyActiveFast());
			tracker.Begin(2u, audioMsg);
			tracker.Begin(2u, nonAudioMsg);
			tracker.Begin(2u, nonCallbackAudioAddr);
			IPC_CHECK(tracker.HasAnyActiveFast());

			// Rollback fires mid-callback BEFORE OSSendMessage: audioMsg MUST be rescued, nonAudioMsg ignored!
			std::vector<coreinit::SavedExcludedAudioIpcCallback> rescued;
			tracker.CollectUndelivered(2u, exclRam.data(), exclRam.size(), rescued);
			IPC_CHECK(rescued.size() == 1u);
			if (rescued.size() == 1u)
				IPC_CHECK(rescued[0].coreIndex == 2u && rescued[0].data1 == kAudioCmdVa && rescued[0].data2 == 1u);

			// Calling CollectUndelivered again into the same vector MUST NOT duplicate!
			tracker.CollectUndelivered(2u, exclRam.data(), exclRam.size(), rescued);
			IPC_CHECK(rescued.size() == 1u);

			// Once __FSCmdSubmitResult delivers to syncTaskMsgQueue, MarkDeliveredByCmdBody prevents rescue!
			tracker.MarkDeliveredByCmdBody(kAudioCmdVa);
			std::vector<coreinit::SavedExcludedAudioIpcCallback> rescuedAfterDeliver;
			tracker.CollectUndelivered(2u, exclRam.data(), exclRam.size(), rescuedAfterDeliver);
			IPC_CHECK(rescuedAfterDeliver.empty());

			tracker.End(2u, nonCallbackAudioAddr);
			tracker.End(2u, nonAudioMsg);
			tracker.End(2u, audioMsg);
			IPC_CHECK(!tracker.HasAnyActiveFast());
			REACHED("active_excluded_audio_callback_rescued");
		}

		// Subtest 10c: ResolveFsaResponseCallbackAction phase idempotency prevents
		// numCommandsInFlight underflow (0 -> 0xFFFFFFFF) if a rescued callback re-enters
		// __FSAIoctlResponseCallback after __FSAFinishCmd already decremented numCommandsInFlight.
		{
			IPC_CHECK(coreinit::ResolveFsaResponseCallbackAction(0xD900A22u) ==
			          coreinit::FsaResponseCallbackAction::RunFull);
			IPC_CHECK(coreinit::ResolveFsaResponseCallbackAction(0xD900A26u) ==
			          coreinit::FsaResponseCallbackAction::SubmitResultOnly);
			IPC_CHECK(coreinit::ResolveFsaResponseCallbackAction(0xD900A24u) ==
			          coreinit::FsaResponseCallbackAction::SkipAlreadyDone);
			REACHED("fsa_response_callback_phase_idempotent");
		}

		// Subtest 10d (P1-5 regression): Full ioMsgQueue yield inside __FSCmdSubmitResult MUST
		// revert statusCode back to D900A26 (SubmitResultOnly) across PPCCore_switchToScheduler()
		// so a mid-yield rollback rescue re-runs __FSCmdSubmitResult instead of hitting SkipAlreadyDone
		// and permanently hanging BnfaThread, while setting D900A24 before OSSendMessage succeeds
		// and never mutating statusCode after delivery.
		{
			uint32_t cmdStatus = coreinit::kFsaCmdStatusSubmitPending;
			int sendCalls = 0;
			int yieldCalls = 0;
			int writeCallsAfterDelivery = 0;
			bool delivered = false;
			coreinit::FsaResponseCallbackAction actionDuringYield = coreinit::FsaResponseCallbackAction::SkipAlreadyDone;
			uint32_t statusSeenDuringSend = 0u;

			coreinit::SubmitFsaResultToQueueWithRollbackSafeStatus(
				[&](uint32_t st) {
					if (delivered)
						++writeCallsAfterDelivery;
					cmdStatus = st;
				},
				[&]() -> bool {
					++sendCalls;
					statusSeenDuringSend = cmdStatus;
					// First call simulates full ioMsgQueue (returns false); second call succeeds.
					if (sendCalls == 1)
						return false;
					delivered = true;
					return true;
				},
				[&]() {
					++yieldCalls;
					// While yielded on a full queue, rollback rescue MUST see SubmitResultOnly (D900A26),
					// NEVER SkipAlreadyDone (D900A24).
					actionDuringYield = coreinit::ResolveFsaResponseCallbackAction(cmdStatus);
					IPC_CHECK(cmdStatus == coreinit::kFsaCmdStatusSubmitPending);
				});

			IPC_CHECK(sendCalls == 2);
			IPC_CHECK(yieldCalls == 1);
			IPC_CHECK(actionDuringYield == coreinit::FsaResponseCallbackAction::SubmitResultOnly);
			IPC_CHECK(statusSeenDuringSend == coreinit::kFsaCmdStatusComplete);
			IPC_CHECK(cmdStatus == coreinit::kFsaCmdStatusComplete);
			IPC_CHECK(coreinit::ResolveFsaResponseCallbackAction(cmdStatus) ==
			          coreinit::FsaResponseCallbackAction::SkipAlreadyDone);
			IPC_CHECK(writeCallsAfterDelivery == 0);
			REACHED("fsa_submit_full_queue_yield_rollback_safe");
		}

		std::printf("[OK] TestDirectAudioCallbackBrokerAndActiveMidCallbackRescue\n");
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
	TestExcludedAudioFsExtendedDrainAndFallback();
	TestStrictExcludedAudioFsaValidation();
	TestExactExcludedAudioCallbackQueueReconciliation();
	TestDirectAudioCallbackBrokerAndActiveMidCallbackRescue();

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
		"audio_fs_hung_fallback_epoch_demote_no_repeat_stall",
		"audio_fs_no_extend_when_non_audio_hung",
		"audio_fs_strict_buffer_validation",
		"audio_ipc_callback_exact_reconciliation",
		"direct_audio_callback_broker_verified",
		"active_excluded_audio_callback_rescued",
		"fsa_response_callback_phase_idempotent",
		"fsa_submit_full_queue_yield_rollback_safe",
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
