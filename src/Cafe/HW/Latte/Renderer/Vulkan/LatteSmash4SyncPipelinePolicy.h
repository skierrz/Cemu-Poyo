#pragma once

// Pure C++17 sync pipeline compilation policy for GPU StreamOut and Smash 4
// persistent one-shot offscreen color RTT bakes (zero Vulkan/Metal/Cemu runtime
// dependencies so standalone unit tests can include and verify it directly).

#include <cstdint>

namespace LatteSmash4SyncPipelinePolicy
{
	inline constexpr uint32_t kMaxOffscreenRttExtent = 1024u;
	inline constexpr uint32_t kDrcWidth = 854u;
	inline constexpr uint32_t kDrcHeight = 480u;
	inline constexpr uint32_t kPersistentQuadMaxIndices = 6u;

	inline constexpr bool IsSmash4SyncPipelineRequired(
		uint32_t vgtStrmoutEn,
		bool isSmash4,
		uint32_t numColorBuffers,
		uint32_t fboWidth,
		uint32_t fboHeight,
		bool hasDepthBuffer,
		bool zEnable,
		uint32_t numIndices,
		bool forceSyncWindow,
		bool hasFloatColorBuffer = false) noexcept
	{
		// GPU StreamOut (transform feedback) must never async-skip: skipping a
		// streamout drawcall leaves vertex/skinning buffers unpopulated and can
		// desynchronize mmVGT_STRMOUT_BUFFER_OFFSET_X.
		if (vgtStrmoutEn != 0u)
			return true;

		if (!isSmash4)
			return false;

		// 2D persistent quad bake with depth attachment bound but depth test disabled
		// (matches the Tekken Tag Tournament 2 persistent texture bake heuristic).
		if (numIndices <= kPersistentQuadMaxIndices && hasDepthBuffer && !zEnable)
			return true;

		// Smash 4 non-depth floating-point HDR passes (e.g. R11_G11_B10_FLOAT /
		// R16_G16_B16_A16_FLOAT fullscreen bloom extract, blur pyramid, and HDR
		// resolve passes at any resolution including 1080p/720p or upscaled packs):
		// compile synchronously on cold load so first-frame bloom passes cannot
		// async-skip into whiteout, while keeping depth-attached 3D gameplay async.
		if (hasFloatColorBuffer && numColorBuffers > 0u &&
			fboWidth > 0u && fboHeight > 0u && !hasDepthBuffer)
			return true;

		// Smash 4 one-shot offscreen color RTT bakes (<= 1024x1024, strictly excluding
		// TV 1280x720 / 1920x1080, DRC 854x480, and depth-only shadow maps): compile
		// synchronously when depth is absent, depth test is disabled, or a bounded
		// scene-load / Mii bake window is active.
		const bool isOffscreenColorRtt =
			numColorBuffers > 0u &&
			fboWidth > 0u && fboHeight > 0u &&
			fboWidth <= kMaxOffscreenRttExtent && fboHeight <= kMaxOffscreenRttExtent &&
			!(fboWidth == kDrcWidth && fboHeight == kDrcHeight);

		if (isOffscreenColorRtt && (!hasDepthBuffer || !zEnable || forceSyncWindow))
			return true;

		return false;
	}
} // namespace LatteSmash4SyncPipelinePolicy
