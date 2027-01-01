#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <string>

namespace SDLButtonPolicy
{
	// Dedicated non-overlapping button ID range for raw SDL joystick buttons that SDL's
	// gamepad mapping leaves unnamed (e.g. B0XX / Rectangle / GP2040-CE extra buttons or
	// Linux evdev BTN_C / BTN_Z). Matches Emissary-Dragoon's 0x20000 | idx encoding and
	// sits strictly above Controller.h's kButtonMAX so it never collides with axes/triggers.
	inline constexpr uint32_t kRawJoystickButtonBase = 0x20000u;
	inline constexpr uint32_t kMaxRawJoystickButtons = 64u;

	inline constexpr uint32_t EncodeRawJoystickButton(uint32_t joyButtonIndex) noexcept
	{
		return kRawJoystickButtonBase | (joyButtonIndex & (kMaxRawJoystickButtons - 1u));
	}

	inline constexpr bool IsRawJoystickButton(uint64_t buttonId) noexcept
	{
		return buttonId >= kRawJoystickButtonBase &&
		       buttonId < (static_cast<uint64_t>(kRawJoystickButtonBase) + kMaxRawJoystickButtons);
	}

	inline constexpr uint32_t DecodeRawJoystickButton(uint64_t buttonId) noexcept
	{
		return IsRawJoystickButton(buttonId)
			? static_cast<uint32_t>(buttonId - kRawJoystickButtonBase)
			: 0u;
	}

	inline std::string FormatRawJoystickButtonName(uint64_t buttonId)
	{
		return fmt::format("Button {}", DecodeRawJoystickButton(buttonId));
	}

	// Returns a 64-bit bitmask of raw joystick button indices [0, min(numJoyButtons, 64))
	// that are NOT already bound by SDL's gamepad mapping.
	inline constexpr uint64_t ComputeUnmappedJoystickButtonMask(
		int numJoyButtons,
		const int* mappedJoyButtonIndices,
		size_t mappedCount) noexcept
	{
		if (numJoyButtons <= 0)
			return 0ull;
		const uint32_t count = static_cast<uint32_t>(
			std::min<int>(numJoyButtons, static_cast<int>(kMaxRawJoystickButtons)));
		uint64_t mask = (count >= 64u) ? ~0ull : ((1ull << count) - 1ull);
		if (mappedJoyButtonIndices != nullptr)
		{
			for (size_t i = 0; i < mappedCount; ++i)
			{
				const int idx = mappedJoyButtonIndices[i];
				if (idx >= 0 && static_cast<uint32_t>(idx) < count)
					mask &= ~(1ull << static_cast<uint32_t>(idx));
			}
		}
		return mask;
	}
} // namespace SDLButtonPolicy
