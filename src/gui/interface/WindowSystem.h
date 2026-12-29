#pragma once

#include "input/api/ControllerState.h"
#include "gui/interface/EscHotkeyGuard.h"

namespace WindowSystem
{
	struct WindowHandleInfo
	{
		enum class Backend
		{
			X11,
			Wayland,
			Cocoa,
			Windows,
		} backend;
		void* display = nullptr;
		void* surface = nullptr;
	};

	enum struct PlatformKeyCodes : uint32
	{
		LCONTROL,
		RCONTROL,
		TAB,
		ESCAPE,
	};

	struct WindowInfo
	{
		std::atomic_bool app_active; // our app is active/has focus

		std::atomic_int32_t width, height;			 // client size of main window
		std::atomic_int32_t phys_width, phys_height; // client size of main window in physical pixels
		std::atomic<double> dpi_scale;

		std::atomic_bool pad_open;							 // if separate pad view is open
		std::atomic_int32_t pad_width, pad_height;			 // client size of pad window
		std::atomic_int32_t phys_pad_width, phys_pad_height; // client size of pad window in physical pixels
		std::atomic<double> pad_dpi_scale;

		std::atomic_bool pad_maximized = false;
		std::atomic_int32_t restored_pad_x = -1, restored_pad_y = -1;
		std::atomic_int32_t restored_pad_width = -1, restored_pad_height = -1;

		std::atomic_bool is_fullscreen;
		std::atomic_bool debugger_focused;
		std::atomic_bool chat_typing{ false };
		std::atomic_bool imgui_want_capture_mouse{ false };
		std::atomic<uint64_t> suppress_esc_hotkey_until_ms{ 0u };

		struct QueuedImGuiKey
		{
			int wxKeyCode = 0;
			bool down = false;
			bool ctrl = false;
			bool shift = false;
			bool alt = false;
		};

		void push_imgui_key(int wxKeyCode, bool down, bool ctrl, bool shift, bool alt)
		{
			const std::lock_guard<std::mutex> lock(imgui_input_mutex);
			if (m_imgui_keys.size() < 256)
				m_imgui_keys.push_back(QueuedImGuiKey{ wxKeyCode, down, ctrl, shift, alt });
		}

		void drain_imgui_keys(std::vector<QueuedImGuiKey>& out)
		{
			const std::lock_guard<std::mutex> lock(imgui_input_mutex);
			out.swap(m_imgui_keys);
			m_imgui_keys.clear();
		}

		void push_imgui_char(uint32_t codepoint)
		{
			const std::lock_guard<std::mutex> lock(imgui_input_mutex);
			if (m_imgui_chars.size() < 256)
				m_imgui_chars.push_back(codepoint);
		}

		void drain_imgui_chars(std::vector<uint32_t>& out)
		{
			const std::lock_guard<std::mutex> lock(imgui_input_mutex);
			out.swap(m_imgui_chars);
			m_imgui_chars.clear();
		}

		void push_imgui_focus(bool focused)
		{
			const std::lock_guard<std::mutex> lock(imgui_input_mutex);
			if (m_imgui_focus_events.size() < 64)
				m_imgui_focus_events.push_back(focused ? 1u : 0u);
		}

		void drain_imgui_focus(std::vector<uint8_t>& out)
		{
			const std::lock_guard<std::mutex> lock(imgui_input_mutex);
			out.swap(m_imgui_focus_events);
			m_imgui_focus_events.clear();
		}

		void set_keystate(uint32 keycode, bool state)
		{
			const std::lock_guard<std::mutex> lock(keycode_mutex);
			m_keydown[keycode] = state;
		}

		bool get_keystate(uint32 keycode)
		{
			const std::lock_guard<std::mutex> lock(keycode_mutex);
			auto result = m_keydown.find(keycode);
			if (result == m_keydown.end())
				return false;
			return result->second;
		}

		void set_keystatesup()
		{
			const std::lock_guard<std::mutex> lock(keycode_mutex);
			std::for_each(m_keydown.begin(), m_keydown.end(), [](std::pair<const uint32, bool>& el) { el.second = false; });
		}

		template<typename fn>
		void iter_keystates(fn f)
		{
			const std::lock_guard<std::mutex> lock(keycode_mutex);
			std::for_each(m_keydown.cbegin(), m_keydown.cend(), f);
		}

		WindowHandleInfo window_main;
		WindowHandleInfo window_pad;

		// canvas
		WindowHandleInfo canvas_main;
		WindowHandleInfo canvas_pad;

	  private:
		std::mutex keycode_mutex;
		std::unordered_map<uint32, bool> m_keydown;
		std::mutex imgui_input_mutex;
		std::vector<QueuedImGuiKey> m_imgui_keys;
		std::vector<uint32_t> m_imgui_chars;
		std::vector<uint8_t> m_imgui_focus_events;
	};

	enum class ErrorCategory
	{
		KEYS_TXT_CREATION = 0,
		GRAPHIC_PACKS = 1,
	};

	void ShowErrorDialog(std::string_view message, std::string_view title, std::optional<ErrorCategory> errorCategory = {});
	inline void ShowErrorDialog(std::string_view message, std::optional<ErrorCategory> errorCategory = {})
	{
		ShowErrorDialog(message, "", errorCategory);
	}

	void Create();

	WindowInfo& GetWindowInfo();

	inline void ExtendEscapeHotkeySuppression(uint64_t windowMs = 450u) noexcept
	{
		ExtendEscapeSuppressionUntil(
			GetWindowInfo().suppress_esc_hotkey_until_ms,
			MonotonicNowMs(),
			windowMs);
	}

	void UpdateWindowTitles(bool isIdle, bool isLoading, double fps);
	void GetWindowSize(int& w, int& h);
	void GetPadWindowSize(int& w, int& h);
	void GetWindowPhysSize(int& w, int& h);
	void GetPadWindowPhysSize(int& w, int& h);
	double GetWindowDPIScale();
	double GetPadDPIScale();
	bool IsPadWindowOpen();
	bool IsKeyDown(uint32 key);
	bool IsKeyDown(PlatformKeyCodes key);
	std::string GetKeyCodeName(uint32 key);

#if !defined(_WIN32)
	// Clipboard for threads other than the main thread, which is the only one that may use wxWidgets' clipboard.
	// Neither call waits for the main thread. The text returned is a copy that the main thread takes when it sees a
	// paste shortcut or a right click in chat, before it passes that input on to ImGui.
	// Windows does not have these: chat uses the Win32 clipboard there, from any thread.
	std::string GetClipboardText();
	void SetClipboardText(std::string_view text);
#endif

	bool InputConfigWindowHasFocus();

	void NotifyGameLoaded();
	void NotifyGameExited();

	void RefreshGameList();

	bool IsFullScreen();

	void CaptureInput(const ControllerState& currentState, const ControllerState& lastState);
}; // namespace WindowSystem
