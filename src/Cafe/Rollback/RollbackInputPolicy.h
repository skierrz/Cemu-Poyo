#pragma once

#include "input/api/GameCube/GCPadStatus.h"

#include <array>
#include <cstdint>

namespace Rollback
{
	// Resolves fallback GameCube adapter port states when no rollback GC frame input
	// or headless script is active in GameCubeAdapterDevice::SampleEffectivePorts.
	// Returns true when live host USB polling must be short-circuited.
	//
	// During networked rollback pre-Frame-0 launch (once CompleteHandshake sets
	// IsNetConnected()=true and before StepSession() delivers Frame 0), keep every
	// active GC slot connected and neutral so guest PadManager never observes an
	// HPAD unplug blackout.
	inline bool FillPreFrameZeroRollbackGcPorts(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		uint8_t netActiveSlotMask,
		uint8_t gcModeSlotMask,
		std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts) noexcept
	{
		if (!isSessionRunning && !(isNetConnected && isGameplayRollbackEligible))
			return false;

		if (isNetConnected)
		{
			const uint8_t activeGcMask = static_cast<uint8_t>(netActiveSlotMask & gcModeSlotMask);
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
			{
				if ((activeGcMask & (1u << p)) != 0u)
					outPorts[p] = GameCube::PadStatus::Neutral();
			}
		}
		return true;
	}

	// Returns true when live host KPAD channels must be suppressed during GC-mode
	// networked rollback (matching vpad.cpp) so live Pro/Classic controllers never
	// leak into guest PadManager while leaving offline gameplay and KPAD-mode online
	// play completely untouched.
	inline bool ShouldSuppressLiveKpadInRollback(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		bool isGcMode,
		bool isVirtualRollbackPro,
		bool hasRollbackInput) noexcept
	{
		if (isVirtualRollbackPro || hasRollbackInput)
			return false;
		if (!isNetConnected || !isGcMode)
			return false;
		return isSessionRunning || isGameplayRollbackEligible;
	}
} // namespace Rollback
