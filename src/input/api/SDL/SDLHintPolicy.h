#pragma once

#include <cstddef>
#include <vector>

namespace SDLHintPolicy
{
	struct HintEntry
	{
		const char* name = nullptr;
		const char* value = nullptr;
		bool overridePriority = false;
	};

	// Builds the authoritative SDL3 joystick/HIDAPI hint table applied before SDL_InitSubSystem.
	// - Uses SDL_HINT_OVERRIDE for the 3 WUP-028 ignore hints and SDL_HINT_HIDAPI_LIBUSB="0"
	//   when native libusb GameCube adapter support is compiled in, preventing env/Steam overrides
	//   from hijacking the native WUP-028 USB interface.
	// - Sets SDL_HINT_JOYSTICK_DIRECTINPUT="0" to avoid hung legacy DirectInput drivers in SDL3
	//   (XInput/WGI/HIDAPI/RawInput remain active) and SDL_HINT_JOYSTICK_THREAD="1" to isolate
	//   joystick enumeration onto SDL's dedicated thread.
	inline std::vector<HintEntry> BuildSdlInitHints(bool nativeGcLibusbEnabled)
	{
		std::vector<HintEntry> hints;
		hints.push_back({ "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1", false });
		hints.push_back({ "SDL_JOYSTICK_ENHANCED_REPORTS", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_PS4", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_PS5", "1", false });
		if (nativeGcLibusbEnabled)
		{
			hints.push_back({ "SDL_JOYSTICK_HIDAPI_GAMECUBE", "0", true });
			hints.push_back({ "SDL_HIDAPI_LIBUSB_GAMECUBE", "0", true });
			hints.push_back({ "SDL_GAMECONTROLLER_IGNORE_DEVICES", "0x057e/0x0337", true });
			hints.push_back({ "SDL_HIDAPI_LIBUSB", "0", true });
		}
		else
		{
			hints.push_back({ "SDL_JOYSTICK_HIDAPI_GAMECUBE", "1", false });
		}
		hints.push_back({ "SDL_JOYSTICK_DIRECTINPUT", "0", true });
		hints.push_back({ "SDL_JOYSTICK_THREAD", "1", true });
		// Keep fullscreen windows visible when another monitor/app takes focus on Windows & Linux.
		hints.push_back({ "SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS", "0", true });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_SWITCH", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_SWITCH2", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_JOY_CONS", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_STADIA", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_STEAM", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_LUNA", "1", false });
		hints.push_back({ "SDL_JOYSTICK_HIDAPI_SINPUT", "1", false });
		return hints;
	}
} // namespace SDLHintPolicy
