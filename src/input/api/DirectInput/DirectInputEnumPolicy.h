#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace DirectInputEnumPolicy
{
	inline constexpr uint32_t kDefaultEnumTimeoutMs = 3000u;

	// Runs a potentially blocking enumeration function on a worker thread with a hard timeout.
	// Captures shared state by value so if a hung Windows HID/DirectInput driver exceeds the
	// timeout and the worker is detached, neither caller stack nor provider `this` is touched
	// after return (zero UAF, zero indefinite UI/startup freeze).
	template <typename ResultT, typename EnumFn>
	inline bool RunBoundedEnumWithTimeout(
		uint32_t timeoutMs,
		EnumFn&& enumFn,
		ResultT& outResult)
	{
		struct SharedState
		{
			std::mutex mtx;
			std::condition_variable cv;
			bool done = false;
			ResultT value{};
		};
		auto state = std::make_shared<SharedState>();
		auto fn = std::forward<EnumFn>(enumFn);

		std::thread worker([state, fn = std::move(fn)]() mutable {
			ResultT local{};
			try
			{
				fn(local);
			}
			catch (...)
			{
			}
			{
				std::scoped_lock lk(state->mtx);
				state->value = std::move(local);
				state->done = true;
			}
			state->cv.notify_all();
		});

		bool completed = false;
		{
			std::unique_lock lk(state->mtx);
			completed = state->cv.wait_for(
				lk,
				std::chrono::milliseconds(timeoutMs),
				[&state]() { return state->done; });
			if (completed)
				outResult = std::move(state->value);
		}

		if (completed)
		{
			if (worker.joinable())
				worker.join();
			return true;
		}

		if (worker.joinable())
			worker.detach();
		return false;
	}

	// Guarantees that a worker-owned COM interface reference is explicitly released strictly
	// BEFORE CoUninitialize runs on that worker thread (including on exception unwind), so
	// COM Release() never executes after CoUninitialize().
	template <typename HandleT, typename InitFn, typename EnumFn, typename ReleaseFn, typename UninitFn>
	inline void RunWithScopedComRelease(
		HandleT&& handle,
		InitFn&& initFn,
		EnumFn&& enumFn,
		ReleaseFn&& releaseFn,
		UninitFn&& uninitFn)
	{
		const bool comInitialized = static_cast<bool>(initFn());
		struct UninitGuard
		{
			bool active;
			UninitFn& uninit;
			~UninitGuard()
			{
				if (active)
					uninit();
			}
		} uninitGuard{ comInitialized, uninitFn };

		struct ReleaseGuard
		{
			HandleT localHandle;
			ReleaseFn& release;
			~ReleaseGuard()
			{
				release(localHandle);
			}
		} releaseGuard{ std::move(handle), releaseFn };

		enumFn(releaseGuard.localHandle);
	}
} // namespace DirectInputEnumPolicy
