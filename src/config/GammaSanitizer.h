#pragma once

#include <cmath>

namespace CemuConfigGamma
{
	inline constexpr float kDefaultGamma = 2.2f;
	inline constexpr float kMinPositiveGamma = 0.1f;
	inline constexpr float kMaxGamma = 4.0f;

	inline float SanitizeOverrideGammaValue(float value) noexcept
	{
		if (!std::isfinite(value) || value < kMinPositiveGamma || value > kMaxGamma)
			return kDefaultGamma;
		return value;
	}

	inline float SanitizeUserDisplayGamma(float value) noexcept
	{
		if (!std::isfinite(value) || value < 0.0f || (value > 0.0f && value < kMinPositiveGamma) || value > kMaxGamma)
			return kDefaultGamma;
		return value;
	}
} // namespace CemuConfigGamma
