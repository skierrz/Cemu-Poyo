// Regression test for live mapped controller polling during rollback matches
// when guest VPADRead/KPADRead are suppressed and Input Settings is closed (#175).

#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/OS/libs/nsyshid/MappedControllerToGc.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "WindowSystem.h"
#include "input/api/Controller.h"
#include "input/api/DirectInput/DirectInputEnumPolicy.h"
#include "input/api/SDL/SDLButtonPolicy.h"
#include "input/api/SDL/SDLHintPolicy.h"
#include "input/api/Wiimote/WiimoteScanPolicy.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

// Minimal host stubs required by Controller.cpp / VPADController.cpp in this headless test binary.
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

#include "input/InputManager.h"
// Minimal InputManager stubs referenced by VPADController::VPADRead (never called in this test).
InputManager::InputManager() = default;
InputManager::~InputManager() = default;
glm::ivec2 InputManager::get_mouse_position(bool) const { return {0, 0}; }
std::optional<glm::ivec2> InputManager::get_left_down_mouse_info(bool* is_pad)
{
	if (is_pad)
		*is_pad = false;
	std::unique_lock lock(m_main_mouse.m_mutex);
	if (std::exchange(m_main_mouse.left_down_toggle, false))
		return m_main_mouse.position;
	if (m_main_mouse.left_down)
		return m_main_mouse.position;
	return std::nullopt;
}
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
		bool is_connected() override { return m_connected.load(std::memory_order_acquire); }
		bool has_axis() const override { return m_analog; }
		bool has_rumble() override { return true; }

		void set_connected(bool c) noexcept { m_connected.store(c, std::memory_order_release); }

		void start_rumble() override
		{
			m_rumble_active.store(true, std::memory_order_release);
			m_rumble_starts.fetch_add(1u, std::memory_order_acq_rel);
		}

		void stop_rumble() override
		{
			m_rumble_active.store(false, std::memory_order_release);
			m_rumble_stops.fetch_add(1u, std::memory_order_acq_rel);
		}

		bool rumble_active() const noexcept { return m_rumble_active.load(std::memory_order_acquire); }
		uint32_t rumble_start_count() const noexcept { return m_rumble_starts.load(std::memory_order_acquire); }
		uint32_t rumble_stop_count() const noexcept { return m_rumble_stops.load(std::memory_order_acquire); }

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
		std::atomic<bool> m_connected{true};
		std::atomic<bool> m_rumble_active{false};
		std::atomic<uint32_t> m_rumble_starts{0u};
		std::atomic<uint32_t> m_rumble_stops{0u};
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
		std::atomic<bool> readerStarted{false};
		std::atomic<uint32_t> readerSamples{0u};
		std::thread writer([&]() {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
			while (!readerStarted.load(std::memory_order_acquire) &&
			       std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::yield();
			}
			// Run at least 4000 updates AND keep flipping state until the reader has completed
			// >= 256 concurrent samples (bounded by a 2s safety deadline). Yielding every 16
			// iterations prevents non-fair futex barge starvation on Linux Release builds where
			// a tight uncontended mutex loop can complete all 4000 updates in <200 us before
			// the reader executes more than a single torn read.
			for (int i = 0;
			     (i < 4000 || readerSamples.load(std::memory_order_acquire) < 256u) &&
			     std::chrono::steady_clock::now() < deadline;
			     ++i)
			{
				RawSnapshot st{};
				if (((i >> 4) & 1) != 0)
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
				if ((i & 15) == 15)
					std::this_thread::yield();
			}
			stop.store(true, std::memory_order_release);
		});

		uint32_t sawA = 0u;
		uint32_t sawRight = 0u;
		uint32_t sawLeft = 0u;
		readerStarted.store(true, std::memory_order_release);
		while (!stop.load(std::memory_order_acquire))
		{
			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			readerSamples.fetch_add(1u, std::memory_order_release);
			if ((pad.buttons & GameCube::BTN_A) != 0u) ++sawA;
			if (pad.stickX > 150u) ++sawRight;
			if (pad.stickX < 100u) ++sawLeft;
		}
		writer.join();
		CHECK(readerSamples.load(std::memory_order_acquire) >= 256u);
		CHECK(sawA > 0u);
		CHECK(sawRight > 0u);
		CHECK(sawLeft > 0u);
	}

	// 7. Bug #201: VPAD -> GC HPAD shoulder projection (ZL/L never mirrored) & 4-bit packing
	void TestVpadShoulderRoutingNoZlLMirror()
	{
		// Default retail Smash 4 Pro/GamePad parity: L -> BTN_L, R -> BTN_R, ZL -> BTN_Z, ZR -> BTN_Z
		const Rollback::MappedShoulderRouting def{};
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0020u, def) == GameCube::BTN_L); // L
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0010u, def) == GameCube::BTN_R); // R
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0080u, def) == GameCube::BTN_Z); // ZL != L!
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0040u, def) == GameCube::BTN_Z); // ZR
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0004u, def) == GameCube::BTN_Z); // Minus

		// Reverse mapping round-trip keeps L, R, and ZR distinct (no R/ZR swap)
		CHECK(Rollback::MapGcButtonsToVpadDefault(GameCube::BTN_L) == 0x0020u);
		CHECK(Rollback::MapGcButtonsToVpadDefault(GameCube::BTN_R) == 0x0010u);
		CHECK(Rollback::MapGcButtonsToVpadDefault(GameCube::BTN_Z) == 0x0040u);

		// Custom 4-shoulder routing (including 4th distinct shoulder routed to a face/D-pad button)
		Rollback::MappedShoulderRouting fourWay{};
		fourWay.gcBitForL = GameCube::BTN_X;
		fourWay.gcBitForR = GameCube::BTN_R;
		fourWay.gcBitForZL = GameCube::BTN_L;
		fourWay.gcBitForZR = GameCube::BTN_Z;
		const uint16_t packed = Rollback::PackMappedShoulderRouting(fourWay);
		CHECK(Rollback::UnpackMappedShoulderRouting(packed) == fourWay);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0020u, fourWay) == GameCube::BTN_X);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0080u, fourWay) == GameCube::BTN_L);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0010u, fourWay) == GameCube::BTN_R);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0040u, fourWay) == GameCube::BTN_Z);
	}

	// 8. Ranked Bo3 / Rematch / Room NameTag settle window preserves custom controls across CSS init resets
	void TestCssNameTagSettleWindowPreservesControls()
	{
		using namespace ForGloryOnline::Hygiene;
		std::array<uint8_t, 60> customKc{};
		customKc[0x00u] = 0x02u; // L = Jump
		customKc[0x0Bu] = 0x00u; // Tap Jump OFF
		std::array<uint8_t, 60> altKc{};
		altKc[0x00u] = 0x04u; // L = Grab

		auto lookup = [&](uint8_t prefIdx, const std::string& expName,
		                  uint8_t& outIdx, std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
			if (prefIdx == 3u || expName == "TOPE")
			{
				outIdx = 3u;
				outKc = customKc;
				outName = "TOPE";
				return true;
			}
			if (prefIdx == 7u)
			{
				outIdx = 7u;
				outKc = altKc;
				outName = "ALT";
				return true;
			}
			return false;
		};

		RememberedNameTagState rem{};
		rem.idx = 3u;
		rem.hasKeyConfig = true;
		rem.keyConfig = customKc;
		rem.nameTag = "TOPE";
		rem.restoredThisCssVisit = false;

		// Frame 2: restored into guest RAM, but restoredThisCssVisit stays false until settleFrame (22).
		// ShouldCommitCssNameTagSync MUST return true on pre-settle restores so g_cssMsbtRefreshPending
		// and shared state update immediately on frame 2 without waiting for frame 22.
		uint8_t liveIdx = kNoNameTagIdx;
		const bool restoredF2 = SyncCssNameTagFrame(liveIdx, 2u, rem, false, lookup, kCssNameTagSettleFrame);
		CHECK(restoredF2);
		CHECK(liveIdx == 3u);
		CHECK(!rem.restoredThisCssVisit);
		CHECK(rem.hasKeyConfig && rem.keyConfig == customKc);
		CHECK(ShouldCommitCssNameTagSync(true, false, rem.restoredThisCssVisit, restoredF2, liveIdx, rem.idx));
		CHECK(!ShouldCommitCssNameTagSync(false, false, rem.restoredThisCssVisit, restoredF2, liveIdx, rem.idx));
		CHECK(!ShouldCommitCssNameTagSync(true, true, rem.restoredThisCssVisit, restoredF2, liveIdx, rem.idx));

		// Frame 6 (pre-settle): player deliberately switches to another valid tag (< 120, slot 7 "ALT").
		// SyncCssNameTagFrame adopts slot 7 without flipping restoredThisCssVisit, and
		// ShouldCommitCssNameTagSync MUST commit immediately so a subsequent tryJoinAllPads 120 reset
		// on frame 10 restores the newly chosen slot 7 ("ALT") instead of reverting to old slot 3 ("TOPE").
		{
			RememberedNameTagState remPreSwitch = rem;
			uint8_t switchIdx = 7u;
			const bool rSwitch = SyncCssNameTagFrame(switchIdx, 6u, remPreSwitch, false, lookup, kCssNameTagSettleFrame);
			CHECK(!rSwitch);
			CHECK(!remPreSwitch.restoredThisCssVisit);
			CHECK(remPreSwitch.idx == 7u && remPreSwitch.keyConfig == altKc && remPreSwitch.nameTag == "ALT");
			CHECK(ShouldCommitCssNameTagSync(true, false, remPreSwitch.restoredThisCssVisit, rSwitch, switchIdx, remPreSwitch.idx));
			// Pre-settle unbacked "No Name" (120) with no restore MUST NOT commit (blocks premature clear).
			CHECK(!ShouldCommitCssNameTagSync(true, false, false, false, kNoNameTagIdx, kNoNameTagIdx));
			// Subsequent pre-settle tryJoinAllPads reset to 120 restores newly adopted slot 7!
			uint8_t resetIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(resetIdx, 10u, remPreSwitch, false, lookup, kCssNameTagSettleFrame));
			CHECK(resetIdx == 7u && remPreSwitch.nameTag == "ALT");
		}

		// Frames 5, 10, 21: retail CSS tryJoinAllPads resets appState+0xB58+1 -> 120; MUST re-restore, NOT wipe!
		for (uint32_t f : { 5u, 10u, 21u })
		{
			liveIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(liveIdx, f, rem, false, lookup, kCssNameTagSettleFrame));
			CHECK(liveIdx == 3u);
			CHECK(!rem.restoredThisCssVisit);
			CHECK(rem.idx == 3u && rem.hasKeyConfig && rem.nameTag == "TOPE");
		}

		// Frame 22: CSS settles -> final restore sets restoredThisCssVisit = true.
		liveIdx = kNoNameTagIdx;
		CHECK(SyncCssNameTagFrame(liveIdx, kCssNameTagSettleFrame, rem, false, lookup, kCssNameTagSettleFrame));
		CHECK(liveIdx == 3u);
		CHECK(rem.restoredThisCssVisit);

		// Frame 23: explicit user pick of another valid tag (< 120) updates immediately.
		liveIdx = 7u;
		CHECK(!SyncCssNameTagFrame(liveIdx, 23u, rem, false, lookup, kCssNameTagSettleFrame));
		CHECK(rem.idx == 7u && rem.hasKeyConfig && rem.keyConfig == altKc && rem.nameTag == "ALT");

		// Frame 24: explicit user selection of "No Name" (120) post-settle cleanly clears remembered state.
		liveIdx = kNoNameTagIdx;
		CHECK(!SyncCssNameTagFrame(liveIdx, 24u, rem, false, lookup, kCssNameTagSettleFrame));
		CHECK(rem.idx == kNoNameTagIdx && !rem.hasKeyConfig && rem.nameTag.empty());
	}

	// 9. Custom Mii rematch preservation (BRAWLER1232 -> BRAWLER1232, never default BRAWLER1111)
	void TestCustomMiiRematchEntry92Restoration()
	{
		using namespace ForGloryOnline::Hygiene;
		// Synthetic SaveData buffer covering Mii table [0x26FC20 .. 0x26FC20 + 99 * 0x298]
		constexpr size_t kTableOff = 0x26FC20u;
		constexpr size_t kStride = 0x298u;
		std::vector<uint8_t> sys(kTableOff + 16u * kStride, 0u);

		auto seedMii = [&](uint32_t slot, uint16_t cls, uint16_t hat, uint16_t outfit, uint8_t favCol,
		                   std::array<uint16_t, 4> sp, const char* asciiName) {
			uint8_t* e = sys.data() + kTableOff + static_cast<size_t>(slot) * kStride;
			e[0x0B0u] = 0x01u; // active flag
			// FFLStoreData +0x18 (u16 LE): bits 10..13 = favColor
			const uint16_t info = static_cast<uint16_t>((favCol & 0x0Fu) << 10u);
			e[0x18u] = static_cast<uint8_t>(info & 0xFFu);
			e[0x19u] = static_cast<uint8_t>((info >> 8u) & 0xFFu);
			e[0x082u] = static_cast<uint8_t>((cls >> 8u) & 0xFFu);
			e[0x083u] = static_cast<uint8_t>(cls & 0xFFu);
			e[0x084u] = static_cast<uint8_t>((hat >> 8u) & 0xFFu);
			e[0x085u] = static_cast<uint8_t>(hat & 0xFFu);
			e[0x086u] = static_cast<uint8_t>((outfit >> 8u) & 0xFFu);
			e[0x087u] = static_cast<uint8_t>(outfit & 0xFFu);
			for (size_t i = 0u; i < 4u; ++i)
			{
				e[0x092u + i * 2u] = static_cast<uint8_t>((sp[i] >> 8u) & 0xFFu);
				e[0x093u + i * 2u] = static_cast<uint8_t>(sp[i] & 0xFFu);
			}
			for (size_t i = 0u; i < 10u && asciiName[i] != '\0'; ++i)
			{
				e[0x06Cu + i * 2u] = 0u;
				e[0x06Du + i * 2u] = static_cast<uint8_t>(asciiName[i]);
			}
		};

		// Slot 0 = default Brawler 1111; Slot 7 = custom BRAWLER1232 (specials 0,1,2,1); Slot 12 = Swordfighter
		seedMii(0u, 0u, 0u, 0u, 0u, { 0u, 0u, 0u, 0u }, "BRAWLER");
		seedMii(7u, 0u, 42u, 17u, 5u, { 0u, 1u, 2u, 1u }, "BRAWL1232");
		seedMii(12u, 1u, 9u, 22u, 3u, { 2u, 0u, 1u, 2u }, "SWORD3123");

		auto classCheck = [&](uint32_t s, uint8_t cls) noexcept {
			return IsSystemDataMiiEntryMatchingClass(sys.data(), sys.size(), s, cls);
		};

		// Post-match CSS return: remembered custom slot 7 MUST beat stale default slot 0 in LocalCssBlock!
		CHECK(ResolvePostMatchCssMiiSaveSlot(1u, /*rem=*/7u, /*live=*/0u, classCheck) == 7u);
		// Cross-class mismatch (remembered Brawler slot 7 when fighter is Swordfighter=2): picks live Swordfighter slot 12!
		CHECK(ResolvePostMatchCssMiiSaveSlot(2u, /*rem=*/7u, /*live=*/12u, classCheck) == 12u);
		// Non-Mii fighter returns kInvalidMiiSaveSlot.
		CHECK(ResolvePostMatchCssMiiSaveSlot(4u, 7u, 0u, classCheck) == kInvalidMiiSaveSlot);

		// Extract and apply all retail 0x0290A66C fields into entry92 (PrepareSlotEntry92 / LocalCssBlock+0x18).
		CssMiiSelectionFields fields{};
		CHECK(ExtractCssMiiSelectionFieldsFromSystemData(sys.data(), sys.size(), 1u, /*cssSlot=*/1u, 7u, fields));
		uint8_t entry92[92]{};
		ApplyCssMiiSelectionFieldsToEntry92(entry92, fields);
		CHECK(entry92[0x0Cu] == 0u && entry92[0x0Du] == 1u && entry92[0x0Eu] == 2u && entry92[0x0Fu] == 1u); // 1232!
		CHECK(((static_cast<uint16_t>(entry92[0x1Au]) << 8u) | entry92[0x1Bu]) == 17u); // outfit_id
		CHECK(((static_cast<uint16_t>(entry92[0x1Cu]) << 8u) | entry92[0x1Du]) == 42u); // hat_id
		CHECK(entry92[0x1Eu] == 5u); // fav_color
		CHECK(entry92[0x21u] == 'B' && entry92[0x2Bu] == '1' && entry92[0x2Du] == '2' && entry92[0x2Fu] == '3' && entry92[0x31u] == '2');
		CHECK(entry92[0x3Fu] == 1u); // playerSlotId = 1
		CHECK(entry92[0x43u] == 7u); // miiSaveSlot = 7

		// Observed CSS poll guard: transient 0xFFFFFFFF / default 0 before settle (or START auto-drop cssF=0) preserves slot 7.
		CHECK(ResolveObservedCssRememberedMiiSlot(1u, kInvalidMiiSaveSlot, 1u, 7u, 0u) == 7u);
		CHECK(ResolveObservedCssRememberedMiiSlot(1u, 0u, 1u, 7u, 5u) == 7u);
		// Deliberate post-settle switch to default Mii (slot 0) or non-Mii updates cleanly.
		CHECK(ResolveObservedCssRememberedMiiSlot(1u, 0u, 1u, 7u, kCssNameTagSettleFrame) == 0u);
		CHECK(ResolveObservedCssRememberedMiiSlot(4u, kInvalidMiiSaveSlot, 1u, 7u, 5u) == kInvalidMiiSaveSlot);
	}

	// 10. Offline 8P & Online 5-8P Physical GameCube Adapter #2 policy
	void TestOfflineAndOnlineEightPortAdapter2Policy()
	{
		// Offline local 8P Smash: Adapter #2 activates whenever emulationEnabled && physicalAdapter1Connected!
		CHECK(Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, true, true, false));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, true, false, false));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, false, true, false));

		// Online CSS / Stage Strike / Online Modals / Practice waiting room (!rollbackTopologyActive,
		// blockSecondaryAdapter == true): physical Adapter #2 MUST be blocked so ports 4..7 never leak!
		CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, true, true, true));

		// Online 2P-4P rollback: physical Adapter #2 MUST stay disabled (zero leak into 2P-4P matches!).
		CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0x0Fu, 0x0Fu, true, true, false));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0x0Fu, 0x0Fu, true, true, true));

		// Online 5P-8P rollback: Adapter #2 activates strictly from rollback GC slots 4..7 even if
		// blockSecondaryAdapter is set!
		CHECK(Rollback::EvaluateHpadAdapter1Active(true, 0x3Fu, 0x3Fu, true, false, true));
		CHECK(Rollback::EvaluateHpadAdapter1Active(true, 0xFFu, 0xFFu, true, true, true));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0xFFu, 0x0Fu, true, true, false)); // slots 4..7 non-GC

		// Pre-Frame-0 rollback GC port isolation for Adapter 0 (0..3) and Adapter 1 (4..7)
		std::array<GameCube::PadStatus, GameCube::kNumPorts> a0{};
		std::array<GameCube::PadStatus, GameCube::kNumPorts> a1{};
		// Offline local Smash: returns false (live physical adapters 0 & 1 both sample freely!)
		CHECK(!Rollback::FillPreFrameZeroRollbackAdapterGcPorts(0u, false, false, false, 0u, 0u, a0, false));
		CHECK(!Rollback::FillPreFrameZeroRollbackAdapterGcPorts(1u, false, false, false, 0u, 0u, a1, false));

		// Online 6P match (slots 0..5 GC = 0x3F): Adapter 0 ports 0..3 neutral, Adapter 1 ports 0..1 neutral, 2..3 disconnected!
		CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(0u, false, true, true, 0x3Fu, 0x3Fu, a0, true));
		CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(1u, false, true, true, 0x3Fu, 0x3Fu, a1, true));
		CHECK(a0[0].IsConnected() && a0[1].IsConnected() && a0[2].IsConnected() && a0[3].IsConnected());
		CHECK(a1[0].IsConnected() && a1[1].IsConnected() && !a1[2].IsConnected() && !a1[3].IsConnected());
	}
	// 11. RC 1B: Mapped analog stick online parity (vx = 0.78..0.81 must dash in Vanilla >= 42 & 4xM >= 43)
	//     while RectangleProfile != Off preserves kSmash4EffectiveStickMax = 51 / kSmash4EffectiveSubstickMax = 41.
	void TestMappedAnalogStickOnlineParity()
	{
		using namespace wiiunet::smash4;
		auto readClampedMain = [](const GameCube::PadStatus& pad, int8_t& sx, int8_t& sy) {
			retail_clamp_stick_circle(pad.stickX, pad.stickY, kStickDeadzone, kStickMax, sx, sy);
		};
		auto readClampedSub = [](const GameCube::PadStatus& pad, int8_t& cx, int8_t& cy) {
			retail_clamp_stick_circle(pad.cStickX, pad.cStickY, kSubstickDeadzone, kSubstickMax, cx, cy);
		};

		// Analog sticks (RectangleProfile::Off) at vx = 0.78..0.81 dash offline & in Training Room;
		// online MUST reach hpad_s8 >= 42 (Vanilla dash >= 0.80) AND >= 43 (4xM dash >= 0.83).
		for (float vx : { 0.78f, 0.79f, 0.80f, 0.81f })
		{
			GameCube::PadStatus pad{};
			nsyshid::FinalizeMappedGcPad(pad, 0u, vx, 0.0f, 0.0f, 0.0f, false, 0u, RectangleProfile::Off);
			int8_t sx = 0, sy = 0;
			readClampedMain(pad, sx, sy);
			CHECK(sx >= kMainDashSmash);     // >= 42 (Vanilla dash)
			CHECK(sx >= kMainDashSmash4xM);  // >= 43 (4xM dash)
			CHECK(sy == 0);

			// Negative direction symmetry
			GameCube::PadStatus negPad{};
			nsyshid::FinalizeMappedGcPad(negPad, 0u, -vx, 0.0f, 0.0f, 0.0f, false, 0u, RectangleProfile::Off);
			int8_t nsx = 0, nsy = 0;
			readClampedMain(negPad, nsx, nsy);
			CHECK(nsx == -sx && nsy == 0);
		}

		// Full pure cardinal still snaps to retail kStickMax (56) for full CSS cursor speed;
		// full square-gate diagonal (1.0, 1.0) stays circularly clamped within retail radius 56.
		{
			GameCube::PadStatus card{}, diag{};
			nsyshid::FinalizeMappedGcPad(card, 0u, 1.0f, 0.0f, 0.0f, -1.0f, false, 0u, RectangleProfile::Off);
			int8_t sx = 0, sy = 0, cx = 0, cy = 0;
			readClampedMain(card, sx, sy);
			readClampedSub(card, cx, cy);
			CHECK(sx == kStickMax && sy == 0);
			CHECK(cx == 0 && cy == -kSubstickMax);

			nsyshid::FinalizeMappedGcPad(diag, 0u, 1.0f, 1.0f, 1.0f, 1.0f, false, 0u, RectangleProfile::Off);
			readClampedMain(diag, sx, sy);
			readClampedSub(diag, cx, cy);
			CHECK(sx == sy && sx > 0);
			CHECK(static_cast<int>(sx) * sx + static_cast<int>(sy) * sy <= (kStickMax + 1) * (kStickMax + 1));
			CHECK(cx == cy && cx > 0);
			CHECK(static_cast<int>(cx) * cx + static_cast<int>(cy) * cy <= (kSubstickMax + 1) * (kSubstickMax + 1));
		}

		// C-stick parity: rx = 0.48f triggers C-stick offline (trunc(0.48*127)/118 = 0.5085 >= 0.50);
		// online analog scaling (43) must reach hpad_c_s8 >= kCStickLine (21).
		{
			GameCube::PadStatus cpad{};
			nsyshid::FinalizeMappedGcPad(cpad, 0u, 0.0f, 0.0f, 0.48f, 0.0f, false, 0u, RectangleProfile::Off);
			int8_t cx = 0, cy = 0;
			readClampedSub(cpad, cx, cy);
			CHECK(cx >= kCStickLine && cy == 0);
		}

		// Digital rectangle profiles MUST preserve kSmash4EffectiveStickMax (51) / kSmash4EffectiveSubstickMax (41)
		// so Mod X / Mod Y coordinates never overshoot.
		for (RectangleProfile prof : { RectangleProfile::ProjectPlus, RectangleProfile::Ultimate })
		{
			GameCube::PadStatus rpad{};
			nsyshid::FinalizeMappedGcPad(rpad, 0u, 0.70f, 0.0f, 0.48f, 0.0f, false, 0u, prof);
			int8_t sx = 0, sy = 0, cx = 0, cy = 0;
			readClampedMain(rpad, sx, sy);
			readClampedSub(rpad, cx, cy);
			CHECK(sx == 36 && sy == 0); // lround(0.70 * 51) == 36
			CHECK(cx == 20 && cy == 0); // lround(0.48 * 41) == 20
		}

		// End-to-end ProController live sampling at effective axis.x = 0.80f:
		// RectangleProfile::Off -> >= 43 (dashes in Vanilla & 4xM); ProjectPlus -> 41 (preserves 51).
		{
			auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "xbox-analog-0", "Xbox Pad", true);
			ControllerBase::Settings s = dev->get_settings();
			s.axis.deadzone = 0.0f;
			s.axis.range = 1.0f;
			dev->set_settings(s);

			ProController pro(0);
			pro.add_controller(dev);
			pro.set_mapping(ProController::kButtonId_StickL_Left, dev, kAxisXN);
			pro.set_mapping(ProController::kButtonId_StickL_Right, dev, kAxisXP);
			pro.set_mapping(ProController::kButtonId_StickL_Up, dev, kAxisYN);
			pro.set_mapping(ProController::kButtonId_StickL_Down, dev, kAxisYP);

			// Calibrate rest origin at neutral (0, 0) before deflecting the stick.
			GameCube::PadStatus padNeutral{}, padOff{}, padRect{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				pro, false, Rollback::MappedShoulderRouting{}, false, 0u, padNeutral, nullptr, RectangleProfile::Off));

			RawSnapshot live{};
			live.axis.x = 0.80f;
			dev->set_live_state(live);
			CHECK(nsyshid::SampleMappedEmulatedController(
				pro, false, Rollback::MappedShoulderRouting{}, false, 0u, padOff, nullptr, RectangleProfile::Off));
			CHECK(nsyshid::SampleMappedEmulatedController(
				pro, false, Rollback::MappedShoulderRouting{}, false, 0u, padRect, nullptr, RectangleProfile::ProjectPlus));
			int8_t sxOff = 0, syOff = 0, sxRect = 0, syRect = 0;
			readClampedMain(padOff, sxOff, syOff);
			readClampedMain(padRect, sxRect, syRect);
			CHECK(sxOff >= kMainDashSmash4xM && syOff == 0);
			CHECK(sxRect == 41 && syRect == 0);
		}
	}

	// 12. RC 1A: WUP-028 per-port physical stick range calibration (1.0f byte-exact, 1.30f lifts worn
	//     delta=54 past hpad_s8 >= 42/43 without deadzone drift or overflow, strict circular disk clamp).
	void TestWup028PhysicalStickRangeCalibration()
	{
		using namespace wiiunet::smash4;
		auto readClampedMain = [](const GameCube::PadStatus& pad, int8_t& sx, int8_t& sy) {
			retail_clamp_stick_circle(pad.stickX, pad.stickY, kStickDeadzone, kStickMax, sx, sy);
		};
		auto readClampedSub = [](const GameCube::PadStatus& pad, int8_t& cx, int8_t& cy) {
			retail_clamp_stick_circle(pad.cStickX, pad.cStickY, kSubstickDeadzone, kSubstickMax, cx, cy);
		};

		// (a) Byte-exact parity at 1.00f across all 256 raw stick values and off-center origins.
		for (uint8_t orgVal : { uint8_t{122u}, uint8_t{128u}, uint8_t{134u} })
		{
			GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
			orig.stickX = orgVal;
			orig.stickY = static_cast<uint8_t>(256u - orgVal);
			orig.cStickX = orgVal;
			orig.cStickY = 128u;
			for (int v = 0; v <= 255; ++v)
			{
				GameCube::PadStatus baseline = GameCube::PadStatus::Neutral();
				baseline.stickX = static_cast<uint8_t>(v);
				baseline.stickY = static_cast<uint8_t>(255 - v);
				baseline.cStickX = static_cast<uint8_t>(v);
				baseline.cStickY = static_cast<uint8_t>(v);
				baseline.triggerL = 20u;
				baseline.triggerR = 90u;
				GameCube::PadStatus scaled1 = baseline;

				nsyshid::RecenterRawGcPad(baseline, orig);
				nsyshid::NormalizePhysicalGcPadCore(
					scaled1, orig, RectangleProfile::Off, false, false, 0u, false, 1.0f, 1.0f);
				CHECK(scaled1 == baseline);
				CHECK(scaled1.preProcessed);
			}
		}

		// (b) Worn OEM GCC stick (delta = 54 -> hpad_s8 = 39 < 42 at 1.0f) lifted by 1.30f past >= 42 & >= 43.
		{
			GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
			orig.stickX = 132u; // non-128 natural connect origin
			GameCube::PadStatus wornAt1 = GameCube::PadStatus::Neutral();
			wornAt1.stickX = static_cast<uint8_t>(132u + 54u); // delta = +54
			GameCube::PadStatus wornAt130 = wornAt1;
			GameCube::PadStatus wornNeg130 = GameCube::PadStatus::Neutral();
			wornNeg130.stickX = static_cast<uint8_t>(132u - 54u); // delta = -54

			nsyshid::NormalizePhysicalGcPadCore(
				wornAt1, orig, RectangleProfile::Off, false, false, 0u, false, 1.0f, 1.0f);
			nsyshid::NormalizePhysicalGcPadCore(
				wornAt130, orig, RectangleProfile::Off, false, false, 0u, false, 1.30f, 1.0f);
			nsyshid::NormalizePhysicalGcPadCore(
				wornNeg130, orig, RectangleProfile::Off, false, false, 0u, false, 1.30f, 1.0f);

			int8_t sx1 = 0, sy1 = 0, sx130 = 0, sy130 = 0, nsx130 = 0, nsy130 = 0;
			readClampedMain(wornAt1, sx1, sy1);
			readClampedMain(wornAt130, sx130, sy130);
			readClampedMain(wornNeg130, nsx130, nsy130);
			CHECK(sx1 == 39 && sy1 == 0);
			CHECK(sx130 >= kMainDashSmash && sx130 >= kMainDashSmash4xM && sx130 <= kStickMax && sy130 == 0);
			CHECK(nsx130 == -sx130 && nsy130 == 0);
		}

		// (c) Worn C-stick (delta = 34 -> hpad_c_s8 = 19 < 21 at 1.0f) lifted by 1.30f past kCStickLine (21).
		{
			const GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
			GameCube::PadStatus c1 = GameCube::PadStatus::Neutral();
			c1.cStickX = static_cast<uint8_t>(128u + 34u);
			GameCube::PadStatus c130 = c1;
			nsyshid::NormalizePhysicalGcPadCore(c1, orig, RectangleProfile::Off, false, false, 0u, false, 1.0f, 1.0f);
			nsyshid::NormalizePhysicalGcPadCore(c130, orig, RectangleProfile::Off, false, false, 0u, false, 1.0f, 1.30f);
			int8_t cx1 = 0, cy1 = 0, cx130 = 0, cy130 = 0;
			readClampedSub(c1, cx1, cy1);
			readClampedSub(c130, cx130, cy130);
			CHECK(cx1 == 19 && cy1 == 0);
			CHECK(cx130 >= kCStickLine && cx130 <= kSubstickMax && cy130 == 0);
		}

		// (d) Deadzone invariance: rest wobble inside retail deadzone (|delta| <= 15) stays 0 even at 2.00f.
		{
			const GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
			for (int d = -kStickDeadzone; d <= kStickDeadzone; ++d)
			{
				GameCube::PadStatus p = GameCube::PadStatus::Neutral();
				p.stickX = static_cast<uint8_t>(128 + d);
				p.stickY = static_cast<uint8_t>(128 - d);
				nsyshid::NormalizePhysicalGcPadCore(p, orig, RectangleProfile::Off, false, false, 0u, false, 2.00f, 2.00f);
				int8_t sx = 0, sy = 0;
				readClampedMain(p, sx, sy);
				CHECK(sx == 0 && sy == 0);
			}
		}

		// (e) Property sweep: strict circular disk membership, exact lossless round-trip, 45-deg & odd symmetry.
		static constexpr int kDeltas[] = { -128, -100, -80, -54, -30, -15, -14, 0, 14, 15, 30, 54, 80, 100, 127 };
		static constexpr float kScales[] = { 0.50f, 0.75f, 1.00f, 1.15f, 1.30f, 1.65f, 2.00f };
		const GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
		for (float sc : kScales)
		{
			for (int dx : kDeltas)
			{
				for (int dy : kDeltas)
				{
					GameCube::PadStatus p = GameCube::PadStatus::Neutral();
					p.stickX = static_cast<uint8_t>(std::clamp(128 + dx, 0, 255));
					p.stickY = static_cast<uint8_t>(std::clamp(128 + dy, 0, 255));
					p.cStickX = p.stickX;
					p.cStickY = p.stickY;
					nsyshid::NormalizePhysicalGcPadCore(p, orig, RectangleProfile::Off, false, false, 0u, false, sc, sc);

					int8_t sx = 0, sy = 0, cx = 0, cy = 0;
					readClampedMain(p, sx, sy);
					readClampedSub(p, cx, cy);
					CHECK(sx >= -kStickMax && sx <= kStickMax && sy >= -kStickMax && sy <= kStickMax);
					CHECK(cx >= -kSubstickMax && cx <= kSubstickMax && cy >= -kSubstickMax && cy <= kSubstickMax);
					if (std::fabs(sc - 1.0f) >= 1e-4f)
					{
						// Scaled path strictly guarantees retail disk membership (cx^2 + cy^2 <= R^2)
						// and exact lossless round-trip through nn_hpad::ClampStickCircle.
						CHECK(static_cast<int>(sx) * sx + static_cast<int>(sy) * sy <= kStickMax * kStickMax);
						CHECK(static_cast<int>(cx) * cx + static_cast<int>(cy) * cy <= kSubstickMax * kSubstickMax);
						CHECK(p.stickX == unclamp_retail_stick_axis(sx, kStickDeadzone));
						CHECK(p.stickY == unclamp_retail_stick_axis(sy, kStickDeadzone));
						CHECK(p.cStickX == unclamp_retail_stick_axis(cx, kSubstickDeadzone));
						CHECK(p.cStickY == unclamp_retail_stick_axis(cy, kSubstickDeadzone));
					}
					else
					{
						// 1.0f passthrough leaves raw bytes untouched; retail integer sqrt truncation
						// bounds radius to <= R + 1.
						CHECK(static_cast<int>(sx) * sx + static_cast<int>(sy) * sy <= (kStickMax + 1) * (kStickMax + 1));
						CHECK(static_cast<int>(cx) * cx + static_cast<int>(cy) * cy <= (kSubstickMax + 1) * (kSubstickMax + 1));
					}

					if (dx == dy && dx != -128)
					{
						CHECK(sx == sy);
						CHECK(cx == cy);
					}
					if (dx != -128 && dy != -128)
					{
						GameCube::PadStatus neg = GameCube::PadStatus::Neutral();
						neg.stickX = static_cast<uint8_t>(std::clamp(128 - dx, 0, 255));
						neg.stickY = static_cast<uint8_t>(std::clamp(128 - dy, 0, 255));
						nsyshid::NormalizePhysicalGcPadCore(neg, orig, RectangleProfile::Off, false, false, 0u, false, sc, sc);
						int8_t nsx = 0, nsy = 0;
						readClampedMain(neg, nsx, nsy);
						CHECK(nsx == -sx && nsy == -sy);
					}
				}
			}
		}

		// (f) RectangleProfile != Off ignores analog range scale (preserves exact B0XX coordinates).
		{
			GameCube::PadStatus r1 = GameCube::PadStatus::Neutral();
			r1.stickX = 198u;
			r1.stickY = 159u;
			GameCube::PadStatus r130 = r1;
			nsyshid::NormalizePhysicalGcPadCore(r1, orig, RectangleProfile::ProjectPlus, false, false, 0u, false, 1.0f, 1.0f);
			nsyshid::NormalizePhysicalGcPadCore(r130, orig, RectangleProfile::ProjectPlus, false, false, 0u, false, 1.30f, 1.30f);
			CHECK(r1 == r130);
		}

		// (g) Disconnected pad is untouched.
		{
			GameCube::PadStatus disc{};
			disc.stickX = 200u;
			nsyshid::NormalizePhysicalGcPadCore(disc, orig, RectangleProfile::Off, false, false, 0u, false, 1.30f, 1.30f);
			CHECK(!disc.IsConnected() && disc.stickX == 200u);
		}
	}

	// 13. RC 1A: InputManager <api>GameCube</api> <axis><range> bridge to native WUP-028 per-port scale.
	void TestInputManagerGcRangeBridge()
	{
		// UUID parser edge cases
		CHECK(nsyshid::MatchesGcAdapterPortUuid("0_0", 0u, 0u));
		CHECK(nsyshid::MatchesGcAdapterPortUuid("1_3", 1u, 3u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("0_1", 0u, 0u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("", 0u, 0u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("0_", 0u, 0u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("_0", 0u, 0u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("0_0_0", 0u, 0u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("0_a", 0u, 0u));
		CHECK(!nsyshid::MatchesGcAdapterPortUuid("dualsense-0", 0u, 0u));

		// Scalar range bridging math
		CHECK(std::fabs(nsyshid::BridgeConfiguredGcRangeToPhysicalScale(1.20f, 1.20f) - 1.00f) < 1e-4f);
		CHECK(std::fabs(nsyshid::BridgeConfiguredGcRangeToPhysicalScale(1.25f, 1.25f) - 1.00f) < 1e-4f);
		CHECK(std::fabs(nsyshid::BridgeConfiguredGcRangeToPhysicalScale(1.56f, 1.20f) - 1.30f) < 1e-4f);
		CHECK(std::fabs(nsyshid::BridgeConfiguredGcRangeToPhysicalScale(1.35f, 1.20f) - 1.125f) < 1e-4f);
		CHECK(std::fabs(nsyshid::BridgeConfiguredGcRangeToPhysicalScale(3.00f, 1.20f) - 2.00f) < 1e-4f);
		CHECK(std::fabs(nsyshid::BridgeConfiguredGcRangeToPhysicalScale(0.30f, 1.20f) - 0.50f) < 1e-4f);

		// End-to-end EmulatedController slot resolution MUST NEVER silently bridge Cemu
		// controller*.xml <api>GameCube</api> <range> into physical WUP-028 sticks!
		// Previously <range>1.0</range> silently shrank WUP-028 by 1.0/1.20 = 0.833x (-16.7%),
		// and <range>1.56</range> overshot OEM/PhobGCC calibration. Native WUP-028 must stay 1.000x.
		std::array<EmulatedControllerPtr, 8> slots{};
		auto vpad0 = std::make_shared<VPADController>(0);
		auto pro1 = std::make_shared<ProController>(1);
		slots[0] = vpad0;
		slots[1] = pro1;

		auto gcShrink = std::make_shared<LiveMockController>(InputAPI::GameCube, "0_0", "Controller 1", true);
		ControllerBase::Settings sShrink{};
		sShrink.axis.range = 1.00f;
		sShrink.rotation.range = 1.00f;
		gcShrink->set_settings(sShrink);
		vpad0->add_controller(gcShrink);

		auto gcOvershoot = std::make_shared<LiveMockController>(InputAPI::GameCube, "0_0", "Controller 1", true);
		ControllerBase::Settings sOvershoot{};
		sOvershoot.axis.range = 1.56f;
		sOvershoot.rotation.range = 1.50f;
		gcOvershoot->set_settings(sOvershoot);
		pro1->add_controller(gcOvershoot);

		float mainScale = 0.0f, cScale = 0.0f;
		CHECK(!nsyshid::ResolveConfiguredGcPortStickRangeScales(slots, 0u, 0u, mainScale, cScale));
		CHECK(std::fabs(mainScale - 1.00f) < 1e-4f && std::fabs(cScale - 1.00f) < 1e-4f);
		CHECK(!nsyshid::ResolveConfiguredGcPortStickRangeScales(slots, 0u, 1u, mainScale, cScale));
		CHECK(std::fabs(mainScale - 1.00f) < 1e-4f && std::fabs(cScale - 1.00f) < 1e-4f);
		CHECK(!nsyshid::ResolveConfiguredGcPortStickRangeScales(slots, 1u, 0u, mainScale, cScale));
		CHECK(std::fabs(mainScale - 1.00f) < 1e-4f && std::fabs(cScale - 1.00f) < 1e-4f);

		// Native WUP-028 passthrough at resolved 1.000x stays bit-exact (zero silent shrinkage).
		{
			GameCube::PadStatus p = GameCube::PadStatus::Neutral();
			p.stickX = static_cast<uint8_t>(128u + 72u);
			p.stickY = static_cast<uint8_t>(128u - 55u);
			nsyshid::NormalizePhysicalGcPadCore(
				p, GameCube::PadStatus::Neutral(), wiiunet::smash4::RectangleProfile::Off,
				false, false, 0u, false, mainScale, cScale);
			CHECK(p.stickX == static_cast<uint8_t>(128u + 72u));
			CHECK(p.stickY == static_cast<uint8_t>(128u - 55u));
		}

		// Explicit 4Glory-owned calibration via ApplyPhysicalStickRangeScaleToAxes still works cleanly!
		{
			GameCube::PadStatus p = GameCube::PadStatus::Neutral();
			p.stickX = static_cast<uint8_t>(128u + 54u);
			nsyshid::NormalizePhysicalGcPadCore(
				p, GameCube::PadStatus::Neutral(), wiiunet::smash4::RectangleProfile::Off,
				false, false, 0u, false, 1.125f, 1.00f);
			int8_t sx = 0, sy = 0;
			wiiunet::smash4::retail_clamp_stick_circle(
				p.stickX, p.stickY, wiiunet::smash4::kStickDeadzone, wiiunet::smash4::kStickMax, sx, sy);
			CHECK(sx >= wiiunet::smash4::kMainDashSmash4xM && sy == 0);
		}
	}

	// 14. Hostile float / NaN / Inf / subnormal sanitization across mapped & WUP-028 stick paths.
	void TestHostileFloatStickSanitization()
	{
		using namespace wiiunet::smash4;
		const float kHostile[] = {
			std::numeric_limits<float>::quiet_NaN(),
			-std::numeric_limits<float>::quiet_NaN(),
			std::numeric_limits<float>::infinity(),
			-std::numeric_limits<float>::infinity(),
			std::numeric_limits<float>::max(),
			-std::numeric_limits<float>::max(),
			1e30f,
			-1e30f,
			std::numeric_limits<float>::denorm_min(),
			-std::numeric_limits<float>::denorm_min(),
			0.0f,
			-0.0f,
			-5.0f,
		};

		for (float hv : kHostile)
		{
			// SanitizePhysicalStickRangeScale & BridgeConfiguredGcRangeToPhysicalScale
			const float sc = nsyshid::SanitizePhysicalStickRangeScale(hv);
			CHECK(std::isfinite(sc) && sc >= nsyshid::kMinPhysicalStickRangeScale && sc <= nsyshid::kMaxPhysicalStickRangeScale);
			if (!std::isfinite(hv) || hv <= 0.0f)
				CHECK(sc == nsyshid::kDefaultPhysicalStickRangeScale);

			const float br = nsyshid::BridgeConfiguredGcRangeToPhysicalScale(hv, nsyshid::kCemuDefaultGcAxisRange);
			CHECK(std::isfinite(br) && br >= nsyshid::kMinPhysicalStickRangeScale && br <= nsyshid::kMaxPhysicalStickRangeScale);
			const float brBadDef = nsyshid::BridgeConfiguredGcRangeToPhysicalScale(1.50f, hv);
			CHECK(std::isfinite(brBadDef) && brBadDef >= nsyshid::kMinPhysicalStickRangeScale && brBadDef <= nsyshid::kMaxPhysicalStickRangeScale);

			// FinalizeMappedGcPad with hostile floats across both Off and ProjectPlus profiles
			for (RectangleProfile prof : { RectangleProfile::Off, RectangleProfile::ProjectPlus })
			{
				GameCube::PadStatus pad{};
				nsyshid::FinalizeMappedGcPad(pad, 0u, hv, -hv, hv, hv, false, 0u, prof);
				int8_t sx = 0, sy = 0, cx = 0, cy = 0;
				retail_clamp_stick_circle(pad.stickX, pad.stickY, kStickDeadzone, kStickMax, sx, sy);
				retail_clamp_stick_circle(pad.cStickX, pad.cStickY, kSubstickDeadzone, kSubstickMax, cx, cy);
				CHECK(sx >= -kStickMax && sx <= kStickMax && sy >= -kStickMax && sy <= kStickMax);
				CHECK(cx >= -kSubstickMax && cx <= kSubstickMax && cy >= -kSubstickMax && cy <= kSubstickMax);
				if (!std::isfinite(hv))
					CHECK(pad.stickX == 128u && pad.stickY == 128u && pad.cStickX == 128u && pad.cStickY == 128u);
			}

			// NormalizePhysicalGcPadCore with hostile scales
			GameCube::PadStatus p = GameCube::PadStatus::Neutral();
			p.stickX = 255u;
			p.stickY = 0u;
			p.cStickX = 255u;
			p.cStickY = 0u;
			nsyshid::NormalizePhysicalGcPadCore(
				p, GameCube::PadStatus::Neutral(), RectangleProfile::Off, false, false, 0u, false, hv, hv);
			int8_t sx = 0, sy = 0, cx = 0, cy = 0;
			retail_clamp_stick_circle(p.stickX, p.stickY, kStickDeadzone, kStickMax, sx, sy);
			retail_clamp_stick_circle(p.cStickX, p.cStickY, kSubstickDeadzone, kSubstickMax, cx, cy);
			CHECK(static_cast<int>(sx) * sx + static_cast<int>(sy) * sy <= kStickMax * kStickMax);
			CHECK(static_cast<int>(cx) * cx + static_cast<int>(cy) * cy <= kSubstickMax * kSubstickMax);
		}
	}
	// 15. Wave 2 (#277): Empty-mapping placeholder slot (e.g. controller0.xml with devices attached
	//     but <mappings /> empty) must never shadow a live mapped controller in controller1.xml.
	void TestEmptyMappingControllerFallback()
	{
		// (a) ResolveMappedHostControllerSlot symmetry across Kpad & Vpad
		{
			std::array<bool, 8> present{};
			std::array<bool, 8> hasMapped{};
			std::array<uint8_t, 8> kind{};
			present[0] = true; hasMapped[0] = false; kind[0] = Rollback::kMappedCtrlKindPro;
			present[1] = true; hasMapped[1] = true;  kind[1] = Rollback::kMappedCtrlKindVpad;
			CHECK(Rollback::ResolveMappedHostControllerSlot(
				present, hasMapped, kind, 0u, true, Rollback::kLocalPadSourceKpad) == 1);
		}

		// (b) Exact #277 setup: controller0.xml = VPAD with 3 connected DirectInput devices & 0 mappings;
		//     controller1.xml = Pro Controller with connected XInput device & real mappings.
		{
			auto dinput0 = std::make_shared<LiveMockController>(InputAPI::DirectInput, "18460079-0", "Mayflash PC 1", true);
			auto dinput1 = std::make_shared<LiveMockController>(InputAPI::DirectInput, "18460079-1", "Mayflash PC 2", true);
			auto dinput2 = std::make_shared<LiveMockController>(InputAPI::DirectInput, "18460079-2", "Mayflash PC 3", true);
			auto vpadEmpty = std::make_shared<VPADController>(0);
			vpadEmpty->add_controller(dinput0);
			vpadEmpty->add_controller(dinput1);
			vpadEmpty->add_controller(dinput2);

			auto xinput1 = std::make_shared<LiveMockController>(InputAPI::XInput, "xinput-1", "XInput Controller 1", true);
			auto proMapped = std::make_shared<ProController>(1);
			proMapped->add_controller(xinput1);
			proMapped->set_mapping(ProController::kButtonId_A, xinput1, kButton0);
			proMapped->set_mapping(ProController::kButtonId_StickL_Right, xinput1, kAxisXP);

			CHECK(!nsyshid::HasAnyConfiguredMapping(*vpadEmpty));
			CHECK(nsyshid::HasAnyConfiguredMapping(*proMapped));

			std::array<EmulatedControllerPtr, 8> slots{};
			slots[0] = vpadEmpty;
			slots[1] = proMapped;

			// Must fall through empty controller0.xml -> mapped controller1.xml across Vpad, Kpad, AND GameCube!
			for (uint8_t src : { Rollback::kLocalPadSourceVpad, Rollback::kLocalPadSourceKpad, Rollback::kLocalPadSourceGameCube })
			{
				const auto chosen = nsyshid::SelectMappedHostControllerFromSlots(
					slots, nullptr, 0u, /*preferGlobal=*/true, src);
				CHECK(chosen == proMapped);
			}

			// Even if activeKpadCtrl points to an unmapped WPAD placeholder, skip it and pick proMapped!
			auto emptyPro0 = std::make_shared<ProController>(0);
			emptyPro0->add_controller(dinput0);
			CHECK(!nsyshid::HasAnyConfiguredMapping(*emptyPro0));
			CHECK(nsyshid::SelectMappedHostControllerFromSlots(
				slots, emptyPro0, 0u, true, Rollback::kLocalPadSourceKpad) == proMapped);

			// Clearing mappings flips HasAnyConfiguredMapping back to false cleanly.
			proMapped->clear_mappings();
			CHECK(!nsyshid::HasAnyConfiguredMapping(*proMapped));
		}

		// (c) Bug #343 exact MAGIC-NS Pro Controller mapping setup:
		//     Zero VPAD0 mappings + DirectInput MAGIC-NS mapped on KPAD ProController(0) must report
		//     !HasAnyConfiguredMapping(vpad0) && HasAnyConfiguredMapping(pro0) and resolve cleanly to pro0.
		{
			auto dinputPro = std::make_shared<LiveMockController>(InputAPI::DirectInput, "magic-ns-0", "MAGIC-NS", true);
			auto pro0 = std::make_shared<ProController>(0);
			pro0->add_controller(dinputPro);
			pro0->set_mapping(ProController::kButtonId_A, dinputPro, kButton0);
			auto vpadEmpty = std::make_shared<VPADController>(0);

			CHECK(!nsyshid::HasAnyConfiguredMapping(*vpadEmpty));
			CHECK(nsyshid::HasAnyConfiguredMapping(*pro0));

			std::array<EmulatedControllerPtr, 8> slots{};
			slots[0] = pro0;
			const auto chosen = nsyshid::SelectMappedHostControllerFromSlots(
				slots, pro0, 0u, /*preferGlobal=*/true, Rollback::kLocalPadSourceKpad);
			CHECK(chosen == pro0);
		}
	}

	// 16. Wave 2 (#270): Online rumble forwarding to mapped controllers (VPAD / Pro / XInput / 8BitDo),
	//     remote-slot & resimulation suppression, and WPADControlMotor P1/P2 slot resolution.
	void TestMappedHostRumbleRoutingAndSuppression()
	{
		using Rollback::HostRumbleTarget;
		using Rollback::EvaluateNetplayHostRumbleTarget;

		// (a) Authoritative rumble target routing matrix
		// Resimulation suppresses ALL rumble (both physical WUP-028 and mapped controllers).
		CHECK(EvaluateNetplayHostRumbleTarget(true, false, true, 0, 0, Rollback::kLocalPadSourceGameCube, true) == HostRumbleTarget::Suppress);
		CHECK(EvaluateNetplayHostRumbleTarget(true, false, true, 0, 0, Rollback::kLocalPadSourceKpad, false) == HostRumbleTarget::Suppress);
		// User rumble disabled suppresses ALL rumble.
		CHECK(EvaluateNetplayHostRumbleTarget(false, true, true, 0, 0, Rollback::kLocalPadSourceGameCube, true) == HostRumbleTarget::Suppress);
		CHECK(EvaluateNetplayHostRumbleTarget(false, true, true, 0, 0, Rollback::kLocalPadSourceKpad, false) == HostRumbleTarget::Suppress);
		// Remote slot suppresses ALL rumble (never buzzes local controller when opponent gets hit).
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 1, 0, Rollback::kLocalPadSourceKpad, false) == HostRumbleTarget::Suppress);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 0, 1, Rollback::kLocalPadSourceVpad, true) == HostRumbleTarget::Suppress);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 2, 0, Rollback::kLocalPadSourceGameCube, true) == HostRumbleTarget::Suppress);
		// Local slot online with Kpad / Vpad routes to MappedController (even if idle WUP-028 is plugged in!).
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 0, 0, Rollback::kLocalPadSourceKpad, false) == HostRumbleTarget::MappedController);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 0, 0, Rollback::kLocalPadSourceKpad, true) == HostRumbleTarget::MappedController);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 1, 1, Rollback::kLocalPadSourceVpad, false) == HostRumbleTarget::MappedController);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 1, 1, Rollback::kLocalPadSourceVpad, true) == HostRumbleTarget::MappedController);
		// Local slot online with GameCube routes to PhysicalWup028 when connected, MappedController if absent.
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 0, 0, Rollback::kLocalPadSourceGameCube, true) == HostRumbleTarget::PhysicalWup028);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, true, 0, 0, Rollback::kLocalPadSourceGameCube, false) == HostRumbleTarget::MappedController);
		// Offline routes to PhysicalWup028 only when connected (never double-buzzes offline VPAD/WPAD).
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, false, 0, 0, Rollback::kLocalPadSourceGameCube, true) == HostRumbleTarget::PhysicalWup028);
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, false, 0, 0, Rollback::kLocalPadSourceKpad, false) == HostRumbleTarget::Suppress);

		// (b) WPADControlMotor guest slot resolution (#270 secondary bug in padscore.cpp:410)
		// Solo Pro/8BitDo user with NO mapped VPAD in slot 0: WPAD channel 0 is P1 (slot 0), NOT P2 (slot 1)!
		CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(0u, /*hasActiveVpad0=*/false, /*isVirtualPro=*/false) == 0);
		CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(1u, /*hasActiveVpad0=*/false, /*isVirtualPro=*/false) == 1);
		// When mapped VPAD occupies slot 0 OR virtual rollback Pro channel is active: channel N -> slot N + 1.
		CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(0u, /*hasActiveVpad0=*/true, /*isVirtualPro=*/false) == 1);
		CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(0u, /*hasActiveVpad0=*/false, /*isVirtualPro=*/true) == 1);
		CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(2u, /*hasActiveVpad0=*/true, /*isVirtualPro=*/false) == 3);

		// (c) End-to-end DeliverMappedHostRumbleToSlots -> ProController (skipping empty-mapping VPAD0!)
		{
			auto emptyDev = std::make_shared<LiveMockController>(InputAPI::DirectInput, "empty-0", "Empty", true);
			auto vpadEmpty = std::make_shared<VPADController>(0);
			vpadEmpty->add_controller(emptyDev); // 0 mappings!

			auto proDev = std::make_shared<LiveMockController>(InputAPI::XInput, "8bitdo-0", "8BitDo Pro", true);
			auto proCtrl = std::make_shared<ProController>(1);
			proCtrl->add_controller(proDev);
			proCtrl->set_mapping(ProController::kButtonId_A, proDev, kButton0);

			std::array<EmulatedControllerPtr, 8> slots{};
			slots[0] = vpadEmpty;
			slots[1] = proCtrl;

			CHECK(nsyshid::DeliverMappedHostRumbleToSlots(slots, proCtrl, Rollback::kLocalPadSourceKpad, true));
			CHECK(proDev->rumble_active() && proDev->rumble_start_count() == 1u);
			CHECK(!emptyDev->rumble_active() && emptyDev->rumble_start_count() == 0u);

			CHECK(nsyshid::DeliverMappedHostRumbleToSlots(slots, proCtrl, Rollback::kLocalPadSourceKpad, false));
			CHECK(!proDev->rumble_active() && proDev->rumble_stop_count() == 1u);
		}

		// (d) End-to-end DeliverMappedHostRumbleToSlots -> VPADController (repeated ON pulses + clean OFF,
		//     verifying safe 15-byte push_rumble with zero queue overflow or stack overread).
		{
			auto vpadDev = std::make_shared<LiveMockController>(InputAPI::SDLController, "ds5-0", "DualSense", true);
			auto vpadCtrl = std::make_shared<VPADController>(0);
			vpadCtrl->add_controller(vpadDev);
			vpadCtrl->set_mapping(VPADController::kButtonId_A, vpadDev, kButton0);

			std::array<EmulatedControllerPtr, 8> slots{};
			slots[0] = vpadCtrl;

			for (int i = 0; i < 8; ++i)
			{
				CHECK(nsyshid::DeliverMappedHostRumbleToSlots(slots, nullptr, Rollback::kLocalPadSourceVpad, true));
				CHECK(vpadDev->rumble_active());
			}
			CHECK(vpadDev->rumble_start_count() == 8u);

			CHECK(nsyshid::DeliverMappedHostRumbleToSlots(slots, nullptr, Rollback::kLocalPadSourceVpad, false));
			CHECK(!vpadDev->rumble_active() && vpadDev->rumble_stop_count() == 1u);
		}
	}

	// 17. v0.3.22: Dual-bound <api>GameCube</api> + physical WUP-028 source stability (#292/#293)
	//     and Game 1 -> Game 2 CSS nametag/KeyConfig persistence (#45 RC 2A/2B/2C).
	void TestV0322DualBoundGcSourceStabilityAndCssTagPersistence()
	{
		using namespace ForGloryOnline::Hygiene;

		// 11a. GameCubeController UUID parsing ("0_0".."1_3" -> global ports 0..7)
		uint32_t gp = 99u;
		CHECK(TryParseGameCubeControllerUuid("0_0", gp) && gp == 0u);
		CHECK(TryParseGameCubeControllerUuid("0_3", gp) && gp == 3u);
		CHECK(TryParseGameCubeControllerUuid("1_0", gp) && gp == 4u);
		CHECK(TryParseGameCubeControllerUuid("1_3", gp) && gp == 7u);
		CHECK(!TryParseGameCubeControllerUuid("2_0", gp));
		CHECK(!TryParseGameCubeControllerUuid("0_4", gp));
		CHECK(!TryParseGameCubeControllerUuid("kb0", gp));
		CHECK(!TryParseGameCubeControllerUuid("", gp));

		// 11b. Dual-bound <api>GameCube</api> on KPAD/VPAD vs physical WUP-028 when
		//      GameCubeAdapterMapControllers=false (exact #292/#293 tojisparlay setup):
		//      pure <api>GameCube</api> profile overlapping active WUP-028 port 0 MUST suppress
		//      duplicate inputs AND source switches across CSS -> SSS -> Launch -> InMatchRollback -> Game 2!
		{
			const auto dPure = EvaluateDualBoundGameCubeEmulatedPadPolicy(
				/*gcAdapterMapControllers=*/false,
				/*connectedPhysicalGcPortMask=*/0x01u,
				/*activePhysicalGcInputMask=*/0x01u,
				/*emulatedPadGcBackedPortMask=*/0x01u,
				/*emulatedPadHasNonGcController=*/false);
			CHECK(dPure.suppressInput && dPure.suppressSourceSwitch && dPure.suppressGcDeviceReads);

			// Idle physical WUP-028 port 0 still connected: pure duplicate profile stays suppressed!
			const auto dPureIdle = EvaluateDualBoundGameCubeEmulatedPadPolicy(false, 0x01u, 0x00u, 0x01u, false);
			CHECK(dPureIdle.suppressInput && dPureIdle.suppressSourceSwitch && dPureIdle.suppressGcDeviceReads);

			// Hybrid profile (GameCube 0_0 + XInput/Keyboard): ALWAYS suppresses <api>GameCube</api>
			// device reads on overlapping WUP-028 port, suppresses input & source switch when physical
			// WUP-028 is active (closing hybrid dual-fire bypass!), and keeps sibling non-GC pad working
			// when physical GC is idle!
			const auto dHybridActive = EvaluateDualBoundGameCubeEmulatedPadPolicy(false, 0x01u, 0x01u, 0x01u, true);
			CHECK(dHybridActive.suppressInput && dHybridActive.suppressSourceSwitch && dHybridActive.suppressGcDeviceReads);
			const auto dHybridIdle = EvaluateDualBoundGameCubeEmulatedPadPolicy(false, 0x01u, 0x00u, 0x01u, true);
			CHECK(!dHybridIdle.suppressInput && !dHybridIdle.suppressSourceSwitch && dHybridIdle.suppressGcDeviceReads);

			// When user explicitly enables GameCubeAdapterMapControllers=true: never suppress!
			const auto dMappedMode = EvaluateDualBoundGameCubeEmulatedPadPolicy(true, 0x01u, 0x01u, 0x01u, false);
			CHECK(!dMappedMode.suppressInput && !dMappedMode.suppressSourceSwitch && !dMappedMode.suppressGcDeviceReads);

			// Non-overlapping port (physical port 0, emulated profile bound to port 1): never suppress!
			const auto dDisjoint = EvaluateDualBoundGameCubeEmulatedPadPolicy(false, 0x01u, 0x01u, 0x02u, false);
			CHECK(!dDisjoint.suppressInput && !dDisjoint.suppressSourceSwitch && !dDisjoint.suppressGcDeviceReads);

			// Live EmulatedController hybrid slot check: suppressed <api>GameCube</api> device reads
			// return false / 0.0f while sibling XInput mappings in the same slot keep firing cleanly!
			{
				auto gcDev = std::make_shared<LiveMockController>(InputAPI::GameCube, "0_0", "Controller 1", true);
				auto xDev = std::make_shared<LiveMockController>(InputAPI::XInput, "0", "XInput 1", true);
				auto ghostKb = std::make_shared<LiveMockController>(InputAPI::Keyboard, "keyboard", "Keyboard", true);
				gcDev->calibrate();
				xDev->calibrate();
				ghostKb->calibrate();
				RawSnapshot rawGc{};
				rawGc.pressedButtons = { kButton0 };
				rawGc.axis = { 0.90f, 0.0f };
				gcDev->set_live_state(rawGc);
				gcDev->update_state();

				RawSnapshot rawX{};
				rawX.pressedButtons = { kButton1 };
				rawX.axis = { 0.0f, 0.85f };
				xDev->set_live_state(rawX);
				xDev->update_state();

				ProController hybrid(0);
				hybrid.add_controller(gcDev);
				hybrid.add_controller(ghostKb);
				hybrid.set_mapping(ProController::kButtonId_A, gcDev, kButton0);
				hybrid.set_mapping(ProController::kButtonId_StickL_Right, gcDev, kAxisXP);
				// Ghost maps=0 keyboard must NOT make has_mapped_non_gc_controller() true!
				CHECK(!hybrid.has_mapped_non_gc_controller());

				hybrid.add_controller(xDev);
				hybrid.set_mapping(ProController::kButtonId_B, xDev, kButton1);
				hybrid.set_mapping(ProController::kButtonId_StickL_Up, xDev, kAxisYP);
				CHECK(hybrid.has_mapped_non_gc_controller());

				EmulatedController::SetSuppressedGameCubePortMask(0x01u);
				CHECK(!hybrid.is_mapping_down(ProController::kButtonId_A));
				CHECK(hybrid.is_mapping_down(ProController::kButtonId_B));
				const glm::vec2 axSup = hybrid.get_axis();
				CHECK(std::fabs(axSup.x) < 1e-4f);
				CHECK(axSup.y > 0.70f);

				// Clearing suppression restores GC reads when GameCubeAdapterMapControllers=true.
				EmulatedController::SetSuppressedGameCubePortMask(0x00u);
				CHECK(hybrid.is_mapping_down(ProController::kButtonId_A));
				const glm::vec2 axUnsup = hybrid.get_axis();
				CHECK(axUnsup.x > 0.70f);
			}
		}

		// 11c. RC 2B: WriteUtf16BeNameTagToEntry92 preserves 22B UTF-16BE tag at dst[0x44..0x59]
		//      and RC 2A: ClearNonLocalCssSlotNameTag22 zeroes non-local slot +0x5C (22B).
		{
			std::array<uint8_t, 92> entry92{};
			entry92.fill(0u);
			WriteUtf16BeNameTagToEntry92(entry92.data(), "CLARK");
			CHECK(entry92[0x44u] == 0x00u && entry92[0x45u] == 'C');
			CHECK(entry92[0x46u] == 0x00u && entry92[0x47u] == 'L');
			CHECK(entry92[0x48u] == 0x00u && entry92[0x49u] == 'A');
			CHECK(entry92[0x4Au] == 0x00u && entry92[0x4Bu] == 'R');
			CHECK(entry92[0x4Cu] == 0x00u && entry92[0x4Du] == 'K');
			CHECK(entry92[0x4Eu] == 0x00u && entry92[0x4Fu] == 0x00u);

			std::array<uint8_t, 0x80u> cssSlot{};
			cssSlot.fill(0x5Au);
			ClearNonLocalCssSlotNameTag22(cssSlot.data());
			CHECK(cssSlot[0x5Bu] == 0x5Au);
			for (size_t i = 0x5Cu; i < 0x5Cu + 22u; ++i)
				CHECK(cssSlot[i] == 0x00u);
			CHECK(cssSlot[0x5Cu + 22u] == 0x5Au);
		}

		// 11d. RC 2A: IsExplicitUserCssNameTagCall distinguishes panelNametag_refresh vs user pick!
		CHECK(!IsExplicitUserCssNameTagCall(0x028B750Cu)); // panelNametag_refresh duplicate-tag wipe
		CHECK(!IsExplicitUserCssNameTagCall(0x028B759Cu)); // panelNametag_refresh init wipe
		CHECK(IsExplicitUserCssNameTagCall(0x028B7B2Cu));  // explicit user nametag menu selection

		// 11e. RC 2C: IsCssNameTagTransitionPendingFlags covers postStrikeCharPickActive + popSssToCss,
		//      Room settle frame at cssF==22 extends to 44 (never 0 settle frames), passive 120 with
		//      allowPassiveNoNameClear=false re-restores instead of wiping, and lock-in preserves KeyConfig.
		CHECK(IsCssNameTagTransitionPendingFlags(false, false, false, false, false, false, false, false, false, true, false));
		CHECK(IsCssNameTagTransitionPendingFlags(false, false, false, false, false, false, false, false, false, false, true));
		CHECK(!IsCssNameTagTransitionPendingFlags(false, false, false, false, false, false, false, false, false, false, false));

		CHECK(ComputeEffectiveCssNameTagSettleFrame(kCssNameTagSettleFrame, 0u) == kCssNameTagSettleFrame);
		CHECK(ComputeEffectiveCssNameTagSettleFrame(kCssNameTagSettleFrame, 22u) == 44u);

		{
			std::array<uint8_t, 60> kc{};
			kc[0x00u] = 0x02u;
			auto lookup = [&](uint8_t prefIdx, const std::string& expName,
			                  uint8_t& outIdx, std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
				if (prefIdx == 4u || expName == "SEB")
				{
					outIdx = 4u;
					outKc = kc;
					outName = "SEB";
					return true;
				}
				return false;
			};
			RememberedNameTagState rem{};
			rem.idx = 4u;
			rem.hasKeyConfig = true;
			rem.keyConfig = kc;
			rem.nameTag = "SEB";
			rem.restoredThisCssVisit = false;

			// Room slot transition at cssF == 22 -> effSettle == 44: frame 22 MUST restore WITHOUT flipping settled!
			const uint32_t roomSettle = ComputeEffectiveCssNameTagSettleFrame(kCssNameTagSettleFrame, 22u);
			uint8_t liveIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(liveIdx, 22u, rem, false, lookup, roomSettle, /*allowPassiveNoNameClear=*/false));
			CHECK(liveIdx == 4u);
			CHECK(!rem.restoredThisCssVisit);
			CHECK(rem.hasKeyConfig && rem.nameTag == "SEB");

			// Frame 44 settles; then a transient guest 120 on frame 45 with allowPassiveNoNameClear=false
			// (when HookCssSetNameTagIdx owns explicit user clears) MUST re-restore, NEVER wipe!
			liveIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(liveIdx, 44u, rem, false, lookup, roomSettle, false));
			CHECK(rem.restoredThisCssVisit);
			liveIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(liveIdx, 45u, rem, false, lookup, roomSettle, false));
			CHECK(liveIdx == 4u && rem.hasKeyConfig && rem.nameTag == "SEB");
		}

		// Lock-in guard: un-restored CSS transition MUST NOT overwrite Game 1 valid KeyConfig with false.
		CHECK(ShouldPreserveExistingSlotKeyConfigOnLockIn(false, true, false, false));
		CHECK(ShouldPreserveExistingSlotKeyConfigOnLockIn(false, true, true, true));
		CHECK(!ShouldPreserveExistingSlotKeyConfigOnLockIn(false, true, true, false));
		CHECK(!ShouldPreserveExistingSlotKeyConfigOnLockIn(true, true, false, true));

		// (5) #277: Live EmulatedController empty-mapping VPAD0 vs mapped ProController WPAD0:
		//     controller0.xml with a connected device but 0 mappings MUST NOT claim hasVpad0=true
		//     over a mapped controller1.xml ProController.
		{
			auto hasAnyMappedControl = [](const EmulatedController* ec) noexcept -> bool {
				if (!ec || ec->get_controllers().empty())
					return false;
				const size_t maxId = ec->get_highest_mapping_id();
				for (size_t m = 0u; m <= maxId; ++m)
				{
					if (ec->get_mapping_controller(static_cast<uint64>(m)) != nullptr)
						return true;
				}
				return false;
			};

			auto emptyDev = std::make_shared<LiveMockController>(
				InputAPI::DirectInput, "18460079", "Mayflash PC Mode", false);
			VPADController emptyVpad(0);
			emptyVpad.add_controller(emptyDev); // connected device, ZERO mappings!

			auto xinputDev = std::make_shared<LiveMockController>(
				InputAPI::XInput, "0", "XInput Controller 1", true);
			ProController mappedPro(1);
			mappedPro.add_controller(xinputDev);
			mappedPro.set_mapping(ProController::kButtonId_A, xinputDev, 0);

			CHECK(!hasAnyMappedControl(&emptyVpad));
			CHECK(hasAnyMappedControl(&mappedPro));
		}
	}
	// 18. Bug #165: SDLController / ControllerBase::apply_axis_setting scaled radial deadzone + range order.
	void TestSdlControllerDeadzoneAndRangeOrder()
	{
		auto makeCtrl = [](float deadzone, float range) {
			auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "0_dualsense", "DualSense Edge", true);
			dev->calibrate();
			ControllerBase::AxisSetting ax{};
			ax.deadzone = deadzone;
			ax.range = range;
			dev->set_axis_settings(ax);
			return dev;
		};

		// (a) range == 1.0f, deadzone == 0.38f: exact scaled radial deadzone parity.
		{
			auto dev = makeCtrl(0.38f, 1.0f);
			RawSnapshot raw{};
			raw.axis = { 0.37f, 0.0f };
			dev->set_live_state(raw);
			auto st = dev->update_state();
			CHECK(st.axis.x == 0.0f && st.axis.y == 0.0f);

			raw.axis = { 0.69f, 0.0f };
			dev->set_live_state(raw);
			st = dev->update_state();
			CHECK(std::fabs(st.axis.x - 0.5f) < 0.01f);

			raw.axis = { 1.0f, 0.0f };
			dev->set_live_state(raw);
			st = dev->update_state();
			CHECK(std::fabs(st.axis.x - 1.0f) < 0.01f);
		}

		// (b) range < 1.0f (0.80f), deadzone == 0.38f at len == 0.40f:
		//     Previously multiplied range BEFORE subtracting deadzone (0.40*0.80 - 0.38 = -0.06),
		//     inverting the stick direction backwards! Must remain strictly positive along +X.
		{
			auto dev = makeCtrl(0.38f, 0.80f);
			RawSnapshot raw{};
			raw.axis = { 0.40f, 0.0f };
			dev->set_live_state(raw);
			const auto st = dev->update_state();
			CHECK(st.axis.x > 0.0f && st.axis.x < 0.05f);

			// Opposite direction (-X) must remain strictly negative (never flipped positive).
			raw.axis = { -0.40f, 0.0f };
			dev->set_live_state(raw);
			const auto stNeg = dev->update_state();
			CHECK(stNeg.axis.x < 0.0f && stNeg.axis.x > -0.05f);
		}

		// (c) range > 1.0f (1.25f), deadzone == 0.38f just outside deadzone (0.385f):
		//     Previously jumped discontinuously to ~0.163; must start smoothly near 0 and clamp <= 1.0.
		{
			auto dev = makeCtrl(0.38f, 1.25f);
			RawSnapshot raw{};
			raw.axis = { 0.385f, 0.0f };
			dev->set_live_state(raw);
			const auto stEdge = dev->update_state();
			CHECK(stEdge.axis.x > 0.0f && stEdge.axis.x < 0.02f);

			raw.axis = { 0.95f, 0.95f };
			dev->set_live_state(raw);
			const auto stMax = dev->update_state();
			const float mag = std::sqrt(stMax.axis.x * stMax.axis.x + stMax.axis.y * stMax.axis.y);
			CHECK(mag <= 1.0001f && mag >= 0.999f);
		}

		// (d) P2 verifier hardening (#165): hand-edited invalid/extreme deadzone/range XML values
		//     (>= 1.0, negative, NaN) MUST yield finite (0, 0) with zero NaN/Inf.
		{
			const float hostileDeadzones[] = { 1.0f, 1.5f, -0.2f, std::numeric_limits<float>::quiet_NaN() };
			for (float badDz : hostileDeadzones)
			{
				auto dev = makeCtrl(badDz, 1.0f);
				RawSnapshot raw{};
				raw.axis = { 0.9f, 0.4f };
				dev->set_live_state(raw);
				const auto st = dev->update_state();
				CHECK(std::isfinite(st.axis.x) && std::isfinite(st.axis.y));
				CHECK(st.axis.x == 0.0f && st.axis.y == 0.0f);
			}
			auto devBadRange = makeCtrl(0.25f, std::numeric_limits<float>::quiet_NaN());
			RawSnapshot raw{};
			raw.axis = { 0.9f, 0.4f };
			devBadRange->set_live_state(raw);
			const auto stR = devBadRange->update_state();
			CHECK(std::isfinite(stR.axis.x) && std::isfinite(stR.axis.y));
			CHECK(stR.axis.x == 0.0f && stR.axis.y == 0.0f);
		}
	}

	// Regression #316: VPADController::update_touch MUST suppress mouse-to-GamePad touch forwarding
	// whenever ImGui captures mouse (Chat/overlays), without stealing left_down_toggle, and
	// WindowInfo focus events must round-trip loss/gain cleanly.
	void TestVpadTouchSuppressedWhenImguiCapturesMouse316()
	{
		auto& winInfo = WindowSystem::GetWindowInfo();
		auto& mgr = InputManager::instance();
		VPADController vpad(0);

		// 1. ImGui captures mouse (Chat/overlay active): click must NOT fire GamePad touch and
		//    must NOT consume left_down_toggle away from ImGui_UpdateWindowInformation.
		BtnRepeat noRepeat{};
		winInfo.imgui_want_capture_mouse.store(true, std::memory_order_release);
		{
			std::scoped_lock lock(mgr.m_main_mouse.m_mutex);
			mgr.m_main_mouse.position = { 640, 360 };
			mgr.m_main_mouse.left_down = true;
			mgr.m_main_mouse.left_down_toggle = true;
		}
		VPADStatus_t stBlocked{};
		vpad.VPADRead(stBlocked, noRepeat);
		CHECK(stBlocked.tpData.touch == kTpTouchOff);
		{
			std::shared_lock lock(mgr.m_main_mouse.m_mutex);
			CHECK(mgr.m_main_mouse.left_down_toggle == true);
		}

		// 2. ImGui releases mouse capture: main-window click forwards cleanly to GamePad touch.
		winInfo.imgui_want_capture_mouse.store(false, std::memory_order_release);
		VPADStatus_t stAllowed{};
		vpad.VPADRead(stAllowed, noRepeat);
		CHECK(stAllowed.tpData.touch == kTpTouchOn);
		CHECK(stAllowed.tpData.validity == kTpValid);

		// Clean up shared mouse state.
		{
			std::scoped_lock lock(mgr.m_main_mouse.m_mutex);
			mgr.m_main_mouse.left_down = false;
			mgr.m_main_mouse.left_down_toggle = false;
		}

		// 3. Focus event queue preserves loss -> gain ordering for ImGui_UpdateWindowInformation.
		winInfo.push_imgui_focus(false);
		winInfo.push_imgui_focus(true);
		std::vector<uint8_t> drained;
		winInfo.drain_imgui_focus(drained);
		CHECK(drained.size() == 2u);
		CHECK(drained[0] == 0u);
		CHECK(drained[1] == 1u);
	}

	// 20. #341/#342 Replay & Live Spectate rollback isolation, Adapter 0/1 masks & g_sessionRunning gate.
	void TestReplayAndSpectateRollbackIsolationAndMasks341_342()
	{
		// 1. Effective slot masks resolve replay / spectate masks when !isNetConnected
		//    and preserve live netplay precedence when isNetConnected == true.
		{
			const auto netWin = Rollback::ResolveEffectiveRollbackSlotMasks(
				true, 0x03u, 0x03u, true, 0x0Fu, 0x0Fu, true, 0xFFu, 0xFFu);
			CHECK(netWin.activeSlotMask == 0x03u && netWin.gcSlotMask == 0x03u && !netWin.isPlayback);

			const auto rep2p = Rollback::ResolveEffectiveRollbackSlotMasks(
				false, 0x00u, 0x00u, true, 0x03u, 0x03u, false, 0x00u, 0x00u);
			CHECK(rep2p.activeSlotMask == 0x03u && rep2p.gcSlotMask == 0x03u && rep2p.isPlayback);
			// Adapter 0 activates even when EmulateGameCubeAdapter == false (#341 zero-movement fix).
			CHECK((rep2p.activeSlotMask & rep2p.gcSlotMask & 0x0Fu) != 0u);

			const auto rep6p = Rollback::ResolveEffectiveRollbackSlotMasks(
				false, 0x00u, 0x00u, true, 0x3Fu, 0x3Fu, false, 0x00u, 0x00u);
			CHECK(Rollback::EvaluateHpadAdapter1Active(
				true, rep6p.activeSlotMask, rep6p.gcSlotMask, /*emulationEnabled=*/false, false, true));

			const auto spec8p = Rollback::ResolveEffectiveRollbackSlotMasks(
				false, 0x00u, 0x00u, false, 0x00u, 0x00u, true, 0xFFu, 0xF3u);
			CHECK(spec8p.activeSlotMask == 0xFFu && spec8p.gcSlotMask == 0xF3u && spec8p.isPlayback);
			CHECK(Rollback::EvaluateHpadAdapter1Active(
				true, spec8p.activeSlotMask, spec8p.gcSlotMask, /*emulationEnabled=*/false, false, true));

			const auto off = Rollback::ResolveEffectiveRollbackSlotMasks(
				false, 0x00u, 0x00u, false, 0x03u, 0x03u, false, 0x03u, 0x03u);
			CHECK(off.activeSlotMask == 0x00u && off.gcSlotMask == 0x00u && !off.isPlayback);
		}

		// 2. TryGetRollbackInput / TryGetRollbackGCInput replay/spectate gate MUST require
		//    g_sessionRunning == true so State::LaunchingMatch receives strictly Neutral()
		//    (zero pre-Frame-0 input leak & zero premature prevHold latch).
		{
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, false, true, 0, 0x03u, 0x03u, true));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, false, true, 0, 0x03u, 0x00u, false));
			CHECK(Rollback::ShouldServeReplayPlaybackInput(false, true, true, 0, 0x03u, 0x03u, true));
			CHECK(Rollback::ShouldServeReplayPlaybackInput(false, true, true, 1, 0x03u, 0x03u, true));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, true, true, 0, 0x03u, 0x03u, false));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, true, true, 2, 0x03u, 0x03u, true));
			CHECK(Rollback::ShouldServeReplayPlaybackInput(false, true, true, 1, 0x03u, 0x01u, false));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(true, true, true, 0, 0x03u, 0x03u, true));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, true, false, 0, 0x03u, 0x03u, true));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, true, true, -1, 0xFFu, 0xFFu, true));
			CHECK(!Rollback::ShouldServeReplayPlaybackInput(false, true, true, 8, 0xFFu, 0xFFu, true));
		}

		// 3. Pre-Frame-0 isolation + Adapter 0/1 Neutral fill + live VPAD/KPAD suppression during
		//    replay & spectate playback (even when EmulateGameCubeAdapter == false and !isNetConnected).
		{
			Rollback::SetPreFrameZeroRollbackIsolationActive(true);
			const auto eff = Rollback::ResolveEffectiveRollbackSlotMasks(
				false, 0x00u, 0x00u, true, 0x3Fu, 0x3Fu, false, 0x00u, 0x00u);
			std::array<GameCube::PadStatus, GameCube::kNumPorts> a0{};
			std::array<GameCube::PadStatus, GameCube::kNumPorts> a1{};
			CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(
				0u, /*isSessionRunning=*/false, /*isNetConnected=*/false, /*isGameplayRollbackEligible=*/true,
				eff.activeSlotMask, eff.gcSlotMask, a0, /*isNetMatchLaunching=*/false));
			CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(
				1u, /*isSessionRunning=*/false, /*isNetConnected=*/false, /*isGameplayRollbackEligible=*/true,
				eff.activeSlotMask, eff.gcSlotMask, a1, /*isNetMatchLaunching=*/false));
			CHECK(a0[0].IsConnected() && a0[1].IsConnected() && a0[2].IsConnected() && a0[3].IsConnected());
			CHECK(a1[0].IsConnected() && a1[1].IsConnected() && !a1[2].IsConnected() && !a1[3].IsConnected());
			CHECK(a0[0].buttons == 0u && a0[0].stickX == 128u && a0[0].stickY == 128u);

			// Live host KPAD suppressed during GC replay/spectate (both pre-Frame-0 and active playback).
			CHECK(Rollback::ShouldSuppressLiveKpadInRollback(false, false, true, true, false, false, false));
			CHECK(Rollback::ShouldSuppressLiveKpadInRollback(true, false, true, true, false, false, false));

			// Live host VPAD suppressed for GC slots during replay/spectate even if EmulateGameCubeAdapter=false.
			CHECK(Rollback::ShouldSuppressVpadForGcRollbackSlot(false, true, false, true, false, true, false, false));
			CHECK(Rollback::ShouldSuppressVpadForGcRollbackSlot(false, false, true, true, true, true, false, false));
			// Non-GC VPAD slot stays enabled (and neutralized pre-Frame-0 via ShouldNeutralizeLiveVpadInRollback).
			CHECK(!Rollback::ShouldSuppressVpadForGcRollbackSlot(false, true, false, false, true, true, false, false));
			CHECK(Rollback::ShouldNeutralizeLiveVpadInRollback(false, false, true, false, false, false));

			// Non-GC Pro slots 1..7 exposed cleanly during mixed replay/spectate, GC slots rejected.
			CHECK(Rollback::IsVirtualRollbackProSlotActive(0x02u, 0x01u, 0x03u, false, true, false, false, true, false));
			CHECK(Rollback::IsVirtualRollbackProSlotActive(0x02u, 0x01u, 0x03u, false, false, true, false, true, false));
			CHECK(!Rollback::IsVirtualRollbackProSlotActive(0x02u, 0x03u, 0x03u, false, true, false, false, true, false));
			Rollback::SetPreFrameZeroRollbackIsolationActive(false);
		}
	}

	// 21. 1D per-axis trigger deadzone (fixes 2D radial crosstalk where ZR=1.0 bypassed ZL deadzone)
	//     and Smash 4 default deadzone (0.05f) under ENABLE_4GLORY_PLUGIN.
	void TestIndependent1DTriggerDeadzoneAndProDiagonalParity()
	{
		// Default AxisSetting deadzone under 4Glory plugin must be 0.05f (not 0.25f double-deadzone).
		{
			ControllerBase::AxisSetting defAxis{};
			CHECK(std::fabs(defAxis.deadzone - 0.05f) < 1e-5f);
			CHECK(std::fabs(defAxis.range - 1.0f) < 1e-5f);
		}

		// 1D trigger deadzone: holding ZR=1.0f MUST NOT defeat ZL's deadzone!
		{
			auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "0_pro", "Switch Pro", true);
			dev->calibrate();
			ControllerBase::AxisSetting trig{};
			trig.deadzone = 0.25f;
			trig.range = 1.0f;
			dev->set_trigger_settings(trig);

			// ZR=1.0f, ZL=0.11f (< 0.25f deadzone): ZL MUST stay 0.0f and kTriggerXP MUST stay unset!
			RawSnapshot raw{};
			raw.trigger = { 0.11f, 1.0f };
			dev->set_live_state(raw);
			auto st = dev->update_state();
			CHECK(st.trigger.x == 0.0f);
			CHECK(std::fabs(st.trigger.y - 1.0f) < 0.01f);
			CHECK(!st.buttons.GetButtonState(kTriggerXP));
			CHECK(st.buttons.GetButtonState(kTriggerYP));

			// Symmetry: ZL=1.0f, ZR=0.20f (< 0.25f deadzone): ZR MUST stay 0.0f!
			raw.trigger = { 1.0f, 0.20f };
			dev->set_live_state(raw);
			st = dev->update_state();
			CHECK(std::fabs(st.trigger.x - 1.0f) < 0.01f);
			CHECK(st.trigger.y == 0.0f);
			CHECK(st.buttons.GetButtonState(kTriggerXP));
			CHECK(!st.buttons.GetButtonState(kTriggerYP));

			// Both pulled past deadzone scale independently without shrinking each other via 2D normalization!
			raw.trigger = { 0.625f, 1.0f };
			dev->set_live_state(raw);
			st = dev->update_state();
			CHECK(std::fabs(st.trigger.x - 0.50f) < 0.02f);
			CHECK(std::fabs(st.trigger.y - 1.00f) < 0.01f);

			// Hostile trigger inputs (NaN / Inf / deadzone >= 1.0) must never emit NaN or non-zero.
			raw.trigger = { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity() };
			dev->set_live_state(raw);
			st = dev->update_state();
			CHECK(st.trigger.x == 0.0f && st.trigger.y == 0.0f);

			// Hostile default_value == +/-kMaxValue (0/0 NaN denominator edge case in apply_trigger_setting & apply_axis_setting).
			constexpr float kMaxValue = 1.0f + ControllerState::kMinAxisValue;
			auto hostileDev = std::make_shared<LiveMockController>(InputAPI::SDLController, "0_hostile", "Hostile", true);
			RawSnapshot hostileDefault{};
			hostileDefault.axis = { kMaxValue, -kMaxValue };
			hostileDefault.trigger = { kMaxValue, -kMaxValue };
			hostileDev->set_live_state(hostileDefault);
			hostileDev->calibrate();
			ControllerBase::Settings hs{};
			hs.axis.deadzone = 0.05f;
			hs.axis.range = 1.0f;
			hs.trigger.deadzone = 0.05f;
			hs.trigger.range = 1.0f;
			hostileDev->set_settings(hs);
			auto hst = hostileDev->update_state();
			CHECK(std::isfinite(hst.trigger.x) && hst.trigger.x == 0.0f);
			CHECK(std::isfinite(hst.trigger.y) && hst.trigger.y == 0.0f);
			CHECK(std::isfinite(hst.axis.x) && hst.axis.x == 0.0f);
			CHECK(std::isfinite(hst.axis.y) && hst.axis.y == 0.0f);
		}

		// ProController digital/Box diagonal normalization parity with VPADController & MappedControllerToGc:
		// digital diagonal (right=1.0, up=1.0) clamps to unit circle (~0.7071, ~0.7071), while interior
		// analog vectors (length <= 1.0) stay untouched!
		{
			auto kbDev = std::make_shared<LiveMockController>(InputAPI::Keyboard, "kb", "Keyboard", true);
			kbDev->calibrate();
			RawSnapshot rawDiag{};
			rawDiag.pressedButtons = { kButton0, kButton1, kButton2, kButton3 };
			kbDev->set_live_state(rawDiag);
			kbDev->update_state();

			ProController pro(0);
			pro.add_controller(kbDev);
			pro.set_mapping(ProController::kButtonId_StickL_Right, kbDev, kButton0);
			pro.set_mapping(ProController::kButtonId_StickL_Up, kbDev, kButton1);
			pro.set_mapping(ProController::kButtonId_StickR_Right, kbDev, kButton2);
			pro.set_mapping(ProController::kButtonId_StickR_Down, kbDev, kButton3);

			const glm::vec2 ax = pro.get_axis();
			const float axLen = glm::length(ax);
			CHECK(std::fabs(axLen - 1.0f) < 1e-4f);
			CHECK(std::fabs(ax.x - 0.70710678f) < 1e-3f && std::fabs(ax.y - 0.70710678f) < 1e-3f);

			const glm::vec2 rot = pro.get_rotation();
			const float rotLen = glm::length(rot);
			CHECK(std::fabs(rotLen - 1.0f) < 1e-4f);
			CHECK(std::fabs(rot.x - 0.70710678f) < 1e-3f && std::fabs(rot.y + 0.70710678f) < 1e-3f);

			// Analog stick inside unit disk passes through untouched (no unintended distortion).
			auto analogDev = std::make_shared<LiveMockController>(InputAPI::SDLController, "0_a", "Analog", true);
			analogDev->calibrate();
			ControllerBase::Settings sZero{};
			sZero.axis.deadzone = 0.0f;
			sZero.axis.range = 1.0f;
			analogDev->set_settings(sZero);
			RawSnapshot rawAnalog{};
			rawAnalog.axis = { 0.50f, 0.40f };
			analogDev->set_live_state(rawAnalog);
			analogDev->update_state();

			ProController proAnalog(1);
			proAnalog.add_controller(analogDev);
			proAnalog.set_mapping(ProController::kButtonId_StickL_Right, analogDev, kAxisXP);
			proAnalog.set_mapping(ProController::kButtonId_StickL_Up, analogDev, kAxisYP);
			const glm::vec2 axIn = proAnalog.get_axis();
			CHECK(std::fabs(axIn.x - 0.50f) < 0.01f && std::fabs(axIn.y - 0.40f) < 0.01f);
		}
	}

	void TestSelfTestMappedKpadPadscoreAndCssSlotParity()
	{
		// Verify ShouldExposeSelfTestMappedKpadChannel drives padscore connect+ext cleanly on
		// KPAD channel 0 when FORGLORY_SELFTEST_PAD=mapped_kpad boots without physical profiles,
		// and remains strictly inert for Off (0), GcPort (1), non-zero channels, and in-match
		// live-host suppression.
		Rollback::PadscoreGuestChannelState guest{};
		Rollback::PadscoreChannelSyncInput in{};
		in.hasConnectCallback = true;
		in.hasExtensionCallback = true;
		const bool exposed = Rollback::ShouldExposeSelfTestMappedKpadChannel(
			Rollback::kSelfTestPadModeMappedKpad, 0, false, false, false, false);
		CHECK(exposed);
		in.hasHostController = exposed;
		in.hostDevType = Rollback::kPadscoreWpadDevUrcc;
		(void)Rollback::ResolvePadscoreChannelConnectStep(in, guest);
		in.disconnectCalled = true;
		(void)Rollback::ResolvePadscoreChannelConnectStep(in, guest);
		(void)Rollback::ResolvePadscoreChannelExtStep(in, guest);
		CHECK(guest.connected && guest.extReported && guest.devType == Rollback::kPadscoreWpadDevUrcc);

		// Normal players (Off=0) and gc_port1 (1) never expose phantom KPAD ch 0.
		CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(0u, 0, false, false, false, false));
		CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(1u, 0, false, false, false, false));
		// In-match suppression and virtual/host KPAD controllers cleanly take precedence.
		CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(Rollback::kSelfTestPadModeMappedKpad, 0, false, true, false, false));
		CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(Rollback::kSelfTestPadModeMappedKpad, 0, false, false, true, false));
		CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(Rollback::kSelfTestPadModeMappedKpad, 0, false, false, false, true));
		CHECK(!Rollback::ShouldExposeSelfTestMappedKpadChannel(Rollback::kSelfTestPadModeMappedKpad, 1, false, false, false, false));
	}

	// 23. Wiimote null product_string guard, already-open HID path dedup, duplicate-before-probe,
	//     and SCAN_UNTIL_CONNECTED pause/resume policy.
	void TestWiimoteScanPolicyNullProductDedupAndPause()
	{
		using namespace WiimoteScanPolicy;

		const std::vector<std::string> openPaths = { "\\\\?\\hid#vid_057e&pid_0306#slot0" };

		// Null product_string MUST NOT crash and MUST NOT be skipped for valid Wiimote PIDs.
		CHECK(!ShouldSkipHidapiWiimoteEnumeration(kWiimoteProductId, nullptr, "\\\\?\\hid#vid_057e&pid_0306#slot1", openPaths));
		CHECK(!ShouldSkipHidapiWiimoteEnumeration(kWiimoteMotionPlusProductId, nullptr, "\\\\?\\hid#vid_057e&pid_0330#slot2", openPaths));
		// Wii U Pro Controller (PID 0x0330 + RVL-CNT-01-UC) MUST be skipped.
		CHECK(ShouldSkipHidapiWiimoteEnumeration(kWiimoteMotionPlusProductId, kProControllerProductName, "\\\\?\\hid#vid_057e&pid_0330#pro", openPaths));
		// Non-Wiimote PID or null/empty path MUST be skipped.
		CHECK(ShouldSkipHidapiWiimoteEnumeration(0x0337u, nullptr, "\\\\?\\hid#wup028", openPaths));
		CHECK(ShouldSkipHidapiWiimoteEnumeration(kWiimoteProductId, nullptr, nullptr, openPaths));
		CHECK(ShouldSkipHidapiWiimoteEnumeration(kWiimoteProductId, nullptr, "", openPaths));
		// Already-open path MUST be skipped to avoid 2s duplicate SDL_hid_open_path disruption.
		CHECK(ShouldSkipHidapiWiimoteEnumeration(kWiimoteProductId, L"Nintendo RVL-CNT-01", "\\\\?\\hid#vid_057e&pid_0306#slot0", openPaths));

		// Duplicate check MUST occur BEFORE sending BT kStatusRequest write_data().
		struct FakeDev
		{
			std::string path;
			int statusProbes = 0;
			bool operator==(const FakeDev& o) const { return path == o.path; }
		};
		std::vector<std::shared_ptr<FakeDev>> slots;
		slots.push_back(std::make_shared<FakeDev>(FakeDev{ "path-0", 0 }));
		slots.push_back(nullptr); // disconnected replaceable slot
		slots.push_back(std::make_shared<FakeDev>(FakeDev{ "path-2", 0 }));

		FakeDev dupCand{ "path-0", 0 };
		const auto dupMatch = FindWiimoteSlotBeforeProbe(
			slots, dupCand,
			[](const std::shared_ptr<FakeDev>& s) -> const std::shared_ptr<FakeDev>& { return s; },
			[](const FakeDev& a, const FakeDev& b) { return a == b; });
		CHECK(dupMatch.isDuplicate);
		if (!dupMatch.isDuplicate)
			++dupCand.statusProbes;
		CHECK(dupCand.statusProbes == 0);

		FakeDev newCand{ "path-new", 0 };
		const auto newMatch = FindWiimoteSlotBeforeProbe(
			slots, newCand,
			[](const std::shared_ptr<FakeDev>& s) -> const std::shared_ptr<FakeDev>& { return s; },
			[](const FakeDev& a, const FakeDev& b) { return a == b; });
		CHECK(!newMatch.isDuplicate);
		CHECK(newMatch.lowestReplaceableIndex == 1);

		// SCAN_UNTIL_CONNECTED pause/resume truth table.
		CHECK(!ShouldWiimoteScanContinue(0x0u, 0x0u)); // 0 configured slots -> paused
		CHECK(ShouldWiimoteScanContinue(0x1u, 0x0u));  // slot 0 configured, disconnected -> scan
		CHECK(!ShouldWiimoteScanContinue(0x1u, 0x1u)); // all configured connected -> paused
		CHECK(ShouldWiimoteScanContinue(0x3u, 0x1u));  // config adds slot 1 -> resume scan
		CHECK(!ShouldWiimoteScanContinue(0x3u, 0x3u)); // slots 0 & 1 connected -> paused
		CHECK(ShouldWiimoteScanContinue(0x3u, 0x2u));  // slot 0 disconnects -> resume scan
	}

	// 24. Replay & Live Spectate rumble suppression (start -> stop flush) + mid-match GC port order.
	void TestReplaySpectateRumbleAndMidMatchGcPortPolicy()
	{
		using Rollback::EvaluateHostRumbleCommandPolicy;
		using Rollback::EvaluateNetplayHostRumbleTarget;
		using Rollback::GcAdapterPortOrder;
		using Rollback::HasRealGcButtonPress;
		using Rollback::HostRumbleCommandPolicy;
		using Rollback::HostRumbleTarget;
		using Rollback::SelectMidMatchGcPort;

		// Resimulation & scripted runs skip hardware rumble writes completely.
		CHECK(EvaluateHostRumbleCommandPolicy(true, false, false, false, false) == HostRumbleCommandPolicy::SkipResim);
		CHECK(EvaluateHostRumbleCommandPolicy(false, false, false, false, true) == HostRumbleCommandPolicy::SkipResim);
		// Replay playback, live spectate playback, and disabled rumble force start -> stop while letting stop flush cleanly.
		CHECK(EvaluateHostRumbleCommandPolicy(false, false, true, false, false) == HostRumbleCommandPolicy::ForceStopOnly);
		CHECK(EvaluateHostRumbleCommandPolicy(false, false, false, true, false) == HostRumbleCommandPolicy::ForceStopOnly);
		CHECK(EvaluateHostRumbleCommandPolicy(false, true, false, false, false) == HostRumbleCommandPolicy::ForceStopOnly);
		// Normal gameplay allows start/stop pass-through.
		CHECK(EvaluateHostRumbleCommandPolicy(false, false, false, false, false) == HostRumbleCommandPolicy::Allow);
		// Netplay target also suppresses during replay/spectate playback.
		CHECK(EvaluateNetplayHostRumbleTarget(false, false, false, 0, 0, Rollback::kLocalPadSourceGameCube, true, true) == HostRumbleTarget::Suppress);

		// GcAdapterPortOrder probes active local port first, then all remaining 7 ports uniquely.
		for (uint32_t cur = 0u; cur < 8u; ++cur)
		{
			const auto order = GcAdapterPortOrder(cur);
			CHECK(order[0] == cur);
			uint8_t seenMask = 0u;
			for (uint32_t p : order)
			{
				CHECK(p < 8u);
				seenMask |= static_cast<uint8_t>(1u << p);
			}
			CHECK(seenMask == 0xFFu);
		}

		// HasRealGcButtonPress excludes upper status bits (0xF000), stick drift, and disconnected pads.
		GameCube::PadStatus statusOnly = GameCube::PadStatus::Neutral();
		statusOnly.buttons = 0xF000u;
		CHECK(!HasRealGcButtonPress(statusOnly));

		GameCube::PadStatus stickOnly = GameCube::PadStatus::Neutral();
		stickOnly.stickX = 250u;
		CHECK(!HasRealGcButtonPress(stickOnly));

		GameCube::PadStatus disconnectedBtn{};
		disconnectedBtn.type = GameCube::ControllerType::None;
		disconnectedBtn.buttons = GameCube::BTN_A;
		CHECK(!HasRealGcButtonPress(disconnectedBtn));

		GameCube::PadStatus realPress = GameCube::PadStatus::Neutral();
		realPress.buttons = GameCube::BTN_A;
		CHECK(HasRealGcButtonPress(realPress));

		// Mid-match spare switch: idle/status-only spare port MUST NOT hijack when primary drops!
		std::array<bool, 8> sampled{};
		std::array<GameCube::PadStatus, 8> pads{};
		sampled[1] = true;
		pads[1] = statusOnly;
		sampled[2] = true;
		pads[2] = stickOnly;
		uint32_t selected = 99u;
		bool switched = true;
		CHECK(!SelectMidMatchGcPort(0u, sampled, pads, selected, switched));
		CHECK(!switched);
		CHECK(selected == 0u);

		// Spare port with real digital press commits mid-match switch cleanly!
		sampled[3] = true;
		pads[3] = realPress;
		CHECK(SelectMidMatchGcPort(0u, sampled, pads, selected, switched));
		CHECK(switched);
		CHECK(selected == 3u);

		// Primary port present always stays on primary without switching even if spare presses A.
		sampled[0] = true;
		pads[0] = GameCube::PadStatus::Neutral();
		CHECK(SelectMidMatchGcPort(0u, sampled, pads, selected, switched));
		CHECK(!switched);
		CHECK(selected == 0u);
	}

	// 25. SDL3 WUP-028 override hints + DirectInput 3s timeout guard.
	void TestSdlOverrideHintsAndDirectInputTimeoutGuard()
	{
		const auto hintsGc = SDLHintPolicy::BuildSdlInitHints(/*nativeGcLibusbEnabled=*/true);
		auto findHint = [](const std::vector<SDLHintPolicy::HintEntry>& list, const char* name)
			-> const SDLHintPolicy::HintEntry* {
			for (const auto& h : list)
			{
				if (std::string_view(h.name) == name)
					return &h;
			}
			return nullptr;
		};
		const auto* hGc = findHint(hintsGc, "SDL_JOYSTICK_HIDAPI_GAMECUBE");
		const auto* hLibusbGc = findHint(hintsGc, "SDL_HIDAPI_LIBUSB_GAMECUBE");
		const auto* hIgnore = findHint(hintsGc, "SDL_GAMECONTROLLER_IGNORE_DEVICES");
		const auto* hLibusb = findHint(hintsGc, "SDL_HIDAPI_LIBUSB");
		const auto* hDinput = findHint(hintsGc, "SDL_JOYSTICK_DIRECTINPUT");
		const auto* hThread = findHint(hintsGc, "SDL_JOYSTICK_THREAD");
		const auto* hMinFocus = findHint(hintsGc, "SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS");
		CHECK(hGc && std::string_view(hGc->value) == "0" && hGc->overridePriority);
		CHECK(hLibusbGc && std::string_view(hLibusbGc->value) == "0" && hLibusbGc->overridePriority);
		CHECK(hIgnore && std::string_view(hIgnore->value) == "0x057e/0x0337" && hIgnore->overridePriority);
		CHECK(hLibusb && std::string_view(hLibusb->value) == "0" && hLibusb->overridePriority);
		CHECK(hDinput && std::string_view(hDinput->value) == "0" && hDinput->overridePriority);
		CHECK(hThread && std::string_view(hThread->value) == "1" && hThread->overridePriority);
		CHECK(hMinFocus && std::string_view(hMinFocus->value) == "0" && hMinFocus->overridePriority);

		const auto hintsNoGc = SDLHintPolicy::BuildSdlInitHints(/*nativeGcLibusbEnabled=*/false);
		const auto* hGcOff = findHint(hintsNoGc, "SDL_JOYSTICK_HIDAPI_GAMECUBE");
		CHECK(hGcOff && std::string_view(hGcOff->value) == "1");
		CHECK(findHint(hintsNoGc, "SDL_HIDAPI_LIBUSB") == nullptr);
		CHECK(findHint(hintsNoGc, "SDL_JOYSTICK_DIRECTINPUT") != nullptr);
		CHECK(findHint(hintsNoGc, "SDL_JOYSTICK_THREAD") != nullptr);
		const auto* hMinFocusNoGc = findHint(hintsNoGc, "SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS");
		CHECK(hMinFocusNoGc && std::string_view(hMinFocusNoGc->value) == "0" && hMinFocusNoGc->overridePriority);

		// DirectInput bounded timeout runner: default is 3000ms, fast enum completes, hung driver times out cleanly.
		CHECK(DirectInputEnumPolicy::kDefaultEnumTimeoutMs == 3000u);
		int fastOut = 0;
		const bool fastOk = DirectInputEnumPolicy::RunBoundedEnumWithTimeout(
			500u, [](int& out) { out = 42; }, fastOut);
		CHECK(fastOk && fastOut == 42);

		auto t0 = std::chrono::steady_clock::now();
		int slowOut = -1;
		const bool slowOk = DirectInputEnumPolicy::RunBoundedEnumWithTimeout(
			60u,
			[](int& out) {
				std::this_thread::sleep_for(std::chrono::milliseconds(400));
				out = 99;
			},
			slowOut);
		const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count();
		CHECK(!slowOk);
		CHECK(slowOut == -1);
		CHECK(elapsedMs < 350);

		// 3. P1-6 regression: RunWithScopedComRelease MUST release the captured COM handle
		// strictly BEFORE CoUninitialize runs on both normal exit and exception unwind.
		{
			std::vector<std::string> events;
			struct FakeComHandle
			{
				bool held = true;
				void Reset() { held = false; }
			};
			FakeComHandle h{};
			DirectInputEnumPolicy::RunWithScopedComRelease(
				std::move(h),
				[&]() { events.push_back("init"); return true; },
				[&](FakeComHandle& ref) { CHECK(ref.held); events.push_back("enum"); },
				[&](FakeComHandle& ref) { ref.Reset(); events.push_back("release"); },
				[&]() { events.push_back("uninit"); });
			CHECK(events.size() == 4u);
			CHECK(events[0] == "init");
			CHECK(events[1] == "enum");
			CHECK(events[2] == "release");
			CHECK(events[3] == "uninit");

			std::vector<std::string> exEvents;
			bool caught = false;
			try
			{
				FakeComHandle h2{};
				DirectInputEnumPolicy::RunWithScopedComRelease(
					std::move(h2),
					[&]() { exEvents.push_back("init"); return true; },
					[&](FakeComHandle& ref) { CHECK(ref.held); exEvents.push_back("enum_throw"); throw std::runtime_error("boom"); },
					[&](FakeComHandle& ref) { ref.Reset(); exEvents.push_back("release"); },
					[&]() { exEvents.push_back("uninit"); });
			}
			catch (const std::runtime_error&)
			{
				caught = true;
			}
			CHECK(caught);
			CHECK(exEvents.size() == 4u);
			CHECK(exEvents[0] == "init");
			CHECK(exEvents[1] == "enum_throw");
			CHECK(exEvents[2] == "release");
			CHECK(exEvents[3] == "uninit");
		}
	}

	// 26. Unnamed SDL joystick "Button N" encoding, unmapped-button mask, and ControllerBase axis/button reads.
	void TestSdlUnnamedJoystickButtonPolicyAndAxisRead()
	{
		// Encoding sits strictly above kButtonMAX so it never collides with axes/triggers.
		const uint32_t btn0 = SDLButtonPolicy::EncodeRawJoystickButton(0u);
		const uint32_t btn2 = SDLButtonPolicy::EncodeRawJoystickButton(2u);
		const uint32_t btn19 = SDLButtonPolicy::EncodeRawJoystickButton(19u);
		const uint32_t btn63 = SDLButtonPolicy::EncodeRawJoystickButton(63u);
		CHECK(btn0 > kButtonMAX);
		CHECK(SDLButtonPolicy::IsRawJoystickButton(btn0));
		CHECK(SDLButtonPolicy::IsRawJoystickButton(btn2));
		CHECK(SDLButtonPolicy::IsRawJoystickButton(btn63));
		CHECK(!SDLButtonPolicy::IsRawJoystickButton(0u));
		CHECK(!SDLButtonPolicy::IsRawJoystickButton(kAxisXP));
		CHECK(!SDLButtonPolicy::IsRawJoystickButton(SDLButtonPolicy::kRawJoystickButtonBase + 64u));
		CHECK(SDLButtonPolicy::DecodeRawJoystickButton(btn0) == 0u);
		CHECK(SDLButtonPolicy::DecodeRawJoystickButton(btn2) == 2u);
		CHECK(SDLButtonPolicy::DecodeRawJoystickButton(btn19) == 19u);
		CHECK(SDLButtonPolicy::FormatRawJoystickButtonName(btn0) == "Button 0");
		CHECK(SDLButtonPolicy::FormatRawJoystickButtonName(btn2) == "Button 2");
		CHECK(SDLButtonPolicy::FormatRawJoystickButtonName(btn19) == "Button 19");

		// DIY B0XX / GP2040-CE with 16 joystick buttons where SDL maps 0,1,3,4,5 -> 2 and 6..15 remain unmapped.
		const int mapped[] = { 0, 1, 3, 4, 5, -1, 99 };
		const uint64_t unmappedMask = SDLButtonPolicy::ComputeUnmappedJoystickButtonMask(16, mapped, std::size(mapped));
		CHECK((unmappedMask & (1ull << 0u)) == 0ull);
		CHECK((unmappedMask & (1ull << 1u)) == 0ull);
		CHECK((unmappedMask & (1ull << 2u)) != 0ull);
		CHECK((unmappedMask & (1ull << 3u)) == 0ull);
		CHECK((unmappedMask & (1ull << 6u)) != 0ull);
		CHECK((unmappedMask & (1ull << 15u)) != 0ull);
		CHECK((unmappedMask & (1ull << 16u)) == 0ull);
		CHECK(SDLButtonPolicy::ComputeUnmappedJoystickButtonMask(0, nullptr, 0u) == 0ull);

		// Verify ControllerBase::get_axis_value() returns 1.0f when an unnamed raw joystick button is held
		// and 0.0f when released (so VPAD/Pro/Classic/GC mappings all read it cleanly).
		class FakeUnnamedSdlController final : public ControllerBase
		{
		public:
			FakeUnnamedSdlController() : ControllerBase("fake_sdl_rect", "Rectangle") {}
			std::string_view api_name() const override { return "SDLController"; }
			InputAPI::Type api() const override { return InputAPI::SDLController; }
			bool is_connected() override { return true; }
			bool heldBtn2 = false;
			ControllerState raw_state() override
			{
				ControllerState st{};
				if (heldBtn2)
					st.buttons.SetButtonState(SDLButtonPolicy::EncodeRawJoystickButton(2u), true);
				return st;
			}
		};

		FakeUnnamedSdlController ctrl;
		ctrl.calibrate();
		ctrl.update_state();
		CHECK(!ctrl.is_button_down(btn2));
		CHECK(ctrl.get_axis_value(btn2) == 0.0f);

		ctrl.heldBtn2 = true;
		ctrl.update_state();
		CHECK(ctrl.is_button_down(btn2));
		CHECK(ctrl.get_axis_value(btn2) == 1.0f);

		ctrl.heldBtn2 = false;
		ctrl.update_state();
		CHECK(!ctrl.is_button_down(btn2));
		CHECK(ctrl.get_axis_value(btn2) == 0.0f);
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
	TestVpadShoulderRoutingNoZlLMirror();
	TestCssNameTagSettleWindowPreservesControls();
	TestCustomMiiRematchEntry92Restoration();
	TestOfflineAndOnlineEightPortAdapter2Policy();
	TestMappedAnalogStickOnlineParity();
	TestWup028PhysicalStickRangeCalibration();
	TestInputManagerGcRangeBridge();
	TestHostileFloatStickSanitization();
	TestEmptyMappingControllerFallback();
	TestMappedHostRumbleRoutingAndSuppression();
	TestV0322DualBoundGcSourceStabilityAndCssTagPersistence();
	TestSdlControllerDeadzoneAndRangeOrder();
	TestVpadTouchSuppressedWhenImguiCapturesMouse316();
	TestReplayAndSpectateRollbackIsolationAndMasks341_342();
	TestIndependent1DTriggerDeadzoneAndProDiagonalParity();
	TestSelfTestMappedKpadPadscoreAndCssSlotParity();
	TestWiimoteScanPolicyNullProductDedupAndPause();
	TestReplaySpectateRumbleAndMidMatchGcPortPolicy();
	TestSdlOverrideHintsAndDirectInputTimeoutGuard();
	TestSdlUnnamedJoystickButtonPolicyAndAxisRead();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuMappedControllerSamplingTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuMappedControllerSamplingTest PASSED (all mapped controller live-polling suites)\n");
	return 0;
}
