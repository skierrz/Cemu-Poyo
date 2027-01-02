#pragma once

#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>

namespace GcUsbIsolationDetail
{
	inline std::string_view TrimAsciiWhitespace(std::string_view raw) noexcept
	{
		while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())))
			raw.remove_prefix(1);
		while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())))
			raw.remove_suffix(1);
		return raw;
	}

	inline bool EqualsAsciiCaseInsensitive(std::string_view a, std::string_view b) noexcept
	{
		if (a.size() != b.size())
			return false;
		for (size_t i = 0; i < a.size(); ++i)
		{
			if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
				return false;
		}
		return true;
	}

	inline bool ContainsAsciiCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept
	{
		if (needle.empty() || haystack.size() < needle.size())
			return false;
		for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
		{
			bool match = true;
			for (size_t j = 0; j < needle.size(); ++j)
			{
				if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
				    std::tolower(static_cast<unsigned char>(needle[j])))
				{
					match = false;
					break;
				}
			}
			if (match)
				return true;
		}
		return false;
	}

	inline bool IsDisabledEnvValue(const char* raw) noexcept
	{
		if (!raw || !raw[0])
			return false;
		const std::string_view token = TrimAsciiWhitespace(raw);
		return EqualsAsciiCaseInsensitive(token, "0") ||
		       EqualsAsciiCaseInsensitive(token, "false") ||
		       EqualsAsciiCaseInsensitive(token, "off");
	}

	inline bool IsEnabledEnvValue(const char* raw) noexcept
	{
		if (!raw || !raw[0])
			return false;
		const std::string_view token = TrimAsciiWhitespace(raw);
		return EqualsAsciiCaseInsensitive(token, "1") ||
		       EqualsAsciiCaseInsensitive(token, "true") ||
		       EqualsAsciiCaseInsensitive(token, "on");
	}
} // namespace GcUsbIsolationDetail

// Pure physical GameCube USB adapter (WinUSB 057E:0337) isolation policy.
// Returns true whenever this Cemu process must skip opening physical USB GameCube
// hardware so secondary processes (replay, spectate, multiview, background clip render,
// playback configure, or isolated tests) never steal exclusive WinUSB ownership from a
// live Play session.
inline bool ShouldDisablePhysicalGcUsb(const char* cemuGcAdapterEnv,
                                       const char* sm4shnetGcUsbEnv,
                                       const char* playbackIsolatedEnv,
                                       const char* renderModeEnv) noexcept
{
	return GcUsbIsolationDetail::IsDisabledEnvValue(cemuGcAdapterEnv) ||
	       GcUsbIsolationDetail::IsDisabledEnvValue(sm4shnetGcUsbEnv) ||
	       GcUsbIsolationDetail::IsEnabledEnvValue(playbackIsolatedEnv) ||
	       GcUsbIsolationDetail::IsEnabledEnvValue(renderModeEnv);
}

inline bool ShouldDisablePhysicalGcUsbFromEnv() noexcept
{
	return ShouldDisablePhysicalGcUsb(
		std::getenv("CEMU_GC_ADAPTER"),
		std::getenv("SM4SHNET_GC_USB"),
		std::getenv("FORGLORY_PLAYBACK_ISOLATED"),
		std::getenv("FORGLORY_RENDER_MODE"));
}

// Normalizes a GameCubeControllerProvider adapter error string (from libusb_strerror)
// into a concise machine-readable code for game-status.json when AdapterStatus::Error
// is active on adapter 0.
inline std::string ClassifyGcAdapterErrorCode(bool isErrorStatus, std::string_view rawError)
{
	if (!isErrorStatus)
		return {};
	const std::string_view trimmed = GcUsbIsolationDetail::TrimAsciiWhitespace(rawError);
	if (trimmed.empty())
		return {};
	if (GcUsbIsolationDetail::ContainsAsciiCaseInsensitive(trimmed, "access"))
		return "access_denied";
	if (GcUsbIsolationDetail::ContainsAsciiCaseInsensitive(trimmed, "busy"))
		return "busy";
	if (GcUsbIsolationDetail::ContainsAsciiCaseInsensitive(trimmed, "not found") ||
	    GcUsbIsolationDetail::ContainsAsciiCaseInsensitive(trimmed, "no such device"))
		return "not_found";
	if (GcUsbIsolationDetail::ContainsAsciiCaseInsensitive(trimmed, "not supported"))
		return "not_supported";
	return "error";
}
