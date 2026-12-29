#pragma once

// Subframe input historical lookup, PadMonotonic guard, and 1000 Hz mapped-controller sampler
// (BrawlOnline parity for W1.3 + W1.4).
//
// Standalone-safe: depends only on GCPadStatus.h and HighResPacingTimer.h so both CemuCafe
// and standalone headless CTests compile identically.

#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
#include "input/api/GameCube/GCPadStatus.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace Rollback
{
	// Scheduled due-time read thresholds (matching BrawlOnline GameplayRollback.cpp).
	inline constexpr std::chrono::nanoseconds kHostPadLateThreshold = std::chrono::milliseconds(1);
	inline constexpr std::chrono::nanoseconds kHostPadFarLateBound = std::chrono::milliseconds(100);

	// 1000 Hz mapped controller history & lock-fairness cadence (matching BrawlOnline InputSuggest.cpp).
	inline constexpr size_t kMappedHistoryCapacity = 512u;
	inline constexpr std::chrono::nanoseconds kMappedHistoryMaxGap = std::chrono::milliseconds(16);
	inline constexpr uint32_t kMappedSamplerIdlePerBusy = 3u;
	inline constexpr uint64_t kMappedSamplerDefaultPeriodUs = 1000ull;
	inline constexpr uint64_t kMappedSamplerIdleBackoffUs = 50'000ull;

	// BrawlOnline-parity MappedHistory<512>: stores timestamped controller states from the
	// 1000 Hz mapped sampler and serves bracketed At(due) lookups when consecutive samples
	// span `due` with gap <= MAX_GAP (16 ms).
	template <typename T, size_t N = kMappedHistoryCapacity>
	class MappedHistory
	{
	public:
		static constexpr size_t kCapacity = N;
		using Clock = GameCube::Clock;

		void Push(Clock::time_point at, const T& value) noexcept
		{
			m_entries[m_next] = { at, value };
			m_next = (m_next + 1u) % N;
			m_size = std::min(m_size + 1u, N);
		}

		void Clear() noexcept
		{
			m_size = 0u;
			m_next = 0u;
		}

		bool Empty() const noexcept { return m_size == 0u; }
		size_t Size() const noexcept { return m_size; }

		// Returns the newest entry with `entry.at <= t` strictly when a subsequent sample `later`
		// proves continuous sampling across `t` (`later->at - entry.at <= maxGap`).
		// Returns std::nullopt if `t` is newer than the newest sample or falls in a > maxGap pause.
		std::optional<T> At(Clock::time_point t,
		                    Clock::duration maxGap = std::chrono::duration_cast<Clock::duration>(kMappedHistoryMaxGap)) const noexcept
		{
			const Entry* later = nullptr;
			for (size_t i = 0u; i < m_size; ++i)
			{
				const Entry& e = m_entries[(m_next + N - 1u - i) % N];
				if (e.at <= t)
				{
					if (later == nullptr || (later->at - e.at) > maxGap)
						return std::nullopt;
					return e.value;
				}
				later = &e;
			}
			return std::nullopt;
		}

	private:
		struct Entry
		{
			Clock::time_point at{};
			T value{};
		};

		std::array<Entry, N> m_entries{};
		size_t m_next = 0u;
		size_t m_size = 0u;
	};

	template <typename T>
	struct MonotonicPadReadResult
	{
		T status{};
		GameCube::Clock::time_point dataAt{};
		bool fromHistory = false;
		bool clampedMonotonic = false;
	};

	// Pure scheduled-read selector + BrawlOnline PadMonotonic invariant tracker.
	//
	// When a scheduled read runs late by (kHostPadLateThreshold, kHostPadFarLateBound],
	// queries `readAt(due)` so short taps that released before `now` are preserved instead
	// of eaten after rollback bursts (BrawlOnline bug #399). Guarantees `dataAt` never
	// regresses backward past an already-consumed sample on the same channel.
	template <typename T, size_t kNumChannels>
	class PadMonotonicTracker
	{
	public:
		using Clock = GameCube::Clock;

		void Reset() noexcept
		{
			for (auto& ch : m_newest)
				ch = ChannelNewest{};
		}

		void ResetChannel(size_t chan) noexcept
		{
			if (chan < kNumChannels)
				m_newest[chan] = ChannelNewest{};
		}

		static bool ShouldQueryHistoricalAt(Clock::time_point due, Clock::time_point now) noexcept
		{
			if (due.time_since_epoch().count() <= 0)
				return false;
			if (now <= due)
				return false;
			const auto behind = now - due;
			return behind > kHostPadLateThreshold && behind <= kHostPadFarLateBound;
		}

		template <typename ReadAtFn, typename ReadNowFn>
		std::optional<MonotonicPadReadResult<T>> ResolveScheduledRead(
			size_t chan,
			Clock::time_point due,
			Clock::time_point now,
			bool monotonicEnabled,
			ReadAtFn&& readAt,
			ReadNowFn&& readNow) noexcept
		{
			if (chan >= kNumChannels)
				return std::nullopt;

			MonotonicPadReadResult<T> res{};
			bool haveCandidate = false;

			if (ShouldQueryHistoricalAt(due, now))
			{
				if (std::optional<T> hist = readAt(due); hist.has_value())
				{
					res.status = *hist;
					res.dataAt = due;
					res.fromHistory = true;
					haveCandidate = true;
				}
			}

			if (!haveCandidate)
			{
				if (std::optional<T> live = readNow(); live.has_value())
				{
					res.status = *live;
					res.dataAt = now;
					res.fromHistory = false;
					haveCandidate = true;
				}
			}

			if (!haveCandidate)
				return std::nullopt;

			ChannelNewest& prev = m_newest[chan];
			if (monotonicEnabled && prev.valid && res.dataAt < prev.dataAt)
			{
				res.status = prev.status;
				res.dataAt = prev.dataAt;
				res.clampedMonotonic = true;
			}
			else
			{
				prev.valid = true;
				prev.status = res.status;
				prev.dataAt = res.dataAt;
			}
			return res;
		}

		// Applies the BrawlOnline PadMonotonic invariant to an already-resolved candidate
		// `(inOutStatus, inOutDataAt)` without holding any lock across device reads.
		// Returns true if clamped to the previous newer sample.
		bool ApplyMonotonicClamp(size_t chan,
		                         T& inOutStatus,
		                         Clock::time_point& inOutDataAt,
		                         bool monotonicEnabled = true) noexcept
		{
			if (chan >= kNumChannels)
				return false;
			ChannelNewest& prev = m_newest[chan];
			if (monotonicEnabled && prev.valid && inOutDataAt < prev.dataAt)
			{
				inOutStatus = prev.status;
				inOutDataAt = prev.dataAt;
				return true;
			}
			prev.valid = true;
			prev.status = inOutStatus;
			prev.dataAt = inOutDataAt;
			return false;
		}

	private:
		struct ChannelNewest
		{
			bool valid = false;
			T status{};
			Clock::time_point dataAt{};
		};

		std::array<ChannelNewest, kNumChannels> m_newest{};
	};

	// Deterministic cadence scheduler matching BrawlOnline's 1000 Hz SamplerLoop grid +
	// SAMPLE_IDLE_PER_BUSY = 3 lock-fairness budget (at most 25% wall time holding device locks).
	struct MappedSamplerCadenceState
	{
		uint64_t nextDueUs = 0ull;
		uint64_t earliestUs = 0ull;
		uint64_t periodUs = kMappedSamplerDefaultPeriodUs;
		uint32_t idlePerBusy = kMappedSamplerIdlePerBusy;
		uint64_t idleEnforcedCount = 0ull;
		uint64_t missedPeriodsSkipped = 0ull;

		void Reset(uint64_t nowUs,
		           uint64_t samplePeriodUs = kMappedSamplerDefaultPeriodUs,
		           uint32_t sampleIdlePerBusy = kMappedSamplerIdlePerBusy) noexcept
		{
			periodUs = (samplePeriodUs > 0ull) ? samplePeriodUs : kMappedSamplerDefaultPeriodUs;
			idlePerBusy = sampleIdlePerBusy;
			nextDueUs = nowUs;
			earliestUs = nowUs;
			idleEnforcedCount = 0ull;
			missedPeriodsSkipped = 0ull;
		}

		// Advances grid by one period and returns the target steady_clock us to wait until.
		uint64_t ComputeNextWakeUs() noexcept
		{
			nextDueUs += periodUs;
			if (earliestUs > nextDueUs)
			{
				++idleEnforcedCount;
				return earliestUs;
			}
			return nextDueUs;
		}

		// After waking at `startUs`, skips any periods already passed (no burst catch-up).
		void OnSampleStart(uint64_t startUs) noexcept
		{
			if (startUs > nextDueUs && (startUs - nextDueUs) >= periodUs)
			{
				const uint64_t skipped = (startUs - nextDueUs) / periodUs;
				nextDueUs += skipped * periodUs;
				missedPeriodsSkipped += skipped;
			}
		}

		// After finishing a sample [startUs, endUs], sets earliestUs = endUs + idlePerBusy * busyUs.
		void OnSampleComplete(uint64_t startUs, uint64_t endUs) noexcept
		{
			const uint64_t busyUs = (endUs >= startUs) ? (endUs - startUs) : 0ull;
			earliestUs = endUs + static_cast<uint64_t>(idlePerBusy) * busyUs;
		}

		// When mapped sampling is currently inactive (e.g. physical WUP-028 active), back off
		// cleanly without spinning or advancing stale grid ticks.
		void OnInactiveBackoff(uint64_t startUs, uint64_t backoffUs = kMappedSamplerIdleBackoffUs) noexcept
		{
			nextDueUs = startUs + backoffUs;
			earliestUs = nextDueUs;
		}
	};

	struct MappedSamplerStats
	{
		uint64_t samples = 0ull;
		uint64_t reportsForwarded = 0ull;
		uint64_t idleBackoffs = 0ull;
		uint64_t idleEnforcedCount = 0ull;
		uint64_t missedPeriodsSkipped = 0ull;
		uint64_t lastBusyUs = 0ull;
		uint64_t maxBusyUs = 0ull;
	};

	// Dedicated 1000 Hz mapped-controller sampler thread (active strictly during online matches).
	// Populates MappedHistory<SampleT, 512> for late-frame MappedAt(due) catch-up AND pushes
	// event-driven reports into the active rollback transport for full-frame kEarlyInput parity.
	template <typename SampleT>
	class MappedInputSamplerT
	{
	public:
		using Clock = GameCube::Clock;
		using SampleFn = std::function<bool(SampleT& out)>;
		using ReportFn = std::function<bool(const SampleT& sample, Clock::time_point at)>;

		MappedInputSamplerT() = default;
		~MappedInputSamplerT()
		{
			Stop();
		}

		MappedInputSamplerT(const MappedInputSamplerT&) = delete;
		MappedInputSamplerT& operator=(const MappedInputSamplerT&) = delete;

		bool Start(SampleFn sampleFn,
		           ReportFn reportFn,
		           uint64_t periodUs = kMappedSamplerDefaultPeriodUs,
		           uint32_t idlePerBusy = kMappedSamplerIdlePerBusy,
		           uint64_t idleBackoffUs = kMappedSamplerIdleBackoffUs,
		           PacingTimerMode timerMode = PacingTimerMode::Auto)
		{
			Stop();
			if (!sampleFn)
				return false;

			m_sampleFn = std::move(sampleFn);
			m_reportFn = std::move(reportFn);
			m_periodUs = (periodUs > 0ull) ? periodUs : kMappedSamplerDefaultPeriodUs;
			m_idlePerBusy = idlePerBusy;
			m_idleBackoffUs = (idleBackoffUs > 0ull) ? idleBackoffUs : kMappedSamplerIdleBackoffUs;
			m_timer.Reconfigure(timerMode);
			m_timer.ResetCancel();
			{
				std::lock_guard lk(m_histMtx);
				m_history.Clear();
			}
			{
				std::lock_guard lk(m_statsMtx);
				m_stats = MappedSamplerStats{};
			}
			m_stopRequested.store(false, std::memory_order_release);
			m_running.store(true, std::memory_order_release);
			m_thread = std::thread([this]() { ThreadMain(); });
			return true;
		}

		void Stop() noexcept
		{
			m_stopRequested.store(true, std::memory_order_release);
			m_running.store(false, std::memory_order_release);
			m_timer.Cancel();
			if (m_thread.joinable())
				m_thread.join();
			{
				std::lock_guard lk(m_histMtx);
				m_history.Clear();
			}
			m_sampleFn = nullptr;
			m_reportFn = nullptr;
		}

		bool IsRunning() const noexcept
		{
			return m_running.load(std::memory_order_acquire);
		}

		void ClearHistory() noexcept
		{
			std::lock_guard lk(m_histMtx);
			m_history.Clear();
		}

		std::optional<SampleT> MappedAt(Clock::time_point due,
		                                Clock::duration maxGap = std::chrono::duration_cast<Clock::duration>(kMappedHistoryMaxGap)) const noexcept
		{
			std::lock_guard lk(m_histMtx);
			return m_history.At(due, maxGap);
		}

		size_t HistorySize() const noexcept
		{
			std::lock_guard lk(m_histMtx);
			return m_history.Size();
		}

		MappedSamplerStats Stats() const noexcept
		{
			std::lock_guard lk(m_statsMtx);
			return m_stats;
		}

	private:
		void ThreadMain()
		{
			MappedSamplerCadenceState cadence{};
			cadence.Reset(HighResPacingTimer::SteadyNowUs(), m_periodUs, m_idlePerBusy);

			while (!m_stopRequested.load(std::memory_order_acquire))
			{
				const uint64_t wakeUs = cadence.ComputeNextWakeUs();
				// Zero spin on background sampler thread (BrawlOnline SamplerSleep contract).
				if (!m_timer.WaitUntilSteadyUs(wakeUs, /*spinTailUs=*/0ull, &m_stopRequested))
					break;
				if (m_stopRequested.load(std::memory_order_acquire))
					break;

				const uint64_t startUs = HighResPacingTimer::SteadyNowUs();
				cadence.OnSampleStart(startUs);

				SampleT sample{};
				const bool gotSample = m_sampleFn ? m_sampleFn(sample) : false;
				if (!gotSample)
				{
					{
						std::lock_guard lk(m_histMtx);
						m_history.Clear();
					}
					{
						std::lock_guard lk(m_statsMtx);
						++m_stats.idleBackoffs;
						m_stats.idleEnforcedCount = cadence.idleEnforcedCount;
						m_stats.missedPeriodsSkipped = cadence.missedPeriodsSkipped;
					}
					cadence.OnInactiveBackoff(startUs, m_idleBackoffUs);
					// Wait the idle backoff period cleanly via WaitUntilSteadyUs (instantly cancelable on Stop).
					if (!m_timer.WaitUntilSteadyUs(cadence.nextDueUs, /*spinTailUs=*/0ull, &m_stopRequested))
						break;
					cadence.Reset(HighResPacingTimer::SteadyNowUs(), m_periodUs, m_idlePerBusy);
					continue;
				}

				const auto nowTp = Clock::now();
				const uint64_t endUs = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::microseconds>(
						nowTp.time_since_epoch())
						.count());
				const uint64_t busyUs = (endUs >= startUs) ? (endUs - startUs) : 0ull;

				{
					std::lock_guard lk(m_histMtx);
					m_history.Push(nowTp, sample);
				}

				bool forwarded = false;
				if (m_reportFn && !m_stopRequested.load(std::memory_order_acquire))
					forwarded = m_reportFn(sample, nowTp);

				cadence.OnSampleComplete(startUs, endUs);

				{
					std::lock_guard lk(m_statsMtx);
					++m_stats.samples;
					if (forwarded)
						++m_stats.reportsForwarded;
					m_stats.lastBusyUs = busyUs;
					if (busyUs > m_stats.maxBusyUs)
						m_stats.maxBusyUs = busyUs;
					m_stats.idleEnforcedCount = cadence.idleEnforcedCount;
					m_stats.missedPeriodsSkipped = cadence.missedPeriodsSkipped;
				}
			}
		}

		SampleFn m_sampleFn;
		ReportFn m_reportFn;
		uint64_t m_periodUs = kMappedSamplerDefaultPeriodUs;
		uint32_t m_idlePerBusy = kMappedSamplerIdlePerBusy;
		uint64_t m_idleBackoffUs = kMappedSamplerIdleBackoffUs;
		HighResPacingTimer m_timer{};
		std::atomic<bool> m_stopRequested{ true };
		std::atomic<bool> m_running{ false };
		std::thread m_thread;
		mutable std::mutex m_histMtx;
		MappedHistory<SampleT, kMappedHistoryCapacity> m_history{};
		mutable std::mutex m_statsMtx;
		MappedSamplerStats m_stats{};
	};
} // namespace Rollback
