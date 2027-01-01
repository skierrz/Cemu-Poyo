#pragma once

#include "Cafe/Rollback/RollbackCow.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <zstd.h>

namespace Rollback
{
	enum class ReplayKeyframeTestOomPhase : uint8_t
	{
		None = 0,
		CaptureBase = 1,
		CaptureDelta = 2,
		WorkerCompress = 3,
		Restore = 4,
	};

	// Bounded in-memory replay keyframe ring (512 MiB cap, 300f = 5s interval,
	// background ZSTD-level-1 XOR-delta compression + oldest-even thinning).
	// Every allocation path (Capture, Restore, and bare std::thread WorkerLoop) is
	// exception-safe so low-RAM OOM degrades gracefully without std::terminate / 0xe06d7363
	// or Restore() wait deadlocks.
	template <typename THleSnapshot,
	          uint64_t (*HleBytesFn)(const THleSnapshot&) noexcept,
	          size_t kTotalPagesParam = CowTracker::kTotalPages,
	          size_t kPageSizeParam = CowTracker::kPageSize>
	class ReplayKeyframeRingT
	{
	public:
		static constexpr uint64_t kMaxBytes = 512ULL * 1024ULL * 1024ULL;
		static constexpr uint64_t kBackpressureWatermarkBytes = (kMaxBytes * 3u) / 4u;
		static constexpr size_t kMaxPendingJobs = 2u;
		static constexpr int32_t kIntervalFrames = 300;
		static constexpr size_t kPageSize = kPageSizeParam;
		static constexpr size_t kTotalPages = kTotalPagesParam;
		static constexpr size_t kDeltaEntryBytes = sizeof(uint32_t) + kPageSize;

		using LogCallback = void (*)(const char* msg);

		struct Key
		{
			int32_t frame = 0;
			bool isBase = false;
			bool ready = false;
			THleSnapshot hle{};

			// Base keyframe (frame 0): sparse non-zero 4 KiB pages.
			std::vector<uint32_t> basePageIndices;
			std::vector<uint8_t> baseData;
			std::vector<int32_t> pageToSlot;

			// Delta keyframe (frame > 0): {uint32_t pageIdx, uint8_t xorBytes[4096]} entries.
			std::vector<uint8_t> rawDelta;
			std::vector<uint8_t> packedDelta;
			uint32_t rawDeltaBytes = 0u;
			uint32_t deltaPageCount = 0u;

			uint64_t ApproxBytes() const noexcept
			{
				return basePageIndices.capacity() * sizeof(uint32_t) +
				       baseData.capacity() +
				       pageToSlot.capacity() * sizeof(int32_t) +
				       rawDelta.capacity() +
				       packedDelta.capacity() +
				       (HleBytesFn ? HleBytesFn(hle) : 0ULL);
			}
		};

		explicit ReplayKeyframeRingT(LogCallback logCb = nullptr) noexcept
			: m_logCb(logCb)
		{
		}

		~ReplayKeyframeRingT() { Shutdown(); }

		void SetTestOomPhase(ReplayKeyframeTestOomPhase phase) noexcept
		{
			m_testOomPhase.store(phase, std::memory_order_release);
		}

		uint64_t GetWorkerOomCount() const noexcept
		{
			return m_workerOomCount.load(std::memory_order_acquire);
		}

		void Reset(std::vector<WritableSpan> spans, std::function<void(int32_t)> onEvict = {})
		{
			Shutdown();
			std::lock_guard lk(m_mtx);
			m_quit = false;
			m_spans = std::move(spans);
			m_onEvict = std::move(onEvict);
			m_keys.clear();
			m_base.reset();
			m_jobs.clear();
		}

		void Clear()
		{
			std::lock_guard lk(m_mtx);
			m_keys.clear();
			m_base.reset();
			m_jobs.clear();
		}

		void Shutdown()
		{
			{
				std::lock_guard lk(m_mtx);
				m_quit = true;
				m_jobs.clear();
			}
			m_cv.notify_all();
			m_doneCv.notify_all();
			if (m_worker.joinable())
				m_worker.join();
			std::lock_guard lk(m_mtx);
			m_keys.clear();
			m_base.reset();
			m_spans.clear();
			m_onEvict = {};
		}

		bool Has(int32_t frame) const
		{
			std::lock_guard lk(m_mtx);
			return m_keys.count(frame) != 0;
		}

		size_t Count() const
		{
			std::lock_guard lk(m_mtx);
			return m_keys.size();
		}

		uint64_t Bytes() const
		{
			std::lock_guard lk(m_mtx);
			return ComputeBytesLocked();
		}

		int32_t NearestAtOrBefore(int32_t frame) const
		{
			std::lock_guard lk(m_mtx);
			if (m_keys.empty())
				return 0;
			auto it = m_keys.upper_bound(frame);
			if (it == m_keys.begin())
				return m_keys.begin()->first;
			--it;
			return it->first;
		}

		bool IsOverBackpressureBudget() const
		{
			std::lock_guard lk(m_mtx);
			return m_jobs.size() >= kMaxPendingJobs ||
			       (!m_jobs.empty() && ComputeBytesLocked() >= kBackpressureWatermarkBytes);
		}

		bool Capture(int32_t frame, uint8_t* memBase, THleSnapshot&& hle) noexcept
		{
			return CaptureWithRamGuard(frame, memBase, std::move(hle),
				[](THleSnapshot&, const std::function<void()>& scanRam) { scanRam(); });
		}

		// Captures a keyframe while running `ramGuard(key->hle, scanRam)` strictly around the
		// guest-RAM scan (AFTER any backpressure wait on m_doneCv and BEFORE TrimLocked / worker
		// drain / synchronous ZSTD compression). Callers can capture FSA state outside any IPC
		// barrier, then arm IPC_ScopedRamSnapshotBarrier around non-FSA HLE + guest RAM scan
		// without risking AB-BA deadlock against IOSU-FSA or holding the barrier during ZSTD.
		template <typename RamGuardFn>
		bool CaptureWithRamGuard(int32_t frame, uint8_t* memBase, THleSnapshot&& hle, RamGuardFn&& ramGuard) noexcept
		{
			if (!memBase)
				return false;
			try
			{
				std::vector<WritableSpan> spansCopy;
				std::shared_ptr<Key> baseCopy;
				{
					std::unique_lock lk(m_mtx);
					if (m_spans.empty() || m_keys.count(frame))
						return false;
					if (m_base && (m_jobs.size() >= kMaxPendingJobs ||
					               (!m_jobs.empty() && ComputeBytesLocked() >= kBackpressureWatermarkBytes)))
					{
						m_doneCv.wait(lk, [this] {
							return m_quit ||
							       (m_jobs.size() < kMaxPendingJobs &&
							        (m_jobs.empty() || ComputeBytesLocked() < kBackpressureWatermarkBytes));
						});
						if (m_quit || m_spans.empty() || m_keys.count(frame))
							return false;
					}
					spansCopy = m_spans;
					baseCopy = m_base;
				}

				auto key = std::make_shared<Key>();
				key->frame = frame;
				key->hle = std::move(hle);

				if (!baseCopy)
				{
					auto scanBaseRam = [&]() {
						if (m_testOomPhase.load(std::memory_order_acquire) == ReplayKeyframeTestOomPhase::CaptureBase)
							throw std::bad_alloc();
						key->isBase = true;
						key->pageToSlot.assign(kTotalPages, -1);
						for (const auto& sp : spansCopy)
						{
							const uint32_t firstPg = sp.base >> 12;
							const uint32_t count = sp.size >> 12;
							for (uint32_t k = 0; k < count; ++k)
							{
								const uint32_t pg = firstPg + k;
								if (pg >= kTotalPages)
									continue;
								const uint8_t* p = memBase + (static_cast<size_t>(pg) << 12);
								if (IsPageZero(p))
									continue;
								const int32_t slot = static_cast<int32_t>(key->basePageIndices.size());
								key->pageToSlot[pg] = slot;
								key->basePageIndices.push_back(pg);
								const size_t prevSz = key->baseData.size();
								key->baseData.resize(prevSz + kPageSize);
								std::memcpy(key->baseData.data() + prevSz, p, kPageSize);
							}
						}
					};
					ramGuard(key->hle, scanBaseRam);
					key->ready = true;
					std::lock_guard lk(m_mtx);
					if (m_quit)
						return false;
					m_base = key;
					m_keys[frame] = key;
					return true;
				}

				// Delta keyframe against Frame 0 base image.
				auto scanDeltaRam = [&]() {
					if (m_testOomPhase.load(std::memory_order_acquire) == ReplayKeyframeTestOomPhase::CaptureDelta)
						throw std::bad_alloc();
					key->isBase = false;
					std::array<uint8_t, kPageSize> xorBuf{};
					for (const auto& sp : spansCopy)
					{
						const uint32_t firstPg = sp.base >> 12;
						const uint32_t count = sp.size >> 12;
						for (uint32_t k = 0; k < count; ++k)
						{
							const uint32_t pg = firstPg + k;
							if (pg >= kTotalPages)
								continue;
							const uint8_t* live = memBase + (static_cast<size_t>(pg) << 12);
							const int32_t baseSlot = baseCopy->pageToSlot[pg];
							if (baseSlot >= 0)
							{
								const uint8_t* bp = baseCopy->baseData.data() + static_cast<size_t>(baseSlot) * kPageSize;
								if (std::memcmp(live, bp, kPageSize) == 0)
									continue;
								XorPage64(xorBuf.data(), live, bp);
							}
							else
							{
								if (IsPageZero(live))
									continue;
								std::memcpy(xorBuf.data(), live, kPageSize);
							}
							const size_t off = key->rawDelta.size();
							key->rawDelta.resize(off + kDeltaEntryBytes);
							std::memcpy(key->rawDelta.data() + off, &pg, sizeof(uint32_t));
							std::memcpy(key->rawDelta.data() + off + sizeof(uint32_t), xorBuf.data(), kPageSize);
							++key->deltaPageCount;
						}
					}
				};
				ramGuard(key->hle, scanDeltaRam);
				key->rawDeltaBytes = static_cast<uint32_t>(key->rawDelta.size());

				// If adding uncompressed rawDelta would exceed the hard 512 MiB budget,
				// drain pending worker jobs, trim ready keyframes, and compress synchronously if needed.
				bool needSyncCompress = false;
				std::vector<int32_t> preEvicted;
				{
					std::unique_lock lk(m_mtx);
					if (m_quit || m_base != baseCopy)
						return false;
					if (!key->rawDelta.empty() && (ComputeBytesLocked() + key->ApproxBytes()) > kMaxBytes)
					{
						TrimLocked(preEvicted);
						if (!m_jobs.empty() && (ComputeBytesLocked() + key->ApproxBytes()) > kMaxBytes)
						{
							m_doneCv.wait(lk, [this] { return m_quit || m_jobs.empty(); });
							if (m_quit || m_base != baseCopy)
								return false;
							TrimLocked(preEvicted);
						}
						if ((ComputeBytesLocked() + key->ApproxBytes()) > kMaxBytes)
							needSyncCompress = true;
					}
				}
				NotifyEvicted(preEvicted);

				if (needSyncCompress && !key->rawDelta.empty())
				{
					const size_t bound = ZSTD_compressBound(key->rawDelta.size());
					std::vector<uint8_t> tmp(bound);
					const size_t zsz = ZSTD_compress(tmp.data(), tmp.size(), key->rawDelta.data(), key->rawDelta.size(), 1);
					if (!ZSTD_isError(zsz) && zsz < key->rawDelta.size())
					{
						std::vector<uint8_t> exact(tmp.begin(), tmp.begin() + static_cast<ptrdiff_t>(zsz));
						std::vector<uint8_t>().swap(tmp);
						key->packedDelta = std::move(exact);
						std::vector<uint8_t>().swap(key->rawDelta);
					}
					key->ready = true;
				}

				std::vector<int32_t> evicted;
				bool stored = false;
				{
					std::lock_guard lk(m_mtx);
					if (m_quit || m_base != baseCopy)
						return false;
					if (ComputeBytesLocked() + key->ApproxBytes() > kMaxBytes)
						TrimLocked(evicted);
					if (!key->ready || (ComputeBytesLocked() + key->ApproxBytes() <= kMaxBytes))
					{
						m_keys[frame] = key;
						if (key->ready || key->rawDelta.empty())
						{
							key->ready = true;
						}
						else
						{
							m_jobs.push_back(key);
							if (!m_worker.joinable())
							{
								try
								{
									m_worker = std::thread([this] { WorkerLoop(); });
								}
								catch (const std::exception& e)
								{
									m_jobs.pop_back();
									m_keys.erase(frame);
									LogError("Keyframe worker spawn failed", e.what());
									return false;
								}
							}
							m_cv.notify_one();
						}
						TrimLocked(evicted);
						stored = true;
					}
				}
				NotifyEvicted(evicted);
				return stored;
			}
			catch (const std::exception& e)
			{
				LogError("Keyframe capture failed cleanly", e.what());
				return false;
			}
			catch (...)
			{
				LogError("Keyframe capture failed cleanly", "unknown exception");
				return false;
			}
		}

		bool Restore(int32_t frame, uint8_t* memBase, THleSnapshot& outHle) noexcept
		{
			if (!memBase)
				return false;
			try
			{
				std::shared_ptr<Key> key;
				std::shared_ptr<Key> base;
				std::vector<WritableSpan> spansCopy;
				{
					std::unique_lock lk(m_mtx);
					auto it = m_keys.find(frame);
					if (it == m_keys.end() || !m_base)
						return false;
					key = it->second;
					base = m_base;
					spansCopy = m_spans;
					m_doneCv.wait(lk, [&] { return m_quit || key->ready || m_keys.count(frame) == 0; });
					if (m_quit || !key->ready || m_keys.count(frame) == 0)
						return false;
				}

				if (m_testOomPhase.load(std::memory_order_acquire) == ReplayKeyframeTestOomPhase::Restore)
					throw std::bad_alloc();

				// Decode sparse delta map if non-base keyframe.
				std::vector<uint8_t> deltaRaw;
				const uint8_t* deltaPtr = nullptr;
				size_t deltaBytes = 0;
				if (!key->isBase && key->rawDeltaBytes > 0u)
				{
					if (!key->packedDelta.empty())
					{
						deltaRaw.resize(key->rawDeltaBytes);
						const size_t dec = ZSTD_decompress(
							deltaRaw.data(), deltaRaw.size(),
							key->packedDelta.data(), key->packedDelta.size());
						if (ZSTD_isError(dec) || dec != deltaRaw.size())
						{
							LogError("Keyframe ZSTD decompress failed", "corrupt delta payload");
							return false;
						}
						deltaPtr = deltaRaw.data();
						deltaBytes = deltaRaw.size();
					}
					else if (!key->rawDelta.empty())
					{
						deltaPtr = key->rawDelta.data();
						deltaBytes = key->rawDelta.size();
					}
				}

				std::unordered_map<uint32_t, const uint8_t*> deltaMap;
				if (deltaPtr && deltaBytes >= kDeltaEntryBytes)
				{
					const size_t n = deltaBytes / kDeltaEntryBytes;
					deltaMap.reserve(n * 2u);
					for (size_t i = 0; i < n; ++i)
					{
						const uint8_t* ent = deltaPtr + i * kDeltaEntryBytes;
						uint32_t pg = 0u;
						std::memcpy(&pg, ent, sizeof(uint32_t));
						deltaMap[pg] = ent + sizeof(uint32_t);
					}
				}

				std::array<uint8_t, kPageSize> recon{};
				for (const auto& sp : spansCopy)
				{
					const uint32_t firstPg = sp.base >> 12;
					const uint32_t count = sp.size >> 12;
					for (uint32_t k = 0; k < count; ++k)
					{
						const uint32_t pg = firstPg + k;
						if (pg >= kTotalPages)
							continue;
						uint8_t* live = memBase + (static_cast<size_t>(pg) << 12);
						const int32_t baseSlot = base->pageToSlot[pg];
						const auto dit = deltaMap.find(pg);
						if (dit != deltaMap.end())
						{
							if (baseSlot >= 0)
							{
								const uint8_t* bp = base->baseData.data() + static_cast<size_t>(baseSlot) * kPageSize;
								XorPage64(recon.data(), bp, dit->second);
								if (std::memcmp(live, recon.data(), kPageSize) != 0)
									std::memcpy(live, recon.data(), kPageSize);
							}
							else
							{
								if (std::memcmp(live, dit->second, kPageSize) != 0)
									std::memcpy(live, dit->second, kPageSize);
							}
						}
						else if (baseSlot >= 0)
						{
							const uint8_t* bp = base->baseData.data() + static_cast<size_t>(baseSlot) * kPageSize;
							if (std::memcmp(live, bp, kPageSize) != 0)
								std::memcpy(live, bp, kPageSize);
						}
						else
						{
							if (!IsPageZero(live))
								std::memset(live, 0, kPageSize);
						}
					}
				}

				outHle = key->hle;
				return true;
			}
			catch (const std::exception& e)
			{
				LogError("Keyframe restore failed cleanly", e.what());
				return false;
			}
			catch (...)
			{
				LogError("Keyframe restore failed cleanly", "unknown exception");
				return false;
			}
		}

	private:
		void LogError(const char* prefix, const char* detail) const noexcept
		{
			if (!m_logCb)
				return;
			try
			{
				std::string msg = std::string("[Smash4Replay] ") + prefix + ": " + (detail ? detail : "");
				m_logCb(msg.c_str());
			}
			catch (...)
			{
			}
		}

		static bool IsPageZero(const uint8_t* p) noexcept
		{
			const uint64_t* q = reinterpret_cast<const uint64_t*>(p);
			uint64_t acc = 0u;
			for (size_t i = 0; i < kPageSize / sizeof(uint64_t); ++i)
				acc |= q[i];
			return acc == 0u;
		}

		static void XorPage64(uint8_t* dst, const uint8_t* a, const uint8_t* b) noexcept
		{
			uint64_t* dq = reinterpret_cast<uint64_t*>(dst);
			const uint64_t* aq = reinterpret_cast<const uint64_t*>(a);
			const uint64_t* bq = reinterpret_cast<const uint64_t*>(b);
			for (size_t i = 0; i < kPageSize / sizeof(uint64_t); ++i)
				dq[i] = aq[i] ^ bq[i];
		}

		uint64_t ComputeBytesLocked() const noexcept
		{
			uint64_t n = 0u;
			for (const auto& [f, k] : m_keys)
				n += k->ApproxBytes();
			return n;
		}

		void TrimLocked(std::vector<int32_t>& evictedOut)
		{
			while (ComputeBytesLocked() > kMaxBytes && m_keys.size() > 1u)
			{
				std::vector<int32_t> readyNonBase;
				readyNonBase.reserve(m_keys.size());
				for (const auto& [f, k] : m_keys)
				{
					if (k != m_base && k->ready)
						readyNonBase.push_back(f);
				}
				if (readyNonBase.empty())
					return;
				if (readyNonBase.size() == 1u)
				{
					const int32_t dropFrame = readyNonBase[0];
					m_keys.erase(dropFrame);
					evictedOut.push_back(dropFrame);
					continue;
				}
				// Oldest-even thinning (mirrors BrawlOnline ReplayKeyframes::Trim).
				const size_t half = std::max<size_t>(readyNonBase.size() / 2u, 1u);
				for (size_t i = 0; i < half; i += 2u)
				{
					const int32_t dropFrame = readyNonBase[i];
					m_keys.erase(dropFrame);
					evictedOut.push_back(dropFrame);
				}
			}
		}

		void NotifyEvicted(const std::vector<int32_t>& evicted) noexcept
		{
			std::function<void(int32_t)> cb;
			{
				std::lock_guard lk(m_mtx);
				cb = m_onEvict;
			}
			if (cb)
			{
				for (int32_t f : evicted)
				{
					try
					{
						cb(f);
					}
					catch (...)
					{
					}
				}
			}
		}

		void WorkerLoop() noexcept
		{
			while (true)
			{
				std::shared_ptr<Key> job;
				{
					std::unique_lock lk(m_mtx);
					m_cv.wait(lk, [this] { return m_quit || !m_jobs.empty(); });
					if (m_quit)
						return;
					job = m_jobs.front();
					m_jobs.pop_front();
				}

				std::vector<int32_t> evicted;
				auto evictFailedJob = [&]() noexcept {
					std::function<void(int32_t)> cb;
					int32_t failedFrame = -1;
					{
						std::lock_guard lk(m_mtx);
						std::vector<uint8_t>().swap(job->rawDelta);
						std::vector<uint8_t>().swap(job->packedDelta);
						if (job != m_base)
						{
							auto it = m_keys.find(job->frame);
							if (it != m_keys.end() && it->second == job)
							{
								failedFrame = job->frame;
								cb = m_onEvict;
							}
						}
					}
					// Invoke eviction callback BEFORE erasing/notifying waiters so Restore() callers
					// observe a deterministic happens-before ordering after m_doneCv wakes them.
					if (failedFrame >= 0 && cb)
					{
						try
						{
							cb(failedFrame);
						}
						catch (...)
						{
						}
					}
					{
						std::lock_guard lk(m_mtx);
						if (failedFrame >= 0)
						{
							auto it = m_keys.find(failedFrame);
							if (it != m_keys.end() && it->second == job)
								m_keys.erase(it);
						}
						job->ready = true;
						m_doneCv.notify_all();
					}
				};
				try
				{
					if (m_testOomPhase.load(std::memory_order_acquire) == ReplayKeyframeTestOomPhase::WorkerCompress)
						throw std::bad_alloc();

					const size_t bound = ZSTD_compressBound(job->rawDelta.size());
					std::vector<uint8_t> tmp(bound);
					const size_t zsz = ZSTD_compress(tmp.data(), tmp.size(), job->rawDelta.data(), job->rawDelta.size(), 1);
					{
						std::lock_guard lk(m_mtx);
						if (!ZSTD_isError(zsz) && zsz < job->rawDelta.size())
						{
							std::vector<uint8_t> exact(tmp.begin(), tmp.begin() + static_cast<ptrdiff_t>(zsz));
							std::vector<uint8_t>().swap(tmp);
							job->packedDelta = std::move(exact);
							std::vector<uint8_t>().swap(job->rawDelta);
						}
						job->ready = true;
						m_doneCv.notify_all();
						TrimLocked(evicted);
					}
				}
				catch (const std::exception& e)
				{
					m_workerOomCount.fetch_add(1u, std::memory_order_release);
					LogError("Keyframe worker compress failed cleanly (evicting keyframe)", e.what());
					evictFailedJob();
				}
				catch (...)
				{
					m_workerOomCount.fetch_add(1u, std::memory_order_release);
					LogError("Keyframe worker compress failed cleanly (evicting keyframe)", "unknown exception");
					evictFailedJob();
				}
				NotifyEvicted(evicted);
			}
		}

		LogCallback m_logCb = nullptr;
		std::atomic<ReplayKeyframeTestOomPhase> m_testOomPhase{ ReplayKeyframeTestOomPhase::None };
		std::atomic<uint64_t> m_workerOomCount{ 0u };
		mutable std::mutex m_mtx;
		std::condition_variable m_cv;
		std::condition_variable m_doneCv;
		std::thread m_worker;
		bool m_quit = false;
		std::vector<WritableSpan> m_spans;
		std::function<void(int32_t)> m_onEvict;
		std::shared_ptr<Key> m_base;
		std::map<int32_t, std::shared_ptr<Key>> m_keys;
		std::deque<std::shared_ptr<Key>> m_jobs;
	};
} // namespace Rollback
