#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace AudioPolicy
{
	// Parses an optional boolean environment override ("1"/"true"/"yes"/"on" -> true,
	// "0"/"false"/"no"/"off" -> false). Returns std::nullopt when unset or unrecognized.
	inline std::optional<bool> ParseEnvBool(const char* raw) noexcept
	{
		if (!raw || !raw[0])
			return std::nullopt;
		std::string s;
		for (const char* p = raw; *p && s.size() < 16; ++p)
		{
			if (!std::isspace(static_cast<unsigned char>(*p)))
				s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
		}
		if (s == "1" || s == "true" || s == "yes" || s == "on")
			return true;
		if (s == "0" || s == "false" || s == "no" || s == "off")
			return false;
		return std::nullopt;
	}

	// Resolves whether audio should continue playing while the game window is unfocused.
	// Priority: explicit test override -> FORGLORY_BACKGROUND_AUDIO env var -> config setting (default true).
	inline bool ResolveBackgroundAudioEnabled(
		bool configBackgroundAudio,
		std::optional<bool> testOverride = std::nullopt,
		const char* envRaw = nullptr) noexcept
	{
		if (testOverride.has_value())
			return *testOverride;
		if (const auto envVal = ParseEnvBool(envRaw); envVal.has_value())
			return *envVal;
		return configBackgroundAudio;
	}

	// Computes effective audio output volume (0..100) for a given window focus and
	// backgroundAudio policy. When backgroundAudioEnabled == false and windowFocused == false,
	// mutes cleanly to 0; otherwise preserves configuredVolume clamped to [0, 100].
	inline int32_t ComputeEffectiveVolume(
		int32_t configuredVolume,
		bool windowFocused,
		bool backgroundAudioEnabled) noexcept
	{
		const int32_t clamped = std::clamp<int32_t>(configuredVolume, 0, 100);
		if (!backgroundAudioEnabled && !windowFocused)
			return 0;
		return clamped;
	}
} // namespace AudioPolicy
