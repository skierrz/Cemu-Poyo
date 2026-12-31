#pragma once

// Thin bridge into the shared pure C++20 `smash4_online/room_code_ui.h` header
// (single source of truth shared between Cemu-Poyo Engine #1 and 4glory-jit).

#include "smash4_online/room_code_ui.h"

namespace Smash4Online
{
	using smash4_online::ComputeCssRoomCodeChipLayout;
	using smash4_online::ComputeRoomRulesCodeChipLayout;
	using smash4_online::ComputeTopRightSafeZoneRoomCodeLayout;
	using smash4_online::ResolveRoomCodeDisplayState;
	using smash4_online::RoomCodeChipLayout;
	using smash4_online::RoomCodeDisplayState;
	using smash4_online::RoomCodeRect;
	using smash4_online::RoomCodeSurface;
	using smash4_online::RoomCodeVisibility;
	using smash4_online::SanitizeRoomCodeForCopy;
	using smash4_online::WaitingRoomModeLabelForVisibility;
} // namespace Smash4Online
