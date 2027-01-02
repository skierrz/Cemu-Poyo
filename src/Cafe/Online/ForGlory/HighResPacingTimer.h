#pragma once

// High-resolution frame-pacing and 1000 Hz sampler waitable timer.
//
// On Windows 10 1803+, uses CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)
// (100 ns relative units, CPU-idle kernel wait without 1-2 ms Sleep/WSAPoll tick sawtooth),
// with graceful fallback to standard CreateWaitableTimerW and std::this_thread::sleep_until
// on older OS builds or non-Windows platforms.
//
// Optionally finishes the final sub-millisecond window (`spinTailUs`) with a short
// YieldProcessor() spin tail for <0.05 ms deadline precision while keeping CPU idle during
// the main wait. Supports instantaneous (<10 us) cancellation via Cancel() / stopFlag.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#elif defined(__APPLE__)
#include <cerrno>
#include <pthread/qos.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>
#elif defined(__linux__)
#include <time.h>
#endif

namespace Rollback
{
	enum class PacingTimerMode : uint8_t
	{
		Auto = 0,
		ForceStandardWaitable = 1,
		ForceSleepUntil = 2,
	};

	class HighResPacingTimer
	{
	public:
		using Clock = std::chrono::steady_clock;

		static constexpr uint64_t kDefaultPacingSpinTailUs = 400ull;
		static constexpr uint64_t kFallbackPacingSpinTailUs = 1500ull;

		explicit HighResPacingTimer(PacingTimerMode mode = PacingTimerMode::Auto) noexcept
		{
			InitHandles(mode);
		}

		~HighResPacingTimer() noexcept
		{
			CloseHandles();
		}

		HighResPacingTimer(const HighResPacingTimer&) = delete;
		HighResPacingTimer& operator=(const HighResPacingTimer&) = delete;

		void Reconfigure(PacingTimerMode mode) noexcept
		{
			CloseHandles();
			m_canceled.store(false, std::memory_order_release);
			InitHandles(mode);
		}

		PacingTimerMode Mode() const noexcept { return m_mode; }
		bool IsHighResolution() const noexcept { return m_isHighRes; }
		bool HasWaitableTimer() const noexcept
		{
#if defined(_WIN32)
			return m_timer != nullptr;
#elif defined(__APPLE__)
			return m_kq >= 0;
#else
			return false;
#endif
		}

		void Cancel() noexcept
		{
			m_canceled.store(true, std::memory_order_release);
#if defined(_WIN32)
			if (m_cancelEvent != nullptr)
				::SetEvent(m_cancelEvent);
#elif defined(__APPLE__)
			if (m_kq >= 0)
			{
				struct kevent ev{};
				EV_SET(&ev, kMacCancelIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
				(void)::kevent(m_kq, &ev, 1, nullptr, 0, nullptr);
			}
#endif
		}

		void ResetCancel() noexcept
		{
			m_canceled.store(false, std::memory_order_release);
#if defined(_WIN32)
			if (m_cancelEvent != nullptr)
				::ResetEvent(m_cancelEvent);
#elif defined(__APPLE__)
			if (m_kq >= 0)
			{
				struct kevent out{};
				struct timespec zeroTs{};
				(void)::kevent(m_kq, nullptr, 0, &out, 1, &zeroTs);
			}
#endif
		}

		bool IsCanceled() const noexcept
		{
			return m_canceled.load(std::memory_order_acquire);
		}

		static uint64_t SteadyNowUs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					Clock::now().time_since_epoch())
					.count());
		}

		static void PauseCpuSpin() noexcept
		{
#if defined(_WIN32)
			::YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
			asm volatile("yield" ::: "memory");
#else
			std::this_thread::yield();
#endif
		}

		// Waits until steady_clock reaches `targetUs` (microseconds since steady_clock epoch).
		// Keeps CPU idle in kernel wait down to `targetUs - effectiveSpinTailUs`, then finishes
		// the final sub-millisecond tail with YieldProcessor() when `spinTailUs > 0`.
		// Pass `spinTailUs = 0` for background samplers that must not spin.
		// Returns true if the deadline was reached, false if canceled or stopFlag became true.
		bool WaitUntilSteadyUs(uint64_t targetUs,
		                       uint64_t spinTailUs = 0ull,
		                       const std::atomic<bool>* stopFlag = nullptr) noexcept
		{
			auto shouldStop = [this, stopFlag]() noexcept -> bool {
				return m_canceled.load(std::memory_order_acquire) ||
				       (stopFlag != nullptr && stopFlag->load(std::memory_order_acquire));
			};

			if (shouldStop())
				return false;

			uint64_t nowUs = SteadyNowUs();
			if (nowUs >= targetUs)
				return true;

#if defined(__APPLE__)
			// macOS XNU kqueue(EVFILT_TIMER | NOTE_CRITICAL) wakes within ~50-200 us on bare-metal
			// Apple Silicon, keeping CPU idle for ~97% of a 16.67 ms frame. On virtualized macOS
			// hosts where the hypervisor quantizes kernel waits to ~10 ms, adapt the spin-tail floor
			// from observed wake overshoot (capped at 12 ms) ONLY when precision pacing (`spinTailUs > 0`)
			// is requested, leaving background idle waits (`spinTailUs == 0`) 100% CPU-idle.
			const uint64_t baseSpinUs = m_isHighRes
				? std::max<uint64_t>(spinTailUs, 500ull)
				: std::max<uint64_t>(spinTailUs, kFallbackPacingSpinTailUs);
			const uint64_t adaptiveSpinUs = (m_observedOvershootUs > 0ull)
				? std::min<uint64_t>(m_observedOvershootUs + 250ull, 12'000ull)
				: 0ull;
			const uint64_t effectiveSpinUs = (spinTailUs > 0ull)
				? std::max<uint64_t>(baseSpinUs, adaptiveSpinUs)
				: 0ull;
#else
			const uint64_t effectiveSpinUs = (spinTailUs > 0ull)
				? (m_isHighRes ? spinTailUs : std::max<uint64_t>(spinTailUs, kFallbackPacingSpinTailUs))
				: 0ull;
#endif

			const uint64_t remUs = targetUs - nowUs;
			if (remUs > effectiveSpinUs)
			{
				const uint64_t sleepUs = remUs - effectiveSpinUs;
				const uint64_t sleepTargetUs = targetUs - effectiveSpinUs;
				if (!KernelWaitUs(sleepUs, sleepTargetUs, shouldStop, stopFlag != nullptr, spinTailUs > 0ull))
					return false;
#if defined(__APPLE__)
				if (spinTailUs > 0ull)
				{
					const uint64_t wokeUs = SteadyNowUs();
					const uint64_t overUs = (wokeUs > sleepTargetUs) ? (wokeUs - sleepTargetUs) : 0ull;
					if (overUs > m_observedOvershootUs)
						m_observedOvershootUs = std::min<uint64_t>(overUs, 12'000ull);
					else
						m_observedOvershootUs = (m_observedOvershootUs * 7ull + overUs) / 8ull;
				}
#endif
			}

			if (shouldStop())
				return false;

			if (spinTailUs > 0ull)
			{
				while (SteadyNowUs() < targetUs)
				{
					if (shouldStop())
						return false;
					PauseCpuSpin();
				}
			}

			return !shouldStop();
		}

		bool WaitUntilTimePoint(Clock::time_point target,
		                        uint64_t spinTailUs = 0ull,
		                        const std::atomic<bool>* stopFlag = nullptr) noexcept
		{
			const int64_t targetUs = std::chrono::duration_cast<std::chrono::microseconds>(
				target.time_since_epoch()).count();
			if (targetUs <= 0)
				return !m_canceled.load(std::memory_order_acquire) &&
				       (stopFlag == nullptr || !stopFlag->load(std::memory_order_acquire));
			return WaitUntilSteadyUs(static_cast<uint64_t>(targetUs), spinTailUs, stopFlag);
		}

	private:
		void InitHandles(PacingTimerMode mode) noexcept
		{
			m_mode = mode;
			m_isHighRes = false;
#if defined(_WIN32)
			m_timer = nullptr;
			m_cancelEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
			if (mode == PacingTimerMode::ForceSleepUntil)
				return;

			if (mode == PacingTimerMode::Auto)
			{
				m_timer = ::CreateWaitableTimerExW(
					nullptr,
					nullptr,
					CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
					TIMER_MODIFY_STATE | SYNCHRONIZE);
				if (m_timer != nullptr)
				{
					m_isHighRes = true;
					return;
				}
			}

			// Graceful fallback for older Windows builds (< Win10 1803) or explicit fallback testing.
			m_timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
			m_isHighRes = false;
#elif defined(__APPLE__)
			m_kq = -1;
			m_observedOvershootUs = 0ull;
			if (mode == PacingTimerMode::ForceSleepUntil)
				return;
			m_kq = ::kqueue();
			if (m_kq >= 0)
			{
				struct kevent ev{};
				EV_SET(&ev, kMacCancelIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
				(void)::kevent(m_kq, &ev, 1, nullptr, 0, nullptr);
				m_isHighRes = (mode == PacingTimerMode::Auto);
			}
#elif defined(__linux__)
			m_isHighRes = (mode == PacingTimerMode::Auto);
#endif
		}

		void CloseHandles() noexcept
		{
#if defined(_WIN32)
			if (m_timer != nullptr)
			{
				::CloseHandle(m_timer);
				m_timer = nullptr;
			}
			if (m_cancelEvent != nullptr)
			{
				::CloseHandle(m_cancelEvent);
				m_cancelEvent = nullptr;
			}
#elif defined(__APPLE__)
			if (m_kq >= 0)
			{
				::close(m_kq);
				m_kq = -1;
			}
			m_observedOvershootUs = 0ull;
#endif
			m_isHighRes = false;
		}

		template <typename StopFn>
		bool KernelWaitUs(uint64_t sleepUs,
		                  uint64_t sleepTargetUs,
		                  StopFn&& shouldStop,
		                  bool hasExternalStop,
		                  bool hasSpinTail) noexcept
		{
			if (sleepUs == 0ull)
				return !shouldStop();

#if defined(_WIN32)
			(void)hasExternalStop;
			(void)hasSpinTail;
			if (m_timer != nullptr)
			{
				// Relative negative 100 ns units (1 us = 10 ticks).
				const uint64_t clampedUs = std::min<uint64_t>(sleepUs, 60'000'000ull);
				LARGE_INTEGER due{};
				due.QuadPart = -static_cast<LONGLONG>(std::max<uint64_t>(clampedUs, 1ull) * 10ull);
				const BOOL armed = m_isHighRes
					? ::SetWaitableTimerEx(m_timer, &due, 0, nullptr, nullptr, nullptr, 0)
					: ::SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE);
				if (armed != FALSE)
				{
					if (m_cancelEvent != nullptr)
					{
						HANDLE handles[2] = { m_timer, m_cancelEvent };
						const DWORD rc = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
						if (rc == WAIT_OBJECT_0 + 1)
							return false;
					}
					else
					{
						::WaitForSingleObject(m_timer, INFINITE);
					}
					return !shouldStop();
				}
			}
#endif

#if defined(__APPLE__)
			if (m_kq >= 0)
			{
				if (m_isHighRes)
				{
					thread_local bool s_qosElevated = false;
					if (!s_qosElevated)
					{
						(void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
						s_qosElevated = true;
					}
				}
				unsigned int timerFlags = NOTE_USECONDS;
#ifdef NOTE_CRITICAL
				if (m_isHighRes)
					timerFlags |= NOTE_CRITICAL;
#endif
				while (true)
				{
					if (shouldStop())
						return false;
					const uint64_t nowUs = SteadyNowUs();
					if (nowUs >= sleepTargetUs)
						return true;
					const uint64_t remSliceUs = sleepTargetUs - nowUs;
					const uint64_t sliceUs = hasExternalStop
						? std::min<uint64_t>(remSliceUs, 2000ull)
						: std::min<uint64_t>(remSliceUs, 60'000'000ull);
					struct kevent change{};
					EV_SET(&change, kMacTimerIdent, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
					       timerFlags, static_cast<intptr_t>(std::max<uint64_t>(sliceUs, 1ull)), nullptr);
					struct kevent out{};
					const int rc = ::kevent(m_kq, &change, 1, &out, 1, nullptr);
					if (rc < 0)
					{
						if (errno == EINTR)
							continue;
						break;
					}
					if (rc > 0 && out.filter == EVFILT_USER)
					{
						if (shouldStop())
						{
							struct kevent del{};
							EV_SET(&del, kMacTimerIdent, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
							(void)::kevent(m_kq, &del, 1, nullptr, 0, nullptr);
							return false;
						}
						continue;
					}
					if (shouldStop())
						return false;
					if (hasSpinTail && !hasExternalStop && remSliceUs <= 60'000'000ull)
						return true;
				}
			}
#elif defined(__linux__)
			(void)hasExternalStop;
			(void)hasSpinTail;
			if (m_isHighRes)
			{
				while (true)
				{
					if (shouldStop())
						return false;
					const uint64_t nowUs = SteadyNowUs();
					if (nowUs >= sleepTargetUs)
						return true;
					const uint64_t sliceUs = std::min<uint64_t>(sleepTargetUs - nowUs, 2000ull);
					struct timespec ts{};
					if (::clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
					{
						const uint64_t totalNs = static_cast<uint64_t>(ts.tv_nsec) + sliceUs * 1000ull;
						ts.tv_sec += static_cast<time_t>(totalNs / 1'000'000'000ull);
						ts.tv_nsec = static_cast<long>(totalNs % 1'000'000'000ull);
						(void)::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
					}
					else
					{
						std::this_thread::sleep_until(Clock::time_point(std::chrono::microseconds(nowUs + sliceUs)));
					}
				}
			}
#endif

			// Fallback when waitable timers are unavailable or explicitly bypassed.
			// Slice long waits at <= 2 ms so Cancel() / stopFlag stay responsive.
			while (true)
			{
				if (shouldStop())
					return false;
				const uint64_t nowUs = SteadyNowUs();
				if (nowUs >= sleepTargetUs)
					return true;
				const uint64_t stepTargetUs = std::min<uint64_t>(sleepTargetUs, nowUs + 2000ull);
				std::this_thread::sleep_until(Clock::time_point(std::chrono::microseconds(stepTargetUs)));
			}
		}

		PacingTimerMode m_mode = PacingTimerMode::Auto;
		bool m_isHighRes = false;
		std::atomic<bool> m_canceled{ false };
#if defined(_WIN32)
		HANDLE m_timer = nullptr;
		HANDLE m_cancelEvent = nullptr;
#elif defined(__APPLE__)
		static constexpr uintptr_t kMacTimerIdent = 1u;
		static constexpr uintptr_t kMacCancelIdent = 2u;
		int m_kq = -1;
		uint64_t m_observedOvershootUs = 0ull;
#endif
	};
} // namespace Rollback
