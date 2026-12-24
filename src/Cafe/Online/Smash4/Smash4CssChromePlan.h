#pragma once

// Thin bridge into the shared pure C++20 `smash4_online/css_chrome_layout.h` header
// (single source of truth shared between Cemu-Poyo Engine #1 and 4glory-jit).
// When built without ENABLE_4GLORY_PLUGIN (pure upstream Cemu), provides a minimal
// Vanilla-default fallback with zero external dependency.

#if defined(ENABLE_4GLORY_PLUGIN)
#include "smash4_online/css_chrome_layout.h"

namespace Smash4Online
{
	using smash4_online::Btn08Line2Transform;
	using smash4_online::ComputeBtn08Line2Transform;
	using smash4_online::CssChromePlacementMode;
	using smash4_online::CssChromePlan;
	using smash4_online::CssHeaderLayoutMetrics;
	using smash4_online::EstimateLumenTextWidthPx;
	using smash4_online::FitHeaderModeLabel;
	using smash4_online::ParseCharaLmHeaderMetrics;
	using smash4_online::ParseCharaLmHeaderMetricsFromBlob;
	using smash4_online::ResolveModAgnosticCssChromePlan;
} // namespace Smash4Online
#else
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Smash4Online
{
	struct CssHeaderLayoutMetrics
	{
		bool parsed = false;
		float canvasW = 1920.0f;
		float canvasH = 1080.0f;
		float titleGroupX = 706.1f;
		float titleGroupY = 73.0f;
		bool hasHeaderBgBounds = false;
		float headerBgX0 = 0.0f;
		float headerBgY0 = 0.0f;
		float headerBgX1 = 1920.0f;
		float headerBgY1 = 120.0f;
		float btn08BgX0 = -187.0f;
		float btn08BgY0 = -51.0f;
		float btn08BgX1 = 155.0f;
		float btn08BgY1 = 51.0f;
		uint32_t btn08BgGraphicCount = 1u;
		bool btn08HasWrenchClip = true;
		float btn08Line1X = -68.0f;
		float btn08Line1Y = -43.0f;
		float btn08Line1W = 184.0f;
		float btn08Line1H = 30.0f;
		float btn08Line2X = 2.0f;
		float btn08Line2Y = -8.0f;
		float btn08Line2W = 120.0f;
		float btn08Line2H = 52.0f;
		float btn08Line2FontPx = 48.0f;
		bool hasBtn02 = true;
		bool hasBtn03 = true;
		bool hasStockStepper = true;
		float btn02TextW = 180.0f;
		constexpr float Btn08BgWidth() const noexcept { return btn08BgX1 - btn08BgX0; }
		constexpr float Btn08BgHeight() const noexcept { return btn08BgY1 - btn08BgY0; }
		constexpr float HeaderRightNorm() const noexcept { return 1.0f; }
		constexpr float RightMarginNorm() const noexcept { return 0.0f; }
		constexpr float HeaderTopNorm() const noexcept { return 0.03f; }
		constexpr float HeaderBottomNorm() const noexcept { return 0.11f; }
	};

	enum class CssChromePlacementMode : uint8_t
	{
		NativeBtn08 = 0,
		TopRightSafeZone = 1,
		BottomTickerFallback = 2,
	};

	struct CssChromePlan
	{
		CssChromePlacementMode mode = CssChromePlacementMode::NativeBtn08;
		bool useNativeBtn08 = true;
		bool hideNativeBtn08Wrench = true;
		bool expandNativeBtn08Line2 = true;
		bool btn08BgExtensible = false;
		float safeZoneX0 = 0.770f;
		float safeZoneY0 = 0.031f;
		float safeZoneX1 = 0.985f;
		float safeZoneY1 = 0.104f;
		uint32_t btn02MaxChars = 12u;
	};

	struct Btn08Line2Transform
	{
		float posX = -68.0f;
		float posY = -4.0f;
		float scaleXPct = 100.0f;
		float scaleYPct = 80.0f;
		float renderedWidthPx = 120.0f;
		float effectiveAspectRatio = 1.0f;
	};

	inline bool ParseCharaLmHeaderMetrics(const uint8_t*, size_t, CssHeaderLayoutMetrics&) noexcept { return false; }
	inline bool ParseCharaLmHeaderMetricsFromBlob(const uint8_t*, size_t, CssHeaderLayoutMetrics&) noexcept { return false; }
	inline CssChromePlan ResolveModAgnosticCssChromePlan(const CssHeaderLayoutMetrics&) noexcept { return CssChromePlan{}; }
	inline Btn08Line2Transform ComputeBtn08Line2Transform(const CssHeaderLayoutMetrics&, std::string_view) noexcept { return Btn08Line2Transform{}; }
	inline std::string FitHeaderModeLabel(std::string_view label, float) noexcept { return std::string(label); }
} // namespace Smash4Online
#endif

namespace Smash4Online
{
	// Online CSS NEVER auto-prefills or auto-selects a remembered character on entry or post-match return.
	// Retail Smash 4's natural flow keeps the coin in hand (coinHeld=1, fighterId=0xFF) so B/picking
	// always work cleanly with zero ghost-restored fighter or stuck input.
	inline constexpr bool kAutoRestoreRememberedCssPick = false;

	inline constexpr bool ShouldAutoRestoreRememberedCssPick() noexcept
	{
		return kAutoRestoreRememberedCssPick;
	}

	inline constexpr uint8_t ComputePostMatchCssSlotFighter(uint8_t /*rememberedFid*/) noexcept
	{
		return 0xFFu;
	}
} // namespace Smash4Online
