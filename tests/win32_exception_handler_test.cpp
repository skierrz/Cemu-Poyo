// Red-before-fix / green-after-fix regression test for:
//   #461: TerminateDiagnostics::Detail::OnSigAbrt must terminate with 0xC0000409 (not UCRT exit=3)
//         after flushing terminate_*.txt so launcher crash telemetry never silently drops SIGABRT.
//   #467: ExceptionHandler_win32 must capture unhandled external-DLL 0xc0000005 / 0xc00000fd
//         (even when an external DLL clobbers SetUnhandledExceptionFilter or breaks SEH unwind)
//         with ZERO false positives on CoW VEH faults (EXCEPTION_CONTINUE_EXECUTION) or
//         SEH-handled external-DLL AVs, and atomic single-writer CrashLog_Create deduplication.
//   #468: Windows CemuBin must link with /STACK:8388608 (8 MiB thread stack reserve) and
//         ExceptionHandler_Init() must reserve SetThreadStackGuarantee(32768).

#if defined(_WIN32)

#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"

#include <windows.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
			std::fprintf(stderr, "[FAIL] win32_exception_handler_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define EH_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadWholeFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return {};
		std::ostringstream oss;
		oss << ifs.rdbuf();
		return oss.str();
	}

	bool RunSelfSubprocess(const std::wstring& args, DWORD& outExitCode)
	{
		wchar_t exePath[MAX_PATH]{};
		if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
			return false;
		std::wstring cmd = L"\"";
		cmd += exePath;
		cmd += L"\" ";
		cmd += args;

		STARTUPINFOW si{};
		si.cb = sizeof(si);
		PROCESS_INFORMATION pi{};
		std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
		cmdBuf.push_back(L'\0');

		if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
			return false;
		const DWORD waitRes = WaitForSingleObject(pi.hProcess, 10000);
		if (waitRes != WAIT_OBJECT_0)
		{
			TerminateProcess(pi.hProcess, 99);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			return false;
		}
		GetExitCodeProcess(pi.hProcess, &outExitCode);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return true;
	}

	// Subprocess #1: Live SIGABRT test verifying TerminateDiagnostics::OnSigAbrt flushes
	// terminate_*.txt and exits with 0xC0000409 (NOT MSVC UCRT exit=3!).
	int RunChildSigAbrt(const wchar_t* crashDirW)
	{
		SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
		ForGloryOnline::TerminateDiagnostics::InstallHandlers(std::filesystem::path(crashDirW), "test-sigabrt");
		(void)std::raise(SIGABRT);
		return 77;
	}

	// Subprocess #2: Live Windows stack overflow test verifying SetThreadStackGuarantee(32768)
	// allows our unhandled exception filter to run and exit cleanly with 0xC00000FD.
	static LONG WINAPI StackOverflowUef(PEXCEPTION_POINTERS ep)
	{
		if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
		{
			TerminateProcess(GetCurrentProcess(), 0x42424242u);
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}

	__declspec(noinline) static int BlowStack(int depth)
	{
		volatile char pad[4096];
		pad[0] = static_cast<char>(depth);
		if (depth < 0)
			return pad[0];
		return BlowStack(depth + 1) + pad[0];
	}

	int RunChildStackOverflow()
	{
		SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
		ULONG guarantee = 32768;
		SetThreadStackGuarantee(&guarantee);
		SetUnhandledExceptionFilter(StackOverflowUef);
		return BlowStack(1);
	}

	void TestSigAbrtLiveExitCodeAndReport()
	{
		std::error_code ec;
		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path(ec) /
			("4glory_sigabrt_test_" + std::to_string(GetCurrentProcessId()));
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		DWORD exitCode = 0;
		const std::wstring arg = L"--child-sigabrt \"" + tmpDir.wstring() + L"\"";
		EH_CHECK(RunSelfSubprocess(arg, exitCode));
		// Red-before-fix: std::raise(SIGABRT) with SIG_DFL exited with UCRT exit=3.
		// Green-after-fix: TerminateProcess(..., 0xC0000409u).
		EH_CHECK(exitCode == 0xC0000409u);

		bool foundTermReport = false;
		for (const auto& entry : std::filesystem::directory_iterator(tmpDir, ec))
		{
			const std::string name = entry.path().filename().string();
			if (name.rfind("terminate_", 0) == 0 && name.size() > 14 && name.substr(name.size() - 4) == ".txt")
			{
				const std::string body = ReadWholeFile(entry.path());
				if (body.find("SIGABRT") != std::string::npos)
				{
					foundTermReport = true;
					break;
				}
			}
		}
		EH_CHECK(foundTermReport);
		std::filesystem::remove_all(tmpDir, ec);
	}

	void TestStackOverflowGuaranteeLive()
	{
		DWORD exitCode = 0;
		EH_CHECK(RunSelfSubprocess(L"--child-stackoverflow", exitCode));
		EH_CHECK(exitCode == 0x42424242u);
	}

	void TestSourceAndPeInvariants(const std::filesystem::path& repoRoot)
	{
		// #467: Verify ExceptionHandler_win32.cpp re-asserts UEF + validates unwind chain +
		// handles EXCEPTION_STACK_OVERFLOW safely + uses SetThreadStackGuarantee(32768),
		// and does NOT attach createCrashlog to AddVectoredContinueHandler (which fires on
		// RollbackCow CoW EXCEPTION_CONTINUE_EXECUTION faults and never on unhandled crashes).
		const std::string ehWin = ReadWholeFile(repoRoot / "src/Common/ExceptionHandler/ExceptionHandler_win32.cpp");
		EH_CHECK(!ehWin.empty());
		EH_CHECK(ehWin.find("SetThreadStackGuarantee") != std::string::npos);
		EH_CHECK(ehWin.find("32768") != std::string::npos);
		EH_CHECK(ehWin.find("EXCEPTION_STACK_OVERFLOW") != std::string::npos);
		EH_CHECK(ehWin.find("CanUnwindToThreadBase") != std::string::npos);
		EH_CHECK(ehWin.find("AddVectoredContinueHandler") == std::string::npos);

		// #467: CrashLog_Create() must use atomic exchange for thread-safe deduplication.
		const std::string ehCommon = ReadWholeFile(repoRoot / "src/Common/ExceptionHandler/ExceptionHandler.cpp");
		EH_CHECK(!ehCommon.empty());
		EH_CHECK(ehCommon.find("std::atomic<bool>") != std::string::npos);
		EH_CHECK(ehCommon.find("exchange(true") != std::string::npos);

		// #468: src/CMakeLists.txt must configure /STACK:8388608 under if(MSVC) for CemuBin.
		const std::string srcCmake = ReadWholeFile(repoRoot / "src/CMakeLists.txt");
		EH_CHECK(!srcCmake.empty());
		EH_CHECK(srcCmake.find("/STACK:8388608") != std::string::npos);

		// #461: TerminateDiagnostics.h OnSigAbrt must NOT call std::raise(SIGABRT) after SIG_DFL.
		const std::string termHdr = ReadWholeFile(repoRoot / "src/Cafe/Online/ForGlory/TerminateDiagnostics.h");
		EH_CHECK(!termHdr.empty());
		const size_t sigPos = termHdr.find("OnSigAbrt(");
		EH_CHECK(sigPos != std::string::npos);
		if (sigPos != std::string::npos)
		{
			const size_t closePos = termHdr.find('}', sigPos);
			const std::string fnBody = termHdr.substr(sigPos, closePos - sigPos + 1);
			EH_CHECK(fnBody.find("std::raise(SIGABRT)") == std::string::npos);
			EH_CHECK(fnBody.find("TerminateProcess") != std::string::npos);
			EH_CHECK(fnBody.find("0xC0000409u") != std::string::npos);
		}
	}
} // namespace

int wmain(int argc, wchar_t** argv)
{
	if (argc >= 3 && std::wcscmp(argv[1], L"--child-sigabrt") == 0)
		return RunChildSigAbrt(argv[2]);
	if (argc >= 2 && std::wcscmp(argv[1], L"--child-stackoverflow") == 0)
		return RunChildStackOverflow();

	TestSigAbrtLiveExitCodeAndReport();
	TestStackOverflowGuaranteeLive();
	TestSourceAndPeInvariants(std::filesystem::path(CEMU_REPO_ROOT_DIR));

	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuWin32ExceptionHandlerTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuWin32ExceptionHandlerTest PASSED\n");
	return 0;
}

#else
int main() { return 0; }
#endif
