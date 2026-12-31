#pragma once

#include <atomic>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace coreinit
{
	// Lazy-initialized, call_once-backed scheduler mutex.
	// Safe to query or lock even during early startup shutdown before coreinit::RPLMapped()
	// runs InitializeSchedulerLock(), and idempotent across title relaunches.
	class SchedulerLock
	{
	public:
		bool IsInitialized() const noexcept
		{
			return m_initialized.load(std::memory_order_acquire);
		}

		void Initialize() noexcept
		{
			EnsureInitialized();
		}

		void Lock() noexcept
		{
			EnsureInitialized();
#if defined(_WIN32)
			EnterCriticalSection(&m_cs);
#else
			pthread_mutex_lock(&m_mutex);
#endif
		}

		bool TryLock() noexcept
		{
			EnsureInitialized();
#if defined(_WIN32)
			return TryEnterCriticalSection(&m_cs) != 0;
#else
			return pthread_mutex_trylock(&m_mutex) == 0;
#endif
		}

		void Unlock() noexcept
		{
			if (!IsInitialized())
				return;
#if defined(_WIN32)
			LeaveCriticalSection(&m_cs);
#else
			pthread_mutex_unlock(&m_mutex);
#endif
		}

	private:
		void EnsureInitialized() noexcept
		{
			if (m_initialized.load(std::memory_order_acquire))
				return;
			std::call_once(m_initOnce, [this]() noexcept {
#if defined(_WIN32)
				InitializeCriticalSection(&m_cs);
#else
				pthread_mutexattr_t ma;
				pthread_mutexattr_init(&ma);
				pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
				pthread_mutex_init(&m_mutex, &ma);
				pthread_mutexattr_destroy(&ma);
#endif
				m_initialized.store(true, std::memory_order_release);
			});
		}

		std::once_flag m_initOnce{};
		std::atomic<bool> m_initialized{ false };
#if defined(_WIN32)
		CRITICAL_SECTION m_cs{};
#else
		pthread_mutex_t m_mutex{};
#endif
	};
}
