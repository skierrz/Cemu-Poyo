// Unit tests for WuaCliConverterPolicy: path containment guards, progress math,
// and real ZArchiveWriter / ZArchiveReader root verification.

#include "Cafe/TitleList/WuaCliConverterPolicy.h"

#include <zarchive/zarchivereader.h>
#include <zarchive/zarchivewriter.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, const char* msg, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, line, msg, expr);
			++g_failures;
		}
	}

#define CHECK(cond, msg) Check((cond), #cond, (msg), __LINE__)

	struct TestArchiveWriterCtx
	{
		std::filesystem::path outputPath;
		std::ofstream stream;
		bool valid = true;

		static void NewOutputFile(const int32_t /*partIndex*/, void* rawCtx)
		{
			auto* ctx = static_cast<TestArchiveWriterCtx*>(rawCtx);
			ctx->stream.open(ctx->outputPath, std::ios::binary | std::ios::trunc);
			if (!ctx->stream.is_open())
				ctx->valid = false;
		}

		static void WriteOutputData(const void* data, size_t length, void* rawCtx)
		{
			auto* ctx = static_cast<TestArchiveWriterCtx*>(rawCtx);
			if (!ctx->stream.is_open())
			{
				ctx->valid = false;
				return;
			}
			ctx->stream.write(static_cast<const char*>(data), static_cast<std::streamsize>(length));
			if (!ctx->stream.good())
				ctx->valid = false;
		}
	};

	void TestOutputInsideInputGuard()
	{
		const std::filesystem::path baseDir = std::filesystem::temp_directory_path() / "wua_policy_guard_test";
		const std::filesystem::path wupBase = baseDir / "WUP_Base";
		const std::filesystem::path unpackedUpdate = baseDir / "Unpacked_Update";
		const std::vector<std::filesystem::path> inputs = {
			wupBase / "title.tmd",
			unpackedUpdate / "code" / "cross_f.rpx",
		};

		CHECK(WuaCliConverterPolicy::IsOutputPathInsideAnyInput(wupBase / "out.wua", inputs),
			"output inside WUP title.tmd parent folder must be blocked");
		CHECK(WuaCliConverterPolicy::IsOutputPathInsideAnyInput(wupBase / "sub" / "out.wua", inputs),
			"output nested inside WUP folder must be blocked");
		CHECK(WuaCliConverterPolicy::IsOutputPathInsideAnyInput(unpackedUpdate / "out.wua", inputs),
			"output inside unpacked title root (from code/*.rpx input) must be blocked");
		CHECK(!WuaCliConverterPolicy::IsOutputPathInsideAnyInput(baseDir / "WUP_Base_converted" / "out.wua", inputs),
			"sibling folder sharing prefix must NOT be falsely blocked");
		CHECK(!WuaCliConverterPolicy::IsOutputPathInsideAnyInput(baseDir / "Smash4.wua", inputs),
			"output in parent directory outside input folders must be allowed");
#if defined(_WIN32)
		CHECK(WuaCliConverterPolicy::IsOutputPathInsideAnyInput(baseDir / "wup_base" / "OUT.WUA", inputs),
			"Windows case-insensitive containment must block mismatched case");
#endif
	}

	void TestProgressMath()
	{
		CHECK(WuaCliConverterPolicy::ComputeWuaCopyPercent(0, 0) == 0u, "zero total returns 0");
		CHECK(WuaCliConverterPolicy::ComputeWuaCopyPercent(0, 1000) == 0u, "zero copied returns 0");
		CHECK(WuaCliConverterPolicy::ComputeWuaCopyPercent(500, 1000) == 49u, "half copied returns 49");
		CHECK(WuaCliConverterPolicy::ComputeWuaCopyPercent(1000, 1000) == 99u, "full copied caps at 99 before Finalize");
		CHECK(WuaCliConverterPolicy::ComputeWuaCopyPercent(2000, 1000) == 99u, "over-read clamps at 99");
		const uint64_t hugeTotal = 20ull * 1024ull * 1024ull * 1024ull;
		CHECK(WuaCliConverterPolicy::ComputeWuaCopyPercent(hugeTotal / 2ull, hugeTotal) == 49u, "20 GiB progress does not overflow");
	}

	void TestArchiveRootValidation()
	{
		const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "wua_cli_policy_zarchive_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);
		const std::filesystem::path archivePath = tmpDir / "sample.wua";

		{
			TestArchiveWriterCtx ctx;
			ctx.outputPath = archivePath;
			ZArchiveWriter writer(&TestArchiveWriterCtx::NewOutputFile, &TestArchiveWriterCtx::WriteOutputData, &ctx);
			CHECK(ctx.valid, "ZArchiveWriter created output file");
			writer.MakeDir("0005000010144f00_v0/meta", true);
			writer.StartNewFile("0005000010144f00_v0/meta/meta.xml");
			const char metaBytes[] = "<menu/>";
			writer.AppendData(metaBytes, std::strlen(metaBytes));
			writer.MakeDir("0005000e10144f00_v304/code", true);
			writer.StartNewFile("0005000e10144f00_v304/code/app.xml");
			const char appBytes[] = "<app/>";
			writer.AppendData(appBytes, std::strlen(appBytes));
			writer.Finalize();
			ctx.stream.close();
			CHECK(ctx.valid, "ZArchiveWriter finalized cleanly");
		}

		std::unique_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromFile(archivePath));
		CHECK(reader != nullptr, "ZArchiveReader opens generated sample.wua");
		if (reader)
		{
			std::string missing;
			CHECK(WuaCliConverterPolicy::ValidateWuaArchiveTitleRoots(
				      *reader, { "0005000010144f00_v0", "0005000e10144f00_v304/" }, missing),
				"existing base + update roots validate cleanly");
			CHECK(missing.empty(), "missingRootOut stays empty on success");

			CHECK(!WuaCliConverterPolicy::ValidateWuaArchiveTitleRoots(
				      *reader, { "0005000010144f00_v0", "0005000c10144f00_v16" }, missing),
				"missing DLC root fails validation");
			CHECK(missing == "0005000c10144f00_v16", "missingRootOut reports exact missing root");
		}
		reader.reset();
		std::filesystem::remove_all(tmpDir, ec);
	}
} // namespace

int main()
{
	TestOutputInsideInputGuard();
	TestProgressMath();
	TestArchiveRootValidation();
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuWuaCliConverterTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuWuaCliConverterTest: ALL CHECKS PASSED\n");
	return 0;
}
