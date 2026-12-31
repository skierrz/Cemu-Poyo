#pragma once

#include <atomic>
#include <cstdint>

namespace Rollback
{
	// RAII scope guard that freezes rollback active state across BaseSnapshot
	// capture/restore so LatteThread and host VSync timers cannot fire
	// LatteTiming_signalVsync() or TCLGPUNotifyNewRetirementTimestamp() concurrently
	// with GPU drain, IPC quiesce, bulk guest RAM restore, or GPU cache invalidation.
	//
	// If the caller started with active == false:
	//   - Constructor stores active = true (seq_cst).
	//   - Commit() disarms the rollback-on-exit path so active stays true on success.
	//   - Any early return or exception before Commit() invokes onRestoreInactive()
	//     (e.g. PPCTimer_syncFromVirtualCycles) and restores active = false (seq_cst).
	// If the caller started with active == true:
	//   - active remains true on both success and failure.
	template <typename RestoreInactiveFn>
	class ScopedBaseRestoreActiveFreeze
	{
	public:
		ScopedBaseRestoreActiveFreeze(std::atomic<bool>& activeFlag,
		                              bool wasActive,
		                              RestoreInactiveFn onRestoreInactive) noexcept
			: m_activeFlag(activeFlag),
			  m_restoreInactiveOnExit(!wasActive),
			  m_onRestoreInactive(static_cast<RestoreInactiveFn&&>(onRestoreInactive))
		{
			if (!wasActive)
				m_activeFlag.store(true, std::memory_order_seq_cst);
		}

		~ScopedBaseRestoreActiveFreeze() noexcept
		{
			if (m_restoreInactiveOnExit)
			{
				m_onRestoreInactive();
				m_activeFlag.store(false, std::memory_order_seq_cst);
			}
		}

		ScopedBaseRestoreActiveFreeze(const ScopedBaseRestoreActiveFreeze&) = delete;
		ScopedBaseRestoreActiveFreeze& operator=(const ScopedBaseRestoreActiveFreeze&) = delete;

		void Commit() noexcept
		{
			m_restoreInactiveOnExit = false;
		}

		bool WillRestoreInactiveOnExit() const noexcept
		{
			return m_restoreInactiveOnExit;
		}

	private:
		std::atomic<bool>& m_activeFlag;
		bool m_restoreInactiveOnExit = false;
		RestoreInactiveFn m_onRestoreInactive;
	};

	// Ordering stages for BaseSnapshot restore; used by both production comments and
	// standalone CTest invariant checks to guarantee VSync freeze + full Match 2+
	// LatteCP drain happen strictly before guest RAM rewind.
	enum class BaseRestorePhase : uint8_t
	{
		FreezeActive = 0,
		DrainHostVsync = 1,
		WaitTclGpuIdle = 2,
		DrainLatteCpIdleFence = 3,
		QuiesceIpc = 4,
		RestoreBaseRam = 5,
		InvalidateGpuCaches = 6,
		CommitAndRestoreHle = 7,
	};

	inline constexpr bool IsValidBaseRestorePhaseOrder(
		uint8_t freezeStep,
		uint8_t hostVsyncStep,
		uint8_t tclWaitStep,
		uint8_t cpIdleStep,
		uint8_t ipcQuiesceStep,
		uint8_t ramRestoreStep,
		uint8_t gpuInvStep,
		uint8_t commitHleStep) noexcept
	{
		return freezeStep < hostVsyncStep &&
		       hostVsyncStep < tclWaitStep &&
		       tclWaitStep < cpIdleStep &&
		       cpIdleStep < ipcQuiesceStep &&
		       ipcQuiesceStep < ramRestoreStep &&
		       ramRestoreStep < gpuInvStep &&
		       gpuInvStep < commitHleStep;
	}
}
