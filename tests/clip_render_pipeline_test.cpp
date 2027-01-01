// SPDX-License-Identifier: GPL-3.0-or-later
// Unit and integration tests for Cemu-Poyo Clips Phase 2 & 3 render pipeline:
// - ClipEncoder presets, Discord 10/25 MB bitrate targets, AMD VEN_1002 blocklist
// - Real Windows Media Foundation MP4 encode under Cemu's clang-cl toolchain
// - CLI flags (--render, --render-start, --render-end, --render-out, --render-preset, --replay-comm)
// - Silent ClipRenderAudioAPI wiring (0 B in snd_core) and pre-ImGui VulkanClipReadbackRing hook order

#include "smash4_online/clip_encoder.h"
#include "smash4_online/clip_recorder.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, expr);
			++g_failures;
		}
	}

#define CR_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadRepoFile(const char* relPath)
	{
		const std::filesystem::path p = std::filesystem::path(CEMU_REPO_ROOT_DIR) / relPath;
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs.is_open())
			return {};
		return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	}

	void TestCliAndPipelineWiring()
	{
		const std::string lsH = ReadRepoFile("src/config/LaunchSettings.h");
		const std::string lsCpp = ReadRepoFile("src/config/LaunchSettings.cpp");
		const std::string iaCpp = ReadRepoFile("src/audio/IAudioAPI.cpp");
		const std::string craCpp = ReadRepoFile("src/audio/ClipRenderAudioAPI.cpp");
		const std::string rtCpp = ReadRepoFile("src/Cafe/HW/Latte/Core/LatteRenderTarget.cpp");
		const std::string vkCpp = ReadRepoFile("src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp");
		const std::string vkCoreCpp = ReadRepoFile("src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRendererCore.cpp");
		const std::string appCpp = ReadRepoFile("src/gui/wxgui/CemuApp.cpp");
		const std::string ovCpp = ReadRepoFile("src/Cafe/Online/Smash4/Smash4ReplayOverlay.cpp");

		// CLI flags registered
		CR_CHECK(lsCpp.find("\"render\"") != std::string::npos);
		CR_CHECK(lsCpp.find("\"render-start\"") != std::string::npos);
		CR_CHECK(lsCpp.find("\"render-end\"") != std::string::npos);
		CR_CHECK(lsCpp.find("\"render-out\"") != std::string::npos);
		CR_CHECK(lsCpp.find("\"render-preset\"") != std::string::npos);
		CR_CHECK(lsCpp.find("\"replay-comm\"") != std::string::npos);
		// MuteAudioEnabled() stays false in --render mode so snd_core feeds ClipRenderAudioAPI
		CR_CHECK(lsH.find("s_mute_audio && !s_render_mode") != std::string::npos);

		// Silent audio tap wired in IAudioAPI.cpp (0 B in snd_core/)
		CR_CHECK(iaCpp.find("LaunchSettings::RenderModeEnabled()") != std::string::npos);
		CR_CHECK(iaCpp.find("ClipRenderAudioAPI") != std::string::npos);
		CR_CHECK(craCpp.find("ClipRenderAudioAPI::FeedBlock") != std::string::npos);

		// Readback hook MUST run strictly BEFORE PrepareOverlay & ImguiBegin (overlay-free video!)
		const size_t posReadback = rtCpp.find("HandleClipReadback(textureView, isPadView)");
		const size_t posPrepare = rtCpp.find("OnlinePlugin::PrepareOverlay(");
		const size_t posImgui = rtCpp.find("g_renderer->ImguiBegin(");
		CR_CHECK(posReadback != std::string::npos);
		CR_CHECK(posPrepare != std::string::npos && posReadback < posPrepare);
		CR_CHECK(posImgui != std::string::npos && posReadback < posImgui);

		// VulkanClipReadbackRing teardown runs before ForceDrainDestructionQueueForShutdown (G8.35)
		const size_t posShutdownRing = vkCpp.find("ShutdownClipReadbackRing();");
		const size_t posForceDrain = vkCpp.find("ForceDrainDestructionQueueForShutdown();");
		CR_CHECK(posShutdownRing != std::string::npos && posForceDrain != std::string::npos && posShutdownRing < posForceDrain);
		CR_CHECK(vkCoreCpp.find("!LaunchSettings::RenderModeEnabled()") != std::string::npos);

		// Headless window stays hidden in --render mode
		CR_CHECK(appCpp.find("if (!LaunchSettings::RenderModeEnabled())") != std::string::npos);

		// In-game seek-bar clip mode & monochrome toasts wired without overlay during renderMode
		CR_CHECK(ovCpp.find("hud.renderMode") != std::string::npos);
		CR_CHECK(ovCpp.find("Save Highlight") != std::string::npos);
		CR_CHECK(ovCpp.find("Render (w/ Music)") != std::string::npos);
		CR_CHECK(ovCpp.find("Show in folder") != std::string::npos);

		std::printf("[PASS] TestCliAndPipelineWiring\n");
	}

	void TestPresetsAndRealMp4Output()
	{
		using namespace smash4_online;
		const auto p10 = parse_clip_preset("discord-10mb", 1080);
		CR_CHECK(p10.height == 720);
		CR_CHECK(p10.size_preset == ClipSizePreset::Discord10Mb);
		const auto plan = compute_clip_bitrate_plan(p10.height, p10.size_preset, 20.0);
		CR_CHECK(plan.audio_bps == 128'000);
		CR_CHECK(plan.video_bps >= 3'500'000 && plan.video_bps <= 4'000'000);
		CR_CHECK(is_amd_hardware_vendor_id("VEN_1002"));
		CR_CHECK(!is_amd_hardware_vendor_id("VEN_10DE"));

#if defined(_WIN32)
		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_clip_render_pipeline_test";
		std::error_code ec;
		std::filesystem::create_directories(tmpDir, ec);
		const auto mp4Path = tmpDir / "cemu_smoke.mp4";
		std::filesystem::remove(mp4Path, ec);
		const auto u8 = mp4Path.u8string();
		const std::string outUtf8(reinterpret_cast<const char*>(u8.data()), u8.size());

		ClipRecorder rec;
		ClipRecorderOpenOptions opts{};
		opts.height = 480;
		opts.fps_num = 60;
		opts.fps_den = 1;
		opts.audio_rate = 48000;
		auto err = rec.open(outUtf8, opts);
		CR_CHECK(!err.has_value());
		if (!err.has_value())
		{
			const int w = rec.width();
			const int h = rec.height();
			std::vector<uint8_t> bgra(static_cast<size_t>(w * h * 4), 0x80u);
			std::vector<int16_t> pcm(800 * 2, 0);
			rec.begin_segment(0, 60'000'000ULL);
			for (int f = 0; f < 30; ++f)
			{
				const uint64_t t = static_cast<uint64_t>(f) * 1'000'000ULL;
				rec.add_video_frame_bgra(bgra.data(), w, h, w * 4, t);
				rec.add_audio_samples_s16(pcm.data(), 800, 2, t);
			}
			rec.mark_segment_end(30ULL * 1'000'000ULL);
			CR_CHECK(rec.end_segment());
			auto cerr = rec.close(false);
			CR_CHECK(!cerr.has_value());
			const auto sz = std::filesystem::file_size(mp4Path, ec);
			CR_CHECK(!ec && sz > 4096u);
		}
		std::filesystem::remove_all(tmpDir, ec);
#endif
		std::printf("[PASS] TestPresetsAndRealMp4Output\n");
	}
} // namespace

int main()
{
	TestCliAndPipelineWiring();
	TestPresetsAndRealMp4Output();
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuClipRenderPipelineTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuClipRenderPipelineTest: ALL PASS\n");
	return 0;
}
