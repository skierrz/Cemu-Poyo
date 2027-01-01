#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteAsyncCommands.h"
#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Core/LatteIndices.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteSurfaceCopy.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"

#include <atomic>
#include <chrono>
#include <thread>

void LatteThread_Exit();
void LatteRenderTarget_RePresentLastTvFrame();
void LatteRenderTarget_ResetLastTvFrame();

SlimRWLock swl_gpuAsyncCommands;

typedef struct  
{
	uint32 type;
	union
	{
		struct
		{
			MPTR physAddr;
			MPTR mipAddr;
			uint32 swizzle;
			sint32 format;
			sint32 width;
			sint32 height;
			sint32 depth;
			uint32 pitch;
			uint32 slice;
			sint32 dim;
			Latte::E_HWTILEMODE tilemode;
			sint32 aa;
			sint32 level;
		}forceTextureReadback;

		struct
		{
			uint64 shaderBaseHash; 
			uint64 shaderAuxHash; 
			LatteConst::ShaderType shaderType;
		}deleteShader;

		struct
		{
			LatteSurfaceCopyParam src;
			LatteSurfaceCopyParam dst;
			LatteSurfaceCopyRect rect;
		}textureCopy;
	};
}LatteAsyncCommand_t;

#define ASYNC_CMD_FORCE_TEXTURE_READBACK		1
#define ASYNC_CMD_DELETE_SHADER					2
#define ASYNC_CMD_TEXTURE_COPY					3
#define ASYNC_CMD_INVALIDATE_GPU_CACHES			4

std::queue<LatteAsyncCommand_t> LatteAsyncCommandQueue;
std::atomic<uint64_t> s_gpuCacheInvalidateQueuedGen{ 0u };
std::atomic<uint64_t> s_gpuCacheInvalidateCompletedGen{ 0u };
std::atomic<uint64_t> s_cpIdleFenceRequestedGen{ 0u };
std::atomic<uint64_t> s_cpIdleFenceCompletedGen{ 0u };
std::atomic<uint64_t> s_overlayRepaintRequestedGen{ 0u };
std::atomic<uint64_t> s_overlayRepaintCompletedGen{ 0u };
std::atomic<uint64_t> s_resetLastTvRequestedGen{ 0u };
std::atomic<uint64_t> s_resetLastTvCompletedGen{ 0u };
std::atomic<uint64_t> s_flushClipReadbackRequestedGen{ 0u };
std::atomic<uint64_t> s_flushClipReadbackCompletedGen{ 0u };

void LatteAsyncCommands_queueForceTextureReadback(MPTR physAddr, MPTR mipAddr, uint32 swizzle, sint32 format, sint32 width, sint32 height, sint32 depth, uint32 pitch, uint32 slice, sint32 dim, Latte::E_HWTILEMODE tilemode, sint32 aa, sint32 level)
{
	LatteAsyncCommand_t asyncCommand = {};
	// setup command
	asyncCommand.type = ASYNC_CMD_FORCE_TEXTURE_READBACK;
	
	asyncCommand.forceTextureReadback.physAddr = physAddr;
	asyncCommand.forceTextureReadback.mipAddr = mipAddr;
	asyncCommand.forceTextureReadback.swizzle = swizzle;
	asyncCommand.forceTextureReadback.format = format;
	asyncCommand.forceTextureReadback.width = width;
	asyncCommand.forceTextureReadback.height = height;
	asyncCommand.forceTextureReadback.depth = depth;
	asyncCommand.forceTextureReadback.pitch = pitch;
	asyncCommand.forceTextureReadback.slice = slice;
	asyncCommand.forceTextureReadback.dim = dim;
	asyncCommand.forceTextureReadback.tilemode = tilemode;
	asyncCommand.forceTextureReadback.aa = aa;
	asyncCommand.forceTextureReadback.level = level;
	swl_gpuAsyncCommands.LockWrite();
	LatteAsyncCommandQueue.push(asyncCommand);
	swl_gpuAsyncCommands.UnlockWrite();
}

void LatteAsyncCommands_queueDeleteShader(uint64 shaderBaseHash, uint64 shaderAuxHash, LatteConst::ShaderType shaderType)
{
	LatteAsyncCommand_t asyncCommand = {};
	// setup command
	asyncCommand.type = ASYNC_CMD_DELETE_SHADER;

	asyncCommand.deleteShader.shaderBaseHash = shaderBaseHash;
	asyncCommand.deleteShader.shaderAuxHash = shaderAuxHash;
	asyncCommand.deleteShader.shaderType = shaderType;

	swl_gpuAsyncCommands.LockWrite();
	LatteAsyncCommandQueue.push(asyncCommand);
	swl_gpuAsyncCommands.UnlockWrite();
}

void LatteAsyncCommand_queueTextureCopy(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect)
{
	LatteAsyncCommand_t asyncCommand = {};
	// setup command
	asyncCommand.type = ASYNC_CMD_TEXTURE_COPY;
	asyncCommand.textureCopy.src = src;
	asyncCommand.textureCopy.dst = dst;
	asyncCommand.textureCopy.rect = rect;

	swl_gpuAsyncCommands.LockWrite();
	LatteAsyncCommandQueue.push(asyncCommand);
	swl_gpuAsyncCommands.UnlockWrite();
}

void LatteAsyncCommands_waitUntilAllProcessed()
{
	while (LatteAsyncCommandQueue.empty() == false)
	{
		_mm_pause();
	}
}

bool LatteAsyncCommands_invalidateGpuCachesSync(uint32_t timeoutMs)
{
	if (!Latte_IsGpuThreadActive())
		return false;

	LatteAsyncCommand_t asyncCommand = {};
	asyncCommand.type = ASYNC_CMD_INVALIDATE_GPU_CACHES;

	uint64_t targetGen = 0u;
	swl_gpuAsyncCommands.LockWrite();
	targetGen = s_gpuCacheInvalidateQueuedGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	LatteAsyncCommandQueue.push(asyncCommand);
	swl_gpuAsyncCommands.UnlockWrite();

	const auto t0 = std::chrono::steady_clock::now();
	uint32_t spins = 0u;
	while (true)
	{
		const uint64_t completedGen = s_gpuCacheInvalidateCompletedGen.load(std::memory_order_acquire);
		const uint64_t elapsedMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count());
		if (!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(
		        completedGen, targetGen, Latte_IsGpuThreadActive(), elapsedMs, timeoutMs))
		{
			return completedGen >= targetGen;
		}
		if (++spins < 4000u)
			_mm_pause();
		else if (spins < 6000u)
			std::this_thread::yield();
		else
			std::this_thread::sleep_for(std::chrono::microseconds(100));
	}
}

bool LatteAsyncCommands_waitCommandProcessorIdleSync(uint32_t timeoutMs)
{
	if (!Latte_IsGpuThreadActive())
		return false;

	const uint64_t targetGen = s_cpIdleFenceRequestedGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	const auto t0 = std::chrono::steady_clock::now();
	uint32_t spins = 0u;
	while (true)
	{
		const uint64_t completedGen = s_cpIdleFenceCompletedGen.load(std::memory_order_acquire);
		const uint64_t elapsedMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count());
		if (!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(
		        completedGen, targetGen, Latte_IsGpuThreadActive(), elapsedMs, timeoutMs))
		{
			return completedGen >= targetGen;
		}
		if (++spins < 4000u)
			_mm_pause();
		else if (spins < 6000u)
			std::this_thread::yield();
		else
			std::this_thread::sleep_for(std::chrono::microseconds(50));
	}
}

void LatteAsyncCommands_notifyCommandProcessorIdle() noexcept
{
	const uint64_t req = s_cpIdleFenceRequestedGen.load(std::memory_order_acquire);
	const uint64_t done = s_cpIdleFenceCompletedGen.load(std::memory_order_relaxed);
	if (req != done)
		s_cpIdleFenceCompletedGen.store(req, std::memory_order_release);
}

void LatteAsyncCommands_requestOverlayRepaint() noexcept
{
	s_overlayRepaintRequestedGen.fetch_add(1u, std::memory_order_release);
}

void LatteAsyncCommands_requestResetLastTvFrame() noexcept
{
	s_resetLastTvRequestedGen.fetch_add(1u, std::memory_order_release);
}

bool LatteAsyncCommands_flushClipReadbackSync(uint32_t timeoutMs)
{
	if (!Latte_IsGpuThreadActive())
		return false;

	const uint64_t targetGen = s_flushClipReadbackRequestedGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	const auto t0 = std::chrono::steady_clock::now();
	uint32_t spins = 0u;
	while (true)
	{
		const uint64_t completedGen = s_flushClipReadbackCompletedGen.load(std::memory_order_acquire);
		const uint64_t elapsedMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count());
		if (!LatteAsyncCommands_shouldContinueGpuCacheInvalidateWait(
		        completedGen, targetGen, Latte_IsGpuThreadActive(), elapsedMs, timeoutMs))
		{
			return completedGen >= targetGen;
		}
		if (++spins < 4000u)
			_mm_pause();
		else if (spins < 6000u)
			std::this_thread::yield();
		else
			std::this_thread::sleep_for(std::chrono::microseconds(50));
	}
}

/*
 * Called by the GPU command processor frequently
 */
void LatteAsyncCommands_checkAndExecute()
{
	// quick check if queue is empty (requires no lock)
	if (Latte_GetStopSignal())
		LatteThread_Exit();
	const uint64_t reqResetTv = s_resetLastTvRequestedGen.load(std::memory_order_acquire);
	const uint64_t doneResetTv = s_resetLastTvCompletedGen.load(std::memory_order_acquire);
	if (reqResetTv != doneResetTv)
	{
		s_resetLastTvCompletedGen.store(reqResetTv, std::memory_order_release);
		LatteRenderTarget_ResetLastTvFrame();
	}
	const uint64_t reqClipFlush = s_flushClipReadbackRequestedGen.load(std::memory_order_acquire);
	const uint64_t doneClipFlush = s_flushClipReadbackCompletedGen.load(std::memory_order_acquire);
	if (reqClipFlush != doneClipFlush)
	{
		if (g_renderer)
			g_renderer->FlushClipReadback();
		s_flushClipReadbackCompletedGen.store(reqClipFlush, std::memory_order_release);
	}
	const uint64_t reqRepaint = s_overlayRepaintRequestedGen.load(std::memory_order_acquire);
	const uint64_t doneRepaint = s_overlayRepaintCompletedGen.load(std::memory_order_acquire);
	if (reqRepaint != doneRepaint)
	{
		s_overlayRepaintCompletedGen.store(reqRepaint, std::memory_order_release);
		LatteRenderTarget_RePresentLastTvFrame();
	}
	if (LatteAsyncCommandQueue.empty() &&
	    s_gpuCacheInvalidateQueuedGen.load(std::memory_order_acquire) ==
	    s_gpuCacheInvalidateCompletedGen.load(std::memory_order_acquire))
		return;
	swl_gpuAsyncCommands.LockWrite();
	while (LatteAsyncCommandQueue.empty() == false)
	{
		// get first command in queue
		LatteAsyncCommand_t asyncCommand = LatteAsyncCommandQueue.front();
		swl_gpuAsyncCommands.UnlockWrite();
		if (asyncCommand.type == ASYNC_CMD_FORCE_TEXTURE_READBACK)
		{
			cemu_assert_debug(asyncCommand.forceTextureReadback.level == 0); // implement mip swizzle and verify
			LatteTextureView* textureView = LatteTC_GetTextureSliceViewOrTryCreate(asyncCommand.forceTextureReadback.physAddr, asyncCommand.forceTextureReadback.mipAddr, (Latte::E_GX2SURFFMT)asyncCommand.forceTextureReadback.format, asyncCommand.forceTextureReadback.tilemode, asyncCommand.forceTextureReadback.width, asyncCommand.forceTextureReadback.height, asyncCommand.forceTextureReadback.depth, asyncCommand.forceTextureReadback.pitch, 0, asyncCommand.forceTextureReadback.slice, asyncCommand.forceTextureReadback.level);
			if (textureView != nullptr)
			{
				LatteTexture_UpdateDataToLatest(textureView->baseTexture);
				// start transfer
				LatteTextureReadback_StartTransfer(textureView);
				// wait until finished
				LatteTextureReadback_UpdateFinishedTransfers(true);
			}
			else
			{
				cemuLog_logDebug(LogType::Force, "Texture not found for readback");
			}
		}
		else if (asyncCommand.type == ASYNC_CMD_DELETE_SHADER)
		{
			LatteSHRC_RemoveFromCacheByHash(asyncCommand.deleteShader.shaderBaseHash, asyncCommand.deleteShader.shaderAuxHash, asyncCommand.deleteShader.shaderType);
		}
		else if (asyncCommand.type == ASYNC_CMD_TEXTURE_COPY)
		{
			LatteSurfaceCopy_copySurfaceNew(asyncCommand.textureCopy.src, asyncCommand.textureCopy.dst, asyncCommand.textureCopy.rect);
		}
		else if (asyncCommand.type == ASYNC_CMD_INVALIDATE_GPU_CACHES)
		{
			// Drain all submitted prior-scene GPU work before tearing down cached textures,
			// render targets, FBOs, vertex/uniform buffers, and index buffers (#323).
			if (g_renderer)
				g_renderer->Flush(true);
			LatteBufferCache_processDCFlushQueue();
			LatteBufferCache_processDeallocations();
			LatteBufferCache_UnloadAll();
			LatteIndices_invalidateAll();
			LatteRenderTarget_ResetLastTvFrame();
			LatteTC_UnloadAllTextures();
			if (g_renderer)
				g_renderer->InvalidateTextureDescriptorCaches();
			s_gpuCacheInvalidateCompletedGen.fetch_add(1u, std::memory_order_release);
		}
		else
		{
			cemu_assert_unimplemented();
		}
		swl_gpuAsyncCommands.LockWrite();
		LatteAsyncCommandQueue.pop();
	}
	swl_gpuAsyncCommands.UnlockWrite();
}
