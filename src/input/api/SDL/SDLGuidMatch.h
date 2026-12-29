#pragma once

#include <SDL3/SDL_guid.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace SDLGuidMatch
{
	constexpr uint16_t kSdlHardwareBusUsb = 0x0003u;
	constexpr uint16_t kSdlHardwareBusBluetooth = 0x0005u;
	constexpr uint16_t kSdlHardwareBusVirtual = 0x00FFu;
	constexpr uint8_t kSdlVirtualDriverSignature = static_cast<uint8_t>('v');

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
		bool is_virtual = false;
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
		info.is_virtual = (bus == kSdlHardwareBusVirtual || info.driver_signature == kSdlVirtualDriverSignature);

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

	inline bool IsExactMatchedByOtherConfiguredGuid(
		const SDL_GUID& candidate_guid,
		const SDL_GUID& target_guid,
		std::span<const SDL_GUID> configured_guids) noexcept
	{
		for (const auto& cfg_guid : configured_guids)
		{
			if (std::memcmp(&cfg_guid, &target_guid, sizeof(SDL_GUID)) == 0)
				continue;
			if (std::memcmp(&cfg_guid, &candidate_guid, sizeof(SDL_GUID)) == 0)
				return true;
		}
		return false;
	}

	// Exact 16-byte memcmp match is strictly primary.
	// Only when no exact match exists and target_guid encodes a non-virtual, valid non-zero VID/PID
	// does this fall back to matching connected non-virtual SDL3 gamepads with identical VID + PID,
	// skipping any slot reserved by an exact 16-byte match for another configured profile.
	// Same-bus (or unknown bus == 0) candidates are strictly preferred; for legacy SDL2 profiles
	// (crc16 == 0), USB (0x03) <-> Bluetooth (0x05) HIDAPI bus fallback is allowed only when no
	// same-bus candidate exists.
	inline int MatchGamepadIndex(
		size_t guid_index,
		const SDL_GUID& target_guid,
		std::span<const SDL_GUID> connected_guids,
		bool* out_used_fallback = nullptr,
		std::span<const SDL_GUID> configured_guids = {}) noexcept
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
		if (target_info.is_virtual || !target_info.has_vid_pid)
			return -1;

		size_t same_bus_matches = 0;
		for (size_t i = 0; i < connected_guids.size(); ++i)
		{
			const GuidInfo cand_info = ParseGuidInfo(connected_guids[i]);
			if (cand_info.is_virtual || !cand_info.has_vid_pid)
				continue;
			if (cand_info.vendor != target_info.vendor || cand_info.product != target_info.product)
				continue;
			if (target_info.bus != 0 && cand_info.bus != 0 && cand_info.bus != target_info.bus)
				continue;
			if (IsExactMatchedByOtherConfiguredGuid(connected_guids[i], target_guid, configured_guids))
				continue;
			if (same_bus_matches == guid_index)
			{
				if (out_used_fallback)
					*out_used_fallback = true;
				return static_cast<int>(i);
			}
			++same_bus_matches;
		}
		if (same_bus_matches > 0)
			return -1;

		// SDL 2.0.x HIDAPI hardcoded bus=0x03 (USB) even for Bluetooth Switch Pro / Joy-Con / DS4,
		// while SDL3 reports bus=0x05 (Bluetooth). Allow USB <-> BT fallback for legacy crc16==0
		// profiles only when no same-bus candidate is available.
		if (target_info.crc16 == 0 &&
			(target_info.bus == kSdlHardwareBusUsb || target_info.bus == kSdlHardwareBusBluetooth))
		{
			const uint16_t alt_bus =
				(target_info.bus == kSdlHardwareBusUsb) ? kSdlHardwareBusBluetooth : kSdlHardwareBusUsb;
			size_t cross_bus_matches = 0;
			for (size_t i = 0; i < connected_guids.size(); ++i)
			{
				const GuidInfo cand_info = ParseGuidInfo(connected_guids[i]);
				if (cand_info.is_virtual || !cand_info.has_vid_pid)
					continue;
				if (cand_info.vendor != target_info.vendor || cand_info.product != target_info.product)
					continue;
				if (cand_info.bus != alt_bus)
					continue;
				if (IsExactMatchedByOtherConfiguredGuid(connected_guids[i], target_guid, configured_guids))
					continue;
				if (cross_bus_matches == guid_index)
				{
					if (out_used_fallback)
						*out_used_fallback = true;
					return static_cast<int>(i);
				}
				++cross_bus_matches;
			}
		}
		return -1;
	}
} // namespace SDLGuidMatch
