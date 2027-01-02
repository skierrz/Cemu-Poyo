#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/OS/libs/nsyshid/GcNeutralRecalibrator.h"
#include "Cafe/OS/libs/nsyshid/MappedControllerToGc.h"
#include "WindowSystem.h"

#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/Rollback/SubframeInputHistory.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/ForGlory/SubframeSelfTestInjector.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#endif
#include "config/CemuConfig.h"
#include "input/GcUsbIsolationPolicy.h"
#include "input/InputManager.h"
#include "input/api/Controller.h"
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

namespace Rollback
{
	uint32_t GetActiveLocalKpadChannel() noexcept;
}

namespace nsyshid
{
	namespace
	{
		std::mutex g_activeAdapterMutex;
		std::weak_ptr<GameCubeAdapterDevice> g_activeAdapter;

		// Host-only 16-entry per-port sub-frame ring buffer for live nn_hpad HPADRead across
		// Adapter 0 (channels 0..3) and Adapter 1 (channels 4..7).
		// (NEVER serialized in rollback savestates; flushed on rollback start & shutdown).
		std::mutex g_subframeRingMutex;
		std::atomic<bool> g_subframeRingHasData{false};
		std::array<GameCube::SubframeRing<GameCube::PadStatus, GameCubeAdapterDevice::kSubframeRingCapacity>, GameCubeAdapterDevice::kTotalGcPorts> g_subframeRings{};

		std::mutex g_reportHookMutex;
		bool g_hpadHookInstalled = false;
		bool g_providerReportHookActive = false;
		std::atomic<GameCubeAdapterDevice::NetReportHook> g_netReportHook{nullptr};

		struct MonotonicGcSample
		{
			GameCube::PadStatus pad{};
			uint32_t rawMappedVpad = 0u;
		};

		// Host-only PadMonotonic tracker for scheduled due-time online reads (W1.3 + W1.4).
		// Never serialized in rollback savestates; reset on every session start/stop.
		std::mutex g_padMonotonicMutex;
		Rollback::PadMonotonicTracker<MonotonicGcSample, GameCubeAdapterDevice::kTotalGcPorts> g_padMonotonicTracker{};

		// Host-only G2.1-safe per-port X+Y+Start (3.0s) neutral recalibrator.
		// Applied strictly pre-wire before NormalizeLocalPhysicalPad -> zero desync risk.
		std::mutex g_recalibratorMutex;
		GcNeutralRecalibrator<GameCubeAdapterDevice::kTotalGcPorts> g_neutralRecalibrator{};

		int64_t SteadyNowNs() noexcept
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(
				GameCube::Clock::now().time_since_epoch()).count();
		}

		GameCube::PadStatus ObserveAndResolvePhysicalOrigin(uint32 chan,
		                                                    const GameCube::PadStatus& raw,
		                                                    const GameCube::PadStatus& providerOrigin,
		                                                    int64_t nowNs)
		{
			GameCube::PadStatus effectiveOrigin = providerOrigin;
			bool recalibrated = false;
			{
				std::scoped_lock lk(g_recalibratorMutex);
				g_neutralRecalibrator.ObserveAndResolveOrigin(
					chan, raw, providerOrigin, nowNs, effectiveOrigin, recalibrated);
			}
			if (recalibrated)
			{
				cemuLog_log(LogType::Force,
					"[GCAdapter] Port {} neutral recalibrated via X+Y+Start (stick=({},{}) cstick=({},{}) trig=({},{}))",
					chan + 1u,
					static_cast<unsigned>(effectiveOrigin.stickX),
					static_cast<unsigned>(effectiveOrigin.stickY),
					static_cast<unsigned>(effectiveOrigin.cStickX),
					static_cast<unsigned>(effectiveOrigin.cStickY),
					static_cast<unsigned>(effectiveOrigin.triggerL),
					static_cast<unsigned>(effectiveOrigin.triggerR));
				LatteOverlay_pushNotification(
					"GameCube Port " + std::to_string(chan + 1u) + " neutral recalibrated",
					2500);
			}
			return effectiveOrigin;
		}

		// Host-shadow motor command state per GC port (0..7), updated by both nn_hpad::HPADControlMotor
		// (ForwardPortRumble) and nsyshid 0x11 packets (ApplyRumbleCommand) so post-resimulation
		// SyncHostRumbleFromState works identically for physical WUP-028 and mapped controllers.
		std::array<std::atomic<uint8_t>, GameCubeAdapterDevice::kTotalGcPorts> g_lastMotorState{};

		void ForwardMappedHostRumble(bool rumbleOn)
		{
			auto& im = InputManager::instance();
			std::array<EmulatedControllerPtr, 8> slots{};
			for (size_t i = 0u; i < slots.size(); ++i)
				slots[i] = im.get_controller(i);
			EmulatedControllerPtr activeKpad;
			const uint32_t activeCh = Rollback::GetActiveLocalKpadChannel();
			if (activeCh < InputManager::kMaxWPADControllers)
				activeKpad = im.get_wpad_controller(activeCh);
			const uint8_t activeSrc = static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource());
			(void)DeliverMappedHostRumbleToSlots(slots, activeKpad, activeSrc, rumbleOn);
		}

		void StopAllMappedHostRumble()
		{
			auto& im = InputManager::instance();
			for (size_t i = 0u; i < InputManager::kMaxVPADControllers; ++i)
			{
				if (auto vpad = im.get_vpad_controller(i))
					ApplyMotorStateToMappedController(*vpad, false);
			}
			for (size_t i = 0u; i < InputManager::kMaxWPADControllers; ++i)
			{
				if (auto wpad = im.get_wpad_controller(i))
					ApplyMotorStateToMappedController(*wpad, false);
			}
		}

		// Per-port WUP-028 stick range calibration state (lock-free atomic loads on the
		// 1000 Hz USB reader thread; bridges explicit non-default <api>GameCube</api>
		// <axis><range> / <rotation><range> overrides from InputManager at <= 4 Hz).
		struct PhysicalPortRangeState
		{
			std::atomic<bool> explicitOverride{ false };
			std::atomic<float> explicitMainScale{ kDefaultPhysicalStickRangeScale };
			std::atomic<float> explicitCStickScale{ kDefaultPhysicalStickRangeScale };
			std::atomic<float> bridgedMainScale{ kDefaultPhysicalStickRangeScale };
			std::atomic<float> bridgedCStickScale{ kDefaultPhysicalStickRangeScale };
			std::atomic<float> lastLoggedMainScale{ kDefaultPhysicalStickRangeScale };
			std::atomic<float> lastLoggedCStickScale{ kDefaultPhysicalStickRangeScale };
		};
		std::array<PhysicalPortRangeState, GameCubeAdapterDevice::kTotalGcPorts> g_portRangeStates{};
		std::atomic<int64_t> g_lastRangeBridgeRefreshMs{ 0 };

		void LogPortStickRangeScaleIfChanged(uint32 chan, float mainScale, float cStickScale, const char* source)
		{
			if (chan >= GameCubeAdapterDevice::kTotalGcPorts)
				return;
			auto& st = g_portRangeStates[chan];
			const float prevMain = st.lastLoggedMainScale.load(std::memory_order_relaxed);
			const float prevC = st.lastLoggedCStickScale.load(std::memory_order_relaxed);
			if (std::fabs(mainScale - prevMain) < 0.005f && std::fabs(cStickScale - prevC) < 0.005f)
				return;
			st.lastLoggedMainScale.store(mainScale, std::memory_order_relaxed);
			st.lastLoggedCStickScale.store(cStickScale, std::memory_order_relaxed);
			const uint32 adapterIndex = chan / static_cast<uint32>(GameCube::kNumPorts);
			const uint32 subPort = chan % static_cast<uint32>(GameCube::kNumPorts);
			cemuLog_log(LogType::Force,
				"[GCAdapter] WUP-028 adapter {} port {} stick range calibration: main={:.3f}x cstick={:.3f}x (source={})",
				adapterIndex, subPort + 1u, mainScale, cStickScale, source);
		}

		void GetEffectivePortStickRangeScales(uint32 chan, float& outMainScale, float& outCStickScale) noexcept
		{
			outMainScale = kDefaultPhysicalStickRangeScale;
			outCStickScale = kDefaultPhysicalStickRangeScale;
			if (chan >= GameCubeAdapterDevice::kTotalGcPorts)
				return;
			const auto& st = g_portRangeStates[chan];
			if (st.explicitOverride.load(std::memory_order_acquire))
			{
				outMainScale = st.explicitMainScale.load(std::memory_order_relaxed);
				outCStickScale = st.explicitCStickScale.load(std::memory_order_relaxed);
				return;
			}
			outMainScale = st.bridgedMainScale.load(std::memory_order_acquire);
			outCStickScale = st.bridgedCStickScale.load(std::memory_order_acquire);
		}

		void RefreshInputManagerGcRangeCacheIfDue()
		{
			const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
			int64_t prevMs = g_lastRangeBridgeRefreshMs.load(std::memory_order_relaxed);
			if (prevMs != 0 && (nowMs - prevMs) < 250)
				return;
			if (!g_lastRangeBridgeRefreshMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel))
				return;
			GameCubeAdapterDevice::RefreshPortStickRangeScalesFromInputManager();
		}

		bool IsPhysicalGcUsbDisabledByEnv() noexcept
		{
			return ShouldDisablePhysicalGcUsbFromEnv();
		}

		void SyncProviderReportHookLocked()
		{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			const bool want = g_hpadHookInstalled || (g_netReportHook.load(std::memory_order_acquire) != nullptr);
			if (IsPhysicalGcUsbDisabledByEnv() || (!want && !g_providerReportHookActive))
				return;
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				prov->set_report_hook(want ? &GameCubeAdapterDevice::OnHardwareGCReport : nullptr);
				g_providerReportHookActive = want;
			}
#endif
		}

		struct GCScriptEntry
		{
			uint64_t frame = 0;
			uint8_t port = 0;
			GameCube::PadStatus pad{};
		};

		bool IsScriptedHostRumbleDisabled()
		{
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

		Rollback::HostRumbleCommandPolicy CurrentHostRumblePolicy()
		{
			return Rollback::EvaluateHostRumbleCommandPolicy(
				Rollback::IsResimulating(),
				OnlinePlugin::IsRumbleDisabled(),
				Rollback::IsReplayPlaybackActive(),
				Rollback::IsSpectatePlaybackActive(),
				IsScriptedHostRumbleDisabled());
		}

		bool ShouldSuppressHostRumble()
		{
			return CurrentHostRumblePolicy() != Rollback::HostRumbleCommandPolicy::Allow;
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

		void FinalizeMappedGcPadForLocalHost(GameCube::PadStatus& pad, uint16_t btns,
		                                     float lx, float ly, float rx, float ry) noexcept
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			FinalizeMappedGcPad(pad, btns, lx, ly, rx, ry,
			                    Rollback::IsLocalGcTriggerFixEffective(),
			                    Rollback::GetLocalGcTriggerFixThreshold(),
			                    Rollback::GetLocalRectangleProfile());
#else
			FinalizeMappedGcPad(pad, btns, lx, ly, rx, ry, false, 0u);
#endif
		}

		// Projects a canonical VPAD-bitmask virtual mapped pad (mapped_vpad / mapped_pro /
		// mapped_classic / mapped_wiimote / mapped_nunchuk / mapped_keyboard) through the
		// exact same shoulder-routing & digital-trigger pipeline as SampleFromMappedController.
		void ProjectVirtualMappedPadToGc(RollbackHarness::VirtualDeviceKind kind,
		                                 const Rollback::PadInput& in,
		                                 GameCube::PadStatus& outPad,
		                                 uint32_t* rawMappedVpadOut = nullptr,
		                                 bool updateGlobalHold = true) noexcept
		{
			if (rawMappedVpadOut)
				*rawMappedVpadOut = 0u;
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
				Rollback::SetLastLocalMappedVpadHold(0u);
				FinalizeMappedGcPadForLocalHost(outPad, btns, sx, sy, 0.0f, 0.0f);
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
				Rollback::SetLastLocalMappedVpadHold(0u);
				FinalizeMappedGcPadForLocalHost(outPad, btns, in.lx, in.ly, 0.0f, 0.0f);
				return;
			}

			if (updateGlobalHold)
				Rollback::SetLastLocalMappedVpadHold(v);
			if (rawMappedVpadOut)
				*rawMappedVpadOut = v;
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
			FinalizeMappedGcPadForLocalHost(outPad, btns, in.lx, in.ly, in.rx, in.ry);
		}

		std::atomic<int64_t> g_lastMappedReconnectAttemptMs{ 0 };

		bool HasConnectedHostDevice(EmulatedController& ctrl, bool allowThrottledReconnect)
		{
			bool anyDisconnectedReconnectable = false;
			for (const auto& dev : ctrl.get_controllers())
			{
				if (!dev)
					continue;
				if (dev->is_connected())
					return true;
				const InputAPI::Type api = dev->api();
				if (api == InputAPI::SDLController ||
				    api == InputAPI::XInput ||
				    api == InputAPI::DirectInput ||
				    api == InputAPI::Wiimote)
				{
					anyDisconnectedReconnectable = true;
				}
			}
			if (allowThrottledReconnect && anyDisconnectedReconnectable)
			{
				const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count();
				int64_t prevMs = g_lastMappedReconnectAttemptMs.load(std::memory_order_relaxed);
				if ((nowMs - prevMs) >= 500 &&
				    g_lastMappedReconnectAttemptMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel))
				{
					for (const auto& dev : ctrl.get_controllers())
					{
						if (!dev || dev->is_connected())
							continue;
						const InputAPI::Type api = dev->api();
						if (api == InputAPI::SDLController ||
						    api == InputAPI::XInput ||
						    api == InputAPI::DirectInput ||
						    api == InputAPI::Wiimote)
						{
							if (dev->connect() && dev->is_connected())
								return true;
						}
					}
				}
			}
			return false;
		}

		// Map a Cemu EmulatedController (VPAD, Pro, Classic, or Wiimote/Nunchuk) into a native
		// 8-bit GameCube::PadStatus. Resolves across InputManager slots 0..7 for online/local host
		// so controllers configured in controller1.xml..controller7.xml work seamlessly online.
		bool SampleFromMappedController(uint32 port, GameCube::PadStatus& outPad,
		                                uint32_t* rawMappedVpadOut = nullptr,
		                                bool updateGlobalHold = true)
		{
			if (rawMappedVpadOut)
				*rawMappedVpadOut = 0u;
			// Opt-in 1000 Hz virtual mapped (KPAD/VPAD) self-test feed driven by InputManager::update_thread().
			// Strictly inert unless FORGLORY_SELFTEST_SUBFRAME_SCRIPT is explicitly armed in Mapped1000Hz mode.
			{
				auto& sfRt = Rollback::GetSubframeSelfTestRuntime();
				if (sfRt.armed.load(std::memory_order_acquire) &&
				    sfRt.activeMode.load(std::memory_order_acquire) == static_cast<uint8_t>(Rollback::SubframeSelfTestMode::Mapped1000Hz)) [[unlikely]]
				{
					Rollback::VirtualMappedSubframeState mp{};
					if (sfRt.core.TryReadLatestMapped(mp))
					{
						Rollback::PadInput vpad{};
						vpad.buttons = mp.vpadButtons;
						vpad.lx = mp.lx;
						vpad.ly = mp.ly;
						vpad.rx = mp.rx;
						vpad.ry = mp.ry;
						ProjectVirtualMappedPadToGc(
							RollbackHarness::VirtualDeviceKind::MappedPro,
							vpad,
							outPad,
							rawMappedVpadOut,
							updateGlobalHold);
						return true;
					}
				}
			}
			auto& im = InputManager::instance();
			const bool preferGlobal = (port == 0u) ||
			                          Rollback::IsNetConnected() ||
			                          OnlinePlugin::IsGameplayRollbackEnabled();
			const uint8_t activeSrc = static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource());
			EmulatedControllerPtr ctrl;

			// When actively playing on a KPAD channel (padSlot 2..8 -> KPAD ch 0..6),
			// prefer that exact live connected mapped WPAD controller so a disconnected or
			// unmapped placeholder in controller0.xml/controller1.xml can never shadow it.
			if (preferGlobal && activeSrc == Rollback::kLocalPadSourceKpad)
			{
				const uint32_t activeCh = Rollback::GetActiveLocalKpadChannel();
				if (activeCh < InputManager::kMaxWPADControllers)
				{
					if (auto activeWpad = im.get_wpad_controller(activeCh))
					{
						if (HasAnyConfiguredMapping(*activeWpad) &&
						    HasConnectedHostDevice(*activeWpad, /*allowThrottledReconnect=*/true))
						{
							ctrl = std::move(activeWpad);
						}
					}
				}
			}

			if (!ctrl)
			{
				std::array<EmulatedControllerPtr, 8> ctrls{};
				std::array<bool, 8> slotConnected{};
				for (size_t i = 0u; i < 8u; ++i)
				{
					ctrls[i] = im.get_controller(i);
					if (!ctrls[i])
						continue;
					if (HasAnyConfiguredMapping(*ctrls[i]) && !ctrls[i]->get_controllers().empty())
						slotConnected[i] = HasConnectedHostDevice(*ctrls[i], preferGlobal);
				}
				ctrl = SelectMappedHostControllerFromSlots(
					ctrls, nullptr, port, preferGlobal, activeSrc, &slotConnected);
				if (!ctrl)
					return false;
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			const bool trigFix = Rollback::IsLocalGcTriggerFixEffective();
			const uint8_t trigThresh = Rollback::GetLocalGcTriggerFixThreshold();
			const auto rectProfile = Rollback::GetLocalRectangleProfile();
#else
			const bool trigFix = false;
			const uint8_t trigThresh = 0u;
#endif
			uint32_t rawVpadButtons = 0u;
			const bool ok = SampleMappedEmulatedController(
				*ctrl,
				WindowSystem::InputConfigWindowHasFocus(),
				Rollback::GetActiveMappedShoulderRouting(),
				trigFix,
				trigThresh,
				outPad,
				&rawVpadButtons
#if defined(ENABLE_4GLORY_PLUGIN)
				, rectProfile
#endif
				);
			if (ok)
			{
				if (rawMappedVpadOut)
					*rawMappedVpadOut = rawVpadButtons;
				if (updateGlobalHold)
					Rollback::SetLastLocalMappedVpadHold(rawVpadButtons);
			}
			return ok;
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
		if (Smash4Online::GetCachedSelfTestPadConfig().mode == Smash4Online::SelfTestPadMode::GcPort) [[unlikely]]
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
		// Auto-attach emulated WUP-028 if any physical USB GameCube adapter (0 or 1) is connected.
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0) || prov->is_connected(1))
					return true;
			}
		}
#endif
		return false;
	}

	bool GameCubeAdapterDevice::IsPhysicalAdapterConnected(uint32 adapterIndex)
	{
		if (adapterIndex >= kMaxSupportedAdapters)
			return false;
		const auto stPad = Smash4Online::GetCachedSelfTestPadConfig();
		if (stPad.mode == Smash4Online::SelfTestPadMode::GcPort) [[unlikely]]
			return adapterIndex == (stPad.gcPort / static_cast<uint32>(GameCube::kNumPorts));
		if (stPad.mode == Smash4Online::SelfTestPadMode::MappedKpad) [[unlikely]]
			return false;
		if (RollbackHarness::IsVirtualControllerActive()) [[unlikely]]
		{
			auto& vhub = RollbackHarness::GetVirtualControllerHub();
			const uint32 base = adapterIndex * static_cast<uint32>(GameCube::kNumPorts);
			for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
			{
				RollbackHarness::VirtualDeviceKind vkind = RollbackHarness::VirtualDeviceKind::None;
				bool vconn = false;
				Rollback::PadInput vpad{};
				GameCube::PadStatus vgc{};
				GameCube::PadStatus vorig{};
				if (vhub.TrySampleVirtualGcPort(
				        static_cast<int32_t>(base + p),
				        Rollback::GetBootSwapCount(),
				        Rollback::GetSimFrame(),
				        Rollback::IsSessionRunning(),
				        vkind, vconn, vpad, vgc, vorig) &&
				    vconn)
				{
					return true;
				}
			}
		}
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				return prov->is_connected(adapterIndex);
			}
		}
#endif
		return false;
	}

	void GameCubeAdapterDevice::RecenterRawPad(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept
	{
		RecenterRawGcPad(raw, orig);
	}

	GameCubeAdapterDevice::PhysicalAdapterPollStats GameCubeAdapterDevice::GetPhysicalAdapterPollStats(uint32 adapterIndex)
	{
		PhysicalAdapterPollStats stats{};
		if (adapterIndex >= kMaxSupportedAdapters)
			return stats;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(adapterIndex))
				{
					stats.connected = true;
					stats.pollRateHz = prov->get_poll_rate(adapterIndex);
					stats.reducedRate = prov->is_reading_at_reduced_rate(adapterIndex);
				}
				else if (prov->get_adapter_status(adapterIndex) == GameCubeControllerProvider::AdapterStatus::Error)
				{
					stats.errorCode = ClassifyGcAdapterErrorCode(true, prov->get_adapter_error(adapterIndex));
				}
			}
		}
#endif
		return stats;
	}

	void GameCubeAdapterDevice::ResetNeutralRecalibration(uint32 port) noexcept
	{
		std::scoped_lock lk(g_recalibratorMutex);
		g_neutralRecalibrator.ClearPort(port);
	}

	void GameCubeAdapterDevice::ResetAllNeutralRecalibrations() noexcept
	{
		std::scoped_lock lk(g_recalibratorMutex);
		g_neutralRecalibrator.ResetAll();
	}

	bool GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(uint32& outPort)
	{
		outPort = 0u;
		const auto stPad = Smash4Online::GetCachedSelfTestPadConfig();
		if (stPad.mode == Smash4Online::SelfTestPadMode::GcPort) [[unlikely]]
		{
			outPort = stPad.gcPort;
			return true;
		}
		if (stPad.mode == Smash4Online::SelfTestPadMode::MappedKpad) [[unlikely]]
			return false;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				for (uint32 a = 0u; a < kMaxSupportedAdapters; ++a)
				{
					if (!prov->is_connected(a))
						continue;
					for (uint32 p = 0u; p < GameCube::kNumPorts; ++p)
					{
						if (prov->device_connected(a, p))
						{
							outPort = a * static_cast<uint32>(GameCube::kNumPorts) + p;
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

	void GameCubeAdapterDevice::SetPortStickRangeScale(uint32 port, float mainStickScale, float cStickScale)
	{
		if (port >= kTotalGcPorts)
			return;
		const float safeMain = SanitizePhysicalStickRangeScale(mainStickScale);
		const float safeC = SanitizePhysicalStickRangeScale(cStickScale);
		auto& st = g_portRangeStates[port];
		st.explicitMainScale.store(safeMain, std::memory_order_relaxed);
		st.explicitCStickScale.store(safeC, std::memory_order_relaxed);
		st.explicitOverride.store(true, std::memory_order_release);
		LogPortStickRangeScaleIfChanged(port, safeMain, safeC, "explicit");
	}

	void GameCubeAdapterDevice::ClearPortStickRangeScale(uint32 port)
	{
		if (port >= kTotalGcPorts)
			return;
		auto& st = g_portRangeStates[port];
		st.explicitOverride.store(false, std::memory_order_release);
		st.explicitMainScale.store(kDefaultPhysicalStickRangeScale, std::memory_order_relaxed);
		st.explicitCStickScale.store(kDefaultPhysicalStickRangeScale, std::memory_order_relaxed);
		const float bridgedMain = st.bridgedMainScale.load(std::memory_order_acquire);
		const float bridgedC = st.bridgedCStickScale.load(std::memory_order_acquire);
		LogPortStickRangeScaleIfChanged(port, bridgedMain, bridgedC, "InputManager GameCube profile");
	}

	float GameCubeAdapterDevice::GetPortMainStickRangeScale(uint32 port) noexcept
	{
		float mainScale = kDefaultPhysicalStickRangeScale;
		float cStickScale = kDefaultPhysicalStickRangeScale;
		GetEffectivePortStickRangeScales(port, mainScale, cStickScale);
		return mainScale;
	}

	float GameCubeAdapterDevice::GetPortCStickRangeScale(uint32 port) noexcept
	{
		float mainScale = kDefaultPhysicalStickRangeScale;
		float cStickScale = kDefaultPhysicalStickRangeScale;
		GetEffectivePortStickRangeScales(port, mainScale, cStickScale);
		return cStickScale;
	}

	void GameCubeAdapterDevice::RefreshPortStickRangeScalesFromInputManager()
	{
		// Keep native WUP-028 passthrough bit-exact at 1.000x (never silently scale native GCC
		// sticks from Cemu controller*.xml <api>GameCube</api> <range> fields). Explicit
		// SetPortStickRangeScale() overrides remain supported when explicitly requested.
		for (uint32 chan = 0u; chan < kTotalGcPorts; ++chan)
		{
			auto& st = g_portRangeStates[chan];
			st.bridgedMainScale.store(kDefaultPhysicalStickRangeScale, std::memory_order_release);
			st.bridgedCStickScale.store(kDefaultPhysicalStickRangeScale, std::memory_order_release);
		}
	}

	void GameCubeAdapterDevice::NormalizeLocalPhysicalPad(GameCube::PadStatus& raw,
	                                                      const GameCube::PadStatus& orig,
	                                                      float mainStickRangeScale,
	                                                      float cStickRangeScale) noexcept
	{
		if (!raw.IsConnected())
			return;
#if defined(ENABLE_4GLORY_PLUGIN)
		const auto profile = Rollback::GetLocalRectangleProfile();
		const bool trigFix = Rollback::IsLocalGcTriggerFixEffective();
		const uint8_t trigThresh = Rollback::GetLocalGcTriggerFixThreshold();
		const bool digitalClickPassthrough = Rollback::IsLocalGcDigitalClickPassthroughAllowed();
		const bool remapPplusTaunts =
			(profile == wiiunet::smash4::RectangleProfile::ProjectPlus) &&
			Rollback::GetLocalRectanglePplusTauntShield();
		NormalizePhysicalGcPadCore(raw, orig, profile, remapPplusTaunts,
		                           trigFix, trigThresh, digitalClickPassthrough,
		                           mainStickRangeScale, cStickRangeScale);
#else
		RecenterRawGcPad(raw, orig);
		ApplyPhysicalStickRangeScaleToAxes(raw.stickX, raw.stickY, 15, 56, mainStickRangeScale);
		ApplyPhysicalStickRangeScaleToAxes(raw.cStickX, raw.cStickY, 15, 44, cStickRangeScale);
		raw.preProcessed = true;
#endif
	}

	void GameCubeAdapterDevice::InstallHardwareReportHook()
	{
		{
			std::scoped_lock lk(g_reportHookMutex);
			g_hpadHookInstalled = true;
			SyncProviderReportHookLocked();
		}
		RefreshPortStickRangeScalesFromInputManager();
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
		if (port >= kTotalGcPorts)
			return;
		std::scoped_lock lk(g_subframeRingMutex);
		g_subframeRings[port].Push(pad);
		g_subframeRingHasData.store(true, std::memory_order_release);
	}

	size_t GameCubeAdapterDevice::DrainSubframeRing(uint32 port, GameCube::PadStatus* outOldestFirst, size_t maxOut) noexcept
	{
		if (port >= kTotalGcPorts || !outOldestFirst || maxOut == 0u)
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
		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		if (Rollback::IsSessionRunning() ||
		    ((Rollback::IsNetConnected() || netMatchLaunchOrActive) &&
		     OnlinePlugin::IsGameplayRollbackEligible()))
			return false;
		if (GetScriptTable().hasAny)
			return false;
		if (Rollback::IsReplayPlaybackActive())
			return false;
		if (Rollback::IsNetConnected() || RollbackHarness::IsRunning())
		{
			auto& vhub = RollbackHarness::GetVirtualControllerHub();
			for (uint32 p = 0; p < kTotalGcPorts; ++p)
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
		const bool validPort = (adapter_index < kMaxSupportedAdapters && port < GameCube::kNumPorts);
		const uint32 chan = adapter_index * static_cast<uint32>(GameCube::kNumPorts) + port;
		const bool virtualRawPort = validPort &&
		                            RollbackHarness::IsVirtualControllerActive() &&
		                            RollbackHarness::GetVirtualControllerHub().HasRawWup028Slot(static_cast<int>(chan));
		const auto stPad = Smash4Online::GetCachedSelfTestPadConfig();
		const bool selfTestGcPort = validPort &&
		                            stPad.mode == Smash4Online::SelfTestPadMode::GcPort &&
		                            chan == stPad.gcPort;
		if (IsPhysicalGcUsbDisabledByEnv() && !virtualRawPort && !selfTestGcPort)
			return;
		const NetReportHook netHook = g_netReportHook.load(std::memory_order_acquire);
		const bool pushRing = (validPort && IsLiveSubframeRingAllowed());
		if (!pushRing && !netHook)
			return;

		GameCube::PadStatus processed = status;
		if (validPort)
		{
			const bool needNetPort = (netHook != nullptr) &&
				(!Rollback::IsNetConnected() || chan == Rollback::GetLocalGCPhysicalPort());
			if (!pushRing && !needNetPort)
				return;

			GameCube::PadStatus orig = GameCube::PadStatus::Neutral();
			if (virtualRawPort)
			{
				(void)RollbackHarness::GetVirtualControllerHub().TryGetRawWup028Origin(static_cast<int>(chan), orig);
			}
			else if (!selfTestGcPort)
			{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					orig = prov->origin(adapter_index, port).value_or(GameCube::PadStatus::Neutral());
				}
#endif
			}
			const int64_t tsNs = (timestamp.time_since_epoch().count() > 0)
				? std::chrono::duration_cast<std::chrono::nanoseconds>(timestamp.time_since_epoch()).count()
				: SteadyNowNs();
			const GameCube::PadStatus effectiveOrig =
				ObserveAndResolvePhysicalOrigin(chan, status, orig, tsNs);
			float mainStickRangeScale = kDefaultPhysicalStickRangeScale;
			float cStickRangeScale = kDefaultPhysicalStickRangeScale;
			GetEffectivePortStickRangeScales(chan, mainStickRangeScale, cStickRangeScale);
			NormalizeLocalPhysicalPad(processed, effectiveOrig, mainStickRangeScale, cStickRangeScale);
			if (pushRing)
				PushSubframeSample(chan, processed);
		}
		if (netHook)
			netHook(adapter_index, port, processed, timestamp);
	}

	namespace
	{
		bool SampleLocalHostPadForAdapterImpl(uint32 adapterIndex,
		                                      uint32 port,
		                                      GameCube::Clock::time_point due,
		                                      bool useScheduledDue,
		                                      GameCube::PadStatus& outPad,
		                                      bool allowMappedFallback,
		                                      uint32_t* rawMappedVpadOut)
		{
			if (rawMappedVpadOut)
				*rawMappedVpadOut = 0u;
			if (adapterIndex >= GameCubeAdapterDevice::kMaxSupportedAdapters || port >= GameCube::kNumPorts)
				return false;
			const uint32 chan = adapterIndex * static_cast<uint32>(GameCube::kNumPorts) + port;

			// Zero-bleed VirtualControllerHub fast-path (strictly inert unless armed via --harness-port).
			if (RollbackHarness::IsVirtualControllerActive()) [[unlikely]]
			{
				RollbackHarness::VirtualDeviceKind vkind = RollbackHarness::VirtualDeviceKind::None;
				bool vconn = false;
				Rollback::PadInput vpad{};
				GameCube::PadStatus vgc{};
				GameCube::PadStatus vorig = GameCube::PadStatus::Neutral();
				if (RollbackHarness::GetVirtualControllerHub().TrySampleVirtualGcPort(
				        static_cast<int32_t>(chan),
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
						if (chan == 0u)
							Rollback::SetLastLocalMappedVpadHold(0u);
						float mainStickRangeScale = kDefaultPhysicalStickRangeScale;
						float cStickRangeScale = kDefaultPhysicalStickRangeScale;
						GetEffectivePortStickRangeScales(chan, mainStickRangeScale, cStickRangeScale);
						GameCubeAdapterDevice::NormalizeLocalPhysicalPad(vgc, vorig, mainStickRangeScale, cStickRangeScale);
						outPad = vgc;
						return true;
					}
					if (RollbackHarness::IsVirtualMappedDeviceKind(vkind))
					{
						if (!Rollback::ShouldAllowVirtualMappedGcProjection(allowMappedFallback))
							return false;
						ProjectVirtualMappedPadToGc(vkind, vpad, outPad, rawMappedVpadOut);
						return true;
					}
					if (chan == 0u)
						Rollback::SetLastLocalMappedVpadHold(0u);
					outPad = vgc;
					return true;
				}
			}

			const auto now = useScheduledDue ? GameCube::Clock::now() : GameCube::Clock::time_point{};
			const bool wantHistory = useScheduledDue &&
				Rollback::PadMonotonicTracker<GameCube::PadStatus, GameCubeAdapterDevice::kTotalGcPorts>::ShouldQueryHistoricalAt(due, now);

			auto applyMonotonicIfScheduled = [&](GameCube::PadStatus& pad, uint32_t* rawVpad, GameCube::Clock::time_point dataAt) noexcept {
				if (!useScheduledDue)
					return;
				MonotonicGcSample sample{ pad, rawVpad ? *rawVpad : 0u };
				std::scoped_lock lk(g_padMonotonicMutex);
				if (g_padMonotonicTracker.ApplyMonotonicClamp(chan, sample, dataAt, /*monotonicEnabled=*/true))
				{
					pad = sample.pad;
					if (rawVpad)
						*rawVpad = sample.rawMappedVpad;
				}
			};

			auto sampleMappedScheduled = [&](GameCube::PadStatus& padOut) -> bool {
				uint32_t mappedRawVpad = 0u;
				if (wantHistory && Rollback::TryGetMappedHostGcPadAt(due, padOut, &mappedRawVpad))
				{
					applyMonotonicIfScheduled(padOut, &mappedRawVpad, due);
					Rollback::SetLastLocalMappedVpadHold(mappedRawVpad);
					if (rawMappedVpadOut)
						*rawMappedVpadOut = mappedRawVpad;
					return true;
				}
				if (SampleFromMappedController(chan, padOut, &mappedRawVpad, /*updateGlobalHold=*/false))
				{
					applyMonotonicIfScheduled(padOut, &mappedRawVpad, now);
					Rollback::SetLastLocalMappedVpadHold(mappedRawVpad);
					if (rawMappedVpadOut)
						*rawMappedVpadOut = mappedRawVpad;
					return true;
				}
				return false;
			};

			// Opt-in Virtual GameCube HPAD E2E self-test mode (FORGLORY_SELFTEST_PAD=gc_port1..gc_port8|mapped_kpad).
			// Strictly inert (SelfTestPadMode::Off) during normal gameplay.
			const auto stPad = Smash4Online::GetCachedSelfTestPadConfig();
			if (stPad.mode == Smash4Online::SelfTestPadMode::GcPort) [[unlikely]]
			{
				if (chan != stPad.gcPort)
					return false;
				auto& sfRt = Rollback::GetSubframeSelfTestRuntime();
				if (sfRt.armed.load(std::memory_order_acquire) &&
				    sfRt.activeMode.load(std::memory_order_acquire) == static_cast<uint8_t>(Rollback::SubframeSelfTestMode::Gc1000Hz))
				{
					GameCube::PadStatus raw = GameCube::PadStatus::Neutral();
					GameCube::Clock::time_point dataAt = now;
					bool gotHistory = false;
					if (wantHistory && sfRt.core.TrySampleGcAt(due, raw))
					{
						dataAt = due;
						gotHistory = true;
					}
					if (!gotHistory)
					{
						if (!sfRt.core.TrySampleGcLatest(raw))
							raw = GameCube::PadStatus::Neutral();
					}
					raw.type = GameCube::ControllerType::Wired;
					raw.rumblePower = true;
					raw.bootZeroInvalid = false;
					GameCubeAdapterDevice::NormalizeLocalPhysicalPad(raw, GameCube::PadStatus::Neutral());
					applyMonotonicIfScheduled(raw, nullptr, dataAt);
					if (chan == 0u)
						Rollback::SetLastLocalMappedVpadHold(0u);
					outPad = raw;
					return true;
				}
				GameCube::PadStatus virt = GameCube::PadStatus::Neutral();
				if (!SampleFromMappedController(0u, virt))
					virt = GameCube::PadStatus::Neutral();
				virt.type = GameCube::ControllerType::Wired;
				virt.rumblePower = true;
				virt.bootZeroInvalid = false;
				GameCubeAdapterDevice::NormalizeLocalPhysicalPad(virt, GameCube::PadStatus::Neutral());
				if (chan == 0u)
					Rollback::SetLastLocalMappedVpadHold(0u);
				outPad = virt;
				return true;
			}
			if (stPad.mode == Smash4Online::SelfTestPadMode::MappedKpad) [[unlikely]]
			{
				return allowMappedFallback ? sampleMappedScheduled(outPad) : false;
			}

			// When an online/gameplay-rollback player is actively using VPAD or KPAD (Pro/Classic/
			// Wiimote/Keyboard), sample their mapped controller BEFORE checking physical WUP-028 so an
			// idle GameCube controller plugged into port 0 can never hijack them online.
			const bool preferMappedFirst = (adapterIndex == 0u || Rollback::IsNetConnected()) &&
				Rollback::ShouldPreferMappedOverPhysicalGc(
					allowMappedFallback,
					Rollback::IsNetConnected() || OnlinePlugin::IsGameplayRollbackEligible(),
					static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource()));
			if (preferMappedFirst && sampleMappedScheduled(outPad))
				return true;

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (!IsPhysicalGcUsbDisabledByEnv())
			{
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					if (prov->is_connected(adapterIndex))
					{
						if (prov->device_connected(adapterIndex, port))
						{
							GameCube::PadStatus raw{};
							GameCube::Clock::time_point dataAt = now;
							bool gotHistory = false;
							if (wantHistory)
							{
								if (auto hist = prov->input_at(adapterIndex, port, due);
								    hist.has_value() && hist->IsConnected())
								{
									raw = *hist;
									dataAt = due;
									gotHistory = true;
								}
							}
							if (!gotHistory)
							{
								raw = prov->input(adapterIndex, port);
								if (!raw.IsConnected())
									return false;
							}
							if (chan == 0u)
								Rollback::SetLastLocalMappedVpadHold(0u);
							const GameCube::PadStatus orig = prov->origin(adapterIndex, port).value_or(GameCube::PadStatus::Neutral());
							const int64_t sampleNs = (dataAt.time_since_epoch().count() > 0)
								? std::chrono::duration_cast<std::chrono::nanoseconds>(dataAt.time_since_epoch()).count()
								: SteadyNowNs();
							const GameCube::PadStatus effectiveOrig =
								ObserveAndResolvePhysicalOrigin(chan, raw, orig, sampleNs);
							RefreshInputManagerGcRangeCacheIfDue();
							float mainStickRangeScale = kDefaultPhysicalStickRangeScale;
							float cStickRangeScale = kDefaultPhysicalStickRangeScale;
							GetEffectivePortStickRangeScales(chan, mainStickRangeScale, cStickRangeScale);
							GameCubeAdapterDevice::NormalizeLocalPhysicalPad(raw, effectiveOrig, mainStickRangeScale, cStickRangeScale);
							applyMonotonicIfScheduled(raw, nullptr, dataAt);
							outPad = raw;
							return true;
						}
						GameCubeAdapterDevice::ResetNeutralRecalibration(chan);
						// PhobGCC / rectangle all-zero boot-frame rejection: do not fall back to a
						// mapped controller while physical port is booting; propagate bootZeroInvalid
						// so nn_hpad HPADRead reports retail error = -6.
						if (prov->peek(adapterIndex, port).bootZeroInvalid)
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
				return sampleMappedScheduled(outPad);
			return false;
		}
	} // namespace

	bool GameCubeAdapterDevice::SampleLocalHostPadForAdapter(uint32 adapterIndex, uint32 port, GameCube::PadStatus& outPad,
	                                                         bool allowMappedFallback, uint32_t* rawMappedVpadOut)
	{
		return SampleLocalHostPadForAdapterImpl(
			adapterIndex, port, GameCube::Clock::time_point{}, /*useScheduledDue=*/false, outPad, allowMappedFallback, rawMappedVpadOut);
	}

	bool GameCubeAdapterDevice::SampleLocalHostPad(uint32 port, GameCube::PadStatus& outPad,
	                                               bool allowMappedFallback, uint32_t* rawMappedVpadOut)
	{
		if (port >= kTotalGcPorts)
			return false;
		const uint32 adapterIdx = port / static_cast<uint32>(GameCube::kNumPorts);
		const uint32 subPort = port % static_cast<uint32>(GameCube::kNumPorts);
		return SampleLocalHostPadForAdapter(adapterIdx, subPort, outPad, allowMappedFallback, rawMappedVpadOut);
	}

	bool GameCubeAdapterDevice::SampleLocalHostPadForAdapterAt(uint32 adapterIndex,
	                                                           uint32 port,
	                                                           GameCube::Clock::time_point due,
	                                                           GameCube::PadStatus& outPad,
	                                                           bool allowMappedFallback,
	                                                           uint32_t* rawMappedVpadOut)
	{
		return SampleLocalHostPadForAdapterImpl(
			adapterIndex, port, due, /*useScheduledDue=*/true, outPad, allowMappedFallback, rawMappedVpadOut);
	}

	bool GameCubeAdapterDevice::SampleLocalHostPadAt(uint32 port,
	                                                 GameCube::Clock::time_point due,
	                                                 GameCube::PadStatus& outPad,
	                                                 bool allowMappedFallback,
	                                                 uint32_t* rawMappedVpadOut)
	{
		if (port >= kTotalGcPorts)
			return false;
		const uint32 adapterIdx = port / static_cast<uint32>(GameCube::kNumPorts);
		const uint32 subPort = port % static_cast<uint32>(GameCube::kNumPorts);
		return SampleLocalHostPadForAdapterAt(adapterIdx, subPort, due, outPad, allowMappedFallback, rawMappedVpadOut);
	}

	void GameCubeAdapterDevice::ResetPadMonotonicHistory() noexcept
	{
		std::scoped_lock lk(g_padMonotonicMutex);
		g_padMonotonicTracker.Reset();
	}

	bool GameCubeAdapterDevice::SampleMappedHostPadForOnline(uint32 port, GameCube::PadStatus& outPad,
	                                                         uint32_t* rawMappedVpadOut)
	{
		if (port >= kTotalGcPorts)
			return false;
		// Background 1000 Hz sampler returns rawVpadOut into MappedHistory<512> without racing the
		// main-thread LastLocalMappedVpadHold atomic.
		return SampleFromMappedController(port, outPad, rawMappedVpadOut, /*updateGlobalHold=*/false);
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
			RefreshPortStickRangeScalesFromInputManager();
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
					for (uint32 a = 0; a < kMaxSupportedAdapters; ++a)
						if (prov->is_connected(a))
							prov->reset_rumble(a);
				}
			}
#endif
		}
	}

	bool GameCubeAdapterDevice::IsOpened()
	{
		return m_isOpened.load(std::memory_order_acquire);
	}

	void GameCubeAdapterDevice::SampleEffectiveAdapterPorts(uint32 adapterIndex, std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts)
	{
		outPorts.fill(GameCube::PadStatus{});
		if (adapterIndex >= kMaxSupportedAdapters)
			return;
		const uint32 baseChan = adapterIndex * static_cast<uint32>(GameCube::kNumPorts);

		// 1. Deterministic rollback session inputs take top priority for slots [baseChan..baseChan+3]
		//    when active. Skip rollback override for raw WUP-028 virtual slots outside active netplay/
		//    lockstep so wup028_raw exercises NormalizeLocalPhysicalPad / bootZeroInvalid / subframe rings.
		bool anyRollbackGC = false;
		const bool vctrlArmed = RollbackHarness::IsVirtualControllerActive();
		const bool inLockstep = Rollback::IsNetConnected() || Rollback::IsSessionRunning();
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
		{
			const int32_t chan = static_cast<int32_t>(baseChan + p);
			if (!inLockstep && vctrlArmed &&
			    RollbackHarness::GetVirtualControllerHub().HasRawWup028Slot(chan))
			{
				continue;
			}
			GameCube::PadStatus rbPad{};
			if (Rollback::TryGetRollbackGCInput(chan, rbPad))
			{
				outPorts[p] = rbPad;
				anyRollbackGC = true;
			}
		}
		if (anyRollbackGC)
		{
			if (adapterIndex < kMaxSupportedAdapters && !Rollback::IsNetConnected() && !Rollback::IsSessionRunning())
				OnlinePlugin::FilterGCAdapterPortsForAdapter(adapterIndex, outPorts);
			return;
		}

		// 2. Headless script inputs (CEMU_GC_SCRIPT / CEMU_GC_P{0..3}_SCRIPT, adapter 0)
		if (adapterIndex == 0u)
		{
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
		}

		// 3. During rollback netplay or active simulation lockstep, never sample non-deterministic host USB
		//    if no script/rollback GC input is active. Keep active rollback GC slots connected and neutral
		//    across pre-Frame-0 launch (after CompleteHandshake sets IsNetConnected()=true and before
		//    StepSession() delivers Frame 0) so guest PadManager never sees an HPAD unplug blackout.
		//    Outside active lockstep (e.g. free-running Online menus/CSS/SSS or offline 8P Smash),
		//    allow live GC controllers on BOTH Adapter #1 (ports 0..3) and Adapter #2 (ports 4..7)!
		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		if (Rollback::FillPreFrameZeroRollbackAdapterGcPorts(
		        adapterIndex,
		        Rollback::IsSessionRunning(),
		        Rollback::IsNetConnected(),
		        OnlinePlugin::IsGameplayRollbackEligible(),
		        Rollback::GetNetActiveSlotMask(),
		        Rollback::GetGCModeSlotMask(),
		        outPorts,
		        netMatchLaunchOrActive))
		{
			return;
		}

		// 4. Live play: prefer physical USB WUP-028 adapter ports across BOTH Adapter #1 (ports 0..3)
		//    and Adapter #2 (ports 4..7); optionally map Cemu controllers on empty ports.
		//    Unified 8-port filtering neutralizes non-active ports during Online CSS / Stage Strike / modals.
		if (adapterIndex == 1u && OnlinePlugin::ShouldBlockSecondaryGcAdapter())
			return;
		const bool mapFallback = GetConfig().emulated_usb_devices.gamecube_adapter_map_controllers;
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
		{
			GameCube::PadStatus pad{};
			if (SampleLocalHostPadForAdapter(adapterIndex, p, pad, mapFallback))
				outPorts[p] = pad;
		}
		if (adapterIndex < kMaxSupportedAdapters)
			OnlinePlugin::FilterGCAdapterPortsForAdapter(adapterIndex, outPorts);
	}

	void GameCubeAdapterDevice::SampleEffectivePorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts)
	{
		SampleEffectiveAdapterPorts(0u, outPorts);
	}

	void GameCubeAdapterDevice::ForwardPortRumble(uint32 port, bool rumble)
	{
		if (port >= kTotalGcPorts)
			return;
		g_lastMotorState[port].store(rumble ? 1u : 0u, std::memory_order_release);
		if (port < GameCube::kNumPorts)
		{
			if (auto dev = GetActiveGameCubeAdapter())
			{
				std::scoped_lock lk(dev->m_mutex);
				dev->m_rumbleState[port] = rumble ? 1u : 0u;
			}
		}

		// Never buzz physical or mapped host motors during rollback re-simulation, replay/spectate
		// playback, or disabled/scripted runs. During replay/spectate/disabled rumble, convert
		// start -> stop and flush stop commands cleanly so no motor stays buzzing.
		const auto rumblePolicy = CurrentHostRumblePolicy();
		if (rumblePolicy == Rollback::HostRumbleCommandPolicy::SkipResim)
			return;
		if (rumblePolicy == Rollback::HostRumbleCommandPolicy::ForceStopOnly)
		{
			StopAllMappedHostRumble();
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (!IsPhysicalGcUsbDisabledByEnv())
			{
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					const uint32 stopAdapter = port / static_cast<uint32>(GameCube::kNumPorts);
					const uint32 stopSubPort = port % static_cast<uint32>(GameCube::kNumPorts);
					if (stopAdapter < kMaxSupportedAdapters && prov->is_connected(stopAdapter))
						prov->set_rumble_state(stopAdapter, stopSubPort, false);
				}
			}
#endif
			return;
		}

		const bool isNet = Rollback::IsNetConnected();
		const int localSlot = isNet ? Rollback::GetLocalPlayerSlot() : static_cast<int>(port);
		const uint8_t activeSrc = static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource());
		const uint32 hostPort = isNet ? Rollback::GetLocalGCPhysicalPort() : port;
		const uint32 hostAdapter = hostPort / static_cast<uint32>(GameCube::kNumPorts);
		const uint32 hostSubPort = hostPort % static_cast<uint32>(GameCube::kNumPorts);

		bool physicalConnected = false;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		std::shared_ptr<GameCubeControllerProvider> prov;
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				physicalConnected = (hostAdapter < kMaxSupportedAdapters) && prov->is_connected(hostAdapter);
			}
		}
#endif

		const auto target = Rollback::EvaluateNetplayHostRumbleTarget(
			/*isResimulating=*/false,
			/*isRumbleDisabled=*/false,
			isNet,
			static_cast<int>(port),
			localSlot,
			activeSrc,
			physicalConnected);
		if (target == Rollback::HostRumbleTarget::Suppress)
			return;

		if (target == Rollback::HostRumbleTarget::MappedController)
		{
			ForwardMappedHostRumble(rumble);
			return;
		}

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (prov && physicalConnected)
		{
			const bool portEnabled = GetConfig().emulated_usb_devices.gamecube_adapter_rumble[hostSubPort];
			prov->set_rumble_state(hostAdapter, hostSubPort, portEnabled && rumble);
		}
#endif
	}

	void GameCubeAdapterDevice::SyncHostRumbleFromState()
	{
		const auto rumblePolicy = CurrentHostRumblePolicy();
		if (rumblePolicy == Rollback::HostRumbleCommandPolicy::SkipResim)
			return;
		if (rumblePolicy == Rollback::HostRumbleCommandPolicy::ForceStopOnly)
		{
			StopAllMappedHostRumble();
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (!IsPhysicalGcUsbDisabledByEnv())
			{
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					for (uint32 a = 0u; a < kMaxSupportedAdapters; ++a)
					{
						if (!prov->is_connected(a))
							continue;
						for (uint32 i = 0u; i < GameCube::kNumPorts; ++i)
							prov->set_rumble_state(a, i, false);
					}
				}
			}
#endif
			return;
		}

		std::array<uint8_t, kTotalGcPorts> st{};
		for (size_t i = 0u; i < kTotalGcPorts; ++i)
			st[i] = g_lastMotorState[i].load(std::memory_order_acquire);
		if (auto dev = GetActiveGameCubeAdapter())
		{
			std::scoped_lock lk(dev->m_mutex);
			for (size_t i = 0u; i < GameCube::kNumPorts; ++i)
				st[i] = dev->m_rumbleState[i];
		}

		const bool isNet = Rollback::IsNetConnected();
		const uint8_t activeSrc = static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource());
		const int localSlot = Rollback::GetLocalPlayerSlot();
		const uint32 hostPort = Rollback::GetLocalGCPhysicalPort();
		const uint32 hostAdapter = hostPort / static_cast<uint32>(GameCube::kNumPorts);
		const uint32 hostSubPort = hostPort % static_cast<uint32>(GameCube::kNumPorts);

		bool physicalHostConnected = false;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		std::shared_ptr<GameCubeControllerProvider> prov;
		if (!IsPhysicalGcUsbDisabledByEnv())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				physicalHostConnected = isNet
					? ((hostAdapter < kMaxSupportedAdapters) && prov->is_connected(hostAdapter))
					: prov->is_connected(0u);
			}
		}
#endif

		if (isNet)
		{
			const bool want = (localSlot >= 0 && localSlot < static_cast<int>(kTotalGcPorts)) && (st[localSlot] == 1u);
			const auto target = Rollback::EvaluateNetplayHostRumbleTarget(
				/*isResimulating=*/false,
				/*isRumbleDisabled=*/false,
				/*isNetConnected=*/true,
				localSlot,
				localSlot,
				activeSrc,
				physicalHostConnected);
			if (target == Rollback::HostRumbleTarget::MappedController)
			{
				ForwardMappedHostRumble(want);
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
				if (prov)
				{
					for (uint32 a = 0u; a < kMaxSupportedAdapters; ++a)
					{
						if (prov->is_connected(a))
							prov->reset_rumble(a);
					}
				}
#endif
				return;
			}
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (prov && target == Rollback::HostRumbleTarget::PhysicalWup028)
			{
				const auto& cfg = GetConfig().emulated_usb_devices;
				for (uint32 a = 0u; a < kMaxSupportedAdapters; ++a)
				{
					if (!prov->is_connected(a))
						continue;
					for (uint32 i = 0u; i < GameCube::kNumPorts; ++i)
					{
						const bool on = (a == hostAdapter) && (i == hostSubPort) && cfg.gamecube_adapter_rumble[i] && want;
						prov->set_rumble_state(a, i, on);
					}
				}
			}
#endif
			return;
		}

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (prov && prov->is_connected(0u))
		{
			const auto& cfg = GetConfig().emulated_usb_devices;
			for (uint32 i = 0u; i < GameCube::kNumPorts; ++i)
				prov->set_rumble_state(0u, i, cfg.gamecube_adapter_rumble[i] && (st[i] == 1u));
		}
#endif
	}

	void GameCubeAdapterDevice::StopAllHostRumble()
	{
		for (auto& m : g_lastMotorState)
			m.store(0u, std::memory_order_release);
		StopAllMappedHostRumble();
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (IsPhysicalGcUsbDisabledByEnv())
			return;
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			for (uint32 a = 0; a < kMaxSupportedAdapters; ++a)
				if (prov->is_connected(a))
					prov->reset_rumble(a);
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
				{
					m_rumbleState[i] = data[1 + i];
					g_lastMotorState[i].store(data[1 + i], std::memory_order_release);
				}
			}
			SyncHostRumbleFromState();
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
		for (size_t i = 0u; i < GameCube::kNumPorts; ++i)
			g_lastMotorState[i].store(m_rumbleState[i], std::memory_order_release);
		p += 2 + GameCube::kNumPorts;
	}
} // namespace nsyshid
