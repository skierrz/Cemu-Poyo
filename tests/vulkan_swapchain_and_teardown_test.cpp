// Unit & regression tests for:
//   - SwapchainInfoVk surface format selection priority (B8G8R8A8_UNORM ->
//     R8G8B8A8_UNORM -> any UNORM with SRGB_NONLINEAR -> fallback)
//   - DecoupledPresent copy-vs-blit format mismatch guard & offscreen ring rebuild
//   - VulkanRenderer::~VulkanRenderer() DXGI wrapper teardown ordering BEFORE
//     vkDestroyDevice / vkDestroyInstance on BOTH early-return and normal paths.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanSwapchainFormatPolicy.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_swapchain_and_teardown_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define ST_CHECK(expr) Check((expr), #expr, __LINE__)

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

	void TestSurfaceFormatPriority()
	{
		using VulkanSwapchainFormatPolicy::ChoosePreferredSurfaceFormat;

		// Empty / UNDEFINED defaults to B8G8R8A8_UNORM + SRGB_NONLINEAR.
		{
			const auto f = ChoosePreferredSurfaceFormat({});
			ST_CHECK(f.format == VK_FORMAT_B8G8R8A8_UNORM);
			ST_CHECK(f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
		}
		{
			const auto f = ChoosePreferredSurfaceFormat({ { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } });
			ST_CHECK(f.format == VK_FORMAT_B8G8R8A8_UNORM);
			ST_CHECK(f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
		}

		// B8G8R8A8_UNORM + SRGB_NONLINEAR wins even when listed after SRGB/RGBA formats.
		{
			const std::vector<VkSurfaceFormatKHR> offered = {
				{ VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
				{ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
				{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_HDR10_ST2084_EXT },
				{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
			};
			const auto chosen = ChoosePreferredSurfaceFormat(offered);
			ST_CHECK(chosen.format == VK_FORMAT_B8G8R8A8_UNORM);
			ST_CHECK(chosen.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
		}

		// When B8G8R8A8_UNORM is absent (e.g. Wine/Gamescope offering SRGB first and
		// R8G8B8A8_UNORM second), MUST prefer R8G8B8A8_UNORM + SRGB_NONLINEAR over formats[0].
		{
			const std::vector<VkSurfaceFormatKHR> offered = {
				{ VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
				{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
				{ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
			};
			const auto chosen = ChoosePreferredSurfaceFormat(offered);
			ST_CHECK(chosen.format == VK_FORMAT_R8G8B8A8_UNORM);
			ST_CHECK(chosen.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
		}

		// When neither BGRA8 nor RGBA8 UNORM is offered, prefer any UNORM + SRGB_NONLINEAR over SRGB/SFLOAT.
		{
			const std::vector<VkSurfaceFormatKHR> offered = {
				{ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT },
				{ VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
				{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
			};
			const auto chosen = ChoosePreferredSurfaceFormat(offered);
			ST_CHECK(chosen.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32);
			ST_CHECK(chosen.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
		}

		// Fallback to formats[0] when only exotic non-UNORM formats are offered.
		{
			const std::vector<VkSurfaceFormatKHR> offered = {
				{ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT },
			};
			const auto chosen = ChoosePreferredSurfaceFormat(offered);
			ST_CHECK(chosen.format == VK_FORMAT_R16G16B16A16_SFLOAT);
			ST_CHECK(chosen.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
		}
	}

	void TestDecoupledPresentCopyVsBlitGuard()
	{
		using VulkanSwapchainFormatPolicy::PresentTransferMode;
		using VulkanSwapchainFormatPolicy::SelectDecoupledPresentTransferMode;
		using VulkanSwapchainFormatPolicy::ShouldRebuildDecoupledOffscreenRing;

		const VkExtent2D ext720{ 1280, 720 };
		const VkExtent2D ext1080{ 1920, 1080 };

		// Matching extent + matching format -> fast Copy.
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext720, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM) == PresentTransferMode::Copy);
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext720, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM) == PresentTransferMode::Copy);

		// Matching extent + BGRA vs RGBA format mismatch -> MUST Blit (never raw-byte Copy!).
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext720, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM) == PresentTransferMode::Blit);
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext720, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM) == PresentTransferMode::Blit);
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext720, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32) == PresentTransferMode::Blit);

		// Mismatched extent or undefined format -> Blit.
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext1080, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM) == PresentTransferMode::Blit);
		ST_CHECK(SelectDecoupledPresentTransferMode(ext720, ext720, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED) == PresentTransferMode::Blit);

		// Offscreen ring rebuild check triggers on format change even with identical extent.
		ST_CHECK(!ShouldRebuildDecoupledOffscreenRing(ext720, ext720, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM));
		ST_CHECK(ShouldRebuildDecoupledOffscreenRing(ext720, ext720, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM));
		ST_CHECK(ShouldRebuildDecoupledOffscreenRing(ext720, ext1080, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM));
	}

	void TestDxgiWrapperTeardownOrderInvariants(const std::filesystem::path& repoRoot)
	{
		// Runtime model verifying base-class DXGI wrapper reset before derived Vulkan teardown.
		std::vector<std::string> teardownLog;
		{
			struct FakeDxgiWrapper
			{
				std::vector<std::string>* log;
				explicit FakeDxgiWrapper(std::vector<std::string>* l) : log(l) {}
				FakeDxgiWrapper(const FakeDxgiWrapper&) = delete;
				~FakeDxgiWrapper() { log->push_back("dxgi_release"); }
			};
			struct FakeBaseRenderer
			{
				std::unique_ptr<FakeDxgiWrapper> m_dxgi_wrapper;
				virtual ~FakeBaseRenderer() = default;
			};
			struct FakeVulkanRenderer : FakeBaseRenderer
			{
				std::vector<std::string>* log;
				explicit FakeVulkanRenderer(std::vector<std::string>* l) : log(l)
				{
					m_dxgi_wrapper = std::make_unique<FakeDxgiWrapper>(l);
				}
				~FakeVulkanRenderer() override
				{
					m_dxgi_wrapper.reset();
					log->push_back("vkDestroyDevice");
					log->push_back("vkDestroyInstance");
				}
			};
			FakeVulkanRenderer r(&teardownLog);
		}
		ST_CHECK(teardownLog.size() == 3);
		ST_CHECK(teardownLog[0] == "dxgi_release");
		ST_CHECK(teardownLog[1] == "vkDestroyDevice");
		ST_CHECK(teardownLog[2] == "vkDestroyInstance");

		// Source-level verification of BOTH VulkanRenderer::~VulkanRenderer() exit paths.
		const std::string vkRendererSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp");
		const std::string dtorBody = ExtractFunctionBody(vkRendererSrc, "VulkanRenderer::~VulkanRenderer()");
		ST_CHECK(!dtorBody.empty());

		// Path 1: early-return when m_logicalDevice == VK_NULL_HANDLE
		const size_t nullDevIfPos = dtorBody.find("if (m_logicalDevice == VK_NULL_HANDLE)");
		ST_CHECK(nullDevIfPos != std::string::npos);
		const size_t earlyOpenPos = dtorBody.find('{', nullDevIfPos);
		const size_t earlyReturnPos = dtorBody.find("return;", earlyOpenPos);
		ST_CHECK(earlyOpenPos != std::string::npos && earlyReturnPos != std::string::npos);
		const std::string earlyBlock = dtorBody.substr(earlyOpenPos, earlyReturnPos - earlyOpenPos);
		const size_t earlyDxgiReset = earlyBlock.find("m_dxgi_wrapper.reset()");
		const size_t earlyDestroyInst = earlyBlock.find("vkDestroyInstance(");
		ST_CHECK(earlyDxgiReset != std::string::npos &&
		         earlyDestroyInst != std::string::npos &&
		         earlyDxgiReset < earlyDestroyInst);

		// Path 2: normal teardown path after the early return
		const std::string normalTail = dtorBody.substr(earlyReturnPos);
		const size_t normalDxgiReset = normalTail.find("m_dxgi_wrapper.reset()");
		const size_t normalDestroyDev = normalTail.find("vkDestroyDevice(");
		const size_t normalDestroyInst = normalTail.find("vkDestroyInstance(");
		ST_CHECK(normalDxgiReset != std::string::npos &&
		         normalDestroyDev != std::string::npos &&
		         normalDestroyInst != std::string::npos &&
		         normalDxgiReset < normalDestroyDev &&
		         normalDxgiReset < normalDestroyInst);

		// Verify SwapchainInfoVk and DecoupledPresentThreadLoop wire up the policies.
		const std::string swapchainSrc = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/Vulkan/SwapchainInfoVk.cpp");
		const std::string chooseFmtBody = ExtractFunctionBody(swapchainSrc, "VkSurfaceFormatKHR SwapchainInfoVk::ChooseSurfaceFormat(");
		ST_CHECK(chooseFmtBody.find("ChoosePreferredSurfaceFormat") != std::string::npos);
		const std::string choosePresentBody = ExtractFunctionBody(swapchainSrc, "VkPresentModeKHR SwapchainInfoVk::ChoosePresentMode(");
		ST_CHECK(choosePresentBody.find("GAMESCOPE_WAYLAND_DISPLAY") != std::string::npos);
		ST_CHECK(choosePresentBody.find("ChooseSafePresentMode") != std::string::npos);

		const std::string presentLoopBody = ExtractFunctionBody(vkRendererSrc, "void VulkanRenderer::DecoupledPresentThreadLoop()");
		ST_CHECK(presentLoopBody.find("SelectDecoupledPresentTransferMode") != std::string::npos);

		// P1 regression: AcquireOffscreenSlot() MUST rebuild ImGui (ProcessDeferredImguiTextureDeletes,
		// ImGui_ImplVulkan_Shutdown, ImguiInit) after WaitDeviceIdle() and st.format = desiredFormat
		// whenever the offscreen ring format changes, so m_imguiRenderPass matches slot framebuffers.
		const std::string acquireOffscreenBody = ExtractFunctionBody(vkRendererSrc, "bool VulkanRenderer::AcquireOffscreenSlot()");
		ST_CHECK(!acquireOffscreenBody.empty());
		const size_t waitIdlePos = acquireOffscreenBody.find("WaitDeviceIdle()");
		const size_t formatAssignPos = acquireOffscreenBody.find("st.format = desiredFormat");
		const size_t drainImguiPos = acquireOffscreenBody.find("ProcessDeferredImguiTextureDeletes(");
		const size_t shutdownImguiPos = acquireOffscreenBody.find("ImGui_ImplVulkan_Shutdown()");
		const size_t initImguiPos = acquireOffscreenBody.find("ImguiInit()");
		ST_CHECK(waitIdlePos != std::string::npos &&
		         formatAssignPos != std::string::npos &&
		         drainImguiPos != std::string::npos &&
		         shutdownImguiPos != std::string::npos &&
		         initImguiPos != std::string::npos &&
		         waitIdlePos < formatAssignPos &&
		         formatAssignPos < drainImguiPos &&
		         drainImguiPos < shutdownImguiPos &&
		         shutdownImguiPos < initImguiPos);
	}
	void TestGamescopePresentModeSafety()
	{
		using VulkanSwapchainFormatPolicy::ChooseSafePresentMode;
		using VulkanSwapchainFormatPolicy::IsGamescopePresentWorkaroundActive;
		using VulkanSwapchainFormatPolicy::PresentVSyncMode;

		ST_CHECK(!IsGamescopePresentWorkaroundActive(nullptr, nullptr));
		ST_CHECK(!IsGamescopePresentWorkaroundActive("", nullptr));
		ST_CHECK(IsGamescopePresentWorkaroundActive("gamescope-0", nullptr));
		ST_CHECK(IsGamescopePresentWorkaroundActive("gamescope-0", "0"));
		ST_CHECK(!IsGamescopePresentWorkaroundActive("gamescope-0", "1"));

		const std::vector<VkPresentModeKHR> allModes = {
			VK_PRESENT_MODE_FIFO_KHR,
			VK_PRESENT_MODE_MAILBOX_KHR,
			VK_PRESENT_MODE_IMMEDIATE_KHR,
		};

		// Non-Gamescope rollback still picks MAILBOX with maxQueued=0.
		{
			const auto d = ChooseSafePresentMode(allModes, PresentVSyncMode::Immediate, false, true, false, true, false);
			ST_CHECK(d.mode == VK_PRESENT_MODE_MAILBOX_KHR);
			ST_CHECK(d.maxQueued == 0);
			ST_CHECK(!d.gamescopeDowngradedMailboxToFifo);
		}

		// Gamescope rollback downgrades MAILBOX -> FIFO while keeping maxQueued=0 (never stalls rollback).
		{
			const auto d = ChooseSafePresentMode(allModes, PresentVSyncMode::Immediate, false, true, false, true, true);
			ST_CHECK(d.mode == VK_PRESENT_MODE_FIFO_KHR);
			ST_CHECK(d.maxQueued == 0);
			ST_CHECK(d.gamescopeDowngradedMailboxToFifo);
		}

		// Gamescope explicit VSync::MAILBOX downgrades MAILBOX -> FIFO.
		{
			const auto d = ChooseSafePresentMode(allModes, PresentVSyncMode::MAILBOX, false, false, false, false, true);
			ST_CHECK(d.mode == VK_PRESENT_MODE_FIFO_KHR);
			ST_CHECK(d.gamescopeDowngradedMailboxToFifo);
		}

		// Gamescope 4Glory offline/menu (SYNC_AND_LIMIT) avoids MAILBOX/IMMEDIATE tearing and uses FIFO.
		{
			const auto d = ChooseSafePresentMode(allModes, PresentVSyncMode::SYNC_AND_LIMIT, false, false, false, true, true);
			ST_CHECK(d.mode == VK_PRESENT_MODE_FIFO_KHR);
			ST_CHECK(!d.enableHostDrivenVSync);
			ST_CHECK(d.gamescopeDowngradedMailboxToFifo);
		}

		// Explicit CEMU_VK_FORCE_FIFO still forces FIFO with maxQueued=1.
		{
			const auto d = ChooseSafePresentMode(allModes, PresentVSyncMode::MAILBOX, true, true, false, true, false);
			ST_CHECK(d.mode == VK_PRESENT_MODE_FIFO_KHR);
			ST_CHECK(d.maxQueued == 1);
		}
	}
}

int main()
{
	TestSurfaceFormatPriority();
	TestDecoupledPresentCopyVsBlitGuard();
	TestGamescopePresentModeSafety();
	TestDxgiWrapperTeardownOrderInvariants(CEMU_REPO_ROOT_DIR);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanSwapchainAndTeardownTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanSwapchainAndTeardownTest: PASS\n");
	return 0;
}
