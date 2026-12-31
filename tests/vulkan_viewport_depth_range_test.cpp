// Unit & property tests for Vulkan unrestricted depth-range shader emulation
// on devices lacking VK_EXT_depth_range_unrestricted (Intel Arc / Iris Xe / UHD).

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanViewportDepthPolicy.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_viewport_depth_range_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VD_CHECK(expr) Check((expr), #expr, __LINE__)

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

	void TestUnrestrictedPassThrough()
	{
		const auto xf = VulkanViewportDepthPolicy::ComputeViewportDepthRangeTransform(-0.15f, 1.25f, /*hasDepthRangeUnrestricted=*/true);
		VD_CHECK(xf.vkMinDepth == -0.15f);
		VD_CHECK(xf.vkMaxDepth == 1.25f);
		VD_CHECK(xf.shaderZScale == 1.0f);
		VD_CHECK(xf.shaderZOffset == 0.0f);
		VD_CHECK(!xf.emulatedInShader);
	}

	void TestVuidClampingInvariantSweep()
	{
		const float samples[] = {
			-10.0f, -1.0f, -0.25f, -0.005f, -1e-6f,
			0.0f, 0.05f, 0.5f, 0.95f, 1.0f,
			1.000001f, 1.05f, 1.5f, 10.0f,
			std::numeric_limits<float>::quiet_NaN(),
			std::numeric_limits<float>::infinity(),
			-std::numeric_limits<float>::infinity()
		};

		for (float nearZ : samples)
		{
			for (float farZ : samples)
			{
				const auto xf = VulkanViewportDepthPolicy::ComputeViewportDepthRangeTransform(
					nearZ, farZ, /*hasDepthRangeUnrestricted=*/false);
				// VUID-VkViewport-minDepth-01234 / VUID-VkViewport-maxDepth-01235:
				// Hardware viewport depth MUST ALWAYS stay strictly within [0.0, 1.0].
				VD_CHECK(std::isfinite(xf.vkMinDepth) && xf.vkMinDepth >= 0.0f && xf.vkMinDepth <= 1.0f);
				VD_CHECK(std::isfinite(xf.vkMaxDepth) && xf.vkMaxDepth >= 0.0f && xf.vkMaxDepth <= 1.0f);
			}
		}

		// Normal and reversed in-range viewports stay in hardware with identity shader transform.
		for (const auto& pair : {
			std::pair{ 0.0f, 1.0f },
			std::pair{ 0.05f, 0.95f },
			std::pair{ 1.0f, 0.0f },
			std::pair{ 0.8f, 0.2f } })
		{
			const auto xf = VulkanViewportDepthPolicy::ComputeViewportDepthRangeTransform(pair.first, pair.second, false);
			VD_CHECK(!xf.emulatedInShader);
			VD_CHECK(xf.vkMinDepth == pair.first);
			VD_CHECK(xf.vkMaxDepth == pair.second);
			VD_CHECK(xf.shaderZScale == 1.0f);
			VD_CHECK(xf.shaderZOffset == 0.0f);
		}
	}

	void TestAffineZTransformExactEquivalence()
	{
		const std::pair<float, float> ranges[] = {
			{ 0.0f, 1.0f },
			{ 1.0f, 0.0f },
			{ -0.005f, 0.995f }, // Smash 4 shield / projectile forward bias
			{ -0.10f, 0.90f },
			{ -0.25f, 1.00f },
			{ 0.00f, 1.10f },    // background / stage depth push
			{ 1.10f, -0.10f },   // reversed out-of-range
		};
		const float wValues[] = { 0.5f, 1.0f, 12.5f, 250.0f };

		for (bool halfZ : { false, true })
		{
			for (const auto& [nearZ, farZ] : ranges)
			{
				const auto xf = VulkanViewportDepthPolicy::ComputeViewportDepthRangeTransform(nearZ, farZ, false);
				for (float w : wValues)
				{
					for (int step = 0; step <= 20; ++step)
					{
						const float zNdc = static_cast<float>(step) / 20.0f;
						const float rawClipZ = halfZ ? (zNdc * w) : ((zNdc * 2.0f - 1.0f) * w);

						const float emulated = VulkanViewportDepthPolicy::EvaluateEmulatedFragmentDepth(rawClipZ, w, halfZ, xf);
						const float reference = VulkanViewportDepthPolicy::EvaluateHardwareReferenceFragmentDepth(rawClipZ, w, halfZ, nearZ, farZ);
						VD_CHECK(std::fabs(emulated - reference) < 1e-5f);
					}
				}
			}
		}

		// Concrete Smash 4 ordering check: shield/projectile drawn with negative nearZ bias
		// at identical clip Z as stage/fighter MUST sort strictly in front (smaller depth).
		const auto normalXf = VulkanViewportDepthPolicy::ComputeViewportDepthRangeTransform(0.0f, 1.0f, false);
		const auto biasXf = VulkanViewportDepthPolicy::ComputeViewportDepthRangeTransform(-0.02f, 0.98f, false);
		const float fighterZ = VulkanViewportDepthPolicy::EvaluateEmulatedFragmentDepth(0.85f * 10.0f, 10.0f, true, normalXf);
		const float shieldZ = VulkanViewportDepthPolicy::EvaluateEmulatedFragmentDepth(0.85f * 10.0f, 10.0f, true, biasXf);
		VD_CHECK(shieldZ < fighterZ);
		VD_CHECK(std::fabs((fighterZ - shieldZ) - 0.02f) < 1e-5f);
	}

	void TestDepthClipAndUniformEmissionPolicy()
	{
		// Effective depthClipEnable stays guest-controlled on unrestricted devices and in-range draws,
		// and disables hardware Z-clip on out-of-range emulated draws so depthClamp clamps to [0, 1].
		VD_CHECK(VulkanViewportDepthPolicy::ComputeEffectiveDepthClipEnable(true, true, -0.1f, 0.9f));
		VD_CHECK(!VulkanViewportDepthPolicy::ComputeEffectiveDepthClipEnable(false, true, -0.1f, 0.9f));
		VD_CHECK(VulkanViewportDepthPolicy::ComputeEffectiveDepthClipEnable(true, false, 0.0f, 1.0f));
		VD_CHECK(VulkanViewportDepthPolicy::ComputeEffectiveDepthClipEnable(true, false, 1.0f, 0.0f));
		VD_CHECK(!VulkanViewportDepthPolicy::ComputeEffectiveDepthClipEnable(true, false, -0.05f, 0.95f));
		VD_CHECK(!VulkanViewportDepthPolicy::ComputeEffectiveDepthClipEnable(true, false, 0.0f, 1.05f));

		// Register near/far decode check (matches LatteRenderTarget_updateViewport).
		float n = 0.0f, f = 0.0f;
		VulkanViewportDepthPolicy::ComputeNearFarFromRegisters(0.5f, 0.5f, false, n, f);
		VD_CHECK(std::fabs(n - 0.0f) < 1e-6f && std::fabs(f - 1.0f) < 1e-6f);
		VulkanViewportDepthPolicy::ComputeNearFarFromRegisters(0.5f, 0.45f, false, n, f);
		VD_CHECK(std::fabs(n - (-0.05f)) < 1e-6f && std::fabs(f - 0.95f) < 1e-6f);
		VulkanViewportDepthPolicy::ComputeNearFarFromRegisters(1.0f, -0.05f, true, n, f);
		VD_CHECK(std::fabs(n - (-0.05f)) < 1e-6f && std::fabs(f - 0.95f) < 1e-6f);

		// Uniform emission matches VS (without GS) and GS only when emulating.
		VD_CHECK(VulkanViewportDepthPolicy::ShouldEmitViewportDepthRangeUniform(true, false, true));
		VD_CHECK(!VulkanViewportDepthPolicy::ShouldEmitViewportDepthRangeUniform(true, true, true));
		VD_CHECK(!VulkanViewportDepthPolicy::ShouldEmitViewportDepthRangeUniform(false, false, true));
		VD_CHECK(!VulkanViewportDepthPolicy::ShouldEmitViewportDepthRangeUniform(true, false, false));
	}

	void TestSourceWiringInvariants(const std::filesystem::path& repoRoot)
	{
		const std::string vkRendererSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp");
		const std::string setVpBody = ExtractFunctionBody(vkRendererSrc, "void VulkanRenderer::renderTarget_setViewport(");
		VD_CHECK(!setVpBody.empty());
		VD_CHECK(setVpBody.find("depth_range_unrestricted") != std::string::npos);
		VD_CHECK(setVpBody.find("ComputeViewportDepthRangeTransform") != std::string::npos);

		const std::string glslHeaderSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerEmitGLSLHeader.hpp");
		VD_CHECK(glslHeaderSrc.find("uf_viewportDepthRange") != std::string::npos);

		const std::string coreSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp");
		VD_CHECK(coreSrc.find("loc_viewportDepthRange") != std::string::npos);

		const std::string shaderVkSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.cpp");
		VD_CHECK(shaderVkSrc.find("HasDepthRangeUnrestricted") != std::string::npos);
	}
}

int main()
{
	TestUnrestrictedPassThrough();
	TestVuidClampingInvariantSweep();
	TestAffineZTransformExactEquivalence();
	TestDepthClipAndUniformEmissionPolicy();
	TestSourceWiringInvariants(CEMU_REPO_ROOT_DIR);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanViewportDepthRangeTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanViewportDepthRangeTest: PASS\n");
	return 0;
}
