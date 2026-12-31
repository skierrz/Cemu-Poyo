#pragma once

// High-resolution 1000 Hz mapped-controller polling pacer for InputManager::update_thread().
//
// Replaces coarse std::this_thread::sleep_for(1ms) (which rounds to 1-2 ms or 15.6 ms OS ticks
// on Windows) with a CPU-idle Windows CREATE_WAITABLE_TIMER_HIGH_RESOLUTION wait on a deterministic
// 1000 us grid, enforcing a lock-fairness idle budget (idlePerBusy = 3 -> <= 25% busy duty cycle)
// so writers acquiring InputManager::m_mutex (device hotplug / Input Settings) are never starved,
// backing off cleanly when no mapped controllers are configured, and waking instantaneously on
// Cancel() during Shutdown().
//
// Standalone-safe: zero dependency on Cafe/Online or wxWidgets. Include ONLY from .cpp or tests
// to avoid pulling <windows.h> into widely shared headers.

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
#endif

enum class InputPollTimerMode : uint8_t
{
	Auto = 0,
	ForceStandardWaitable = 1,
	ForceSleepUntil = 2,
};

// Pure, unit-testable 1000 Hz mapped-controller poll cadence state machine.
struct InputPollCadence
{
	static constexpr uint64_t kDefaultPeriodUs = 1000ull;
	static constexpr uint64_t kNormalUpdatePeriodUs = 8000ull;  // 125 Hz (2x faster than 60 Hz VPAD rumble queue)
	static constexpr uint64_t kIdleUpdatePeriodUs = 16000ull;   // 62.5 Hz when no pads configured
	static constexpr uint64_t kDefaultIdleBackoffUs = 4000ull;
	static constexpr uint32_t kDefaultIdlePerBusy = 3u;

	// InputManager::update_thread() only drives 60 Hz VPAD rumble queue ticks plus the opt-in
	// 1000 Hz subframe self-test hook (real online 1000 Hz mapped polling lives in
	// RollbackNet::m_mappedSampler). Use 1000 Hz high-res pacing ONLY when the self-test hook
	// is armed so normal gameplay avoids 1000 Hz kernel timer wakeups and m_mutex contention.
	static constexpr uint64_t ResolveUpdateThreadPeriodUs(bool hasSelfTestHook, bool hasActivePad) noexcept
	{
		if (hasSelfTestHook)
			return kDefaultPeriodUs;
		return hasActivePad ? kNormalUpdatePeriodUs : kIdleUpdatePeriodUs;
	}

	uint64_t nextDueUs = 0ull;
	uint64_t earliestUs = 0ull;
	uint64_t periodUs = kDefaultPeriodUs;
	uint64_t idleBackoffUs = kDefaultIdleBackoffUs;
	uint32_t idlePerBusy = kDefaultIdlePerBusy;
	uint64_t idleEnforcedCount = 0ull;
	uint64_t missedPeriodsSkipped = 0ull;
	uint64_t inactiveBackoffCount = 0ull;

	void Reset(uint64_t nowUs,
	           uint64_t pollPeriodUs = kDefaultPeriodUs,
	           uint32_t pollIdlePerBusy = kDefaultIdlePerBusy,
	           uint64_t pollIdleBackoffUs = kDefaultIdleBackoffUs) noexcept
	{
		periodUs = (pollPeriodUs > 0ull) ? pollPeriodUs : kDefaultPeriodUs;
		idlePerBusy = pollIdlePerBusy;
		idleBackoffUs = (pollIdleBackoffUs > 0ull) ? pollIdleBackoffUs : kDefaultIdleBackoffUs;
		nextDueUs = nowUs;
		earliestUs = nowUs;
		idleEnforcedCount = 0ull;
		missedPeriodsSkipped = 0ull;
		inactiveBackoffCount = 0ull;
	}

	// Called at the start of a poll cycle; skips any already-missed periods so OS stalls
	// never cause a tight catch-up burst holding InputManager::m_mutex back-to-back.
	void OnPollStart(uint64_t startUs) noexcept
	{
		if (startUs > nextDueUs && (startUs - nextDueUs) >= periodUs)
		{
			const uint64_t skipped = (startUs - nextDueUs) / periodUs;
			nextDueUs += skipped * periodUs;
			missedPeriodsSkipped += skipped;
		}
	}

	// Called after a poll cycle [startUs, endUs].
	// - When hadActivePad is true: advances the 1000 us grid and enforces
	//   earliestUs = endUs + idlePerBusy * busyUs (<= 25% busy duty cycle when idlePerBusy == 3).
	// - When hadActivePad is false: backs off cleanly by idleBackoffUs so idle / GC-only
	//   sessions avoid unnecessary wakeups, snapping back to 1000 Hz once a pad attaches.
	uint64_t ComputeNextWakeUs(uint64_t startUs, uint64_t endUs, bool hadActivePad) noexcept
	{
		if (!hadActivePad)
		{
			++inactiveBackoffCount;
			const uint64_t base = std::max(startUs, endUs);
			nextDueUs = base + idleBackoffUs;
			earliestUs = nextDueUs;
			return nextDueUs;
		}

		const uint64_t busyUs = (endUs >= startUs) ? (endUs - startUs) : 0ull;
		earliestUs = endUs + static_cast<uint64_t>(idlePerBusy) * busyUs;
		nextDueUs += periodUs;
		if (nextDueUs <= endUs)
		{
			const uint64_t behindPeriods = (endUs - nextDueUs) / periodUs + 1ull;
			nextDueUs += behindPeriods * periodUs;
			missedPeriodsSkipped += behindPeriods;
		}
		if (earliestUs > nextDueUs)
		{
			++idleEnforcedCount;
			return earliestUs;
		}
		return nextDueUs;
	}
};

class InputPollPacer
{
public:
	using Clock = std::chrono::steady_clock;

	explicit InputPollPacer(InputPollTimerMode mode = InputPollTimerMode::Auto) noexcept
	{
		InitHandles(mode);
	}

	~InputPollPacer() noexcept
	{
		CloseHandles();
	}

	InputPollPacer(const InputPollPacer&) = delete;
	InputPollPacer& operator=(const InputPollPacer&) = delete;

	void Reconfigure(InputPollTimerMode mode) noexcept
	{
		if (m_canceled.load(std::memory_order_acquire))
			return;
		CloseHandles();
		InitHandles(mode);
		if (m_canceled.load(std::memory_order_acquire))
			Cancel();
	}

	InputPollTimerMode Mode() const noexcept { return m_mode; }
	bool IsHighResolution() const noexcept { return m_isHighRes; }

	void Wake() noexcept
	{
		m_wakePending.store(true, std::memory_order_release);
#if defined(_WIN32)
		if (m_wakeEvent != nullptr)
			::SetEvent(m_wakeEvent);
#endif
	}

	void Cancel() noexcept
	{
		m_canceled.store(true, std::memory_order_release);
#if defined(_WIN32)
		if (m_cancelEvent != nullptr)
			::SetEvent(m_cancelEvent);
#endif
	}

	void ResetCancel() noexcept
	{
		m_canceled.store(false, std::memory_order_release);
		m_wakePending.store(false, std::memory_order_release);
#if defined(_WIN32)
		if (m_cancelEvent != nullptr)
			::ResetEvent(m_cancelEvent);
		if (m_wakeEvent != nullptr)
			::ResetEvent(m_wakeEvent);
#endif
	}

	static uint64_t SteadyNowUs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(
				Clock::now().time_since_epoch())
				.count());
	}

	// Pure CPU-idle kernel wait until steady_clock reaches targetUs (zero spin).
	// Returns true if the deadline was reached or Wake()/wakeFlag signaled early,
	// false if canceled or stopFlag became true.
	bool WaitUntilSteadyUs(
		uint64_t targetUs,
		const std::atomic<bool>* stopFlag = nullptr,
		const std::atomic<bool>* wakeFlag = nullptr) noexcept
	{
		auto shouldStop = [this, stopFlag]() noexcept -> bool {
			return m_canceled.load(std::memory_order_acquire) ||
			       (stopFlag != nullptr && stopFlag->load(std::memory_order_acquire));
		};
		auto shouldWake = [this, wakeFlag]() noexcept -> bool {
			if (m_wakePending.exchange(false, std::memory_order_acq_rel))
				return true;
			return wakeFlag != nullptr && wakeFlag->load(std::memory_order_acquire);
		};

		if (shouldStop())
			return false;
		if (shouldWake())
			return true;

		const uint64_t nowUs = SteadyNowUs();
		if (nowUs >= targetUs)
			return true;

		const uint64_t sleepUs = targetUs - nowUs;
#if defined(_WIN32)
		if (m_timer != nullptr)
		{
			const uint64_t clampedUs = std::min<uint64_t>(sleepUs, 60'000'000ull);
			LARGE_INTEGER due{};
			due.QuadPart = -static_cast<LONGLONG>(std::max<uint64_t>(clampedUs, 1ull) * 10ull);
			const BOOL armed = m_isHighRes
				? ::SetWaitableTimerEx(m_timer, &due, 0, nullptr, nullptr, nullptr, 0)
				: ::SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE);
			if (armed != FALSE)
			{
				if (shouldStop())
					return false;
				if (shouldWake())
					return true;

				HANDLE handles[3]{};
				DWORD handleCount = 0;
				handles[handleCount++] = m_timer;
				DWORD cancelIdx = DWORD(-1);
				if (m_cancelEvent != nullptr)
				{
					cancelIdx = handleCount;
					handles[handleCount++] = m_cancelEvent;
				}
				if (m_wakeEvent != nullptr)
				{
					handles[handleCount++] = m_wakeEvent;
				}

				const DWORD rc = ::WaitForMultipleObjects(handleCount, handles, FALSE, INFINITE);
				m_wakePending.store(false, std::memory_order_release);
				if (cancelIdx != DWORD(-1) && rc == WAIT_OBJECT_0 + cancelIdx)
					return false;
				return !shouldStop();
			}
		}
#else
		(void)sleepUs;
#endif

		while (true)
		{
			if (shouldStop())
				return false;
			if (shouldWake())
				return true;
			const uint64_t curUs = SteadyNowUs();
			if (curUs >= targetUs)
				return true;
			const uint64_t stepTargetUs = std::min<uint64_t>(targetUs, curUs + 2000ull);
			std::this_thread::sleep_until(Clock::time_point(std::chrono::microseconds(stepTargetUs)));
		}
	}

private:
	void InitHandles(InputPollTimerMode mode) noexcept
	{
		m_mode = mode;
		m_isHighRes = false;
#if defined(_WIN32)
		m_timer = nullptr;
		m_cancelEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		m_wakeEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (mode == InputPollTimerMode::ForceSleepUntil)
			return;

		if (mode == InputPollTimerMode::Auto)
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

		m_timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
		m_isHighRes = false;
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
		if (m_wakeEvent != nullptr)
		{
			::CloseHandle(m_wakeEvent);
			m_wakeEvent = nullptr;
		}
#endif
		m_isHighRes = false;
	}

	InputPollTimerMode m_mode = InputPollTimerMode::Auto;
	bool m_isHighRes = false;
	std::atomic<bool> m_canceled{ false };
	std::atomic<bool> m_wakePending{ false };
#if defined(_WIN32)
	HANDLE m_timer = nullptr;
	HANDLE m_cancelEvent = nullptr;
	HANDLE m_wakeEvent = nullptr;
#endif
};
