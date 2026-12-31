#pragma once

#include "Cafe/Online/Smash4/Smash4Online.h"
#include "util/math/vector2.h"

namespace Smash4Online
{
	// Paste raw clipboard text into the active keypad prompt (sanitized per prompt kind;
	// empty sanitized text leaves existing buffer intact and sets an error message).
	void KeypadPasteText(const char* raw);
	// Show a transient top-center status toast (rendered by RenderRoomRulesToast).
	void SetRoomRulesToast(const std::string& text, int durationSecs = 2);
	// Toggle the multi-mod CSS "Only this mod" flag (persisted atomically to search-games.json).
	void ToggleCssMultiModOnlyThis();
}

namespace Smash4OverlayUi
{
	void Render(const Smash4Online::OverlayHudState& s4, const Vector2f& windowSize, float fontSize);
	// Vertical clearance (px) reserved at the bottom-right corner by any active frameless
	// peer-wait OSD so Cemu-native shader/system notifications stack cleanly above it.
	float GetBottomRightReservedHeightPx() noexcept;
}
