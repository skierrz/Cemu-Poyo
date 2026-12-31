#include "Cafe/OS/common/OSCommon.h"
#include "coreinit_Scheduler.h"
#include "coreinit_SchedulerLock.h"
#include "coreinit_Thread.h"

namespace coreinit
{
	bool g_singleThreadSchedulerBypass = false;

#if BOOST_OS_WINDOWS
	namespace
	{
		DWORD GetSchedulerLockCountTlsSlot() noexcept
		{
			static const DWORD s_slot = ::TlsAlloc();
			return s_slot;
		}

		DWORD GetSingleCoreSchedTlsSlot() noexcept
		{
			static const DWORD s_slot = ::TlsAlloc();
			return s_slot;
		}
	}

	TLS_WORKAROUND_NOINLINE bool IsCurrentThreadSingleCoreSched() noexcept
	{
		return ::TlsGetValue(GetSingleCoreSchedTlsSlot()) != nullptr;
	}

	TLS_WORKAROUND_NOINLINE sint32 GetSchedulerLockCount() noexcept
	{
		return static_cast<sint32>(reinterpret_cast<intptr_t>(::TlsGetValue(GetSchedulerLockCountTlsSlot())));
	}

	TLS_WORKAROUND_NOINLINE void AdjustSchedulerLockCount(sint32 delta) noexcept
	{
		const DWORD slot = GetSchedulerLockCountTlsSlot();
		const sint32 next = static_cast<sint32>(reinterpret_cast<intptr_t>(::TlsGetValue(slot))) + delta;
		::TlsSetValue(slot, reinterpret_cast<void*>(static_cast<intptr_t>(next)));
	}

	void SetSingleThreadSchedulerBypass(bool enabled)
	{
		cemu_assert_debug(GetSchedulerLockCount() == 0);
		g_singleThreadSchedulerBypass = enabled && !__CemuIsParallelCore2();
	}

	TLS_WORKAROUND_NOINLINE void SetCurrentThreadIsSingleCoreSched(bool isSched)
	{
		::TlsSetValue(GetSingleCoreSchedTlsSlot(), reinterpret_cast<void*>(static_cast<uintptr_t>(isSched ? 1u : 0u)));
	}
#else
	thread_local sint32 s_schedulerLockCount = 0;
	thread_local bool t_isSingleCoreSchedThread = false;

	void SetSingleThreadSchedulerBypass(bool enabled)
	{
		cemu_assert_debug(s_schedulerLockCount == 0);
		g_singleThreadSchedulerBypass = enabled && !__CemuIsParallelCore2();
	}

	void SetCurrentThreadIsSingleCoreSched(bool isSched)
	{
		t_isSingleCoreSchedThread = isSched;
	}
#endif
}

namespace
{
	coreinit::SchedulerLock s_schedulerLock;
}

void __OSLockSchedulerSlow(void* obj)
{
	s_schedulerLock.Lock();
	coreinit::AdjustSchedulerLockCount(1);
	cemu_assert_debug(coreinit::GetSchedulerLockCount() <= 1); // >= 2 should not happen. Scheduler lock does not allow recursion
}

bool __OSTryLockSchedulerSlow(void* obj)
{
	const bool r = s_schedulerLock.TryLock();
	if (r)
	{
		coreinit::AdjustSchedulerLockCount(1);
		return true;
	}
	return false;
}

void __OSUnlockSchedulerSlow(void* obj)
{
	if (!s_schedulerLock.IsInitialized())
		return;
	coreinit::AdjustSchedulerLockCount(-1);
	cemu_assert_debug(coreinit::GetSchedulerLockCount() >= 0);
	s_schedulerLock.Unlock();
}

static void __OSLockSchedulerExport(void* obj)
{
	__OSLockScheduler(obj);
}

static void __OSUnlockSchedulerExport(void* obj)
{
	__OSUnlockScheduler(obj);
}

namespace coreinit
{
	uint32 OSIsInterruptEnabled()
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (hCPU == nullptr)
			return 0;

		return hCPU->coreInterruptMask;
	}

	// disables interrupts and scheduling
	uint32 OSDisableInterrupts()
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (hCPU == nullptr)
			return 0;
		uint32 prevInterruptMask = hCPU->coreInterruptMask;
		if (hCPU->coreInterruptMask != 0)
		{
			// we have no efficient method to turn off scheduling completely, so instead we just increase the remaining cycles
			if (hCPU->remainingCycles >= 0x40000000)
				cemuLog_log(LogType::Force, "OSDisableInterrupts(): Warning - Interrupts already disabled but the mask was still set? remCycles {:08x} LR {:08x}", hCPU->remainingCycles, hCPU->spr.LR);
			hCPU->remainingCycles += 0x40000000;
		}
		hCPU->coreInterruptMask = 0;
		return prevInterruptMask;
	}

	uint32 OSRestoreInterrupts(uint32 interruptMask)
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (hCPU == nullptr)
			return 0;
		uint32 prevInterruptMask = hCPU->coreInterruptMask;
		if (hCPU->coreInterruptMask == 0 && interruptMask != 0)
		{
			hCPU->remainingCycles -= 0x40000000;
		}
		hCPU->coreInterruptMask = interruptMask;
		return prevInterruptMask;
	}

	uint32 OSEnableInterrupts()
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		uint32 prevInterruptMask = hCPU->coreInterruptMask;
		OSRestoreInterrupts(1);
		return prevInterruptMask;
	}

	bool IsSchedulerLockInitialized() noexcept
	{
		return s_schedulerLock.IsInitialized();
	}

	void InitializeSchedulerLock()
	{
		s_schedulerLock.Initialize();
		cafeExportRegisterFunc(__OSLockSchedulerExport, "coreinit", "__OSLockScheduler", LogType::Placeholder);
		cafeExportRegisterFunc(__OSUnlockSchedulerExport, "coreinit", "__OSUnlockScheduler", LogType::Placeholder);

		cafeExportRegister("coreinit", OSDisableInterrupts, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSEnableInterrupts, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSRestoreInterrupts, LogType::CoreinitThread);
	}
};
