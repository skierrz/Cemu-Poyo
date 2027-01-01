// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for BackgroundAudio focus-mute policy, CemuConfig <BackgroundAudio>
// persistence, CemuApp wxEVT_ACTIVATE_APP wiring, and QuickChat quick-chat.json hot-reload.

#include "audio/BackgroundAudioPolicy.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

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

#define BA_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadRepoFile(const char* relPath)
	{
		const std::filesystem::path p = std::filesystem::path(CEMU_REPO_ROOT_DIR) / relPath;
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs.is_open())
			return {};
		return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	}

	void TestBackgroundAudioPolicy()
	{
		// Default backgroundAudio == true: never mute on unfocus.
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(80, true, true) == 80);
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(80, false, true) == 80);
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(0, false, true) == 0);
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(140, true, true) == 100);
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(-10, true, true) == 0);

		// When backgroundAudio == false: mute cleanly to 0 while unfocused, restore on focus.
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(75, true, false) == 75);
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(75, false, false) == 0);
		BA_CHECK(AudioPolicy::ComputeEffectiveVolume(75, true, false) == 75);

		// Env override parsing & resolution precedence: testOverride > env > config.
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(true, std::nullopt, nullptr) == true);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(false, std::nullopt, nullptr) == false);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(true, std::nullopt, "0") == false);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(true, std::nullopt, "false") == false);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(false, std::nullopt, "1") == true);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(false, std::nullopt, "true") == true);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(true, std::nullopt, "garbage") == true);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(true, false, "1") == false);
		BA_CHECK(AudioPolicy::ResolveBackgroundAudioEnabled(false, true, "0") == true);

		std::printf("[PASS] TestBackgroundAudioPolicy\n");
	}

	void TestCemuWiringInvariants()
	{
		const std::string cfgH = ReadRepoFile("src/config/CemuConfig.h");
		const std::string cfgCpp = ReadRepoFile("src/config/CemuConfig.cpp");
		const std::string audioCpp = ReadRepoFile("src/audio/IAudioAPI.cpp");
		const std::string appCpp = ReadRepoFile("src/gui/wxgui/CemuApp.cpp");

		BA_CHECK(cfgH.find("bool background_audio = true;") != std::string::npos);
		BA_CHECK(cfgCpp.find("audio.get(\"BackgroundAudio\", true)") != std::string::npos);
		BA_CHECK(cfgCpp.find("audio.set(\"BackgroundAudio\", background_audio)") != std::string::npos);
		BA_CHECK(audioCpp.find("FORGLORY_BACKGROUND_AUDIO") != std::string::npos);
		BA_CHECK(audioCpp.find("IAudioAPI::SetWindowFocused") != std::string::npos);
		BA_CHECK(audioCpp.find("AudioPolicy::ComputeEffectiveVolume") != std::string::npos);
		BA_CHECK(appCpp.find("IAudioAPI::SetWindowFocused(active)") != std::string::npos);

		std::printf("[PASS] TestCemuWiringInvariants\n");
	}

	void TestQuickChatDiskLoadAndDpad()
	{
		const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "cemu_wave1a_quickchat_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		// Write custom 16-slot quick-chat.json (including an intentionally empty slot).
		{
			std::ofstream ofs(tmpDir / "quick-chat.json", std::ios::binary);
			ofs << R"([
				"glhf", "runback", "", "nice",
				"wp", "fun set", "ty", "clean",
				"my bad", "oops", "lmao", "no way",
				"brb 1m", "lag?", "last one", "ggs!"
			])";
		}

		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 0, "");
		ForGloryOnline::CoreBackend::QuickChatSetOnCss(true);

		std::string sent;
		auto view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		BA_CHECK(view.messages.size() == 16u);
		BA_CHECK(view.messages[0] == "glhf");
		BA_CHECK(view.messages[1] == "runback");
		BA_CHECK(view.messages[2].empty());
		BA_CHECK(view.messages[15] == "ggs!");
		BA_CHECK(!view.open);

		// Press D-pad Up (0x0008): opens group 0 and strips D-pad bit.
		uint16_t pad = 0x0008u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		BA_CHECK((pad & 0x000Fu) == 0u);
		view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		BA_CHECK(view.open);
		BA_CHECK(view.group == 0);
		BA_CHECK(sent.empty());

		// Release D-pad, then press B (0x0200) to cancel compass without sending.
		pad = 0u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		pad = 0x0200u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		BA_CHECK((pad & 0x0200u) == 0u);
		view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		BA_CHECK(!view.open);
		BA_CHECK(sent.empty());

		// Release B, press D-pad Left (0x0001 -> group 3), release, press D-pad Left (dir 3 -> slot 15 "ggs!").
		pad = 0u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		pad = 0x0001u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		BA_CHECK((pad & 0x000Fu) == 0u);
		pad = 0u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		pad = 0x0001u;
		ForGloryOnline::CoreBackend::QuickChatFilterPad(0, &pad);
		BA_CHECK((pad & 0x000Fu) == 0u);
		view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		BA_CHECK(!view.open);
		BA_CHECK(sent == "ggs!");

		// Hot-reload when quick-chat.json is updated on disk (legacy bare JSON array).
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		{
			std::ofstream ofs(tmpDir / "quick-chat.json", std::ios::binary);
			ofs << R"(["updated first", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15", "16"])";
		}
		// Force a fresh timestamp bump on filesystems with coarse mtime granularity.
		const auto bumped = std::filesystem::last_write_time(tmpDir / "quick-chat.json", ec) + std::chrono::seconds(2);
		std::filesystem::last_write_time(tmpDir / "quick-chat.json", bumped, ec);

		ForGloryOnline::CoreBackend::QuickChatSetDefaultPhrasesIfEmpty();
		view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		BA_CHECK(view.messages.size() == 16u);
		BA_CHECK(view.messages[0] == "updated first");
		BA_CHECK(view.messages[15] == "16");

		// Hot-reload launcher object schema: {"version":1,"messages":[16 strings]}.
		{
			std::ofstream ofs(tmpDir / "quick-chat.json", std::ios::binary);
			ofs << R"({"version":1,"messages":["GGs!","One more?","BRB","GLHF","Nice stock!","LOL","Nerf Puff","My b","Gotta go","Play later","Lag","One sec","Well played","Thanks","Too good","Fun set!"]})";
		}
		const auto bumpedObj = std::filesystem::last_write_time(tmpDir / "quick-chat.json", ec) + std::chrono::seconds(4);
		std::filesystem::last_write_time(tmpDir / "quick-chat.json", bumpedObj, ec);

		ForGloryOnline::CoreBackend::QuickChatSetDefaultPhrasesIfEmpty();
		view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		BA_CHECK(view.messages.size() == 16u);
		BA_CHECK(view.messages[0] == "GGs!");
		BA_CHECK(view.messages[1] == "One more?");
		BA_CHECK(view.messages[4] == "Nice stock!");
		BA_CHECK(view.messages[12] == "Well played");
		BA_CHECK(view.messages[15] == "Fun set!");

		// Removing quick-chat.json restores exact DEFAULT_QUICK_CHAT 1:1 parity with app/src/common/quick_chat.ts.
		std::filesystem::remove(tmpDir / "quick-chat.json", ec);
		ForGloryOnline::CoreBackend::QuickChatSetDefaultPhrasesIfEmpty();
		view = ForGloryOnline::CoreBackend::QuickChatTick(sent);
		const std::vector<std::string> expectedDefaults = {
			"ggs", "brb", "good luck", "one more",
			"sorry", "lol", "nerf jigglypuff", "my b",
			"gotta go", "let's play again later", "bad connection", "one sec",
			"well played", "thanks", "too good", "that was fun",
		};
		BA_CHECK(view.messages == expectedDefaults);

		ForGloryOnline::CoreBackend::QuickChatSetOnCss(false);
		std::filesystem::remove_all(tmpDir, ec);

		std::printf("[PASS] TestQuickChatDiskLoadAndDpad\n");
	}
} // namespace

int main()
{
	TestBackgroundAudioPolicy();
	TestCemuWiringInvariants();
	TestQuickChatDiskLoadAndDpad();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuBackgroundAudioTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuBackgroundAudioTest CHECKS PASSED\n");
	return 0;
}
