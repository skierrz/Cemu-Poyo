#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"

#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/Online/OnlinePlugin.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#endif
#include "config/CemuConfig.h"
#include "input/InputManager.h"
#include "input/api/GameCube/GameCubeControllerProvider.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>

namespace nsyshid
{
	namespace
	{
		std::mutex g_activeAdapterMutex;
		std::weak_ptr<GameCubeAdapterDevice> g_activeAdapter;

		// Host-only 16-entry per-port sub-frame ring buffer for live nn_hpad HPADRead
		// (NEVER serialized in rollback savestates; flushed on rollback start & shutdown).
		std::mutex g_subframeRingMutex;
		std::atomic<bool> g_subframeRingHasData{false};
		std::array<GameCube::SubframeRing<GameCube::PadStatus, GameCubeAdapterDevice::kSubframeRingCapacity>, GameCube::kNumPorts> g_subframeRings{};

		std::mutex g_reportHookMutex;
		bool g_hpadHookInstalled = false;
		std::atomic<GameCubeAdapterDevice::NetReportHook> g_netReportHook{nullptr};

		bool IsPhysicalGcUsbDisabledByEnv() noexcept
		{
			if (const char* e = std::getenv("CEMU_GC_ADAPTER"); e && e[0] == '0')
				return true;
			if (const char* e = std::getenv("SM4SHNET_GC_USB"); e && e[0] == '0')
				return true;
			return false;
		}

		void SyncProviderReportHookLocked()
		{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (IsPhysicalGcUsbDisabledByEnv())
				return;
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				const bool want = g_hpadHookInstalled || (g_netReportHook.load(std::memory_order_acquire) != nullptr);
				prov->set_report_hook(want ? &GameCubeAdapterDevice::OnHardwareGCReport : nullptr);
			}
#endif
		}

		struct GCScriptEntry
		{
			uint64_t frame = 0;
			uint8_t port = 0;
			GameCube::PadStatus pad{};
		};

		bool ShouldSuppressHostRumble()
		{
			if (Rollback::IsResimulating() || OnlinePlugin::IsRumbleDisabled())
				return true;
			static const bool scriptedRun = [] {
				const char* envs[] = {
					"CEMU_GC_DISABLE_HOST_RUMBLE",
					"CEMU_GC_SCRIPT",
					"CEMU_GC_P0_SCRIPT",
					"CEMU_GC_P1_SCRIPT",
					"CEMU_NET_SCRIPT",
					"CEMU_ROLLBACK_TEST",
					"CEMU_ROLLBACK_FUZZ",
				};
				for (const char* name : envs)
				{
					if (const char* v = std::getenv(name); v && v[0] && v[0] != '0')
						return true;
				}
				return false;
			}();
			return scriptedRun;
		}

		struct GCScriptTable
		{
			bool loaded = false;
			bool hasAny = false;
			std::array<bool, GameCube::kNumPorts> portPresent{};
			std::array<std::unordered_map<uint64_t, GameCube::PadStatus>, GameCube::kNumPorts> frames;
		};

		GCScriptTable& GetScriptTable()
		{
			static GCScriptTable table;
			if (table.loaded)
				return table;
			table.loaded = true;

			auto loadSinglePortFile = [&](const char* path, uint8_t defaultPort, bool multiPort) {
				if (!path || !path[0])
					return;
				std::ifstream f(path);
				if (!f.is_open())
				{
					cemuLog_log(LogType::Force, "[GCAdapter] Failed to open script: {}", path);
					return;
				}
				std::string line;
				size_t count = 0;
				while (std::getline(f, line))
				{
					if (line.empty() || line[0] == '#')
						continue;
					std::istringstream iss(line);
					uint64_t frame = 0;
					uint32_t port = defaultPort;
					std::string btnStr;
					int lx = 128, ly = 128, cx = 128, cy = 128, tl = 0, tr = 0;
					if (multiPort)
					{
						if (!(iss >> frame >> port >> btnStr))
							continue;
					}
					else
					{
						if (!(iss >> frame >> btnStr))
							continue;
					}
					if (port >= GameCube::kNumPorts)
						continue;
					iss >> lx >> ly >> cx >> cy >> tl >> tr;

					uint32_t buttons = 0;
					try
					{
						buttons = static_cast<uint32_t>(std::stoul(btnStr, nullptr, 0));
					}
					catch (...)
					{
						continue;
					}
					GameCube::PadStatus pad = GameCube::PadStatus::Neutral();
					pad.buttons = static_cast<uint16_t>(buttons & GameCube::BTN_MASK);
					pad.stickX = static_cast<uint8_t>(std::clamp(lx, 0, 255));
					pad.stickY = static_cast<uint8_t>(std::clamp(ly, 0, 255));
					pad.cStickX = static_cast<uint8_t>(std::clamp(cx, 0, 255));
					pad.cStickY = static_cast<uint8_t>(std::clamp(cy, 0, 255));
					pad.triggerL = static_cast<uint8_t>(std::clamp(tl, 0, 255));
					pad.triggerR = static_cast<uint8_t>(std::clamp(tr, 0, 255));

					table.frames[port][frame] = pad;
					table.portPresent[port] = true;
					table.hasAny = true;
					++count;
				}
				cemuLog_log(LogType::Force, "[GCAdapter] Loaded {} script entries from {}", count, path);
			};

			// Multi-port script: `frame port btnHex [lx ly cx cy tl tr]`
			loadSinglePortFile(std::getenv("CEMU_GC_SCRIPT"), 0, true);
			// Per-port scripts: `frame btnHex [lx ly cx cy tl tr]`
			const char* portEnv[4] = {"CEMU_GC_P0_SCRIPT", "CEMU_GC_P1_SCRIPT", "CEMU_GC_P2_SCRIPT", "CEMU_GC_P3_SCRIPT"};
			for (uint8_t p = 0; p < GameCube::kNumPorts; ++p)
				loadSinglePortFile(std::getenv(portEnv[p]), p, false);

			// Optional explicit connected port count override (e.g. CEMU_GC_PORTS=2)
			if (const char* pe = std::getenv("CEMU_GC_PORTS"); pe && pe[0])
			{
				const int n = std::clamp(std::atoi(pe), 0, static_cast<int>(GameCube::kNumPorts));
				for (int p = 0; p < n; ++p)
				{
					table.portPresent[p] = true;
					table.hasAny = true;
				}
			}

			return table;
		}

		void MapNormalizedStickToGcBytes(float vx, float vy, int effMax, int maxRadius, int deadzone,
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

		void FinalizeMappedGcPad(GameCube::PadStatus& pad, uint16_t btns,
		                         float lx, float ly, float rx, float ry) noexcept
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
			if (Rollback::IsLocalGcTriggerFixEffective())
			{
				wiiunet::smash4::Smash4Pad s4 = wiiunet::smash4::map_raw_gc_to_smash4_pad(
					pad.buttons, pad.stickX, pad.stickY, pad.cStickX, pad.cStickY,
					pad.triggerL, pad.triggerR, wiiunet::smash4::RectangleProfile::Off);
				wiiunet::smash4::apply_local_gc_trigger_fix(s4, true, Rollback::GetLocalGcTriggerFixThreshold());
				pad.buttons = s4.buttons;
				pad.triggerL = wiiunet::smash4::unclamp_retail_trigger(s4.tl);
				pad.triggerR = wiiunet::smash4::unclamp_retail_trigger(s4.tr);
			}
			pad.preProcessed = true;
#endif
		}

		// Projects a canonical VPAD-bitmask virtual mapped pad (mapped_vpad / mapped_pro /
		// mapped_classic / mapped_wiimote / mapped_nunchuk / mapped_keyboard) through the
		// exact same shoulder-routing & digital-trigger pipeline as SampleFromMappedController.
		void ProjectVirtualMappedPadToGc(RollbackHarness::VirtualDeviceKind kind,
		                                 const Rollback::PadInput& in,
		                                 GameCube::PadStatus& outPad) noexcept
		{
			const uint32_t v = in.buttons;
			if (kind == RollbackHarness::VirtualDeviceKind::MappedWiimote)
			{
				// Sideways Wiimote: canonical D-pad/stick -> main stick, A/B/L/ZR -> GC A/B/L/Z
				float sx = in.lx;
				float sy = in.ly;
				if (sx == 0.0f && sy == 0.0f)
				{
					if (v & 0x0800u) sx -= 1.0f;
					if (v & 0x0400u) sx += 1.0f;
					if (v & 0x0200u) sy += 1.0f;
					if (v & 0x0100u) sy -= 1.0f;
				}
				uint16_t btns = 0u;
				if (v & 0x8000u) btns |= GameCube::BTN_A;
				if (v & 0x4000u) btns |= GameCube::BTN_B;
				if (v & 0x0020u) btns |= GameCube::BTN_L;
				if (v & (0x0010u | 0x0040u)) btns |= GameCube::BTN_Z;
				if (v & 0x0008u) btns |= GameCube::BTN_START;
				if (v & 0x0004u) btns |= GameCube::BTN_UP;
				FinalizeMappedGcPad(outPad, btns, sx, sy, 0.0f, 0.0f);
				return;
			}
			if (kind == RollbackHarness::VirtualDeviceKind::MappedNunchuk)
			{
				uint16_t btns = 0u;
				const bool aDown = (v & 0x8000u) != 0u;
				const bool zDown = (v & 0x0020u) != 0u;
				if (aDown && zDown)
					btns |= GameCube::BTN_Z;
				else
				{
					if (aDown) btns |= GameCube::BTN_A;
					if (zDown) btns |= GameCube::BTN_L;
				}
				if (v & 0x4000u) btns |= GameCube::BTN_B;
				if (v & 0x2000u) btns |= GameCube::BTN_X;
				if (v & 0x1000u) btns |= GameCube::BTN_Y;
				if (v & (0x0010u | 0x0040u | 0x0080u)) btns |= GameCube::BTN_Z;
				if (v & 0x0008u) btns |= GameCube::BTN_START;
				if (v & 0x0800u) btns |= GameCube::BTN_LEFT;
				if (v & 0x0400u) btns |= GameCube::BTN_RIGHT;
				if (v & 0x0100u) btns |= GameCube::BTN_DOWN;
				if (v & 0x0200u) btns |= GameCube::BTN_UP;
				FinalizeMappedGcPad(outPad, btns, in.lx, in.ly, 0.0f, 0.0f);
				return;
			}

			uint16_t btns = 0u;
			if (v & 0x8000u) btns |= GameCube::BTN_A;
			if (v & 0x4000u) btns |= GameCube::BTN_B;
			if (v & 0x2000u) btns |= GameCube::BTN_X;
			if (v & 0x1000u) btns |= GameCube::BTN_Y;
			if (v & 0x0800u) btns |= GameCube::BTN_LEFT;
			if (v & 0x0400u) btns |= GameCube::BTN_RIGHT;
			if (v & 0x0100u) btns |= GameCube::BTN_DOWN;
			if (v & 0x0200u) btns |= GameCube::BTN_UP;
			if (v & 0x0008u) btns |= GameCube::BTN_START;
			const auto routing = Rollback::GetActiveMappedShoulderRouting();
			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				(v & 0x0020u) != 0u,
				(v & 0x0010u) != 0u,
				(v & 0x0080u) != 0u,
				(v & 0x0040u) != 0u,
				(v & 0x0004u) != 0u,
				routing);
			FinalizeMappedGcPad(outPad, btns, in.lx, in.ly, in.rx, in.ry);
		}

		// Map a Cemu EmulatedController (VPAD, Pro, Classic, or Wiimote/Nunchuk) into a native
		// 8-bit GameCube::PadStatus. Resolves across InputManager slots 0..7 for online/local host
		// so controllers configured in controller1.xml..controller7.xml work seamlessly online.
		bool SampleFromMappedController(uint32 port, GameCube::PadStatus& outPad)
		{
			auto& im = InputManager::instance();
			const bool preferGlobal = (port == 0u) ||
			                          Rollback::IsNetConnected() ||
			                          OnlinePlugin::IsGameplayRollbackEnabled();
			std::array<bool, 8> slotPresent{};
			std::array<bool, 8> slotHasDevice{};
			std::array<uint8_t, 8> slotKind{};
			std::array<EmulatedControllerPtr, 8> ctrls{};
			for (size_t i = 0u; i < 8u; ++i)
			{
				ctrls[i] = im.get_controller(i);
				if (!ctrls[i])
					continue;
				slotPresent[i] = true;
				slotHasDevice[i] = !ctrls[i]->get_controllers().empty();
				switch (ctrls[i]->type())
				{
				case EmulatedController::Type::VPAD:    slotKind[i] = Rollback::kMappedCtrlKindVpad; break;
				case EmulatedController::Type::Pro:     slotKind[i] = Rollback::kMappedCtrlKindPro; break;
				case EmulatedController::Type::Classic: slotKind[i] = Rollback::kMappedCtrlKindClassic; break;
				case EmulatedController::Type::Wiimote: slotKind[i] = Rollback::kMappedCtrlKindWiimote; break;
				default:                                slotKind[i] = Rollback::kMappedCtrlKindNone; break;
				}
			}
			const int resolvedIdx = Rollback::ResolveMappedHostControllerSlot(
				slotPresent, slotHasDevice, slotKind, port, preferGlobal,
				static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource()));
			if (resolvedIdx < 0 || resolvedIdx >= 8 || !ctrls[static_cast<size_t>(resolvedIdx)])
				return false;
			auto ctrl = ctrls[static_cast<size_t>(resolvedIdx)];

			const auto routing = Rollback::GetActiveMappedShoulderRouting();
			uint16_t btns = 0;

			if (ctrl->type() == EmulatedController::Type::VPAD)
			{
				auto* vpad = static_cast<VPADController*>(ctrl.get());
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
				FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y);
				return true;
			}
			if (ctrl->type() == EmulatedController::Type::Pro)
			{
				auto* pro = static_cast<ProController*>(ctrl.get());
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
				FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y);
				return true;
			}
			if (ctrl->type() == EmulatedController::Type::Classic)
			{
				auto* cl = static_cast<ClassicController*>(ctrl.get());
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
				FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y);
				return true;
			}
			if (ctrl->type() == EmulatedController::Type::Wiimote)
			{
				auto* wii = static_cast<WiimoteController*>(ctrl.get());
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
					FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, 0.0f, 0.0f);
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
				FinalizeMappedGcPad(outPad, btns, sx, sy, 0.0f, 0.0f);
				return true;
			}
			return false;
		}
	} // namespace

	std::shared_ptr<GameCubeAdapterDevice> GetActiveGameCubeAdapter()
	{
		std::scoped_lock lk(g_activeAdapterMutex);
		return g_activeAdapter.lock();
	}

	void SetActiveGameCubeAdapter(const std::shared_ptr<GameCubeAdapterDevice>& dev)
	{
		std::scoped_lock lk(g_activeAdapterMutex);
		g_activeAdapter = dev;
	}

	bool GameCubeAdapterDevice::IsEmulationEnabled()
	{
		// Guarantee identical nsyshid WUP-028 & BaseSnapshot topology across peers during Smash 4 Online / Netplay,
		// even when CEMU_GC_ADAPTER=0 / SM4SHNET_GC_USB=0 isolates physical host USB!
		if (OnlinePlugin::IsGameplayRollbackEnabled() || Rollback::IsNetEnabled())
			return true;
		if (RollbackHarness::IsVirtualControllerActive() &&
		    RollbackHarness::GetVirtualControllerHub().HasVirtualGcDevice())
		{
			return true;
		}
		if (const char* e = std::getenv("CEMU_GC_ADAPTER"); e && e[0] == '0')
			return false;
		if (GetConfig().emulated_usb_devices.emulate_gamecube_adapter)
			return true;
		if (const char* e = std::getenv("CEMU_GC_ADAPTER"); e && e[0] && e[0] != '0')
			return true;
		if (const char* e = std::getenv("CEMU_NET_GC"); e && e[0] && e[0] != '0')
			return true;
		if (const char* e = std::getenv("CEMU_GC_SCRIPT"); e && e[0])
			return true;
		if (const char* e = std::getenv("CEMU_GC_P0_SCRIPT"); e && e[0])
			return true;
		if (const char* e = std::getenv("CEMU_GC_P1_SCRIPT"); e && e[0])
			return true;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		// Auto-attach emulated WUP-028 if a physical USB GameCube adapter is currently connected.
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0))
					return true;
			}
		}
#endif
		return false;
	}

	void GameCubeAdapterDevice::RecenterRawPad(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept
	{
		auto recenterStick = [](uint8_t val, uint8_t org) -> uint8_t {
			return static_cast<uint8_t>(std::clamp(128 + static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		auto recenterTrig = [](uint8_t val, uint8_t org) -> uint8_t {
			return static_cast<uint8_t>(std::clamp(static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		raw.stickX = recenterStick(raw.stickX, orig.stickX);
		raw.stickY = recenterStick(raw.stickY, orig.stickY);
		raw.cStickX = recenterStick(raw.cStickX, orig.cStickX);
		raw.cStickY = recenterStick(raw.cStickY, orig.cStickY);
		raw.triggerL = recenterTrig(raw.triggerL, orig.triggerL);
		raw.triggerR = recenterTrig(raw.triggerR, orig.triggerR);
	}

	bool GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(uint32& outPort)
	{
		outPort = 0u;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0))
				{
					for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
					{
						if (prov->device_connected(0, p))
						{
							outPort = p;
							return true;
						}
					}
				}
			}
		}
#endif
		return false;
	}

	uint32 GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort()
	{
		uint32 port = 0u;
		(void)TryDetectFirstConnectedPhysicalPort(port);
		return port;
	}

	void GameCubeAdapterDevice::NormalizeLocalPhysicalPad(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept
	{
		if (!raw.IsConnected())
			return;
#if defined(ENABLE_4GLORY_PLUGIN)
		const auto profile = Rollback::GetLocalRectangleProfile();
		const bool trigFix = Rollback::IsLocalGcTriggerFixEffective();
		const uint8_t trigThresh = Rollback::GetLocalGcTriggerFixThreshold();
		const bool digitalClickPassthrough = Rollback::IsLocalGcDigitalClickPassthroughAllowed();
		if (profile == wiiunet::smash4::RectangleProfile::Off)
		{
			// Real GCC: recenter relative to connect-time sanitized origin.
			RecenterRawPad(raw, orig);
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
		// never subtract connect-time origin (mode selection holds buttons at plug-in).
		const bool remapPplusTaunts =
			(profile == wiiunet::smash4::RectangleProfile::ProjectPlus) &&
			Rollback::GetLocalRectanglePplusTauntShield();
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
#else
		RecenterRawPad(raw, orig);
		raw.preProcessed = true;
#endif
	}

	void GameCubeAdapterDevice::InstallHardwareReportHook()
	{
		std::scoped_lock lk(g_reportHookMutex);
		g_hpadHookInstalled = true;
		SyncProviderReportHookLocked();
	}

	void GameCubeAdapterDevice::UninstallHardwareReportHook()
	{
		std::scoped_lock lk(g_reportHookMutex);
		g_hpadHookInstalled = false;
		SyncProviderReportHookLocked();
	}

	void GameCubeAdapterDevice::SetNetReportHook(NetReportHook hook)
	{
		std::scoped_lock lk(g_reportHookMutex);
		g_netReportHook.store(hook, std::memory_order_release);
		SyncProviderReportHookLocked();
	}

	void GameCubeAdapterDevice::PushSubframeSample(uint32 port, const GameCube::PadStatus& pad) noexcept
	{
		if (port >= GameCube::kNumPorts)
			return;
		std::scoped_lock lk(g_subframeRingMutex);
		g_subframeRings[port].Push(pad);
		g_subframeRingHasData.store(true, std::memory_order_release);
	}

	size_t GameCubeAdapterDevice::DrainSubframeRing(uint32 port, GameCube::PadStatus* outOldestFirst, size_t maxOut) noexcept
	{
		if (port >= GameCube::kNumPorts || !outOldestFirst || maxOut == 0u)
			return 0u;
		if (!g_subframeRingHasData.load(std::memory_order_acquire))
			return 0u;
		std::scoped_lock lk(g_subframeRingMutex);
		const size_t drained = g_subframeRings[port].DrainOldestFirst(outOldestFirst, maxOut);
		bool anyLeft = false;
		for (const auto& ring : g_subframeRings)
		{
			if (ring.Unread() != 0u)
			{
				anyLeft = true;
				break;
			}
		}
		if (!anyLeft)
			g_subframeRingHasData.store(false, std::memory_order_release);
		return drained;
	}

	void GameCubeAdapterDevice::FlushSubframeRings() noexcept
	{
		if (!g_subframeRingHasData.load(std::memory_order_acquire))
			return;
		std::scoped_lock lk(g_subframeRingMutex);
		for (auto& ring : g_subframeRings)
			ring.Clear();
		g_subframeRingHasData.store(false, std::memory_order_release);
	}

	bool GameCubeAdapterDevice::IsLiveSubframeRingAllowed()
	{
		if (Rollback::IsSessionRunning() || (Rollback::IsNetConnected() && OnlinePlugin::IsGameplayRollbackEligible()))
			return false;
		if (GetScriptTable().hasAny)
			return false;
		if (Rollback::IsReplayPlaybackActive())
			return false;
		if (Rollback::IsNetConnected() || RollbackHarness::IsRunning())
		{
			auto& vhub = RollbackHarness::GetVirtualControllerHub();
			for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
			{
				if (vhub.HasRawWup028Slot(static_cast<int>(p)))
					continue;
				GameCube::PadStatus rbPad{};
				if (Rollback::TryGetRollbackGCInput(static_cast<int32_t>(p), rbPad))
					return false;
			}
		}
		return true;
	}

	void GameCubeAdapterDevice::OnHardwareGCReport(uint32 adapter_index, uint32 port,
	                                               const GameCube::PadStatus& status,
	                                               GameCube::Clock::time_point timestamp)
	{
		const bool virtualRawPort = (adapter_index == 0u && port < GameCube::kNumPorts) &&
		                            RollbackHarness::IsVirtualControllerActive() &&
		                            RollbackHarness::GetVirtualControllerHub().HasRawWup028Slot(static_cast<int>(port));
		if (IsPhysicalGcUsbDisabledByEnv() && !virtualRawPort)
			return;
		const NetReportHook netHook = g_netReportHook.load(std::memory_order_acquire);
		const bool pushRing = (adapter_index == 0u && port < GameCube::kNumPorts && IsLiveSubframeRingAllowed());
		if (!pushRing && !netHook)
			return;

		GameCube::PadStatus processed = status;
		if (adapter_index == 0u && port < GameCube::kNumPorts)
		{
			const bool needNetPort = (netHook != nullptr) &&
				(!Rollback::IsNetConnected() || port == Rollback::GetLocalGCPhysicalPort());
			if (!pushRing && !needNetPort)
				return;

			GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
			if (virtualRawPort)
			{
				(void)RollbackHarness::GetVirtualControllerHub().TryGetRawWup028Origin(static_cast<int>(port), orig);
			}
			else
			{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					orig = prov->origin(0, port).value_or(GameCube::PadStatus::Neutral());
				}
#endif
			}
			NormalizeLocalPhysicalPad(processed, orig);
			if (pushRing)
				PushSubframeSample(port, processed);
		}
		if (netHook)
			netHook(adapter_index, port, processed, timestamp);
	}

	bool GameCubeAdapterDevice::SampleLocalHostPad(uint32 port, GameCube::PadStatus& outPad, bool allowMappedFallback)
	{
		if (port >= GameCube::kNumPorts)
			return false;

		// Zero-bleed VirtualControllerHub fast-path (strictly inert unless armed via --harness-port).
		if (RollbackHarness::IsVirtualControllerActive()) [[unlikely]]
		{
			RollbackHarness::VirtualDeviceKind vkind = RollbackHarness::VirtualDeviceKind::None;
			bool vconn = false;
			Rollback::PadInput vpad{};
			GameCube::PadStatus vgc{};
			GameCube::PadStatus vorig = GameCube::PadStatus::Neutral();
			if (RollbackHarness::GetVirtualControllerHub().TrySampleVirtualGcPort(
			        static_cast<int32_t>(port),
			        Rollback::GetBootSwapCount(),
			        Rollback::GetSimFrame(),
			        Rollback::IsSessionRunning(),
			        vkind, vconn, vpad, vgc, vorig))
			{
				if (!vconn)
					return false;
				if (vgc.bootZeroInvalid)
				{
					outPad = GameCube::PadStatus{};
					outPad.bootZeroInvalid = true;
					return true;
				}
				if (vkind == RollbackHarness::VirtualDeviceKind::Wup028Raw)
				{
					NormalizeLocalPhysicalPad(vgc, vorig);
					outPad = vgc;
					return true;
				}
				if (RollbackHarness::IsVirtualMappedDeviceKind(vkind))
				{
					if (!Rollback::ShouldAllowVirtualMappedGcProjection(allowMappedFallback))
						return false;
					ProjectVirtualMappedPadToGc(vkind, vpad, outPad);
					return true;
				}
				outPad = vgc;
				return true;
			}
		}

		// When an online/gameplay-rollback player is actively using VPAD or KPAD (Pro/Classic/
		// Wiimote/Keyboard), sample their mapped controller BEFORE checking physical WUP-028 so an
		// idle GameCube controller plugged into port 0 can never hijack them online.
		const bool preferMappedFirst = Rollback::ShouldPreferMappedOverPhysicalGc(
			allowMappedFallback,
			Rollback::IsNetConnected() || OnlinePlugin::IsGameplayRollbackEligible(),
			static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource()));
		if (preferMappedFirst && SampleFromMappedController(port, outPad))
			return true;

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0))
				{
					if (prov->device_connected(0, port))
					{
						GameCube::PadStatus raw = prov->input(0, port);
						if (!raw.IsConnected())
							return false;
						const GameCube::PadStatus orig = prov->origin(0, port).value_or(GameCube::PadStatus::Neutral());
						NormalizeLocalPhysicalPad(raw, orig);
						outPad = raw;
						return true;
					}
					// PhobGCC / rectangle all-zero boot-frame rejection: do not fall back to a
					// mapped controller while physical port is booting; propagate bootZeroInvalid
					// so nn_hpad HPADRead reports retail error = -6.
					if (prov->peek(0, port).bootZeroInvalid)
					{
						outPad = GameCube::PadStatus{};
						outPad.bootZeroInvalid = true;
						return true;
					}
				}
			}
		}
#endif
		if (allowMappedFallback && !preferMappedFirst)
			return SampleFromMappedController(port, outPad);
		return false;
	}

	GameCubeAdapterDevice::GameCubeAdapterDevice()
		: Device(kVendorId, kProductId, /*interfaceIndex*/ 0, /*interfaceSubClass*/ 0, /*protocol*/ 0)
	{
		// Exact WUP-028 USB interrupt endpoint packet sizes
		m_maxPacketSizeRX = static_cast<uint16>(GameCube::kAdapterInputPayloadSize); // 37
		m_maxPacketSizeTX = static_cast<uint16>(GameCube::kAdapterRumblePayloadSize); // 5
	}

	GameCubeAdapterDevice::~GameCubeAdapterDevice()
	{
		Close();
	}

	bool GameCubeAdapterDevice::Open()
	{
		if (!m_isOpened.exchange(true, std::memory_order_acq_rel))
		{
			cemuLog_log(LogType::Force, "[GCAdapter] Emulated WUP-028 (057e:0337) opened by guest");
		}
		return true;
	}

	void GameCubeAdapterDevice::Close()
	{
		if (m_isOpened.exchange(false, std::memory_order_acq_rel))
		{
			m_pollingActive.store(false, std::memory_order_release);
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (!IsPhysicalGcUsbDisabledByEnv())
			{
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					prov->reset_rumble(0);
				}
			}
#endif
		}
	}

	bool GameCubeAdapterDevice::IsOpened()
	{
		return m_isOpened.load(std::memory_order_acquire);
	}

	void GameCubeAdapterDevice::SampleEffectivePorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts)
	{
		outPorts.fill(GameCube::PadStatus{});

		// 1. Deterministic rollback session inputs take top priority for ports 0..3 when active.
		//    Skip rollback override for raw WUP-028 virtual slots outside active netplay/lockstep
		//    so wup028_raw exercises NormalizeLocalPhysicalPad / bootZeroInvalid / subframe rings.
		bool anyRollbackGC = false;
		const bool vctrlArmed = RollbackHarness::IsVirtualControllerActive();
		const bool inLockstep = Rollback::IsNetConnected() || Rollback::IsSessionRunning();
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
		{
			if (!inLockstep && vctrlArmed &&
			    RollbackHarness::GetVirtualControllerHub().HasRawWup028Slot(static_cast<int>(p)))
			{
				continue;
			}
			GameCube::PadStatus rbPad{};
			if (Rollback::TryGetRollbackGCInput(static_cast<int32_t>(p), rbPad))
			{
				outPorts[p] = rbPad;
				anyRollbackGC = true;
			}
		}
		if (anyRollbackGC)
		{
			if (!Rollback::IsNetConnected() && !Rollback::IsSessionRunning())
				OnlinePlugin::FilterGCAdapterPorts(outPorts);
			return;
		}

		// 2. Headless script inputs (CEMU_GC_SCRIPT / CEMU_GC_P{0..3}_SCRIPT)
		const auto& script = GetScriptTable();
		if (script.hasAny)
		{
			const uint64_t f = FrameTelemetry::CurrentFrame();
			for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
			{
				if (!script.portPresent[p])
					continue;
				auto it = script.frames[p].find(f);
				if (it != script.frames[p].end())
					outPorts[p] = it->second;
				else
					outPorts[p] = GameCube::PadStatus::Neutral();
			}
			return;
		}

		// 3. During rollback netplay or active simulation lockstep, never sample non-deterministic host USB
		//    if no script/rollback GC input is active. Keep active rollback GC slots connected and neutral
		//    across pre-Frame-0 launch (after CompleteHandshake sets IsNetConnected()=true and before
		//    StepSession() delivers Frame 0) so guest PadManager never sees an HPAD unplug blackout.
		//    Outside active lockstep (e.g. free-running Online menus/CSS/SSS), allow live GC controllers!
		if (Rollback::FillPreFrameZeroRollbackGcPorts(
		        Rollback::IsSessionRunning(),
		        Rollback::IsNetConnected(),
		        OnlinePlugin::IsGameplayRollbackEligible(),
		        Rollback::GetNetActiveSlotMask(),
		        Rollback::GetGCModeSlotMask(),
		        outPorts))
		{
			return;
		}

		// 4. Live play: prefer physical USB WUP-028 adapter ports; optionally map Cemu controllers on empty ports.
		const bool mapFallback = GetConfig().emulated_usb_devices.gamecube_adapter_map_controllers;
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
		{
			GameCube::PadStatus pad{};
			if (SampleLocalHostPad(p, pad, mapFallback))
				outPorts[p] = pad;
		}
		OnlinePlugin::FilterGCAdapterPorts(outPorts);
	}

	void GameCubeAdapterDevice::ForwardPortRumble(uint32 port, bool rumble)
	{
		if (port >= GameCube::kNumPorts)
			return;
		// Never buzz physical hardware motors during rollback re-simulation or automated/scripted runs.
		if (IsPhysicalGcUsbDisabledByEnv() || ShouldSuppressHostRumble())
			return;
		if (Rollback::IsNetConnected() && !Rollback::ShouldDeliverHostRumbleForSlot(static_cast<int>(port)))
			return;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
			{
				const uint32 hostPort = Rollback::IsNetConnected() ? Rollback::GetLocalGCPhysicalPort() : port;
				if (hostPort < GameCube::kNumPorts)
				{
					const bool portEnabled = GetConfig().emulated_usb_devices.gamecube_adapter_rumble[hostPort];
					prov->set_rumble_state(0, hostPort, portEnabled && rumble);
				}
			}
		}
#endif
	}

	void GameCubeAdapterDevice::SyncHostRumbleFromState()
	{
		if (IsPhysicalGcUsbDisabledByEnv() || ShouldSuppressHostRumble())
			return;
		auto dev = GetActiveGameCubeAdapter();
		if (!dev)
			return;
		std::array<uint8_t, GameCube::kNumPorts> st{};
		{
			std::scoped_lock lk(dev->m_mutex);
			st = dev->m_rumbleState;
		}
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
			{
				const auto& cfg = GetConfig().emulated_usb_devices;
				if (Rollback::IsNetConnected())
				{
					const int localSlot = Rollback::GetLocalPlayerSlot();
					const uint32 hostPort = Rollback::GetLocalGCPhysicalPort();
					const bool want = (localSlot >= 0 && localSlot < static_cast<int>(GameCube::kNumPorts)) && (st[localSlot] == 1);
					for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
					{
						const bool on = (i == hostPort) && cfg.gamecube_adapter_rumble[i] && want;
						prov->set_rumble_state(0, i, on);
					}
				}
				else
				{
					for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
						prov->set_rumble_state(0, i, cfg.gamecube_adapter_rumble[i] && (st[i] == 1));
				}
			}
		}
#endif
	}

	void GameCubeAdapterDevice::StopAllHostRumble()
	{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (IsPhysicalGcUsbDisabledByEnv())
			return;
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
				prov->reset_rumble(0);
		}
#endif
	}

	void GameCubeAdapterDevice::SampleAllPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts)
	{
		SampleEffectivePorts(outPorts);
	}

	bool GameCubeAdapterDevice::FillReportDeterministic(uint8* outBuf, uint32 maxLen, uint32& outBytes)
	{
		if (!outBuf || maxLen < GameCube::kAdapterInputPayloadSize)
			return false;
		std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
		SampleAllPorts(ports);
		uint8_t report[GameCube::kAdapterInputPayloadSize]{};
		GameCube::EncodeAdapterReport(ports, report);
		Rollback::EnsureWritable(outBuf, GameCube::kAdapterInputPayloadSize);
		std::memcpy(outBuf, report, GameCube::kAdapterInputPayloadSize);
		outBytes = static_cast<uint32>(GameCube::kAdapterInputPayloadSize);
		return true;
	}

	void GameCubeAdapterDevice::ApplyRumbleCommand(const uint8* data, uint32 len)
	{
		if (!data || len == 0)
			return;

		if (data[0] == 0x13)
		{
			if (!m_pollingActive.exchange(true, std::memory_order_acq_rel))
				cemuLog_log(LogType::Force, "[GCAdapter] Guest enabled WUP-028 polling (0x13)");
			return;
		}

		if (data[0] == 0x11 && len >= GameCube::kAdapterRumblePayloadSize)
		{
			{
				std::scoped_lock lk(m_mutex);
				for (size_t i = 0; i < GameCube::kNumPorts; ++i)
					m_rumbleState[i] = data[1 + i];
			}
			// Never buzz physical hardware motors during rollback re-simulation or automated/scripted runs.
			if (IsPhysicalGcUsbDisabledByEnv() || ShouldSuppressHostRumble())
				return;

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0))
				{
					const auto& cfg = GetConfig().emulated_usb_devices;
					if (Rollback::IsNetConnected())
					{
						const int localSlot = Rollback::GetLocalPlayerSlot();
						const uint32 hostPort = Rollback::GetLocalGCPhysicalPort();
						const bool want = (localSlot >= 0 && localSlot < static_cast<int>(GameCube::kNumPorts)) && (data[1 + localSlot] == 1);
						for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
						{
							const bool on = (i == hostPort) && cfg.gamecube_adapter_rumble[i] && want;
							prov->set_rumble_state(0, i, on);
						}
					}
					else
					{
						for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
						{
							const bool portEnabled = cfg.gamecube_adapter_rumble[i];
							prov->set_rumble_state(0, i, portEnabled && (data[1 + i] == 1));
						}
					}
				}
			}
#endif
		}
	}

	void GameCubeAdapterDevice::HandleWriteDeterministic(const uint8* data, uint32 len)
	{
		ApplyRumbleCommand(data, len);
	}

	Device::ReadResult GameCubeAdapterDevice::Read(ReadMessage* message)
	{
		if (!message || !message->data || message->length < GameCube::kAdapterInputPayloadSize)
			return ReadResult::Error;

		// Pace non-rollback reads to avoid busy-spinning the guest HID callback thread.
		// Match real WUP-028 125 Hz (8ms) cadence, or faster (~2ms) if an overclocked physical adapter is active.
		int sleepMs = 8;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0) && prov->get_poll_rate(0) > 200.0)
					sleepMs = 2;
			}
		}
#endif
		std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));

		if (!IsOpened())
			return ReadResult::Error;

		uint32 bytes = 0;
		if (!FillReportDeterministic(message->data, message->length, bytes))
			return ReadResult::Error;
		message->bytesRead = static_cast<sint32>(bytes);
		return ReadResult::Success;
	}

	Device::WriteResult GameCubeAdapterDevice::Write(WriteMessage* message)
	{
		if (!message || !message->data)
			return WriteResult::Error;
		ApplyRumbleCommand(message->data, message->length);
		message->bytesWritten = static_cast<sint32>(message->length);
		return WriteResult::Success;
	}

	bool GameCubeAdapterDevice::GetDescriptor(uint8 descType,
	                                          uint8 /*descIndex*/,
	                                          uint16 /*lang*/,
	                                          uint8* output,
	                                          uint32 outputMaxLength)
	{
		if (!output || outputMaxLength == 0)
			return false;
		if (descType != 0x02)
		{
			std::memset(output, 0, outputMaxLength);
			return false;
		}
		// Standard WUP-028 0x29-byte USB Configuration Descriptor (bLength > 0 so HID scanners never loop).
		uint8 desc[0x29]{};
		uint8* p = desc;
		// Configuration descriptor (9 bytes)
		p[0] = 9; p[1] = 0x02;
		*reinterpret_cast<uint16be*>(p + 2) = 0x0029;
		p[4] = 1; p[5] = 1; p[6] = 0; p[7] = 0x80; p[8] = 0xFA;
		p += 9;
		// Interface descriptor (9 bytes)
		p[0] = 9; p[1] = 0x04; p[2] = 0; p[3] = 0; p[4] = 2; p[5] = 3; p[6] = 0; p[7] = 0; p[8] = 0;
		p += 9;
		// HID descriptor (9 bytes)
		p[0] = 9; p[1] = 0x21;
		*reinterpret_cast<uint16be*>(p + 2) = 0x0111;
		p[4] = 0x00; p[5] = 0x01; p[6] = 0x22;
		*reinterpret_cast<uint16be*>(p + 7) = 0x0025;
		p += 9;
		// Endpoint 0x81 IN (7 bytes, 37-byte interrupt)
		p[0] = 7; p[1] = 0x05; p[2] = 0x81; p[3] = 0x03;
		*reinterpret_cast<uint16be*>(p + 4) = static_cast<uint16>(GameCube::kAdapterInputPayloadSize);
		p[6] = 0x01;
		p += 7;
		// Endpoint 0x02 OUT (7 bytes, 5-byte interrupt)
		p[0] = 7; p[1] = 0x05; p[2] = 0x02; p[3] = 0x03;
		*reinterpret_cast<uint16be*>(p + 4) = static_cast<uint16>(GameCube::kAdapterRumblePayloadSize);
		p[6] = 0x01;

		const uint32 copyLen = std::min<uint32>(outputMaxLength, sizeof(desc));
		std::memcpy(output, desc, copyLen);
		if (outputMaxLength > copyLen)
			std::memset(output + copyLen, 0, outputMaxLength - copyLen);
		return true;
	}

	bool GameCubeAdapterDevice::SetIdle(uint8 /*ifIndex*/, uint8 /*reportId*/, uint8 /*duration*/)
	{
		return true;
	}

	bool GameCubeAdapterDevice::SetProtocol(uint8 /*ifIndex*/, uint8 /*protocol*/)
	{
		return true;
	}

	bool GameCubeAdapterDevice::SetReport(ReportMessage* message)
	{
		if (message && message->data && message->length > 0)
			ApplyRumbleCommand(message->data, message->length);
		return true;
	}

	void GameCubeAdapterDevice::CaptureRollbackState(std::vector<uint8_t>& out) const
	{
		std::scoped_lock lk(m_mutex);
		const size_t base = out.size();
		out.resize(base + 2 + GameCube::kNumPorts);
		out[base + 0] = m_isOpened.load(std::memory_order_acquire) ? 1u : 0u;
		out[base + 1] = m_pollingActive.load(std::memory_order_acquire) ? 1u : 0u;
		std::memcpy(out.data() + base + 2, m_rumbleState.data(), GameCube::kNumPorts);
	}

	void GameCubeAdapterDevice::RestoreRollbackState(const uint8_t*& p, const uint8_t* end)
	{
		if (static_cast<size_t>(end - p) < 2 + GameCube::kNumPorts)
			return;
		std::scoped_lock lk(m_mutex);
		m_isOpened.store(p[0] != 0, std::memory_order_release);
		m_pollingActive.store(p[1] != 0, std::memory_order_release);
		std::memcpy(m_rumbleState.data(), p + 2, GameCube::kNumPorts);
		p += 2 + GameCube::kNumPorts;
	}
} // namespace nsyshid
