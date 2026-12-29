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
		const SDL_GUID usb_sdl2 = ParseHexGuid("030000007e0500000920000000006800");
		const SDL_GUID unknown_bus_sdl2 = ParseHexGuid("000000007e0500000920000000006800");

		// USB target must not match Bluetooth-only connected device when both buses are non-zero.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, usb_sdl2, std::vector<SDL_GUID>{bt_sdl3}) == -1);
		// Unknown bus (0) is allowed to match USB connected device.
		CHECK(SDLGuidMatch::MatchGamepadIndex(0, unknown_bus_sdl2, std::vector<SDL_GUID>{usb_sdl3}) == 0);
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
	TestZeroVidPidAndNonStandardGuidsRejectedForFallback();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuSDLGuidMatchTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuSDLGuidMatchTest: all checks passed\n");
	return 0;
}
