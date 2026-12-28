#pragma once

#include "Cafe/Rollback/RollbackInputPolicy.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#endif
#include "input/api/Controller.h"
#include "input/api/GameCube/GCPadStatus.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/EmulatedController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace nsyshid
{
	// Retail Smash 4 PadGc divides clamped HPAD main stick by 54.88f (56 * 0.98) and C-stick by
	// 43.12f (44 * 0.98). Scaling analog mapped sticks (RectangleProfile::Off) by 55 / 43 matches
	// offline VPAD/KPAD sensitivity (circularly clamped to retail 56 / 44), while reserving
	// kSmash4EffectiveStickMax (51) / kSmash4EffectiveSubstickMax (41) strictly for digital
	// rectangle profiles (RectangleProfile != Off) so Mod X / Mod Y never overshoot.
	inline constexpr int kMappedAnalogStickMax = 55;
	inline constexpr int kMappedAnalogSubstickMax = 43;

	// Physical WUP-028 per-port stick range calibration bounds and Cemu GameCubeController defaults.
	inline constexpr float kMinPhysicalStickRangeScale = 0.50f;
	inline constexpr float kMaxPhysicalStickRangeScale = 2.00f;
	inline constexpr float kDefaultPhysicalStickRangeScale = 1.00f;
	inline constexpr float kCemuDefaultGcAxisRange = 1.20f;
	inline constexpr float kCemuDefaultGcRotationRange = 1.25f;

	inline float SanitizePhysicalStickRangeScale(float scale) noexcept
	{
		if (!std::isfinite(scale) || scale <= 0.0f)
			return kDefaultPhysicalStickRangeScale;
		return std::clamp(scale, kMinPhysicalStickRangeScale, kMaxPhysicalStickRangeScale);
	}

	inline float BridgeConfiguredGcRangeToPhysicalScale(float configuredRange, float cemuDefaultRange) noexcept
	{
		if (!std::isfinite(configuredRange) || configuredRange <= 0.0f ||
		    !std::isfinite(cemuDefaultRange) || cemuDefaultRange <= 0.0f)
		{
			return kDefaultPhysicalStickRangeScale;
		}
		if (std::fabs(configuredRange - cemuDefaultRange) <= 0.005f)
			return kDefaultPhysicalStickRangeScale;
		return SanitizePhysicalStickRangeScale(configuredRange / cemuDefaultRange);
	}

	inline bool MatchesGcAdapterPortUuid(std::string_view uuid, uint32_t adapterIndex, uint32_t port) noexcept
	{
		const size_t sep = uuid.find('_');
		if (sep == std::string_view::npos || sep == 0u || sep + 1u >= uuid.size())
			return false;
		auto parseU32 = [](std::string_view s, uint32_t& out) noexcept -> bool {
			if (s.empty() || s.size() > 6u)
				return false;
			uint32_t v = 0u;
			for (char ch : s)
			{
				if (ch < '0' || ch > '9')
					return false;
				v = v * 10u + static_cast<uint32_t>(ch - '0');
			}
			out = v;
			return true;
		};
		uint32_t a = 0u;
		uint32_t p = 0u;
		if (!parseU32(uuid.substr(0u, sep), a) || !parseU32(uuid.substr(sep + 1u), p))
			return false;
		return a == adapterIndex && p == port;
	}

	inline void RecenterRawGcPad(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept
	{
		auto recenterStick = [](uint8_t val, uint8_t org) noexcept -> uint8_t {
			return static_cast<uint8_t>(std::clamp(128 + static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		auto recenterTrig = [](uint8_t val, uint8_t org) noexcept -> uint8_t {
			return static_cast<uint8_t>(std::clamp(static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		raw.stickX = recenterStick(raw.stickX, orig.stickX);
		raw.stickY = recenterStick(raw.stickY, orig.stickY);
		raw.cStickX = recenterStick(raw.cStickX, orig.cStickX);
		raw.cStickY = recenterStick(raw.cStickY, orig.cStickY);
		raw.triggerL = recenterTrig(raw.triggerL, orig.triggerL);
		raw.triggerR = recenterTrig(raw.triggerR, orig.triggerR);
	}

	// Scales a recentered 8-bit GC stick pair around retail nn_hpad deadzone + circular radius.
	// Fast-paths at 1.0f for 100% bit-identical OEM/PhobGCC passthrough.
	// When scale != 1.0f, deadzone gating runs before scaling so worn-stick rest wobble inside
	// the retail deadzone is never amplified, and output is circularly clamped strictly inside
	// the retail disk (cx^2 + cy^2 <= maxRadius^2) so nn_hpad::ClampStickCircle round-trips
	// losslessly with zero int8 overflow.
	inline void ApplyPhysicalStickRangeScaleToAxes(uint8_t& rawX, uint8_t& rawY,
	                                               int deadzone, int maxRadius,
	                                               float scale) noexcept
	{
		const float safeScale = SanitizePhysicalStickRangeScale(scale);
		if (std::fabs(safeScale - kDefaultPhysicalStickRangeScale) < 1e-4f)
			return;

		auto stripDeadzone = [deadzone](uint8_t raw) noexcept -> int {
			const int d = std::clamp(static_cast<int>(raw) - 128, -128, 127);
			if (-deadzone < d && d < deadzone)
				return 0;
			return (d > 0) ? (d - deadzone) : (d + deadzone);
		};

		const int ax = stripDeadzone(rawX);
		const int ay = stripDeadzone(rawY);
		if (ax == 0 && ay == 0)
		{
			rawX = 128u;
			rawY = 128u;
			return;
		}

		int64_t sx = static_cast<int64_t>(std::llround(static_cast<double>(ax) * static_cast<double>(safeScale)));
		int64_t sy = static_cast<int64_t>(std::llround(static_cast<double>(ay) * static_cast<double>(safeScale)));
		const int64_t r2 = sx * sx + sy * sy;
		const int64_t maxR = static_cast<int64_t>(maxRadius);
		if (r2 > maxR * maxR)
		{
			const int64_t len = static_cast<int64_t>(std::sqrt(static_cast<double>(r2)));
			if (len > 0)
			{
				sx = (sx * maxR) / len;
				sy = (sy * maxR) / len;
			}
		}

		int8_t cx = static_cast<int8_t>(std::clamp<int64_t>(sx, -maxR, maxR));
		int8_t cy = static_cast<int8_t>(std::clamp<int64_t>(sy, -maxR, maxR));
		while (static_cast<int>(cx) * static_cast<int>(cx) +
		       static_cast<int>(cy) * static_cast<int>(cy) > maxRadius * maxRadius)
		{
			const int absX = std::abs(static_cast<int>(cx));
			const int absY = std::abs(static_cast<int>(cy));
			if (absX > absY)
				cx = static_cast<int8_t>(cx > 0 ? cx - 1 : cx + 1);
			else if (absY > absX)
				cy = static_cast<int8_t>(cy > 0 ? cy - 1 : cy + 1);
			else
			{
				if (cx != 0) cx = static_cast<int8_t>(cx > 0 ? cx - 1 : cx + 1);
				if (cy != 0) cy = static_cast<int8_t>(cy > 0 ? cy - 1 : cy + 1);
			}
		}

		auto unclamp = [deadzone](int8_t v) noexcept -> uint8_t {
			if (v == 0) return 128u;
			const int raw = 128 + static_cast<int>(v) + (v > 0 ? deadzone : -deadzone);
			return static_cast<uint8_t>(std::clamp(raw, 0, 255));
		};
		rawX = unclamp(cx);
		rawY = unclamp(cy);
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	inline void NormalizePhysicalGcPadCore(GameCube::PadStatus& raw,
	                                       const GameCube::PadStatus& orig,
	                                       wiiunet::smash4::RectangleProfile profile,
	                                       bool remapPplusTaunts,
	                                       bool trigFix,
	                                       uint8_t trigThresh,
	                                       bool digitalClickPassthrough,
	                                       float mainStickRangeScale = kDefaultPhysicalStickRangeScale,
	                                       float cStickRangeScale = kDefaultPhysicalStickRangeScale) noexcept
	{
		if (!raw.IsConnected())
			return;
		if (profile == wiiunet::smash4::RectangleProfile::Off)
		{
			// Real GCC: recenter relative to connect-time sanitized origin, then apply any
			// explicit per-port stick range calibration (1.0f fast-path is 100% byte-identical).
			RecenterRawGcPad(raw, orig);
			ApplyPhysicalStickRangeScaleToAxes(raw.stickX, raw.stickY,
			                                   wiiunet::smash4::kStickDeadzone,
			                                   wiiunet::smash4::kStickMax,
			                                   mainStickRangeScale);
			ApplyPhysicalStickRangeScaleToAxes(raw.cStickX, raw.cStickY,
			                                   wiiunet::smash4::kSubstickDeadzone,
			                                   wiiunet::smash4::kSubstickMax,
			                                   cStickRangeScale);
			if (!trigFix)
			{
				// Vanilla / trigger-fix-OFF path: apply digital-click-only pass-through when NOT
				// auto-yielded by a guest mod trigger patch. Only mutates raw.triggerL/R if digital
				// click is pressed while clamped analog < kTriggerLine (48) -> 100% untouched bytes
				// on every spring-intact OEM GCC input.
				if (digitalClickPassthrough)
				{
					const uint8_t origTl = wiiunet::smash4::retail_clamp_trigger(raw.triggerL);
					const uint8_t origTr = wiiunet::smash4::retail_clamp_trigger(raw.triggerR);
					wiiunet::smash4::Smash4Pad s4{};
					s4.buttons = static_cast<uint16_t>(raw.buttons & 0x0FFFu);
					s4.tl = origTl;
					s4.tr = origTr;
					wiiunet::smash4::apply_local_gc_digital_click_passthrough(s4, true);
					if (s4.tl != origTl)
						raw.triggerL = wiiunet::smash4::unclamp_retail_trigger(s4.tl);
					if (s4.tr != origTr)
						raw.triggerR = wiiunet::smash4::unclamp_retail_trigger(s4.tr);
				}
				raw.preProcessed = true;
				return;
			}
			// Non-Vanilla or Room-toggled GC Trigger Fix enabled: apply pre-wire trigger fix cleanly
			// in offline/CSS AND online paths without perturbing GCC sticks.
			wiiunet::smash4::Smash4Pad s4 = wiiunet::smash4::map_raw_gc_to_smash4_pad(
				raw.buttons, raw.stickX, raw.stickY, raw.cStickX, raw.cStickY,
				raw.triggerL, raw.triggerR, wiiunet::smash4::RectangleProfile::Off);
			wiiunet::smash4::apply_local_gc_trigger_fix(s4, true, trigThresh);
			raw.buttons = s4.buttons;
			raw.triggerL = wiiunet::smash4::unclamp_retail_trigger(s4.tl);
			raw.triggerR = wiiunet::smash4::unclamp_retail_trigger(s4.tr);
			raw.preProcessed = true;
			return;
		}

		// B0XX / pico-rectangle profile: fixed digital origin (128,128,128,128,0,0) -
		// never subtract connect-time origin or apply analog stick-range scaling.
		wiiunet::smash4::Smash4Pad s4 = wiiunet::smash4::map_raw_gc_to_smash4_pad(
			raw.buttons, raw.stickX, raw.stickY, raw.cStickX, raw.cStickY,
			raw.triggerL, raw.triggerR, profile, remapPplusTaunts);
		if (trigFix)
			wiiunet::smash4::apply_local_gc_trigger_fix(s4, true, trigThresh);
		else if (digitalClickPassthrough)
			wiiunet::smash4::apply_local_gc_digital_click_passthrough(s4, true);
		raw.buttons = s4.buttons;
		raw.stickX = wiiunet::smash4::unclamp_retail_stick_axis(s4.sx, wiiunet::smash4::kStickDeadzone);
		raw.stickY = wiiunet::smash4::unclamp_retail_stick_axis(s4.sy, wiiunet::smash4::kStickDeadzone);
		raw.cStickX = wiiunet::smash4::unclamp_retail_stick_axis(s4.cx, wiiunet::smash4::kSubstickDeadzone);
		raw.cStickY = wiiunet::smash4::unclamp_retail_stick_axis(s4.cy, wiiunet::smash4::kSubstickDeadzone);
		raw.triggerL = wiiunet::smash4::unclamp_retail_trigger(s4.tl);
		raw.triggerR = wiiunet::smash4::unclamp_retail_trigger(s4.tr);
		raw.preProcessed = true;
	}
#endif

	// Inspects loaded Cemu EmulatedController slots for an explicit non-default <api>GameCube</api>
	// <axis><range> or <rotation><range> override matching (adapterIndex, port). Untouched stock
	// Cemu defaults (1.20f / 1.25f) and non-GameCube APIs are ignored so OEM/PhobGCC stays 1.00f.
	inline bool ResolveConfiguredGcPortStickRangeScales(const std::array<EmulatedControllerPtr, 8>& slots,
	                                                    uint32_t adapterIndex,
	                                                    uint32_t port,
	                                                    float& outMainScale,
	                                                    float& outCStickScale) noexcept
	{
		outMainScale = kDefaultPhysicalStickRangeScale;
		outCStickScale = kDefaultPhysicalStickRangeScale;
		for (const auto& ctrl : slots)
		{
			if (!ctrl)
				continue;
			for (const auto& dev : ctrl->get_controllers())
			{
				if (!dev || dev->api() != InputAPI::GameCube)
					continue;
				if (!MatchesGcAdapterPortUuid(dev->uuid(), adapterIndex, port))
					continue;
				const auto settings = dev->get_settings();
				const float mainScale = BridgeConfiguredGcRangeToPhysicalScale(
					settings.axis.range, kCemuDefaultGcAxisRange);
				const float cStickScale = BridgeConfiguredGcRangeToPhysicalScale(
					settings.rotation.range, kCemuDefaultGcRotationRange);
				if (std::fabs(mainScale - kDefaultPhysicalStickRangeScale) >= 1e-4f ||
				    std::fabs(cStickScale - kDefaultPhysicalStickRangeScale) >= 1e-4f)
				{
					outMainScale = mainScale;
					outCStickScale = cStickScale;
					return true;
				}
			}
		}
		return false;
	}

	// Returns true if ctrl has at least one non-expired button/axis mapping configured.
	// Skips unmapped placeholder profiles (e.g. controller0.xml with devices attached but
	// <mappings /> empty) so real mapped controllers in controller1.xml..7.xml are never shadowed.
	inline bool HasAnyConfiguredMapping(const EmulatedController& ctrl, bool requireConnectedDevice = false)
	{
		const size_t maxId = ctrl.get_highest_mapping_id();
		for (size_t id = 0u; id < maxId; ++id)
		{
			if (const auto dev = ctrl.get_mapping_controller(static_cast<uint64>(id)))
			{
				if (!requireConnectedDevice || dev->is_connected())
					return true;
			}
		}
		return false;
	}

	inline bool HasAnyConnectedDevice(const EmulatedController& ctrl)
	{
		for (const auto& dev : ctrl.get_controllers())
		{
			if (dev && dev->is_connected())
				return true;
		}
		return false;
	}

	// Selects the live mapped EmulatedController across slots 0..7, treating any slot with zero
	// configured button/axis mappings as unconfigured so empty placeholder controller0.xml never
	// blocks a live mapped controller in controller1.xml..controller7.xml.
	inline EmulatedControllerPtr SelectMappedHostControllerFromSlots(
		const std::array<EmulatedControllerPtr, 8>& slots,
		const EmulatedControllerPtr& activeKpadCtrl,
		uint32_t requestedPort,
		bool preferGlobalLocalResolution,
		uint8_t activeLocalPadSource,
		const std::array<bool, 8>* connectedOverride = nullptr)
	{
		if (preferGlobalLocalResolution && activeLocalPadSource == Rollback::kLocalPadSourceKpad &&
		    activeKpadCtrl && HasAnyConfiguredMapping(*activeKpadCtrl) &&
		    HasAnyConnectedDevice(*activeKpadCtrl))
		{
			return activeKpadCtrl;
		}

		std::array<bool, 8> slotPresent{};
		std::array<bool, 8> slotHasConnected{};
		std::array<bool, 8> slotHasAnyMapped{};
		std::array<uint8_t, 8> slotKind{};
		bool anySlotConnected = false;
		for (size_t i = 0u; i < 8u; ++i)
		{
			const auto& c = slots[i];
			if (!c)
				continue;
			slotPresent[i] = true;
			const bool hasMap = HasAnyConfiguredMapping(*c);
			const bool hasDev = hasMap && !c->get_controllers().empty();
			slotHasAnyMapped[i] = hasDev;
			const bool isConn = hasDev && (connectedOverride ? (*connectedOverride)[i] : HasAnyConnectedDevice(*c));
			slotHasConnected[i] = isConn;
			anySlotConnected |= isConn;
			switch (c->type())
			{
			case EmulatedController::Type::VPAD:    slotKind[i] = Rollback::kMappedCtrlKindVpad; break;
			case EmulatedController::Type::Pro:     slotKind[i] = Rollback::kMappedCtrlKindPro; break;
			case EmulatedController::Type::Classic: slotKind[i] = Rollback::kMappedCtrlKindClassic; break;
			case EmulatedController::Type::Wiimote: slotKind[i] = Rollback::kMappedCtrlKindWiimote; break;
			default:                                slotKind[i] = Rollback::kMappedCtrlKindNone; break;
			}
		}

		const int resolvedIdx = Rollback::ResolveMappedHostControllerSlot(
			slotPresent, anySlotConnected ? slotHasConnected : slotHasAnyMapped,
			slotKind, requestedPort, preferGlobalLocalResolution, activeLocalPadSource);
		if (resolvedIdx < 0 || resolvedIdx >= 8)
			return nullptr;
		return slots[static_cast<size_t>(resolvedIdx)];
	}

	// Applies a motor on/off state to a mapped EmulatedController.
	// VPADController::update() stops motors whenever m_rumble_queue is empty, so VPAD uses
	// a properly sized 15-byte (120-bit = 1s at 60 Hz) pattern + start_rumble() on ON and
	// clear_rumble() + stop_rumble() on OFF; WPAD controllers use start_rumble()/stop_rumble().
	inline bool ApplyMotorStateToMappedController(EmulatedController& ctrl, bool rumbleOn)
	{
		if (ctrl.type() == EmulatedController::Type::VPAD)
		{
			auto* vpad = static_cast<VPADController*>(&ctrl);
			if (rumbleOn)
			{
				uint8_t fullPattern[15];
				std::memset(fullPattern, 0xFF, sizeof(fullPattern));
				vpad->clear_rumble();
				vpad->push_rumble(fullPattern, 120);
				vpad->start_rumble();
			}
			else
			{
				vpad->clear_rumble();
				vpad->stop_rumble();
			}
			return true;
		}
		if (rumbleOn)
			ctrl.start_rumble();
		else
			ctrl.stop_rumble();
		return true;
	}

	// Resolves the local player's active mapped EmulatedController across slots 0..7
	// (skipping empty-mapping placeholders) and applies the requested motor state.
	inline bool DeliverMappedHostRumbleToSlots(
		const std::array<EmulatedControllerPtr, 8>& slots,
		const EmulatedControllerPtr& activeKpadCtrl,
		uint8_t activeLocalPadSource,
		bool rumbleOn)
	{
		if (!rumbleOn)
		{
			bool anyStopped = false;
			if (activeKpadCtrl)
				anyStopped |= ApplyMotorStateToMappedController(*activeKpadCtrl, false);
			for (const auto& c : slots)
			{
				if (c)
					anyStopped |= ApplyMotorStateToMappedController(*c, false);
			}
			return anyStopped;
		}

		const auto target = SelectMappedHostControllerFromSlots(
			slots, activeKpadCtrl, 0u, /*preferGlobalLocalResolution=*/true, activeLocalPadSource);
		if (!target || !HasAnyConfiguredMapping(*target))
			return false;
		return ApplyMotorStateToMappedController(*target, true);
	}
	inline void MapNormalizedStickToGcBytes(float vx, float vy, int effMax, int maxRadius, int deadzone,
	                                        uint8_t& outX, uint8_t& outY) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		wiiunet::smash4::map_normalized_stick_to_gc_bytes(vx, vy, effMax, maxRadius, deadzone, outX, outY);
#else
		const float fx = std::isfinite(vx) ? std::clamp(vx, -1.0f, 1.0f) : 0.0f;
		const float fy = std::isfinite(vy) ? std::clamp(vy, -1.0f, 1.0f) : 0.0f;
		int ix = static_cast<int>(std::lround(fx * static_cast<float>(effMax)));
		int iy = static_cast<int>(std::lround(fy * static_cast<float>(effMax)));
		if (std::fabs(fx) >= 0.995f && iy == 0)
			ix = (fx > 0.0f) ? maxRadius : -maxRadius;
		else if (std::fabs(fy) >= 0.995f && ix == 0)
			iy = (fy > 0.0f) ? maxRadius : -maxRadius;
		int8_t sx = static_cast<int8_t>(std::clamp(ix, -maxRadius, maxRadius));
		int8_t sy = static_cast<int8_t>(std::clamp(iy, -maxRadius, maxRadius));
		const int r2 = static_cast<int>(sx) * static_cast<int>(sx) + static_cast<int>(sy) * static_cast<int>(sy);
		if (maxRadius * maxRadius < r2)
		{
			const int len = static_cast<int>(std::sqrt(static_cast<float>(r2)));
			if (len > 0)
			{
				sx = static_cast<int8_t>(std::clamp((static_cast<int>(sx) * maxRadius) / len, -maxRadius, maxRadius));
				sy = static_cast<int8_t>(std::clamp((static_cast<int>(sy) * maxRadius) / len, -maxRadius, maxRadius));
			}
		}
		auto unclampAxis = [deadzone](int8_t v) noexcept -> uint8_t {
			if (v == 0) return 128u;
			const int raw = (v > 0) ? (128 + static_cast<int>(v) + deadzone) : (128 + static_cast<int>(v) - deadzone);
			return static_cast<uint8_t>(std::clamp(raw, 0, 255));
		};
		outX = unclampAxis(sx);
		outY = unclampAxis(sy);
#endif
	}

	inline void FinalizeMappedGcPad(GameCube::PadStatus& pad, uint16_t btns,
	                                float lx, float ly, float rx, float ry,
	                                bool gcTriggerFixEffective, uint8_t gcTriggerFixThreshold
#if defined(ENABLE_4GLORY_PLUGIN)
	                                , wiiunet::smash4::RectangleProfile rectangleProfile = wiiunet::smash4::RectangleProfile::Off
#endif
	                                ) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		const bool useRectangleEffectiveMax = (rectangleProfile != wiiunet::smash4::RectangleProfile::Off);
		const int effStickMax = useRectangleEffectiveMax
			? wiiunet::smash4::kSmash4EffectiveStickMax
			: kMappedAnalogStickMax;
		constexpr int kMaxStickRad = wiiunet::smash4::kStickMax;
		constexpr int kStickDz = wiiunet::smash4::kStickDeadzone;
		const int effSubMax = useRectangleEffectiveMax
			? wiiunet::smash4::kSmash4EffectiveSubstickMax
			: kMappedAnalogSubstickMax;
		constexpr int kMaxSubRad = wiiunet::smash4::kSubstickMax;
		constexpr int kSubDz = wiiunet::smash4::kSubstickDeadzone;
#else
		constexpr int effStickMax = kMappedAnalogStickMax;
		constexpr int kMaxStickRad = 56;
		constexpr int kStickDz = 15;
		constexpr int effSubMax = kMappedAnalogSubstickMax;
		constexpr int kMaxSubRad = 44;
		constexpr int kSubDz = 15;
		(void)gcTriggerFixEffective;
		(void)gcTriggerFixThreshold;
#endif
		pad = GameCube::PadStatus::Neutral();
		pad.buttons = btns;
		MapNormalizedStickToGcBytes(lx, ly, effStickMax, kMaxStickRad, kStickDz, pad.stickX, pad.stickY);
		MapNormalizedStickToGcBytes(rx, ry, effSubMax, kMaxSubRad, kSubDz, pad.cStickX, pad.cStickY);
		// Wii U GamePad (VPAD), ProController, Classic, and Wiimote have digital-only triggers
		// offline; gate mapped GC trigger bytes strictly on digital activation so partial
		// analog pulls on XInput/ProGCC triggers never fire ghost shields online.
		const bool lDown = (btns & GameCube::BTN_L) != 0u;
		const bool rDown = (btns & GameCube::BTN_R) != 0u;
		pad.triggerL = Rollback::ToDigitalMappedTriggerByte(lDown);
		pad.triggerR = Rollback::ToDigitalMappedTriggerByte(rDown);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (gcTriggerFixEffective)
		{
			wiiunet::smash4::Smash4Pad s4 = wiiunet::smash4::map_raw_gc_to_smash4_pad(
				pad.buttons, pad.stickX, pad.stickY, pad.cStickX, pad.cStickY,
				pad.triggerL, pad.triggerR, wiiunet::smash4::RectangleProfile::Off);
			wiiunet::smash4::apply_local_gc_trigger_fix(s4, true, gcTriggerFixThreshold);
			pad.buttons = s4.buttons;
			pad.triggerL = wiiunet::smash4::unclamp_retail_trigger(s4.tl);
			pad.triggerR = wiiunet::smash4::unclamp_retail_trigger(s4.tr);
		}
		pad.preProcessed = true;
#endif
	}

	// Samples a resolved Cemu EmulatedController (VPAD, Pro, Classic, or Wiimote/Nunchuk)
	// into a native 8-bit GameCube::PadStatus. Optionally emits the raw pre-projection
	// canonical VPAD hold bitmask (A/B/X/Y/D-pad/L/R/ZL/ZR/PLUS/MINUS) for VPAD/Pro/Classic
	// controllers so local-slot LRAS checks honor ZL+ZR+A+START regardless of shoulder remapping.
	inline bool SampleMappedEmulatedController(EmulatedController& ctrl,
	                                           bool inputConfigWindowHasFocus,
	                                           Rollback::MappedShoulderRouting routing,
	                                           bool gcTriggerFixEffective,
	                                           uint8_t gcTriggerFixThreshold,
	                                           GameCube::PadStatus& outPad,
	                                           uint32_t* outRawVpadButtons = nullptr
#if defined(ENABLE_4GLORY_PLUGIN)
	                                           , wiiunet::smash4::RectangleProfile rectangleProfile = wiiunet::smash4::RectangleProfile::Off
#endif
	                                           )
	{
		auto finalizePad = [&](uint16_t buttons, float lx, float ly, float rx, float ry) noexcept {
#if defined(ENABLE_4GLORY_PLUGIN)
			FinalizeMappedGcPad(outPad, buttons, lx, ly, rx, ry,
			                    gcTriggerFixEffective, gcTriggerFixThreshold, rectangleProfile);
#else
			FinalizeMappedGcPad(outPad, buttons, lx, ly, rx, ry,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
#endif
		};

		// Refresh underlying host controller state (Keyboard/SDL/XInput/DirectInput/DSU/Wiimote)
		// when Input Settings is not open. During rollback matches guest VPADRead/KPADRead are
		// suppressed, so this is the sole poll site keeping m_last_state live in-match.
		if (!inputConfigWindowHasFocus)
			ctrl.controllers_update_states();

		if (outRawVpadButtons)
			*outRawVpadButtons = 0u;

		uint16_t btns = 0;

		if (ctrl.type() == EmulatedController::Type::VPAD)
		{
			auto* vpad = static_cast<VPADController*>(&ctrl);
			const bool aDown = vpad->is_mapping_down(VPADController::kButtonId_A);
			const bool bDown = vpad->is_mapping_down(VPADController::kButtonId_B);
			const bool xDown = vpad->is_mapping_down(VPADController::kButtonId_X);
			const bool yDown = vpad->is_mapping_down(VPADController::kButtonId_Y);
			const bool leftDown = vpad->is_mapping_down(VPADController::kButtonId_Left);
			const bool rightDown = vpad->is_mapping_down(VPADController::kButtonId_Right);
			const bool downDown = vpad->is_mapping_down(VPADController::kButtonId_Down);
			const bool upDown = vpad->is_mapping_down(VPADController::kButtonId_Up);
			const bool plusDown = vpad->is_mapping_down(VPADController::kButtonId_Plus);
			const bool minusDown = vpad->is_mapping_down(VPADController::kButtonId_Minus);
			const bool lDown = vpad->is_mapping_down(VPADController::kButtonId_L);
			const bool rDown = vpad->is_mapping_down(VPADController::kButtonId_R);
			const bool zlDown = vpad->is_mapping_down(VPADController::kButtonId_ZL);
			const bool zrDown = vpad->is_mapping_down(VPADController::kButtonId_ZR);

			uint32_t rawVpad = 0u;
			if (aDown)     { btns |= GameCube::BTN_A;     rawVpad |= 0x8000u; }
			if (bDown)     { btns |= GameCube::BTN_B;     rawVpad |= 0x4000u; }
			if (xDown)     { btns |= GameCube::BTN_X;     rawVpad |= 0x2000u; }
			if (yDown)     { btns |= GameCube::BTN_Y;     rawVpad |= 0x1000u; }
			if (leftDown)  { btns |= GameCube::BTN_LEFT;  rawVpad |= 0x0800u; }
			if (rightDown) { btns |= GameCube::BTN_RIGHT; rawVpad |= 0x0400u; }
			if (upDown)    { btns |= GameCube::BTN_UP;    rawVpad |= 0x0200u; }
			if (downDown)  { btns |= GameCube::BTN_DOWN;  rawVpad |= 0x0100u; }
			if (zlDown)    rawVpad |= 0x0080u;
			if (zrDown)    rawVpad |= 0x0040u;
			if (lDown)     rawVpad |= 0x0020u;
			if (rDown)     rawVpad |= 0x0010u;
			if (plusDown)  { btns |= GameCube::BTN_START; rawVpad |= 0x0008u; }
			if (minusDown) rawVpad |= 0x0004u;
			if (outRawVpadButtons)
				*outRawVpadButtons = rawVpad;

			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				lDown, rDown, zlDown, zrDown, minusDown, routing);

			const glm::vec2 stick = vpad->get_axis();
			const glm::vec2 cstick = vpad->get_rotation();
			finalizePad(btns, stick.x, stick.y, cstick.x, cstick.y);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Pro)
		{
			auto* pro = static_cast<ProController*>(&ctrl);
			const bool aDown = pro->is_mapping_down(ProController::kButtonId_A);
			const bool bDown = pro->is_mapping_down(ProController::kButtonId_B);
			const bool xDown = pro->is_mapping_down(ProController::kButtonId_X);
			const bool yDown = pro->is_mapping_down(ProController::kButtonId_Y);
			const bool leftDown = pro->is_mapping_down(ProController::kButtonId_Left);
			const bool rightDown = pro->is_mapping_down(ProController::kButtonId_Right);
			const bool downDown = pro->is_mapping_down(ProController::kButtonId_Down);
			const bool upDown = pro->is_mapping_down(ProController::kButtonId_Up);
			const bool plusDown = pro->is_mapping_down(ProController::kButtonId_Plus);
			const bool minusDown = pro->is_mapping_down(ProController::kButtonId_Minus);
			const bool lDown = pro->is_mapping_down(ProController::kButtonId_L);
			const bool rDown = pro->is_mapping_down(ProController::kButtonId_R);
			const bool zlDown = pro->is_mapping_down(ProController::kButtonId_ZL);
			const bool zrDown = pro->is_mapping_down(ProController::kButtonId_ZR);

			uint32_t rawVpad = 0u;
			if (aDown)     { btns |= GameCube::BTN_A;     rawVpad |= 0x8000u; }
			if (bDown)     { btns |= GameCube::BTN_B;     rawVpad |= 0x4000u; }
			if (xDown)     { btns |= GameCube::BTN_X;     rawVpad |= 0x2000u; }
			if (yDown)     { btns |= GameCube::BTN_Y;     rawVpad |= 0x1000u; }
			if (leftDown)  { btns |= GameCube::BTN_LEFT;  rawVpad |= 0x0800u; }
			if (rightDown) { btns |= GameCube::BTN_RIGHT; rawVpad |= 0x0400u; }
			if (upDown)    { btns |= GameCube::BTN_UP;    rawVpad |= 0x0200u; }
			if (downDown)  { btns |= GameCube::BTN_DOWN;  rawVpad |= 0x0100u; }
			if (zlDown)    rawVpad |= 0x0080u;
			if (zrDown)    rawVpad |= 0x0040u;
			if (lDown)     rawVpad |= 0x0020u;
			if (rDown)     rawVpad |= 0x0010u;
			if (plusDown)  { btns |= GameCube::BTN_START; rawVpad |= 0x0008u; }
			if (minusDown) rawVpad |= 0x0004u;
			if (outRawVpadButtons)
				*outRawVpadButtons = rawVpad;

			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				lDown, rDown, zlDown, zrDown, minusDown, routing);

			const glm::vec2 stick = pro->get_axis();
			const glm::vec2 cstick = pro->get_rotation();
			finalizePad(btns, stick.x, stick.y, cstick.x, cstick.y);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Classic)
		{
			auto* cl = static_cast<ClassicController*>(&ctrl);
			const bool aDown = cl->is_mapping_down(ClassicController::kButtonId_A);
			const bool bDown = cl->is_mapping_down(ClassicController::kButtonId_B);
			const bool xDown = cl->is_mapping_down(ClassicController::kButtonId_X);
			const bool yDown = cl->is_mapping_down(ClassicController::kButtonId_Y);
			const bool leftDown = cl->is_mapping_down(ClassicController::kButtonId_Left);
			const bool rightDown = cl->is_mapping_down(ClassicController::kButtonId_Right);
			const bool downDown = cl->is_mapping_down(ClassicController::kButtonId_Down);
			const bool upDown = cl->is_mapping_down(ClassicController::kButtonId_Up);
			const bool plusDown = cl->is_mapping_down(ClassicController::kButtonId_Plus);
			const bool minusDown = cl->is_mapping_down(ClassicController::kButtonId_Minus);
			const bool lDown = cl->is_mapping_down(ClassicController::kButtonId_L);
			const bool rDown = cl->is_mapping_down(ClassicController::kButtonId_R);
			const bool zlDown = cl->is_mapping_down(ClassicController::kButtonId_ZL);
			const bool zrDown = cl->is_mapping_down(ClassicController::kButtonId_ZR);

			uint32_t rawVpad = 0u;
			if (aDown)     { btns |= GameCube::BTN_A;     rawVpad |= 0x8000u; }
			if (bDown)     { btns |= GameCube::BTN_B;     rawVpad |= 0x4000u; }
			if (xDown)     { btns |= GameCube::BTN_X;     rawVpad |= 0x2000u; }
			if (yDown)     { btns |= GameCube::BTN_Y;     rawVpad |= 0x1000u; }
			if (leftDown)  { btns |= GameCube::BTN_LEFT;  rawVpad |= 0x0800u; }
			if (rightDown) { btns |= GameCube::BTN_RIGHT; rawVpad |= 0x0400u; }
			if (upDown)    { btns |= GameCube::BTN_UP;    rawVpad |= 0x0200u; }
			if (downDown)  { btns |= GameCube::BTN_DOWN;  rawVpad |= 0x0100u; }
			if (zlDown)    rawVpad |= 0x0080u;
			if (zrDown)    rawVpad |= 0x0040u;
			if (lDown)     rawVpad |= 0x0020u;
			if (rDown)     rawVpad |= 0x0010u;
			if (plusDown)  { btns |= GameCube::BTN_START; rawVpad |= 0x0008u; }
			if (minusDown) rawVpad |= 0x0004u;
			if (outRawVpadButtons)
				*outRawVpadButtons = rawVpad;

			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				lDown, rDown, zlDown, zrDown, minusDown, routing);

			const glm::vec2 stick = cl->get_axis();
			const glm::vec2 cstick = cl->get_rotation();
			finalizePad(btns, stick.x, stick.y, cstick.x, cstick.y);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Wiimote)
		{
			auto* wii = static_cast<WiimoteController*>(&ctrl);
			const WPADDeviceType dev = wii->get_device_type();
			const bool isFreestyle = (dev == kWAPDevFreestyle || dev == kWAPDevMPLSFreeStyle);
			if (isFreestyle)
			{
				const bool aDown = wii->is_mapping_down(WiimoteController::kButtonId_A);
				const bool zDown = wii->is_mapping_down(WiimoteController::kButtonId_Nunchuck_Z);
				if (aDown && zDown)
					btns |= GameCube::BTN_Z; // Shield + Attack chord -> Grab
				else
				{
					if (aDown) btns |= GameCube::BTN_A;
					if (zDown) btns |= GameCube::BTN_L;
				}
				if (wii->is_mapping_down(WiimoteController::kButtonId_B)) btns |= GameCube::BTN_B;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Nunchuck_C)) btns |= GameCube::BTN_X;
				if (wii->is_mapping_down(WiimoteController::kButtonId_1)) btns |= GameCube::BTN_Z;
				if (wii->is_mapping_down(WiimoteController::kButtonId_2)) btns |= GameCube::BTN_Y;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Plus)) btns |= GameCube::BTN_START;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Up)) btns |= GameCube::BTN_UP;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
				const glm::vec2 stick = wii->get_axis();
				finalizePad(btns, stick.x, stick.y, 0.0f, 0.0f);
				return true;
			}
			// Sideways Wii Remote (90-degree CCW D-pad orientation):
			//   Physical Up -> Left, Down -> Right, Left -> Down, Right -> Up
			const bool dLeft = wii->is_mapping_down(WiimoteController::kButtonId_Up);
			const bool dRight = wii->is_mapping_down(WiimoteController::kButtonId_Down);
			const bool dDown = wii->is_mapping_down(WiimoteController::kButtonId_Left);
			const bool dUp = wii->is_mapping_down(WiimoteController::kButtonId_Right);
			const float sx = (dLeft && !dRight) ? -1.0f : ((dRight && !dLeft) ? 1.0f : 0.0f);
			const float sy = (dUp && !dDown) ? 1.0f : ((dDown && !dUp) ? -1.0f : 0.0f);
			if (wii->is_mapping_down(WiimoteController::kButtonId_2)) btns |= GameCube::BTN_A;
			if (wii->is_mapping_down(WiimoteController::kButtonId_1)) btns |= GameCube::BTN_B;
			if (wii->is_mapping_down(WiimoteController::kButtonId_B)) btns |= GameCube::BTN_L;
			if (wii->is_mapping_down(WiimoteController::kButtonId_A)) btns |= GameCube::BTN_Z;
			if (wii->is_mapping_down(WiimoteController::kButtonId_Plus)) btns |= GameCube::BTN_START;
			if (wii->is_mapping_down(WiimoteController::kButtonId_Minus)) btns |= GameCube::BTN_UP;
			finalizePad(btns, sx, sy, 0.0f, 0.0f);
			return true;
		}
		return false;
	}
} // namespace nsyshid
