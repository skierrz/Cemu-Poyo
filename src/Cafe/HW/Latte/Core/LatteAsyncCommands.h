#pragma once

#include "Cafe/HW/Latte/Core/LatteCacheInvalidatePolicy.h"

struct LatteSurfaceCopyParam;
struct LatteSurfaceCopyRect;

void LatteAsyncCommands_queueForceTextureReadback(MPTR physAddr, MPTR mipAddr, uint32 swizzle, sint32 format, sint32 width, sint32 height, sint32 depth, uint32 pitch, uint32 slice, sint32 dim, Latte::E_HWTILEMODE tilemode, sint32 aa, sint32 level);
void LatteAsyncCommand_queueTextureCopy(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect);
void LatteAsyncCommands_queueDeleteShader(uint64 shaderBaseHash, uint64 shaderAuxHash, LatteConst::ShaderType shaderType);
void LatteAsyncCommands_waitUntilAllProcessed();

// Synchronously flushes and invalidates Latte texture, buffer, and index caches on the
// Latte GPU thread after bulk guest MEM2 rewrites such as Rollback::RestoreBaseSnapshot (#323).
// Returns true if completed on the Latte thread, false if Latte is inactive or timed out.
bool LatteAsyncCommands_invalidateGpuCachesSync(uint32_t timeoutMs = 2000u);

void LatteAsyncCommands_checkAndExecute();
