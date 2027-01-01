#pragma once

#include <cstdint>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#endif

// Balanced RAII COM apartment guard.
// Calls CoUninitialize() on destruction ONLY when CoInitializeEx() returned a
// SUCCEEDED(hr) status (S_OK or S_FALSE). When CoInitializeEx() returns
// RPC_E_CHANGED_MODE, COM is already initialized on the calling thread in a
// different apartment mode: COM calls remain usable and CoUninitialize() MUST
// NOT be called, preventing unmatched teardown of the host thread's COM state
// (e.g. Wine/Proton 0x80000101 assertion before CubebAPI::InitializeStatic).
template <typename InitFn, typename UninitFn>
class ScopedComInitBase
{
public:
	static constexpr int32_t kRpcEChangedMode = static_cast<int32_t>(0x80010106u);

	ScopedComInitBase(uint32_t coinitFlags, InitFn initFn, UninitFn uninitFn)
		: m_uninitFn(std::move(uninitFn))
	{
		m_hr = static_cast<int32_t>(initFn(coinitFlags));
		m_shouldUninit = (m_hr >= 0);
	}

	~ScopedComInitBase()
	{
		if (m_shouldUninit)
		{
			m_uninitFn();
		}
	}

	ScopedComInitBase(const ScopedComInitBase&) = delete;
	ScopedComInitBase& operator=(const ScopedComInitBase&) = delete;
	ScopedComInitBase(ScopedComInitBase&&) = delete;
	ScopedComInitBase& operator=(ScopedComInitBase&&) = delete;

	int32_t Result() const noexcept { return m_hr; }
	bool ShouldUninitialize() const noexcept { return m_shouldUninit; }
	bool IsComUsable() const noexcept { return m_hr >= 0 || m_hr == kRpcEChangedMode; }

private:
	int32_t m_hr = 0;
	bool m_shouldUninit = false;
	UninitFn m_uninitFn;
};

#if defined(_WIN32)
class ScopedComInit
{
public:
	explicit ScopedComInit(DWORD coinitFlags = COINIT_MULTITHREADED) noexcept
		: m_hr(::CoInitializeEx(nullptr, coinitFlags))
		, m_shouldUninit(SUCCEEDED(m_hr))
	{
	}

	~ScopedComInit() noexcept
	{
		if (m_shouldUninit)
		{
			::CoUninitialize();
		}
	}

	ScopedComInit(const ScopedComInit&) = delete;
	ScopedComInit& operator=(const ScopedComInit&) = delete;
	ScopedComInit(ScopedComInit&&) = delete;
	ScopedComInit& operator=(ScopedComInit&&) = delete;

	HRESULT Result() const noexcept { return m_hr; }
	bool ShouldUninitialize() const noexcept { return m_shouldUninit; }
	bool IsComUsable() const noexcept { return SUCCEEDED(m_hr) || m_hr == RPC_E_CHANGED_MODE; }

private:
	HRESULT m_hr = E_FAIL;
	bool m_shouldUninit = false;
};
#endif
