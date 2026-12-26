#pragma once

#include "Cafe/Rollback/RollbackInputPolicy.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#endif
#include "input/api/GameCube/GCPadStatus.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/EmulatedController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nsyshid
{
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
	                                bool gcTriggerFixEffective, uint8_t gcTriggerFixThreshold) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		constexpr int kEffStickMax = wiiunet::smash4::kSmash4EffectiveStickMax;
		constexpr int kMaxStickRad = wiiunet::smash4::kStickMax;
		constexpr int kStickDz = wiiunet::smash4::kStickDeadzone;
		constexpr int kEffSubMax = wiiunet::smash4::kSmash4EffectiveSubstickMax;
		constexpr int kMaxSubRad = wiiunet::smash4::kSubstickMax;
		constexpr int kSubDz = wiiunet::smash4::kSubstickDeadzone;
#else
		constexpr int kEffStickMax = 51;
		constexpr int kMaxStickRad = 56;
		constexpr int kStickDz = 15;
		constexpr int kEffSubMax = 41;
		constexpr int kMaxSubRad = 44;
		constexpr int kSubDz = 15;
		(void)gcTriggerFixEffective;
		(void)gcTriggerFixThreshold;
#endif
		pad = GameCube::PadStatus::Neutral();
		pad.buttons = btns;
		MapNormalizedStickToGcBytes(lx, ly, kEffStickMax, kMaxStickRad, kStickDz, pad.stickX, pad.stickY);
		MapNormalizedStickToGcBytes(rx, ry, kEffSubMax, kMaxSubRad, kSubDz, pad.cStickX, pad.cStickY);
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
	// into a native 8-bit GameCube::PadStatus.
	inline bool SampleMappedEmulatedController(EmulatedController& ctrl,
	                                           bool inputConfigWindowHasFocus,
	                                           Rollback::MappedShoulderRouting routing,
	                                           bool gcTriggerFixEffective,
	                                           uint8_t gcTriggerFixThreshold,
	                                           GameCube::PadStatus& outPad)
	{
		// Refresh underlying host controller state (Keyboard/SDL/XInput/DirectInput/DSU/Wiimote)
		// when Input Settings is not open. During rollback matches guest VPADRead/KPADRead are
		// suppressed, so this is the sole poll site keeping m_last_state live in-match.
		if (!inputConfigWindowHasFocus)
			ctrl.controllers_update_states();

		uint16_t btns = 0;

		if (ctrl.type() == EmulatedController::Type::VPAD)
		{
			auto* vpad = static_cast<VPADController*>(&ctrl);
			if (vpad->is_mapping_down(VPADController::kButtonId_A)) btns |= GameCube::BTN_A;
			if (vpad->is_mapping_down(VPADController::kButtonId_B)) btns |= GameCube::BTN_B;
			if (vpad->is_mapping_down(VPADController::kButtonId_X)) btns |= GameCube::BTN_X;
			if (vpad->is_mapping_down(VPADController::kButtonId_Y)) btns |= GameCube::BTN_Y;
			if (vpad->is_mapping_down(VPADController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
			if (vpad->is_mapping_down(VPADController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
			if (vpad->is_mapping_down(VPADController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
			if (vpad->is_mapping_down(VPADController::kButtonId_Up)) btns |= GameCube::BTN_UP;
			if (vpad->is_mapping_down(VPADController::kButtonId_Plus)) btns |= GameCube::BTN_START;
			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				vpad->is_mapping_down(VPADController::kButtonId_L),
				vpad->is_mapping_down(VPADController::kButtonId_R),
				vpad->is_mapping_down(VPADController::kButtonId_ZL),
				vpad->is_mapping_down(VPADController::kButtonId_ZR),
				vpad->is_mapping_down(VPADController::kButtonId_Minus),
				routing);

			const glm::vec2 stick = vpad->get_axis();
			const glm::vec2 cstick = vpad->get_rotation();
			FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Pro)
		{
			auto* pro = static_cast<ProController*>(&ctrl);
			if (pro->is_mapping_down(ProController::kButtonId_A)) btns |= GameCube::BTN_A;
			if (pro->is_mapping_down(ProController::kButtonId_B)) btns |= GameCube::BTN_B;
			if (pro->is_mapping_down(ProController::kButtonId_X)) btns |= GameCube::BTN_X;
			if (pro->is_mapping_down(ProController::kButtonId_Y)) btns |= GameCube::BTN_Y;
			if (pro->is_mapping_down(ProController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
			if (pro->is_mapping_down(ProController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
			if (pro->is_mapping_down(ProController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
			if (pro->is_mapping_down(ProController::kButtonId_Up)) btns |= GameCube::BTN_UP;
			if (pro->is_mapping_down(ProController::kButtonId_Plus)) btns |= GameCube::BTN_START;
			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				pro->is_mapping_down(ProController::kButtonId_L),
				pro->is_mapping_down(ProController::kButtonId_R),
				pro->is_mapping_down(ProController::kButtonId_ZL),
				pro->is_mapping_down(ProController::kButtonId_ZR),
				pro->is_mapping_down(ProController::kButtonId_Minus),
				routing);

			const glm::vec2 stick = pro->get_axis();
			const glm::vec2 cstick = pro->get_rotation();
			FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Classic)
		{
			auto* cl = static_cast<ClassicController*>(&ctrl);
			if (cl->is_mapping_down(ClassicController::kButtonId_A)) btns |= GameCube::BTN_A;
			if (cl->is_mapping_down(ClassicController::kButtonId_B)) btns |= GameCube::BTN_B;
			if (cl->is_mapping_down(ClassicController::kButtonId_X)) btns |= GameCube::BTN_X;
			if (cl->is_mapping_down(ClassicController::kButtonId_Y)) btns |= GameCube::BTN_Y;
			if (cl->is_mapping_down(ClassicController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
			if (cl->is_mapping_down(ClassicController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
			if (cl->is_mapping_down(ClassicController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
			if (cl->is_mapping_down(ClassicController::kButtonId_Up)) btns |= GameCube::BTN_UP;
			if (cl->is_mapping_down(ClassicController::kButtonId_Plus)) btns |= GameCube::BTN_START;
			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				cl->is_mapping_down(ClassicController::kButtonId_L),
				cl->is_mapping_down(ClassicController::kButtonId_R),
				cl->is_mapping_down(ClassicController::kButtonId_ZL),
				cl->is_mapping_down(ClassicController::kButtonId_ZR),
				cl->is_mapping_down(ClassicController::kButtonId_Minus),
				routing);

			const glm::vec2 stick = cl->get_axis();
			const glm::vec2 cstick = cl->get_rotation();
			FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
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
				FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, 0.0f, 0.0f,
				                    gcTriggerFixEffective, gcTriggerFixThreshold);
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
			FinalizeMappedGcPad(outPad, btns, sx, sy, 0.0f, 0.0f,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		return false;
	}
} // namespace nsyshid
