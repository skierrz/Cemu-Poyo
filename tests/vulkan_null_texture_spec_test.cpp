// Unit & regression tests for VulkanRenderer::CreateNullTexture and
// VulkanRenderer::ClearColorImageRaw subresource-range VUID compliance.
//
// Regresses the v0.3.39 AMD Windows boot crash (#588/#589/#590) where
// CreateNullTexture passed (nullTex.image, 0, layer, ...) to
// ClearColorImageRaw(image, sliceIndex, mipIndex, ...), violating
// VUID-VkImageSubresourceRange-baseMipLevel-01470 on the 1-mip, 6-layer
// nullTextureCubeArray image (baseMipLevel = 1..5 >= mipLevels = 1) and
// causing an immediate out-of-bounds read inside amdvlk64.dll during boot.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanNullTextureSpec.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_null_texture_spec_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define NT_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadWholeFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return {};
		std::ostringstream oss;
		oss << ifs.rdbuf();
		return oss.str();
	}

	std::string ExtractFunctionBody(const std::string& src, const std::string& signatureNeedle)
	{
		const size_t sigPos = src.find(signatureNeedle);
		if (sigPos == std::string::npos)
			return {};
		const size_t openPos = src.find('{', sigPos);
		if (openPos == std::string::npos)
			return {};
		int depth = 0;
		for (size_t i = openPos; i < src.size(); ++i)
		{
			if (src[i] == '{')
				++depth;
			else if (src[i] == '}')
			{
				--depth;
				if (depth == 0)
					return src.substr(openPos, i - openPos + 1);
			}
		}
		return {};
	}

	void TestAllNullTextureKindsPassVuidValidation()
	{
		struct Case
		{
			VkImageType imageType;
			VkImageViewType viewType;
			uint32_t expectedLayers;
			uint32_t expectedMips;
		};

		const Case cases[] = {
			{ VK_IMAGE_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D, 1u, 1u },
			{ VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 1u, 1u },
			{ VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1u, 1u },
			{ VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 6u, 1u },
			{ VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, 6u, 1u },
			{ VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D, 1u, 1u },
		};

		for (const bool cubeArraySupported : { true, false })
		{
			for (const auto& c : cases)
			{
				const auto plan = VulkanNullTextureSpec::BuildNullTexturePlan(
					c.imageType, c.viewType, cubeArraySupported);
				std::string err;
				NT_CHECK(VulkanNullTextureSpec::ValidateNullTexturePlan(plan, cubeArraySupported, &err));
				if (!err.empty())
					std::fprintf(stderr, "  validation error: %s\n", err.c_str());

				NT_CHECK(plan.imageInfo.arrayLayers == c.expectedLayers);
				NT_CHECK(plan.imageInfo.mipLevels == c.expectedMips);
				NT_CHECK(plan.clearCount == c.expectedLayers);

				for (uint32_t i = 0u; i < plan.clearCount; ++i)
				{
					NT_CHECK(plan.clearCoords[i].sliceIndex == i);
					NT_CHECK(plan.clearCoords[i].mipIndex == 0u);

					const VkImageSubresourceRange r =
						VulkanNullTextureSpec::BuildClearColorSubresourceRange(
							plan.clearCoords[i].sliceIndex,
							plan.clearCoords[i].mipIndex);
					NT_CHECK(r.baseArrayLayer == i);
					NT_CHECK(r.layerCount == 1u);
					NT_CHECK(r.baseMipLevel == 0u);
					NT_CHECK(r.baseMipLevel < plan.imageInfo.mipLevels);
					NT_CHECK(r.levelCount == 1u);
				}

				if (c.viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
				{
					const VkImageViewType expectedView =
						cubeArraySupported ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
					NT_CHECK(plan.viewInfo.viewType == expectedView);
					NT_CHECK((plan.imageInfo.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0u);
				}
			}
		}
	}

	void TestValidatorRejectsSwappedSliceMipBugFromV0339()
	{
		// Exact regression of v0.3.39 bug: 6-layer, 1-mip cubemap cleared with
		// (sliceIndex = 0, mipIndex = layer) instead of (sliceIndex = layer, mipIndex = 0).
		auto broken = VulkanNullTextureSpec::BuildNullTexturePlan(
			VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, true);
		for (uint32_t layer = 0u; layer < 6u; ++layer)
		{
			broken.clearCoords[layer] = VulkanNullTextureSpec::ClearSubresourceCoord{ 0u, layer };
		}

		std::string err;
		NT_CHECK(!VulkanNullTextureSpec::ValidateNullTexturePlan(broken, true, &err));
		NT_CHECK(err.find("baseMipLevel") != std::string::npos);

		// Also reject incomplete layer coverage (e.g., clearing only layer 0 of a 6-layer cube).
		auto partial = VulkanNullTextureSpec::BuildNullTexturePlan(
			VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, true);
		partial.clearCount = 1u;
		err.clear();
		NT_CHECK(!VulkanNullTextureSpec::ValidateNullTexturePlan(partial, true, &err));

		// Also reject CUBE_ARRAY view when imageCubeArray feature is disabled.
		auto unsupportedCubeArray = VulkanNullTextureSpec::BuildNullTexturePlan(
			VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, true);
		err.clear();
		NT_CHECK(!VulkanNullTextureSpec::ValidateNullTexturePlan(unsupportedCubeArray, false, &err));
		NT_CHECK(err.find("imageCubeArray") != std::string::npos);
	}

	void TestProductionVulkanRendererUsesSpecAndDoesNotSwapClearArgs()
	{
		const std::filesystem::path repoRoot(CEMU_REPO_ROOT_DIR);
		const std::string vkRendererCpp = ReadWholeFile(
			repoRoot / "src" / "Cafe" / "HW" / "Latte" / "Renderer" / "Vulkan" / "VulkanRenderer.cpp");
		NT_CHECK(!vkRendererCpp.empty());

		const std::string createNullBody = ExtractFunctionBody(
			vkRendererCpp,
			"void VulkanRenderer::CreateNullTexture(NullTexture& nullTex, VkImageType imageType, VkImageViewType viewType)");
		NT_CHECK(!createNullBody.empty());

		// Must NEVER contain the swapped (0, layer) call that crashed amdvlk64.dll on boot.
		NT_CHECK(createNullBody.find("ClearColorImageRaw(nullTex.image, 0, layer") == std::string::npos);
		// Must route through the validated VulkanNullTextureSpec plan and pass (sliceIndex, mipIndex).
		NT_CHECK(createNullBody.find("VulkanNullTextureSpec::BuildNullTexturePlan(") != std::string::npos);
		NT_CHECK(createNullBody.find("plan.clearCoords[i].sliceIndex, plan.clearCoords[i].mipIndex") != std::string::npos);

		const std::string clearRawBody = ExtractFunctionBody(
			vkRendererCpp,
			"void VulkanRenderer::ClearColorImageRaw(VkImage image, uint32 sliceIndex, uint32 mipIndex");
		NT_CHECK(!clearRawBody.empty());
		NT_CHECK(clearRawBody.find("VulkanNullTextureSpec::BuildClearColorSubresourceRange(sliceIndex, mipIndex)") != std::string::npos);

		// Verify logical device creation tracks imageCubeArray support for CreateNullTexture.
		NT_CHECK(vkRendererCpp.find("m_featureControl.imageCubeArray = deviceFeatures.imageCubeArray == VK_TRUE;") != std::string::npos);
	}
}

int main()
{
	TestAllNullTextureKindsPassVuidValidation();
	TestValidatorRejectsSwappedSliceMipBugFromV0339();
	TestProductionVulkanRendererUsesSpecAndDoesNotSwapClearArgs();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanNullTextureSpecTest FAILED (%d failure(s))\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanNullTextureSpecTest PASSED\n");
	return 0;
}
