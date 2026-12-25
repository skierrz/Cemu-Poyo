#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

#ifndef COREINIT_IPC_QUIESCE_ONLY
#include "Cafe/IOSU/iosu_ipc_common.h"
#include "Cafe/IOSU/iosu_types_common.h"
#endif

namespace coreinit
{
	static constexpr size_t IPC_QUIESCE_CORE_COUNT = 3;
	static constexpr size_t IPC_QUIESCE_NUM_SLOTS = 0x30;

	struct IPCQuiesceResult
	{
		bool quiesced = true;
		uint64_t newEpoch = 1;
		uint32_t remainingInFlight = 0;
		uint32_t remainingDeliveries = 0;
		double waitedMs = 0.0;
	};

	struct IPCQuiesceStats
	{
		uint64_t snapshotEpoch = 1;
		uint32_t inFlightQuiesceable = 0;
		uint32_t inFlightListeners = 0;
		uint32_t activeReplyDeliveries = 0;
		uint64_t droppedStaleResponses = 0;
		uint64_t quiesceCalls = 0;
		uint64_t quiesceWaits = 0;
		uint64_t quiesceTimeouts = 0;
	};

	// Host-side tracker for in-flight IOSU IPC requests across guest RAM snapshot
	// capture and restore boundaries. Lives strictly in host memory so BaseSnapshot
	// / CoW restores never rewind its epoch or in-flight counters.
	class IPCQuiesceCoordinator
	{
	public:
		void Reset()
		{
			std::lock_guard lock(m_mtx);
			for (auto& coreSlots : m_slots)
			{
				for (auto& slot : coreSlots)
					slot = SlotState{};
			}
			m_snapshotEpoch = 1;
			m_inFlightQuiesceable = 0;
			m_inFlightListeners = 0;
			m_activeReplyDeliveries = 0;
			m_ramSnapshotBarrierDepth = 0;
			m_shutdown = false;
			m_droppedStaleResponses = 0;
			m_quiesceCalls = 0;
			m_quiesceWaits = 0;
			m_quiesceTimeouts = 0;
			m_cv.notify_all();
		}

		void SetShutdown(bool shutdown)
		{
			std::lock_guard lock(m_mtx);
			m_shutdown = shutdown;
			m_cv.notify_all();
		}

		void WaitForActiveDeliveriesToDrain()
		{
			std::unique_lock lock(m_mtx);
			m_cv.wait(lock, [this]() {
				return m_activeReplyDeliveries == 0;
			});
		}

		void OnSubmit(uint32_t coreIndex, size_t slotIndex, bool isLongLivedListener)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || slotIndex >= IPC_QUIESCE_NUM_SLOTS)
				return;
			std::lock_guard lock(m_mtx);
			SlotState& slot = m_slots[coreIndex][slotIndex];
			if (slot.hasCurrentEpochReq)
			{
				// Defensive accounting if a slot is re-submitted without a prior reply.
				if (slot.currentReqIsListener)
					++slot.staleListenerCount;
				else
					++slot.staleNonListenerCount;
			}
			slot.hasCurrentEpochReq = true;
			slot.currentReqIsListener = isLongLivedListener;
			if (isLongLivedListener)
				++m_inFlightListeners;
			else
				++m_inFlightQuiesceable;
		}

		// Filters incoming IOSU responses for ppcCoreIndex against the active snapshot epoch.
		// Stale responses from prior epochs are dropped immediately without blocking on a RAM
		// snapshot barrier or mutating guest RAM. Live responses wait for any active RAM
		// snapshot capture barrier to complete, then increment m_activeReplyDeliveries until
		// the caller invokes FinishReplyDelivery().
		void PrepareReplyDelivery(uint32_t coreIndex,
		                          const size_t* slotIndices,
		                          uint32_t numResponses,
		                          uint32_t* outLiveResponseIndices,
		                          uint32_t& outNumLive,
		                          uint32_t& outDroppedStale)
		{
			outNumLive = 0;
			outDroppedStale = 0;
			if (numResponses == 0 || !slotIndices || !outLiveResponseIndices)
				return;

			std::unique_lock lock(m_mtx);
			if (m_shutdown)
				return;

			if (coreIndex >= IPC_QUIESCE_CORE_COUNT)
			{
				m_droppedStaleResponses += numResponses;
				outDroppedStale = numResponses;
				return;
			}

			while (m_ramSnapshotBarrierDepth > 0 && !m_shutdown)
			{
				if (!HasAnyLiveResponseLocked(coreIndex, slotIndices, numResponses))
					break;
				m_cv.wait(lock);
			}

			if (m_shutdown)
				return;

			for (uint32_t i = 0; i < numResponses; ++i)
			{
				const size_t slotIdx = slotIndices[i];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS)
				{
					++m_droppedStaleResponses;
					++outDroppedStale;
					continue;
				}
				SlotState& slot = m_slots[coreIndex][slotIdx];
				if (slot.staleNonListenerCount > 0)
				{
					// Non-listener IOSU queues (FSA/MCP) process in FIFO order, so an older
					// timed-out request from a prior epoch completes before any newer request
					// that reused the slot.
					--slot.staleNonListenerCount;
					if (m_inFlightQuiesceable > 0)
						--m_inFlightQuiesceable;
					++m_droppedStaleResponses;
					++outDroppedStale;
				}
				else if (slot.hasCurrentEpochReq && !(slot.currentReqIsListener && slot.staleListenerCount > 0))
				{
					if (slot.currentReqIsListener)
					{
						if (m_inFlightListeners > 0)
							--m_inFlightListeners;
					}
					else
					{
						if (m_inFlightQuiesceable > 0)
							--m_inFlightQuiesceable;
					}
					slot.hasCurrentEpochReq = false;
					slot.currentReqIsListener = false;
					outLiveResponseIndices[outNumLive++] = i;
				}
				else if (slot.staleListenerCount > 0)
				{
					--slot.staleListenerCount;
					if (m_inFlightListeners > 0)
						--m_inFlightListeners;
					++m_droppedStaleResponses;
					++outDroppedStale;
				}
				else
				{
					// Unexpected/untracked response: drop safely instead of corrupting guest RAM.
					++m_droppedStaleResponses;
					++outDroppedStale;
				}
			}

			if (outNumLive > 0)
			{
				++m_activeReplyDeliveries;
			}
			else if (m_inFlightQuiesceable == 0 && m_activeReplyDeliveries == 0)
			{
				m_cv.notify_all();
			}
		}

		void FinishReplyDelivery()
		{
			std::lock_guard lock(m_mtx);
			if (m_activeReplyDeliveries > 0)
				--m_activeReplyDeliveries;
			if (m_activeReplyDeliveries == 0)
				m_cv.notify_all();
		}

		// Drains in-flight short-lived IOSU requests (e.g. /dev/fsa, /dev/mcp) and any
		// active reply deliveries up to timeout. When advanceEpoch is true (before a RAM
		// restore), increments m_snapshotEpoch and demotes any remaining in-flight entries
		// (long-lived listeners or timed-out requests) so late replies are dropped cleanly.
		IPCQuiesceResult QuiesceForSnapshot(std::chrono::milliseconds timeout, bool advanceEpoch)
		{
			std::unique_lock lock(m_mtx);
			++m_quiesceCalls;

			IPCQuiesceResult res{};
			const bool needWait = (m_inFlightQuiesceable > 0 || m_activeReplyDeliveries > 0) && !m_shutdown;
			if (needWait)
			{
				const auto t0 = std::chrono::steady_clock::now();
				++m_quiesceWaits;
				if (timeout.count() > 0)
				{
					const auto deadline = t0 + timeout;
					m_cv.wait_until(lock, deadline, [this]() {
						return m_shutdown || (m_inFlightQuiesceable == 0 && m_activeReplyDeliveries == 0);
					});
				}
				res.waitedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			}

			res.remainingInFlight = m_inFlightQuiesceable;
			res.remainingDeliveries = m_activeReplyDeliveries;
			res.quiesced = (m_inFlightQuiesceable == 0 && m_activeReplyDeliveries == 0);
			if (!res.quiesced && !m_shutdown)
				++m_quiesceTimeouts;

			if (advanceEpoch)
			{
				++m_snapshotEpoch;
				if (m_inFlightQuiesceable > 0 || m_inFlightListeners > 0)
				{
					for (auto& coreSlots : m_slots)
					{
						for (auto& slot : coreSlots)
						{
							if (slot.hasCurrentEpochReq)
							{
								if (slot.currentReqIsListener)
									++slot.staleListenerCount;
								else
									++slot.staleNonListenerCount;
								slot.hasCurrentEpochReq = false;
								slot.currentReqIsListener = false;
							}
						}
					}
				}
				m_cv.notify_all();
				// Drain any already-started reply delivery touching guest RAM now that
				// all pre-restore requests are demoted to stale and cannot start new deliveries.
				if (m_activeReplyDeliveries > 0 && !m_shutdown)
				{
					m_cv.wait(lock, [this]() {
						return m_shutdown || m_activeReplyDeliveries == 0;
					});
					res.remainingDeliveries = m_activeReplyDeliveries;
					res.quiesced = (m_inFlightQuiesceable == 0 && m_activeReplyDeliveries == 0);
				}
			}

			res.newEpoch = m_snapshotEpoch;
			return res;
		}

		// Blocks new live IOSU reply deliveries from touching guest RAM during snapshot
		// capture, and waits for any already-started delivery to finish.
		bool BeginRamSnapshotBarrier(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000))
		{
			std::unique_lock lock(m_mtx);
			++m_ramSnapshotBarrierDepth;
			if (m_activeReplyDeliveries == 0 || m_shutdown)
				return true;
			const auto deadline = std::chrono::steady_clock::now() + timeout;
			return m_cv.wait_until(lock, deadline, [this]() {
				return m_shutdown || m_activeReplyDeliveries == 0;
			});
		}

		void EndRamSnapshotBarrier()
		{
			std::lock_guard lock(m_mtx);
			if (m_ramSnapshotBarrierDepth > 0)
				--m_ramSnapshotBarrierDepth;
			if (m_ramSnapshotBarrierDepth == 0)
				m_cv.notify_all();
		}

		uint64_t GetSnapshotEpoch() const
		{
			std::lock_guard lock(m_mtx);
			return m_snapshotEpoch;
		}

		IPCQuiesceStats GetStats() const
		{
			std::lock_guard lock(m_mtx);
			IPCQuiesceStats stats{};
			stats.snapshotEpoch = m_snapshotEpoch;
			stats.inFlightQuiesceable = m_inFlightQuiesceable;
			stats.inFlightListeners = m_inFlightListeners;
			stats.activeReplyDeliveries = m_activeReplyDeliveries;
			stats.droppedStaleResponses = m_droppedStaleResponses;
			stats.quiesceCalls = m_quiesceCalls;
			stats.quiesceWaits = m_quiesceWaits;
			stats.quiesceTimeouts = m_quiesceTimeouts;
			return stats;
		}

	private:
		struct SlotState
		{
			bool hasCurrentEpochReq = false;
			bool currentReqIsListener = false;
			uint32_t staleNonListenerCount = 0;
			uint32_t staleListenerCount = 0;
		};

		bool HasAnyLiveResponseLocked(uint32_t coreIndex, const size_t* slotIndices, uint32_t numResponses) const noexcept
		{
			if (numResponses == 1)
			{
				const size_t slotIdx = slotIndices[0];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS)
					return false;
				const SlotState& slot = m_slots[coreIndex][slotIdx];
				if (slot.staleNonListenerCount > 0)
					return false;
				return slot.hasCurrentEpochReq && !(slot.currentReqIsListener && slot.staleListenerCount > 0);
			}

			for (uint32_t i = 0; i < numResponses; ++i)
			{
				const size_t slotIdx = slotIndices[i];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS)
					continue;
				const SlotState& slot = m_slots[coreIndex][slotIdx];
				if (!slot.hasCurrentEpochReq)
					continue;
				uint32_t priorSameSlot = 0;
				for (uint32_t j = 0; j < i; ++j)
				{
					if (slotIndices[j] == slotIdx)
						++priorSameSlot;
				}
				if (slot.currentReqIsListener)
				{
					if (priorSameSlot >= slot.staleNonListenerCount + slot.staleListenerCount)
						return true;
				}
				else
				{
					if (priorSameSlot >= slot.staleNonListenerCount)
						return true;
				}
			}
			return false;
		}

		mutable std::mutex m_mtx;
		std::condition_variable m_cv;
		std::array<std::array<SlotState, IPC_QUIESCE_NUM_SLOTS>, IPC_QUIESCE_CORE_COUNT> m_slots{};
		uint64_t m_snapshotEpoch = 1;
		uint32_t m_inFlightQuiesceable = 0;
		uint32_t m_inFlightListeners = 0;
		uint32_t m_activeReplyDeliveries = 0;
		uint32_t m_ramSnapshotBarrierDepth = 0;
		bool m_shutdown = false;
		uint64_t m_droppedStaleResponses = 0;
		uint64_t m_quiesceCalls = 0;
		uint64_t m_quiesceWaits = 0;
		uint64_t m_quiesceTimeouts = 0;
	};

#ifndef COREINIT_IPC_QUIESCE_ONLY
	void IPCDriver_NotifyResponses(uint32 ppcCoreIndex, IPCCommandBody** responseArray, uint32 numResponses);
	void IPCCloseAllHandles();

	// Quiesce in-flight host IOSU IPC before BaseSnapshot / CoW capture or restore.
	IPCQuiesceResult IPC_QuiesceForSnapshot(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000), bool advanceEpoch = false);
	bool IPC_BeginRamSnapshotBarrier(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000));
	void IPC_EndRamSnapshotBarrier();
	IPCQuiesceStats IPC_GetQuiesceStats();
	uint64_t IPC_GetSnapshotEpoch();

	class IPC_ScopedRamSnapshotBarrier
	{
	public:
		explicit IPC_ScopedRamSnapshotBarrier(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000))
			: m_drained(IPC_BeginRamSnapshotBarrier(timeout))
		{
		}
		~IPC_ScopedRamSnapshotBarrier()
		{
			IPC_EndRamSnapshotBarrier();
		}
		IPC_ScopedRamSnapshotBarrier(const IPC_ScopedRamSnapshotBarrier&) = delete;
		IPC_ScopedRamSnapshotBarrier& operator=(const IPC_ScopedRamSnapshotBarrier&) = delete;

		bool DrainedCleanly() const noexcept { return m_drained; }

	private:
		bool m_drained = true;
	};

	IOSDevHandle IOS_Open(const char* devicePath, uint32 flags);
	IOS_ERROR IOS_Close(IOSDevHandle devHandle);
	IOS_ERROR IOS_Ioctl(IOSDevHandle devHandle, uint32 requestId, void* ptrIn, uint32 sizeIn, void* ptrOut, uint32 sizeOut);
	IOS_ERROR IOS_IoctlAsync(IOSDevHandle devHandle, uint32 requestId, void* ptrIn, uint32 sizeIn, void* ptrOut, uint32 sizeOut, MEMPTR<void> asyncResultFunc, MEMPTR<void> asyncResultUserParam);
	IOS_ERROR IOS_Ioctlv(IOSDevHandle devHandle, uint32 requestId, uint32 numIn, uint32 numOut, IPCIoctlVector* vec);
	IOS_ERROR IOS_IoctlvAsync(IOSDevHandle devHandle, uint32 requestId, uint32 numIn, uint32 numOut, IPCIoctlVector* vec, MEMPTR<void> asyncResultFunc, MEMPTR<void> asyncResultUserParam);

	void MapIPCExports();
	void InitializeIPC();
#endif
};
