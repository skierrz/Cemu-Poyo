#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <string>
#include <vector>

namespace WiimoteScanPolicy
{
	inline constexpr uint16_t kWiimoteVendorId = 0x057Eu;
	inline constexpr uint16_t kWiimoteProductId = 0x0306u;
	inline constexpr uint16_t kWiimoteMotionPlusProductId = 0x0330u;
	inline constexpr const wchar_t* kProControllerProductName = L"Nintendo RVL-CNT-01-UC";

	// Returns true when a hidapi enumeration entry must be skipped before calling SDL_hid_open_path:
	// - Non-Wiimote product IDs
	// - Wii U Pro Controller (shares PID 0x0330 with MotionPlus Wiimote; guards null product_string!)
	// - Null/empty device path
	// - Device path already open in active m_wiimotes / pending queue (prevents 2s duplicate HID opens)
	inline bool ShouldSkipHidapiWiimoteEnumeration(
		uint16_t productId,
		const wchar_t* productString,
		const char* path,
		const std::vector<std::string>& alreadyOpenPaths) noexcept
	{
		if (productId != kWiimoteProductId && productId != kWiimoteMotionPlusProductId)
			return true;
		if (productString != nullptr && std::wcscmp(productString, kProControllerProductName) == 0)
			return true;
		if (path == nullptr || path[0] == '\0')
			return true;
		for (const auto& openPath : alreadyOpenPaths)
		{
			if (openPath == path)
				return true;
		}
		return false;
	}

	// SCAN_UNTIL_CONNECTED policy: pause background 2s Wiimote scanning once every configured
	// Wiimote slot is connected; resume immediately when any configured slot disconnects or
	// controller configuration changes.
	inline constexpr bool ShouldWiimoteScanContinue(
		uint32_t configuredSlotMask,
		uint32_t connectedSlotMask) noexcept
	{
		return (configuredSlotMask & ~connectedSlotMask) != 0u;
	}

	struct WiimoteSlotMatch
	{
		bool isDuplicate = false;
		ptrdiff_t lowestReplaceableIndex = -1;
	};

	// Checks whether `candidate` is already connected in `slots` and finds the lowest free
	// slot index BEFORE sending any BT kStatusRequest probe packet to `candidate`.
	template <typename SlotRange, typename Candidate, typename GetDeviceFn, typename EqualsFn>
	inline WiimoteSlotMatch FindWiimoteSlotBeforeProbe(
		const SlotRange& slots,
		const Candidate& candidate,
		GetDeviceFn&& getDevice,
		EqualsFn&& equalsFn)
	{
		WiimoteSlotMatch result{};
		for (ptrdiff_t i = static_cast<ptrdiff_t>(slots.size()) - 1; i >= 0; --i)
		{
			const auto& existing = getDevice(slots[static_cast<size_t>(i)]);
			if (existing)
			{
				if (equalsFn(*existing, candidate))
				{
					result.isDuplicate = true;
					return result;
				}
				continue;
			}
			result.lowestReplaceableIndex = i;
		}
		return result;
	}
} // namespace WiimoteScanPolicy
