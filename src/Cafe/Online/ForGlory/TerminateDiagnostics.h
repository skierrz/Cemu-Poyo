#pragma once

// Async-safe / best-effort diagnostic crash logger for non-SEH fatal exits
// (0xc0000409 / std::terminate / CRT _invalid_parameter / _purecall / SIGABRT).
//
// Windows SEH (SetUnhandledExceptionFilter) is bypassed by __fastfail, std::terminate,
// CRT invalid parameter checks, pure virtual calls, and SIGABRT. This module installs
// handlers inside Cafe/Online on online init, formats a zero-heap-allocation diagnostic
// report (reason, active exception .what() if available, thread ID, active online
// phase/scene/matchId, and CaptureStackBackTrace module+offset frames with basename-only
// module names), flushes immediately to BOTH unbuffered stderr (captured by the launcher's
// cemu_stderr.txt) and `<cemu-user>/crashdump/terminate_YYYYMMDD_HHMMSS.txt`, and chains
// cleanly to default abort/terminate semantics without hanging.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <crtdbg.h>
#include <io.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace ForGloryOnline::TerminateDiagnostics
{
	inline constexpr size_t kMaxStackFrames = 48u;
	inline constexpr size_t kReportBufBytes = 8192u;

	struct StackFrame
	{
		char moduleName[64]{};
		uint64_t offset = 0u;
		uint64_t address = 0u;
		bool hasModule = false;
	};

	struct ContextSnapshot
	{
		char crashdumpDir[512]{};
#if defined(_WIN32)
		wchar_t crashdumpDirW[512]{};
#endif
		char cemuBuild[96]{};
		char onlinePhase[48]{};
		char scene[96]{};
		char matchId[96]{};
	};

	struct TerminateReportData
	{
		const char* reason = "terminate";
		const char* exceptionWhat = nullptr;
		const char* detail = nullptr;
		uint32_t processId = 0u;
		uint32_t threadId = 0u;
		const char* timestampUtc = nullptr;
		const char* cemuBuild = nullptr;
		const char* onlinePhase = nullptr;
		const char* scene = nullptr;
		const char* matchId = nullptr;
		const StackFrame* frames = nullptr;
		size_t frameCount = 0u;
	};

	namespace Detail
	{
		inline void CopyTruncatedAscii(const char* src, size_t srcLen, char* dst, size_t dstCap) noexcept
		{
			if (!dst || dstCap == 0u)
				return;
			if (!src || srcLen == 0u)
			{
				dst[0] = '\0';
				return;
			}
			const size_t n = (srcLen < (dstCap - 1u)) ? srcLen : (dstCap - 1u);
			std::memcpy(dst, src, n);
			dst[n] = '\0';
		}

		inline void CopyTruncatedCstr(const char* src, char* dst, size_t dstCap) noexcept
		{
			if (!dst || dstCap == 0u)
				return;
			if (!src)
			{
				dst[0] = '\0';
				return;
			}
			size_t i = 0u;
			for (; i + 1u < dstCap && src[i] != '\0'; ++i)
				dst[i] = src[i];
			dst[i] = '\0';
		}

		inline bool StartsWithCaseInsensitive(const char* s, const char* prefix) noexcept
		{
			if (!s || !prefix)
				return false;
			for (size_t i = 0u; prefix[i] != '\0'; ++i)
			{
				char a = s[i];
				if (a == '\0')
					return false;
				char b = prefix[i];
				if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
				if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
				if (a != b)
					return false;
			}
			return true;
		}

		inline void SanitizeSingleLine(const char* src, char* dst, size_t dstCap) noexcept
		{
			if (!dst || dstCap == 0u)
				return;
			if (!src || src[0] == '\0')
			{
				dst[0] = '\0';
				return;
			}
			size_t outPos = 0u;
			for (size_t i = 0u; src[i] != '\0' && outPos + 1u < dstCap; )
			{
				// Redact username component inside local user profile paths if present in exception text.
				if ((StartsWithCaseInsensitive(src + i, "\\users\\") ||
				     StartsWithCaseInsensitive(src + i, "/users/") ||
				     StartsWithCaseInsensitive(src + i, "/home/")) &&
				    outPos + 15u < dstCap)
				{
					const bool isHome = (src[i + 1] == 'h' || src[i + 1] == 'H');
					const char sep = src[i];
					const size_t prefixLen = isHome ? 6u : 7u;
					for (size_t k = 0u; k < prefixLen && outPos + 1u < dstCap; ++k)
						dst[outPos++] = src[i + k];
					i += prefixLen;
					while (src[i] != '\0' && src[i] != '\\' && src[i] != '/' && src[i] != ' ' && src[i] != '"' && src[i] != '\'')
						++i;
					const char* red = "<user>";
					for (size_t k = 0u; red[k] != '\0' && outPos + 1u < dstCap; ++k)
						dst[outPos++] = red[k];
					(void)sep;
					continue;
				}
				const unsigned char uc = static_cast<unsigned char>(src[i++]);
				if (uc >= 0x20u && uc < 0x7Fu)
					dst[outPos++] = static_cast<char>(uc);
				else if (uc == '\t' || uc == '\n' || uc == '\r')
					dst[outPos++] = ' ';
				else
					dst[outPos++] = '?';
			}
			dst[outPos] = '\0';
		}

		inline void WideToAsciiTruncated(const wchar_t* src, char* dst, size_t dstCap) noexcept
		{
			if (!dst || dstCap == 0u)
				return;
			if (!src)
			{
				dst[0] = '\0';
				return;
			}
			size_t outPos = 0u;
			for (size_t i = 0u; src[i] != L'\0' && outPos + 1u < dstCap; ++i)
			{
				const wchar_t wc = src[i];
				if (wc >= 0x20 && wc < 0x7F)
					dst[outPos++] = static_cast<char>(wc);
				else if (wc == L'\t' || wc == L'\n' || wc == L'\r')
					dst[outPos++] = ' ';
				else
					dst[outPos++] = '?';
			}
			dst[outPos] = '\0';
		}

		struct SeqlockContext
		{
			std::atomic<uint32_t> seq{ 0u };
			ContextSnapshot data{};

			void BeginWrite() noexcept
			{
				uint32_t s = seq.load(std::memory_order_relaxed);
				while ((s & 1u) != 0u || !seq.compare_exchange_weak(s, s + 1u, std::memory_order_acquire, std::memory_order_relaxed))
				{
					// Brief spin; updates only happen on rare init/phase/scene transitions.
				}
			}

			void EndWrite() noexcept
			{
				seq.fetch_add(1u, std::memory_order_release);
			}

			ContextSnapshot ReadBestEffort() const noexcept
			{
				ContextSnapshot snap{};
				for (int attempt = 0; attempt < 8; ++attempt)
				{
					const uint32_t s1 = seq.load(std::memory_order_acquire);
					if ((s1 & 1u) != 0u)
						continue;
					std::memcpy(&snap, &data, sizeof(ContextSnapshot));
					const uint32_t s2 = seq.load(std::memory_order_acquire);
					if (s1 == s2)
						return snap;
				}
				std::memcpy(&snap, &data, sizeof(ContextSnapshot));
				snap.crashdumpDir[sizeof(snap.crashdumpDir) - 1u] = '\0';
#if defined(_WIN32)
				snap.crashdumpDirW[511] = L'\0';
#endif
				snap.cemuBuild[sizeof(snap.cemuBuild) - 1u] = '\0';
				snap.onlinePhase[sizeof(snap.onlinePhase) - 1u] = '\0';
				snap.scene[sizeof(snap.scene) - 1u] = '\0';
				snap.matchId[sizeof(snap.matchId) - 1u] = '\0';
				return snap;
			}
		};

		inline SeqlockContext& GlobalContext() noexcept
		{
			static SeqlockContext s_ctx{};
			return s_ctx;
		}

		inline std::atomic<bool>& InstalledFlag() noexcept
		{
			static std::atomic<bool> s_installed{ false };
			return s_installed;
		}

		inline std::atomic<bool>& FatalInProgressFlag() noexcept
		{
			static std::atomic<bool> s_handling{ false };
			return s_handling;
		}

		inline void FormatUtcNowStack(char* isoOut, size_t isoCap, char* fileStampOut, size_t fileCap, uint32_t* msOut = nullptr) noexcept
		{
			int year = 1970, mon = 1, day = 1, hour = 0, min = 0, sec = 0, ms = 0;
#if defined(_WIN32)
			SYSTEMTIME st{};
			::GetSystemTime(&st);
			year = static_cast<int>(st.wYear);
			mon = static_cast<int>(st.wMonth);
			day = static_cast<int>(st.wDay);
			hour = static_cast<int>(st.wHour);
			min = static_cast<int>(st.wMinute);
			sec = static_cast<int>(st.wSecond);
			ms = static_cast<int>(st.wMilliseconds);
#else
			const std::time_t tt = std::time(nullptr);
			std::tm tmUtc{};
			(void)gmtime_r(&tt, &tmUtc);
			year = tmUtc.tm_year + 1900;
			mon = tmUtc.tm_mon + 1;
			day = tmUtc.tm_mday;
			hour = tmUtc.tm_hour;
			min = tmUtc.tm_min;
			sec = tmUtc.tm_sec;
#endif
			if (isoOut && isoCap > 0u)
				std::snprintf(isoOut, isoCap, "%04d-%02d-%02dT%02d:%02d:%02dZ", year, mon, day, hour, min, sec);
			if (fileStampOut && fileCap > 0u)
				std::snprintf(fileStampOut, fileCap, "%04d%02d%02d_%02d%02d%02d", year, mon, day, hour, min, sec);
			if (msOut)
				*msOut = static_cast<uint32_t>(ms);
		}
	} // namespace Detail

	inline void StripPathToBasename(const char* path, char* out, size_t outCap) noexcept
	{
		if (!out || outCap == 0u)
			return;
		if (!path || path[0] == '\0')
		{
			out[0] = '\0';
			return;
		}
		const char* base = path;
		for (const char* p = path; *p != '\0'; ++p)
		{
			if (*p == '\\' || *p == '/')
				base = p + 1;
		}
		Detail::SanitizeSingleLine(base, out, outCap);
	}

	inline size_t CaptureStackFrames(StackFrame* outFrames, size_t maxFrames, uint32_t skipFrames = 1u) noexcept
	{
		if (!outFrames || maxFrames == 0u)
			return 0u;
#if defined(_WIN32)
		const size_t clampedMax = (maxFrames > kMaxStackFrames) ? kMaxStackFrames : maxFrames;
		void* rawPtrs[kMaxStackFrames]{};
		const USHORT captured = ::CaptureStackBackTrace(
			static_cast<DWORD>(skipFrames),
			static_cast<DWORD>(clampedMax),
			rawPtrs,
			nullptr);
		for (USHORT i = 0u; i < captured; ++i)
		{
			StackFrame& f = outFrames[i];
			f = StackFrame{};
			f.address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rawPtrs[i]));
			HMODULE mod = nullptr;
			if (::GetModuleHandleExA(
				    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				    reinterpret_cast<LPCSTR>(rawPtrs[i]),
				    &mod) != FALSE && mod != nullptr)
			{
				f.hasModule = true;
				f.offset = static_cast<uint64_t>(
					reinterpret_cast<uintptr_t>(rawPtrs[i]) - reinterpret_cast<uintptr_t>(mod));
				char modPath[MAX_PATH]{};
				const DWORD got = ::GetModuleFileNameA(mod, modPath, static_cast<DWORD>(sizeof(modPath)));
				if (got > 0u && got < sizeof(modPath))
				{
					modPath[got] = '\0';
					StripPathToBasename(modPath, f.moduleName, sizeof(f.moduleName));
				}
				if (f.moduleName[0] == '\0')
					Detail::CopyTruncatedCstr("<module>", f.moduleName, sizeof(f.moduleName));
			}
			else
			{
				Detail::CopyTruncatedCstr("<unknown>", f.moduleName, sizeof(f.moduleName));
			}
		}
		return static_cast<size_t>(captured);
#elif defined(__linux__) || defined(__APPLE__)
		const size_t clampedMax = (maxFrames > kMaxStackFrames) ? kMaxStackFrames : maxFrames;
		const size_t requestCount = ((clampedMax + skipFrames) > (kMaxStackFrames + 8u))
			? (kMaxStackFrames + 8u)
			: (clampedMax + skipFrames);
		void* rawPtrs[kMaxStackFrames + 8u]{};
		const int capturedRaw = ::backtrace(rawPtrs, static_cast<int>(requestCount));
		if (capturedRaw <= static_cast<int>(skipFrames))
			return 0u;
		size_t outCount = 0u;
		for (int idx = static_cast<int>(skipFrames); idx < capturedRaw && outCount < clampedMax; ++idx)
		{
			StackFrame& f = outFrames[outCount++];
			f = StackFrame{};
			f.address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rawPtrs[idx]));
			Dl_info dli{};
			if (::dladdr(rawPtrs[idx], &dli) != 0 && dli.dli_fbase != nullptr)
			{
				f.hasModule = true;
				f.offset = static_cast<uint64_t>(
					reinterpret_cast<uintptr_t>(rawPtrs[idx]) - reinterpret_cast<uintptr_t>(dli.dli_fbase));
				if (dli.dli_fname && dli.dli_fname[0] != '\0')
					StripPathToBasename(dli.dli_fname, f.moduleName, sizeof(f.moduleName));
				if (f.moduleName[0] == '\0')
					Detail::CopyTruncatedCstr("<module>", f.moduleName, sizeof(f.moduleName));
			}
			else
			{
				Detail::CopyTruncatedCstr("<unknown>", f.moduleName, sizeof(f.moduleName));
			}
		}
		return outCount;
#else
		(void)skipFrames;
		return 0u;
#endif
	}

	inline size_t FormatTerminateReport(const TerminateReportData& data, char* outBuf, size_t outCap) noexcept
	{
		if (!outBuf || outCap < 32u)
			return 0u;

		size_t pos = 0u;
		auto appendLine = [&](const char* key, const char* rawVal) noexcept {
			if (pos + 2u >= outCap)
				return;
			char cleanVal[320]{};
			Detail::SanitizeSingleLine((rawVal && rawVal[0]) ? rawVal : "none", cleanVal, sizeof(cleanVal));
			const int n = std::snprintf(outBuf + pos, outCap - pos, "%s: %s\n", key, cleanVal);
			if (n > 0)
			{
				const size_t avail = outCap - pos - 1u;
				pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
			}
		};

		auto appendText = [&](const char* text) noexcept {
			if (!text || pos + 1u >= outCap)
				return;
			const int n = std::snprintf(outBuf + pos, outCap - pos, "%s", text);
			if (n > 0)
			{
				const size_t avail = outCap - pos - 1u;
				pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
			}
		};

		appendText("=== 4Glory Fatal Diagnostic Report ===\n");
		appendLine("reason", (data.reason && data.reason[0]) ? data.reason : "terminate");
		appendLine("timestampUtc", (data.timestampUtc && data.timestampUtc[0]) ? data.timestampUtc : "unknown");
		appendLine("cemuBuild", (data.cemuBuild && data.cemuBuild[0]) ? data.cemuBuild : "unknown");
		{
			char idBuf[64]{};
			std::snprintf(idBuf, sizeof(idBuf), "%u", static_cast<unsigned>(data.processId));
			appendLine("pid", idBuf);
			std::snprintf(idBuf, sizeof(idBuf), "%u", static_cast<unsigned>(data.threadId));
			appendLine("tid", idBuf);
		}
		appendLine("onlinePhase", (data.onlinePhase && data.onlinePhase[0]) ? data.onlinePhase : "unknown");
		appendLine("scene", (data.scene && data.scene[0]) ? data.scene : "unknown");
		appendLine("matchId", (data.matchId && data.matchId[0]) ? data.matchId : "none");
		if (data.exceptionWhat && data.exceptionWhat[0])
			appendLine("exception", data.exceptionWhat);
		if (data.detail && data.detail[0])
			appendLine("detail", data.detail);

		{
			char cntBuf[32]{};
			std::snprintf(cntBuf, sizeof(cntBuf), "%zu", data.frameCount);
			appendLine("stackFrames", cntBuf);
		}
		for (size_t i = 0u; i < data.frameCount && data.frames != nullptr && pos + 32u < outCap; ++i)
		{
			const StackFrame& f = data.frames[i];
			char modClean[64]{};
			StripPathToBasename(f.moduleName[0] ? f.moduleName : "<unknown>", modClean, sizeof(modClean));
			int n = 0;
			if (f.hasModule)
			{
				n = std::snprintf(
					outBuf + pos, outCap - pos,
					"  #%02zu %s+0x%08llx (0x%016llx)\n",
					i,
					modClean[0] ? modClean : "<module>",
					static_cast<unsigned long long>(f.offset),
					static_cast<unsigned long long>(f.address));
			}
			else
			{
				n = std::snprintf(
					outBuf + pos, outCap - pos,
					"  #%02zu <unknown> (0x%016llx)\n",
					i,
					static_cast<unsigned long long>(f.address));
			}
			if (n > 0)
			{
				const size_t avail = outCap - pos - 1u;
				pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
			}
		}
		appendText("=== End Fatal Diagnostic Report ===\n");
		outBuf[pos] = '\0';
		return pos;
	}

	inline void SetCrashdumpDir(const std::filesystem::path& dir) noexcept
	{
		if (dir.empty())
			return;
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		std::string utf8;
		try
		{
			const auto u8 = dir.u8string();
			utf8.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
		}
		catch (...)
		{
		}
#if defined(_WIN32)
		std::wstring wide;
		try
		{
			wide = dir.wstring();
		}
		catch (...)
		{
		}
#endif
		auto& ctx = Detail::GlobalContext();
		ctx.BeginWrite();
		Detail::CopyTruncatedAscii(utf8.c_str(), utf8.size(), ctx.data.crashdumpDir, sizeof(ctx.data.crashdumpDir));
#if defined(_WIN32)
		const size_t wn = (wide.size() < 511u) ? wide.size() : 511u;
		std::memcpy(ctx.data.crashdumpDirW, wide.c_str(), wn * sizeof(wchar_t));
		ctx.data.crashdumpDirW[wn] = L'\0';
#endif
		ctx.EndWrite();
	}

	inline void SetCemuBuild(std::string_view buildStr) noexcept
	{
		auto& ctx = Detail::GlobalContext();
		ctx.BeginWrite();
		Detail::CopyTruncatedAscii(buildStr.data(), buildStr.size(), ctx.data.cemuBuild, sizeof(ctx.data.cemuBuild));
		ctx.EndWrite();
	}

	inline void UpdatePhase(const char* phase) noexcept
	{
		auto& ctx = Detail::GlobalContext();
		ctx.BeginWrite();
		Detail::CopyTruncatedCstr(phase ? phase : "", ctx.data.onlinePhase, sizeof(ctx.data.onlinePhase));
		ctx.EndWrite();
	}

	inline void UpdateScene(const char* scene, size_t len) noexcept
	{
		auto& ctx = Detail::GlobalContext();
		ctx.BeginWrite();
		Detail::CopyTruncatedAscii(scene, len, ctx.data.scene, sizeof(ctx.data.scene));
		ctx.EndWrite();
	}

	inline void UpdateMatchId(const char* matchId, size_t len) noexcept
	{
		auto& ctx = Detail::GlobalContext();
		ctx.BeginWrite();
		Detail::CopyTruncatedAscii(matchId, len, ctx.data.matchId, sizeof(ctx.data.matchId));
		ctx.EndWrite();
	}

	inline ContextSnapshot GetContextSnapshot() noexcept
	{
		return Detail::GlobalContext().ReadBestEffort();
	}

	inline bool WriteTerminateReportFile(const std::filesystem::path& crashdumpDir,
	                                     const TerminateReportData& data,
	                                     std::filesystem::path* writtenPathOut = nullptr,
	                                     std::string* formattedOut = nullptr) noexcept
	{
		char reportBuf[kReportBufBytes]{};
		char isoNow[32]{};
		char stampNow[32]{};
		uint32_t msNow = 0u;
		Detail::FormatUtcNowStack(isoNow, sizeof(isoNow), stampNow, sizeof(stampNow), &msNow);

		TerminateReportData effective = data;
		if (!effective.timestampUtc || !effective.timestampUtc[0])
			effective.timestampUtc = isoNow;
#if defined(_WIN32)
		if (effective.processId == 0u)
			effective.processId = static_cast<uint32_t>(::GetCurrentProcessId());
		if (effective.threadId == 0u)
			effective.threadId = static_cast<uint32_t>(::GetCurrentThreadId());
#elif defined(__APPLE__)
		if (effective.processId == 0u)
			effective.processId = static_cast<uint32_t>(::getpid());
		if (effective.threadId == 0u)
		{
			uint64_t tid = 0u;
			(void)::pthread_threadid_np(nullptr, &tid);
			effective.threadId = static_cast<uint32_t>(tid);
		}
#elif defined(__linux__)
		if (effective.processId == 0u)
			effective.processId = static_cast<uint32_t>(::getpid());
		if (effective.threadId == 0u)
			effective.threadId = static_cast<uint32_t>(::syscall(SYS_gettid));
#endif
		const size_t reportLen = FormatTerminateReport(effective, reportBuf, sizeof(reportBuf));
		if (reportLen == 0u)
			return false;
		if (formattedOut)
			formattedOut->assign(reportBuf, reportLen);
		if (crashdumpDir.empty())
			return false;

		std::error_code ec;
		std::filesystem::create_directories(crashdumpDir, ec);
		if (ec)
			return false;

		char fname[64]{};
		std::snprintf(fname, sizeof(fname), "terminate_%s.txt", stampNow);
		std::filesystem::path target = crashdumpDir / fname;
		if (std::filesystem::exists(target, ec))
		{
			std::snprintf(fname, sizeof(fname), "terminate_%s_%03u.txt", stampNow, static_cast<unsigned>(msNow));
			target = crashdumpDir / fname;
		}
		std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
		if (!ofs.is_open())
			return false;
		ofs.write(reportBuf, static_cast<std::streamsize>(reportLen));
		ofs.flush();
		const bool ok = ofs.good();
		ofs.close();
		if (ok && writtenPathOut)
			*writtenPathOut = target;
		return ok;
	}

	namespace Detail
	{
#if defined(_WIN32)
		inline void FlushRawStderrWin32(const char* buf, size_t len) noexcept
		{
			if (!buf || len == 0u)
				return;
			HANDLE hErr = ::GetStdHandle(STD_ERROR_HANDLE);
			if (hErr != nullptr && hErr != INVALID_HANDLE_VALUE)
			{
				DWORD written = 0u;
				(void)::WriteFile(hErr, buf, static_cast<DWORD>(len), &written, nullptr);
				(void)::FlushFileBuffers(hErr);
				return;
			}
			(void)::_write(2, buf, static_cast<unsigned int>(len));
		}

		inline void WriteCrashdumpWin32AsyncSafe(const wchar_t* dirW,
		                                         const char* stampAscii,
		                                         uint32_t msNow,
		                                         const char* buf,
		                                         size_t len) noexcept
		{
			if (!dirW || dirW[0] == L'\0' || !buf || len == 0u || !stampAscii || stampAscii[0] == '\0')
				return;
			(void)::CreateDirectoryW(dirW, nullptr);

			wchar_t stampW[32]{};
			for (size_t i = 0u; i + 1u < 32u && stampAscii[i] != '\0'; ++i)
				stampW[i] = static_cast<wchar_t>(static_cast<unsigned char>(stampAscii[i]));

			wchar_t pathW[600]{};
			const int n = std::swprintf(pathW, 600u, L"%ls\\terminate_%ls.txt", dirW, stampW);
			if (n <= 0 || n >= 600)
				return;

			HANDLE hFile = ::CreateFileW(
				pathW,
				GENERIC_WRITE,
				FILE_SHARE_READ,
				nullptr,
				CREATE_NEW,
				FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
				nullptr);
			if (hFile == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_FILE_EXISTS)
			{
				const int n2 = std::swprintf(
					pathW, 600u, L"%ls\\terminate_%ls_%03u.txt",
					dirW, stampW, static_cast<unsigned>(msNow));
				if (n2 > 0 && n2 < 600)
				{
					hFile = ::CreateFileW(
						pathW,
						GENERIC_WRITE,
						FILE_SHARE_READ,
						nullptr,
						CREATE_ALWAYS,
						FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
						nullptr);
				}
			}
			if (hFile == INVALID_HANDLE_VALUE)
			{
				hFile = ::CreateFileW(
					pathW,
					GENERIC_WRITE,
					FILE_SHARE_READ,
					nullptr,
					CREATE_ALWAYS,
					FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
					nullptr);
			}
			if (hFile == INVALID_HANDLE_VALUE)
				return;

			DWORD written = 0u;
			(void)::WriteFile(hFile, buf, static_cast<DWORD>(len), &written, nullptr);
			(void)::FlushFileBuffers(hFile);
			(void)::CloseHandle(hFile);
		}

		inline void EmitFatalDiagnosticOnce(const char* reason,
		                                    const char* exceptionWhat,
		                                    const char* detail,
		                                    uint32_t skipFrames) noexcept
		{
			if (FatalInProgressFlag().exchange(true, std::memory_order_acq_rel))
				return;

			const ContextSnapshot snap = GlobalContext().ReadBestEffort();
			char isoNow[32]{};
			char stampNow[32]{};
			uint32_t msNow = 0u;
			FormatUtcNowStack(isoNow, sizeof(isoNow), stampNow, sizeof(stampNow), &msNow);

			StackFrame frames[kMaxStackFrames]{};
			const size_t frameCount = CaptureStackFrames(frames, kMaxStackFrames, skipFrames);

			TerminateReportData data{};
			data.reason = reason;
			data.exceptionWhat = exceptionWhat;
			data.detail = detail;
			data.processId = static_cast<uint32_t>(::GetCurrentProcessId());
			data.threadId = static_cast<uint32_t>(::GetCurrentThreadId());
			data.timestampUtc = isoNow;
			data.cemuBuild = snap.cemuBuild;
			data.onlinePhase = snap.onlinePhase;
			data.scene = snap.scene;
			data.matchId = snap.matchId;
			data.frames = frames;
			data.frameCount = frameCount;

			char reportBuf[kReportBufBytes]{};
			const size_t len = FormatTerminateReport(data, reportBuf, sizeof(reportBuf));
			if (len > 0u)
			{
				FlushRawStderrWin32(reportBuf, len);
				WriteCrashdumpWin32AsyncSafe(snap.crashdumpDirW, stampNow, msNow, reportBuf, len);
			}
		}

		[[noreturn]] inline void ChainToDefaultAbort() noexcept
		{
#if defined(_WIN32)
			::TerminateProcess(::GetCurrentProcess(), 0xC0000409u);
#else
			std::signal(SIGABRT, SIG_DFL);
			std::set_terminate(nullptr);
			std::abort();
#endif
		}

		[[noreturn]] inline void OnTerminate() noexcept
		{
			char excBuf[256]{};
			if (!FatalInProgressFlag().load(std::memory_order_acquire))
			{
				if (const std::exception_ptr eptr = std::current_exception())
				{
					try
					{
						std::rethrow_exception(eptr);
					}
					catch (const std::exception& ex)
					{
						SanitizeSingleLine(ex.what() ? ex.what() : "(null)", excBuf, sizeof(excBuf));
					}
					catch (...)
					{
						CopyTruncatedCstr("uncaught non-std C++ exception", excBuf, sizeof(excBuf));
					}
				}
				else
				{
					CopyTruncatedCstr("no active C++ exception", excBuf, sizeof(excBuf));
				}
			}
			EmitFatalDiagnosticOnce("terminate", excBuf[0] ? excBuf : nullptr, nullptr, 2u);
			ChainToDefaultAbort();
		}

		inline void __cdecl OnInvalidParameter(const wchar_t* expression,
		                                       const wchar_t* function,
		                                       const wchar_t* file,
		                                       unsigned int line,
		                                       uintptr_t /*reserved*/) noexcept
		{
			char exprA[96]{};
			char funcA[96]{};
			char fileRawA[160]{};
			char fileBaseA[64]{};
			WideToAsciiTruncated(expression, exprA, sizeof(exprA));
			WideToAsciiTruncated(function, funcA, sizeof(funcA));
			WideToAsciiTruncated(file, fileRawA, sizeof(fileRawA));
			StripPathToBasename(fileRawA, fileBaseA, sizeof(fileBaseA));

			char detailBuf[320]{};
			std::snprintf(
				detailBuf, sizeof(detailBuf),
				"expr=%s func=%s file=%s:%u",
				exprA[0] ? exprA : "<none>",
				funcA[0] ? funcA : "<none>",
				fileBaseA[0] ? fileBaseA : "<none>",
				line);
			EmitFatalDiagnosticOnce("invalid_parameter", nullptr, detailBuf, 2u);
			ChainToDefaultAbort();
		}

		inline void __cdecl OnPureCall() noexcept
		{
			EmitFatalDiagnosticOnce("purecall", nullptr, "pure virtual function call", 2u);
			ChainToDefaultAbort();
		}

		inline void __cdecl OnSigAbrt(int /*sig*/) noexcept
		{
			EmitFatalDiagnosticOnce("SIGABRT", nullptr, "process abort signal", 2u);
			// Terminate directly with 0xC0000409 rather than re-raising SIG_DFL SIGABRT,
			// which causes MSVC UCRT to exit with code 3 and hide aborts from crash telemetry.
			::TerminateProcess(::GetCurrentProcess(), 0xC0000409u);
		}
#elif defined(__linux__) || defined(__APPLE__)
		inline uint32_t PosixCurrentTid() noexcept
		{
#if defined(__APPLE__)
			uint64_t tid = 0u;
			(void)::pthread_threadid_np(nullptr, &tid);
			return static_cast<uint32_t>(tid);
#else
			return static_cast<uint32_t>(::syscall(SYS_gettid));
#endif
		}

		inline void FlushRawStderrPosix(const char* buf, size_t len) noexcept
		{
			if (!buf || len == 0u)
				return;
			size_t off = 0u;
			while (off < len)
			{
				const ssize_t n = ::write(STDERR_FILENO, buf + off, len - off);
				if (n <= 0)
					break;
				off += static_cast<size_t>(n);
			}
		}

		inline void WriteCrashdumpPosixAsyncSafe(const char* dirUtf8,
		                                         const char* stampAscii,
		                                         uint32_t msNow,
		                                         const char* buf,
		                                         size_t len) noexcept
		{
			if (!dirUtf8 || dirUtf8[0] == '\0' || !buf || len == 0u || !stampAscii || stampAscii[0] == '\0')
				return;
			(void)::mkdir(dirUtf8, 0755);
			char pathBuf[640]{};
			int n = std::snprintf(pathBuf, sizeof(pathBuf), "%s/terminate_%s.txt", dirUtf8, stampAscii);
			if (n <= 0 || static_cast<size_t>(n) >= sizeof(pathBuf))
				return;
			int fd = ::open(pathBuf, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			if (fd < 0)
			{
				n = std::snprintf(pathBuf, sizeof(pathBuf), "%s/terminate_%s_%03u.txt",
					dirUtf8, stampAscii, static_cast<unsigned>(msNow));
				if (n <= 0 || static_cast<size_t>(n) >= sizeof(pathBuf))
					return;
				fd = ::open(pathBuf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			}
			if (fd < 0)
				return;
			size_t off = 0u;
			while (off < len)
			{
				const ssize_t w = ::write(fd, buf + off, len - off);
				if (w <= 0)
					break;
				off += static_cast<size_t>(w);
			}
			(void)::close(fd);
		}

		inline void EmitFatalDiagnosticOnce(const char* reason,
		                                    const char* exceptionWhat,
		                                    const char* detail,
		                                    uint32_t skipFrames) noexcept
		{
			if (FatalInProgressFlag().exchange(true, std::memory_order_acq_rel))
				return;

			const ContextSnapshot snap = GlobalContext().ReadBestEffort();
			char isoNow[32]{};
			char stampNow[32]{};
			uint32_t msNow = 0u;
			FormatUtcNowStack(isoNow, sizeof(isoNow), stampNow, sizeof(stampNow), &msNow);

			StackFrame frames[kMaxStackFrames]{};
			const size_t frameCount = CaptureStackFrames(frames, kMaxStackFrames, skipFrames);

			TerminateReportData data{};
			data.reason = reason;
			data.exceptionWhat = exceptionWhat;
			data.detail = detail;
			data.processId = static_cast<uint32_t>(::getpid());
			data.threadId = PosixCurrentTid();
			data.timestampUtc = isoNow;
			data.cemuBuild = snap.cemuBuild;
			data.onlinePhase = snap.onlinePhase;
			data.scene = snap.scene;
			data.matchId = snap.matchId;
			data.frames = frames;
			data.frameCount = frameCount;

			char reportBuf[kReportBufBytes]{};
			const size_t len = FormatTerminateReport(data, reportBuf, sizeof(reportBuf));
			if (len > 0u)
			{
				FlushRawStderrPosix(reportBuf, len);
				WriteCrashdumpPosixAsyncSafe(snap.crashdumpDir, stampNow, msNow, reportBuf, len);
			}
		}

		[[noreturn]] inline void OnTerminatePosix() noexcept
		{
			char excBuf[256]{};
			if (!FatalInProgressFlag().load(std::memory_order_acquire))
			{
				if (const std::exception_ptr eptr = std::current_exception())
				{
					try
					{
						std::rethrow_exception(eptr);
					}
					catch (const std::exception& ex)
					{
						SanitizeSingleLine(ex.what() ? ex.what() : "(null)", excBuf, sizeof(excBuf));
					}
					catch (...)
					{
						CopyTruncatedCstr("uncaught non-std C++ exception", excBuf, sizeof(excBuf));
					}
				}
				else
				{
					CopyTruncatedCstr("no active C++ exception", excBuf, sizeof(excBuf));
				}
			}
			EmitFatalDiagnosticOnce("terminate", excBuf[0] ? excBuf : nullptr, nullptr, 2u);
			std::signal(SIGABRT, SIG_DFL);
			std::set_terminate(nullptr);
			std::abort();
		}

		inline void OnSigAbrtPosix(int /*sig*/) noexcept
		{
			EmitFatalDiagnosticOnce("SIGABRT", nullptr, "process abort signal", 2u);
			std::signal(SIGABRT, SIG_DFL);
			(void)::raise(SIGABRT);
			::_exit(134);
		}
#endif
	} // namespace Detail

	inline void InstallHandlers(const std::filesystem::path& crashdumpDir, std::string_view cemuBuild) noexcept
	{
		if (!crashdumpDir.empty())
			SetCrashdumpDir(crashdumpDir);
		if (!cemuBuild.empty())
			SetCemuBuild(cemuBuild);

		if (Detail::InstalledFlag().exchange(true, std::memory_order_acq_rel))
			return;
#if defined(_WIN32)
		// Avoid modal abort dialog boxes that can hang headless/launcher child exits.
		(void)::_set_abort_behavior(0u, _WRITE_ABORT_MSG);
		std::set_terminate(&Detail::OnTerminate);
		(void)::_set_invalid_parameter_handler(&Detail::OnInvalidParameter);
		(void)::_set_purecall_handler(&Detail::OnPureCall);
		(void)std::signal(SIGABRT, &Detail::OnSigAbrt);
#elif defined(__linux__) || defined(__APPLE__)
		// Pre-warm libgcc unwinder before any crash so backtrace() inside SIGABRT is async-signal-safe.
		void* warmup[4]{};
		(void)::backtrace(warmup, 4);

		// Install dedicated alternate signal stack and handle SIGABRT + std::terminate ONLY.
		// Never touch SIGSEGV/SIGBUS here so RollbackCow's CoW fault handler remains authoritative.
		alignas(16) static unsigned char s_altStackBuf[65536u]{};
		stack_t ss{};
		ss.ss_sp = s_altStackBuf;
		ss.ss_size = sizeof(s_altStackBuf);
		ss.ss_flags = 0;
		(void)::sigaltstack(&ss, nullptr);

		std::set_terminate(&Detail::OnTerminatePosix);
		struct sigaction sa{};
		sa.sa_handler = &Detail::OnSigAbrtPosix;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = SA_ONSTACK | SA_RESETHAND;
		(void)::sigaction(SIGABRT, &sa, nullptr);
#endif
	}

	inline void InstallHandlers() noexcept
	{
		InstallHandlers(std::filesystem::path{}, std::string_view{});
	}
} // namespace ForGloryOnline::TerminateDiagnostics
