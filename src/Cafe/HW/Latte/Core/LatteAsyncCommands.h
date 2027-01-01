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

// Synchronously waits until LatteThread has completed all previously popped PM4 packets
// (including free-running indirect command buffers, IT_MEM_WRITE, IT_EVENT_WRITE_EOP, and any
// in-flight LatteTiming_HandleTimedVsync() call) and reached the top-level empty-ringbuffer
// idle point in LatteCP_readU32Deprc(). Returns true if acknowledged by LatteThread, false if
// LatteThread is inactive or timed out.
bool LatteAsyncCommands_waitCommandProcessorIdleSync(uint32_t timeoutMs = 2000u);

// Called ONLY from the top-level empty-ringbuffer idle point in LatteCP_readU32Deprc(),
// strictly after LatteTiming_HandleTimedVsync() and LatteAsyncCommands_checkAndExecute().
void LatteAsyncCommands_notifyCommandProcessorIdle() noexcept;

// Requests a non-blocking re-present of the last TV frame + ImGui overlay on the Latte GPU thread
// when PPC execution is paused or slow-stepping (e.g. replay pause / 0.25x-0.5x playback).
void LatteAsyncCommands_requestOverlayRepaint() noexcept;

// Clears the cached TV scanbuffer descriptor on the Latte GPU thread (title stop / replay disengage).
void LatteAsyncCommands_requestResetLastTvFrame() noexcept;

// Synchronously drains VulkanClipReadbackRing on the Latte GPU thread so all in-flight clip
// readback frames complete GPU fence waits and submit to ClipRecorder before segment close.
bool LatteAsyncCommands_flushClipReadbackSync(uint32_t timeoutMs = 2000u);

void LatteAsyncCommands_checkAndExecute();
