// Regression test for live mapped controller polling during rollback matches
// when guest VPADRead/KPADRead are suppressed and Input Settings is closed (#175).

#include "Cafe/OS/libs/nsyshid/MappedControllerToGc.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "WindowSystem.h"
#include "input/api/Controller.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

// Minimal host stubs required by Controller.cpp / VPADController.cpp in this headless test binary.
namespace WindowSystem
{
	void CaptureInput(const ControllerState&, const ControllerState&) {}
	void GetWindowPhysSize(int& w, int& h) { w = 1280; h = 720; }
	void GetPadWindowPhysSize(int& w, int& h) { w = 854; h = 480; }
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

#include "input/InputManager.h"
// Minimal InputManager stubs referenced by VPADController::VPADRead (never called in this test).
InputManager::InputManager() = default;
InputManager::~InputManager() = default;
glm::ivec2 InputManager::get_mouse_position(bool) const { return {0, 0}; }
std::optional<glm::ivec2> InputManager::get_left_down_mouse_info(bool*) { return std::nullopt; }
std::optional<glm::ivec2> InputManager::get_right_down_mouse_info(bool*) { return std::nullopt; }

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(x) Check((x), #x, __LINE__)

	struct RawSnapshot
	{
		std::vector<uint32> pressedButtons;
		glm::vec2 axis{};
		glm::vec2 rotation{};
		glm::vec2 trigger{};
	};

	// Concrete hardware controller stub simulating live host button/stick changes
	// (Keyboard, SDL/DualSense, XInput, Wiimote) with a poll counter.
	class LiveMockController final : public ControllerBase
	{
	public:
		LiveMockController(InputAPI::Type api, std::string_view uuid, std::string_view name, bool analog)
			: ControllerBase(uuid, name), m_api(api), m_analog(analog)
		{
			Settings s{};
			s.axis.deadzone = 0.05f;
			s.axis.range = 1.0f;
			s.rotation.deadzone = 0.05f;
			s.rotation.range = 1.0f;
			s.trigger.deadzone = 0.05f;
			s.trigger.range = 1.0f;
			set_settings(s);
		}

		std::string_view api_name() const override { return "Mock"; }
		InputAPI::Type api() const override { return m_api; }
		bool is_connected() override { return true; }
		bool has_axis() const override { return m_analog; }

		void set_live_state(RawSnapshot st)
		{
			std::scoped_lock lk(m_mock_mutex);
			m_live = std::move(st);
		}

		uint32_t raw_poll_count() const noexcept
		{
			return m_raw_polls.load(std::memory_order_acquire);
		}

		ControllerState raw_state() override
		{
			m_raw_polls.fetch_add(1u, std::memory_order_acq_rel);
			RawSnapshot snap{};
			{
				std::scoped_lock lk(m_mock_mutex);
				snap = m_live;
			}
			ControllerState out{};
			for (uint32 b : snap.pressedButtons)
				out.buttons.SetButtonState(b, true);
			out.axis = snap.axis;
			out.rotation = snap.rotation;
			out.trigger = snap.trigger;
			return out;
		}

	private:
		InputAPI::Type m_api;
		bool m_analog;
		mutable std::mutex m_mock_mutex;
		RawSnapshot m_live{};
		std::atomic<uint32_t> m_raw_polls{0u};
	};

	// Verify rollback input suppression preconditions match in-match GC crossplay state.
	void TestRollbackSuppressionPreconditions()
	{
		CHECK(Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));
		CHECK(Rollback::ShouldPreferMappedOverPhysicalGc(
			/*allowMappedFallback=*/true,
			/*isNetOrGameplayRollback=*/true,
			Rollback::kLocalPadSourceVpad));
		CHECK(Rollback::ShouldPreferMappedOverPhysicalGc(
			/*allowMappedFallback=*/true,
			/*isNetOrGameplayRollback=*/true,
			Rollback::kLocalPadSourceKpad));
	}

	// 1. Keyboard mapped onto Wii U GamePad (VPAD) - Input Settings CLOSED, VPADRead NEVER called.
	void TestKeyboardOnVpadLivePolling()
	{
		auto kb = std::make_shared<LiveMockController>(InputAPI::Keyboard, "keyboard", "Keyboard", false);
		VPADController vpad(0);
		vpad.add_controller(kb);
		vpad.set_mapping(VPADController::kButtonId_A, kb, 10);
		vpad.set_mapping(VPADController::kButtonId_B, kb, 11);
		vpad.set_mapping(VPADController::kButtonId_R, kb, 12);
		vpad.set_mapping(VPADController::kButtonId_StickL_Right, kb, 20);
		vpad.set_mapping(VPADController::kButtonId_StickL_Up, kb, 21);

		// Frame 0: neutral
		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			vpad, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & (GameCube::BTN_A | GameCube::BTN_B | GameCube::BTN_R)) == 0u);
		CHECK(pad.stickX == 128u && pad.stickY == 128u);

		// Frame 1: user presses A + R + Right + Up on Keyboard (Input Settings CLOSED!)
		RawSnapshot live{};
		live.pressedButtons = {10u, 12u, 20u, 21u};
		kb->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			vpad, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_A) != 0u);
		CHECK((pad.buttons & GameCube::BTN_R) != 0u);
		CHECK(pad.triggerR == Rollback::ToDigitalMappedTriggerByte(true));
		CHECK(pad.stickX > 150u);
		CHECK(pad.stickY > 150u);

		// Frame 2: user releases everything -> must return to neutral immediately
		kb->set_live_state(RawSnapshot{});
		CHECK(nsyshid::SampleMappedEmulatedController(
			vpad, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & (GameCube::BTN_A | GameCube::BTN_R)) == 0u);
		CHECK(pad.triggerR == 0u);
		CHECK(pad.stickX == 128u && pad.stickY == 128u);
	}

	// 2. SDL/DualSense/XInput analog controller mapped onto Wii U Pro Controller (KPAD suppressed!).
	void TestProControllerAnalogLivePolling()
	{
		auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "dualsense-0", "DualSense", true);
		ProController pro(0);
		pro.add_controller(dev);
		pro.set_mapping(ProController::kButtonId_A, dev, kButton1);
		pro.set_mapping(ProController::kButtonId_X, dev, kButton3);
		pro.set_mapping(ProController::kButtonId_ZL, dev, kTriggerXP);
		pro.set_mapping(ProController::kButtonId_ZR, dev, kTriggerYP);
		pro.set_mapping(ProController::kButtonId_StickL_Left, dev, kAxisXN);
		pro.set_mapping(ProController::kButtonId_StickL_Right, dev, kAxisXP);
		pro.set_mapping(ProController::kButtonId_StickL_Up, dev, kAxisYN);
		pro.set_mapping(ProController::kButtonId_StickL_Down, dev, kAxisYP);
		pro.set_mapping(ProController::kButtonId_StickR_Left, dev, kRotationXN);
		pro.set_mapping(ProController::kButtonId_StickR_Right, dev, kRotationXP);
		pro.set_mapping(ProController::kButtonId_StickR_Up, dev, kRotationYN);
		pro.set_mapping(ProController::kButtonId_StickR_Down, dev, kRotationYP);

		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK(pad.buttons == 0u && pad.stickX == 128u && pad.cStickX == 128u);

		// Press A, X, full left stick left, right stick up, and ZL trigger
		RawSnapshot live{};
		live.pressedButtons = {static_cast<uint32>(kButton1), static_cast<uint32>(kButton3)};
		live.axis.x = -0.85f;
		live.axis.y = 0.0f;
		live.rotation.x = 0.0f;
		live.rotation.y = -0.90f; // kRotationYN maps to StickR_Up
		live.trigger.x = 0.90f;   // kTriggerXP maps to ZL -> GC Z (default routing)
		dev->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_A) != 0u);
		CHECK((pad.buttons & GameCube::BTN_X) != 0u);
		CHECK((pad.buttons & GameCube::BTN_Z) != 0u);
		CHECK(pad.stickX < 90u);
		CHECK(pad.cStickY > 160u);
	}

	// 3. Classic Controller & Wii U GamePad analog live polling (XInput-style).
	void TestClassicAndVpadAnalogLivePolling()
	{
		auto xdev = std::make_shared<LiveMockController>(InputAPI::XInput, "xinput-0", "XInput Pad", true);
		ClassicController cl(0);
		cl.add_controller(xdev);
		cl.set_mapping(ClassicController::kButtonId_B, xdev, kButton12);
		cl.set_mapping(ClassicController::kButtonId_Y, xdev, kButton14);
		cl.set_mapping(ClassicController::kButtonId_StickL_Right, xdev, kAxisXP);
		cl.set_mapping(ClassicController::kButtonId_StickL_Left, xdev, kAxisXN);

		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			cl, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK(pad.buttons == 0u);

		RawSnapshot live{};
		live.pressedButtons = {static_cast<uint32>(kButton12), static_cast<uint32>(kButton14)};
		live.axis.x = 0.80f;
		xdev->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			cl, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_B) != 0u);
		CHECK((pad.buttons & GameCube::BTN_Y) != 0u);
		CHECK(pad.stickX > 160u);
	}

	// 4. Wii Remote (Sideways AND Nunchuk/Freestyle) live polling with Input Settings CLOSED.
	void TestWiimoteAndNunchukLivePolling()
	{
		// Sideways Wii Remote
		{
			auto dev = std::make_shared<LiveMockController>(InputAPI::Keyboard, "wii-side", "Wiimote", false);
			WiimoteController wii(0);
			wii.set_device_type(kWAPDevCore);
			wii.add_controller(dev);
			wii.set_mapping(WiimoteController::kButtonId_2, dev, 1);    // GC A
			wii.set_mapping(WiimoteController::kButtonId_Down, dev, 2); // Sideways Right

			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_A) == 0u && pad.stickX == 128u);

			RawSnapshot live{};
			live.pressedButtons = {1u, 2u};
			dev->set_live_state(live);

			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_A) != 0u);
			CHECK(pad.stickX > 170u);
		}

		// Wii Remote + Nunchuk (Freestyle)
		{
			auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "wii-nun", "Nunchuk", true);
			WiimoteController wii(0);
			wii.set_device_type(kWAPDevFreestyle);
			wii.add_controller(dev);
			wii.set_mapping(WiimoteController::kButtonId_A, dev, kButton0);
			wii.set_mapping(WiimoteController::kButtonId_Nunchuck_Z, dev, kButton1);
			wii.set_mapping(WiimoteController::kButtonId_Nunchuck_Right, dev, kAxisXP);

			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_Z) == 0u && pad.stickX == 128u);

			// A + Z chord -> Grab (BTN_Z), stick right
			RawSnapshot live{};
			live.pressedButtons = {static_cast<uint32>(kButton0), static_cast<uint32>(kButton1)};
			live.axis.x = 0.90f;
			dev->set_live_state(live);

			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_Z) != 0u);
			CHECK(pad.stickX > 170u);
		}
	}

	// 5. InputConfigWindowHasFocus guard: when Input Settings IS open, SampleMappedEmulatedController
	// must NOT call controllers_update_states() itself (InputPanel timer owns polling), while still
	// reading the latest cached state without racing.
	void TestInputConfigWindowFocusSkipsDoublePoll()
	{
		auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "focus-test", "FocusPad", true);
		ProController pro(0);
		pro.add_controller(dev);
		pro.set_mapping(ProController::kButtonId_A, dev, kButton0);

		// First sample with Input Settings CLOSED calibrates + polls.
		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		const uint32_t pollsAfterClosed = dev->raw_poll_count();
		CHECK(pollsAfterClosed >= 1u);

		// Now open Input Settings: SampleMappedEmulatedController must NOT increment raw_poll_count.
		RawSnapshot live{};
		live.pressedButtons = {static_cast<uint32>(kButton0)};
		dev->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/true, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK(dev->raw_poll_count() == pollsAfterClosed);

		// Simulate InputPanel 25ms timer calling update_state() -> now pad sees A.
		dev->update_state();
		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/true, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_A) != 0u);
	}

	// 6. Concurrent stress test: CPU rollback thread sampling while UI/HID thread calls update_state().
	void TestConcurrentUpdateAndSampleSafety()
	{
		auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "mt-pad", "MTPad", true);
		ProController pro(0);
		pro.add_controller(dev);
		pro.set_mapping(ProController::kButtonId_A, dev, kButton0);
		pro.set_mapping(ProController::kButtonId_StickL_Right, dev, kAxisXP);
		pro.set_mapping(ProController::kButtonId_StickL_Left, dev, kAxisXN);
		dev->calibrate();

		std::atomic<bool> stop{false};
		std::thread writer([&]() {
			for (int i = 0; i < 4000; ++i)
			{
				RawSnapshot st{};
				if ((i & 1) != 0)
				{
					st.pressedButtons = {static_cast<uint32>(kButton0)};
					st.axis.x = 0.85f;
				}
				else
				{
					st.axis.x = -0.85f;
				}
				dev->set_live_state(st);
				dev->update_state();
			}
			stop.store(true, std::memory_order_release);
		});

		uint32_t sawA = 0u;
		uint32_t sawRight = 0u;
		uint32_t sawLeft = 0u;
		while (!stop.load(std::memory_order_acquire))
		{
			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			if ((pad.buttons & GameCube::BTN_A) != 0u) ++sawA;
			if (pad.stickX > 150u) ++sawRight;
			if (pad.stickX < 100u) ++sawLeft;
		}
		writer.join();
		CHECK(sawA > 0u);
		CHECK(sawRight > 0u);
		CHECK(sawLeft > 0u);
	}
} // namespace

int main()
{
	TestRollbackSuppressionPreconditions();
	TestKeyboardOnVpadLivePolling();
	TestProControllerAnalogLivePolling();
	TestClassicAndVpadAnalogLivePolling();
	TestWiimoteAndNunchukLivePolling();
	TestInputConfigWindowFocusSkipsDoublePoll();
	TestConcurrentUpdateAndSampleSafety();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuMappedControllerSamplingTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuMappedControllerSamplingTest PASSED (all mapped controller live-polling suites)\n");
	return 0;
}
