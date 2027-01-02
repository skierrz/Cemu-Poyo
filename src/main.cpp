#include "WindowSystem.h"
#include "util/crypto/aes128.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/libs/gx2/GX2.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCachePolicy.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/GameProfile/GameProfile.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "config/CemuConfig.h"
#include "config/NetworkSettings.h"
#include "config/LaunchSettings.h"
#include "input/InputManager.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/TitleList/TitleList.h"
#include "Cafe/TitleList/SaveList.h"
#include "Cafe/TitleList/WuaCliConverter.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#endif

#include "Common/ExceptionHandler/ExceptionHandler.h"
#include "Common/cpu_features.h"

#include "util/helpers/helpers.h"
#include "config/ActiveSettings.h"

#include "Cafe/IOSU/legacy/iosu_crypto.h"
#include "Cafe/OS/libs/vpad/vpad.h"

#include "audio/IAudioAPI.h"
#include "audio/IAudioInputAPI.h"
#if BOOST_OS_WINDOWS
#include <WinSock2.h>
#include <objbase.h>
#pragma comment(lib,"Dbghelp.lib")
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WindowsPowerThrottling.h"
#endif
#endif

#ifdef HAS_SDL
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#endif

#if BOOST_OS_LINUX
#define _putenv(__s) putenv((char*)(__s))
#include <sys/sysinfo.h>
#elif BOOST_OS_MACOS || BOOST_OS_BSD
#define _putenv(__s) putenv((char*)(__s))
#include <sys/types.h>
#include <sys/sysctl.h>
#if BOOST_OS_MACOS
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#endif

#if BOOST_OS_WINDOWS
extern "C"
{
	__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
	__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
}
#endif

std::atomic_bool g_isGPUInitFinished = false;

std::wstring executablePath;

// some implementations of _putenv dont copy the string and instead only store a pointer
// thus we use a helper to keep a permanent copy
std::vector<std::string*> sPutEnvMap;

void _putenvSafe(const char* c)
{
    auto s = new std::string(c);
    sPutEnvMap.emplace_back(s);
    _putenv(s->c_str());
}

void reconfigureGLDrivers()
{
#ifdef ENABLE_OPENGL
	// reconfigure GL drivers to store
	const fs::path nvCacheDir = ActiveSettings::GetCachePath("shaderCache/driver/nvidia/");

	std::error_code err;
	fs::create_directories(nvCacheDir, err);

	std::string nvCacheDirEnvOption("__GL_SHADER_DISK_CACHE_PATH=");
	nvCacheDirEnvOption.append(_pathToUtf8(nvCacheDir));

#if BOOST_OS_WINDOWS
	std::wstring tmpW = boost::nowide::widen(nvCacheDirEnvOption);
	_wputenv(tmpW.c_str());
#else
    _putenvSafe(nvCacheDirEnvOption.c_str());
#endif
	// Keep NVIDIA driver cleanup enabled and raise default disk cache budget to 2 GiB
	// only when unset so full-roster multi-mod caches never thrash on a 512 MiB ceiling.
	if (const char* curSize = std::getenv("__GL_SHADER_DISK_CACHE_SIZE"); !curSize || !curSize[0])
		_putenvSafe("__GL_SHADER_DISK_CACHE_SIZE=2147483648");
#endif
}

#if BOOST_OS_WINDOWS && defined(ENABLE_VULKAN)
static bool s_amdVkDiskCacheIsolationChecked = false;
static bool s_amdVkDiskCacheIsolationLogged = false;
static VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult s_amdVkDiskCacheIsolationResult =
    VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::SetFailed;

// Isolate %LOCALAPPDATA%\AMD\VkCache\*.parc before vulkan-1.dll / amdvlk64.dll loads so
// cross-mode shader pipeline switches cannot poison amdvlk64.dll's internal disk archive.
// Uses Win32 SetEnvironmentVariableA so amdvlk64.dll's statically-linked UCRT getenv()
// snapshot at DLL_PROCESS_ATTACH sees "0", while preserving any explicit user override.
static void EnsureAmdVulkanDiskCacheIsolatedAtStartup()
{
    if (s_amdVkDiskCacheIsolationChecked)
        return;
    s_amdVkDiskCacheIsolationChecked = true;
    s_amdVkDiskCacheIsolationResult =
        VulkanPipelineCachePolicy::ApplyAmdInternalPipelineDiskCacheIsolation(
            [](const char* name, std::string& outValue) -> bool {
                char buf[128]{};
                SetLastError(ERROR_SUCCESS);
                const DWORD len = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
                if (len == 0)
                {
                    if (GetLastError() == ERROR_ENVVAR_NOT_FOUND)
                        return false;
                    outValue.clear();
                    return true;
                }
                if (len >= sizeof(buf))
                {
                    std::string full(len, '\0');
                    const DWORD actual = GetEnvironmentVariableA(name, full.data(), len);
                    full.resize(actual);
                    outValue = std::move(full);
                    return true;
                }
                outValue.assign(buf, len);
                return true;
            },
            [](const char* name, const char* value) -> bool {
                return SetEnvironmentVariableA(name, value) != 0;
            });
}
#endif

void reconfigureVkDrivers()
{
#ifdef ENABLE_VULKAN
#if BOOST_OS_WINDOWS
    EnsureAmdVulkanDiskCacheIsolatedAtStartup();
    if (!s_amdVkDiskCacheIsolationLogged &&
        s_amdVkDiskCacheIsolationResult == VulkanPipelineCachePolicy::AmdDiskCacheIsolationResult::AppliedDefaultDisabled)
    {
        s_amdVkDiskCacheIsolationLogged = true;
        cemuLog_log(LogType::Force,
            "[Vulkan] Set AMD_VK_ENABLE_INTERNAL_PIPELINECACHING_TO_DISK=0 to isolate AMD driver disk pipeline cache");
    }
#endif
    _putenvSafe("DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=1");
    _putenvSafe("DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1");
#endif
}

void WindowsInitCwd()
{
	#if BOOST_OS_WINDOWS
	executablePath.resize(4096);
	int i = GetModuleFileNameW(NULL, executablePath.data(), executablePath.size());
	if(i >= 0)
		executablePath.resize(i);
	else
		executablePath.clear();
	SetCurrentDirectoryW(fs::path(executablePath).parent_path().c_str());
	// set high priority and explicitly clear Windows 11 EcoQoS / Efficiency Mode
	SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
#if defined(ENABLE_4GLORY_PLUGIN)
	ForGloryOnline::DisableWindowsEcoQos();
#endif
	#endif
}

void CemuCommonInit()
{
	reconfigureGLDrivers();
	reconfigureVkDrivers();
	// crypto init
	AES128_init();
	// init PPC timer
	// call this as early as possible because it measures frequency of RDTSC using an asynchronous thread over 3 seconds
	PPCTimer_init();

	WindowsInitCwd();
#if defined(ENABLE_4GLORY_PLUGIN)
	const std::terminate_handler preInitTerminate = std::get_terminate();
#endif
	ExceptionHandler_Init();
#if defined(ENABLE_4GLORY_PLUGIN)
	// Preserve TerminateDiagnostics::Detail::OnTerminate installed at process entry so
	// ExceptionHandler_Init()'s std::set_terminate(cemu_terminateHandler) never clobbers it.
	if (preInitTerminate)
		std::set_terminate(preInitTerminate);
#endif
#if BOOST_OS_WINDOWS
	// init sockets
	WSADATA wsaData;
	WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif
	// read config
	GetConfigHandle().Load();
	GetConfig().ApplyRuntimeOnlineLanguagePin(LaunchSettings::ShouldPinOnlineConsoleLanguage());
	if (NetworkConfig::XMLExists())
		n_config.Load();
	// parallelize expensive init code
	std::future<int> futureInitAudioAPI = std::async(std::launch::async, []{ IAudioAPI::InitializeStatic(); IAudioInputAPI::InitializeStatic(); return 0; });
	std::future<int> futureInitGraphicPacks = std::async(std::launch::async, []{ GraphicPack2::LoadAll(); return 0; });
	cemuLog_log(LogType::Force, "[Startup] InputManager");
	InputManager::instance().load();
	futureInitAudioAPI.wait();
	cemuLog_log(LogType::Force, "[Startup] AudioAPI");
	futureInitGraphicPacks.wait();
	cemuLog_log(LogType::Force, "[Startup] GraphicPacks");
	// init Cafe system
	CafeSystem::Initialize();
	// init title list
	cemuLog_log(LogType::Force, "[Startup] TitleList");
	CafeTitleList::Initialize(ActiveSettings::GetUserDataPath("title_list_cache.xml"));
	for (auto& it : GetConfig().game_paths)
		CafeTitleList::AddScanPath(_utf8ToPath(it));
	fs::path mlcPath = ActiveSettings::GetMlcPath();
	if (!mlcPath.empty())
		CafeTitleList::SetMLCPath(mlcPath);
	CafeTitleList::Refresh();
	// init save list
	CafeSaveList::Initialize();
	if (!mlcPath.empty())
	{
		CafeSaveList::SetMLCPath(mlcPath);
		CafeSaveList::Refresh();
	}
}

void mainEmulatorLLE();
void ppcAsmTest();
void gx2CopySurfaceTest();
void ExpressionParser_test();
void FSTVolumeTest();
void CRCTest();

void UnitTests()
{
	ExpressionParser_test();
	gx2CopySurfaceTest();
	ppcAsmTest();
	FSTVolumeTest();
	CRCTest();
}

bool isConsoleConnected = false;
void requireConsole()
{
    #if BOOST_OS_WINDOWS
    if (isConsoleConnected)
        return;

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD dwFileType = GetFileType(hOut);

    if (dwFileType == FILE_TYPE_UNKNOWN || dwFileType == FILE_TYPE_CHAR)
    {
        if (AttachConsole(ATTACH_PARENT_PROCESS) != FALSE)
        {
            freopen("CONOUT$", "w", stdout);
            freopen("CONOUT$", "w", stderr);
            freopen("CONIN$", "r", stdin);
            isConsoleConnected = true;
        }
    }
    else
    {
        isConsoleConnected = true; 
    }
    #endif
}

void HandlePostUpdate()
{
	auto exeBackupPath = ActiveSettings::GetExecutablePath();
	exeBackupPath.replace_extension( _utf8ToPath(_pathToUtf8(exeBackupPath.extension()).append(".backup")));
	std::error_code ec;
	if (!fs::exists(exeBackupPath, ec))
		return;
	// try to delete update residue, but give up quickly as to not cause a permanent hang
	// it may succeed on next turn
	for (sint32 i=0; i<3; i++)
	{
		if (fs::remove(exeBackupPath, ec))
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(1000));
	}
}

void ToolShaderCacheMerger();

#if BOOST_OS_WINDOWS

// entrypoint for release builds
int wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nShowCmd)
{
#if defined(ENABLE_VULKAN)
	EnsureAmdVulkanDiskCacheIsolatedAtStartup();
#endif
#if defined(ENABLE_4GLORY_PLUGIN)
	ForGloryOnline::TerminateDiagnostics::InstallHandlers();
	ForGloryOnline::DisableWindowsEcoQos();
#endif
	if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE)))
		cemuLog_log(LogType::Force, "CoInitializeEx() failed");
#ifdef HAS_SDL
	SDL_SetMainReady();
#endif
	auto parse_rc = LaunchSettings::HandleCommandline(lpCmdLine);
	if (parse_rc.has_value())
		return *parse_rc;
	if (LaunchSettings::ConvertWuaEnabled())
		WuaCliConverter::ExitHeadlessProcess(WuaCliConverter::RunFromLaunchSettings());
	// BrawlOnline::Start() is invoked in CemuApp::OnInit() AFTER DeterminePaths() so
	// WorkerThreadMain/PollUserJson never races ActiveSettings::s_user_data_path setup.
	RollbackHarness::Start();
	WindowSystem::Create();
	Rollback::ShutdownAll();
	return 0;
}

// entrypoint for debug builds with console
int main(int argc, char* argv[])
{
#if defined(ENABLE_VULKAN)
	EnsureAmdVulkanDiskCacheIsolatedAtStartup();
#endif
#if defined(ENABLE_4GLORY_PLUGIN)
	ForGloryOnline::TerminateDiagnostics::InstallHandlers();
	ForGloryOnline::DisableWindowsEcoQos();
#endif
	if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE)))
		cemuLog_log(LogType::Force, "CoInitializeEx() failed");
#ifdef HAS_SDL
	SDL_SetMainReady();
#endif
	auto parse_rc = LaunchSettings::HandleCommandline(argc, argv);
	if (parse_rc.has_value())
		return *parse_rc;
	if (LaunchSettings::ConvertWuaEnabled())
		WuaCliConverter::ExitHeadlessProcess(WuaCliConverter::RunFromLaunchSettings());
	RollbackHarness::Start();
	WindowSystem::Create();
	Rollback::ShutdownAll();
	return 0;
}

#else

#if BOOST_OS_MACOS
namespace
{
	// Prevent headless CLI runs (e.g. --convert-wua) from bouncing a Dock icon on macOS.
	void HideFromDock() noexcept
	{
		Class nsAppClass = objc_getClass("NSApplication");
		if (!nsAppClass)
			return;
		using SharedAppFn = id (*)(id, SEL);
		id app = reinterpret_cast<SharedAppFn>(objc_msgSend)(
			reinterpret_cast<id>(nsAppClass), sel_registerName("sharedApplication"));
		if (!app)
			return;
		// NSApplicationActivationPolicyProhibited = 2
		using SetPolicyFn = bool (*)(id, SEL, long);
		(void)reinterpret_cast<SetPolicyFn>(objc_msgSend)(
			app, sel_registerName("setActivationPolicy:"), 2L);
	}
} // namespace
#endif

int BreathOfTheWildChildProcessMain();
int main(int argc, char *argv[])
{
#if defined(ENABLE_4GLORY_PLUGIN)
	ForGloryOnline::TerminateDiagnostics::InstallHandlers();
#endif
#if BOOST_OS_LINUX && defined(ENABLE_VULKAN)
	if (getenv("CEMU_DETECT_RADV") != nullptr)
		return BreathOfTheWildChildProcessMain();
#endif

#if BOOST_OS_LINUX || BOOST_OS_BSD
    XInitThreads();
#endif
	auto parse_rc = LaunchSettings::HandleCommandline(argc, argv);
  if (parse_rc.has_value())
		return *parse_rc;
	if (LaunchSettings::ConvertWuaEnabled())
	{
#if BOOST_OS_MACOS
		HideFromDock();
#endif
		WuaCliConverter::ExitHeadlessProcess(WuaCliConverter::RunFromLaunchSettings());
	}
	RollbackHarness::Start();
	WindowSystem::Create();
	Rollback::ShutdownAll();
	return 0;
}
#endif

extern "C" DLLEXPORT uint64 gameMeta_getTitleId()
{
	return CafeSystem::GetForegroundTitleId();
}
