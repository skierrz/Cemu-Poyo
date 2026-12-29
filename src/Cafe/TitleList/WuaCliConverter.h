#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace WuaCliConverter
{
	using ProgressCallback = std::function<void(uint32_t percent, uint64_t bytesWritten)>;

	// Headless, zero-GUI conversion of one or more Wii U titles (NUS title.tmd,
	// unpacked code/content/meta directory, or WUD/WUX) into a single compressed .wua archive.
	// Never mutates or deletes any input files.
	bool ConvertTitlesToWua(
		const std::vector<fs::path>& inputPaths,
		const fs::path& outputPath,
		const ProgressCallback& onProgress,
		std::string& errorOut);

	// Entry point invoked from main()/wWinMain() when --convert-wua is passed.
	// Emits `WUA_PROGRESS <0..100> <bytesWritten>` lines to stdout and returns 0 on success, 1 on failure.
	int RunFromLaunchSettings();

	// Flushes CLI stdout/stderr and terminates the headless converter process immediately
	// without running CRT atexit / global static destructors (matching CemuApp::OnExit()).
	[[noreturn]] void ExitHeadlessProcess(int exitCode);
} // namespace WuaCliConverter
