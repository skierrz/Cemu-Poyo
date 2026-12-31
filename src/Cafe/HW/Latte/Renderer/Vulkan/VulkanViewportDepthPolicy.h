#pragma once

// Pure C++20 policy and exact affine Z-range emulation math for Vulkan devices
// that do not support VK_EXT_depth_range_unrestricted (notably Intel Arc / Iris Xe /
// UHD Windows Vulkan drivers).
//
// Keeps vkCmdSetViewport minDepth/maxDepth strictly within [0.0, 1.0] to satisfy
// VUID-VkViewport-minDepth-01234 and VUID-VkViewport-maxDepth-01235, while
// applying the exact affine viewport Z transform in VS/GS SET_POSITION when
// guest nearZ or farZ falls outside [0.0, 1.0].

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace VulkanViewportDepthPolicy
{
	struct ViewportDepthTransform
	{
		float vkMinDepth = 0.0f;
		float vkMaxDepth = 1.0f;
		float shaderZScale = 1.0f;
		float shaderZOffset = 0.0f;
		bool emulatedInShader = false;
	};

	// Matches LatteRenderTarget_updateViewport() conversion from PA_CL_VPORT_ZSCALE
	// and PA_CL_VPORT_ZOFFSET under OpenGL (-1..1, halfZ=false) or DX (0..1, halfZ=true).
	inline void ComputeNearFarFromRegisters(
		float zScale,
		float zOffset,
		bool halfZ,
		float& outNearZ,
		float& outFarZ) noexcept
	{
		outFarZ = zScale + zOffset;
		outNearZ = halfZ ? zOffset : (zOffset - zScale);
	}

	inline bool IsDepthRangeWithinUnitInterval(float nearZ, float farZ) noexcept
	{
		return std::isfinite(nearZ) && std::isfinite(farZ) &&
		       nearZ >= 0.0f && nearZ <= 1.0f &&
		       farZ >= 0.0f && farZ <= 1.0f;
	}

	inline bool IsViewportDepthRangeOutOfRange(float nearZ, float farZ) noexcept
	{
		return std::isfinite(nearZ) && std::isfinite(farZ) &&
		       !IsDepthRangeWithinUnitInterval(nearZ, farZ);
	}

	// Resolves Vulkan viewport [minDepth, maxDepth] and shader affine Z uniform
	// vec2(scale, offset) so:
	// - Devices with VK_EXT_depth_range_unrestricted pass nearZ/farZ directly with
	//   identity shader transform (1.0, 0.0).
	// - Devices without VK_EXT_depth_range_unrestricted ALWAYS keep vkMinDepth and
	//   vkMaxDepth within [0.0, 1.0]:
	//   * In-range [nearZ, farZ] (including reversed [1.0, 0.0]) stays in hardware
	//     with identity shader transform (1.0, 0.0).
	//   * Out-of-range [nearZ, farZ] sets hardware viewport to [0.0, 1.0] and
	//     emulates z' = z * (farZ - nearZ) + nearZ * w in VS/GS SET_POSITION.
	inline ViewportDepthTransform ComputeViewportDepthRangeTransform(
		float nearZ,
		float farZ,
		bool hasDepthRangeUnrestricted) noexcept
	{
		ViewportDepthTransform out{};
		if (hasDepthRangeUnrestricted)
		{
			out.vkMinDepth = nearZ;
			out.vkMaxDepth = farZ;
			out.shaderZScale = 1.0f;
			out.shaderZOffset = 0.0f;
			out.emulatedInShader = false;
			return out;
		}

		if (!std::isfinite(nearZ) || !std::isfinite(farZ))
		{
			out.vkMinDepth = 0.0f;
			out.vkMaxDepth = 1.0f;
			out.shaderZScale = 1.0f;
			out.shaderZOffset = 0.0f;
			out.emulatedInShader = false;
			return out;
		}

		if (IsDepthRangeWithinUnitInterval(nearZ, farZ))
		{
			out.vkMinDepth = nearZ;
			out.vkMaxDepth = farZ;
			out.shaderZScale = 1.0f;
			out.shaderZOffset = 0.0f;
			out.emulatedInShader = false;
			return out;
		}

		out.vkMinDepth = 0.0f;
		out.vkMaxDepth = 1.0f;
		out.shaderZScale = farZ - nearZ;
		out.shaderZOffset = nearZ;
		out.emulatedInShader = true;
		return out;
	}

	// When emulating out-of-range depth in VS/GS before rasterization, post-transform
	// clip Z can intentionally fall in [nearZ, 0) or (1, farZ] for vertices that were
	// inside [0, 1] pre-viewport. Disabling VK_EXT_depth_clip_enable on those draws
	// (while keeping rasterizer.depthClampEnable = VK_TRUE) prevents hardware Z-clip
	// from discarding valid depth-biased shields/projectiles/skyboxes and clamps them
	// to [0.0, 1.0] identically to fixed-point depth hardware.
	inline bool ComputeEffectiveDepthClipEnable(
		bool guestZClipEnable,
		bool hasDepthRangeUnrestricted,
		float nearZ,
		float farZ) noexcept
	{
		if (hasDepthRangeUnrestricted)
			return guestZClipEnable;
		if (IsViewportDepthRangeOutOfRange(nearZ, farZ))
			return false;
		return guestZClipEnable;
	}

	inline constexpr bool ShouldEmitViewportDepthRangeUniform(
		bool isVertexOrGeometryStage,
		bool isVertexStageWithGeometryShader,
		bool emulateUnrestrictedDepthRange) noexcept
	{
		return emulateUnrestrictedDepthRange && isVertexOrGeometryStage && !isVertexStageWithGeometryShader;
	}

	// Evaluates the final post-viewport clamped fragment depth produced by the
	// emulated shader SET_POSITION + [vkMinDepth, vkMaxDepth] viewport + depthClampEnable=VK_TRUE.
	inline float EvaluateEmulatedFragmentDepth(
		float rawClipZ,
		float clipW,
		bool halfZ,
		const ViewportDepthTransform& xf) noexcept
	{
		float z = halfZ ? rawClipZ : ((rawClipZ + clipW) * 0.5f);
		z = z * xf.shaderZScale + xf.shaderZOffset * clipW;
		const float zNdc = z / clipW;
		const float zViewport = (xf.vkMaxDepth - xf.vkMinDepth) * zNdc + xf.vkMinDepth;
		return std::clamp(zViewport, 0.0f, 1.0f);
	}

	// Evaluates the reference hardware fragment depth with VK_EXT_depth_range_unrestricted
	// and fixed-point UNORM depth attachment clamping to [0.0, 1.0].
	inline float EvaluateHardwareReferenceFragmentDepth(
		float rawClipZ,
		float clipW,
		bool halfZ,
		float nearZ,
		float farZ) noexcept
	{
		const float z = halfZ ? rawClipZ : ((rawClipZ + clipW) * 0.5f);
		const float zNdc = z / clipW;
		const float zViewport = (farZ - nearZ) * zNdc + nearZ;
		return std::clamp(zViewport, 0.0f, 1.0f);
	}
} // namespace VulkanViewportDepthPolicy
