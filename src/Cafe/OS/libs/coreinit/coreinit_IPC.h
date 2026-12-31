#pragma once

#include <array>
#include <atomic>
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

	struct ExcludedAudioRange
	{
		uint32_t begin = 0;
		uint32_t end = 0;
	};

	struct FsaAudioIpcValidationParams
	{
		struct BufferRange
		{
			uint32_t va = 0;
			uint32_t size = 0;
		};

		uint32_t fsClientVa = 0;
		uint32_t fsClientSize = 0;
		uint32_t fsCmdBlockVa = 0;
		uint32_t fsCmdBlockSize = 0;
		uint32_t ioMsgQueueVa = 0;
		uint32_t ioMsgQueueSize = 0;
		uint32_t ioMsgArrayVa = 0;
		uint32_t ioMsgArraySize = 0;
		std::array<BufferRange, 4> buffers{};
		uint32_t bufferCount = 0;
		bool hasValidTransferBuffer = false;
		// True ONLY for IOS_IOCTLV FSA READ where vec[1].size == 0 and cmdReadFile has size == 0
		// or count == 0 (e.g. retail app::StreamFsRead 0x033F17F0..0x033F1820 unaligned <=64B tail
		// read where coreinit_FS substitutes _tempFSSpace and IOSU FSAProcessCmd_read writes 0 bytes).
		bool zeroByteReadTransfer = false;
	};

	// Returns true iff [va, va + max(size, 1)) lies strictly inside one excluded audio RAM span
	// with zero uint32 overflow. Rejects va == 0 (NULL dest) and any tracked RAM range
	// (such as coreinit _tempFSSpace in g_coreinitStaticData).
	inline bool IsRangeStrictlyInExcludedAudioRam(uint32_t va,
	                                              uint32_t size,
	                                              const ExcludedAudioRange* spans,
	                                              size_t spanCount) noexcept
	{
		if (va == 0u || !spans || spanCount == 0u)
			return false;
		const uint64_t effectiveSize = (size > 0u) ? static_cast<uint64_t>(size) : 1ULL;
		const uint64_t end64 = static_cast<uint64_t>(va) + effectiveSize;
		if (end64 > 0x100000000ULL)
			return false;
		for (size_t i = 0u; i < spanCount; ++i)
		{
			if (spans[i].end > spans[i].begin &&
			    static_cast<uint64_t>(va) >= static_cast<uint64_t>(spans[i].begin) &&
			    end64 <= static_cast<uint64_t>(spans[i].end))
			{
				return true;
			}
		}
		return false;
	}

	// Strictly validates that an async /dev/fsa request touches ONLY excluded audio RAM:
	// FSClient_t, FSCmdBlock_t, optional ioMsgQueue (+ msgArray), and every I/O buffer
	// (including ioctlvVec[1] read destination, rejecting dest == NULL / _tempFSSpace).
	inline bool ValidateExcludedAudioFsaRequest(const FsaAudioIpcValidationParams& params,
	                                            const ExcludedAudioRange* spans,
	                                            size_t spanCount) noexcept
	{
		if (!params.hasValidTransferBuffer || params.bufferCount == 0u || params.bufferCount > params.buffers.size())
			return false;
		if (params.fsClientSize == 0u ||
		    !IsRangeStrictlyInExcludedAudioRam(params.fsClientVa, params.fsClientSize, spans, spanCount))
			return false;
		if (params.fsCmdBlockSize == 0u ||
		    !IsRangeStrictlyInExcludedAudioRam(params.fsCmdBlockVa, params.fsCmdBlockSize, spans, spanCount))
			return false;
		if (params.ioMsgQueueVa != 0u)
		{
			if (params.ioMsgQueueSize == 0u ||
			    !IsRangeStrictlyInExcludedAudioRam(params.ioMsgQueueVa, params.ioMsgQueueSize, spans, spanCount))
				return false;
			if (params.ioMsgArrayVa != 0u &&
			    !IsRangeStrictlyInExcludedAudioRam(params.ioMsgArrayVa, params.ioMsgArraySize, spans, spanCount))
				return false;
		}
		for (uint32_t i = 0u; i < params.bufferCount; ++i)
		{
			if (params.zeroByteReadTransfer && params.bufferCount == 4u && i == 2u &&
			    params.buffers[i].va != 0u && params.buffers[i].size == 0u)
			{
				continue;
			}
			if (!IsRangeStrictlyInExcludedAudioRam(params.buffers[i].va, params.buffers[i].size, spans, spanCount))
				return false;
		}
		return true;
	}

	struct IpcCallbackMsg
	{
		uint32_t message = 0;
		uint32_t data0 = 0;
		uint32_t data1 = 0;
		uint32_t data2 = 0;
	};

	struct SavedExcludedAudioIpcCallback
	{
		uint32_t coreIndex = 0;
		uint32_t message = 0;
		uint32_t data0 = 0;
		uint32_t data1 = 0;
		uint32_t data2 = 0;
	};

	inline bool IsExcludedAudioIpcCallbackMsg(const IpcCallbackMsg& m,
	                                          const ExcludedAudioRange* excludedRam,
	                                          size_t excludedRamCount) noexcept
	{
		return m.data2 == 1u && m.message != 0u &&
		       IsRangeStrictlyInExcludedAudioRam(m.data1, 1u, excludedRam, excludedRamCount);
	}

	struct ReconcileAudioQueueResult
	{
		uint32_t strippedStaleAudio = 0;
		uint32_t keptNonAudio = 0;
		uint32_t insertedLiveAudio = 0;
		uint32_t spilledToOverflow = 0;
	};

	// Exact reconciliation of a per-core IPC callback ring buffer after g_cow.Restore():
	// 1) Strips ALL excluded-audio callbacks from rewound ring buffer while preserving every
	//    non-audio entry in exact FIFO order (prevents already-delivered M1 captured in S100
	//    from resurrecting and underflowing FSClient::numCommandsInFlight 0 -> 0xFFFFFFFF).
	// 2) Re-inserts ONLY the pre-restore live excluded-audio callbacks in exact FIFO order.
	// 3) Spills any entries beyond capacity into outOverflow instead of silently dropping them.
	inline ReconcileAudioQueueResult ReconcileIpcCallbackRingBuffer(
		IpcCallbackMsg* ring,
		uint32_t capacity,
		uint32_t& firstIndex,
		uint32_t& usedCount,
		const ExcludedAudioRange* excludedRam,
		size_t excludedRamCount,
		const IpcCallbackMsg* liveAudioCallbacks,
		size_t liveAudioCount,
		std::vector<IpcCallbackMsg>& outOverflow)
	{
		ReconcileAudioQueueResult res{};
		if (!ring || capacity == 0u || usedCount > capacity)
			return res;

		std::vector<IpcCallbackMsg> keptNonAudio;
		keptNonAudio.reserve(usedCount);
		for (uint32_t i = 0u; i < usedCount; ++i)
		{
			const IpcCallbackMsg& m = ring[(firstIndex + i) % capacity];
			if (IsExcludedAudioIpcCallbackMsg(m, excludedRam, excludedRamCount))
				++res.strippedStaleAudio;
			else
				keptNonAudio.push_back(m);
		}

		res.keptNonAudio = static_cast<uint32_t>(keptNonAudio.size());
		firstIndex = 0u;
		usedCount = 0u;
		for (const auto& m : keptNonAudio)
			ring[usedCount++] = m;

		for (size_t i = 0u; i < liveAudioCount; ++i)
		{
			if (usedCount < capacity)
			{
				ring[usedCount++] = liveAudioCallbacks[i];
				++res.insertedLiveAudio;
			}
			else
			{
				outOverflow.push_back(liveAudioCallbacks[i]);
				++res.spilledToOverflow;
			}
		}
		return res;
	}

	enum class FsaResponseCallbackAction : uint8_t
	{
		RunFull = 0,
		SubmitResultOnly = 1,
		SkipAlreadyDone = 2,
	};

	inline constexpr uint32_t kFsaCmdStatusComplete = 0xD900A24u;
	inline constexpr uint32_t kFsaCmdStatusSubmitPending = 0xD900A26u;

	// Idempotent phase classifier for __FSAIoctlResponseCallback so re-delivering an
	// excluded-audio FSA callback interrupted mid-flight by a rollback never double-decrements
	// FSClient::fsCmdQueue.numCommandsInFlight (0 -> 0xFFFFFFFF) or double-posts to syncTaskMsgQueue.
	inline constexpr FsaResponseCallbackAction ResolveFsaResponseCallbackAction(uint32_t currentStatusCode) noexcept
	{
		if (currentStatusCode == kFsaCmdStatusComplete)
			return FsaResponseCallbackAction::SkipAlreadyDone;
		if (currentStatusCode == kFsaCmdStatusSubmitPending)
			return FsaResponseCallbackAction::SubmitResultOnly;
		return FsaResponseCallbackAction::RunFull;
	}

	// Sets cmd->statusCode to D900A24 immediately before trying OSSendMessage (so a consumer
	// woken by a successful send always observes D900A24 and we never mutate cmd after send),
	// while reverting cmd->statusCode back to D900A26 (SubmitResultOnly) across any scheduler
	// yield on a full result queue so a mid-yield rollback rescue retries __FSCmdSubmitResult
	// instead of hitting SkipAlreadyDone and hanging BnfaThread.
	template <typename WriteStatusFn, typename TrySendFn, typename YieldFn>
	inline void SubmitFsaResultToQueueWithRollbackSafeStatus(
		WriteStatusFn&& writeStatus,
		TrySendFn&& trySend,
		YieldFn&& yieldFn)
	{
		writeStatus(kFsaCmdStatusComplete);
		while (!trySend())
		{
			writeStatus(kFsaCmdStatusSubmitPending);
			yieldFn();
			writeStatus(kFsaCmdStatusComplete);
		}
	}

	// Host-side per-(core, slot) broker allowing verified excluded-audio sync FSA requests
	// submitted under Rollback::IsActive() to complete directly on the calling thread in 0 virtual
	// cycles without posting into tracked gIPCThreadMsgQueue or waking non-excluded gIPCThread.
	class DirectAudioCallbackBroker
	{
	public:
		void Clear()
		{
			std::lock_guard lock(m_mtx);
			for (auto& coreSlots : m_slots)
			{
				for (auto& s : coreSlots)
					s = Slot{};
			}
		}

		void Arm(uint32_t coreIndex, size_t slotIndex, IPCRequestToken token)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || slotIndex >= IPC_QUIESCE_NUM_SLOTS || !token.IsValid())
				return;
			std::lock_guard lock(m_mtx);
			Slot& s = m_slots[coreIndex][slotIndex];
			s.token = token;
			s.armed = true;
			s.completed = false;
			s.msg = IpcCallbackMsg{};
		}

		bool TryComplete(uint32_t coreIndex, size_t slotIndex, IPCRequestToken token, const IpcCallbackMsg& msg)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || slotIndex >= IPC_QUIESCE_NUM_SLOTS || !token.IsValid())
				return false;
			std::lock_guard lock(m_mtx);
			Slot& s = m_slots[coreIndex][slotIndex];
			if (!s.armed || s.token.epoch != token.epoch || s.token.reqId != token.reqId)
				return false;
			s.armed = false;
			s.completed = true;
			s.msg = msg;
			return true;
		}

		bool Consume(uint32_t coreIndex, size_t slotIndex, IPCRequestToken token, IpcCallbackMsg& outMsg)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || slotIndex >= IPC_QUIESCE_NUM_SLOTS || !token.IsValid())
				return false;
			std::lock_guard lock(m_mtx);
			Slot& s = m_slots[coreIndex][slotIndex];
			if (s.token.epoch != token.epoch || s.token.reqId != token.reqId)
				return false;
			const bool wasCompleted = s.completed;
			if (wasCompleted)
				outMsg = s.msg;
			s = Slot{};
			return wasCompleted;
		}

	private:
		struct Slot
		{
			IPCRequestToken token{};
			bool armed = false;
			bool completed = false;
			IpcCallbackMsg msg{};
		};

		std::mutex m_mtx;
		std::array<std::array<Slot, IPC_QUIESCE_NUM_SLOTS>, IPC_QUIESCE_CORE_COUNT> m_slots{};
	};

	// Host-side tracker for excluded-audio callbacks already popped by non-excluded gIPCThread[core]
	// (e.g. queued before rollback armed). If rollback rewinds gIPCThread before OSSendMessage reaches
	// the excluded audio thread's syncTaskMsgQueue, CollectUndelivered rescues the callback so
	// IPC_ReconcileExcludedAudioCallbacks re-queues it cleanly instead of deadlocking BnfaThread.
	class ActiveExcludedAudioCallbackTracker
	{
	public:
		bool HasAnyActiveFast() const noexcept
		{
			return m_activeCount.load(std::memory_order_acquire) != 0u;
		}

		void Begin(uint32_t coreIndex, const IpcCallbackMsg& msg)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT)
				return;
			std::lock_guard lock(m_mtx);
			m_active[coreIndex].push_back(Entry{ msg, false });
			m_activeCount.fetch_add(1u, std::memory_order_release);
		}

		void MarkDeliveredByCmdBody(uint32_t cmdBodyVa)
		{
			if (cmdBodyVa == 0u || !HasAnyActiveFast())
				return;
			std::lock_guard lock(m_mtx);
			for (auto& coreVec : m_active)
			{
				for (auto it = coreVec.rbegin(); it != coreVec.rend(); ++it)
				{
					if (!it->delivered && it->msg.data2 == 1u && it->msg.data1 == cmdBodyVa)
					{
						it->delivered = true;
						return;
					}
				}
			}
		}

		void End(uint32_t coreIndex, const IpcCallbackMsg& msg)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT)
				return;
			std::lock_guard lock(m_mtx);
			auto& coreVec = m_active[coreIndex];
			for (auto it = coreVec.rbegin(); it != coreVec.rend(); ++it)
			{
				if (it->msg.message == msg.message &&
				    it->msg.data0 == msg.data0 &&
				    it->msg.data1 == msg.data1 &&
				    it->msg.data2 == msg.data2)
				{
					coreVec.erase(std::next(it).base());
					const uint32_t cur = m_activeCount.load(std::memory_order_relaxed);
					if (cur > 0u)
						m_activeCount.store(cur - 1u, std::memory_order_release);
					return;
				}
			}
		}

		void CollectUndelivered(uint32_t coreIndex,
		                        const ExcludedAudioRange* ranges,
		                        size_t rangeCount,
		                        std::vector<SavedExcludedAudioIpcCallback>& out) const
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || !HasAnyActiveFast())
				return;
			std::lock_guard lock(m_mtx);
			for (const Entry& e : m_active[coreIndex])
			{
				if (e.delivered || !IsExcludedAudioIpcCallbackMsg(e.msg, ranges, rangeCount))
					continue;
				bool dup = false;
				for (const auto& existing : out)
				{
					if (existing.coreIndex == coreIndex &&
					    existing.message == e.msg.message &&
					    existing.data0 == e.msg.data0 &&
					    existing.data1 == e.msg.data1 &&
					    existing.data2 == e.msg.data2)
					{
						dup = true;
						break;
					}
				}
				if (!dup)
				{
					out.push_back(SavedExcludedAudioIpcCallback{
						coreIndex, e.msg.message, e.msg.data0, e.msg.data1, e.msg.data2
					});
				}
			}
		}

		void ClearAll()
		{
			std::lock_guard lock(m_mtx);
			for (auto& coreVec : m_active)
				coreVec.clear();
			m_activeCount.store(0u, std::memory_order_release);
		}

	private:
		struct Entry
		{
			IpcCallbackMsg msg{};
			bool delivered = false;
		};

		mutable std::mutex m_mtx;
		std::array<std::vector<Entry>, IPC_QUIESCE_CORE_COUNT> m_active{};
		std::atomic<uint32_t> m_activeCount{ 0u };
	};

	struct IPCQuiesceStats
	{
		uint64_t snapshotEpoch = 1;
		uint32_t inFlightQuiesceable = 0;
		uint32_t inFlightExcludedAudio = 0;
		uint32_t inFlightListeners = 0;
		uint32_t activeReplyDeliveries = 0;
		uint64_t droppedStaleResponses = 0;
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
			m_activeEpochExcludedAudio = 0;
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

		IPCRequestToken OnSubmit(uint32_t coreIndex, size_t slotIndex, bool isLongLivedListener, bool isExcludedAudio = false)
		{
			if (coreIndex >= IPC_QUIESCE_CORE_COUNT || slotIndex >= IPC_QUIESCE_NUM_SLOTS)
				return IPCRequestToken{};
			const bool excludedAudio = !isLongLivedListener && isExcludedAudio;
			std::lock_guard lock(m_mtx);
			SlotState& slot = m_slots[coreIndex][slotIndex];
			if (slot.activeEpoch == m_snapshotEpoch && slot.activeReqId != 0 &&
			    slot.activeIsExcludedAudio && m_activeEpochExcludedAudio > 0)
			{
				--m_activeEpochExcludedAudio;
			}
			const IPCRequestToken tok{ m_snapshotEpoch, m_nextReqId++ };
			slot.inFlight.push_back(InFlightRequest{ tok.epoch, tok.reqId, isLongLivedListener, excludedAudio });
			slot.activeEpoch = tok.epoch;
			slot.activeReqId = tok.reqId;
			slot.activeIsListener = isLongLivedListener;
			slot.activeIsExcludedAudio = excludedAudio;
			if (isLongLivedListener)
			{
				++m_inFlightListeners;
			}
			else if (excludedAudio)
			{
				++m_inFlightExcludedAudio;
				++m_activeEpochExcludedAudio;
			}
			else
			{
				++m_inFlightQuiesceable;
			}
			return tok;
		}

		// Filters incoming IOSU responses using exact per-request monotonic (epoch, reqId) tokens.
		// Out-of-order fast replies in the current epoch are delivered live even while older
		// timed-out requests from prior epochs remain in flight on the same slot.
		void PrepareReplyDeliveryWithTokens(uint32_t coreIndex,
		                                    const size_t* slotIndices,
		                                    const IPCRequestToken* tokens,
		                                    uint32_t numResponses,
		                                    uint32_t* outLiveResponseIndices,
		                                    uint32_t& outNumLive,
		                                    uint32_t& outDroppedStale)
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
					if (slot.activeIsExcludedAudio && m_activeEpochExcludedAudio > 0)
						--m_activeEpochExcludedAudio;
					slot.activeEpoch = 0;
					slot.activeReqId = 0;
					slot.activeIsListener = false;
					slot.activeIsExcludedAudio = false;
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
			else if (m_inFlightQuiesceable == 0 || m_inFlightExcludedAudio == 0 || m_activeEpochExcludedAudio == 0)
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
					if (slot.activeIsExcludedAudio && m_activeEpochExcludedAudio > 0)
						--m_activeEpochExcludedAudio;
					slot.activeEpoch = 0;
					slot.activeReqId = 0;
					slot.activeIsListener = false;
					slot.activeIsExcludedAudio = false;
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
		// restore), increments m_snapshotEpoch and demotes all remaining in-flight entries
		// so late replies can never race g_cow.Restore() or corrupt rewound guest RAM.
		// When preserveExcludedAudio is true (mid-match rollback with rollback-free audio active)
		// and ONLY verified current-epoch excluded-audio /dev/fsa reads remain in flight
		// (m_inFlightQuiesceable == 0 && m_activeEpochExcludedAudio > 0), extends the clean
		// drain wait up to audioFsTimeout (250ms default) so typical disk/OneDrive/Defender
		// spikes finish completely with inFlight == 0 BEFORE g_cow.Restore() begins.
		// If a disk read is truly stalled > audioFsTimeout, falls back cleanly to normal
		// ++m_snapshotEpoch demotion (zero FSAIoThread vs g_cow.Restore() race, and subsequent
		// rollbacks will not pay the extended wait again for already-demoted requests).
		IPCQuiesceResult QuiesceForSnapshot(std::chrono::milliseconds timeout,
		                                    bool advanceEpoch,
		                                    bool preserveExcludedAudio = false,
		                                    std::chrono::milliseconds audioFsTimeout = std::chrono::milliseconds(250))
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
				if (preserveExcludedAudio && !m_shutdown && audioFsTimeout > timeout &&
				    m_inFlightQuiesceable == 0 && m_activeEpochExcludedAudio > 0)
				{
					const auto audioDeadline = t0 + audioFsTimeout;
					m_cv.wait_until(lock, audioDeadline, [this]() {
						return m_shutdown || (m_activeEpochExcludedAudio == 0 && m_activeReplyDeliveries == 0);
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
				m_activeEpochExcludedAudio = 0;
				for (auto& coreSlots : m_slots)
				{
					for (auto& slot : coreSlots)
					{
						slot.activeEpoch = 0;
						slot.activeReqId = 0;
						slot.activeIsListener = false;
						slot.activeIsExcludedAudio = false;
					}
				}
				m_cv.notify_all();
				// Drain any already-started reply delivery touching guest RAM now that
				// all pre-restore requests are demoted to stale.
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
		};

		struct SlotState
		{
			uint64_t activeEpoch = 0;
			uint64_t activeReqId = 0;
			bool activeIsListener = false;
			bool activeIsExcludedAudio = false;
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
		uint32_t m_activeEpochExcludedAudio = 0;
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
	IPCQuiesceResult IPC_QuiesceForSnapshot(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000),
	                                        bool advanceEpoch = false,
	                                        bool preserveExcludedAudio = false,
	                                        std::chrono::milliseconds audioFsTimeout = std::chrono::milliseconds(250));
	bool IPC_BeginRamSnapshotBarrier(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000));
	void IPC_EndRamSnapshotBarrier();
	IPCQuiesceStats IPC_GetQuiesceStats();
	uint64_t IPC_GetSnapshotEpoch();
	void IPC_CollectPendingExcludedAudioCallbacks(std::span<const std::pair<uint32_t, uint32_t>> excludedRam,
	                                              std::vector<SavedExcludedAudioIpcCallback>& out);
	void IPC_ReconcileExcludedAudioCallbacks(std::span<const std::pair<uint32_t, uint32_t>> excludedRam,
	                                         const std::vector<SavedExcludedAudioIpcCallback>& saved);
	void IPC_MarkExcludedAudioCallbackDelivered(uint32_t cmdBodyVa) noexcept;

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
