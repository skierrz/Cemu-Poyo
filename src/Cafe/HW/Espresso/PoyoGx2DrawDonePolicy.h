#pragma once

// Pure C++17 synchronization policy for GX2DrawDone() while deterministic
// rollback virtual-clock mode is active (zero Cemu/Poyo runtime dependencies
// so standalone unit tests can include and verify every branch directly).
//
// When Rollback::IsActive() is true (including between RestoreBaseSnapshot()
// and EngageGameplayMatchRollback() during BattleLoad), TCLSubmitRetireMarker()
// immediately updates the guest gpuRetireMarker on the CPU thread to keep
// guest RAM deterministic and submits a host-only monotonic EOP marker to the
// async Latte GPU thread. Without draining that host GPU marker on GX2DrawDone(),
// guest code that calls GX2DrawDone() before overwriting a shared uniform block
// or freeing temporary texture/vertex buffers (such as Smash 4's FFL shader draw
// callback at 0x0341B144 / 0x0341B2D8 and FFLInitCharModelGPUStep temp buffer
// free at 0x03419AF8) races ahead of the Latte GPU thread and corrupts Mii face
// masks on both Vulkan and OpenGL.

namespace PoyoGx2DrawDonePolicy
{
	inline constexpr bool ShouldDrainHostGpuOnGx2DrawDone(
		bool rollbackActive,
		bool rollbackResimulating,
		bool gpuThreadActive) noexcept
	{
		return rollbackActive && !rollbackResimulating && gpuThreadActive;
	}
} // namespace PoyoGx2DrawDonePolicy
