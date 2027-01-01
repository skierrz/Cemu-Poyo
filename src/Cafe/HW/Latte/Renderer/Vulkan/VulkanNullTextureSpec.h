#pragma once

// Pure C++20 Vulkan null-texture creation and color-clear subresource-range
// specification.
//
// Keeps VkImageCreateInfo, VkImageViewCreateInfo, and ClearColorImageRaw
// subresource-range construction in one single source of truth so standalone
// unit tests can verify Vulkan specification VUID parity (including strict
// mip/layer bounds and complete layer initialization) without a live GPU.

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace VulkanNullTextureSpec
{
	struct ClearSubresourceCoord
	{
		uint32_t sliceIndex = 0;
		uint32_t mipIndex = 0;
	};

	struct NullTexturePlan
	{
		VkImageCreateInfo imageInfo{};
		VkImageViewCreateInfo viewInfo{};
		uint32_t clearCount = 0;
		std::array<ClearSubresourceCoord, 6> clearCoords{};
	};

	// Constructs the single-subresource VkImageSubresourceRange used by
	// VulkanRenderer::ClearColorImageRaw(image, sliceIndex, mipIndex, ...).
	// Note the parameter order: sliceIndex maps to baseArrayLayer, mipIndex
	// maps to baseMipLevel.
	inline constexpr VkImageSubresourceRange BuildClearColorSubresourceRange(
		uint32_t sliceIndex,
		uint32_t mipIndex) noexcept
	{
		VkImageSubresourceRange subresourceRange{};
		subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		subresourceRange.baseMipLevel = mipIndex;
		subresourceRange.levelCount = 1u;
		subresourceRange.baseArrayLayer = sliceIndex;
		subresourceRange.layerCount = 1u;
		return subresourceRange;
	}

	// Guards VUID-VkImageViewCreateInfo-viewType-01004: VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
	// requires VkPhysicalDeviceFeatures::imageCubeArray to be enabled on the logical device.
	inline constexpr VkImageViewType ResolveNullTextureViewType(
		VkImageViewType requestedViewType,
		bool imageCubeArraySupported) noexcept
	{
		if (requestedViewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && !imageCubeArraySupported)
			return VK_IMAGE_VIEW_TYPE_CUBE;
		return requestedViewType;
	}

	// Builds the complete Vulkan image, view, and per-layer clear plan for a
	// fallback null texture used on unbound slots or dimension mismatches.
	inline constexpr NullTexturePlan BuildNullTexturePlan(
		VkImageType imageType,
		VkImageViewType requestedViewType,
		bool imageCubeArraySupported = true) noexcept
	{
		NullTexturePlan plan{};
		const VkImageViewType effectiveViewType =
			ResolveNullTextureViewType(requestedViewType, imageCubeArraySupported);

		uint32_t arrayLayers = 1u;
		VkImageCreateInfo& imageInfo = plan.imageInfo;
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		if (imageType == VK_IMAGE_TYPE_1D)
		{
			imageInfo.extent.width = 4u;
			imageInfo.extent.height = 1u;
			imageInfo.extent.depth = 1u;
		}
		else if (imageType == VK_IMAGE_TYPE_2D)
		{
			imageInfo.extent.width = 4u;
			imageInfo.extent.height = 4u;
			imageInfo.extent.depth = 1u;
			if (effectiveViewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ||
				effectiveViewType == VK_IMAGE_VIEW_TYPE_CUBE)
			{
				imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
				arrayLayers = 6u;
			}
		}
		else if (imageType == VK_IMAGE_TYPE_3D)
		{
			imageInfo.extent.width = 4u;
			imageInfo.extent.height = 4u;
			imageInfo.extent.depth = 1u;
		}

		imageInfo.mipLevels = 1u;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
			VK_IMAGE_USAGE_TRANSFER_DST_BIT |
			VK_IMAGE_USAGE_SAMPLED_BIT;
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.arrayLayers = arrayLayers;
		imageInfo.imageType = imageType;
		imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;

		VkImageViewCreateInfo& viewInfo = plan.viewInfo;
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.viewType = effectiveViewType;
		viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		viewInfo.subresourceRange.baseMipLevel = 0u;
		viewInfo.subresourceRange.levelCount = 1u;
		viewInfo.subresourceRange.baseArrayLayer = 0u;
		viewInfo.subresourceRange.layerCount = arrayLayers;

		plan.clearCount = arrayLayers;
		for (uint32_t layer = 0u; layer < arrayLayers && layer < plan.clearCoords.size(); ++layer)
		{
			plan.clearCoords[layer] = ClearSubresourceCoord{ layer, 0u };
		}

		return plan;
	}

	// Validates a NullTexturePlan against core Vulkan image, image-view, and
	// vkCmdClearColorImage / VkImageSubresourceRange VUIDs.
	inline bool ValidateNullTexturePlan(
		const NullTexturePlan& plan,
		bool imageCubeArraySupported,
		std::string* outError = nullptr)
	{
		auto fail = [&](const char* msg) -> bool {
			if (outError)
				*outError = msg;
			return false;
		};

		const VkImageCreateInfo& img = plan.imageInfo;
		const VkImageViewCreateInfo& view = plan.viewInfo;

		if (img.sType != VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO)
			return fail("imageInfo.sType must be VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO");
		if (img.extent.width == 0u || img.extent.height == 0u || img.extent.depth == 0u)
			return fail("imageInfo.extent components must be >= 1");
		if (img.mipLevels == 0u)
			return fail("imageInfo.mipLevels must be >= 1");
		if (img.arrayLayers == 0u)
			return fail("imageInfo.arrayLayers must be >= 1");
		if (img.imageType == VK_IMAGE_TYPE_3D && img.arrayLayers != 1u)
			return fail("VUID-VkImageCreateInfo-imageType-00961: 3D image must have arrayLayers == 1");

		if (view.sType != VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO)
			return fail("viewInfo.sType must be VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO");
		if (view.viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && !imageCubeArraySupported)
			return fail("VUID-VkImageViewCreateInfo-viewType-01004: CUBE_ARRAY requires imageCubeArray feature");

		if (view.viewType == VK_IMAGE_VIEW_TYPE_CUBE || view.viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
		{
			if (img.imageType != VK_IMAGE_TYPE_2D)
				return fail("cube image view requires VK_IMAGE_TYPE_2D");
			if ((img.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) == 0u)
				return fail("cube image view requires VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT");
			if (img.extent.width != img.extent.height)
				return fail("cube image must have square width == height");
			if (img.arrayLayers < 6u || (img.arrayLayers % 6u) != 0u)
				return fail("cube image must have a non-zero multiple of 6 arrayLayers");
		}

		const auto& vr = view.subresourceRange;
		if (vr.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT)
			return fail("view subresourceRange must target VK_IMAGE_ASPECT_COLOR_BIT");
		if (vr.levelCount == 0u || vr.baseMipLevel >= img.mipLevels ||
			vr.baseMipLevel + vr.levelCount > img.mipLevels)
		{
			return fail("view subresourceRange mip range out of bounds");
		}
		if (vr.layerCount == 0u || vr.baseArrayLayer >= img.arrayLayers ||
			vr.baseArrayLayer + vr.layerCount > img.arrayLayers)
		{
			return fail("view subresourceRange layer range out of bounds");
		}

		if (plan.clearCount == 0u || plan.clearCount > plan.clearCoords.size())
			return fail("clearCount out of bounds");

		// Every (layer, mip) in the image must be transitioned and cleared
		// strictly within bounds and covered exactly once so no layer stays in
		// VK_IMAGE_LAYOUT_UNDEFINED.
		const size_t totalSubresources = static_cast<size_t>(img.arrayLayers) * static_cast<size_t>(img.mipLevels);
		std::vector<uint32_t> visitCount(totalSubresources, 0u);

		for (uint32_t i = 0u; i < plan.clearCount; ++i)
		{
			const VkImageSubresourceRange r = BuildClearColorSubresourceRange(
				plan.clearCoords[i].sliceIndex,
				plan.clearCoords[i].mipIndex);

			if (r.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT)
				return fail("clear subresourceRange must target VK_IMAGE_ASPECT_COLOR_BIT");
			if (r.levelCount == 0u || r.baseMipLevel >= img.mipLevels ||
				r.baseMipLevel + r.levelCount > img.mipLevels)
			{
				return fail("VUID-VkImageSubresourceRange-baseMipLevel-01470: clear baseMipLevel >= imageInfo.mipLevels");
			}
			if (r.layerCount == 0u || r.baseArrayLayer >= img.arrayLayers ||
				r.baseArrayLayer + r.layerCount > img.arrayLayers)
			{
				return fail("VUID-VkImageSubresourceRange-baseArrayLayer-01472: clear baseArrayLayer >= imageInfo.arrayLayers");
			}
			if (img.imageType == VK_IMAGE_TYPE_3D && (r.baseArrayLayer != 0u || r.layerCount != 1u))
				return fail("3D image clear must use baseArrayLayer == 0 and layerCount == 1");

			for (uint32_t l = r.baseArrayLayer; l < r.baseArrayLayer + r.layerCount; ++l)
			{
				for (uint32_t m = r.baseMipLevel; m < r.baseMipLevel + r.levelCount; ++m)
				{
					const size_t idx = static_cast<size_t>(l) * static_cast<size_t>(img.mipLevels) + m;
					visitCount[idx] += 1u;
				}
			}
		}

		for (size_t idx = 0u; idx < totalSubresources; ++idx)
		{
			if (visitCount[idx] != 1u)
				return fail("every (arrayLayer, mipLevel) subresource must be cleared exactly once");
		}

		return true;
	}
}
