#include "input/api/SDL/SDLGuidMatch.h"

#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, expr);
			++g_failures;
		}
	}

#define CHECK(expr) Check((expr), #expr, __LINE__)

	uint8_t HexNibble(char c)
	{
		if (c >= '0' && c <= '9')
			return static_cast<uint8_t>(c - '0');
		if (c >= 'a' && c <= 'f')
			return static_cast<uint8_t>(10 + (c - 'a'));
		if (c >= 'A' && c <= 'F')
			return static_cast<uint8_t>(10 + (c - 'A'));
		std::abort();
	}

	SDL_GUID ParseHexGuid(std::string_view hex)
	{
		if (hex.size() != 32)
			std::abort();
		SDL_GUID guid{};
		for (size_t i = 0; i < 16; ++i)
		{
			guid.data[i] = static_cast<uint8_t>((HexNibble(hex[i * 2]) << 4u) | HexNibble(hex[i * 2 + 1]));
		}
		return guid;
	}

	void TestExactMatchPriorityOverFallback()
	{
		// SDL2 Switch Pro (crc16=0x0000) vs SDL3 Switch Pro (crc16=0xb8c9)
		const SDL_GUID sdl2_pro = ParseHexGuid("030000007e0500000920000000006800");
		const SDL_GUID sdl3_pro = ParseHexGuid("0300b8c97e0500000920000000006800");
		const std::vector<SDL_GUID> connected = {sdl2_pro, sdl3_pro};

		bool used_fallback = true;
		// Even though slot 0 shares VID/PID, slot 1 is an exact 16-byte match and must win.
		const int idx = SDLGuidMatch::MatchGamepadIndex(0, sdl3_pro, connected, &used_fallback);
		CHECK(idx == 1);
		CHECK(!used_fallback);

		// When an exact match exists at index 0, requesting index 1 must NOT cross-match a different GUID.
		const int idx_missing = SDLGuidMatch::MatchGamepadIndex(1, sdl3_pro, connected, &used_fallback);
		CHECK(idx_missing == -1);
		CHECK(!used_fallback);
	}

	void TestLegacySdl2SwitchProXboxDualShockFallback()
	{
		const SDL_GUID sdl3_switch_pro = ParseHexGuid("0300b8c97e0500000920000000006800");
		const SDL_GUID sdl3_xbox = ParseHexGuid("03004a125e0400008e02000000007200");
		const SDL_GUID sdl3_ds4 = ParseHexGuid("03009a1b4c050000c405000000006800");
		const std::vector<SDL_GUID> connected = {sdl3_xbox, sdl3_switch_pro, sdl3_ds4};

		// Legacy Cemu 1.25.2 / SDL2 Switch Pro (HIDAPI + non-HIDAPI driver bytes)
		{
			const SDL_GUID legacy_pro_hid = ParseHexGuid("030000007e0500000920000000006800");
			const SDL_GUID legacy_pro_old = ParseHexGuid("030000007e0500000920000001000000");
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, legacy_pro_hid, connected, &used_fallback) == 1);
			CHECK(used_fallback);
			used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, legacy_pro_old, connected, &used_fallback) == 1);
			CHECK(used_fallback);
		}

		// Legacy SDL2 Xbox 360/One XInput GUID
		{
			const SDL_GUID legacy_xbox = ParseHexGuid("030000005e0400008e02000000007801");
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, legacy_xbox, connected, &used_fallback) == 0);
			CHECK(used_fallback);
		}

		// Legacy SDL2 DualShock 4 GUID
		{
			const SDL_GUID legacy_ds4 = ParseHexGuid("030000004c050000c405000000006800");
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, legacy_ds4, connected, &used_fallback) == 2);
			CHECK(used_fallback);
		}
	}

	void TestGuidIndexDisambiguationForIdenticalControllers()
	{
		const SDL_GUID sdl3_xbox = ParseHexGuid("03004a125e0400008e02000000007200");
		const SDL_GUID sdl3_pro_a = ParseHexGuid("0300b8c97e0500000920000000006800");
		const SDL_GUID sdl3_pro_b = ParseHexGuid("0300b8c97e0500000920000000006800");
		const std::vector<SDL_GUID> connected = {sdl3_xbox, sdl3_pro_a, sdl3_pro_b};

		const SDL_GUID legacy_pro = ParseHexGuid("030000007e0500000920000000006800");
		bool used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, legacy_pro, connected, &used_fallback) == 1);
		CHECK(used_fallback);

		used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(1, legacy_pro, connected, &used_fallback) == 2);
		CHECK(used_fallback);

		used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(2, legacy_pro, connected, &used_fallback) == -1);
		CHECK(!used_fallback);
	}

	void TestBusTypeMatchingRules()
	{
		const SDL_GUID usb_sdl3 = ParseHexGuid("0300b8c97e0500000920000000006800");
		const SDL_GUID bt_sdl3 = ParseHexGuid("0500b8c97e0500000920000000006800");
		const SDL_GUID i2c_sdl3 = ParseHexGuid("1800b8c97e0500000920000000006800");
		const SDL_GUID usb_sdl2 = ParseHexGuid("030000007e0500000920000000006800");
		const SDL_GUID bt_sdl2 = ParseHexGuid("050000007e0500000920000000006800");
		const SDL_GUID usb_sdl3_other = ParseHexGuid("030011227e0500000920000000006800");
		const SDL_GUID unknown_bus_sdl2 = ParseHexGuid("000000007e0500000920000000006800");

		// Legacy Cemu 1.25.2 / SDL2 Switch Pro (crc16=0, bus=0x03 USB) matches SDL3 Bluetooth (bus=0x05)
		// when no USB Switch Pro is connected.
		bool used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, usb_sdl2, std::vector<SDL_GUID>{bt_sdl3}, &used_fallback) == 0);
		CHECK(used_fallback);

		// When both BT (slot 0) and USB (slot 1) are connected, same-bus (USB) is strictly preferred.
		used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, usb_sdl2, std::vector<SDL_GUID>{bt_sdl3, usb_sdl3}, &used_fallback) == 1);
		CHECK(used_fallback);
		// And requesting guid_index=1 does not spill into cross-bus when a same-bus candidate existed.
		used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(1, usb_sdl2, std::vector<SDL_GUID>{bt_sdl3, usb_sdl3}, &used_fallback) == -1);
		CHECK(!used_fallback);

		// Legacy SDL2 Bluetooth (crc16=0, bus=0x05) also falls back to USB (0x03) if no BT device exists.
		used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, bt_sdl2, std::vector<SDL_GUID>{usb_sdl3}, &used_fallback) == 0);
		CHECK(used_fallback);

		// Non-legacy SDL3 profile (crc16 != 0) keeps strict bus matching and rejects USB <-> BT mismatch.
		used_fallback = false;
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, usb_sdl3_other, std::vector<SDL_GUID>{bt_sdl3}, &used_fallback) == -1);
		CHECK(!used_fallback);

		// Unrelated buses (e.g. 0x18 I2C) are never cross-bus matched even for legacy crc16=0 profiles.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, usb_sdl2, std::vector<SDL_GUID>{i2c_sdl3}) == -1);

		// Unknown bus (0) is allowed to match USB connected device.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, unknown_bus_sdl2, std::vector<SDL_GUID>{usb_sdl3}) == 0);
	}

	void TestVirtualGuidsRejectedFromFallback()
	{
		// SDL3 virtual joystick GUID: bus=0x00FF, crc16=0, VID/PID=057e:2009, driver_signature='v' (0x76)
		const SDL_GUID virt_a = ParseHexGuid("ff0000007e0500000920000000007600");
		const SDL_GUID virt_b = ParseHexGuid("ff0011227e0500000920000000007600");
		// bus=0x00FF even without 'v' signature
		const SDL_GUID virt_bus_only = ParseHexGuid("ff0000007e0500000920000000000000");
		// driver_signature='v' even with bus=0x0003
		const SDL_GUID virt_sig_only = ParseHexGuid("030000007e0500000920000000007600");
		// Real hardware & unknown-bus targets
		const SDL_GUID real_usb = ParseHexGuid("0300b8c97e0500000920000000006800");
		const SDL_GUID unknown_bus = ParseHexGuid("000000007e0500000920000000006800");

		CHECK(SDLGuidMatch::ParseGuidInfo(virt_a).is_virtual);
		CHECK(SDLGuidMatch::ParseGuidInfo(virt_bus_only).is_virtual);
		CHECK(SDLGuidMatch::ParseGuidInfo(virt_sig_only).is_virtual);
		CHECK(!SDLGuidMatch::ParseGuidInfo(real_usb).is_virtual);

		// Virtual GUIDs must NEVER fallback-match each other or real devices.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, virt_a, std::vector<SDL_GUID>{virt_b}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, virt_a, std::vector<SDL_GUID>{real_usb}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, virt_bus_only, std::vector<SDL_GUID>{real_usb}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, virt_sig_only, std::vector<SDL_GUID>{real_usb}) == -1);

		// Real or unknown-bus profiles must NEVER fallback-match virtual devices.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, unknown_bus, std::vector<SDL_GUID>{virt_a}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, unknown_bus, std::vector<SDL_GUID>{virt_bus_only}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, unknown_bus, std::vector<SDL_GUID>{virt_sig_only}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, real_usb, std::vector<SDL_GUID>{virt_sig_only}) == -1);

		// Exact 16-byte match on a virtual GUID still succeeds.
		bool used_fallback = true;
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, virt_a, std::vector<SDL_GUID>{virt_a}, &used_fallback) == 0);
		CHECK(!used_fallback);
	}

	void TestCrossProfileExactMatchNotHijacked()
	{
		const SDL_GUID p1_legacy_pro = ParseHexGuid("030000007e0500000920000000006800");
		const SDL_GUID p1_unplugged_sdl3 = ParseHexGuid("030011227e0500000920000000006800");
		const SDL_GUID p2_exact_sdl3 = ParseHexGuid("0300b8c97e0500000920000000006800");
		const SDL_GUID other_usb_sdl3 = ParseHexGuid("0300dddd7e0500000920000000006800");
		const SDL_GUID other_bt_sdl3 = ParseHexGuid("0500eeee7e0500000920000000006800");

		// Repro 1: Only P2's exact-matched controller is plugged in. P1 fallback must NOT hijack slot 0.
		{
			const std::vector<SDL_GUID> connected = {p2_exact_sdl3};
			const std::vector<SDL_GUID> configured = {p1_legacy_pro, p2_exact_sdl3};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, p1_legacy_pro, connected, &used_fallback, configured) == -1);
			CHECK(!used_fallback);
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, p2_exact_sdl3, connected, &used_fallback, configured) == 0);
			CHECK(!used_fallback);
		}

		// Repro 2: Unplugged same-VID/PID SDL3 profile also must NOT hijack P2's exact-matched slot 0.
		{
			const std::vector<SDL_GUID> connected = {p2_exact_sdl3};
			const std::vector<SDL_GUID> configured = {p1_unplugged_sdl3, p2_exact_sdl3};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, p1_unplugged_sdl3, connected, &used_fallback, configured) == -1);
			CHECK(!used_fallback);
		}

		// Repro 3: Two same-VID/PID controllers plugged in ([P2's exact, another]).
		// P1 skips P2's reserved slot 0 and claims slot 1 cleanly; P2 takes slot 0.
		{
			const std::vector<SDL_GUID> connected = {p2_exact_sdl3, other_usb_sdl3};
			const std::vector<SDL_GUID> configured = {p1_legacy_pro, p2_exact_sdl3};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, p1_legacy_pro, connected, &used_fallback, configured) == 1);
			CHECK(used_fallback);
			used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, p2_exact_sdl3, connected, &used_fallback, configured) == 0);
			CHECK(!used_fallback);
		}

		// Repro 4: Cross-bus fallback also skips P2's reserved USB slot 0 and matches unowned BT slot 1.
		{
			const std::vector<SDL_GUID> connected = {p2_exact_sdl3, other_bt_sdl3};
			const std::vector<SDL_GUID> configured = {p1_legacy_pro, p2_exact_sdl3};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, p1_legacy_pro, connected, &used_fallback, configured) == 1);
			CHECK(used_fallback);
		}
	}

	void TestSameSlotReplacementClearsOldGuidBeforeConnect()
	{
		const SDL_GUID old_slot_sdl3 = ParseHexGuid("0300b8c97e0500000920000000006800");
		const SDL_GUID new_slot_sdl2 = ParseHexGuid("030000007e0500000920000000006800");
		const std::vector<SDL_GUID> connected = {old_slot_sdl3};

		// Before the replaced slot's old SDL3 GUID is cleared from configured_guids,
		// the newly loaded legacy SDL2 GUID would self-block on its own slot.
		{
			const std::vector<SDL_GUID> stale_configured = {old_slot_sdl3};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, new_slot_sdl2, connected, &used_fallback, stale_configured) == -1);
			CHECK(!used_fallback);
		}

		// Once set_controller() swaps the slot and syncs configured_guids before connect(),
		// the old SDL3 GUID is gone and the legacy SDL2 profile connects cleanly to slot 0.
		{
			const std::vector<SDL_GUID> replaced_configured = {new_slot_sdl2};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, new_slot_sdl2, connected, &used_fallback, replaced_configured) == 0);
			CHECK(used_fallback);
		}

		// Removing another slot's exact SDL3 controller and syncing configured_guids
		// immediately releases slot 0 for a waiting legacy SDL2 profile.
		{
			const std::vector<SDL_GUID> before_remove = {new_slot_sdl2, old_slot_sdl3};
			const std::vector<SDL_GUID> after_remove = {new_slot_sdl2};
			bool used_fallback = false;
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, new_slot_sdl2, connected, &used_fallback, before_remove) == -1);
			CHECK(!used_fallback);
			CHECK(SDLGuidMatch::MatchGamepadIndex(0, new_slot_sdl2, connected, &used_fallback, after_remove) == 0);
			CHECK(used_fallback);
		}
	}

	void TestZeroVidPidAndNonStandardGuidsRejectedForFallback()
	{
		const SDL_GUID zero_both_a = ParseHexGuid("03000000000000000000000000000000");
		const SDL_GUID zero_both_b = ParseHexGuid("03001122000000000000000000000000");
		const SDL_GUID zero_vid_a = ParseHexGuid("03000000000000000920000000006800");
		const SDL_GUID zero_vid_b = ParseHexGuid("03001122000000000920000000006800");
		const SDL_GUID zero_pid_a = ParseHexGuid("030000007e0500000000000000006800");
		const SDL_GUID zero_pid_b = ParseHexGuid("030011227e0500000000000000006800");
		// Name-encoded GUID where bytes 6..7 != 0 ("xinput\x01" at byte 4)
		const SDL_GUID name_guid_a = ParseHexGuid("0300000078696e707574010000000000");
		const SDL_GUID name_guid_b = ParseHexGuid("0300112278696e707574010000000000");

		CHECK(!SDLGuidMatch::ParseGuidInfo(zero_both_a).has_vid_pid);
		CHECK(!SDLGuidMatch::ParseGuidInfo(zero_vid_a).has_vid_pid);
		CHECK(!SDLGuidMatch::ParseGuidInfo(zero_pid_a).has_vid_pid);
		CHECK(!SDLGuidMatch::ParseGuidInfo(name_guid_a).has_vid_pid);

		CHECK(SDLGuidMatch::MatchGamepadIndex(0, zero_both_a, std::vector<SDL_GUID>{zero_both_b}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, zero_vid_a, std::vector<SDL_GUID>{zero_vid_b}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, zero_pid_a, std::vector<SDL_GUID>{zero_pid_b}) == -1);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, name_guid_a, std::vector<SDL_GUID>{name_guid_b}) == -1);

		// Exact 16-byte match still works even when VID/PID is zero or name-encoded.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, zero_both_a, std::vector<SDL_GUID>{zero_both_a}) == 0);
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, name_guid_a, std::vector<SDL_GUID>{name_guid_a}) == 0);
	}
} // namespace

int main()
{
	TestExactMatchPriorityOverFallback();
	TestLegacySdl2SwitchProXboxDualShockFallback();
	TestGuidIndexDisambiguationForIdenticalControllers();
	TestBusTypeMatchingRules();
	TestVirtualGuidsRejectedFromFallback();
	TestCrossProfileExactMatchNotHijacked();
	TestSameSlotReplacementClearsOldGuidBeforeConnect();
	TestZeroVidPidAndNonStandardGuidsRejectedForFallback();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuSDLGuidMatchTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuSDLGuidMatchTest: all checks passed\n");
	return 0;
}
