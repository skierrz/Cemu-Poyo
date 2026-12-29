#pragma once

#include <SDL3/SDL_guid.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace SDLGuidMatch
{
	constexpr uint16_t kSdlHardwareBusVirtual = 0x00FFu;

	struct GuidInfo
	{
		uint16_t bus = 0;
		uint16_t crc16 = 0;
		uint16_t vendor = 0;
		uint16_t product = 0;
		uint16_t version = 0;
		uint8_t driver_signature = 0;
		uint8_t driver_data = 0;
		bool has_vid_pid = false;
	};

	inline uint16_t ReadLe16(const uint8_t* ptr) noexcept
	{
		return static_cast<uint16_t>(ptr[0]) | (static_cast<uint16_t>(ptr[1]) << 8u);
	}

	// Matches SDL3 SDL_GetJoystickGUIDInfo() standard GUID layout:
	// [0..1] bus, [2..3] crc16, [4..5] vendor, [6..7] 0x0000,
	// [8..9] product, [10..11] 0x0000, [12..13] version,
	// [14] driver_signature, [15] driver_data.
	inline GuidInfo ParseGuidInfo(const SDL_GUID& guid) noexcept
	{
		GuidInfo info{};
		const uint16_t bus = ReadLe16(guid.data + 0);
		const uint16_t crc16 = ReadLe16(guid.data + 2);
		const uint16_t vendor = ReadLe16(guid.data + 4);
		const uint16_t pad1 = ReadLe16(guid.data + 6);
		const uint16_t product = ReadLe16(guid.data + 8);
		const uint16_t pad2 = ReadLe16(guid.data + 10);
		const uint16_t version = ReadLe16(guid.data + 12);

		info.bus = bus;
		info.crc16 = crc16;
		info.driver_signature = guid.data[14];
		info.driver_data = guid.data[15];

		const bool is_standard_bus = (bus < 0x20u || bus == kSdlHardwareBusVirtual);
		if (is_standard_bus && pad1 == 0 && pad2 == 0)
		{
			info.vendor = vendor;
			info.product = product;
			info.version = version;
			info.has_vid_pid = (vendor != 0 && product != 0);
		}
		return info;
	}

	// Exact 16-byte memcmp match is strictly primary.
	// Only when no exact match exists and target_guid encodes a valid non-zero VID/PID
	// does this fall back to matching connected SDL3 gamepads with identical VID + PID
	// (and matching bus type when both are non-zero), respecting guid_index.
	inline int MatchGamepadIndex(
		size_t guid_index,
		const SDL_GUID& target_guid,
		std::span<const SDL_GUID> connected_guids,
		bool* out_used_fallback = nullptr) noexcept
	{
		if (out_used_fallback)
			*out_used_fallback = false;

		size_t exact_matches = 0;
		for (size_t i = 0; i < connected_guids.size(); ++i)
		{
			if (std::memcmp(&target_guid, &connected_guids[i], sizeof(SDL_GUID)) == 0)
			{
				if (exact_matches == guid_index)
					return static_cast<int>(i);
				++exact_matches;
			}
		}
		if (exact_matches > 0)
			return -1;

		const GuidInfo target_info = ParseGuidInfo(target_guid);
		if (!target_info.has_vid_pid)
			return -1;

		size_t fallback_matches = 0;
		for (size_t i = 0; i < connected_guids.size(); ++i)
		{
			const GuidInfo cand_info = ParseGuidInfo(connected_guids[i]);
			if (!cand_info.has_vid_pid)
				continue;
			if (cand_info.vendor != target_info.vendor || cand_info.product != target_info.product)
				continue;
			if (target_info.bus != 0 && cand_info.bus != 0 && cand_info.bus != target_info.bus)
				continue;
			if (fallback_matches == guid_index)
			{
				if (out_used_fallback)
					*out_used_fallback = true;
				return static_cast<int>(i);
			}
			++fallback_matches;
		}
		return -1;
	}
} // namespace SDLGuidMatch
