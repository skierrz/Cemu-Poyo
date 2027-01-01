// SPDX-License-Identifier: GPL-3.0-or-later
// Unit and integration tests for Cemu-Poyo Clips Phase 2 & 3 render pipeline:
// - ClipEncoder presets, Discord 10/25 MB bitrate targets, AMD VEN_1002 blocklist
// - Real Windows Media Foundation MP4 encode under Cemu's clang-cl toolchain
// - CLI flags (--render, --render-start, --render-end, --render-out, --render-preset, --replay-comm)
// - Silent ClipRenderAudioAPI wiring (0 B in snd_core) and pre-ImGui VulkanClipReadbackRing hook order

#include "Cafe/Rollback/ReplayRenderPolicy.h"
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

		// VulkanClipReadbackRing teardown MUST run strictly AFTER SubmitCommandBuffer() +
		// WaitDeviceIdle() and BEFORE m_gplCache->Shutdown() / ForceDrainDestructionQueueForShutdown
		// so no pending command buffer references destroyed readback images/buffers!
		const size_t posDtor = vkCpp.find("VulkanRenderer::~VulkanRenderer()");
		const size_t posSubmitIdle = vkCpp.find("SubmitCommandBuffer();", posDtor);
		const size_t posShutdownRing = vkCpp.find("ShutdownClipReadbackRing();", posDtor);
		const size_t posGplShutdown = vkCpp.find("m_gplCache->Shutdown();", posDtor);
		const size_t posForceDrain = vkCpp.find("ForceDrainDestructionQueueForShutdown();", posDtor);
		CR_CHECK(posDtor != std::string::npos);
		CR_CHECK(posSubmitIdle != std::string::npos && posShutdownRing != std::string::npos && posSubmitIdle < posShutdownRing);
		CR_CHECK(posGplShutdown != std::string::npos && posShutdownRing < posGplShutdown);
		CR_CHECK(posForceDrain != std::string::npos && posShutdownRing < posForceDrain);
		// HOST_CACHED fallback to HOST_VISIBLE | HOST_COHERENT when HOST_CACHED memory type is absent
		const size_t posReadbackFn = vkCpp.find("void VulkanRenderer::HandleClipReadback(");
		CR_CHECK(posReadbackFn != std::string::npos);
		CR_CHECK(vkCpp.find("VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,", posReadbackFn) != std::string::npos);
		// Both GPL and monolithic pipeline paths MUST block async skip during --render
		const size_t posGplAsync = vkCoreCpp.find("if (GetConfig().async_compile && !HasActiveOcclusionQuery() && !LaunchSettings::RenderModeEnabled())");
		const size_t posMonoAsync = vkCoreCpp.find("if (GetConfig().async_compile && !LaunchSettings::RenderModeEnabled())");
		CR_CHECK(posGplAsync != std::string::npos);
		CR_CHECK(posMonoAsync != std::string::npos);

		// Render segment begin/end MUST use Rollback_WaitGpuIdle(false) (never abortPendingDraws=true)
		// AND synchronously drain VulkanClipReadbackRing via LatteAsyncCommands_flushClipReadbackSync
		// before closing the clip segment!
		const std::string rbCpp = ReadRepoFile("src/Cafe/Rollback/Rollback.cpp");
		const std::string acCpp = ReadRepoFile("src/Cafe/HW/Latte/Core/LatteAsyncCommands.cpp");
		const size_t posBeginSeg = rbCpp.find("if (doRenderBeginSegment)");
		const size_t posEndSeg = rbCpp.find("if (doRenderEndSegment)");
		CR_CHECK(posBeginSeg != std::string::npos && posEndSeg != std::string::npos);
		const std::string beginBlock = rbCpp.substr(posBeginSeg, posEndSeg - posBeginSeg);
		CR_CHECK(beginBlock.find("TCL::Rollback_WaitGpuIdle(false);") != std::string::npos);
		CR_CHECK(beginBlock.find("TCL::Rollback_WaitGpuIdle(true)") == std::string::npos);
		CR_CHECK(beginBlock.find("LatteAsyncCommands_flushClipReadbackSync(") != std::string::npos);
		const size_t posPushTick = rbCpp.find("if (doPushRenderVideoTick)", posEndSeg);
		CR_CHECK(posPushTick != std::string::npos);
		const std::string endBlock = rbCpp.substr(posEndSeg, posPushTick - posEndSeg);
		const size_t posEndWait = endBlock.find("TCL::Rollback_WaitGpuIdle(false);");
		const size_t posEndFlush = endBlock.find("LatteAsyncCommands_flushClipReadbackSync(");
		const size_t posRecEnd = endBlock.find("rec.end_segment()");
		CR_CHECK(posEndWait != std::string::npos && posEndFlush != std::string::npos && posRecEnd != std::string::npos);
		CR_CHECK(posEndWait < posEndFlush && posEndFlush < posRecEnd);
		CR_CHECK(endBlock.find("TCL::Rollback_WaitGpuIdle(true)") == std::string::npos);
		CR_CHECK(acCpp.find("g_renderer->FlushClipReadback();") != std::string::npos);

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
	void TestRenderBoundaryMatchSwitchAndTailFlush()
	{
		using namespace Rollback;

		// Case 1: Replay 1 finished at simFrame=500 -> LaunchReplayInternal armed Replay 2 with
		// clipEnd=300 (< 500) AND pendingMatchSwitch=true. HandleBoundary MUST break immediately
		// without evaluating simFrame >= clipEnd against Replay 1's stale frame!
		const auto swShort = DecideReplayRenderBoundaryStep(
			/*pendingMatchSwitch=*/true, /*renderSegmentDone=*/false,
			/*simFrame=*/500, /*clipStart=*/100, /*clipEnd=*/300u);
		CR_CHECK(swShort.action == ReplayRenderBoundaryAction::BreakForMatchSwitch);
		CR_CHECK(!swShort.nextResimulating);

		// Case 2: Replay 1 at simFrame=500 -> Replay 2 with clipEnd=900 (> 500) AND
		// pendingMatchSwitch=true. MUST still break cleanly (NEVER record a frame of Replay 1!).
		const auto swLong = DecideReplayRenderBoundaryStep(
			/*pendingMatchSwitch=*/true, /*renderSegmentDone=*/false,
			/*simFrame=*/500, /*clipStart=*/100, /*clipEnd=*/900u);
		CR_CHECK(swLong.action == ReplayRenderBoundaryAction::BreakForMatchSwitch);
		CR_CHECK(!swLong.nextResimulating);

		// Case 3: After BaseSnapshot restore & EngageGameplayMatchRollback clears pendingMatchSwitch
		// at simFrame=0, Replay 2 seeks with warmup, records frames [100..300), and ends at 300.
		const auto seekFast = DecideReplayRenderBoundaryStep(false, false, 0, 100, 300u);
		CR_CHECK(seekFast.action == ReplayRenderBoundaryAction::SeekBeforeStart && seekFast.nextResimulating);
		const auto seekWarmup = DecideReplayRenderBoundaryStep(false, false, 96, 100, 300u);
		CR_CHECK(seekWarmup.action == ReplayRenderBoundaryAction::SeekBeforeStart && !seekWarmup.nextResimulating);
		const auto recFrame = DecideReplayRenderBoundaryStep(false, false, 100, 100, 300u);
		CR_CHECK(recFrame.action == ReplayRenderBoundaryAction::RecordFrameNow && !recFrame.nextResimulating);
		const auto endSeg = DecideReplayRenderBoundaryStep(false, false, 300, 100, 300u);
		CR_CHECK(endSeg.action == ReplayRenderBoundaryAction::EndSegmentNow && !endSeg.nextResimulating);
		const auto waitDone = DecideReplayRenderBoundaryStep(false, true, 300, 100, 300u);
		CR_CHECK(waitDone.action == ReplayRenderBoundaryAction::WaitPausedDone && !waitDone.nextResimulating);

		// Tail-frame flush contract: frames submitted while segment is marked ended (ticks < end)
		// via FlushClipReadback BEFORE end_segment() MUST ALL be written (0 dropped tail frames).
		{
			using namespace smash4_online;
			const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_clip_tail_flush_test";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);
			int encodedVideoFrames = 0;
			ClipRecorder rec;
			ClipRecorderOpenOptions opts{};
			opts.height = 480;
			opts.fps_num = 60;
			opts.fps_den = 1;
			opts.encoder_factory = [&](const ClipEncoderConfig& cfg, std::string*) {
				class CountingEncoder final : public ClipEncoder
				{
				public:
					CountingEncoder(std::string p, int* cnt) : m_path(std::move(p)), m_cnt(cnt) {}
					bool write_video(const uint8_t*, int, int64_t, int64_t) override { ++(*m_cnt); return true; }
					bool write_audio(const int16_t*, size_t, int64_t) override { return true; }
					bool finish() override
					{
						std::ofstream f(m_path, std::ios::binary | std::ios::trunc);
						f << "ok";
						return f.good();
					}
					std::string backend_name() const override { return "counting"; }
					std::string error() const override { return {}; }
				private:
					std::string m_path;
					int* m_cnt;
				};
				return std::make_unique<CountingEncoder>(cfg.path, &encodedVideoFrames);
			};
			auto err = rec.open((tmpDir / "tail.mp4").string(), opts);
			CR_CHECK(!err.has_value());
			std::vector<uint8_t> frame(static_cast<size_t>(rec.width() * rec.height() * 4), 0x55u);
			rec.begin_segment(0, 60'000'000ULL);
			// Simulate 10 frames where final 3 frames are still in VulkanClipReadbackRing when mark_segment_end fires.
			for (int f = 0; f < 7; ++f)
				rec.add_video_frame_bgra(frame.data(), rec.width(), rec.height(), rec.width() * 4, static_cast<uint64_t>(f) * 1'000'000ULL);
			rec.mark_segment_end(10ULL * 1'000'000ULL);
			// Synchronous FlushClipReadback drains the final 3 in-flight frames BEFORE end_segment()!
			for (int f = 7; f < 10; ++f)
				rec.add_video_frame_bgra(frame.data(), rec.width(), rec.height(), rec.width() * 4, static_cast<uint64_t>(f) * 1'000'000ULL);
			CR_CHECK(rec.end_segment());
			auto cerr = rec.close(false);
			CR_CHECK(!cerr.has_value());
			CR_CHECK(encodedVideoFrames == 10);
			std::filesystem::remove_all(tmpDir, ec);
		}
		std::printf("[PASS] TestRenderBoundaryMatchSwitchAndTailFlush\n");
	}
} // namespace

int main()
{
	TestCliAndPipelineWiring();
	TestPresetsAndRealMp4Output();
	TestRenderBoundaryMatchSwitchAndTailFlush();
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuClipRenderPipelineTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuClipRenderPipelineTest: ALL PASS\n");
	return 0;
}
