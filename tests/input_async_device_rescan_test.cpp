// Regression tests proving InputManager::request_device_rescan() is lock-free,
// never blocks or calls ControllerBase::connect() on the caller thread,
// coalesces rapid hotplug storms, executes reconnects asynchronously on
// InputManager::update_thread(), and is wired into MainWindow::MSWWindowProc
// and SDLControllerProvider hotplug handlers.

#include "WindowSystem.h"
#include "Cafe/GameProfile/GameProfile.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "input/ControllerFactory.h"
#include "input/InputManager.h"
#include "input/InputPollPacer.h"
#include "input/api/Controller.h"
#include "input/emulated/EmulatedController.h"
#include "input/emulated/VPADController.h"
#include "util/EventService.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

// Minimal link stubs matching CemuInputControllerRemovalTest so this unit test
// executes the real InputManager::request_device_rescan() + update_thread() loop
// without booting wxWidgets or hardware controller providers.
namespace WindowSystem
{
	void CaptureInput(const ControllerState&, const ControllerState&) {}
	void GetWindowPhysSize(int& w, int& h) { w = 1280; h = 720; }
	void GetPadWindowPhysSize(int& w, int& h) { w = 854; h = 480; }
	WindowInfo& GetWindowInfo()
	{
		static WindowInfo s_info{};
		return s_info;
	}
}

namespace CafeSystem
{
	bool IsTitleRunning() { return false; }
}

void LatteRenderTarget_getScreenImageArea(sint32* x, sint32* y, sint32* w, sint32* h,
                                          sint32* ax, sint32* ay, bool)
{
	if (x) *x = 0;
	if (y) *y = 0;
	if (w) *w = 1280;
	if (h) *h = 720;
	if (ax) *ax = 1280;
	if (ay) *ay = 720;
}

std::string_view& ltrim(std::string_view& s, const std::string& chars)
{
	const auto pos = s.find_first_not_of(chars);
	s = (pos == std::string_view::npos) ? std::string_view{} : s.substr(pos);
	return s;
}

uint64 s_loggingFlagMask = 0;

bool cemuLog_log(LogType, std::string_view)
{
	return false;
}

void SetThreadName(const char*) {}

bool LaunchSettings::IsForGloryEnabled() { return false; }
std::unique_ptr<GameProfile> g_current_game_profile;

ControllerProviderPtr ControllerFactory::CreateControllerProvider(InputAPI::Type, const ControllerProviderSettings&)
{
	return {};
}

ControllerPtr ControllerFactory::CreateController(InputAPI::Type, std::string_view, std::string_view)
{
	return {};
}

EmulatedControllerPtr ControllerFactory::CreateEmulatedController(size_t player_index, EmulatedController::Type type)
{
	if (type == EmulatedController::Type::VPAD)
		return std::make_shared<VPADController>(player_index);
	return {};
}

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] input_async_device_rescan_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define AR_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadWholeFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return {};
		std::ostringstream oss;
		oss << ifs.rdbuf();
		return oss.str();
	}

	std::string ExtractFunctionBody(const std::string& src, const std::string& signatureNeedle)
	{
		const size_t sigPos = src.find(signatureNeedle);
		if (sigPos == std::string::npos)
			return {};
		const size_t openPos = src.find('{', sigPos);
		if (openPos == std::string::npos)
			return {};
		int depth = 0;
		for (size_t i = openPos; i < src.size(); ++i)
		{
			if (src[i] == '{')
				++depth;
			else if (src[i] == '}')
			{
				--depth;
				if (depth == 0)
					return src.substr(openPos, i - openPos + 1);
			}
		}
		return {};
	}

	// Simulates a flaky/sleeping Bluetooth Switch Pro controller whose connect()
	// stalls for 120 ms inside HIDAPI subcommands.
	class SlowBlockingMockController final : public ControllerBase
	{
	public:
		explicit SlowBlockingMockController(std::thread::id forbiddenCallerThread)
			: ControllerBase("mock-bt-switch-pro", "Mock Switch Pro BT")
			, m_forbiddenCallerThread(forbiddenCallerThread)
		{
		}

		std::string_view api_name() const override { return "SDLController"; }
		InputAPI::Type api() const override { return InputAPI::SDLController; }
		bool is_connected() override { return false; }

		bool connect() override
		{
			if (m_trackForbiddenThread.load(std::memory_order_acquire) &&
				std::this_thread::get_id() == m_forbiddenCallerThread)
				m_calledOnForbiddenThread.store(true, std::memory_order_release);
			m_inConnect.store(true, std::memory_order_release);
			{
				std::lock_guard lk(m_cvMutex);
				++m_connectStartedCount;
			}
			m_cv.notify_all();

			std::this_thread::sleep_for(std::chrono::milliseconds(120));

			m_inConnect.store(false, std::memory_order_release);
			{
				std::lock_guard lk(m_cvMutex);
				++m_connectCompletedCount;
			}
			m_cv.notify_all();
			return true;
		}

		ControllerState raw_state() override { return {}; }
		std::string get_button_name(uint64 button) const override { return "Btn" + std::to_string(button); }

		bool WaitForConnectStarted(int minCount, int timeoutMs)
		{
			std::unique_lock lk(m_cvMutex);
			return m_cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
				return m_connectStartedCount >= minCount;
			});
		}

		bool WaitForConnectCompleted(int minCount, int timeoutMs)
		{
			std::unique_lock lk(m_cvMutex);
			return m_cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
				return m_connectCompletedCount >= minCount;
			});
		}

		int ConnectCompletedCount() const
		{
			std::lock_guard lk(m_cvMutex);
			return m_connectCompletedCount;
		}

		void EnableForbiddenThreadCheck() noexcept
		{
			m_calledOnForbiddenThread.store(false, std::memory_order_release);
			m_trackForbiddenThread.store(true, std::memory_order_release);
		}

		bool WasCalledOnForbiddenThread() const noexcept
		{
			return m_calledOnForbiddenThread.load(std::memory_order_acquire);
		}

	private:
		std::thread::id m_forbiddenCallerThread;
		std::atomic<bool> m_trackForbiddenThread{ false };
		std::atomic<bool> m_calledOnForbiddenThread{ false };
		std::atomic<bool> m_inConnect{ false };
		mutable std::mutex m_cvMutex;
		std::condition_variable m_cv;
		int m_connectStartedCount = 0;
		int m_connectCompletedCount = 0;
	};

	void TestInputPollPacerImmediateWake()
	{
		InputPollPacer pacer(InputPollTimerMode::ForceStandardWaitable);
		std::atomic<bool> stop{ false };
		std::atomic<bool> wakeFlag{ false };
		std::atomic<bool> wokeEarly{ false };

		const auto t0 = std::chrono::steady_clock::now();
		std::thread waiter([&]() {
			const uint64_t targetUs = InputPollPacer::SteadyNowUs() + 5'000'000ull; // 5s
			const bool ok = pacer.WaitUntilSteadyUs(targetUs, &stop, &wakeFlag);
			wokeEarly.store(ok, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		wakeFlag.store(true, std::memory_order_release);
		pacer.Wake();
		waiter.join();

		const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count();
		AR_CHECK(wokeEarly.load(std::memory_order_acquire));
		AR_CHECK(elapsedMs < 500);
	}

	void TestAsyncDeviceRescanNeverBlocksCallerThread()
	{
		const auto callerTid = std::this_thread::get_id();
		auto mockCtrl = std::make_shared<SlowBlockingMockController>(callerTid);

		std::atomic<int> controllerChangedSignals{ 0 };
		auto conn = EventService::instance().connect<Events::ControllerChanged>([&]() {
			controllerChangedSignals.fetch_add(1, std::memory_order_relaxed);
		});

		auto& mgr = InputManager::instance();
		mgr.set_controller(0, EmulatedController::Type::VPAD, mockCtrl);

		// Wait past initial set_controller() setup, then arm forbidden-caller-thread guard
		// so any synchronous connect() triggered by request_device_rescan() fails immediately.
		mockCtrl->EnableForbiddenThreadCheck();
		const int baselineCompleted = mockCtrl->ConnectCompletedCount();

		// 1. Single request_device_rescan() MUST return immediately (< 15 ms) without
		//    calling connect() on the caller thread.
		const auto t0 = std::chrono::steady_clock::now();
		mgr.request_device_rescan();
		const auto callMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count();
		AR_CHECK(callMs < 15);
		AR_CHECK(!mockCtrl->WasCalledOnForbiddenThread());

		// 2. While InputManager::update_thread() is stalled inside the 120 ms connect(),
		//    fire a 100-event USB/BT hotplug storm from the caller thread. All 100 calls
		//    must return immediately (< 15 ms total) and coalesce cleanly.
		AR_CHECK(mockCtrl->WaitForConnectStarted(baselineCompleted + 1, 2000));
		const auto stormStart = std::chrono::steady_clock::now();
		for (int i = 0; i < 100; ++i)
			mgr.request_device_rescan();
		const auto stormMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - stormStart).count();
		AR_CHECK(stormMs < 15);
		AR_CHECK(!mockCtrl->WasCalledOnForbiddenThread());

		// 3. Verify the async rescans complete on InputManager::update_thread(), coalesce
		//    to <= 3 total connects (1 in-flight + 1 coalesced follow-up), and signal ControllerChanged.
		AR_CHECK(mockCtrl->WaitForConnectCompleted(baselineCompleted + 2, 3000));
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		const int deltaCompleted = mockCtrl->ConnectCompletedCount() - baselineCompleted;
		AR_CHECK(deltaCompleted >= 2 && deltaCompleted <= 3);
		AR_CHECK(!mockCtrl->WasCalledOnForbiddenThread());
		AR_CHECK(controllerChangedSignals.load(std::memory_order_relaxed) >= 2);

		conn.disconnect();
		mgr.delete_controller(0);
		mgr.Shutdown();
	}

	void TestHotplugSourceInvariants(const std::filesystem::path& repoRoot)
	{
		const std::string mainWinSrc = ReadWholeFile(repoRoot / "src/gui/wxgui/MainWindow.cpp");
		const std::string wndProcBody = ExtractFunctionBody(mainWinSrc, "WXLRESULT MainWindow::MSWWindowProc(");
		AR_CHECK(!wndProcBody.empty());
		AR_CHECK(wndProcBody.find("request_device_rescan()") != std::string::npos);
		AR_CHECK(wndProcBody.find("on_device_changed()") == std::string::npos);

		const std::string sdlSrc = ReadWholeFile(repoRoot / "src/input/api/SDL/SDLControllerProvider.cpp");
		const std::string sdlEventBody = ExtractFunctionBody(sdlSrc, "void SDLControllerProvider::HandleSDLEvent(");
		AR_CHECK(!sdlEventBody.empty());
		AR_CHECK(sdlEventBody.find("request_device_rescan()") != std::string::npos);
		AR_CHECK(sdlEventBody.find("on_device_changed()") == std::string::npos);
	}
}

int main()
{
	TestInputPollPacerImmediateWake();
	TestAsyncDeviceRescanNeverBlocksCallerThread();
	TestHotplugSourceInvariants(CEMU_REPO_ROOT_DIR);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuInputAsyncDeviceRescanTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuInputAsyncDeviceRescanTest: PASS\n");
	return 0;
}
