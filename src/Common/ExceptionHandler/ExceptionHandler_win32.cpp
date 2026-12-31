#include "Common/precompiled.h"
#include "Cafe/CafeSystem.h"
#include "ExceptionHandler.h"

#include <Windows.h>
#include <Dbghelp.h>
#include <shellapi.h>
#include <cstdlib>
#include <exception>

#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/Debugger/GDBStub.h"

LONG handleException_SINGLE_STEP(PEXCEPTION_POINTERS pExceptionInfo)
{
	return EXCEPTION_CONTINUE_SEARCH;
}

#include <boost/algorithm/string.hpp>
BOOL CALLBACK MyMiniDumpCallback(PVOID pParam, const PMINIDUMP_CALLBACK_INPUT pInput, PMINIDUMP_CALLBACK_OUTPUT pOutput)
{
	if (!pInput || !pOutput)
		return FALSE;

	switch (pInput->CallbackType)
	{
	case IncludeModuleCallback:
	case IncludeThreadCallback:
	case ThreadCallback:
	case ThreadExCallback:
		return TRUE;

	case ModuleCallback:

		if (!(pOutput->ModuleWriteFlags & ModuleReferencedByMemory))
			pOutput->ModuleWriteFlags &= ~ModuleWriteModule;

		return TRUE;
	}

	return FALSE;

}

bool CreateMiniDump(CrashDump dump, EXCEPTION_POINTERS* pep)
{
	if (dump == CrashDump::Disabled)
		return true;

	fs::path p = ActiveSettings::GetUserDataPath("crashdump");

	std::error_code ec;
	fs::create_directories(p, ec);
	if (ec)
		return false;

	const auto now = std::chrono::system_clock::now();
	const auto temp_time = std::chrono::system_clock::to_time_t(now);
	const auto& time = *std::gmtime(&temp_time);

	p /= fmt::format("crash_{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}.dmp", 1900 + time.tm_year, time.tm_mon + 1, time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec);

	const auto hFile = CreateFileW(p.wstring().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
		return false;

	MINIDUMP_EXCEPTION_INFORMATION mdei;
	mdei.ThreadId = GetCurrentThreadId();
	mdei.ExceptionPointers = pep;
	mdei.ClientPointers = FALSE;

	MINIDUMP_CALLBACK_INFORMATION mci;
	mci.CallbackRoutine = (MINIDUMP_CALLBACK_ROUTINE)MyMiniDumpCallback;
	mci.CallbackParam = nullptr;

	MINIDUMP_TYPE mdt;
	if (dump == CrashDump::Full)
	{
		mdt = (MINIDUMP_TYPE)(MiniDumpWithPrivateReadWriteMemory |
			MiniDumpWithDataSegs |
			MiniDumpWithHandleData |
			MiniDumpWithFullMemoryInfo |
			MiniDumpWithThreadInfo |
			MiniDumpWithUnloadedModules);
	}
	else
	{
		mdt = (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory);
	}

	const auto result = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile, mdt, &mdei, nullptr, &mci);
	CloseHandle(hFile);
	return result != FALSE;
}

void DumpThreadStackTrace(const CONTEXT* context, HANDLE hThread = GetCurrentThread())
{
	HANDLE process = GetCurrentProcess();
	SymInitialize(process, NULL, TRUE);

	char dumpLine[1024 * 4];
	uint64 stack[40];
	uint32 frameCount = 0;
	// copy context since StackWalk64 modifies it
	CONTEXT unwindContext = *context;
	STACKFRAME64 frame{};
	frame.AddrPC = {unwindContext.Rip, 0, AddrModeFlat};
	frame.AddrStack = {unwindContext.Rsp, 0, AddrModeFlat};
	frame.AddrFrame = {unwindContext.Rbp, 0, AddrModeFlat};
	uint64 previousStackPointer = 0;
	while (frameCount < std::size(stack) && StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, hThread, &frame, &unwindContext, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
	{
		if (!frame.AddrPC.Offset || (frameCount > 0 && stack[frameCount - 1] == frame.AddrPC.Offset && previousStackPointer == frame.AddrStack.Offset))
			break;
		stack[frameCount++] = frame.AddrPC.Offset;
		previousStackPointer = frame.AddrStack.Offset;
	}
	// if stack unwinding fails then manually add the faulting instruction as the only stack frame
	if (frameCount == 0 && context->Rip)
		stack[frameCount++] = context->Rip;
	SYMBOL_INFO* symbol = (SYMBOL_INFO*)calloc(sizeof(SYMBOL_INFO) + 256 * sizeof(char), 1);
	symbol->MaxNameLen = 255;
	symbol->SizeOfStruct = sizeof(SYMBOL_INFO);

	CrashLog_WriteHeader("Stack trace");
	for (uint32 i = 0; i < frameCount; i++)
	{
		uint64 stackTraceOffset = stack[i];
		DWORD64 displacement = 0;
		const bool hasSym = SymFromAddr(process, stackTraceOffset, &displacement, symbol) != FALSE &&
			displacement <= 0x10000ULL;
		if (!hasSym)
			symbol->Name[0] = '\0';
		sprintf(dumpLine, "0x%016I64x ", (uint64)(size_t)stack[i]);
		cemuLog_writePlainToLog(dumpLine);
		// module name
		HMODULE stackModule;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCSTR)stackTraceOffset, &stackModule))
		{
			char moduleName[512];
			moduleName[0] = '\0';
			GetModuleFileNameA(stackModule, moduleName, 512);
			sint32 moduleNameStartIndex = std::max((sint32)0, (sint32)strlen(moduleName) - 1);
			while (moduleNameStartIndex > 0)
			{
				if (moduleName[moduleNameStartIndex] == '\\' || moduleName[moduleNameStartIndex] == '/')
				{
					moduleNameStartIndex++;
					break;
				}
				moduleNameStartIndex--;
			}

			DWORD64 moduleAddress = (DWORD64)GetModuleHandleA(moduleName);
			sint32 relativeOffset = 0;
			if (moduleAddress != 0)
				relativeOffset = stackTraceOffset - moduleAddress;

			sprintf(dumpLine, "+0x%08x %-16s", relativeOffset, moduleName + moduleNameStartIndex);
			cemuLog_writePlainToLog(dumpLine);
		}
		else
		{
			sprintf(dumpLine, "+0x00000000 %-16s", "NULL");
			cemuLog_writePlainToLog(dumpLine);
		}
		// function name
		if (hasSym && displacement != 0)
			std::snprintf(dumpLine, sizeof(dumpLine), " %s+0x%llx\n", symbol->Name, (unsigned long long)displacement);
		else
			std::snprintf(dumpLine, sizeof(dumpLine), " %s\n", symbol->Name);
		cemuLog_writePlainToLog(dumpLine);
	}

	free(symbol);
}

void DumpThreadStackTrace()
{
	CONTEXT context;
	RtlCaptureContext(&context);
	DumpThreadStackTrace(&context);
}

namespace
{
	CrashDump GetEffectiveCrashDumpMode()
	{
		const auto cfgMode = GetConfig().crash_dump.GetValue();
		if (cfgMode != CrashDump::Disabled)
			return cfgMode;
		const char* env = std::getenv("CEMU_FORGLORY_CRASH_DUMP");
		if (env && env[0] != '\0' && env[0] != '0')
			return CrashDump::Lite;
		return CrashDump::Disabled;
	}
}

void createCrashlog(EXCEPTION_POINTERS* e, PCONTEXT context, HANDLE hThread = GetCurrentThread())
{
    if(!CrashLog_Create())
        return; // give up if crashlog was already created

	const auto crash_dump = GetEffectiveCrashDumpMode();
	const auto dump_written = CreateMiniDump(crash_dump, e);
	if (!dump_written)
		cemuLog_writeLineToLog(fmt::format("couldn't write minidump {:#x}", GetLastError()), false, true);

	char dumpLine[1024 * 4];

	// info about Cemu version
	sprintf(dumpLine, "\nCrashlog for %s\n", BUILD_VERSION_WITH_NAME_STRING);
	cemuLog_writePlainToLog(dumpLine);

	SYSTEMTIME sysTime;
	GetSystemTime(&sysTime);
	sprintf(dumpLine, "Date: %02d-%02d-%04d %02d:%02d:%02d\n\n", (sint32)sysTime.wDay, (sint32)sysTime.wMonth, (sint32)sysTime.wYear, (sint32)sysTime.wHour, (sint32)sysTime.wMinute, (sint32)sysTime.wSecond);
	cemuLog_writePlainToLog(dumpLine);

	DumpThreadStackTrace(context, hThread);
	// info about exception
	bool faultOutsideModules = false;
	if (e && e->ExceptionRecord)
	{
		HMODULE exceptionModule;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(e->ExceptionRecord->ExceptionAddress), &exceptionModule))
		{
			char moduleName[512];
			moduleName[0] = '\0';
			GetModuleFileNameA(exceptionModule, moduleName, 512);
			sint32 moduleNameStartIndex = std::max((sint32)0, (sint32)strlen(moduleName) - 1);
			while (moduleNameStartIndex > 0)
			{
				if (moduleName[moduleNameStartIndex] == '\\' || moduleName[moduleNameStartIndex] == '/')
				{
					moduleNameStartIndex++;
					break;
				}
				moduleNameStartIndex--;
			}
			sprintf(dumpLine, "Exception 0x%08x at 0x%I64x(+0x%I64x) in module %s\n", (uint32)e->ExceptionRecord->ExceptionCode, (uint64)e->ExceptionRecord->ExceptionAddress, (uint64)e->ExceptionRecord->ExceptionAddress - (uint64)exceptionModule, moduleName + moduleNameStartIndex);
			cemuLog_writePlainToLog(dumpLine);
		}
		else
		{
			faultOutsideModules = true;
			sprintf(dumpLine, "Exception 0x%08x at 0x%I64x (unmapped/JIT)\n", (uint32)e->ExceptionRecord->ExceptionCode, (uint64)e->ExceptionRecord->ExceptionAddress);
			cemuLog_writePlainToLog(dumpLine);
		}
		if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2)
		{
			const ULONG_PTR op = e->ExceptionRecord->ExceptionInformation[0];
			const char* opName = (op == 0) ? "READ" : ((op == 1) ? "WRITE" : ((op == 8) ? "DEP" : "OP"));
			sprintf(dumpLine, "AccessViolation: %s at 0x%016I64x\n", opName, (uint64)e->ExceptionRecord->ExceptionInformation[1]);
			cemuLog_writePlainToLog(dumpLine);
		}
	}
	sprintf(dumpLine, "cemu.exe at 0x%I64x\n", (uint64)GetModuleHandle(NULL));
	cemuLog_writePlainToLog(dumpLine);
	// register info
	sprintf(dumpLine, "\n");
	cemuLog_writePlainToLog(dumpLine);
	sprintf(dumpLine, "RAX=%016I64x RBX=%016I64x RCX=%016I64x RDX=%016I64x\n", context->Rax, context->Rbx, context->Rcx, context->Rdx);
	cemuLog_writePlainToLog(dumpLine);
	sprintf(dumpLine, "RSP=%016I64x RBP=%016I64x RDI=%016I64x RSI=%016I64x\n", context->Rsp, context->Rbp, context->Rdi, context->Rsi);
	cemuLog_writePlainToLog(dumpLine);
	sprintf(dumpLine, "R8 =%016I64x R9 =%016I64x R10=%016I64x R11=%016I64x\n", context->R8, context->R9, context->R10, context->R11);
	cemuLog_writePlainToLog(dumpLine);
	sprintf(dumpLine, "R12=%016I64x R13=%016I64x R14=%016I64x R15=%016I64x\n", context->R12, context->R13, context->R14, context->R15);
	cemuLog_writePlainToLog(dumpLine);
	if (faultOutsideModules && context->Rsp != 0)
	{
		MEMORY_BASIC_INFORMATION mbi{};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(context->Rsp), &mbi, sizeof(mbi)) != 0 &&
		    mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0)
		{
			const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
			const size_t availBytes = (regionEnd > context->Rsp) ? std::min<size_t>(regionEnd - context->Rsp, 384u) : 0u;
			const size_t nQwords = availBytes / sizeof(uint64);
			const auto* sp = reinterpret_cast<const uint64*>(context->Rsp);
			cemuLog_writePlainToLog("JIT stack scan (guest PPC return addresses / qwords):\n");
			for (size_t i = 0; i < nQwords; ++i)
			{
				const uint64 v = sp[i];
				if (v >= 0x02000000ULL && v <= 0x0FFFFFFFULL)
				{
					sprintf(dumpLine, "  [RSP+0x%03zx] 0x%08I64x (guest-code)\n", i * sizeof(uint64), v);
					cemuLog_writePlainToLog(dumpLine);
				}
			}
		}
	}

    CrashLog_SetOutputChannels(false, true);
    ExceptionHandler_LogGeneralInfo();
    CrashLog_SetOutputChannels(true, true);

	cemuLog_waitForFlush();

	// Save a copy of the active log into crashdump/log_*.txt whenever crash dumps are enabled
	// (even if MiniDumpWriteDump failed) using cemuLog_GetLogFilePath() so --log-file runs are captured.
	if (crash_dump != CrashDump::Disabled)
	{
		const auto now = std::chrono::system_clock::now();
		const auto temp_time = std::chrono::system_clock::to_time_t(now);
		const auto& time = *std::gmtime(&temp_time);

		fs::path p = ActiveSettings::GetUserDataPath("crashdump");
		std::error_code ec;
		fs::create_directories(p, ec);
		p /= fmt::format("log_{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}.txt", 1900 + time.tm_year, time.tm_mon + 1, time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec);

		fs::path srcLog = cemuLog_GetLogFilePath();
		if (!fs::exists(srcLog, ec))
			srcLog = ActiveSettings::GetUserDataPath("log.txt");
		fs::copy_file(srcLog, p, fs::copy_options::overwrite_existing, ec);
	}

	const UINT exitCode = (e && e->ExceptionRecord && e->ExceptionRecord->ExceptionCode != 0)
		? static_cast<UINT>(e->ExceptionRecord->ExceptionCode)
		: 1u;
	TerminateProcess(GetCurrentProcess(), exitCode);
	return;
}

bool logCrashlog;

int crashlogThread(void* exceptionInfoRawPtr)
{
	PEXCEPTION_POINTERS pExceptionInfo = (PEXCEPTION_POINTERS)exceptionInfoRawPtr;
	createCrashlog(pExceptionInfo, pExceptionInfo->ContextRecord);
	logCrashlog = true;
	return 0;
}

void debugger_handleSingleStepException(uint64 dr6);


LONG WINAPI VectoredExceptionHandler(PEXCEPTION_POINTERS pExceptionInfo)
{
	if (pExceptionInfo->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP)
	{
		LONG r = handleException_SINGLE_STEP(pExceptionInfo);
		if (r != EXCEPTION_CONTINUE_SEARCH)
			return r;

		if (GetBits(pExceptionInfo->ContextRecord->Dr6, 0, 1) || GetBits(pExceptionInfo->ContextRecord->Dr6, 1, 1))
			debugger_handleSingleStepException(pExceptionInfo->ContextRecord->Dr6);
		else if (GetBits(pExceptionInfo->ContextRecord->Dr6, 2, 1) || GetBits(pExceptionInfo->ContextRecord->Dr6, 3, 1))
			g_gdbstub->HandleAccessException(pExceptionInfo->ContextRecord->Dr6);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

struct CrashlogWorkerArgs
{
	PEXCEPTION_POINTERS exceptionInfo;
	HANDLE faultingThread;
};

DWORD WINAPI CrashlogWorkerThreadProc(LPVOID param)
{
	auto* args = static_cast<CrashlogWorkerArgs*>(param);
	if (args && args->exceptionInfo)
	{
		HANDLE hThread = args->faultingThread ? args->faultingThread : GetCurrentThread();
		createCrashlog(args->exceptionInfo, args->exceptionInfo->ContextRecord, hThread);
	}
	return 0;
}

void CreateCrashlogForException(PEXCEPTION_POINTERS pExceptionInfo)
{
	if (!pExceptionInfo || !pExceptionInfo->ExceptionRecord || !pExceptionInfo->ContextRecord)
		return;
	if (pExceptionInfo->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
	{
		// Run crashlog formatting/symbolization on a fresh thread stack so an exhausted
		// faulting thread stack cannot double-fault before flushing diagnostics.
		HANDLE realThread = nullptr;
		if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &realThread, 0, FALSE, DUPLICATE_SAME_ACCESS))
			realThread = nullptr;
		CrashlogWorkerArgs args{ pExceptionInfo, realThread };
		HANDLE worker = CreateThread(nullptr, 512u * 1024u, CrashlogWorkerThreadProc, &args, 0, nullptr);
		if (worker)
		{
			WaitForSingleObject(worker, 15000);
			CloseHandle(worker);
			if (realThread)
				CloseHandle(realThread);
			TerminateProcess(GetCurrentProcess(), static_cast<UINT>(EXCEPTION_STACK_OVERFLOW));
			return;
		}
		if (realThread)
			CloseHandle(realThread);
	}
	createCrashlog(pExceptionInfo, pExceptionInfo->ContextRecord);
}

bool IsReadableStackAddress(DWORD64 rsp)
{
	if (rsp == 0)
		return false;
	MEMORY_BASIC_INFORMATION mbi{};
	if (VirtualQuery(reinterpret_cast<LPCVOID>(rsp), &mbi, sizeof(mbi)) == 0)
		return false;
	return mbi.State == MEM_COMMIT &&
		(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0;
}

// Verifies whether Win64 table-based SEH unwinding can reach kernel32/ntdll thread base
// frames (BaseThreadInitThunk / RtlUserThreadStart -> UnhandledExceptionFilter).
// When an external DLL faults with corrupted RSP or missing .pdata, RtlDispatchException
// aborts directly to WER without ever invoking SetUnhandledExceptionFilter.
bool CanUnwindToThreadBase(const CONTEXT* ctx)
{
	if (!ctx)
		return false;
	CONTEXT unwind = *ctx;
	HMODULE hKernel32 = GetModuleHandleA("kernel32.dll");
	HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
	for (int depth = 0; depth < 128; ++depth)
	{
		if (unwind.Rip == 0)
			return false;
		HMODULE mod = nullptr;
		if (GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(unwind.Rip), &mod) != FALSE)
		{
			if (mod == hKernel32 || mod == hNtdll)
				return true;
		}
		DWORD64 imageBase = 0;
		PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(unwind.Rip, &imageBase, nullptr);
		if (!rf)
		{
			if (depth == 0 && IsReadableStackAddress(unwind.Rsp))
			{
				unwind.Rip = *reinterpret_cast<const DWORD64*>(unwind.Rsp);
				unwind.Rsp += sizeof(DWORD64);
				continue;
			}
			return false;
		}
		PVOID handlerData = nullptr;
		DWORD64 establisherFrame = 0;
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, unwind.Rip, rf, &unwind, &handlerData, &establisherFrame, nullptr);
	}
	return false;
}

LONG WINAPI cemu_unhandledExceptionFilter(EXCEPTION_POINTERS* pExceptionInfo);

LONG WINAPI FatalJitVectoredExceptionHandler(PEXCEPTION_POINTERS pExceptionInfo)
{
	if (!pExceptionInfo || !pExceptionInfo->ExceptionRecord || !pExceptionInfo->ContextRecord)
		return EXCEPTION_CONTINUE_SEARCH;
	const DWORD code = pExceptionInfo->ExceptionRecord->ExceptionCode;
	if (code != EXCEPTION_ACCESS_VIOLATION &&
		code != EXCEPTION_ILLEGAL_INSTRUCTION &&
		code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
		code != EXCEPTION_PRIV_INSTRUCTION &&
		code != EXCEPTION_STACK_OVERFLOW)
		return EXCEPTION_CONTINUE_SEARCH;
	// Allow attached native debuggers to receive second-chance exceptions normally.
	if (IsDebuggerPresent())
		return EXCEPTION_CONTINUE_SEARCH;
	// Registered with First=0 (tail of VEH list), so RollbackCow's CowVehHandler (First=1) always
	// runs first and resolves CoW write faults. Do NOT bail on RtlLookupFunctionEntry: Poyo JIT
	// registers a blanket RtlAddFunctionTable over its dynamic arena, so Win64 RtlVirtualUnwind
	// can still terminate via WER before SetUnhandledExceptionFilter runs.
	const DWORD64 rip = pExceptionInfo->ContextRecord->Rip;
	HMODULE mod = nullptr;
	const bool inModule = GetModuleHandleExA(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCSTR>(rip), &mod) != FALSE;
	const bool inSelfExe = inModule && (mod == GetModuleHandleA(nullptr));
	const bool hasActivePpc = (PPCInterpreter_getCurrentInstance() != nullptr);
	if (!inModule || inSelfExe || hasActivePpc)
	{
		CreateCrashlogForException(pExceptionInfo);
		return EXCEPTION_CONTINUE_SEARCH;
	}
	// External DLL fault (e.g. nvoglv64.dll / igvk64.dll) with no active PPC instance:
	// 1) Re-assert our process-wide UnhandledExceptionFilter in case a graphics driver,
	//    overlay, or runtime DLL clobbered SetUnhandledExceptionFilter after startup.
	//    SEH-handled first-chance DLL AVs still resolve cleanly inside the DLL's __except
	//    block without reaching cemu_unhandledExceptionFilter (zero false positives).
	// 2) If stack overflow or broken unwind tables prevent SEH from reaching
	//    BaseThreadInitThunk -> UnhandledExceptionFilter, capture the crashlog immediately
	//    before Windows WER terminates the process silently.
	SetUnhandledExceptionFilter(cemu_unhandledExceptionFilter);
	if (code == EXCEPTION_STACK_OVERFLOW || !CanUnwindToThreadBase(pExceptionInfo->ContextRecord))
		CreateCrashlogForException(pExceptionInfo);
	return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI cemu_unhandledExceptionFilter(EXCEPTION_POINTERS* pExceptionInfo)
{
	CreateCrashlogForException(pExceptionInfo);
	return EXCEPTION_NONCONTINUABLE_EXCEPTION;
}

[[noreturn]] void cemu_terminateHandler()
{
	std::string msg = "std::terminate called without an active C++ exception";
	if (auto eptr = std::current_exception())
	{
		try
		{
			std::rethrow_exception(eptr);
		}
		catch (const std::exception& ex)
		{
			msg = std::string("Uncaught C++ exception: ") + (ex.what() ? ex.what() : "(null)");
		}
		catch (...)
		{
			msg = "Uncaught non-std C++ exception";
		}
	}
	cemuLog_log(LogType::Force, "Fatal C++ terminate: {}", msg);
	if (CrashLog_Create())
	{
		char header[512];
		std::snprintf(header, sizeof(header), "\nCrashlog for %s (std::terminate)\n%s\n",
			BUILD_VERSION_WITH_NAME_STRING, msg.c_str());
		cemuLog_writePlainToLog(header);
		DumpThreadStackTrace();
		cemuLog_waitForFlush();

		std::time_t time_t_now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
		std::tm time{};
		gmtime_s(&time, &time_t_now);
		fs::path p = ActiveSettings::GetUserDataPath("crashdump");
		std::error_code ec;
		fs::create_directories(p, ec);
		p /= fmt::format("log_{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}.txt",
			1900 + time.tm_year, time.tm_mon + 1, time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec);
		fs::path srcLog = cemuLog_GetLogFilePath();
		if (!fs::exists(srcLog, ec))
			srcLog = ActiveSettings::GetUserDataPath("log.txt");
		fs::copy_file(srcLog, p, fs::copy_options::overwrite_existing, ec);
	}
	else
	{
		cemuLog_waitForFlush();
	}
	TerminateProcess(GetCurrentProcess(), 0xC0000409u);
}

void ExceptionHandler_Init()
{
	ULONG stackGuarantee = 32768;
	SetThreadStackGuarantee(&stackGuarantee);
	SetUnhandledExceptionFilter(cemu_unhandledExceptionFilter);
	std::set_terminate(cemu_terminateHandler);
	AddVectoredExceptionHandler(1, VectoredExceptionHandler);
	AddVectoredExceptionHandler(0, FatalJitVectoredExceptionHandler);
	SetErrorMode(SEM_FAILCRITICALERRORS);
}
