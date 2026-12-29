#pragma once

#include "util/math/vector2.h"

namespace Smash4ReplayOverlay
{
	// Renders the compact BrawlOnline-restraint bottom playback bar and optional
	// whisper-quiet sync-drift notice during active Cemu-Poyo replay playback.
	void Render(const Vector2f& windowSize, float fontSize);
} // namespace Smash4ReplayOverlay
