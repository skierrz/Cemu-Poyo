#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <vector>

#ifndef COREINIT_IPC_QUIESCE_ONLY
#include <span>
#include "Cafe/IOSU/iosu_ipc_common.h"
#include "Cafe/IOSU/iosu_types_common.h"
#endif

namespace coreinit
{
	static constexpr size_t IPC_QUIESCE_CORE_COUNT = 3;
	static constexpr size_t IPC_QUIESCE_NUM_SLOTS = 0x30;

	// Monotonic per-request identity assigned at IOSU submission time so out-of-order
	// replies reusing a guest IPC slot after a timed-out snapshot restore are matched
	// by exact (epoch, reqId) instead of fragile FIFO assumptions.
	struct IPCRequestToken
	{
		uint64_t epoch = 0;
		uint64_t reqId = 0;

		bool IsValid() const noexcept { return epoch != 0 && reqId != 0; }
	};

	// Returns true for IOSU device paths whose async requests act as long-lived event
	// listeners (not short-lived I/O requests that should stall snapshot quiescing).
	inline bool IsLongLivedListenerDevicePath(std::string_view devicePath) noexcept
	{
		static constexpr std::array<std::string_view, 5> kListenerPrefixes = {
			"/dev/fpd",
			"/dev/uhs",
			"/dev/ccr_cdc",
			"/dev/nim",
			"/dev/socket",
		};
		for (const std::string_view prefix : kListenerPrefixes)
		{
			if (devicePath == prefix)
				return true;
			if (devicePath.size() > prefix.size() &&
			    devicePath.substr(0, prefix.size()) == prefix &&
			    devicePath[prefix.size()] == '/')
			{
				return true;
			}
		}
		return false;
	}

	struct IPCQuiesceResult
	{
		bool quiesced = true;
		uint64_t newEpoch = 1;
		uint32_t remainingInFlight = 0;
		uint32_t remainingExcludedAudio = 0;
		uint32_t remainingDeliveries = 0;
		double waitedMs = 0.0;
	};

	struct IPCQuiesceStats
	{
		uint64_t snapshotEpoch = 1;
		uint32_t inFlightQuiesceable = 0;
		uint32_t inFlightExcludedAudio = 0;
		uint32_t inFlightListeners = 0;
		uint32_t activeReplyDeliveries = 0;
		uint64_t droppedStaleResponses = 0;
		uint64_t preservedAudioResponses = 0;
		uint64_t quiesceCalls = 0;
		uint64_t quiesceWaits = 0;
		uint64_t quiesceTimeouts = 0;
	};

	// Host-side tracker for in-flight IOSU IPC requests across guest RAM snapshot
	// capture and restore boundaries. Lives strictly in host memory so BaseSnapshot
	// / CoW restores never rewind its epoch, reqId, or in-flight counters.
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
			m_nextReqId = 1;
			m_inFlightQuiesceable = 0;
			m_inFlightExcludedAudio = 0;
			m_inFlightListeners = 0;
			m_activeReplyDeliveries = 0;
			m_ramSnapshotBarrierDepth = 0;
			m_shutdown = false;
			m_droppedStaleResponses = 0;
			m_preservedAudioResponses = 0;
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

		IPCRequestToken OnSubmit(uint32_t coreIndex, size_t slotIndex, bool isLongLivedListener, bool isExcludedAudio = false)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || slotIndex >= IPC_QUIESCE_NUM_SLOTS)
				return IPCRequestToken{};
			const bool excludedAudio = !isLongLivedListener && isExcludedAudio;
			std::lock_guard lock(m_mtx);
			SlotState& slot = m_slots[coreIndex][slotIndex];
			const IPCRequestToken tok{ m_snapshotEpoch, m_nextReqId++ };
			slot.inFlight.push_back(InFlightRequest{ tok.epoch, tok.reqId, isLongLivedListener, excludedAudio, false });
			slot.activeEpoch = tok.epoch;
			slot.activeReqId = tok.reqId;
			slot.activeIsListener = isLongLivedListener;
			if (isLongLivedListener)
				++m_inFlightListeners;
			else if (excludedAudio)
				++m_inFlightExcludedAudio;
			else
				++m_inFlightQuiesceable;
			return tok;
		}

		// Filters incoming IOSU responses using exact per-request monotonic (epoch, reqId) tokens.
		// Out-of-order fast replies in the current epoch are delivered live even while older
		// timed-out requests from prior epochs remain in flight on the same slot.
		// Excluded audio FS requests (BnfaThread / kNusFsClientVa) that crossed a mid-match
		// restore epoch advance remain live and are flagged in outSurvivedRestore (if non-null)
		// so the caller can deliver them without mutating rewound guest IPC descriptors.
		void PrepareReplyDeliveryWithTokens(uint32_t coreIndex,
		                                    const size_t* slotIndices,
		                                    const IPCRequestToken* tokens,
		                                    uint32_t numResponses,
		                                    uint32_t* outLiveResponseIndices,
		                                    uint32_t& outNumLive,
		                                    uint32_t& outDroppedStale,
		                                    bool* outSurvivedRestore = nullptr)
		{
			outNumLive = 0;
			outDroppedStale = 0;
			if (numResponses == 0 || !slotIndices || !tokens || !outLiveResponseIndices)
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
				if (!HasAnyLiveTokenResponseLocked(coreIndex, slotIndices, tokens, numResponses))
					break;
				m_cv.wait(lock);
			}

			if (m_shutdown)
				return;

			for (uint32_t i = 0; i < numResponses; ++i)
			{
				const size_t slotIdx = slotIndices[i];
				const IPCRequestToken tok = tokens[i];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS || !tok.IsValid())
				{
					++m_droppedStaleResponses;
					++outDroppedStale;
					continue;
				}
				SlotState& slot = m_slots[coreIndex][slotIdx];
				auto it = slot.inFlight.end();
				for (auto cur = slot.inFlight.begin(); cur != slot.inFlight.end(); ++cur)
				{
					if (cur->epoch == tok.epoch && cur->reqId == tok.reqId)
					{
						it = cur;
						break;
					}
				}
				if (it == slot.inFlight.end())
				{
					++m_droppedStaleResponses;
					++outDroppedStale;
					continue;
				}
				const bool wasListener = it->isListener;
				const bool wasExcludedAudio = it->isExcludedAudio;
				const bool survivedEpoch = wasExcludedAudio && it->survivedEpochAdvance;
				slot.inFlight.erase(it);
				if (wasListener)
				{
					if (m_inFlightListeners > 0)
						--m_inFlightListeners;
				}
				else if (wasExcludedAudio)
				{
					if (m_inFlightExcludedAudio > 0)
						--m_inFlightExcludedAudio;
				}
				else
				{
					if (m_inFlightQuiesceable > 0)
						--m_inFlightQuiesceable;
				}

				const bool isSameEpochLive = (tok.epoch == m_snapshotEpoch &&
				                              slot.activeEpoch == tok.epoch &&
				                              slot.activeReqId == tok.reqId);
				if (isSameEpochLive)
				{
					slot.activeEpoch = 0;
					slot.activeReqId = 0;
					slot.activeIsListener = false;
					if (outSurvivedRestore)
						outSurvivedRestore[outNumLive] = false;
					outLiveResponseIndices[outNumLive++] = i;
				}
				else if (survivedEpoch)
				{
					// Do not touch slot.activeEpoch/activeReqId: a newer post-restore request
					// in m_snapshotEpoch may already own this guest slot.
					++m_preservedAudioResponses;
					if (outSurvivedRestore)
						outSurvivedRestore[outNumLive] = true;
					outLiveResponseIndices[outNumLive++] = i;
				}
				else
				{
					++m_droppedStaleResponses;
					++outDroppedStale;
				}
			}

			if (outNumLive > 0)
			{
				++m_activeReplyDeliveries;
			}
			else if (m_inFlightQuiesceable == 0 && m_inFlightExcludedAudio == 0 && m_activeReplyDeliveries == 0)
			{
				m_cv.notify_all();
			}
			else if (m_inFlightExcludedAudio == 0 || m_inFlightQuiesceable == 0)
			{
				m_cv.notify_all();
			}
		}

		// Backward-compatible slot-only filter for callers without per-request tokens.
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
				const auto staleNonListenerIt = FindOldestStaleLocked(slot, /*isListener=*/false);
				const auto staleListenerIt = FindOldestStaleLocked(slot, /*isListener=*/true);
				const bool hasActive = (slot.activeEpoch == m_snapshotEpoch && slot.activeReqId != 0);
				if (staleNonListenerIt != slot.inFlight.end())
				{
					const bool wasExcludedAudio = staleNonListenerIt->isExcludedAudio;
					slot.inFlight.erase(staleNonListenerIt);
					if (wasExcludedAudio)
					{
						if (m_inFlightExcludedAudio > 0)
							--m_inFlightExcludedAudio;
					}
					else if (m_inFlightQuiesceable > 0)
					{
						--m_inFlightQuiesceable;
					}
					++m_droppedStaleResponses;
					++outDroppedStale;
				}
				else if (hasActive && !(slot.activeIsListener && staleListenerIt != slot.inFlight.end()))
				{
					bool wasExcludedAudio = false;
					for (auto cur = slot.inFlight.begin(); cur != slot.inFlight.end(); ++cur)
					{
						if (cur->epoch == slot.activeEpoch && cur->reqId == slot.activeReqId)
						{
							wasExcludedAudio = cur->isExcludedAudio;
							slot.inFlight.erase(cur);
							break;
						}
					}
					if (slot.activeIsListener)
					{
						if (m_inFlightListeners > 0)
							--m_inFlightListeners;
					}
					else if (wasExcludedAudio)
					{
						if (m_inFlightExcludedAudio > 0)
							--m_inFlightExcludedAudio;
					}
					else
					{
						if (m_inFlightQuiesceable > 0)
							--m_inFlightQuiesceable;
					}
					slot.activeEpoch = 0;
					slot.activeReqId = 0;
					slot.activeIsListener = false;
					outLiveResponseIndices[outNumLive++] = i;
				}
				else if (staleListenerIt != slot.inFlight.end())
				{
					slot.inFlight.erase(staleListenerIt);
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
			else if (m_inFlightQuiesceable == 0 && m_inFlightExcludedAudio == 0 && m_activeReplyDeliveries == 0)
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
		// restore), increments m_snapshotEpoch and demotes remaining non-audio in-flight entries
		// so late replies cannot corrupt rewound tracked guest RAM.
		// When preserveExcludedAudio is true (mid-match rollback with rollback-free audio active),
		// excluded audio FS reads (BnfaThread / kNusFsClientVa) get an extended drain window
		// (audioFsTimeout) and are exempt from epoch demotion so >50ms disk/OneDrive stalls
		// never drop BGM stream replies and permanently hang BnfaThread.
		IPCQuiesceResult QuiesceForSnapshot(std::chrono::milliseconds timeout,
		                                    bool advanceEpoch,
		                                    bool preserveExcludedAudio = false,
		                                    std::chrono::milliseconds audioFsTimeout = std::chrono::milliseconds(500))
		{
			std::unique_lock lock(m_mtx);
			++m_quiesceCalls;

			IPCQuiesceResult res{};
			const bool needWait = (m_inFlightQuiesceable > 0 || m_inFlightExcludedAudio > 0 || m_activeReplyDeliveries > 0) && !m_shutdown;
			if (needWait)
			{
				const auto t0 = std::chrono::steady_clock::now();
				++m_quiesceWaits;
				if (timeout.count() > 0)
				{
					const auto deadline = t0 + timeout;
					m_cv.wait_until(lock, deadline, [this]() {
						return m_shutdown || (m_inFlightQuiesceable == 0 && m_inFlightExcludedAudio == 0 && m_activeReplyDeliveries == 0);
					});
				}
				if (preserveExcludedAudio && m_inFlightExcludedAudio > 0 && !m_shutdown && audioFsTimeout > timeout)
				{
					const auto audioDeadline = t0 + audioFsTimeout;
					m_cv.wait_until(lock, audioDeadline, [this]() {
						return m_shutdown || (m_inFlightExcludedAudio == 0 && m_activeReplyDeliveries == 0);
					});
				}
				res.waitedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			}

			res.remainingInFlight = m_inFlightQuiesceable + m_inFlightExcludedAudio;
			res.remainingExcludedAudio = m_inFlightExcludedAudio;
			res.remainingDeliveries = m_activeReplyDeliveries;
			res.quiesced = (res.remainingInFlight == 0 && m_activeReplyDeliveries == 0);
			if (!res.quiesced && !m_shutdown)
				++m_quiesceTimeouts;

			if (advanceEpoch)
			{
				++m_snapshotEpoch;
				for (auto& coreSlots : m_slots)
				{
					for (auto& slot : coreSlots)
					{
						slot.activeEpoch = 0;
						slot.activeReqId = 0;
						slot.activeIsListener = false;
						for (auto& req : slot.inFlight)
						{
							if (req.isExcludedAudio)
								req.survivedEpochAdvance = preserveExcludedAudio;
						}
					}
				}
				m_cv.notify_all();
				// Drain any already-started reply delivery touching guest RAM now that
				// pre-restore tracked requests are demoted to stale.
				if (m_activeReplyDeliveries > 0 && !m_shutdown)
				{
					m_cv.wait(lock, [this]() {
						return m_shutdown || m_activeReplyDeliveries == 0;
					});
					res.remainingInFlight = m_inFlightQuiesceable + m_inFlightExcludedAudio;
					res.remainingExcludedAudio = m_inFlightExcludedAudio;
					res.remainingDeliveries = m_activeReplyDeliveries;
					res.quiesced = (res.remainingInFlight == 0 && m_activeReplyDeliveries == 0);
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
			stats.inFlightExcludedAudio = m_inFlightExcludedAudio;
			stats.inFlightListeners = m_inFlightListeners;
			stats.activeReplyDeliveries = m_activeReplyDeliveries;
			stats.droppedStaleResponses = m_droppedStaleResponses;
			stats.preservedAudioResponses = m_preservedAudioResponses;
			stats.quiesceCalls = m_quiesceCalls;
			stats.quiesceWaits = m_quiesceWaits;
			stats.quiesceTimeouts = m_quiesceTimeouts;
			return stats;
		}

	private:
		struct InFlightRequest
		{
			uint64_t epoch = 0;
			uint64_t reqId = 0;
			bool isListener = false;
			bool isExcludedAudio = false;
			bool survivedEpochAdvance = false;
		};

		struct SlotState
		{
			uint64_t activeEpoch = 0;
			uint64_t activeReqId = 0;
			bool activeIsListener = false;
			std::vector<InFlightRequest> inFlight;
		};

		bool IsEntryStaleLocked(const SlotState& slot, const InFlightRequest& req) const noexcept
		{
			return req.epoch != m_snapshotEpoch ||
			       slot.activeEpoch != req.epoch ||
			       slot.activeReqId != req.reqId;
		}

		std::vector<InFlightRequest>::iterator FindOldestStaleLocked(SlotState& slot, bool isListener) noexcept
		{
			for (auto it = slot.inFlight.begin(); it != slot.inFlight.end(); ++it)
			{
				if (it->isListener == isListener && IsEntryStaleLocked(slot, *it))
					return it;
			}
			return slot.inFlight.end();
		}

		uint32_t CountStaleLocked(const SlotState& slot, bool isListener) const noexcept
		{
			uint32_t count = 0;
			for (const auto& req : slot.inFlight)
			{
				if (req.isListener == isListener && IsEntryStaleLocked(slot, req))
					++count;
			}
			return count;
		}

		bool HasAnyLiveTokenResponseLocked(uint32_t coreIndex,
		                                   const size_t* slotIndices,
		                                   const IPCRequestToken* tokens,
		                                   uint32_t numResponses) const noexcept
		{
			for (uint32_t i = 0; i < numResponses; ++i)
			{
				const size_t slotIdx = slotIndices[i];
				const IPCRequestToken tok = tokens[i];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS || !tok.IsValid())
					continue;
				const SlotState& slot = m_slots[coreIndex][slotIdx];
				if (tok.epoch == m_snapshotEpoch &&
				    slot.activeEpoch == tok.epoch &&
				    slot.activeReqId == tok.reqId)
				{
					return true;
				}
				for (const auto& cur : slot.inFlight)
				{
					if (cur.epoch == tok.epoch && cur.reqId == tok.reqId &&
					    cur.isExcludedAudio && cur.survivedEpochAdvance)
					{
						return true;
					}
				}
			}
			return false;
		}

		bool HasAnyLiveResponseLocked(uint32_t coreIndex, const size_t* slotIndices, uint32_t numResponses) const noexcept
		{
			if (numResponses == 1)
			{
				const size_t slotIdx = slotIndices[0];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS)
					return false;
				const SlotState& slot = m_slots[coreIndex][slotIdx];
				const uint32_t staleNonListeners = CountStaleLocked(slot, false);
				if (staleNonListeners > 0)
					return false;
				const bool hasActive = (slot.activeEpoch == m_snapshotEpoch && slot.activeReqId != 0);
				const uint32_t staleListeners = CountStaleLocked(slot, true);
				return hasActive && !(slot.activeIsListener && staleListeners > 0);
			}

			for (uint32_t i = 0; i < numResponses; ++i)
			{
				const size_t slotIdx = slotIndices[i];
				if (slotIdx >= IPC_QUIESCE_NUM_SLOTS)
					continue;
				const SlotState& slot = m_slots[coreIndex][slotIdx];
				if (slot.activeEpoch != m_snapshotEpoch || slot.activeReqId == 0)
					continue;
				uint32_t priorSameSlot = 0;
				for (uint32_t j = 0; j < i; ++j)
				{
					if (slotIndices[j] == slotIdx)
						++priorSameSlot;
				}
				const uint32_t staleNonListeners = CountStaleLocked(slot, false);
				const uint32_t staleListeners = CountStaleLocked(slot, true);
				if (slot.activeIsListener)
				{
					if (priorSameSlot >= staleNonListeners + staleListeners)
						return true;
				}
				else
				{
					if (priorSameSlot >= staleNonListeners)
						return true;
				}
			}
			return false;
		}

		mutable std::mutex m_mtx;
		std::condition_variable m_cv;
		std::array<std::array<SlotState, IPC_QUIESCE_NUM_SLOTS>, IPC_QUIESCE_CORE_COUNT> m_slots{};
		uint64_t m_snapshotEpoch = 1;
		uint64_t m_nextReqId = 1;
		uint32_t m_inFlightQuiesceable = 0;
		uint32_t m_inFlightExcludedAudio = 0;
		uint32_t m_inFlightListeners = 0;
		uint32_t m_activeReplyDeliveries = 0;
		uint32_t m_ramSnapshotBarrierDepth = 0;
		bool m_shutdown = false;
		uint64_t m_droppedStaleResponses = 0;
		uint64_t m_preservedAudioResponses = 0;
		uint64_t m_quiesceCalls = 0;
		uint64_t m_quiesceWaits = 0;
		uint64_t m_quiesceTimeouts = 0;
	};

#ifndef COREINIT_IPC_QUIESCE_ONLY
	struct SavedExcludedAudioIpcCallback
	{
		uint32_t coreIndex = 0;
		uint32_t message = 0;
		uint32_t data0 = 0;
		uint32_t data1 = 0;
		uint32_t data2 = 0;
	};

	void IPCDriver_NotifyResponses(uint32 ppcCoreIndex, IPCCommandBody** responseArray, uint32 numResponses);
	void IPCCloseAllHandles();

	// Quiesce in-flight host IOSU IPC before BaseSnapshot / CoW capture or restore.
	IPCQuiesceResult IPC_QuiesceForSnapshot(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000),
	                                        bool advanceEpoch = false,
	                                        bool preserveExcludedAudio = false,
	                                        std::chrono::milliseconds audioFsTimeout = std::chrono::milliseconds(500));
	bool IPC_BeginRamSnapshotBarrier(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000));
	void IPC_EndRamSnapshotBarrier();
	IPCQuiesceStats IPC_GetQuiesceStats();
	uint64_t IPC_GetSnapshotEpoch();
	void IPC_CollectPendingExcludedAudioCallbacks(std::span<const std::pair<uint32_t, uint32_t>> excludedRam,
	                                              std::vector<SavedExcludedAudioIpcCallback>& out);
	void IPC_RestoreMissingExcludedAudioCallbacks(const std::vector<SavedExcludedAudioIpcCallback>& saved);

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
