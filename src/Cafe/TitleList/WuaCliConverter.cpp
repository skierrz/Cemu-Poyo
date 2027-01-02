#include "Cafe/TitleList/WuaCliConverter.h"
#include "Cafe/TitleList/WuaCliConverterPolicy.h"

#include "Cafe/Filesystem/FST/FST.h"
#include "Cafe/Filesystem/FST/KeyCache.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/TitleList/TitleInfo.h"
#include "Common/FileStream.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "util/crypto/aes128.h"
#include "util/helpers/helpers.h"

#include <zarchive/zarchivereader.h>
#include <zarchive/zarchivewriter.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <utility>

#if BOOST_OS_WINDOWS
#include <shlobj.h>
#include <windows.h>
#endif

void requireConsole();

namespace WuaCliConverter
{
	namespace
	{
		void WriteCliLine(bool isErr, const std::string& line)
		{
#if BOOST_OS_WINDOWS
			HANDLE h = GetStdHandle(isErr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
			if (h != nullptr && h != INVALID_HANDLE_VALUE)
			{
				const DWORD ft = GetFileType(h);
				if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK)
				{
					std::string payload = line;
					payload.push_back('\n');
					DWORD written = 0;
					WriteFile(h, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
					return;
				}
			}
#endif
			FILE* stream = isErr ? stderr : stdout;
			std::fwrite(line.data(), 1, line.size(), stream);
			std::fputc('\n', stream);
			std::fflush(stream);
		}

		void FlushCliStreams()
		{
			std::fflush(stdout);
			std::fflush(stderr);
#if BOOST_OS_WINDOWS
			for (DWORD stdId : { STD_OUTPUT_HANDLE, STD_ERROR_HANDLE })
			{
				HANDLE h = GetStdHandle(stdId);
				if (h != nullptr && h != INVALID_HANDLE_VALUE)
				{
					// Flush disk-backed redirected stdout/stderr cleanly before immediate exit.
					// On pipes, WriteCliLine already writes directly via WriteFile() into the kernel
					// pipe buffer, whereas FlushFileBuffers() on a Windows pipe blocks until the
					// reader drains every byte (which would deadlock callers waiting for exit first).
					if (GetFileType(h) == FILE_TYPE_DISK)
						FlushFileBuffers(h);
				}
			}
#endif
		}

		fs::path ResolveExecutablePathHeadless()
		{
#if BOOST_OS_WINDOWS
			std::wstring buf(4096, L'\0');
			const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
			if (len > 0 && len < buf.size())
			{
				buf.resize(len);
				return fs::path(buf);
			}
			return fs::current_path() / L"Cemu.exe";
#else
			std::error_code ec;
			fs::path p = fs::read_symlink("/proc/self/exe", ec);
			if (!ec && !p.empty())
				return p;
			return fs::current_path() / "Cemu";
#endif
		}

		fs::path ResolvePortableDirEnvHeadless()
		{
			std::error_code ec;
#if BOOST_OS_WINDOWS
			for (const wchar_t* varName : { L"CEMU_PORTABLE_DIR", L"FORGLORY_CEMU_USER_DIR" })
			{
				if (const wchar_t* wraw = _wgetenv(varName); wraw && wraw[0] != L'\0')
				{
					fs::path p(wraw);
					if (fs::is_directory(p, ec))
						return p;
				}
			}
#endif
			for (const char* varName : { "CEMU_PORTABLE_DIR", "FORGLORY_CEMU_USER_DIR" })
			{
				if (const char* raw = std::getenv(varName); raw && raw[0] != '\0')
				{
					fs::path p = _utf8ToPath(raw);
					if (fs::is_directory(p, ec))
						return p;
				}
			}
			return {};
		}

		void InitActiveSettingsHeadless()
		{
			std::error_code ec;
			const fs::path exePath = ResolveExecutablePathHeadless();
			const fs::path dataPath = exePath.parent_path();
			fs::path userDataPath;
			bool isPortable = false;

			const fs::path portableOverride = ResolvePortableDirEnvHeadless();
			if (!portableOverride.empty())
			{
				isPortable = true;
				userDataPath = portableOverride;
			}
			else if (fs::is_directory(dataPath / "portable", ec))
			{
				isPortable = true;
				userDataPath = dataPath / "portable";
			}
			else if (fs::exists(dataPath / "settings.xml", ec))
			{
				isPortable = true;
				userDataPath = dataPath;
			}
			else
			{
#if BOOST_OS_WINDOWS
				PWSTR roamingRaw = nullptr;
				if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roamingRaw)) && roamingRaw)
				{
					userDataPath = fs::path(roamingRaw) / L"Cemu";
					CoTaskMemFree(roamingRaw);
				}
				else
				{
					if (roamingRaw)
						CoTaskMemFree(roamingRaw);
					userDataPath = dataPath;
				}
#else
				const char* xdg = std::getenv("XDG_DATA_HOME");
				const char* home = std::getenv("HOME");
				if (xdg && xdg[0])
					userDataPath = _utf8ToPath(xdg) / "Cemu";
				else if (home && home[0])
					userDataPath = _utf8ToPath(home) / ".local/share/Cemu";
				else
					userDataPath = dataPath;
#endif
			}

			fs::create_directories(userDataPath, ec);
			std::set<fs::path> failedWriteAccess;
			ActiveSettings::SetPaths(isPortable, exePath, userDataPath, userDataPath, userDataPath, dataPath, failedWriteAccess);
		}

		fs::path NormalizeInputPath(const fs::path& rawPath)
		{
			std::error_code ec;
			if (fs::is_directory(rawPath, ec))
			{
				const bool isUnpacked =
					fs::exists(rawPath / "code", ec) &&
					fs::exists(rawPath / "content", ec) &&
					fs::exists(rawPath / "meta", ec);
				if (!isUnpacked && fs::is_regular_file(rawPath / "title.tmd", ec))
					return rawPath / "title.tmd";
			}
			return rawPath;
		}

		std::string DescribeTitleError(const fs::path& inputPath, const TitleInfo& info)
		{
			const std::string pathUtf8 = _pathToUtf8(inputPath);
			const auto reason = info.GetInvalidReason();
			const auto fmt = info.GetFormat();
			if (reason == TitleInfo::InvalidReason::NO_DISC_KEY)
			{
				return fmt::format("Decryption failed for '{}': missing disc key in keys.txt.", pathUtf8);
			}
			if (reason == TitleInfo::InvalidReason::NO_TITLE_TIK)
			{
				if (fmt == TitleInfo::TitleDataFormat::NUS)
					return fmt::format("Decryption failed for '{}': missing title.tik or invalid title ticket in WUP folder.", pathUtf8);
				if (fmt == TitleInfo::TitleDataFormat::WUD)
					return fmt::format("Decryption failed for '{}': missing title key or disc key in keys.txt.", pathUtf8);
				return fmt::format("Invalid title '{}': missing required meta/code XML files.", pathUtf8);
			}
			if (reason == TitleInfo::InvalidReason::BAD_PATH_OR_INACCESSIBLE)
			{
				return fmt::format("Input path is missing or inaccessible: '{}'.", pathUtf8);
			}

			std::error_code ec;
			const bool looksNus =
				fmt == TitleInfo::TitleDataFormat::NUS ||
				WuaCliConverterPolicy::ToLowerAscii(inputPath.filename().generic_string()) == "title.tmd" ||
				(fs::is_directory(inputPath, ec) && fs::is_regular_file(inputPath / "title.tmd", ec));
			if (looksNus)
			{
				const fs::path wupDir = fs::is_directory(inputPath, ec) ? inputPath : inputPath.parent_path();
				if (!fs::is_regular_file(wupDir / "title.tik", ec))
				{
					return fmt::format("Decryption failed for '{}': missing title.tik in WUP folder.", pathUtf8);
				}
				FSTVolume::ErrorCode fstErr = FSTVolume::ErrorCode::UNKNOWN_ERROR;
				std::unique_ptr<FSTVolume> probe(FSTVolume::OpenFromContentFolder(wupDir, &fstErr));
				if (!probe)
				{
					if (fstErr == FSTVolume::ErrorCode::TITLE_TIK_MISSING)
						return fmt::format("Decryption failed for '{}': missing title.tik in WUP folder.", pathUtf8);
					if (fstErr == FSTVolume::ErrorCode::BAD_TITLE_TMD)
						return fmt::format("Invalid WUP title '{}': title.tmd is corrupt or unreadable.", pathUtf8);
					if (fstErr == FSTVolume::ErrorCode::BAD_TITLE_TIK)
						return fmt::format("Decryption failed for '{}': title.tik is corrupt or unreadable.", pathUtf8);
					if (fstErr == FSTVolume::ErrorCode::DISC_KEY_MISSING)
						return fmt::format("Decryption failed for '{}': missing disc key in keys.txt.", pathUtf8);
					return fmt::format("Decryption failed for '{}': missing .app content file, invalid title key, or corrupt WUP title.", pathUtf8);
				}
				return fmt::format("Invalid WUP title '{}': missing or corrupt code/app.xml, code/cos.xml, or meta/meta.xml.", pathUtf8);
			}

			return fmt::format("Unsupported or unreadable Wii U title input: '{}'.", pathUtf8);
		}

		struct HeadlessWriterContext
		{
			fs::path outputPath;
			FileStream* fs = nullptr;
			ZArchiveWriter* zaWriter = nullptr;
			bool isValid = false;
			bool writeFailed = false;
			bool readTruncated = false;
			std::string failedStage;
			std::string failedFilePath;
			std::string failedDetail;
			sint32 failedFscStatus = FSC_STATUS_OK;
			uint64_t failedExpectedBytes = 0;
			uint64_t failedCopiedBytes = 0;
			std::vector<uint8> transferBuffer;
			uint64_t totalInputBytes = 0;
			uint64_t transferredInputBytes = 0;
			uint64_t compressedBytesWritten = 0;
			uint32_t lastReportedPercent = UINT32_MAX;
			std::chrono::steady_clock::time_point lastReportTime{};
			ProgressCallback onProgress;

			void EmitProgress(uint32_t pct, bool force)
			{
				if (!onProgress)
					return;
				const auto now = std::chrono::steady_clock::now();
				const bool elapsedEnough =
					lastReportedPercent == UINT32_MAX ||
					(now - lastReportTime) >= std::chrono::milliseconds(250);
				if (force || (pct != lastReportedPercent && (pct > lastReportedPercent || elapsedEnough)))
				{
					lastReportedPercent = pct;
					lastReportTime = now;
					onProgress(pct, compressedBytesWritten);
				}
			}

			static void NewOutputFile(const int32_t /*partIndex*/, void* _ctx)
			{
				auto* ctx = static_cast<HeadlessWriterContext*>(_ctx);
				ctx->fs = FileStream::createFile2(ctx->outputPath);
				if (!ctx->fs)
					ctx->isValid = false;
			}

			static void WriteOutputData(const void* data, size_t length, void* _ctx)
			{
				auto* ctx = static_cast<HeadlessWriterContext*>(_ctx);
				if (!ctx->fs || ctx->writeFailed)
					return;
				const uint8_t* ptr = static_cast<const uint8_t*>(data);
				size_t remaining = length;
				while (remaining > 0)
				{
					const sint32 chunk = static_cast<sint32>(std::min<size_t>(remaining, 0x40000000u));
					const sint32 written = ctx->fs->writeData(ptr, chunk);
					if (written != chunk)
					{
						ctx->writeFailed = true;
						return;
					}
					ptr += chunk;
					remaining -= static_cast<size_t>(chunk);
					ctx->compressedBytesWritten += static_cast<uint64_t>(chunk);
				}
			}

			bool RecursivelyCountFiles(const std::string& fscPath)
			{
				sint32 fscStatus = FSC_STATUS_OK;
				std::unique_ptr<FSCVirtualFile> vfDir(fsc_openDirIterator(fscPath.c_str(), &fscStatus));
				if (!vfDir)
				{
					failedStage = "open_dir";
					failedFilePath = fscPath;
					failedFscStatus = fscStatus;
					return false;
				}
				FSCDirEntry dirEntry{};
				while (fsc_nextDir(vfDir.get(), &dirEntry))
				{
					if (dirEntry.isFile)
					{
						totalInputBytes += static_cast<uint64_t>(dirEntry.fileSize);
					}
					else if (dirEntry.isDirectory)
					{
						if (!RecursivelyCountFiles(fmt::format("{}{}/", fscPath, dirEntry.path)))
							return false;
					}
				}
				return true;
			}

			bool RecursivelyAddFiles(const std::string& archivePath, const std::string& fscPath)
			{
				sint32 fscStatus = FSC_STATUS_OK;
				std::unique_ptr<FSCVirtualFile> vfDir(fsc_openDirIterator(fscPath.c_str(), &fscStatus));
				if (!vfDir)
				{
					failedStage = "open_dir";
					failedFilePath = archivePath;
					failedFscStatus = fscStatus;
					return false;
				}
				zaWriter->MakeDir(archivePath.c_str(), false);
				FSCDirEntry dirEntry{};
				while (fsc_nextDir(vfDir.get(), &dirEntry))
				{
					if (dirEntry.isFile)
					{
						const std::string fullFscPath = fscPath + dirEntry.path;
						const std::string fullArchivePath = archivePath + dirEntry.path;
						std::unique_ptr<FSCVirtualFile> vFile(fsc_open(
							fullFscPath.c_str(),
							FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION,
							&fscStatus));
						if (!vFile)
						{
							failedStage = "open_file";
							failedFilePath = fullArchivePath;
							failedFscStatus = fscStatus;
							return false;
						}
						const uint64_t expectedFileBytes = vFile->fscQueryValueU64(FSC_QUERY_SIZE);
						zaWriter->StartNewFile(fullArchivePath.c_str());
						if (writeFailed)
							return false;
						transferBuffer.resize(64 * 1024);
						uint64_t copiedFileBytes = 0;
						while (true)
						{
							const uint32 readBytes = vFile->fscReadData(transferBuffer.data(), static_cast<uint32>(transferBuffer.size()));
							if (readBytes == 0)
								break;
							zaWriter->AppendData(transferBuffer.data(), readBytes);
							if (writeFailed)
								return false;
							copiedFileBytes += readBytes;
							transferredInputBytes += readBytes;
							EmitProgress(WuaCliConverterPolicy::ComputeWuaCopyPercent(transferredInputBytes, totalInputBytes), false);
						}
						if (copiedFileBytes != expectedFileBytes)
						{
							readTruncated = true;
							failedStage = "short_read";
							failedFilePath = fullArchivePath;
							failedExpectedBytes = expectedFileBytes;
							failedCopiedBytes = copiedFileBytes;
							return false;
						}
					}
					else if (dirEntry.isDirectory)
					{
						if (!RecursivelyAddFiles(
							    fmt::format("{}{}/", archivePath, dirEntry.path),
							    fmt::format("{}{}/", fscPath, dirEntry.path)))
						{
							return false;
						}
					}
				}
				return true;
			}

			bool CountTitle(TitleInfo& titleInfo)
			{
				const std::string mountPath = TitleInfo::GetUniqueTempMountingPath();
				if (!titleInfo.Mount(mountPath.c_str(), "", FSC_PRIORITY_BASE))
				{
					failedStage = "mount";
					failedDetail = DescribeTitleError(titleInfo.GetPath(), titleInfo);
					return false;
				}
				const bool ok = RecursivelyCountFiles(mountPath);
				titleInfo.Unmount(mountPath.c_str());
				return ok;
			}

			bool StoreTitle(TitleInfo& titleInfo)
			{
				const std::string mountPath = TitleInfo::GetUniqueTempMountingPath();
				if (!titleInfo.Mount(mountPath.c_str(), "", FSC_PRIORITY_BASE))
				{
					failedStage = "mount";
					failedDetail = DescribeTitleError(titleInfo.GetPath(), titleInfo);
					return false;
				}
				const std::string rootFolder = fmt::format("{:016x}_v{}/", titleInfo.GetAppTitleId(), titleInfo.GetAppTitleVersion());
				const bool ok = RecursivelyAddFiles(rootFolder, mountPath);
				titleInfo.Unmount(mountPath.c_str());
				return ok;
			}

			~HeadlessWriterContext()
			{
				delete zaWriter;
				delete fs;
			}
		};
	} // namespace

	bool ConvertTitlesToWua(
		const std::vector<fs::path>& inputPaths,
		const fs::path& outputPath,
		const ProgressCallback& onProgress,
		std::string& errorOut)
	{
		errorOut.clear();
		if (inputPaths.empty())
		{
			errorOut = "No --wua-input title paths were provided.";
			return false;
		}
		if (outputPath.empty())
		{
			errorOut = "No --wua-output destination path was provided.";
			return false;
		}
		if (WuaCliConverterPolicy::IsOutputPathInsideAnyInput(outputPath, inputPaths))
		{
			errorOut = "Output .wua path must be outside all --wua-input title folders so originals stay untouched.";
			return false;
		}

		std::vector<std::unique_ptr<TitleInfo>> titles;
		titles.reserve(inputPaths.size());
		std::vector<std::string> expectedRootDirs;
		expectedRootDirs.reserve(inputPaths.size());
		std::set<std::pair<uint64_t, uint16_t>> seenTitleVersions;

		for (const auto& rawPath : inputPaths)
		{
			const fs::path resolved = NormalizeInputPath(rawPath);
			auto info = std::make_unique<TitleInfo>(resolved);
			if (!info->IsValid())
			{
				errorOut = DescribeTitleError(rawPath, *info);
				return false;
			}
			const auto key = std::make_pair(static_cast<uint64_t>(info->GetAppTitleId()), info->GetAppTitleVersion());
			if (!seenTitleVersions.insert(key).second)
			{
				errorOut = fmt::format("Duplicate title {:016x}_v{} passed in --wua-input.", key.first, key.second);
				return false;
			}
			expectedRootDirs.push_back(fmt::format("{:016x}_v{}", key.first, key.second));
			titles.push_back(std::move(info));
		}

		std::error_code ec;
		if (outputPath.has_parent_path())
			fs::create_directories(outputPath.parent_path(), ec);

		HeadlessWriterContext ctx{};
		ctx.outputPath = outputPath;
		ctx.isValid = true;
		ctx.onProgress = onProgress;

		for (auto& title : titles)
		{
			if (!ctx.CountTitle(*title))
			{
				if (ctx.failedStage == "mount" && !ctx.failedDetail.empty())
				{
					errorOut = ctx.failedDetail;
				}
				else if (ctx.failedStage == "open_dir")
				{
					errorOut = fmt::format(
						"Failed to open directory '{}' while enumerating title {:016x}_v{} (fscStatus={}).",
						ctx.failedFilePath, title->GetAppTitleId(), title->GetAppTitleVersion(), ctx.failedFscStatus);
				}
				else
				{
					errorOut = fmt::format(
						"Failed to enumerate files for title {:016x}_v{} (stage={}, fscStatus={}).",
						title->GetAppTitleId(), title->GetAppTitleVersion(), ctx.failedStage, ctx.failedFscStatus);
				}
				return false;
			}
		}

		ctx.EmitProgress(0u, true);

		ctx.zaWriter = new ZArchiveWriter(&HeadlessWriterContext::NewOutputFile, &HeadlessWriterContext::WriteOutputData, &ctx);
		if (!ctx.isValid || !ctx.fs)
		{
			errorOut = fmt::format("Unable to create output archive '{}'.", _pathToUtf8(outputPath));
			delete ctx.zaWriter;
			ctx.zaWriter = nullptr;
			delete ctx.fs;
			ctx.fs = nullptr;
			fs::remove(outputPath, ec);
			return false;
		}

		bool ok = true;
		for (auto& title : titles)
		{
			if (!ctx.StoreTitle(*title))
			{
				ok = false;
				if (ctx.writeFailed)
				{
					errorOut = fmt::format("I/O write failure while writing '{}'.", _pathToUtf8(outputPath));
				}
				else if (ctx.failedStage == "mount" && !ctx.failedDetail.empty())
				{
					errorOut = ctx.failedDetail;
				}
				else if (ctx.readTruncated)
				{
					errorOut = fmt::format(
						"Truncated read for '{}' (read {} of {} bytes; check WUP .app files or source media).",
						ctx.failedFilePath, ctx.failedCopiedBytes, ctx.failedExpectedBytes);
				}
				else if (ctx.failedStage == "open_file")
				{
					errorOut = fmt::format(
						"Failed to open file '{}' while packing title {:016x}_v{} (fscStatus={}).",
						ctx.failedFilePath, title->GetAppTitleId(), title->GetAppTitleVersion(), ctx.failedFscStatus);
				}
				else if (ctx.failedStage == "open_dir")
				{
					errorOut = fmt::format(
						"Failed to open directory '{}' while packing title {:016x}_v{} (fscStatus={}).",
						ctx.failedFilePath, title->GetAppTitleId(), title->GetAppTitleVersion(), ctx.failedFscStatus);
				}
				else
				{
					errorOut = fmt::format(
						"Failed to pack files for title {:016x}_v{} (stage={}, fscStatus={}).",
						title->GetAppTitleId(), title->GetAppTitleVersion(), ctx.failedStage, ctx.failedFscStatus);
				}
				break;
			}
		}

		if (ok)
		{
			ctx.zaWriter->Finalize();
			if (ctx.writeFailed)
			{
				ok = false;
				errorOut = fmt::format("I/O write failure while finalizing '{}'.", _pathToUtf8(outputPath));
			}
		}

		delete ctx.zaWriter;
		ctx.zaWriter = nullptr;
		delete ctx.fs;
		ctx.fs = nullptr;

		if (!ok)
		{
			fs::remove(outputPath, ec);
			return false;
		}

		// Verify the produced ZArchive opens cleanly and contains every converted title root.
		std::unique_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromFile(outputPath));
		if (!reader)
		{
			errorOut = fmt::format("Verification failed: produced archive '{}' is not a valid ZArchive.", _pathToUtf8(outputPath));
			fs::remove(outputPath, ec);
			return false;
		}
		std::string missingRoot;
		if (!WuaCliConverterPolicy::ValidateWuaArchiveTitleRoots(*reader, expectedRootDirs, missingRoot))
		{
			reader.reset();
			errorOut = fmt::format("Verification failed: produced archive '{}' is missing title root '{}'.", _pathToUtf8(outputPath), missingRoot);
			fs::remove(outputPath, ec);
			return false;
		}
		reader.reset();

		ctx.EmitProgress(100u, true);
		return true;
	}

	int RunFromLaunchSettings()
	{
		requireConsole();
		InitActiveSettingsHeadless();
		AES128_init();
		fsc_init();
		KeyCache_Prepare();

		int rc = 0;
		const auto& inputs = LaunchSettings::GetWuaInputs();
		const auto outOpt = LaunchSettings::GetWuaOutput();
		if (inputs.empty())
		{
			WriteCliLine(true, "[WUA] ERROR: --convert-wua requires at least one --wua-input <path>.");
			rc = 1;
		}
		else if (!outOpt.has_value() || outOpt->empty())
		{
			WriteCliLine(true, "[WUA] ERROR: --convert-wua requires --wua-output <path>.");
			rc = 1;
		}
		else
		{
			std::string err;
			const bool ok = ConvertTitlesToWua(
				inputs,
				*outOpt,
				[](uint32_t pct, uint64_t bytesWritten) {
					WriteCliLine(false, fmt::format("WUA_PROGRESS {} {}", pct, bytesWritten));
				},
				err);
			if (!ok)
			{
				WriteCliLine(true, fmt::format("[WUA] ERROR: {}", err));
				rc = 1;
			}
		}
		FlushCliStreams();
		return rc;
	}

	[[noreturn]] void ExitHeadlessProcess(int exitCode)
	{
		FlushCliStreams();
#if BOOST_OS_WINDOWS
		// Match CemuApp::OnExit() (src/gui/wxgui/CemuApp.cpp): bypass Windows CRT atexit and
		// global static destructors (e.g. _LogContext::~_LogContext() joining log_writer under
		// loader lock) so headless --convert-wua never hangs after emitting WUA_PROGRESS 100.
		TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exitCode));
#endif
		std::_Exit(exitCode);
	}
} // namespace WuaCliConverter
