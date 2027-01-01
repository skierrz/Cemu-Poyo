// Regression tests for safe controller removal under null/disabled emulated-controller,
// uninitialized panel, missing client-object, invalid selection, and concurrent polling states.

#include "WindowSystem.h"
#include "gui/wxgui/input/InputSettingsControllerOps.h"
#include "input/InputManager.h"
#include "input/api/Controller.h"
#include "input/emulated/EmulatedController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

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

InputManager::InputManager() = default;
InputManager::~InputManager() = default;
glm::ivec2 InputManager::get_mouse_position(bool) const { return {0, 0}; }
std::optional<glm::ivec2> InputManager::get_left_down_mouse_info(bool* is_pad)
{
	if (is_pad)
		*is_pad = false;
	return std::nullopt;
}
std::optional<glm::ivec2> InputManager::get_right_down_mouse_info(bool* is_pad)
{
	if (is_pad)
		*is_pad = false;
	return std::nullopt;
}

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL [%d]: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(expr) Check((expr), #expr, __LINE__)

	class MockController final : public ControllerBase
	{
	public:
		MockController(std::string_view uuid, std::string_view displayName)
			: ControllerBase(uuid, displayName)
		{
		}

		std::string_view api_name() const override { return "SDLController"; }
		InputAPI::Type api() const override { return InputAPI::SDLController; }
		bool is_connected() override { return m_connected.load(std::memory_order_relaxed); }
		bool connect() override
		{
			m_connected.store(true, std::memory_order_relaxed);
			return true;
		}
		ControllerState raw_state() override { return {}; }
		std::string get_button_name(uint64 button) const override
		{
			return "Btn" + std::to_string(button);
		}

	private:
		std::atomic<bool> m_connected{false};
	};

	struct MockPanel
	{
		int loadCount = 0;
		int resetColoursCount = 0;
		EmulatedControllerPtr lastLoaded;
	};

	void TestRemoveWhenEmulatedControllerDisabled()
	{
		EmulatedControllerPtr nullEmulated{};
		std::array<MockPanel*, EmulatedController::Type::MAX> panels{};
		MockPanel vpadPanel{};
		panels[EmulatedController::Type::VPAD] = &vpadPanel;

		auto ctrl0 = std::make_shared<MockController>("dev-0", "Switch Pro");
		auto ctrl1 = std::make_shared<MockController>("dev-1", "Keyboard");
		std::vector<ControllerPtr> items{ctrl0, ctrl1};

		int syncCalls = 0;
		int updateCalls = 0;
		int selectedIdx = 1;

		const bool handled = InputSettingsControllerOps::ExecuteControllerRemoval(
			nullEmulated,
			panels,
			items[selectedIdx],
			selectedIdx,
			static_cast<int>(items.size()),
			[&]() { ++syncCalls; },
			[](MockPanel* p, const EmulatedControllerPtr& ec) {
				++p->loadCount;
				p->lastLoaded = ec;
			},
			[](MockPanel* p) { ++p->resetColoursCount; },
			[&](int idx) { items.erase(items.begin() + idx); },
			[&](int idx) { selectedIdx = idx; },
			[&]() { ++updateCalls; });

		CHECK(handled);
		CHECK(items.size() == 1);
		CHECK(items[0] == ctrl0);
		CHECK(selectedIdx == 0);
		CHECK(syncCalls == 0);
		CHECK(vpadPanel.loadCount == 0);
		CHECK(vpadPanel.resetColoursCount == 0);
		CHECK(updateCalls == 1);

		// Remove final remaining staged controller while still Disabled.
		int finalSelectCalls = 0;
		const bool handled2 = InputSettingsControllerOps::ExecuteControllerRemoval(
			nullEmulated,
			panels,
			items[0],
			0,
			static_cast<int>(items.size()),
			[&]() { ++syncCalls; },
			[](MockPanel* p, const EmulatedControllerPtr&) { ++p->loadCount; },
			[](MockPanel* p) { ++p->resetColoursCount; },
			[&](int idx) { items.erase(items.begin() + idx); },
			[&](int) { ++finalSelectCalls; },
			[&]() { ++updateCalls; });

		CHECK(handled2);
		CHECK(items.empty());
		CHECK(finalSelectCalls == 0);
		CHECK(syncCalls == 0);
		CHECK(vpadPanel.loadCount == 0);
		CHECK(vpadPanel.resetColoursCount == 0);
		CHECK(updateCalls == 2);
	}

	void TestRemoveWhenPanelUninitialized()
	{
		auto ec = std::make_shared<ProController>(0);
		auto ctrl = std::make_shared<MockController>("dev-pro", "Switch Pro");
		ec->add_controller(ctrl, false);
		ec->set_mapping(1, ctrl, 10);

		// Panel array has nullptr for ProController type.
		std::array<MockPanel*, EmulatedController::Type::MAX> panels{};
		std::vector<ControllerPtr> items{ctrl};
		int syncCalls = 0;
		int loadCalls = 0;
		int resetCalls = 0;
		int updateCalls = 0;

		const bool handled = InputSettingsControllerOps::ExecuteControllerRemoval(
			ec,
			panels,
			ctrl,
			0,
			1,
			[&]() { ++syncCalls; },
			[&](MockPanel*, const EmulatedControllerPtr&) { ++loadCalls; },
			[&](MockPanel*) { ++resetCalls; },
			[&](int idx) { items.erase(items.begin() + idx); },
			[&](int) {},
			[&]() { ++updateCalls; });

		CHECK(handled);
		CHECK(ec->get_controllers_snapshot().empty());
		CHECK(ec->get_mapping_controller(1) == nullptr);
		CHECK(items.empty());
		CHECK(syncCalls == 1);
		CHECK(loadCalls == 0);
		CHECK(resetCalls == 0);
		CHECK(updateCalls == 1);
	}

	void TestRemoveWithNullClientPayloadAndInvalidSelection()
	{
		auto ec = std::make_shared<VPADController>(0);
		auto ctrl = std::make_shared<MockController>("dev-a", "Pad A");
		ec->add_controller(ctrl, false);

		MockPanel vpadPanel{};
		std::array<MockPanel*, EmulatedController::Type::MAX> panels{};
		panels[EmulatedController::Type::VPAD] = &vpadPanel;

		int syncCalls = 0;
		int deleteCalls = 0;
		int updateCalls = 0;

		// Invalid selection (-1 / out-of-range) must be a strict no-op.
		CHECK(!InputSettingsControllerOps::ExecuteControllerRemoval(
			ec, panels, ctrl, -1, 1,
			[&]() { ++syncCalls; },
			[](MockPanel* p, const EmulatedControllerPtr&) { ++p->loadCount; },
			[](MockPanel* p) { ++p->resetColoursCount; },
			[&](int) { ++deleteCalls; },
			[](int) {},
			[&]() { ++updateCalls; }));
		CHECK(!InputSettingsControllerOps::ExecuteControllerRemoval(
			ec, panels, ctrl, 1, 1,
			[&]() { ++syncCalls; },
			[](MockPanel* p, const EmulatedControllerPtr&) { ++p->loadCount; },
			[](MockPanel* p) { ++p->resetColoursCount; },
			[&](int) { ++deleteCalls; },
			[](int) {},
			[&]() { ++updateCalls; }));
		CHECK(syncCalls == 0 && deleteCalls == 0 && updateCalls == 0);

		// Null ControllerPtr payload in combobox item still resets colours and deletes row safely.
		ControllerPtr nullSelected{};
		CHECK(InputSettingsControllerOps::ExecuteControllerRemoval(
			ec, panels, nullSelected, 0, 1,
			[&]() { ++syncCalls; },
			[](MockPanel* p, const EmulatedControllerPtr&) { ++p->loadCount; },
			[](MockPanel* p) { ++p->resetColoursCount; },
			[&](int) { ++deleteCalls; },
			[](int) {},
			[&]() { ++updateCalls; }));
		CHECK(syncCalls == 0);
		CHECK(vpadPanel.loadCount == 0);
		CHECK(vpadPanel.resetColoursCount == 1);
		CHECK(deleteCalls == 1);
		CHECK(updateCalls == 1);
		CHECK(ec->get_controllers_snapshot().size() == 1);
	}

	void TestEmulatedControllerNullAndMappingCleanup()
	{
		auto ec = std::make_shared<ProController>(0);

		// Null add/remove must never crash or insert null pointers.
		ec->add_controller(nullptr, true);
		CHECK(ec->get_controllers_snapshot().empty());
		ec->remove_controller(nullptr);

		auto ctrlA = std::make_shared<MockController>("uuid-a", "Pad A");
		auto ctrlB = std::make_shared<MockController>("uuid-b", "Pad B");
		{
			auto transient = std::make_shared<MockController>("uuid-gone", "Gone Pad");
			ec->set_mapping(99, transient, 5);
		}
		ec->add_controller(ctrlA, false);
		ec->add_controller(ctrlB, false);
		ec->set_mapping(1, ctrlA, 10);
		ec->set_mapping(2, ctrlB, 20);

		// Removing ctrlA erases ctrlA's mappings and prunes expired weak_ptr mappings, keeping ctrlB intact.
		ec->remove_controller(ctrlA);
		const auto remaining = ec->get_controllers_snapshot();
		CHECK(remaining.size() == 1 && remaining[0] == ctrlB);
		CHECK(ec->get_mapping_controller(1) == nullptr);
		CHECK(ec->get_mapping_controller(2) == ctrlB);
		CHECK(ec->get_mapping_controller(99) == nullptr);
	}

	void TestConcurrentRemoveAndPollStress()
	{
		auto ec = std::make_shared<ProController>(0);
		std::atomic<bool> stop{false};

		std::thread poller([&]() {
			while (!stop.load(std::memory_order_relaxed))
			{
				ec->controllers_update_states();
				(void)ec->is_mapping_down(1);
				auto snap = ec->get_controllers_snapshot();
				for (const auto& c : snap)
					CHECK(c != nullptr);
			}
		});

		for (int i = 0; i < 400; ++i)
		{
			auto ctrl = std::make_shared<MockController>("uuid-" + std::to_string(i), "Stress Pad");
			ec->add_controller(ctrl, false);
			ec->set_mapping(1, ctrl, 3);
			ec->remove_controller(ctrl);
			ec->add_controller(nullptr, false);
			ec->remove_controller(nullptr);
		}

		stop.store(true, std::memory_order_relaxed);
		poller.join();
		CHECK(ec->get_controllers_snapshot().empty());
	}

	void TestResolveActivePanelBounds()
	{
		MockPanel p0{};
		MockPanel p1{};
		std::array<MockPanel*, EmulatedController::Type::MAX> panels{};
		panels[EmulatedController::Type::VPAD] = &p0;
		panels[EmulatedController::Type::Pro] = &p1;

		CHECK(InputSettingsControllerOps::ResolveActivePanel(panels, EmulatedControllerPtr{}) == nullptr);
		CHECK(InputSettingsControllerOps::ResolveActivePanel(panels, std::make_shared<VPADController>(0)) == &p0);
		CHECK(InputSettingsControllerOps::ResolveActivePanel(panels, std::make_shared<ProController>(1)) == &p1);
	}

	// Regression for #584: when a user previously opened a Wiimote panel (so panels[Wiimote] is
	// cached non-null) and later refreshes InputSettings2 while Pro/VPAD is active, ONLY the
	// matching shown panel may receive load_controller (never hidden panels of other types).
	void TestRefreshShownPanelSkipsMismatchedHiddenPanels()
	{
		MockPanel vpadPanel{};
		MockPanel proPanel{};
		MockPanel wiimotePanel{};
		std::array<MockPanel*, EmulatedController::Type::MAX> panels{};
		panels[EmulatedController::Type::VPAD] = &vpadPanel;
		panels[EmulatedController::Type::Pro] = &proPanel;
		panels[EmulatedController::Type::Wiimote] = &wiimotePanel;

		auto pro = std::make_shared<ProController>(0);
		const bool refreshed = InputSettingsControllerOps::RefreshShownPanelForController(
			panels,
			pro,
			EmulatedController::Type::Pro,
			[](MockPanel* p, const EmulatedControllerPtr& ec) {
				++p->loadCount;
				p->lastLoaded = ec;
			});

		CHECK(refreshed);
		CHECK(proPanel.loadCount == 1);
		CHECK(proPanel.lastLoaded == pro);
		CHECK(wiimotePanel.loadCount == 0);
		CHECK(vpadPanel.loadCount == 0);

		// Mismatched activeApi or null controller must be a clean no-op across all panels.
		CHECK(!InputSettingsControllerOps::RefreshShownPanelForController(
			panels, pro, EmulatedController::Type::Wiimote,
			[](MockPanel* p, const EmulatedControllerPtr&) { ++p->loadCount; }));
		CHECK(!InputSettingsControllerOps::RefreshShownPanelForController(
			panels, EmulatedControllerPtr{}, EmulatedController::Type::Pro,
			[](MockPanel* p, const EmulatedControllerPtr&) { ++p->loadCount; }));
		CHECK(proPanel.loadCount == 1);
		CHECK(wiimotePanel.loadCount == 0);
		CHECK(vpadPanel.loadCount == 0);
	}
}

int main()
{
	TestRemoveWhenEmulatedControllerDisabled();
	TestRemoveWhenPanelUninitialized();
	TestRemoveWithNullClientPayloadAndInvalidSelection();
	TestEmulatedControllerNullAndMappingCleanup();
	TestConcurrentRemoveAndPollStress();
	TestResolveActivePanelBounds();
	TestRefreshShownPanelSkipsMismatchedHiddenPanels();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuInputControllerRemovalTest FAILED (%d failure(s))\n", g_failures);
		return 1;
	}
	std::printf("CemuInputControllerRemovalTest PASSED (all 7 suites)\n");
	return 0;
}
