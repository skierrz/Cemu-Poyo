#pragma once

#include <cstdint>

// Pure wait-termination predicate for synchronous Latte GPU cache invalidation (#323).
// Shared by LatteAsyncCommands and standalone CTest regression tests without pulling
// full Cemu precompiled headers.
inline constexpr bool LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(
	uint64_t completedGen,
	uint64_t targetGen,
	bool gpuThreadActive,
	uint64_t elapsedMs,
	uint32_t timeoutMs) noexcept
{
	if (completedGen >= targetGen)
		return false;
	if (!gpuThreadActive)
		return false;
	return elapsedMs < static_cast<uint64_t>(timeoutMs);
}
