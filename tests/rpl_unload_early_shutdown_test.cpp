// Red-before-fix / green-after-fix regression test for #475:
// Early-boot WM_CLOSE after LoadMainExecutable() -> RPLLoader_AddDependency() +
// RPLLoader_LoadFromMemory() (+ RPLLoader_SetMainModule()) and BEFORE
// RPLLoader_UpdateDependencies() must NEVER null-deref in RPLLoader_UnloadAll() ->
// RPLLoader_UnloadModule(nullptr, true) (0xc0000005 READ at +0x30).
//
// Compiles and executes the real src/Cafe/OS/RPL/rpl.cpp directly with minimal
// guest-memory and HLE stubs on an in-memory synthetic RPX image (zero game data).

#include "Common/precompiled.h"
#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include "Cafe/OS/RPL/rpl_symbol_storage.h"
#include "Cafe/OS/RPL/COSModule.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Espresso/Debugger/Debugger.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/OS/libs/coreinit/coreinit.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_DynLoad.h"
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/Rollback/Rollback.h"
#include "Common/CafeStaticVar.h"
#include "config/ActiveSettings.h"
#include "util/crypto/crc32.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif

// ---- Minimal runtime stubs required to link src/Cafe/OS/RPL/rpl.cpp standalone ----

uint8* memory_base = nullptr;
uint64 s_loggingFlagMask = 0;

bool cemuLog_log(LogType /*type*/, std::string_view /*text*/) { return false; }

uint8* memory_getPointerFromVirtualOffset(uint32 offset)
{
	return memory_base + offset;
}

uint32 memory_getVirtualOffsetFromPointer(void* ptr)
{
	return static_cast<uint32>(reinterpret_cast<uintptr_t>(ptr) - reinterpret_cast<uintptr_t>(memory_base));
}

void memory_writeU8(uint32 addr, uint8 value)
{
	memory_base[addr] = value;
}

void memory_writeU32(uint32 addr, uint32 value)
{
	*reinterpret_cast<uint32be*>(memory_base + addr) = value;
}

uint32 memory_readU32(uint32 addr)
{
	return *reinterpret_cast<uint32be*>(memory_base + addr);
}

int PPCInterpreter_registerHLECall(void (*)(PPCInterpreter_t*), std::string) { return 0; }
uint8* PPCInterpreter_PushAndReturnStackPointer(sint32 /*offset*/) { return nullptr; }
void PPCInterpreterModifyStackPointer(sint32 /*offset*/) {}
PPCInterpreter_t* PPCCore_executeCallbackInternal(uint32 /*functionMPTR*/) { return nullptr; }

namespace
{
	uint8* g_guestMemBase = nullptr;
	uint32 g_sysAllocCursor = 0x10000000u;

	bool InitTestGuestMemory()
	{
		// Reserve a 4 GiB address window and commit only the small regions needed by RPLLoader:
		//   - MEMORY_CODE_TRAMPOLINE_AREA_ADDR (0x01800000, size 0x00800000)
		//   - MEMORY_CODEAREA_ADDR             (0x02000000, commit 16 MiB)
		//   - MEMORY_DATA_AREA / 0x10000000    (commit 16 MiB)
		//   - MEMORY_RPLLOADER_AREA_ADDR       (commit 4 MiB)
#if defined(_WIN32)
		g_guestMemBase = static_cast<uint8*>(
			VirtualAlloc(nullptr, 0x100000000ULL, MEM_RESERVE, PAGE_NOACCESS));
		if (!g_guestMemBase)
			return false;
		auto commit = [](uint32 addr, uint32 size) -> bool {
			return VirtualAlloc(g_guestMemBase + addr, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
		};
		if (!commit(MEMORY_CODE_TRAMPOLINE_AREA_ADDR, MEMORY_CODE_TRAMPOLINE_AREA_SIZE))
			return false;
		if (!commit(MEMORY_CODEAREA_ADDR, 16u * 1024u * 1024u))
			return false;
		if (!commit(0x10000000u, 16u * 1024u * 1024u))
			return false;
		if (!commit(MEMORY_RPLLOADER_AREA_ADDR, 4u * 1024u * 1024u))
			return false;
#else
		g_guestMemBase = static_cast<uint8*>(
			mmap(nullptr, 0x100000000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
		if (g_guestMemBase == MAP_FAILED)
			return false;
		auto commit = [](uint32 addr, uint32 size) -> bool {
			return mprotect(g_guestMemBase + addr, size, PROT_READ | PROT_WRITE) == 0;
		};
		if (!commit(MEMORY_CODE_TRAMPOLINE_AREA_ADDR, MEMORY_CODE_TRAMPOLINE_AREA_SIZE))
			return false;
		if (!commit(MEMORY_CODEAREA_ADDR, 16u * 1024u * 1024u))
			return false;
		if (!commit(0x10000000u, 16u * 1024u * 1024u))
			return false;
		if (!commit(MEMORY_RPLLOADER_AREA_ADDR, 4u * 1024u * 1024u))
			return false;
#endif
		memory_base = g_guestMemBase;
		return true;
	}

	class FakeCoreinitModule final : public COSModule
	{
	public:
		int mappedCount = 0;
		int unmappedCount = 0;
		int entryLoadCount = 0;
		int entryUnloadCount = 0;

		void Reset()
		{
			mappedCount = 0;
			unmappedCount = 0;
			entryLoadCount = 0;
			entryUnloadCount = 0;
		}

		std::string_view GetName() override { return "coreinit"; }
		void RPLMapped() override { ++mappedCount; }
		void RPLUnmapped() override { ++unmappedCount; }
		void rpl_entry(uint32 /*handle*/, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
				++entryLoadCount;
			else if (reason == coreinit::RplEntryReason::Unloaded)
				++entryUnloadCount;
		}
	};

	class FakeChainedModule final : public COSModule
	{
	public:
		int mappedCount = 0;
		int unmappedCount = 0;
		int entryLoadCount = 0;
		int entryUnloadCount = 0;

		void Reset()
		{
			mappedCount = 0;
			unmappedCount = 0;
			entryLoadCount = 0;
			entryUnloadCount = 0;
		}

		std::string_view GetName() override { return "tcl_chained"; }
		void RPLMapped() override { ++mappedCount; }
		void RPLUnmapped() override { ++unmappedCount; }
		void rpl_entry(uint32 /*handle*/, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
				++entryLoadCount;
			else if (reason == coreinit::RplEntryReason::Unloaded)
				++entryUnloadCount;
		}
	};

	class FakePadscoreModule final : public COSModule
	{
	public:
		int mappedCount = 0;
		int unmappedCount = 0;
		int unmappedWithoutMapCount = 0;
		int entryLoadCount = 0;
		int entryUnloadCount = 0;
		bool isCurrentlyMapped = false;

		void Reset()
		{
			mappedCount = 0;
			unmappedCount = 0;
			unmappedWithoutMapCount = 0;
			entryLoadCount = 0;
			entryUnloadCount = 0;
			isCurrentlyMapped = false;
		}

		std::string_view GetName() override { return "padscore"; }
		std::vector<std::string_view> GetDependencies() override { return { "tcl_chained" }; }
		void RPLMapped() override
		{
			++mappedCount;
			isCurrentlyMapped = true;
		}
		void RPLUnmapped() override
		{
			if (!isCurrentlyMapped)
				++unmappedWithoutMapCount;
			++unmappedCount;
			isCurrentlyMapped = false;
		}
		void rpl_entry(uint32 /*handle*/, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
				++entryLoadCount;
			else if (reason == coreinit::RplEntryReason::Unloaded)
				++entryUnloadCount;
		}
	};

	FakeCoreinitModule g_fakeCoreinit;
	FakeChainedModule g_fakeChained;
	FakePadscoreModule g_fakePadscore;
	COSModule* g_cosModules[] = { &g_fakeCoreinit, &g_fakeChained, &g_fakePadscore };
} // namespace

DebuggerDispatcher g_debuggerDispatcher;

std::span<COSModule*> GetCOSModules()
{
	return std::span<COSModule*>(g_cosModules, std::size(g_cosModules));
}

MPTR OSAllocFromSystem(uint32 size, uint32 alignment)
{
	const uint32 align = std::max<uint32>(alignment, 4u);
	g_sysAllocCursor = (g_sysAllocCursor + align - 1u) & ~(align - 1u);
	const uint32 addr = g_sysAllocCursor;
	g_sysAllocCursor += std::max<uint32>(size, 4u);
	return addr;
}

void PPCRecompiler_allocateRange(uint32 /*startAddress*/, uint32 /*size*/) {}
void PPCRecompiler_invalidateRange(uint32 /*startAddress*/, uint32 /*size*/) {}
PPCInterpreter_t* PPCInterpreter_getCurrentInstance() { return nullptr; }
uint32 PPCCoreCallback(uint32 /*functionMPTR*/, uint32 /*r3*/, uint32 /*r4*/, uint32 /*r5*/, uint32 /*r6*/, uint32 /*r7*/, uint32 /*r8*/, uint32 /*r9*/, uint32 /*r10*/)
{
	return 0;
}

sint32 osLib_getFunctionIndex(const char* /*libraryName*/, const char* /*functionName*/) { return -1; }
uint32 osLib_getPointer(const char* /*libraryName*/, const char* /*functionName*/) { return 0; }
void osLib_addFunctionInternal(const char* /*libraryName*/, const char* /*functionName*/, void(*)(PPCInterpreter_t*)) {}

void rplSymbolStorage_unloadAll() {}
RPLStoredSymbol* rplSymbolStorage_store(const char* /*libName*/, const char* /*symbolName*/, MPTR /*address*/, uint32 /*type*/) { return nullptr; }
void rplSymbolStorage_createJumpProxySymbol(MPTR /*jumpAddress*/, MPTR /*destAddress*/) {}

void GraphicPack2::NotifyModuleLoaded(const RPLModule* /*rpl*/) {}

namespace coreinit
{
	COSStaticData g_coreinitStaticData;
	bool g_singleThreadSchedulerBypass = true;
	thread_local sint32 g_testSchedulerLockCount = 0;

#if BOOST_OS_WINDOWS
	bool IsCurrentThreadSingleCoreSched() noexcept { return true; }
	sint32 GetSchedulerLockCount() noexcept { return g_testSchedulerLockCount; }
	void AdjustSchedulerLockCount(sint32 delta) noexcept { g_testSchedulerLockCount += delta; }
#else
	thread_local sint32 s_schedulerLockCount = 0;
	thread_local bool t_isSingleCoreSchedThread = true;
#endif

	bool IsSchedulerLockInitialized() noexcept { return true; }
	uint64 OSGetTime() { return 0; }
	void OSInitEvent(OSEvent* /*event*/, OSEvent::EVENT_STATE /*initialState*/, OSEvent::EVENT_MODE /*mode*/) {}
	void OSWaitEvent(OSEvent* /*event*/) {}
	void OSSignalEventInternal(OSEvent* /*event*/) {}
	bool OSCreateThreadType(OSThread_t* /*thread*/, MPTR /*entryPoint*/, sint32 /*numParam*/, void* /*ptrParam*/, void* /*stackTop2*/, sint32 /*stackSize*/, sint32 /*priority*/, uint32 /*attr*/, OSThread_t::THREAD_TYPE /*threadType*/) { return true; }
	sint32 OSResumeThread(OSThread_t* /*thread*/) { return 0; }
	void OSSetThreadName(OSThread_t* /*thread*/, const char* /*name*/) {}
	void OSInitThreadQueue(OSThreadQueue* /*threadQueue*/) {}
	void OSInitThreadQueueEx(OSThreadQueue* /*threadQueue*/, void* /*parent*/) {}
	OSThread_t* OSGetCurrentThread() { return nullptr; }
	void OSThreadQueueInternal::queueAndWait(OSThread_t* /*thread*/) {}
	void OSThreadQueueInternal::wakeupEntireWaitQueue(bool /*isInterrupt*/, bool /*reschedule*/) {}

	uint32 OSDynLoad_GetAllocator(uint32be* funcAlloc, uint32be* funcFree)
	{
		if (funcAlloc)
			*funcAlloc = 0;
		if (funcFree)
			*funcFree = 0;
		return 0;
	}
}

bool cemuLog_advancedPPCLoggingEnabled() { return false; }
uint32 coreinit_allocFromSysArea(uint32 size, uint32 alignment) { return OSAllocFromSystem(size, alignment); }
void coreinit_freeToSysArea(uint32 /*addr*/) {}
MMURange::MMURange(const uint32 baseAddress, const uint32 size, MMU_MEM_AREA_ID areaId, const std::string_view name, MFLAG flags)
	: baseAddress(baseAddress), size(size), initSize(size), areaId(areaId), name(name), flags(flags) {}
MMURange mmuRange_IOSU_AREA(0, 0, MMU_MEM_AREA_ID::IOSU_PRIVATE, "IOSU_PRIVATE");

void __OSLockSchedulerSlow(void* /*obj*/)
{
	coreinit::AdjustSchedulerLockCount(1);
}

void __OSUnlockSchedulerSlow(void* /*obj*/)
{
	coreinit::AdjustSchedulerLockCount(-1);
}

namespace Rollback
{
	bool IsEnabled() { return false; }
	uint64_t GetCurrentEpoch() { return 0; }
}

namespace PoyoBridge
{
	bool IsEnabled() { return false; }
	void RegisterHleTrampoline(uint32_t, int32_t, HleHookKind, uint16_t, uint16_t, bool) {}
	void PrecompileFunctions(const uint32_t*, size_t) {}
}

bool ActiveSettings::LoadSharedLibrariesEnabled() { return false; }

bool fsc_doesFileExist(const char* /*path*/, sint32 /*maxPriority*/) { return false; }
uint8* fsc_extractFile(const char* /*path*/, uint32* /*fileSize*/, sint32 /*maxPriority*/, FscExtractDiagnostics* /*diag*/) { return nullptr; }

// ---- Minimal synthetic RPX builder (zero copyrighted game data) ----

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] rpl_unload_early_shutdown_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define RPL_CHECK(expr) Check((expr), #expr, __LINE__)

	std::vector<uint8> BuildMinimalSyntheticRpx()
	{
		// Layout:
		//   0x000..0x034 : RPLFileHeader (0x34 bytes)
		//   0x040..0x0E0 : 4 * RPLFileSectionEntry (4 * 0x28 = 0xA0 bytes)
		//                  [0] null section
		//                  [1] .text (SHT_PROGBITS, flags = SHF_ALLOC(2) | SHF_EXEC(4), vaddr 0x02000000, 16 bytes)
		//                  [2] SHT_RPL_CRCS (4 * uint32be)
		//                  [3] SHT_RPL_FILEINFO (RPLFileInfoData)
		//   0x100..0x110 : .text raw data (4x PPC blr 0x4E800020)
		//   0x120..0x130 : CRCs table (16 bytes)
		//   0x140..0x1A0 : RPLFileInfoData (0x5C bytes)
		std::vector<uint8> buf(0x200, 0);

		const uint32 secTableOff = 0x040;
		const uint32 textOff = 0x100;
		const uint32 textSize = 0x10;
		const uint32 crcOff = 0x120;
		const uint32 crcSize = 4 * sizeof(uint32be);
		const uint32 fileInfoOff = 0x140;
		const uint32 fileInfoSize = sizeof(RPLFileInfoData);

		auto* hdr = reinterpret_cast<RPLFileHeader*>(buf.data());
		hdr->magic1 = 0x7F454C46u;
		hdr->version04 = 0x01;
		hdr->ukn05 = 0x02;
		hdr->ukn06 = 0x00;
		hdr->magic2_0 = 0xCA;
		hdr->magic2_1 = 0xFE;
		hdr->ukn12 = 0x14;
		hdr->ukn14 = 0x01;
		hdr->entrypoint = 0x02000000u;
		hdr->sectionTableOffset = secTableOff;
		hdr->sectionTableEntrySize = sizeof(RPLFileSectionEntry);
		hdr->sectionTableEntryCount = 4;
		hdr->nameSectionIndex = 0;

		auto* secs = reinterpret_cast<RPLFileSectionEntry*>(buf.data() + secTableOff);
		// Section 1: .text
		secs[1].type = SHT_PROGBITS;
		secs[1].flags = 0x00000006u; // SHF_ALLOC (2) | SHF_EXECUTE (4)
		secs[1].virtualAddress = 0x02000000u;
		secs[1].fileOffset = textOff;
		secs[1].sectionSize = textSize;
		secs[1].alignment = 4;

		// Section 2: CRCS
		secs[2].type = SHT_RPL_CRCS;
		secs[2].flags = 0;
		secs[2].virtualAddress = 0;
		secs[2].fileOffset = crcOff;
		secs[2].sectionSize = crcSize;
		secs[2].alignment = 4;

		// Section 3: FILEINFO
		secs[3].type = SHT_RPL_FILEINFO;
		secs[3].flags = 0;
		secs[3].virtualAddress = 0;
		secs[3].fileOffset = fileInfoOff;
		secs[3].sectionSize = fileInfoSize;
		secs[3].alignment = 4;

		// Fill .text with PPC `blr` instructions
		auto* textWords = reinterpret_cast<uint32be*>(buf.data() + textOff);
		for (int i = 0; i < 4; ++i)
			textWords[i] = 0x4E800020u;

		// Fill FILEINFO
		auto* fi = reinterpret_cast<RPLFileInfoData*>(buf.data() + fileInfoOff);
		fi->fileInfoMagic = 0xCAFE0402u;
		fi->textRegionSize = 0x1000u;
		fi->dataRegionSize = 0x1000u;
		fi->ukn14 = 0x1000u;
		fi->trampolineAdjustment = 0u;
		fi->ukn4C = 0u;
		fi->sdataBase1 = 0x8000u;
		fi->sdataBase2 = 0x8000u;
		fi->flags = 0x02u; // RPX flag

		// Compute FILEINFO CRC so CRC verification stays clean
		auto* crcs = reinterpret_cast<uint32be*>(buf.data() + crcOff);
		crcs[3] = crc32_calc(0, buf.data() + fileInfoOff, fileInfoSize);

		return buf;
	}
} // namespace

int main()
{
	if (!InitTestGuestMemory())
	{
		std::fprintf(stderr, "[FAIL] Failed to reserve test guest memory window\n");
		return 1;
	}

	std::vector<uint8> syntheticRpx = BuildMinimalSyntheticRpx();

	// Case 1 (Exact #475 crash path):
	// LoadCoreinit -> LoadMainExecutable (AddDependency + LoadFromMemory + SetMainModule)
	// -> early WM_CLOSE -> ShutdownTitle -> RPLLoader_UnloadAll() WITHOUT RPLLoader_UpdateDependencies().
	{
		RPLLoader_InitState();
		RPLLoader_LoadCoreinit();
		RPL_CHECK(g_fakeCoreinit.mappedCount == 1);

		RPLLoader_AddDependency("cross_f.rpx", true);
		RPLModule* app = RPLLoader_LoadFromMemory(syntheticRpx.data(), static_cast<sint32>(syntheticRpx.size()), "cross_f.rpx");
		RPL_CHECK(app != nullptr);
		if (app)
		{
			RPLLoader_SetMainModule(app);
			RPL_CHECK(RPLLoader_GetModuleList().size() == 1);
			// Dependency must already be bound immediately after SetMainModule() (before UpdateDependencies).
			RPL_CHECK(RPLLoader_GetMainModuleHandle() != 0);
		}

		// Before the fix, this null-derefs at rpl.cpp:2083 (0xc0000005 READ @ +0x30)!
		RPLLoader_UnloadAll();
		RPL_CHECK(RPLLoader_GetModuleList().empty());
		RPL_CHECK(g_fakeCoreinit.unmappedCount == 1);
	}

	// Case 2 (Defense-in-depth partial-load teardown):
	// AddDependency + LoadFromMemory WITHOUT SetMainModule AND WITHOUT UpdateDependencies
	// -> RPLLoader_UnloadAll() must safely unload the unbound RPLModule without null-deref or heap leak.
	{
		RPLLoader_InitState(); // Also verifies Case 1 leaked zero code/trampoline/workarea heap allocations.
		RPLLoader_AddDependency("partial_boot.rpx", true);
		RPLModule* mod = RPLLoader_LoadFromMemory(syntheticRpx.data(), static_cast<sint32>(syntheticRpx.size()), "partial_boot.rpx");
		RPL_CHECK(mod != nullptr);
		RPL_CHECK(RPLLoader_GetModuleList().size() == 1);

		RPLLoader_UnloadAll();
		RPL_CHECK(RPLLoader_GetModuleList().empty());
	}

	// Case 3 (Repeated early-boot / WM_CLOSE cycles):
	// Verify zero allocator or dependency list leaks across 5 consecutive aborted launches.
	for (int iter = 0; iter < 5; ++iter)
	{
		RPLLoader_InitState();
		RPLLoader_LoadCoreinit();
		RPLLoader_AddDependency("cross_f.rpx", true);
		RPLModule* app = RPLLoader_LoadFromMemory(syntheticRpx.data(), static_cast<sint32>(syntheticRpx.size()), "cross_f.rpx");
		RPL_CHECK(app != nullptr);
		if (app)
			RPLLoader_SetMainModule(app);
		RPLLoader_UnloadAll();
		RPL_CHECK(RPLLoader_GetModuleList().empty());
	}
	RPLLoader_InitState();
	RPL_CHECK(g_fakeCoreinit.mappedCount == 6);
	RPL_CHECK(g_fakeCoreinit.unmappedCount == 6);

	// Case 4 (Exact #660 crash path):
	// RPLLoader_UnloadAll() with mapped coreinit + unmapped HLE module (padscore) added before
	// RPLLoader_UpdateDependencies() must unmap ONLY mapped HLE modules.
	{
		g_fakeCoreinit.Reset();
		g_fakeChained.Reset();
		g_fakePadscore.Reset();

		RPLLoader_InitState();
		RPLLoader_LoadCoreinit();
		RPL_CHECK(g_fakeCoreinit.mappedCount == 1);

		RPLLoader_AddDependency("padscore");
		RPL_CHECK(g_fakePadscore.mappedCount == 0);

		RPLLoader_UnloadAll();
		RPL_CHECK(g_fakeCoreinit.unmappedCount == 1);
		RPL_CHECK(g_fakePadscore.mappedCount == 0);
		RPL_CHECK(g_fakePadscore.unmappedCount == 0);
		RPL_CHECK(g_fakePadscore.unmappedWithoutMapCount == 0);
		RPL_CHECK(g_fakePadscore.entryUnloadCount == 0);
		RPL_CHECK(g_fakeChained.unmappedCount == 0);
	}

	// Case 5 (Normal mapped + entrypoint-called HLE module lifecycle):
	// Mapped HLE modules and their chained dependencies MUST still receive rpl_entry(Unloaded) and RPLUnmapped().
	{
		g_fakeCoreinit.Reset();
		g_fakeChained.Reset();
		g_fakePadscore.Reset();

		RPLLoader_InitState();
		RPLLoader_LoadCoreinit();
		RPLLoader_AddDependency("padscore");
		RPLLoader_UpdateDependencies();
		RPLLoader_CallEntrypoints();

		RPL_CHECK(g_fakePadscore.mappedCount == 1);
		RPL_CHECK(g_fakePadscore.entryLoadCount == 1);
		RPL_CHECK(g_fakeChained.mappedCount == 1);
		RPL_CHECK(g_fakeChained.entryLoadCount == 1);

		RPLLoader_UnloadAll();
		RPL_CHECK(g_fakeCoreinit.unmappedCount == 1);
		RPL_CHECK(g_fakeCoreinit.entryUnloadCount == 1);
		RPL_CHECK(g_fakePadscore.unmappedCount == 1);
		RPL_CHECK(g_fakePadscore.unmappedWithoutMapCount == 0);
		RPL_CHECK(g_fakePadscore.entryUnloadCount == 1);
		RPL_CHECK(g_fakeChained.unmappedCount == 1);
		RPL_CHECK(g_fakeChained.entryUnloadCount == 1);
	}

	// Case 6 (refcount==0 before mapping in RPLLoader_UpdateDependencies):
	// RPLLoader_AddDependency("padscore") + RPLLoader_RemoveDependency("padscore") + RPLLoader_UpdateDependencies()
	// must NOT call rpl_entry(Unloaded), RPLUnmapped(), or chained RPLLoader_RemoveDependency() on unmapped padscore.
	{
		g_fakeCoreinit.Reset();
		g_fakeChained.Reset();
		g_fakePadscore.Reset();

		RPLLoader_InitState();
		RPLLoader_LoadCoreinit();
		// Pre-map tcl_chained at refcount=1 so an erroneous chained RemoveDependency from unmapped padscore
		// would immediately drop tcl_chained to refcount=0 and unload it.
		RPLLoader_AddDependency("tcl_chained");
		RPLLoader_UpdateDependencies();
		RPL_CHECK(g_fakeChained.mappedCount == 1);
		RPL_CHECK(g_fakeChained.unmappedCount == 0);

		RPLLoader_AddDependency("padscore");
		const uint32 padscoreHandle = RPLLoader_GetHandleByModuleName("padscore");
		RPL_CHECK(padscoreHandle != RPL_INVALID_HANDLE);
		RPLLoader_RemoveDependency(padscoreHandle);
		RPLLoader_UpdateDependencies();

		RPL_CHECK(g_fakePadscore.mappedCount == 0);
		RPL_CHECK(g_fakePadscore.unmappedCount == 0);
		RPL_CHECK(g_fakePadscore.unmappedWithoutMapCount == 0);
		RPL_CHECK(g_fakePadscore.entryUnloadCount == 0);
		RPL_CHECK(g_fakeChained.unmappedCount == 0);

		RPLLoader_UnloadAll();
		RPL_CHECK(g_fakeChained.unmappedCount == 1);
		RPL_CHECK(g_fakeCoreinit.unmappedCount == 1);

		// Contrast: mapped + entrypoint-called padscore dropped to refcount==0 via UpdateDependencies()
		// MUST still receive rpl_entry(Unloaded), RPLUnmapped(), and untrack its chained dependency.
		g_fakeCoreinit.Reset();
		g_fakeChained.Reset();
		g_fakePadscore.Reset();

		RPLLoader_InitState();
		RPLLoader_LoadCoreinit();
		RPLLoader_AddDependency("padscore");
		RPLLoader_UpdateDependencies();
		RPLLoader_CallEntrypoints();
		RPL_CHECK(g_fakePadscore.mappedCount == 1);
		RPL_CHECK(g_fakeChained.mappedCount == 1);

		const uint32 mappedPadscoreHandle = RPLLoader_GetHandleByModuleName("padscore");
		RPL_CHECK(mappedPadscoreHandle != RPL_INVALID_HANDLE);
		RPLLoader_RemoveDependency(mappedPadscoreHandle);
		RPLLoader_UpdateDependencies();

		RPL_CHECK(g_fakePadscore.entryUnloadCount == 1);
		RPL_CHECK(g_fakePadscore.unmappedCount == 1);
		RPL_CHECK(g_fakePadscore.unmappedWithoutMapCount == 0);
		RPL_CHECK(g_fakeChained.entryUnloadCount == 1);
		RPL_CHECK(g_fakeChained.unmappedCount == 1);

		RPLLoader_UnloadAll();
		RPL_CHECK(g_fakeCoreinit.unmappedCount == 1);
	}

	// Case 7 (Defense-in-depth in coreinit::OSCancelAlarm):
	// Calling OSCancelAlarm(nullptr) must safely return false instead of null-derefing alarm->alarmQueue (+0x50).
	{
		RPL_CHECK(coreinit::OSCancelAlarm(nullptr) == false);
	}

	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuRplUnloadEarlyShutdownTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuRplUnloadEarlyShutdownTest PASSED\n");
	return 0;
}
