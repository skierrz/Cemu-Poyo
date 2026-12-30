#pragma once

#include <cstdint>
#include <utility>
#include <vector>

namespace PoyoBridge
{
	struct GuestHookContext;
}

namespace Smash4AudioRollback
{
	// Verify USA v304 NUSound2 hook sig4s and register PoyoBridge hooks (called once on title load).
	void ArmHooks() noexcept;

	// Unregister hooks and reset state on title shutdown.
	void Shutdown() noexcept;

	// Fast lock-free check used on hot paths (Rollback.cpp AX pause / CoW restore / audio hooks).
	bool IsActive() noexcept;

	// Match lifecycle (invoked by Rollback.cpp via OnlinePlugin).
	void OnMatchBegin(bool isGameplayMode, bool isFullRamVerify, uint32_t axIstThreadVa) noexcept;
	void OnMatchEnd() noexcept;
	void OnBaseSnapshotRestored() noexcept;
	void OnBeforeRestore(int32_t targetFrame) noexcept;
	void OnFrameBegin(int32_t frame, bool isResim) noexcept;
	void OnFrameEnd(int32_t frame, bool isResim) noexcept;
	void OnConfirmedFrame(int32_t confirmedFrame) noexcept;
	void OnMatchResultConfirmed() noexcept;

	// Drain mispredicted SFX stop queue on a live guest fiber (called at top of HookMainLoopSeam).
	void DrainPendingStops(PoyoBridge::GuestHookContext& ctx) noexcept;

	// Marks nested host->guest audio control calls (e.g. SoundMgr volume sync) as internal so
	// rollback-free audio handle bind/release hooks do not record synthetic refcount deltas.
	void EnterInternalCall() noexcept;
	void LeaveInternalCall() noexcept;

	// Match-end rollback-free audio counters captured once inside OnMatchEnd().
	struct AudioMatchTelemetry
	{
		bool valid = false;
		uint64_t plays = 0u;
		uint64_t bgmDefers = 0u;
		uint64_t ringUnderruns = 0u;
		uint64_t leakedPins = 0u;
	};
	bool GetLastMatchTelemetry(AudioMatchTelemetry& out) noexcept;

	// Collect excluded audio RAM spans and guest OSThread_t VAs for Rollback.cpp CoW exclusion.
	void CollectExcludedRam(std::vector<std::pair<uint32_t, uint32_t>>& pageExcludedOut,
	                        std::vector<std::pair<uint32_t, uint32_t>>& subPagePreservedOut);
	void CollectExcludedThreads(std::vector<uint32_t>& threadGuestVasOut);
	size_t CopyExcludedRawSpans(std::pair<uint32_t, uint32_t>* outSpans, size_t maxSpans) noexcept;
} // namespace Smash4AudioRollback
