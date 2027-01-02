#pragma once

// Pure C++20 policy helpers for Vulkan swapchain surface format selection and
// decoupled offscreen present copy-vs-blit format safety.
//
// Prevents BGRA <-> RGBA channel swaps (red/blue inversion) under Wine/Gamescope
// or composite window systems when swapchain surface formats differ from
// B8G8R8A8_UNORM or change across swapchain recreation.

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace VulkanSwapchainFormatPolicy
{
	enum class PresentVSyncMode : uint8_t
	{
		Immediate = 0,
		FIFO = 1,
		MAILBOX = 2,
		SYNC_AND_LIMIT = 3,
	};

	struct PresentModeDecision
	{
		VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
		uint64_t maxQueued = 0;
		bool enableHostDrivenVSync = false;
		bool gamescopeDowngradedMailboxToFifo = false;
		bool missingMailbox = false;
		bool missingImmediate = false;
	};

	// Returns true when running inside a Gamescope Wayland session (Steam Deck Gaming Mode /
	// standalone gamescope) and the user has not explicitly opted out via CEMU_VK_ALLOW_GAMESCOPE_MAILBOX=1.
	// Gamescope advertises VK_PRESENT_MODE_MAILBOX_KHR, but submitting MAILBOX frames under Gamescope
	// causes frame-pacing stutter, tearing, or stuck/black presents on SteamOS.
	inline bool IsGamescopePresentWorkaroundActive(
		const char* gamescopeWaylandDisplay,
		const char* allowGamescopeMailboxEnv) noexcept
	{
		if (!gamescopeWaylandDisplay || gamescopeWaylandDisplay[0] == '\0')
			return false;
		if (allowGamescopeMailboxEnv && allowGamescopeMailboxEnv[0] != '\0' && allowGamescopeMailboxEnv[0] != '0')
			return false;
		return true;
	}

	inline PresentModeDecision ChooseSafePresentMode(
		const std::vector<VkPresentModeKHR>& modes,
		PresentVSyncMode vsyncState,
		bool forceFifo,
		bool rollback,
		bool telemetry,
		bool isForGlory,
		bool gamescopeSafeFifo) noexcept
	{
		const auto hasMode = [&](VkPresentModeKHR target) noexcept {
			return std::find(modes.cbegin(), modes.cend(), target) != modes.cend();
		};

		PresentModeDecision out{};
		out.maxQueued = 0;

		if (forceFifo)
		{
			out.mode = VK_PRESENT_MODE_FIFO_KHR;
			out.maxQueued = 1;
			return out;
		}

		if (telemetry && !rollback)
		{
			if (hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR))
			{
				out.mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
				return out;
			}
			if (!gamescopeSafeFifo && hasMode(VK_PRESENT_MODE_MAILBOX_KHR))
			{
				out.mode = VK_PRESENT_MODE_MAILBOX_KHR;
				return out;
			}
			out.mode = VK_PRESENT_MODE_FIFO_KHR;
			out.gamescopeDowngradedMailboxToFifo = gamescopeSafeFifo && hasMode(VK_PRESENT_MODE_MAILBOX_KHR);
			return out;
		}

		if (rollback)
		{
			// Live rollback keeps maxQueued=0 so presentation never stalls simulation.
			// Under Gamescope, use FIFO instead of MAILBOX/IMMEDIATE to avoid SteamOS pacing glitches and black frames.
			if (vsyncState == PresentVSyncMode::FIFO)
			{
				out.mode = VK_PRESENT_MODE_FIFO_KHR;
				return out;
			}
			if (gamescopeSafeFifo)
			{
				out.mode = VK_PRESENT_MODE_FIFO_KHR;
				out.gamescopeDowngradedMailboxToFifo = hasMode(VK_PRESENT_MODE_MAILBOX_KHR);
				return out;
			}
			if (hasMode(VK_PRESENT_MODE_MAILBOX_KHR))
			{
				out.mode = VK_PRESENT_MODE_MAILBOX_KHR;
				return out;
			}
			if (hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR))
			{
				out.mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
				return out;
			}
			out.mode = VK_PRESENT_MODE_FIFO_KHR;
			return out;
		}

		if (vsyncState == PresentVSyncMode::MAILBOX)
		{
			if (gamescopeSafeFifo)
			{
				out.mode = VK_PRESENT_MODE_FIFO_KHR;
				out.maxQueued = 1;
				out.gamescopeDowngradedMailboxToFifo = hasMode(VK_PRESENT_MODE_MAILBOX_KHR);
				return out;
			}
			if (hasMode(VK_PRESENT_MODE_MAILBOX_KHR))
			{
				out.mode = VK_PRESENT_MODE_MAILBOX_KHR;
				return out;
			}
			out.missingMailbox = true;
		}
		else if (vsyncState == PresentVSyncMode::Immediate || (isForGlory && vsyncState == PresentVSyncMode::SYNC_AND_LIMIT))
		{
			if (gamescopeSafeFifo && isForGlory)
			{
				out.mode = VK_PRESENT_MODE_FIFO_KHR;
				out.gamescopeDowngradedMailboxToFifo = hasMode(VK_PRESENT_MODE_MAILBOX_KHR);
				return out;
			}
			if (hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR))
			{
				out.mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
				return out;
			}
			if (!gamescopeSafeFifo && hasMode(VK_PRESENT_MODE_MAILBOX_KHR))
			{
				out.mode = VK_PRESENT_MODE_MAILBOX_KHR;
				return out;
			}
			if (gamescopeSafeFifo && hasMode(VK_PRESENT_MODE_MAILBOX_KHR))
			{
				out.mode = VK_PRESENT_MODE_FIFO_KHR;
				out.maxQueued = 1;
				out.gamescopeDowngradedMailboxToFifo = true;
				return out;
			}
			out.missingImmediate = true;
		}
		else if (vsyncState == PresentVSyncMode::SYNC_AND_LIMIT)
		{
			out.enableHostDrivenVSync = true;
			out.mode = VK_PRESENT_MODE_FIFO_KHR;
			return out;
		}

		out.maxQueued = 1;
		out.mode = VK_PRESENT_MODE_FIFO_KHR;
		return out;
	}

	enum class PresentTransferMode : uint8_t
	{
		Copy = 0,
		Blit = 1,
	};

	inline constexpr bool IsUnormSurfaceFormat(VkFormat format) noexcept
	{
		switch (format)
		{
		case VK_FORMAT_B8G8R8A8_UNORM:
		case VK_FORMAT_R8G8B8A8_UNORM:
		case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
		case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
		case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
		case VK_FORMAT_B8G8R8_UNORM:
		case VK_FORMAT_R8G8B8_UNORM:
		case VK_FORMAT_R5G6B5_UNORM_PACK16:
		case VK_FORMAT_B5G6R5_UNORM_PACK16:
		case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
		case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
		case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
		case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
		case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
			return true;
		default:
			return false;
		}
	}

	// Selects the best swapchain surface format in strict preference order:
	// 1. VK_FORMAT_B8G8R8A8_UNORM + VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
	// 2. VK_FORMAT_R8G8B8A8_UNORM + VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
	// 3. Any UNORM format + VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
	// 4. B8G8R8A8_UNORM or R8G8B8A8_UNORM with any offered colorSpace
	// 5. formats[0] fallback
	inline VkSurfaceFormatKHR ChoosePreferredSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& formats) noexcept
	{
		if (formats.empty())
			return { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };

		if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED)
			return { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };

		for (const auto& f : formats)
		{
			if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
				return f;
		}

		for (const auto& f : formats)
		{
			if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
				return f;
		}

		for (const auto& f : formats)
		{
			if (IsUnormSurfaceFormat(f.format) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
				return f;
		}

		for (const auto& f : formats)
		{
			if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM)
				return f;
		}

		return formats[0];
	}

	// vkCmdCopyImage performs a raw byte copy with ZERO channel swizzling or format
	// conversion. Only allow Copy when both extents and VkFormat match identically;
	// fall back to vkCmdBlitImage on any extent or format mismatch so the GPU
	// converts channels (e.g. BGRA <-> RGBA) without red/blue corruption.
	inline constexpr PresentTransferMode SelectDecoupledPresentTransferMode(
		VkExtent2D srcExtent,
		VkExtent2D dstExtent,
		VkFormat srcFormat,
		VkFormat dstFormat) noexcept
	{
		if (srcExtent.width == 0u || srcExtent.height == 0u ||
			dstExtent.width == 0u || dstExtent.height == 0u)
			return PresentTransferMode::Blit;

		if (srcExtent.width == dstExtent.width &&
			srcExtent.height == dstExtent.height &&
			srcFormat == dstFormat &&
			srcFormat != VK_FORMAT_UNDEFINED)
		{
			return PresentTransferMode::Copy;
		}
		return PresentTransferMode::Blit;
	}

	inline constexpr bool ShouldRebuildDecoupledOffscreenRing(
		VkExtent2D currentExtent,
		VkExtent2D desiredExtent,
		VkFormat currentFormat,
		VkFormat desiredFormat) noexcept
	{
		const bool extentChanged =
			desiredExtent.width > 0u && desiredExtent.height > 0u &&
			(desiredExtent.width != currentExtent.width || desiredExtent.height != currentExtent.height);
		const bool formatChanged =
			desiredFormat != VK_FORMAT_UNDEFINED && desiredFormat != currentFormat;
		return extentChanged || formatChanged;
	}

	inline const char* FormatName(VkFormat format) noexcept
	{
		switch (format)
		{
		case VK_FORMAT_UNDEFINED: return "UNDEFINED";
		case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
		case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
		case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
		case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
		case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return "A8B8G8R8_UNORM_PACK32";
		case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return "A8B8G8R8_SRGB_PACK32";
		case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10_UNORM_PACK32";
		case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10G10B10_UNORM_PACK32";
		case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
		case VK_FORMAT_R5G6B5_UNORM_PACK16: return "R5G6B5_UNORM_PACK16";
		case VK_FORMAT_B5G6R5_UNORM_PACK16: return "B5G6R5_UNORM_PACK16";
		default: return "OTHER";
		}
	}

	inline const char* ColorSpaceName(VkColorSpaceKHR colorSpace) noexcept
	{
		switch (colorSpace)
		{
		case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return "SRGB_NONLINEAR";
		case VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT: return "DISPLAY_P3_NONLINEAR";
		case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return "EXTENDED_SRGB_LINEAR";
		case VK_COLOR_SPACE_HDR10_ST2084_EXT: return "HDR10_ST2084";
		case VK_COLOR_SPACE_BT709_NONLINEAR_EXT: return "BT709_NONLINEAR";
		case VK_COLOR_SPACE_PASS_THROUGH_EXT: return "PASS_THROUGH";
		default: return "OTHER";
		}
	}
} // namespace VulkanSwapchainFormatPolicy
