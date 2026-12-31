#include "Cafe/OS/libs/nn_hpad/nn_hpad.h"

#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/ForGlory/SubframeSelfTestInjector.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#endif
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "input/InputManager.h"
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
#include "input/api/GameCube/GameCubeControllerProvider.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace nn::hpad
{
	namespace
	{
		constinit COSStaticData s_hpadStaticData;

		struct HPADRuntimeState
		{
			bool initialized = false;
			bool alarmActive = false;

			uint32 prevHold[kMaxChannels]{};
			sint8 lastNotifiedPortConnected[kMaxChannels]{};
			sint32 motorCommand[kMaxChannels]{};
			MPTR connectCallback[kMaxChannels]{};

			sint8 lastNotifiedGgggConnected[kMaxAdapters]{};
			sint8 lastNotifiedPowerSupply[kMaxAdapters]{};
			MPTR ggggConnectCallback[kMaxAdapters]{};
			MPTR powerSupplyCallback[kMaxAdapters]{};
			MPTR samplingCallback[kMaxAdapters]{};
			MPTR pendingResetCallback[kMaxAdapters]{};
		};

		struct
		{
			CafeStaticVar<coreinit::OSAlarm_t> alarm{s_hpadStaticData};
			HPADRuntimeState rt{};
		} g_hpad;

		void ResetRuntimeState()
		{
			g_hpad.rt = HPADRuntimeState{};
			for (int i = 0; i < kMaxChannels; ++i)
				g_hpad.rt.lastNotifiedPortConnected[i] = -1;
			for (int i = 0; i < kMaxAdapters; ++i)
			{
				g_hpad.rt.lastNotifiedGgggConnected[i] = -1;
				g_hpad.rt.lastNotifiedPowerSupply[i] = -1;
			}
		}

		// Nintendo PADClampCircle matching nn_hpad.rpl stick ranges:
		//   Main stick: deadzone=15, max=56 (HPAD_STICK_AXIS_MAX)
		//   C-stick:    deadzone=15, max=44 (HPAD_SUBSTICK_AXIS_MAX)
		void ClampStickCircle(uint8_t rawX, uint8_t rawY, int deadzone, int maxRadius, sint8& outX, sint8& outY)
		{
			bool useRetailClamp = OnlinePlugin::UseRetailHpadClamp();
#if defined(ENABLE_4GLORY_PLUGIN)
			if (!useRetailClamp && Rollback::GetLocalRectangleProfile() != wiiunet::smash4::RectangleProfile::Off)
				useRetailClamp = true;
#endif
			if (useRetailClamp)
			{
				int x = std::clamp(static_cast<int>(rawX) - 128, -128, 127);
				int y = std::clamp(static_cast<int>(rawY) - 128, -128, 127);
				if (-deadzone < x && x < deadzone)
					x = 0;
				else if (x > 0)
					x -= deadzone;
				else
					x += deadzone;

				if (-deadzone < y && y < deadzone)
					y = 0;
				else if (y > 0)
					y -= deadzone;
				else
					y += deadzone;

				const int r2 = x * x + y * y;
				if (maxRadius * maxRadius < r2)
				{
					const int length = static_cast<int>(std::sqrt(static_cast<float>(r2)));
					if (length > 0)
					{
						x = (x * maxRadius) / length;
						y = (y * maxRadius) / length;
					}
				}
				outX = static_cast<sint8>(std::clamp(x, -maxRadius, maxRadius));
				outY = static_cast<sint8>(std::clamp(y, -maxRadius, maxRadius));
				return;
			}
			const double dx = static_cast<double>(static_cast<int>(rawX) - 128);
			const double dy = static_cast<double>(static_cast<int>(rawY) - 128);
			const double r = std::hypot(dx, dy);
			if (r <= static_cast<double>(deadzone))
			{
				outX = 0;
				outY = 0;
				return;
			}
			const double clampedR = std::min(r - static_cast<double>(deadzone), static_cast<double>(maxRadius));
			const double scale = clampedR / r;
			const int ix = static_cast<int>(std::lround(dx * scale));
			const int iy = static_cast<int>(std::lround(dy * scale));
			outX = static_cast<sint8>(std::clamp(ix, -maxRadius, maxRadius));
			outY = static_cast<sint8>(std::clamp(iy, -maxRadius, maxRadius));
		}

		// Nintendo trigger clamp: deadzone=30, max=150 (HPAD_TRIGGER_MAX)
		uint8 ClampTrigger(uint8_t raw)
		{
			constexpr int kTriggerDeadzone = 30;
			const int v = static_cast<int>(raw);
			if (v <= kTriggerDeadzone)
				return 0;
			return static_cast<uint8>(std::min(v - kTriggerDeadzone, kTriggerMax));
		}

		void FillHPADStatus(uint32 chan, const GameCube::PadStatus& pad, HPADStatus& out)
		{
			std::memset(&out, 0, sizeof(out));
			if (!pad.IsConnected())
			{
				out.status = 0;
				out.error = pad.bootZeroInvalid ? -6 : -1;
				g_hpad.rt.prevHold[chan] = 0;
				return;
			}

			sint8 sx = 0, sy = 0, cx = 0, cy = 0;
			ClampStickCircle(pad.stickX, pad.stickY, 15, kStickAxisMax, sx, sy);
			ClampStickCircle(pad.cStickX, pad.cStickY, 15, kSubstickAxisMax, cx, cy);

			uint32 hold = static_cast<uint32>(pad.buttons & GameCube::BTN_MASK);
			if (OnlinePlugin::ShouldStripOnlineStartButton())
				hold &= ~static_cast<uint32>(GameCube::BTN_START);
			if (sx <= -28) hold |= HPAD_STICK_EMULATION_LEFT;
			if (sx >= 28)  hold |= HPAD_STICK_EMULATION_RIGHT;
			if (sy <= -28) hold |= HPAD_STICK_EMULATION_DOWN;
			if (sy >= 28)  hold |= HPAD_STICK_EMULATION_UP;
			if (cx <= -22) hold |= HPAD_SUBSTICK_EMULATION_LEFT;
			if (cx >= 22)  hold |= HPAD_SUBSTICK_EMULATION_RIGHT;
			if (cy <= -22) hold |= HPAD_SUBSTICK_EMULATION_DOWN;
			if (cy >= 22)  hold |= HPAD_SUBSTICK_EMULATION_UP;

			const uint32 prev = g_hpad.rt.prevHold[chan];
			out.hold = static_cast<sint32>(hold);
			out.trigger = static_cast<sint32>(hold & ~prev);
			out.release = static_cast<sint32>((~hold) & prev);
			g_hpad.rt.prevHold[chan] = hold;

			out.stickX = sx;
			out.stickY = sy;
			out.substickX = cx;
			out.substickY = cy;
			out.triggerL = ClampTrigger(pad.triggerL);
			out.triggerR = ClampTrigger(pad.triggerR);
			out.status = (pad.type == GameCube::ControllerType::Wireless) ? 2u : 1u;
			out.pad = 0;
			out.error = 0;
		}

		bool IsRollbackTopologyActive() noexcept
		{
			return Rollback::IsNetConnected() ||
			       Rollback::IsSessionRunning() ||
			       Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			       OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		}

		bool IsAdapter0Active() noexcept
		{
			const bool rollbackTopologyActive = IsRollbackTopologyActive();
			return nsyshid::GameCubeAdapterDevice::IsEmulationEnabled() ||
			       (rollbackTopologyActive &&
			        ((Rollback::GetNetActiveSlotMask() & Rollback::GetGCModeSlotMask() & 0x0Fu) != 0u));
		}

		bool IsAdapter1RollbackActive() noexcept
		{
			return IsRollbackTopologyActive() &&
			       ((Rollback::GetNetActiveSlotMask() & Rollback::GetGCModeSlotMask() & 0xF0u) != 0u);
		}

		bool IsAdapter1Active() noexcept
		{
			return Rollback::EvaluateHpadAdapter1Active(
				IsRollbackTopologyActive(),
				Rollback::GetNetActiveSlotMask(),
				Rollback::GetGCModeSlotMask(),
				nsyshid::GameCubeAdapterDevice::IsEmulationEnabled(),
				nsyshid::GameCubeAdapterDevice::IsPhysicalAdapterConnected(1u),
				OnlinePlugin::ShouldBlockSecondaryGcAdapter());
		}

		void TickFunction(PPCInterpreter_t* hCPU)
		{
			if (!g_hpad.rt.initialized)
			{
				osLib_returnFromFunction(hCPU, 0);
				return;
			}

			// Deliver any pending HPADResetDevice callbacks first.
			for (uint32 gggg = 0; gggg < kMaxAdapters; ++gggg)
			{
				if (g_hpad.rt.pendingResetCallback[gggg] != MPTR_NULL)
				{
					const MPTR cb = g_hpad.rt.pendingResetCallback[gggg];
					g_hpad.rt.pendingResetCallback[gggg] = MPTR_NULL;
					PPCCoreCallback(cb, gggg, 0);
				}
			}

			const bool adapter0Connected = IsAdapter0Active();
			const bool adapter1Rollback = IsAdapter1RollbackActive();
			const bool adapter1Connected = IsAdapter1Active();

			// Notify GGGG connect & power supply state transitions.
			for (uint32 gggg = 0; gggg < kMaxAdapters; ++gggg)
			{
				const sint8 conn = ((gggg == 0 && adapter0Connected) || (gggg == 1 && adapter1Connected)) ? 1 : 0;
				if (g_hpad.rt.lastNotifiedGgggConnected[gggg] != conn)
				{
					g_hpad.rt.lastNotifiedGgggConnected[gggg] = conn;
					if (g_hpad.rt.ggggConnectCallback[gggg] != MPTR_NULL)
						PPCCoreCallback(g_hpad.rt.ggggConnectCallback[gggg], gggg, static_cast<uint32>(conn));
				}
				if (g_hpad.rt.lastNotifiedPowerSupply[gggg] != conn)
				{
					g_hpad.rt.lastNotifiedPowerSupply[gggg] = conn;
					if (g_hpad.rt.powerSupplyCallback[gggg] != MPTR_NULL)
						PPCCoreCallback(g_hpad.rt.powerSupplyCallback[gggg], gggg, static_cast<uint32>(conn));
				}
			}

			// Notify per-port controller connect state transitions across Adapter 0 (0..3) & Adapter 1 (4..7).
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports0{};
			if (adapter0Connected)
				nsyshid::GameCubeAdapterDevice::SampleEffectiveAdapterPorts(0u, ports0);
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports1{};
			if (adapter1Connected && !adapter1Rollback)
				nsyshid::GameCubeAdapterDevice::SampleEffectiveAdapterPorts(1u, ports1);
			const uint8_t rbActiveGcMask = adapter1Rollback
				? static_cast<uint8_t>(Rollback::GetNetActiveSlotMask() & Rollback::GetGCModeSlotMask())
				: 0u;

			for (uint32 chan = 0; chan < kMaxChannels; ++chan)
			{
				const bool connected = (chan < GameCube::kNumPorts)
					? (adapter0Connected && ports0[chan].IsConnected())
					: (adapter1Rollback
						? ((rbActiveGcMask & static_cast<uint8_t>(1u << chan)) != 0u)
						: (adapter1Connected && ports1[chan - GameCube::kNumPorts].IsConnected()));
				const sint8 state = connected ? 1 : 0;
				if (g_hpad.rt.lastNotifiedPortConnected[chan] != state)
				{
					g_hpad.rt.lastNotifiedPortConnected[chan] = state;
					if (g_hpad.rt.connectCallback[chan] != MPTR_NULL)
					{
						const uint32 cbStatus = OnlinePlugin::UseRetailHpadClamp()
							? (connected ? 0u : 0xFFFFFFFFu)
							: static_cast<uint32>(state);
						PPCCoreCallback(g_hpad.rt.connectCallback[chan], chan, cbStatus);
					}
				}
			}

			// Fire sampling callbacks for all active adapters (0 = ports 0..3, 1 = ports 4..7).
			if (adapter0Connected && g_hpad.rt.samplingCallback[0] != MPTR_NULL)
			{
				PPCCoreCallback(g_hpad.rt.samplingCallback[0], 0u);
			}
			if (adapter1Connected && g_hpad.rt.samplingCallback[1] != MPTR_NULL)
			{
				PPCCoreCallback(g_hpad.rt.samplingCallback[1], 1u);
			}

			osLib_returnFromFunction(hCPU, 0);
		}

		void StartAlarm()
		{
			if (g_hpad.rt.alarmActive)
				return;
			coreinit::OSCreateAlarm(&g_hpad.alarm);
			const uint64 startTick = coreinit::OSGetTime();
			// 125 Hz (8 ms) periodic cadence matching WUP-028 nn_hpad.rpl
			const uint64 periodTick = coreinit::EspressoTime::GetTimerClock() * 8 / 1000;
			const MPTR handler = PPCInterpreter_makeCallableExportDepr(TickFunction);
			coreinit::OSSetPeriodicAlarm(&g_hpad.alarm, startTick, periodTick, handler);
			g_hpad.rt.alarmActive = true;
		}

		void StopAlarm()
		{
			if (!g_hpad.rt.alarmActive)
				return;
			coreinit::OSCancelAlarm(g_hpad.alarm.GetPtr());
			g_hpad.rt.alarmActive = false;
		}
	} // namespace

	sint32 HPADInit()
	{
		if (!g_hpad.rt.initialized)
		{
			ResetRuntimeState();
			g_hpad.rt.initialized = true;
			cemuLog_log(LogType::Force, "[nn_hpad] HPADInit() (adapterEnabled={})",
				nsyshid::GameCubeAdapterDevice::IsEmulationEnabled());
		}
		nsyshid::GameCubeAdapterDevice::InstallHardwareReportHook();
		StartAlarm();
		return 0;
	}

	sint32 HPADShutdown()
	{
		StopAlarm();
		nsyshid::GameCubeAdapterDevice::UninstallHardwareReportHook();
		nsyshid::GameCubeAdapterDevice::FlushSubframeRings();
		for (uint32 p = 0; p < static_cast<uint32>(kMaxChannels); ++p)
			nsyshid::GameCubeAdapterDevice::ForwardPortRumble(p, false);
		g_hpad.rt.initialized = false;
		return 0;
	}

	sint32 HPADRead(uint32 chan, HPADStatus* buffers, sint32 count)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (chan >= static_cast<uint32>(kMaxChannels) || !buffers || count <= 0)
			return -6;

		const uint32 ggggChan = chan / kPortsPerAdapter;
		const uint32 port = chan % kPortsPerAdapter;
		if (ggggChan == 1)
		{
			if (IsAdapter1RollbackActive())
			{
				GameCube::PadStatus rbPad = GameCube::PadStatus::Neutral();
				(void)Rollback::TryGetRollbackGCInput(static_cast<int32_t>(chan), rbPad);
				Rollback::EnsureWritable(buffers, sizeof(HPADStatus));
				FillHPADStatus(chan, rbPad, buffers[0]);
				return 1;
			}
			if (!IsAdapter1Active())
				return 0;
		}
		else if (ggggChan != 0 || !IsAdapter0Active())
		{
			return 0;
		}

		if (!nsyshid::GameCubeAdapterDevice::IsLiveSubframeRingAllowed())
		{
			// Rollback or headless script path: flush host ring and use deterministic single sample.
			nsyshid::GameCubeAdapterDevice::FlushSubframeRings();
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			nsyshid::GameCubeAdapterDevice::SampleEffectiveAdapterPorts(ggggChan, ports);

			Rollback::EnsureWritable(buffers, sizeof(HPADStatus));
			FillHPADStatus(chan, ports[port], buffers[0]);
			if (auto& sfRt = Rollback::GetSubframeSelfTestRuntime();
			    sfRt.armed.load(std::memory_order_acquire) &&
			    !Rollback::IsResimulating() &&
			    chan == sfRt.localPlayerSlot.load(std::memory_order_acquire)) [[unlikely]]
			{
				sfRt.core.ObserveHpadRead(
					static_cast<uint32_t>(static_cast<sint32>(buffers[0].hold)),
					buffers[0].triggerL,
					buffers[0].triggerR);
			}
			return 1;
		}

		// Live adapter 0/1: drain 16-entry sub-frame hardware ring oldest -> newest,
		// OR-accumulate trigger/release edges so sub-frame taps/releases are never dropped,
		// and write newest-first into buffers[0..min(n,count)-1].
		std::array<GameCube::PadStatus, nsyshid::GameCubeAdapterDevice::kSubframeRingCapacity> ringSamples{};
		size_t n = nsyshid::GameCubeAdapterDevice::DrainSubframeRing(
			chan, ringSamples.data(), ringSamples.size());
		if (n > 0u)
		{
			// Offline match guest-frame-stepped GC input delay (1000 Hz burst-preserving):
			// Runs ONCE per HPADRead on the intact oldest->newest burst across all 8 GC ports (0..7)
			// (idempotent within the same guestFrame), replacing ringSamples[0..n-1] with the delayed
			// frame's sub-frame samples so 1000 Hz accumTrig/accumRel edges survive with zero wall-clock drift.
			bool offlineDelayed = false;
			if (ggggChan < kMaxAdapters && OnlinePlugin::GetActive() != nullptr)
			{
				offlineDelayed = OnlinePlugin::ApplyOfflineGcSubframePacket(
					chan, ringSamples.data(), n, ringSamples.size());
			}
			// Hoist online plugin check and full 8-port connected mask ONCE outside the up-to-16-sample loop.
			// Both Adapter #1 (ports 0..3) and Adapter #2 (ports 4..7) route through single-port filtering
			// without fabricating synthetic Neutral() placeholders for other ports (zero Port 1 drift hijack).
			const bool filterActive = !offlineDelayed && (ggggChan < kMaxAdapters) &&
			                          (OnlinePlugin::GetActive() != nullptr && OnlinePlugin::IsOverlayActive(false));
			uint8_t connectedPortMask = 0u;
			if (filterActive)
			{
				connectedPortMask |= static_cast<uint8_t>(1u << (chan & 7u));
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					for (uint32 a = 0u; a < kMaxAdapters; ++a)
					{
						if (!prov->is_connected(a))
							continue;
						for (uint32 q = 0u; q < GameCube::kNumPorts; ++q)
						{
							if (prov->device_connected(a, q))
								connectedPortMask |= static_cast<uint8_t>(1u << (a * GameCube::kNumPorts + q));
						}
					}
				}
#endif
			}
			const auto sameRawPad = [](const GameCube::PadStatus& a, const GameCube::PadStatus& b) noexcept -> bool {
				return a.type == b.type &&
				       a.buttons == b.buttons &&
				       a.stickX == b.stickX &&
				       a.stickY == b.stickY &&
				       a.cStickX == b.cStickX &&
				       a.cStickY == b.cStickY &&
				       a.triggerL == b.triggerL &&
				       a.triggerR == b.triggerR &&
				       a.rumblePower == b.rumblePower &&
				       a.bootZeroInvalid == b.bootZeroInvalid;
			};

			std::array<HPADStatus, nsyshid::GameCubeAdapterDevice::kSubframeRingCapacity> statuses{};
			uint32 accumTrig = 0u;
			uint32 accumRel = 0u;
			GameCube::PadStatus prevRaw{};
			GameCube::PadStatus prevFiltered{};
			for (size_t i = 0u; i < n; ++i)
			{
				GameCube::PadStatus effectivePad = ringSamples[i];
				if (filterActive)
				{
					if (i > 0u && sameRawPad(ringSamples[i], prevRaw))
					{
						effectivePad = prevFiltered;
					}
					else
					{
						prevRaw = ringSamples[i];
						OnlinePlugin::FilterSingleGcAdapterPort(chan, effectivePad, connectedPortMask);
						prevFiltered = effectivePad;
					}
				}
				FillHPADStatus(chan, effectivePad, statuses[i]);
				accumTrig |= static_cast<uint32>(static_cast<sint32>(statuses[i].trigger));
				accumRel |= static_cast<uint32>(static_cast<sint32>(statuses[i].release));
			}
			const sint32 outCount = std::min<sint32>(count, static_cast<sint32>(n));
			Rollback::EnsureWritable(buffers, static_cast<size_t>(outCount) * sizeof(HPADStatus));
			for (sint32 i = 0; i < outCount; ++i)
				buffers[i] = statuses[n - 1u - static_cast<size_t>(i)];
			buffers[0].trigger = static_cast<sint32>(accumTrig);
			buffers[0].release = static_cast<sint32>(accumRel);
			return outCount;
		}

		// Fallback when unread == 0 (first connection frame clearing is_new_connection,
		// PhobGCC bootZeroInvalid -6, disconnects, or mapped controller fallback).
		std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
		nsyshid::GameCubeAdapterDevice::SampleEffectiveAdapterPorts(ggggChan, ports);

		Rollback::EnsureWritable(buffers, sizeof(HPADStatus));
		FillHPADStatus(chan, ports[port], buffers[0]);
		return 1;
	}

	sint32 HPADControlMotor(uint32 chan, sint32 command)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (chan >= static_cast<uint32>(kMaxChannels))
			return -6;
		g_hpad.rt.motorCommand[chan] = command;
		nsyshid::GameCubeAdapterDevice::ForwardPortRumble(chan, command == HPAD_MOTOR_COMMAND_RUMBLE);
		return 0;
	}

	sint32 HPADRecalibrate(uint32 chan)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (chan >= static_cast<uint32>(kMaxChannels))
			return -6;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (!Rollback::IsNetConnected() && !Rollback::IsSessionRunning())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				prov->reset_device_type(chan / kPortsPerAdapter, chan % kPortsPerAdapter);
			}
		}
#endif
		return 0;
	}

	sint32 HPADGetGGGGStatus(uint32 ggggChan, HPADGGGGStatus* status)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (ggggChan >= static_cast<uint32>(kMaxAdapters) || !status)
			return -6;

		Rollback::EnsureWritable(status, sizeof(HPADGGGGStatus));
		const bool active = (ggggChan == 0)
			? IsAdapter0Active()
			: IsAdapter1Active();
		status->connected = active ? 1u : 0u;
		status->powerSupplyConnected = active ? 1u : 0u;
		status->active = active ? 1u : 0u;
		return 0;
	}

	MPTR HPADSetConnectCallback(uint32 chan, MPTR callback)
	{
		if (chan >= static_cast<uint32>(kMaxChannels))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.connectCallback[chan];
		g_hpad.rt.connectCallback[chan] = callback;
		if (callback != MPTR_NULL)
			g_hpad.rt.lastNotifiedPortConnected[chan] = -1;
		return prev;
	}

	MPTR HPADSetGgggConnectCallback(uint32 ggggChan, MPTR callback)
	{
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.ggggConnectCallback[ggggChan];
		g_hpad.rt.ggggConnectCallback[ggggChan] = callback;
		if (callback != MPTR_NULL)
			g_hpad.rt.lastNotifiedGgggConnected[ggggChan] = -1;
		return prev;
	}

	MPTR HPADSetPowerSupplyCallback(uint32 ggggChan, MPTR callback)
	{
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.powerSupplyCallback[ggggChan];
		g_hpad.rt.powerSupplyCallback[ggggChan] = callback;
		if (callback != MPTR_NULL)
			g_hpad.rt.lastNotifiedPowerSupply[ggggChan] = -1;
		return prev;
	}

	MPTR HPADSetSamplingCallback(uint32 ggggChan, MPTR callback)
	{
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.samplingCallback[ggggChan];
		g_hpad.rt.samplingCallback[ggggChan] = callback;
		return prev;
	}

	sint32 HPADResetDevice(uint32 ggggChan, MPTR callback)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return -6;
		g_hpad.rt.pendingResetCallback[ggggChan] = callback;
		return 0;
	}

	sint32 BETA_DEBUG_DUMP() { return 0; }
	sint32 BETA_DEBUG_GET_QUEUE_SIZE() { return 0; }
	sint32 BETA_DEBUG_GET_RAW_DATA() { return 0; }
	sint32 BETA_DEBUG_SEND_REPT_ID() { return 0; }
	sint32 BETA_DEBUG_SET_DUMP_MODE() { return 0; }

	void Rollback_CaptureState(std::vector<uint8_t>& out)
	{
		out.resize(sizeof(HPADRuntimeState));
		std::memcpy(out.data(), &g_hpad.rt, sizeof(HPADRuntimeState));
	}

	void Rollback_RestoreState(const std::vector<uint8_t>& in)
	{
		if (in.size() < sizeof(HPADRuntimeState))
			return;
		std::memcpy(&g_hpad.rt, in.data(), sizeof(HPADRuntimeState));
	}

	class : public COSModule
	{
	public:
		std::string_view GetName() override
		{
			return "nn_hpad";
		}

		void RPLMapped() override
		{
			s_hpadStaticData.Allocate();
			ResetRuntimeState();

			cafeExportRegister("nn_hpad", HPADInit, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADShutdown, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADRead, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADControlMotor, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADRecalibrate, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADGetGGGGStatus, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetConnectCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetGgggConnectCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetPowerSupplyCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetSamplingCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADResetDevice, LogType::InputAPI);

			cafeExportRegister("nn_hpad", BETA_DEBUG_DUMP, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_GET_QUEUE_SIZE, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_GET_RAW_DATA, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_SEND_REPT_ID, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_SET_DUMP_MODE, LogType::InputAPI);
		}

		void RPLUnmapped() override
		{
			StopAlarm();
			nsyshid::GameCubeAdapterDevice::UninstallHardwareReportHook();
			nsyshid::GameCubeAdapterDevice::FlushSubframeRings();
			for (uint32 p = 0; p < static_cast<uint32>(kMaxChannels); ++p)
				nsyshid::GameCubeAdapterDevice::ForwardPortRumble(p, false);
			ResetRuntimeState();
			s_hpadStaticData.Deallocate();
		}
	} s_COSNNHPADModule;

	COSModule* GetModule()
	{
		return &s_COSNNHPADModule;
	}
} // namespace nn::hpad
