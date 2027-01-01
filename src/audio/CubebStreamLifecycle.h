#pragma once

// Pure header-only Cubeb output stream lifecycle state machine.
//
// Enforces libcubeb's stream lifecycle contract across all backends (WASAPI,
// CoreAudio/AudioUnit, PulseAudio, ALSA, PipeWire):
//   - A cubeb_stream that enters CUBEB_STATE_ERROR (for example, when WASAPI
//     wasapi_stream_render_loop fails setup_wasapi_stream() during device
//     reconfigure and leaves stm->output_client == nullptr) MUST be stopped
//     and destroyed, never restarted in place via cubeb_stream_start()
//     (which aborts on cubeb_wasapi.cpp XASSERT(stm->output_client || stm->input_client)).
//   - A cubeb_stream whose stream_start() fails (for example, WASAPI
//     stream_start_one_side() hitting AUDCLNT_E_DEVICE_INVALIDATED and closing
//     output_client without firing CUBEB_STATE_ERROR) MUST be destroyed
//     immediately so the next Play() creates a fresh stream.
//   - A cubeb_stream whose stream_stop() fails (leaving render thread alive)
//     MUST be destroyed immediately so the next Play() never hits
//     XASSERT(!stm->thread && !stm->shutdown_event).
//   - A cubeb_stream that reports CUBEB_STATE_DRAINED MUST be destroyed and
//     recreated before restarting because WASAPI does not clear stm->draining.
//   - A cubeb_stream that exits playback via async CUBEB_STATE_STOPPED while
//     still marked started MUST be cleanly stopped (joining the render thread)
//     before any subsequent stream_start().
//   - Zero-output-device startup and prolonged device unplugs degrade cleanly
//     to a null stream with capped monotonic retry backoff (avoiding per-3ms
//     WASAPI re-init storms), preserve saved volume, and recover automatically
//     when an output device becomes available.
//   - Lock ordering: OnStateCallback() is strictly lock-free (never acquires
//     m_stream_mutex or the ring buffer mutex), and StopStream()/DestroyStream()
//     are always invoked without holding the ring buffer mutex so joining the
//     render thread can never deadlock with data_cb.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>

struct CubebLifecycleConstants
{
	static constexpr int kOk = 0;                      // CUBEB_OK
	static constexpr int kError = -1;                  // CUBEB_ERROR
	static constexpr int kErrorInvalidFormat = -2;     // CUBEB_ERROR_INVALID_FORMAT
	static constexpr int kErrorInvalidParameter = -3;  // CUBEB_ERROR_INVALID_PARAMETER
	static constexpr int kErrorNotSupported = -4;      // CUBEB_ERROR_NOT_SUPPORTED
	static constexpr int kErrorDeviceUnavailable = -5; // CUBEB_ERROR_DEVICE_UNAVAILABLE

	static constexpr int kStateStarted = 0;            // CUBEB_STATE_STARTED
	static constexpr int kStateStopped = 1;            // CUBEB_STATE_STOPPED
	static constexpr int kStateDrained = 2;            // CUBEB_STATE_DRAINED
	static constexpr int kStateError = 3;              // CUBEB_STATE_ERROR
};

template <typename Ops>
class CubebStreamLifecycle
{
public:
	using StreamHandle = typename Ops::StreamHandle;
	using DeviceId = typename Ops::DeviceId;

	static constexpr int64_t kInitialRetryBackoffMs = 250;
	static constexpr int64_t kMaxRetryBackoffMs = 1000;

	enum class InitOutcome : uint8_t
	{
		Ok,
		DeferredNoDevice,
		FatalInvalidParam,
	};

	explicit CubebStreamLifecycle(Ops ops, DeviceId preferredDeviceId = nullptr)
		: m_ops(std::move(ops))
		, m_preferred_devid(preferredDeviceId)
	{
	}

	~CubebStreamLifecycle()
	{
		Shutdown();
	}

	CubebStreamLifecycle(const CubebStreamLifecycle&) = delete;
	CubebStreamLifecycle& operator=(const CubebStreamLifecycle&) = delete;
	CubebStreamLifecycle(CubebStreamLifecycle&&) = delete;
	CubebStreamLifecycle& operator=(CubebStreamLifecycle&&) = delete;

	InitOutcome InitInitial(int64_t nowMs)
	{
		std::lock_guard<std::mutex> lock(m_stream_mutex);
		return TryCreateStreamLocked(nowMs, /*isRecovery=*/false);
	}

	// Strictly lock-free: safe to invoke from Cubeb's WASAPI render thread and
	// synchronously from within cubeb_stream_start() / cubeb_stream_stop().
	// Returns true on the first transition into an error or drained state for
	// the currently active stream so the caller can emit a single log message.
	bool OnStateCallback(StreamHandle stream, int state) noexcept
	{
		if (!stream || stream != m_active_stream.load(std::memory_order_acquire))
			return false;

		switch (state)
		{
		case CubebLifecycleConstants::kStateStarted:
			// CUBEB_STATE_ERROR and CUBEB_STATE_DRAINED are monotonic for a stream
			// handle's lifetime. Do not let a late CUBEB_STATE_STARTED callback
			// (e.g. cubeb_wasapi.cpp spawning the render thread before firing
			// STARTED) clear a latched error or mark a dead stream playing.
			if (!m_stream_error.load(std::memory_order_acquire)
				&& !m_stream_drained.load(std::memory_order_acquire))
			{
				m_is_playing.store(true, std::memory_order_release);
			}
			return false;

		case CubebLifecycleConstants::kStateStopped:
			m_is_playing.store(false, std::memory_order_release);
			return false;

		case CubebLifecycleConstants::kStateDrained:
		{
			const bool alreadyDrained = m_stream_drained.exchange(true, std::memory_order_acq_rel);
			m_is_playing.store(false, std::memory_order_release);
			return !alreadyDrained;
		}

		case CubebLifecycleConstants::kStateError:
		{
			const bool alreadyError = m_stream_error.exchange(true, std::memory_order_acq_rel);
			m_is_playing.store(false, std::memory_order_release);
			return !alreadyError;
		}

		default:
			return false;
		}
	}

	template <typename ClearRingFn, typename TrimRingFn>
	bool Play(int64_t nowMs, ClearRingFn&& onClearRing, TrimRingFn&& onTrimRing)
	{
		// Steady-state 333 Hz AX tick fast path: zero locks, zero syscalls.
		if (m_is_playing.load(std::memory_order_acquire)
			&& !m_stream_error.load(std::memory_order_acquire)
			&& !m_stream_drained.load(std::memory_order_acquire))
		{
			return true;
		}

		std::lock_guard<std::mutex> lock(m_stream_mutex);
		if (m_stream && m_started
			&& m_is_playing.load(std::memory_order_acquire)
			&& !m_stream_error.load(std::memory_order_acquire)
			&& !m_stream_drained.load(std::memory_order_acquire))
		{
			return true;
		}

		const bool hadError = m_stream_error.load(std::memory_order_acquire);
		const bool hadDrained = m_stream_drained.load(std::memory_order_acquire);
		bool needRingClear = false;

		if (hadError || hadDrained)
		{
			// Destroy the dead stream completely before attempting recreation.
			DestroyStreamLocked(/*callStopFirst=*/true);
			needRingClear = true;
			m_needs_recovery_log = true;
			// Allow immediate first recovery attempt right after an error.
			m_retry_scheduled = false;
			m_next_retry_ms = 0;
			m_consecutive_failures = 0;
		}
		else if (m_stream && m_started)
		{
			// Stream exited playback asynchronously (e.g. CUBEB_STATE_STOPPED)
			// while still marked started. Join the render thread via StopStream
			// before calling StartStream again so WASAPI never aborts on
			// XASSERT(!stm->thread && !stm->shutdown_event).
			const int stopRv = m_ops.StopStream(m_stream);
			m_is_playing.store(false, std::memory_order_release);
			if (stopRv == CubebLifecycleConstants::kOk
				&& !m_stream_error.load(std::memory_order_acquire)
				&& !m_stream_drained.load(std::memory_order_acquire))
			{
				m_started = false;
			}
			else
			{
				DestroyStreamLocked(/*callStopFirst=*/false);
				needRingClear = true;
				m_needs_recovery_log = true;
				m_retry_scheduled = false;
				m_next_retry_ms = 0;
				m_consecutive_failures = 0;
			}
		}

		if (needRingClear)
			onClearRing();

		if (!m_stream)
		{
			if (m_retry_scheduled && nowMs < m_next_retry_ms)
				return false;

			const InitOutcome outcome = TryCreateStreamLocked(nowMs, /*isRecovery=*/true);
			if (outcome != InitOutcome::Ok)
				return false;

			m_recreate_count.fetch_add(1, std::memory_order_relaxed);
			if (!needRingClear)
			{
				onClearRing();
				needRingClear = true;
			}
		}

		if (!needRingClear)
			onTrimRing();

		if (m_stream_error.load(std::memory_order_acquire)
			|| m_stream_drained.load(std::memory_order_acquire))
		{
			DestroyStreamLocked(/*callStopFirst=*/true);
			onClearRing();
			ScheduleRetryLocked(nowMs);
			m_needs_recovery_log = true;
			return false;
		}

		const int startRv = m_ops.StartStream(m_stream);
		if (startRv == CubebLifecycleConstants::kOk)
		{
			m_started = true;
			// Close the race where the render thread entered ERROR or DRAINED
			// before StartStream() returned.
			if (m_stream_error.load(std::memory_order_acquire)
				|| m_stream_drained.load(std::memory_order_acquire))
			{
				DestroyStreamLocked(/*callStopFirst=*/true);
				onClearRing();
				ScheduleRetryLocked(nowMs);
				m_needs_recovery_log = true;
				return false;
			}

			m_is_playing.store(true, std::memory_order_release);
			m_consecutive_failures = 0;
			m_retry_scheduled = false;
			m_next_retry_ms = 0;
			if (m_needs_recovery_log)
			{
				m_needs_recovery_log = false;
				m_logged_no_device = false;
				m_ops.OnLog("Cubeb: audio output stream recovered");
			}
			return true;
		}

		// StartStream failed (for example, WASAPI stream_start_one_side hit
		// AUDCLNT_E_DEVICE_INVALIDATED and closed output_client without firing
		// CUBEB_STATE_ERROR). Tear down immediately so a subsequent Play()
		// never calls StartStream on a half-closed stream.
		DestroyStreamLocked(/*callStopFirst=*/false);
		onClearRing();
		ScheduleRetryLocked(nowMs);
		m_needs_recovery_log = true;
		if (!m_logged_no_device)
		{
			m_logged_no_device = true;
			m_ops.OnLog("Cubeb: failed to start audio output stream; will recreate and retry automatically");
		}
		return false;
	}

	template <typename ClearRingFn>
	bool Stop(ClearRingFn&& onClearRing)
	{
		std::lock_guard<std::mutex> lock(m_stream_mutex);
		bool ok = true;

		if (!m_stream)
		{
			m_started = false;
			m_is_playing.store(false, std::memory_order_release);
			m_stream_error.store(false, std::memory_order_release);
			m_stream_drained.store(false, std::memory_order_release);
			onClearRing();
			return true;
		}

		const bool hadError = m_stream_error.load(std::memory_order_acquire);
		const bool hadDrained = m_stream_drained.load(std::memory_order_acquire);
		const bool needStop = m_started || m_is_playing.load(std::memory_order_acquire);

		if (hadError || hadDrained)
		{
			// Never clear m_stream_error while keeping a broken stream alive.
			// Tear down the dead stream now so the next Play() creates a fresh one.
			DestroyStreamLocked(/*callStopFirst=*/true);
			m_retry_scheduled = false;
			m_next_retry_ms = 0;
			m_consecutive_failures = 0;
			m_needs_recovery_log = true;
			ok = true;
		}
		else if (needStop)
		{
			const int stopRv = m_ops.StopStream(m_stream);
			m_is_playing.store(false, std::memory_order_release);
			if (stopRv == CubebLifecycleConstants::kOk
				&& !m_stream_error.load(std::memory_order_acquire)
				&& !m_stream_drained.load(std::memory_order_acquire))
			{
				m_started = false;
				ok = true;
			}
			else
			{
				// StopStream failed (e.g. AUDCLNT_E_DEVICE_INVALIDATED leaving
				// render thread unjoined) or errored during stop. Destroy the
				// stream immediately so future Play() recreates cleanly.
				DestroyStreamLocked(/*callStopFirst=*/false);
				m_retry_scheduled = false;
				m_next_retry_ms = 0;
				m_consecutive_failures = 0;
				m_needs_recovery_log = true;
				ok = false;
			}
		}

		onClearRing();
		return ok;
	}

	void SetVolume(float volume)
	{
		std::lock_guard<std::mutex> lock(m_stream_mutex);
		m_has_volume = true;
		m_volume = volume;
		if (m_stream
			&& !m_stream_error.load(std::memory_order_acquire)
			&& !m_stream_drained.load(std::memory_order_acquire))
		{
			m_ops.SetStreamVolume(m_stream, volume);
		}
	}

	void Shutdown()
	{
		std::lock_guard<std::mutex> lock(m_stream_mutex);
		DestroyStreamLocked(/*callStopFirst=*/true);
	}

	bool HasStream() const
	{
		std::lock_guard<std::mutex> lock(m_stream_mutex);
		return m_stream != nullptr;
	}

	bool IsPlaying() const noexcept
	{
		return m_is_playing.load(std::memory_order_acquire);
	}

	bool HasError() const noexcept
	{
		return m_stream_error.load(std::memory_order_acquire);
	}

	uint64_t GetRecreateCount() const noexcept
	{
		return m_recreate_count.load(std::memory_order_acquire);
	}

	Ops& GetOps() noexcept { return m_ops; }
	const Ops& GetOps() const noexcept { return m_ops; }

private:
	void DestroyStreamLocked(bool callStopFirst)
	{
		StreamHandle old = m_stream;
		const bool wasStarted = m_started;
		const bool wasPlaying = m_is_playing.load(std::memory_order_acquire);
		const bool hadError = m_stream_error.load(std::memory_order_acquire);
		const bool hadDrained = m_stream_drained.load(std::memory_order_acquire);

		// Publish nullptr BEFORE tearing down so any synchronous or trailing
		// state_cb(old, ...) during stop/destroy is ignored.
		m_active_stream.store(nullptr, std::memory_order_release);
		m_is_playing.store(false, std::memory_order_release);
		m_stream = nullptr;
		m_started = false;

		if (old)
		{
			if (callStopFirst && (wasStarted || wasPlaying || hadError || hadDrained))
				m_ops.StopStream(old);
			m_ops.DestroyStream(old);
		}

		m_stream_error.store(false, std::memory_order_release);
		m_stream_drained.store(false, std::memory_order_release);
	}

	void ScheduleRetryLocked(int64_t nowMs)
	{
		const uint32_t shift = std::min<uint32_t>(m_consecutive_failures, 2u);
		const int64_t backoffMs = std::min<int64_t>(kMaxRetryBackoffMs, kInitialRetryBackoffMs << shift);
		if (m_consecutive_failures < 32u)
			++m_consecutive_failures;
		m_retry_scheduled = true;
		m_next_retry_ms = nowMs + backoffMs;
	}

	InitOutcome TryCreateStreamLocked(int64_t nowMs, bool isRecovery)
	{
		StreamHandle newStream = nullptr;
		int rv = CubebLifecycleConstants::kError;

		if (m_preferred_devid != nullptr)
		{
			rv = m_ops.InitStream(m_preferred_devid, &newStream);
			if (rv == CubebLifecycleConstants::kOk && newStream != nullptr)
			{
				m_logged_fallback = false;
			}
			else if (rv == CubebLifecycleConstants::kErrorInvalidFormat
				|| rv == CubebLifecycleConstants::kErrorInvalidParameter)
			{
				return InitOutcome::FatalInvalidParam;
			}
			else
			{
				newStream = nullptr;
				if (!m_logged_fallback)
				{
					m_logged_fallback = true;
					m_ops.OnLog("Cubeb: configured output device unavailable; falling back to system default output");
				}
				rv = m_ops.InitStream(nullptr, &newStream);
			}
		}
		else
		{
			rv = m_ops.InitStream(nullptr, &newStream);
		}

		if (rv == CubebLifecycleConstants::kOk && newStream != nullptr)
		{
			m_stream = newStream;
			m_started = false;
			m_is_playing.store(false, std::memory_order_release);
			m_stream_error.store(false, std::memory_order_release);
			m_stream_drained.store(false, std::memory_order_release);
			m_active_stream.store(newStream, std::memory_order_release);
			m_consecutive_failures = 0;
			m_retry_scheduled = false;
			m_next_retry_ms = 0;
			if (m_has_volume)
				m_ops.SetStreamVolume(m_stream, m_volume);
			return InitOutcome::Ok;
		}

		if (rv == CubebLifecycleConstants::kErrorInvalidFormat
			|| rv == CubebLifecycleConstants::kErrorInvalidParameter)
		{
			return InitOutcome::FatalInvalidParam;
		}

		m_stream = nullptr;
		m_active_stream.store(nullptr, std::memory_order_release);
		m_started = false;
		m_is_playing.store(false, std::memory_order_release);
		m_stream_error.store(false, std::memory_order_release);
		m_stream_drained.store(false, std::memory_order_release);
		ScheduleRetryLocked(nowMs);
		m_needs_recovery_log = true;

		if (!m_logged_no_device)
		{
			m_logged_no_device = true;
			m_ops.OnLog(isRecovery
				? "Cubeb: no output device available during stream recovery; will retry automatically"
				: "Cubeb: no output device available during init; will retry automatically on Play()");
		}
		return InitOutcome::DeferredNoDevice;
	}

	Ops m_ops;
	DeviceId m_preferred_devid = nullptr;

	mutable std::mutex m_stream_mutex;
	StreamHandle m_stream = nullptr;
	bool m_started = false;
	bool m_has_volume = false;
	float m_volume = 1.0f;
	bool m_retry_scheduled = false;
	int64_t m_next_retry_ms = 0;
	uint32_t m_consecutive_failures = 0;
	bool m_logged_no_device = false;
	bool m_logged_fallback = false;
	bool m_needs_recovery_log = false;

	std::atomic<StreamHandle> m_active_stream{nullptr};
	std::atomic<bool> m_is_playing{false};
	std::atomic<bool> m_stream_error{false};
	std::atomic<bool> m_stream_drained{false};
	std::atomic<uint64_t> m_recreate_count{0};
};
