#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/OS/libs/padscore/padscore.h"
#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/OS/libs/nsyshid/MappedControllerToGc.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
static_assert(static_cast<uint8_t>(Smash4Online::SelfTestPadMode::MappedKpad) == Rollback::kSelfTestPadModeMappedKpad,
              "SelfTestPadMode::MappedKpad must match Rollback::kSelfTestPadModeMappedKpad");
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_SystemInfo.h"
#include "WindowSystem.h"
#include "input/InputManager.h"

namespace Rollback
{
	uint32_t GetActiveLocalKpadChannel() noexcept;
}

constinit COSStaticData s_padscoreStaticData;

// KPAD

enum class KPAD_ERROR : sint32
{
	NONE = 0,
	NO_SAMPLE_DATA = -1,
	NO_CONTROLLER = -2,
	NOT_INITIALIZED = -5,
};

// WPAD (Wii Controller stuff)

enum WPADRumble
{
	kStopRumble = 0,
	kStartRumble = 1,
};

enum class WPADBatteryLevel : uint8
{
	FULL = 4,
};

enum class WPADLed : uint8
{
	CHAN0 = (1 << 0),
	CHAN1 = (1 << 1),
	CHAN2 = (1 << 2),
	CHAN3 = (1 << 3),
};

namespace padscore 
{
	enum WPADState_t
	{
		kWPADStateMaster = 0,
		kWPADStateShutdown,
		kWPADStateInitializing,
		kWPADStateAcquired,
		kWPADStateReleased,
	};
	KPADUnifiedWpadStatus_t* g_kpad_ringbuffer = nullptr;
	uint32 g_kpad_ringbuffer_length = 0;
	bool g_wpad_callback_by_kpad = false;

	WPADState_t g_wpad_state = kWPADStateMaster;

	struct {
		CafeStaticVar<coreinit::OSAlarm_t> alarm{s_padscoreStaticData};
		bool kpad_initialized = false;

		struct WPADData
		{
			MEMPTR<void> extension_callback;
			MEMPTR<void> connectCallback;
			MEMPTR<void> sampling_callback;
			MEMPTR<void> dpd_callback;
			bool dpd_enabled = true;

			bool disconnectCalled = false;

			BtnRepeat btn_repeat{};
		} controller_data[InputManager::kMaxWPADControllers] = {};

		int max_controllers = kWPADMaxControllers; // max bt controllers?
	} g_padscore;
}


#pragma region WPAD

void padscoreExport_WPADGetStatus(PPCInterpreter_t* hCPU)
{
	cemuLog_log(LogType::InputAPI, "WPADGetStatus()");
	uint32 status = 1;
	osLib_returnFromFunction(hCPU, status);
}

void padscoreExport_WPADGetBatteryLevel(PPCInterpreter_t* hCPU)
{
	cemuLog_log(LogType::InputAPI, "WPADGetBatteryLevel()");
	osLib_returnFromFunction(hCPU, (uint32)WPADBatteryLevel::FULL);
}

static bool g_virtualConnectReported[InputManager::kMaxWPADControllers] = {};
static bool g_virtualExtReported[InputManager::kMaxWPADControllers] = {};
static uint32_t g_vctrlKpadConnectSeq[InputManager::kMaxWPADControllers] = {};
static bool g_vctrlKpadWasConnected[InputManager::kMaxWPADControllers] = {};
static std::array<Rollback::PadscoreGuestChannelState, InputManager::kMaxWPADControllers> g_guestChannelState{};
static std::atomic<uint8_t> g_guestChannelConnectedMask{ 0u };
static bool g_kpadMplsWorkSizeQueried = false;
static bool g_virtualKpadMatchWasCanonicalized = false;

static void SyncGuestChannelConnectedMask() noexcept
{
	uint8_t mask = 0u;
	for (size_t i = 0u; i < g_guestChannelState.size(); ++i)
	{
		if (g_guestChannelState[i].connected)
			mask = static_cast<uint8_t>(mask | (1u << i));
	}
	g_guestChannelConnectedMask.store(mask, std::memory_order_release);
}

static uint8_t GetEffectiveHostWpadDevType(const WPADController& controller) noexcept
{
	return Rollback::NormalizeKpadDevTypeForTitle(
		static_cast<uint8_t>(controller.get_device_type()), g_kpadMplsWorkSizeQueried);
}

static WPADDataFormat GetDataFormatForWpadDevType(uint8_t devType) noexcept
{
	switch (devType)
	{
	case kWAPDevURCC:           return kDataFormat_URCC;
	case kWAPDevClassic:
	case kWAPDevMPLSClassic:    return kDataFormat_CLASSIC;
	case kWAPDevFreestyle:
	case kWAPDevMPLSFreeStyle:  return kDataFormat_FREESTYLE_ACC_DPD;
	case kWAPDevCore:
	case kWAPDevMPLS:
	default:                    return kDataFormat_CORE_ACC_DPD;
	}
}

static bool IsVirtualRollbackProChannel(uint32 channel, int& outRollbackSlot)
{
	if (channel >= InputManager::kMaxWPADControllers) // KPAD 0..6 <-> rollback slots 1..7 (P2..P8)
		return false;
	outRollbackSlot = static_cast<int>(channel) + 1;
	const uint8_t slotBit = static_cast<uint8_t>(1u << outRollbackSlot);
	return Rollback::IsVirtualRollbackProSlotActive(
		slotBit,
		Rollback::GetGCModeSlotMask(),
		Rollback::GetNetActiveSlotMask(),
		Rollback::IsNetConnected(),
		Rollback::IsReplayPlaybackActive(),
		Rollback::IsSpectatePlaybackActive(),
		OnlinePlugin::IsMatchActiveForSlot(slotBit),
		OnlinePlugin::IsGameplayRollbackEnabled(),
		(channel == 0 && Rollback::IsNetEnabled()));
}

static bool TryGetVirtualRollbackKpadChannel(uint32 channel, int& outRollbackSlot, uint8_t& outDevType) noexcept
{
	outRollbackSlot = -1;
	outDevType = kWAPDevURCC;
	if (channel >= InputManager::kMaxWPADControllers)
		return false;
	const bool rollbackOrPlaybackActive =
		Rollback::IsNetConnected() ||
		Rollback::IsReplayPlaybackActive() ||
		Rollback::IsSpectatePlaybackActive() ||
		Rollback::IsPreFrameZeroRollbackIsolationActive() ||
		OnlinePlugin::IsMatchActiveForSlot(0xFFu);
	if (Rollback::TryGetActiveVirtualNativeKpadChannel(channel, rollbackOrPlaybackActive, outRollbackSlot, outDevType))
		return true;
	if (Rollback::HasAnyActiveNativeKpadSlot() && rollbackOrPlaybackActive)
		return false;
	if (IsVirtualRollbackProChannel(channel, outRollbackSlot))
	{
		outDevType = kWAPDevURCC;
		return true;
	}
	return false;
}

void padscoreExport_WPADProbe(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(type, uint32be, 1);

	cemuLog_log(LogType::InputAPI, "WPADProbe({})", channel);

	int rbSlot = -1;
	uint8_t rbDevType = kWAPDevURCC;
	if (TryGetVirtualRollbackKpadChannel(channel, rbSlot, rbDevType))
	{
		if (type)
			*type = rbDevType;
		osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
		return;
	}

	const bool netMatchLaunchOrActive =
		Rollback::IsPreFrameZeroRollbackIsolationActive() ||
		OnlinePlugin::IsMatchActiveForSlot(0xFFu);
	if (Rollback::ShouldSuppressLiveKpadInRollback(
	        Rollback::IsSessionRunning(),
	        Rollback::IsNetConnected(),
	        OnlinePlugin::IsGameplayRollbackEligible(),
	        Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot(),
	        /*isVirtualRollbackPro=*/false,
	        /*hasRollbackInput=*/false,
	        netMatchLaunchOrActive))
	{
		if (type)
			*type = 253;
		osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
		return;
	}

	if (RollbackHarness::IsVirtualControllerActive() && channel < InputManager::kMaxWPADControllers) [[unlikely]]
	{
		uint8_t vDevType = kWAPDevURCC;
		bool vConn = false;
		uint32_t vSeq = 0u;
		if (RollbackHarness::GetVirtualControllerHub().TryGetVirtualKpadInfo(
		        static_cast<int32_t>(channel), vDevType, vConn, vSeq))
		{
			if (type)
				*type = vConn ? static_cast<uint32>(Rollback::NormalizeKpadDevTypeForTitle(vDevType, g_kpadMplsWorkSizeQueried)) : 253u;
			osLib_returnFromFunction(hCPU, vConn ? WPAD_ERR_NONE : WPAD_ERR_NO_CONTROLLER);
			return;
		}
	}

	if(const auto controller = InputManager::instance().get_wpad_controller(channel))
	{
		if(type)
			*type = GetEffectiveHostWpadDevType(*controller);

		osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
	}
	else if (Rollback::ShouldExposeSelfTestMappedKpadChannel(
	             static_cast<uint8_t>(Smash4Online::GetCachedSelfTestPadConfig().mode),
	             static_cast<int32_t>(channel),
	             /*isVirtualRollbackPro=*/false,
	             /*suppressLiveHost=*/false,
	             /*hasVctrlKpad=*/false,
	             /*hasHostController=*/false)) [[unlikely]]
	{
		if (type)
			*type = kWAPDevURCC;

		osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
	}
	else
	{
		if(type)
			*type = 253;

		osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
	}
}

typedef struct
{
	uint32be dpd;
	uint32be speaker;
	uint32be attach;
	uint32be lowBat;
	uint32be nearempty;
	betype<WPADBatteryLevel> batteryLevel;
	betype<WPADLed> led;
	uint8 protocol;
	uint8 firmware;
}WPADInfo_t;

static_assert(sizeof(WPADInfo_t) == 0x18); // unsure

void padscoreExport_WPADGetInfoAsync(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamStructPtr(wpadInfo, WPADInfo_t, 1);
	ppcDefineParamMPTR(callbackFunc, 2);
	cemuLog_log(LogType::InputAPI, "WPADGetInfoAsync({}, 0x{:08x}, 0x{:08x})", channel, memory_getVirtualOffsetFromPointer(wpadInfo), callbackFunc);

	if (channel < InputManager::kMaxWPADControllers)
	{
		int rbSlot = -1;
		uint8_t rbDevType = kWAPDevURCC;
		const bool isVirtualKpad = TryGetVirtualRollbackKpadChannel(channel, rbSlot, rbDevType);
		bool vctrlConnected = false;
		if (RollbackHarness::IsVirtualControllerActive()) [[unlikely]]
		{
			uint8_t vDevType = kWAPDevURCC;
			uint32_t vSeq = 0u;
			if (RollbackHarness::GetVirtualControllerHub().TryGetVirtualKpadInfo(
			        static_cast<int32_t>(channel), vDevType, vctrlConnected, vSeq) && !vctrlConnected)
			{
				if (callbackFunc != MPTR_NULL)
					coreinitAsyncCallback_add(callbackFunc, 2, channel, (uint32)KPAD_ERROR::NO_CONTROLLER);
				osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
				return;
			}
		}
		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		const bool suppressLiveHost = Rollback::ShouldSuppressLiveHostWpadCallbacks(
			Rollback::IsSessionRunning(),
			Rollback::IsNetConnected(),
			OnlinePlugin::IsGameplayRollbackEligible(),
			Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot(),
			isVirtualKpad,
			netMatchLaunchOrActive,
			Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive());
		const bool hasHostCtrl = (InputManager::instance().get_wpad_controller(channel) != nullptr);
		const bool selfTestMappedKpad = Rollback::ShouldExposeSelfTestMappedKpadChannel(
			static_cast<uint8_t>(Smash4Online::GetCachedSelfTestPadConfig().mode),
			static_cast<int32_t>(channel),
			isVirtualKpad,
			suppressLiveHost,
			vctrlConnected,
			hasHostCtrl);
		const bool hostOrGuestConnected = suppressLiveHost
			? g_guestChannelState[channel].connected
			: (hasHostCtrl || selfTestMappedKpad);
		if (isVirtualKpad || vctrlConnected || hostOrGuestConnected)
		{
			wpadInfo->dpd = FALSE;
			wpadInfo->speaker = FALSE;
			wpadInfo->attach = (isVirtualKpad && rbDevType != kWAPDevCore) ? TRUE : FALSE;
			wpadInfo->lowBat = FALSE;
			wpadInfo->nearempty = FALSE;
			wpadInfo->batteryLevel = WPADBatteryLevel::FULL;
			wpadInfo->led = WPADLed::CHAN0;

			if(callbackFunc != MPTR_NULL)
				coreinitAsyncCallback_add(callbackFunc, 2, channel, (uint32)KPAD_ERROR::NONE);

			osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
			return;
		}
	}
	else
	{
		debugBreakpoint();
	}

	if (callbackFunc != MPTR_NULL)
		coreinitAsyncCallback_add(callbackFunc, 2, channel, (uint32)KPAD_ERROR::NO_CONTROLLER);

	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}

void padscoreExport_WPADRead(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(wpadStatus, WPADStatus_t, 1);
	cemuLog_log(LogType::InputAPI, "WPADRead({}, {:x})", channel, memory_getVirtualOffsetFromPointer(wpadStatus));

	if (channel < InputManager::kMaxWPADControllers)
	{
		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		const bool suppressOrNeutralize =
			Rollback::ShouldSuppressLiveKpadInRollback(
				Rollback::IsSessionRunning(),
				Rollback::IsNetConnected(),
				OnlinePlugin::IsGameplayRollbackEligible(),
				Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot(),
				/*isVirtualRollbackPro=*/false,
				/*hasRollbackInput=*/false,
				netMatchLaunchOrActive) ||
			Rollback::ShouldNeutralizeLiveKpadPreFrameZero(
				Rollback::IsSessionRunning(),
				Rollback::IsNetConnected(),
				OnlinePlugin::IsGameplayRollbackEligible(),
				Rollback::IsGCMode(),
				/*isVirtualRollbackPro=*/false,
				/*hasRollbackInput=*/false,
				netMatchLaunchOrActive);
		if (suppressOrNeutralize)
		{
			if (wpadStatus)
			{
				memset(wpadStatus, 0x00, sizeof(WPADStatus_t));
				wpadStatus->err = WPAD_ERR_NO_CONTROLLER;
			}
			osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
			return;
		}
		if(const auto controller = InputManager::instance().get_wpad_controller(channel) )
		{
			controller->WPADRead(wpadStatus);
		}
	}
	else
	{
		debugBreakpoint();
	}
	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}

void padscoreExport_WPADSetDataFormat(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamU32(fmt, 1);
	cemuLog_log(LogType::InputAPI, "WPADSetDataFormat({}, {})", channel, fmt);

	if (channel < InputManager::kMaxWPADControllers)
	{
		if (const auto controller = InputManager::instance().get_wpad_controller(channel))
			controller->set_data_format((WPADDataFormat)fmt);
	}

	osLib_returnFromFunction(hCPU, 0);
}

void padscoreExport_WPADGetDataFormat(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	cemuLog_log(LogType::InputAPI, "WPADGetDataFormat({})", channel);

	sint32 dataFormat = kDataFormat_CORE;
	if (channel < InputManager::kMaxWPADControllers)
	{
		int rbSlot = -1;
		uint8_t rbDevType = kWAPDevURCC;
		if (TryGetVirtualRollbackKpadChannel(channel, rbSlot, rbDevType))
			dataFormat = GetDataFormatForWpadDevType(rbDevType);
		else if (RollbackHarness::IsVirtualControllerActive())
		{
			uint8_t vDevType = kWAPDevURCC;
			bool vConn = false;
			uint32_t vSeq = 0u;
			if (RollbackHarness::GetVirtualControllerHub().TryGetVirtualKpadInfo(
			        static_cast<int32_t>(channel), vDevType, vConn, vSeq) && vConn)
				dataFormat = GetDataFormatForWpadDevType(
					Rollback::NormalizeKpadDevTypeForTitle(vDevType, g_kpadMplsWorkSizeQueried));
			else if (const auto controller = InputManager::instance().get_wpad_controller(channel))
				dataFormat = GetDataFormatForWpadDevType(GetEffectiveHostWpadDevType(*controller));
		}
		else if (const auto controller = InputManager::instance().get_wpad_controller(channel))
			dataFormat = GetDataFormatForWpadDevType(GetEffectiveHostWpadDevType(*controller));
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, dataFormat);
}

void padscoreExport_WPADGetInfo(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamStructPtr(wpadInfo, WPADInfo_t, 1);
	cemuLog_log(LogType::InputAPI, "WPADGetInfo({}, 0x{:08x})", channel, memory_getVirtualOffsetFromPointer(wpadInfo));

	if (channel < InputManager::kMaxWPADControllers)
	{
		int rbSlot = -1;
		uint8_t rbDevType = kWAPDevURCC;
		const bool isVirtualKpad = TryGetVirtualRollbackKpadChannel(channel, rbSlot, rbDevType);
		bool vctrlConnected = false;
		if (RollbackHarness::IsVirtualControllerActive()) [[unlikely]]
		{
			uint8_t vDevType = kWAPDevURCC;
			uint32_t vSeq = 0u;
			if (RollbackHarness::GetVirtualControllerHub().TryGetVirtualKpadInfo(
			        static_cast<int32_t>(channel), vDevType, vctrlConnected, vSeq) && !vctrlConnected)
			{
				osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
				return;
			}
		}
		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		const bool suppressLiveHost = Rollback::ShouldSuppressLiveHostWpadCallbacks(
			Rollback::IsSessionRunning(),
			Rollback::IsNetConnected(),
			OnlinePlugin::IsGameplayRollbackEligible(),
			Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot(),
			isVirtualKpad,
			netMatchLaunchOrActive,
			Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive());
		const bool hasHostCtrl = (InputManager::instance().get_wpad_controller(channel) != nullptr);
		const bool selfTestMappedKpad = Rollback::ShouldExposeSelfTestMappedKpadChannel(
			static_cast<uint8_t>(Smash4Online::GetCachedSelfTestPadConfig().mode),
			static_cast<int32_t>(channel),
			isVirtualKpad,
			suppressLiveHost,
			vctrlConnected,
			hasHostCtrl);
		const bool hostOrGuestConnected = suppressLiveHost
			? g_guestChannelState[channel].connected
			: (hasHostCtrl || selfTestMappedKpad);
		if (isVirtualKpad || vctrlConnected || hostOrGuestConnected)
		{
			wpadInfo->dpd = FALSE;
			wpadInfo->speaker = FALSE;
			wpadInfo->attach = (isVirtualKpad && rbDevType != kWAPDevCore) ? TRUE : FALSE;
			wpadInfo->lowBat = FALSE;
			wpadInfo->nearempty = FALSE;
			wpadInfo->batteryLevel = WPADBatteryLevel::FULL;
			wpadInfo->led = WPADLed::CHAN0;

			osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
			return;
		}
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}


void padscoreExport_WPADIsMotorEnabled(PPCInterpreter_t* hCPU)
{
	cemuLog_log(LogType::InputAPI, "WPADIsMotorEnabled()");
	osLib_returnFromFunction(hCPU, TRUE);
}

void padscoreExport_WPADControlMotor(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamU32(command, 1);
	cemuLog_log(LogType::InputAPI, "WPADControlMotor({}, {})", channel, command);

	const auto rumblePolicy = Rollback::EvaluateHostRumbleCommandPolicy(
		Rollback::IsResimulating(),
		OnlinePlugin::IsRumbleDisabled(),
		Rollback::IsReplayPlaybackActive(),
		Rollback::IsSpectatePlaybackActive());
	if (rumblePolicy == Rollback::HostRumbleCommandPolicy::SkipResim)
	{
		osLib_returnFromFunction(hCPU, 0);
		return;
	}
	const uint32 effectiveCommand =
		(rumblePolicy == Rollback::HostRumbleCommandPolicy::ForceStopOnly) ? kStopRumble : command;

	if (channel < InputManager::kMaxWPADControllers)
	{
		if (Rollback::IsNetConnected())
		{
			auto& im = InputManager::instance();
			const auto vpad0 = im.get_vpad_controller(0);
			const bool hasActiveVpad0 = (vpad0 != nullptr) && nsyshid::HasAnyConfiguredMapping(*vpad0);
			int virtualRbSlot = -1;
			uint8_t virtualDevType = kWAPDevURCC;
			const bool isVirtualKpad = TryGetVirtualRollbackKpadChannel(channel, virtualRbSlot, virtualDevType);
			const int guestSlot = Rollback::ResolveWpadChannelGuestRollbackSlot(
				channel, hasActiveVpad0, isVirtualKpad, isVirtualKpad ? virtualRbSlot : -1);
			if (!Rollback::ShouldDeliverHostRumbleForSlot(guestSlot))
			{
				osLib_returnFromFunction(hCPU, 0);
				return;
			}
			std::array<EmulatedControllerPtr, 8> slots{};
			for (size_t i = 0u; i < slots.size(); ++i)
				slots[i] = im.get_controller(i);
			EmulatedControllerPtr activeKpad;
			const uint32_t activeCh = Rollback::GetActiveLocalKpadChannel();
			if (activeCh < InputManager::kMaxWPADControllers)
				activeKpad = im.get_wpad_controller(activeCh);
			const uint8_t activeSrc = static_cast<uint8_t>(OnlinePlugin::GetActiveLocalPadSource());
			(void)nsyshid::DeliverMappedHostRumbleToSlots(
				slots, activeKpad, activeSrc, effectiveCommand == kStartRumble);
		}
		else if (const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			if( effectiveCommand == kStartRumble )
				controller->start_rumble();
			else
				controller->stop_rumble();
		}
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, 0);
}
#pragma endregion



#pragma region KPAD
void padscoreExport_KPADGetUnifiedWpadStatus(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(status, KPADUnifiedWpadStatus_t, 1);
	ppcDefineParamU32(count, 2);

	cemuLog_log(LogType::InputAPI, "KPADGetUnifiedWpadStatus({}, 0x{:08x}, 0x{:x})", channel, MEMPTR<void>(status).GetMPTR(), count);

	if (channel < InputManager::kMaxWPADControllers)
	{
		memset(status, 0x00, sizeof(KPADUnifiedWpadStatus_t) * count);

		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		const bool suppressOrNeutralize =
			Rollback::ShouldSuppressLiveKpadInRollback(
				Rollback::IsSessionRunning(),
				Rollback::IsNetConnected(),
				OnlinePlugin::IsGameplayRollbackEligible(),
				Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot(),
				/*isVirtualRollbackPro=*/false,
				/*hasRollbackInput=*/false,
				netMatchLaunchOrActive) ||
			Rollback::ShouldNeutralizeLiveKpadPreFrameZero(
				Rollback::IsSessionRunning(),
				Rollback::IsNetConnected(),
				OnlinePlugin::IsGameplayRollbackEligible(),
				Rollback::IsGCMode(),
				/*isVirtualRollbackPro=*/false,
				/*hasRollbackInput=*/false,
				netMatchLaunchOrActive);
		if (suppressOrNeutralize)
		{
			if (count > 0)
				status->u.core.err = WPAD_ERR_NO_CONTROLLER;
			osLib_returnFromFunction(hCPU, 0);
			return;
		}

		if (const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			switch (controller->get_data_format())
			{
			case WPAD_FMT_CORE:
			case WPAD_FMT_CORE_ACC:
			case WPAD_FMT_CORE_ACC_DPD:
			{
				status->fmt = controller->get_data_format();
				controller->WPADRead(&status->u.core);
				break;
			}
			default:
				debugBreakpoint();
			}
		}
		else
		{
			status->u.core.err = WPAD_ERR_NO_CONTROLLER;
		}
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, 0);
}

void padscoreExport_KPADSetBtnRepeat(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	float delaySec = hCPU->fpr[1].fpr;
	float pulseSec = hCPU->fpr[2].fpr;
	cemuLog_log(LogType::InputAPI, "KPADSetBtnRepeat({}, {}, {})", channel, delaySec, pulseSec);

	if (channel < InputManager::kMaxWPADControllers)
	{
		padscore::g_padscore.controller_data[channel].btn_repeat = { (int)delaySec, (int)pulseSec };
	}

	osLib_returnFromFunction(hCPU, 0);
}

void padscoreExport_KPADSetSamplingCallback(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamMPTR(callback, 1);

	cemuLog_log(LogType::InputAPI, "KPADSetSamplingCallback({}, 0x{:x})", channel, callback);

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		osLib_returnFromFunction(hCPU, MPTR_NULL);
		return;
	}

	const auto old_callback = padscore::g_padscore.controller_data[channel].sampling_callback;
	padscore::g_padscore.controller_data[channel].sampling_callback = callback;
	osLib_returnFromFunction(hCPU, old_callback.GetMPTR());
}

void padscoreExport_WPADControlDpd(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamU32(command, 1);
	ppcDefineParamMPTR(callback, 2);

	cemuLog_log(LogType::InputAPI, "WPADControlDpd({}, {}, 0x{:x})", channel, command, callback);

	if (channel < InputManager::kMaxWPADControllers)
	{
		if (const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			padscore::g_padscore.controller_data[channel].dpd_callback = callback;
			if (callback)
			{
				coreinitAsyncCallback_add(callback, 2, channel, WPAD_ERR_NONE);
			}

			osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
			return;
		}
	}

	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}

void padscoreExport_WPADSetExtensionCallback(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamMPTR(callback, 1);

	cemuLog_log(LogType::InputAPI, "WPADSetExtensionCallback({}, 0x{:x})", channel, callback);

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		osLib_returnFromFunction(hCPU, MPTR_NULL);
		return;
	}

	const auto old_callback = padscore::g_padscore.controller_data[channel].extension_callback;
	padscore::g_padscore.controller_data[channel].extension_callback = callback;
	osLib_returnFromFunction(hCPU, old_callback.GetMPTR());
}

void padscoreExport_KPADSetConnectCallback(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamMPTR(callback, 1);

	cemuLog_log(LogType::InputAPI, "KPADSetConnectCallback({}, 0x{:x})",channel, callback);

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		osLib_returnFromFunction(hCPU, MPTR_NULL);
		return;
	}

	const auto old_callback = padscore::g_padscore.controller_data[channel].connectCallback;
	padscore::g_padscore.controller_data[channel].connectCallback = callback;
	osLib_returnFromFunction(hCPU, old_callback.GetMPTR());
}

uint64 g_kpadLastRead[InputManager::kMaxWPADControllers] = {0};
uint32 g_rollbackKpadPrevHold[InputManager::kMaxWPADControllers] = {0};
bool g_kpadIsInited = true;

static uint32 ConvertVpadButtonsToPro(uint32 v)
{
	uint32 p = 0;
	if (v & 0x8000u) p |= 0x0010u; // A
	if (v & 0x4000u) p |= 0x0040u; // B
	if (v & 0x2000u) p |= 0x0008u; // X
	if (v & 0x1000u) p |= 0x0020u; // Y
	if (v & 0x0020u) p |= 0x2000u; // L
	if (v & 0x0010u) p |= 0x0200u; // R
	if (v & 0x0080u) p |= 0x0080u; // ZL
	if (v & 0x0040u) p |= 0x0004u; // ZR
	if (v & 0x0008u) p |= 0x0400u; // PLUS
	if (v & 0x0004u) p |= 0x1000u; // MINUS
	if (v & 0x0200u) p |= 0x0001u; // UP
	if (v & 0x0100u) p |= 0x4000u; // DOWN
	if (v & 0x0800u) p |= 0x0002u; // LEFT
	if (v & 0x0400u) p |= 0x8000u; // RIGHT
	return p;
}

static uint32 ConvertVpadButtonsToWiimote(uint32 v, uint8_t devType) noexcept
{
	const bool isFreestyle = (devType == kWAPDevFreestyle || devType == kWAPDevMPLSFreeStyle);
	uint32 w = 0u;
	if (isFreestyle)
	{
		if (v & 0x8000u) w |= kWPADButton_A;
		if (v & 0x4000u) w |= kWPADButton_B;
		if (v & 0x2000u) w |= kWPADButton_C;
		if (v & 0x1000u) w |= kWPADButton_2;
		if (v & 0x0020u) w |= kWPADButton_Z;
		if (v & (0x0010u | 0x0040u)) w |= kWPADButton_1;
		if (v & 0x0008u) w |= kWPADButton_Plus;
		if (v & 0x0004u) w |= kWPADButton_Minus;
		if (v & 0x0200u) w |= kWPADButton_Up;
		if (v & 0x0100u) w |= kWPADButton_Down;
		if (v & 0x0800u) w |= kWPADButton_Left;
		if (v & 0x0400u) w |= kWPADButton_Right;
	}
	else
	{
		// Sideways Wii Remote (90-degree CCW D-pad orientation)
		if (v & 0x8000u) w |= kWPADButton_2;
		if (v & 0x4000u) w |= kWPADButton_1;
		if (v & 0x0020u) w |= kWPADButton_B;
		if (v & (0x0010u | 0x0040u)) w |= kWPADButton_A;
		if (v & 0x0008u) w |= kWPADButton_Plus;
		if (v & 0x0004u) w |= kWPADButton_Minus;
		if (v & 0x0200u) w |= kWPADButton_Right;
		if (v & 0x0100u) w |= kWPADButton_Left;
		if (v & 0x0800u) w |= kWPADButton_Up;
		if (v & 0x0400u) w |= kWPADButton_Down;
	}
	return w;
}

static void FillKpadStatusFromVirtualPad(uint32 channel, uint8_t devType,
                                         const Rollback::PadInput& pad,
                                         bool applyOnlineFilter,
                                         KPADStatus_t* samplingBufs) noexcept
{
	memset(samplingBufs, 0x00, sizeof(KPADStatus_t));
	samplingBufs->wpadErr = WPAD_ERR_NONE;
	samplingBufs->data_format = static_cast<uint8>(GetDataFormatForWpadDevType(devType));
	samplingBufs->devType = devType;

	const bool isClassic = (devType == kWAPDevClassic || devType == kWAPDevMPLSClassic);
	const bool isUrcc = (devType == kWAPDevURCC);
	const bool isFreestyle = (devType == kWAPDevFreestyle || devType == kWAPDevMPLSFreeStyle);

	uint32 hold = 0u;
	if (!isUrcc && !isClassic && pad.hasRawKpad)
	{
		hold = static_cast<uint32>(pad.kpadHold) & (isFreestyle ? 0x7F1Fu : 0x1F1Fu);
	}
	else
	{
		hold = (isUrcc || isClassic)
			? ConvertVpadButtonsToPro(pad.buttons)
			: ConvertVpadButtonsToWiimote(pad.buttons, devType);
	}
	if (OnlinePlugin::ShouldStripOnlineStartButton())
	{
		hold &= (isUrcc || isClassic) ? ~static_cast<uint32>(kProButton_Plus) : ~static_cast<uint32>(kWPADButton_Plus);
	}
	const uint32 prev = g_rollbackKpadPrevHold[channel];
	g_rollbackKpadPrevHold[channel] = hold;
	uint32_t trig = hold & ~prev;
	uint32_t release = ~hold & prev;
	float lx = (!isUrcc && !isClassic && pad.hasRawKpad) ? pad.kpadFsStickX : pad.lx;
	float ly = (!isUrcc && !isClassic && pad.hasRawKpad) ? pad.kpadFsStickY : pad.ly;
	float rx = pad.rx;
	float ry = pad.ry;
	if (applyOnlineFilter)
		OnlinePlugin::FilterKpadInput(static_cast<int>(channel), devType, hold, trig, release, lx, ly, rx, ry);

	if (isUrcc)
	{
		samplingBufs->ex_status.uc.hold = hold;
		samplingBufs->ex_status.uc.trig = trig;
		samplingBufs->ex_status.uc.release = release;
		samplingBufs->ex_status.uc.lstick.x = lx;
		samplingBufs->ex_status.uc.lstick.y = ly;
		samplingBufs->ex_status.uc.rstick.x = rx;
		samplingBufs->ex_status.uc.rstick.y = ry;
		samplingBufs->ex_status.uc.charge = FALSE;
		samplingBufs->ex_status.uc.cable = TRUE;
	}
	else if (isClassic)
	{
		samplingBufs->ex_status.cl.hold = hold;
		samplingBufs->ex_status.cl.trig = trig;
		samplingBufs->ex_status.cl.release = release;
		samplingBufs->ex_status.cl.lstick.x = lx;
		samplingBufs->ex_status.cl.lstick.y = ly;
		samplingBufs->ex_status.cl.rstick.x = rx;
		samplingBufs->ex_status.cl.rstick.y = ry;
		samplingBufs->ex_status.cl.ltrigger = (hold & kCLButton_L) ? 1.0f : pad.triggerL;
		samplingBufs->ex_status.cl.rtrigger = (hold & kCLButton_R) ? 1.0f : pad.triggerR;
	}
	else
	{
		samplingBufs->hold = hold;
		samplingBufs->trig = trig;
		samplingBufs->release = release;
		if (isFreestyle)
		{
			samplingBufs->ex_status.fs.stick.x = lx;
			samplingBufs->ex_status.fs.stick.y = ly;
			if (pad.hasRawKpad)
			{
				// Deterministic 4-scalar Shake-to-Smash injection (USA v304 0x030B8B3C..0x030B8C70).
				samplingBufs->acc.x = pad.kpadAccX;
				samplingBufs->acc.y = pad.kpadAccY;
				samplingBufs->acc.z = 0.0f;
				samplingBufs->acc_value = 0.0f;
				samplingBufs->acc_speed = pad.kpadAccSpeed;
				samplingBufs->accVertical.x = pad.kpadAccVertX;
				samplingBufs->accVertical.y = 0.0f;
			}
		}
	}
}

static bool ApplyScriptedKpad(Rollback::PadInput& out)
{
	struct Entry { uint64_t sf, ef; uint32_t btns; float lx, ly; };
	static std::vector<Entry> s_entries;
	static bool s_active = false;
	static std::once_flag s_once;
	std::call_once(s_once, [] {
		const char* path = std::getenv("CEMU_KPAD_SCRIPT");
		if (!path || !*path)
			return;
		FILE* f = std::fopen(path, "r");
		if (!f)
			return;
		char line[256];
		while (std::fgets(line, sizeof(line), f))
		{
			if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
				continue;
			unsigned long long sf = 0, ef = 0;
			char btns[128] = {};
			float lx = 0.0f, ly = 0.0f;
			if (std::sscanf(line, "%llu %llu %127s %f %f", &sf, &ef, btns, &lx, &ly) >= 3)
			{
				uint32_t m = 0;
				const char* p = btns;
				while (*p)
				{
					const char* c = std::strchr(p, ',');
					std::string tok(p, c ? (size_t)(c - p) : std::strlen(p));
					if (tok == "A") m |= 0x8000u;
					else if (tok == "B") m |= 0x4000u;
					else if (tok == "X") m |= 0x2000u;
					else if (tok == "Y") m |= 0x1000u;
					else if (tok == "L") m |= 0x0020u;
					else if (tok == "R") m |= 0x0010u;
					else if (tok == "ZL") m |= 0x0080u;
					else if (tok == "ZR") m |= 0x0040u;
					else if (tok == "PLUS" || tok == "START") m |= 0x0008u;
					else if (tok == "MINUS" || tok == "SELECT") m |= 0x0004u;
					else if (tok == "UP") m |= 0x0200u;
					else if (tok == "DOWN") m |= 0x0100u;
					else if (tok == "LEFT") m |= 0x0800u;
					else if (tok == "RIGHT") m |= 0x0400u;
					if (!c) break;
					p = c + 1;
				}
				s_entries.push_back({(uint64_t)sf, (uint64_t)ef, m, lx, ly});
			}
		}
		std::fclose(f);
		s_active = true;
	});
	if (!s_active)
		return false;
	const uint64_t f = FrameTelemetry::CurrentFrame();
	out = Rollback::PadInput{};
	for (const auto& e : s_entries)
	{
		if (f >= e.sf && f <= e.ef)
		{
			out.buttons |= e.btns;
			if (e.lx != 0.0f) out.lx = e.lx;
			if (e.ly != 0.0f) out.ly = e.ly;
		}
	}
	return true;
}

sint32 _KPADRead(uint32 channel, KPADStatus_t* samplingBufs, uint32 length, betype<KPAD_ERROR>* errResult)
{

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		return 0;
	}
	
	if (g_kpadIsInited == false)
	{
		if (errResult)
			*errResult = KPAD_ERROR::NOT_INITIALIZED;

		return 0;
	}

	// Zero-bleed VirtualControllerHub explicit KPAD path (supports URCC / Classic / Core / Freestyle
	// across KPAD channels 0..6 when not in active rollback lockstep).
	if (!Rollback::IsNetConnected() && !Rollback::IsSessionRunning() &&
	    RollbackHarness::IsVirtualControllerActive()) [[unlikely]]
	{
		uint8_t vDevType = kWAPDevURCC;
		Rollback::PadInput vPad{};
		bool vConn = false;
		if (RollbackHarness::GetVirtualControllerHub().TrySampleVirtualKpad(
		        static_cast<int32_t>(channel),
		        Rollback::GetBootSwapCount(),
		        Rollback::GetSimFrame(),
		        false,
		        vDevType, vPad, vConn))
		{
			if (!vConn)
			{
				if (errResult)
					*errResult = KPAD_ERROR::NO_CONTROLLER;
				return 0;
			}
			uint64 currentTime = coreinit::OSGetTime();
			uint64 timeDif = currentTime - g_kpadLastRead[channel];
			if (length == 0 || timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000))
			{
				if (errResult)
					*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
				return 0;
			}
			g_kpadLastRead[channel] = currentTime;
			FillKpadStatusFromVirtualPad(
				channel,
				Rollback::NormalizeKpadDevTypeForTitle(vDevType, g_kpadMplsWorkSizeQueried),
				vPad, /*applyOnlineFilter=*/true, samplingBufs);
			if (errResult)
				*errResult = KPAD_ERROR::NONE;
			return 1;
		}
	}

	Rollback::PadInput rbPad{};
	int rbSlot = -1;
	uint8_t rbDevType = kWAPDevURCC;
	const bool isVirtual = TryGetVirtualRollbackKpadChannel(channel, rbSlot, rbDevType);
	const int32_t querySlot = isVirtual ? static_cast<int32_t>(rbSlot) : (static_cast<int32_t>(channel) + 1);
	const bool allowLegacyDirectQuery = !Rollback::HasAnyActiveNativeKpadSlot();
	const bool hasRbInput = (channel < InputManager::kMaxWPADControllers) &&
	                        (isVirtual || allowLegacyDirectQuery) &&
	                        Rollback::TryGetRollbackInput(querySlot, rbPad);
	if (hasRbInput || isVirtual)
	{
		if (!hasRbInput && !Rollback::IsNetConnected() &&
		    !Rollback::IsReplayPlaybackActive() && !Rollback::IsSpectatePlaybackActive())
			ApplyScriptedKpad(rbPad);
		const bool bypassRollbackThrottle = Rollback::ShouldBypassKpadRead1msThrottle(
			hasRbInput,
			isVirtual,
			Rollback::IsSessionRunning(),
			Rollback::IsNetConnected(),
			Rollback::IsReplayPlaybackActive(),
			Rollback::IsSpectatePlaybackActive());
		uint64 currentTime = coreinit::OSGetTime();
		uint64 timeDif = currentTime - g_kpadLastRead[channel];
		if (length == 0 ||
		    (!bypassRollbackThrottle && timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000)))
		{
			if (errResult)
				*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
			return 0;
		}
		g_kpadLastRead[channel] = currentTime;

		const uint8_t effVirtualDevType = isVirtual
			? rbDevType
			: (rbPad.hasRawKpad ? rbPad.kpadDevType : static_cast<uint8_t>(kWAPDevURCC));
		FillKpadStatusFromVirtualPad(
			channel, effVirtualDevType, rbPad,
			/*applyOnlineFilter=*/(!Rollback::IsNetConnected() &&
			                       !Rollback::IsSessionRunning() &&
			                       !Rollback::IsReplayPlaybackActive() &&
			                       !Rollback::IsSpectatePlaybackActive()),
			samplingBufs);
		if (errResult)
			*errResult = KPAD_ERROR::NONE;
		return 1;
	}

	const bool netMatchLaunchOrActive =
		Rollback::IsPreFrameZeroRollbackIsolationActive() ||
		OnlinePlugin::IsMatchActiveForSlot(0xFFu);
	if (Rollback::ShouldSuppressLiveKpadInRollback(
	        Rollback::IsSessionRunning(),
	        Rollback::IsNetConnected(),
	        OnlinePlugin::IsGameplayRollbackEligible(),
	        Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot(),
	        isVirtual,
	        hasRbInput,
	        netMatchLaunchOrActive))
	{
		if (errResult)
			*errResult = KPAD_ERROR::NO_CONTROLLER;
		return 0;
	}

	const auto controller = InputManager::instance().get_wpad_controller(channel);
	if (!controller)
	{
		if (Rollback::ShouldExposeSelfTestMappedKpadChannel(
		        static_cast<uint8_t>(Smash4Online::GetCachedSelfTestPadConfig().mode),
		        static_cast<int32_t>(channel),
		        isVirtual,
		        /*suppressLiveHost=*/false,
		        /*hasVctrlKpad=*/false,
		        /*hasHostController=*/false)) [[unlikely]]
		{
			uint64 currentTime = coreinit::OSGetTime();
			uint64 timeDif = currentTime - g_kpadLastRead[channel];
			if (length == 0 || timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000))
			{
				if (errResult)
					*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
				return 0;
			}
			g_kpadLastRead[channel] = currentTime;
			const bool neutralizePreFrame0 = Rollback::ShouldNeutralizeLiveKpadPreFrameZero(
				Rollback::IsSessionRunning(),
				Rollback::IsNetConnected(),
				OnlinePlugin::IsGameplayRollbackEligible(),
				Rollback::IsGCMode(),
				isVirtual,
				hasRbInput,
				netMatchLaunchOrActive);
			FillKpadStatusFromVirtualPad(
				channel, kWAPDevURCC, Rollback::PadInput{},
				/*applyOnlineFilter=*/!neutralizePreFrame0,
				samplingBufs);
			if (errResult)
				*errResult = KPAD_ERROR::NONE;
			return 1;
		}
		if (errResult)
			*errResult = KPAD_ERROR::NO_CONTROLLER;

		return 0;
	}

	const uint8_t effHostDevType = GetEffectiveHostWpadDevType(*controller);

	// Non-GC / mixed-controller pre-Frame-0 leak guard: keep the KPAD channel connected
	// (matching controller format/devType) but deliver strictly neutral input without reading
	// live host hardware until rollback Frame 0 arrives.
	if (Rollback::ShouldNeutralizeLiveKpadPreFrameZero(
	        Rollback::IsSessionRunning(),
	        Rollback::IsNetConnected(),
	        OnlinePlugin::IsGameplayRollbackEligible(),
	        Rollback::IsGCMode(),
	        isVirtual,
	        hasRbInput,
	        netMatchLaunchOrActive))
	{
		uint64 currentTime = coreinit::OSGetTime();
		uint64 timeDif = currentTime - g_kpadLastRead[channel];
		if (length == 0 || timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000))
		{
			if (errResult)
				*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
			return 0;
		}
		g_kpadLastRead[channel] = currentTime;
		memset(samplingBufs, 0x00, sizeof(KPADStatus_t));
		samplingBufs->wpadErr = WPAD_ERR_NONE;
		samplingBufs->data_format = static_cast<uint8>(GetDataFormatForWpadDevType(effHostDevType));
		samplingBufs->devType = effHostDevType;
		if (samplingBufs->devType == kWAPDevURCC)
		{
			samplingBufs->ex_status.uc.charge = FALSE;
			samplingBufs->ex_status.uc.cable = TRUE;
		}
		g_rollbackKpadPrevHold[channel] = 0u;
		if (errResult)
			*errResult = KPAD_ERROR::NONE;
		return 1;
	}

	// On console new input samples are only received every few ms and calling KPADRead(Ex) clears the internal queue regardless of length value
	// thus calling KPADRead(Ex) again too soon on the same channel will result in no data being returned
	// Games that depend on this: Affordable Space Adventures
	uint64 currentTime = coreinit::OSGetTime();
	uint64 timeDif = currentTime - g_kpadLastRead[channel];
	if(length == 0 || timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000))
	{
		if (errResult)
			*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
		return 0;
	}
	g_kpadLastRead[channel] = currentTime;

	memset(samplingBufs, 0x00, sizeof(KPADStatus_t));
	samplingBufs->wpadErr = WPAD_ERR_NONE;
	samplingBufs->data_format = static_cast<uint8>(GetDataFormatForWpadDevType(effHostDevType));
	samplingBufs->devType = effHostDevType;
	if(!WindowSystem::InputConfigWindowHasFocus())
	{
		const auto btn_repeat = padscore::g_padscore.controller_data[channel].btn_repeat;
		controller->KPADRead(*samplingBufs, btn_repeat);
	}
	if (samplingBufs->devType == kWAPDevClassic || samplingBufs->devType == kWAPDevMPLSClassic)
	{
		uint32 h = samplingBufs->ex_status.cl.hold;
		uint32 t = samplingBufs->ex_status.cl.trig;
		uint32 r = samplingBufs->ex_status.cl.release;
		float lx = samplingBufs->ex_status.cl.lstick.x, ly = samplingBufs->ex_status.cl.lstick.y;
		float rx = samplingBufs->ex_status.cl.rstick.x, ry = samplingBufs->ex_status.cl.rstick.y;
		if (OnlinePlugin::FilterKpadInput(static_cast<int>(channel), samplingBufs->devType, h, t, r, lx, ly, rx, ry))
		{
			samplingBufs->ex_status.cl.hold = h;
			samplingBufs->ex_status.cl.trig = t;
			samplingBufs->ex_status.cl.release = r;
			samplingBufs->ex_status.cl.lstick.x = lx;
			samplingBufs->ex_status.cl.lstick.y = ly;
			samplingBufs->ex_status.cl.rstick.x = rx;
			samplingBufs->ex_status.cl.rstick.y = ry;
		}
	}
	else if (samplingBufs->devType == kWAPDevURCC)
	{
		uint32 h = samplingBufs->ex_status.uc.hold;
		uint32 t = samplingBufs->ex_status.uc.trig;
		uint32 r = samplingBufs->ex_status.uc.release;
		float lx = samplingBufs->ex_status.uc.lstick.x, ly = samplingBufs->ex_status.uc.lstick.y;
		float rx = samplingBufs->ex_status.uc.rstick.x, ry = samplingBufs->ex_status.uc.rstick.y;
		if (OnlinePlugin::FilterKpadInput(static_cast<int>(channel), samplingBufs->devType, h, t, r, lx, ly, rx, ry))
		{
			samplingBufs->ex_status.uc.hold = h;
			samplingBufs->ex_status.uc.trig = t;
			samplingBufs->ex_status.uc.release = r;
			samplingBufs->ex_status.uc.lstick.x = lx;
			samplingBufs->ex_status.uc.lstick.y = ly;
			samplingBufs->ex_status.uc.rstick.x = rx;
			samplingBufs->ex_status.uc.rstick.y = ry;
		}
	}
	else if (samplingBufs->devType == kWAPDevFreestyle || samplingBufs->devType == kWAPDevMPLSFreeStyle)
	{
		uint32 h = samplingBufs->hold;
		uint32 t = samplingBufs->trig;
		uint32 r = samplingBufs->release;
		float lx = samplingBufs->ex_status.fs.stick.x, ly = samplingBufs->ex_status.fs.stick.y;
		float rx = 0.0f, ry = 0.0f;
		if (OnlinePlugin::FilterKpadInput(static_cast<int>(channel), samplingBufs->devType, h, t, r, lx, ly, rx, ry))
		{
			samplingBufs->hold = h;
			samplingBufs->trig = t;
			samplingBufs->release = r;
			samplingBufs->ex_status.fs.stick.x = lx;
			samplingBufs->ex_status.fs.stick.y = ly;
		}
	}
	else if (samplingBufs->devType == kWAPDevCore || samplingBufs->devType == kWAPDevMPLS)
	{
		uint32 h = samplingBufs->hold;
		uint32 t = samplingBufs->trig;
		uint32 r = samplingBufs->release;
		float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
		if (OnlinePlugin::FilterKpadInput(static_cast<int>(channel), samplingBufs->devType, h, t, r, lx, ly, rx, ry))
		{
			samplingBufs->hold = h;
			samplingBufs->trig = t;
			samplingBufs->release = r;
		}
	}

	if (errResult)
		*errResult = KPAD_ERROR::NONE;

	return 1;
}

void padscoreExport_KPADReadEx(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(kpadStatus, KPADStatus_t, 1);
	ppcDefineParamU32(length, 2);
	ppcDefineParamPtr(errResult, betype<KPAD_ERROR>, 3);
	cemuLog_log(LogType::InputAPI, "KPADReadEx({}, 0x{:x})", channel, length);

	sint32 samplesRead = _KPADRead(channel, kpadStatus, length, errResult);
	osLib_returnFromFunction(hCPU, samplesRead);
}

void padscoreExport_KPADRead(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(kpadStatus, KPADStatus_t, 1);
	ppcDefineParamU32(length, 2);
	cemuLog_log(LogType::InputAPI, "KPADRead({}, 0x{:x})", channel, length);

	sint32 samplesRead = _KPADRead(channel, kpadStatus, length, nullptr);
	osLib_returnFromFunction(hCPU, samplesRead);
}






#pragma endregion



namespace padscore
{
	void export_KPADEnableDPD(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamS32(channel, 0);
		cemuLog_log(LogType::InputAPI, "KPADEnableDPD({})", channel);
		cemu_assert_debug(0 <= channel && channel < InputManager::kMaxWPADControllers);

		if(const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			if (controller->get_data_format() != kDataFormat_FREESTYLE && controller->get_data_format() != 0x1F)
				g_padscore.controller_data[channel].dpd_enabled = true;
		}
		

		osLib_returnFromFunction(hCPU, 0);
	}

	void export_KPADGetMplsWorkSize(PPCInterpreter_t* hCPU)
	{
		cemuLog_log(LogType::InputAPI, "KPADGetMplsWorkSize()");
		g_kpadMplsWorkSizeQueried = true;
		osLib_returnFromFunction(hCPU, 0x5FE0);
	}

	void KPADInitEx(KPADUnifiedWpadStatus_t ring_buffer[], uint32 length)
	{
		if (g_padscore.kpad_initialized)
			return;

		for (uint32 i = 0; i < InputManager::kMaxWPADControllers; i++)
		{
			g_padscore.controller_data[i].dpd_enabled = true;


		}

		g_kpad_ringbuffer = ring_buffer;
		g_kpad_ringbuffer_length = length;
		g_padscore.kpad_initialized = true;
	}

	void export_KPADInit(PPCInterpreter_t* hCPU)
	{
		cemuLog_log(LogType::InputAPI, "KPADInit()");
		KPADInitEx(nullptr, 0);
		osLib_returnFromFunction(hCPU, 0);
	}

	void export_KPADInitEx(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamMEMPTR(ring_buffer, KPADUnifiedWpadStatus_t, 0);
		ppcDefineParamU32(length, 1);
		cemuLog_log(LogType::InputAPI, "KPADInitEx(0x{:08x}, 0x{:x})", ring_buffer.GetMPTR(), length);
		KPADInitEx(ring_buffer.GetPtr(), length);
		osLib_returnFromFunction(hCPU, 0);
	}

	void WPADSetCallbackByKPAD(bool state)
	{
		g_wpad_callback_by_kpad = state;
	}

	void export_WPADSetCallbackByKPAD(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamU32(state, 0);
		cemuLog_log(LogType::InputAPI, "WPADSetCallbackByKPAD({})", state);
		WPADSetCallbackByKPAD(state);
		osLib_returnFromFunction(hCPU, 0);
	}

	void export_KPADGetMaxControllers(PPCInterpreter_t* hCPU)
	{
		cemuLog_log(LogType::InputAPI, "KPADGetMaxControllers()");
		sint32 max_controllers = g_padscore.max_controllers;
		osLib_returnFromFunction(hCPU, max_controllers);
	}

	bool WPADIsUsedCallbackByKPAD()
	{
		return g_wpad_callback_by_kpad == TRUE;
	}

	void* WPADSetSamplingCallback(sint32 channel, void* callback)
	{
		cemu_assert_debug(0 <= channel && channel < kKPADMaxControllers);

		const auto result = g_padscore.controller_data[channel].sampling_callback;
		g_padscore.controller_data[channel].sampling_callback = callback;
		return result.GetPtr();
	}

	void export_KPADSetMaxControllers(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamU32(new_max_count, 0);
		cemuLog_log(LogType::InputAPI, "KPADSetMaxControllers({})", new_max_count);

		if (new_max_count != kKPADMaxControllers && new_max_count != kWPADMaxControllers)
		{
			debugBreakpoint();
			osLib_returnFromFunction(hCPU, -4);
			return;
		}


		const uint32 max_controllers = g_padscore.max_controllers;
		if (max_controllers == new_max_count)
		{
			osLib_returnFromFunction(hCPU, 0);
			return;
		}

		WPADSetCallbackByKPAD(FALSE);
		for (sint32 i = 0; i < kKPADMaxControllers; i++)
		{
			//WPADSetSamplingCallback(i, 0); TODO
		}

		g_padscore.max_controllers = new_max_count;
		
		WPADSetCallbackByKPAD(true);
		osLib_returnFromFunction(hCPU, new_max_count);
	}

	void export_WPADInit()
	{
		if (g_wpad_state != kWPADStateShutdown)
		{
			if (g_wpad_state == kWPADStateInitializing || g_wpad_state == kWPADStateAcquired)
				return;
		}
		g_wpad_state = kWPADStateInitializing;
	}


	enum class WPADStatus : sint32
	{
		Success = 0,
		NoController = -1,
		Busy = -2,
	};

	WPADStatus WPADIsMplsAttached(sint32 index, uint32be* attached, void* callback)
	{
		if (index >= kKPADMaxControllers)
			return WPADStatus::NoController;

		const auto controller = InputManager::instance().get_wpad_controller(index);
		*attached = controller && controller->is_mpls_attached();

		if (callback)
			PPCCoreCallback(MEMPTR(callback), index, controller ? WPADStatus::Success : WPADStatus::NoController);

		return WPADStatus::Success;
	}

	struct WPADAcc
	{
		sint32be x;
		sint32be y;
		sint32be z;
	};
	void WPADGetAccGravityUnit(sint32 index, uint32 type, WPADAcc* acc)
	{
		if (index >= kKPADMaxControllers)
			return;

		// default values for wiimote usually are around 99
		acc->x = 99;
		acc->y = 99;
		acc->z = 99;
	}


#pragma endregion

	bool IsGuestWpadChannelConnected(uint32_t channel) noexcept
	{
		if (channel >= InputManager::kMaxWPADControllers)
			return false;
		return (g_guestChannelConnectedMask.load(std::memory_order_acquire) & static_cast<uint8_t>(1u << channel)) != 0u;
	}

	void TickFunction(PPCInterpreter_t* hCPU)
	{
		auto& instance = InputManager::instance();
		const bool netMatchLaunchOrActive =
			Rollback::IsPreFrameZeroRollbackIsolationActive() ||
			OnlinePlugin::IsMatchActiveForSlot(0xFFu);
		const bool isSessionRunning = Rollback::IsSessionRunning();
		const bool isNetConnected = Rollback::IsNetConnected();
		const bool isGameplayEligible = OnlinePlugin::IsGameplayRollbackEligible();
		const bool isGcMode = Rollback::IsGCMode() || Rollback::HasAnyActiveNativeKpadSlot();
		const bool isReplayOrSpectate =
			Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive();

		std::array<Rollback::PadscoreChannelSyncInput, InputManager::kMaxWPADControllers> channelInputs{};
		std::array<std::shared_ptr<WPADController>, InputManager::kMaxWPADControllers> channelControllers{};

		// test for connected/disconnected controllers
		for (auto i = 0; i < InputManager::kMaxWPADControllers; ++i)
		{
			int rbSlot = -1;
			uint8_t rbDevType = kWAPDevURCC;
			const bool isVirtual = TryGetVirtualRollbackKpadChannel(i, rbSlot, rbDevType);
			uint8_t vDevType = kWAPDevURCC;
			bool vConn = false;
			uint32_t vSeq = 0u;
			const bool hasVctrlKpad = RollbackHarness::IsVirtualControllerActive() &&
			                          RollbackHarness::GetVirtualControllerHub().TryGetVirtualKpadInfo(i, vDevType, vConn, vSeq);
			const bool suppressLiveHost = Rollback::ShouldSuppressLiveHostWpadCallbacks(
				isSessionRunning,
				isNetConnected,
				isGameplayEligible,
				isGcMode,
				isVirtual,
				netMatchLaunchOrActive,
				isReplayOrSpectate);
			const auto controller = suppressLiveHost ? nullptr : instance.get_wpad_controller(i);
			channelControllers[i] = controller;
			const bool selfTestMappedKpad = Rollback::ShouldExposeSelfTestMappedKpadChannel(
				static_cast<uint8_t>(Smash4Online::GetCachedSelfTestPadConfig().mode),
				i,
				isVirtual,
				suppressLiveHost,
				hasVctrlKpad,
				controller != nullptr);

			Rollback::PadscoreChannelSyncInput in{};
			in.hasConnectCallback = static_cast<bool>(g_padscore.controller_data[i].connectCallback);
			in.hasExtensionCallback = static_cast<bool>(g_padscore.controller_data[i].extension_callback);
			in.disconnectCalled = g_padscore.controller_data[i].disconnectCalled;
			in.isVirtualRollbackPro = isVirtual;
			in.virtualRollbackDevType = rbDevType;
			in.hasVctrlKpad = hasVctrlKpad;
			in.vctrlConnected = vConn;
			in.vctrlDevType = Rollback::NormalizeKpadDevTypeForTitle(vDevType, g_kpadMplsWorkSizeQueried);
			in.vctrlSeqChanged = hasVctrlKpad && (g_vctrlKpadConnectSeq[i] != vSeq || g_vctrlKpadWasConnected[i] != vConn);
			in.suppressLiveHost = suppressLiveHost;
			in.hasHostController = (controller != nullptr) || selfTestMappedKpad;
			in.hostDevType = controller
				? GetEffectiveHostWpadDevType(*controller)
				: (selfTestMappedKpad ? static_cast<uint8_t>(kWAPDevURCC) : static_cast<uint8_t>(kWAPDevNotFound));
			in.hostForceReconnect = controller &&
			                        (controller->m_status == WPADController::ConnectCallbackStatus::ReportDisconnect ||
			                         controller->was_home_button_down());
			in.hostStatusReportConnect = controller &&
			                             (controller->m_status == WPADController::ConnectCallbackStatus::ReportConnect);
			in.hostExtReportConnect = controller &&
			                          (controller->m_extension_status == WPADController::ConnectCallbackStatus::ReportConnect);
			channelInputs[i] = in;

			const auto act = Rollback::ResolvePadscoreChannelConnectStep(in, g_guestChannelState[i]);
			if (act.setDisconnectCalled)
				g_padscore.controller_data[i].disconnectCalled = true;
			if (act.updateVctrlTracking)
			{
				g_vctrlKpadConnectSeq[i] = vSeq;
				g_vctrlKpadWasConnected[i] = vConn;
			}
			if (controller)
			{
				if (act.setHostStatusReportConnect)
					controller->m_status = WPADController::ConnectCallbackStatus::ReportConnect;
				else if (act.clearHostStatus)
					controller->m_status = WPADController::ConnectCallbackStatus::None;
			}
			g_virtualConnectReported[i] = (isVirtual && g_guestChannelState[i].connected);
			if (act.fireConnectCallback)
			{
				// Clear bit before disconnect callback; set bit after connect callback completes
				// so guest RAM (including WPADInfo batteryLevel) is committed before readers see connected=true.
				if (act.connectErr != WPAD_ERR_NONE)
					SyncGuestChannelConnectedMask();
				cemuLog_log(LogType::InputAPI, "Calling WPADConnectCallback({}, {})", i, act.connectErr);
				PPCCoreCallback(g_padscore.controller_data[i].connectCallback, i, act.connectErr);
				if (act.connectErr == WPAD_ERR_NONE)
					SyncGuestChannelConnectedMask();
			}
		}

		// test for connected/disconnected extensions
		for (auto i = 0; i < InputManager::kMaxWPADControllers; ++i)
		{
			auto in = channelInputs[i];
			in.hasExtensionCallback = static_cast<bool>(g_padscore.controller_data[i].extension_callback);
			const auto& controller = channelControllers[i];
			const auto extAct = Rollback::ResolvePadscoreChannelExtStep(in, g_guestChannelState[i]);
			if (controller && extAct.clearHostExtStatus)
				controller->m_extension_status = WPADController::ConnectCallbackStatus::None;
			g_virtualExtReported[i] = (in.isVirtualRollbackPro && g_guestChannelState[i].connected && g_guestChannelState[i].extReported);
			if (extAct.fireExtensionCallback)
			{
				cemuLog_log(LogType::InputAPI, "Calling WPADextensionCallback({})", i);
				PPCCoreCallback(g_padscore.controller_data[i].extension_callback, i, static_cast<uint32>(extAct.extensionDevType));
			}
		}

		// call sampling callback
		for (auto i = 0; i < InputManager::kMaxWPADControllers; ++i)
		{
			if (g_padscore.controller_data[i].sampling_callback)
			{
				if (const auto& controller = channelControllers[i])
				{
					cemuLog_log(LogType::InputAPI, "Calling WPADsamplingCallback({})", i);
					PPCCoreCallback(g_padscore.controller_data[i].sampling_callback, i);
				}
			}
		}

		osLib_returnFromFunction(hCPU, 0);
	}
	void start()
	{
		OSCreateAlarm(&g_padscore.alarm);
		const uint64 start_tick = coreinit::OSGetTime();
		const uint64 period_tick = coreinit::EspressoTime::GetTimerClock() / 200; // every 5ms
		MPTR handler = PPCInterpreter_makeCallableExportDepr(TickFunction);
		OSSetPeriodicAlarm(&g_padscore.alarm, start_tick, period_tick, handler);
	}

	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "padscore";
		}

		void RPLUnmapped() override
		{
			coreinit::OSCancelAlarm(g_padscore.alarm.GetPtr());
			g_guestChannelState.fill({});
			std::memset(g_virtualConnectReported, 0, sizeof(g_virtualConnectReported));
			std::memset(g_virtualExtReported, 0, sizeof(g_virtualExtReported));
			g_kpadMplsWorkSizeQueried = false;
			g_virtualKpadMatchWasCanonicalized = false;
			SyncGuestChannelConnectedMask();
			s_padscoreStaticData.Deallocate();
		}

		void rpl_entry(uint32 moduleHandle, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
				start();
		}

		void RPLMapped() override
		{
			s_padscoreStaticData.Allocate();
			cafeExportRegister("padscore", WPADIsMplsAttached, LogType::InputAPI);
			cafeExportRegister("padscore", WPADGetAccGravityUnit, LogType::InputAPI);

			// wpad
			//osLib_addFunction("padscore", "WPADInit", padscore::export_WPADInit);

			// kpad
			osLib_addFunction("padscore", "KPADSetMaxControllers", padscore::export_KPADSetMaxControllers);
			osLib_addFunction("padscore", "KPADGetMaxControllers", padscore::export_KPADGetMaxControllers);
			osLib_addFunction("padscore", "KPADEnableDPD", padscore::export_KPADEnableDPD);
			osLib_addFunction("padscore", "KPADGetMplsWorkSize", padscore::export_KPADGetMplsWorkSize);
			osLib_addFunction("padscore", "KPADInit", padscore::export_KPADInit);
			osLib_addFunction("padscore", "KPADInitEx", padscore::export_KPADInitEx);

			osLib_addFunction("padscore", "KPADSetConnectCallback", padscoreExport_KPADSetConnectCallback);
			osLib_addFunction("padscore", "KPADReadEx", padscoreExport_KPADReadEx);
			osLib_addFunction("padscore", "KPADRead", padscoreExport_KPADRead);
			osLib_addFunction("padscore", "KPADGetUnifiedWpadStatus", padscoreExport_KPADGetUnifiedWpadStatus);
			osLib_addFunction("padscore", "KPADSetSamplingCallback", padscoreExport_KPADSetSamplingCallback);
			osLib_addFunction("padscore", "KPADSetBtnRepeat", padscoreExport_KPADSetBtnRepeat);

			osLib_addFunction("padscore", "WPADGetBatteryLevel", padscoreExport_WPADGetBatteryLevel);
			osLib_addFunction("padscore", "WPADControlMotor", padscoreExport_WPADControlMotor);
			osLib_addFunction("padscore", "WPADIsMotorEnabled", padscoreExport_WPADIsMotorEnabled);
			osLib_addFunction("padscore", "WPADGetStatus", padscoreExport_WPADGetStatus);
			osLib_addFunction("padscore", "WPADProbe", padscoreExport_WPADProbe);
			osLib_addFunction("padscore", "WPADGetInfoAsync", padscoreExport_WPADGetInfoAsync);
			osLib_addFunction("padscore", "WPADGetInfo", padscoreExport_WPADGetInfo);
			osLib_addFunction("padscore", "WPADSetConnectCallback", padscoreExport_KPADSetConnectCallback);
			osLib_addFunction("padscore", "WPADSetDataFormat", padscoreExport_WPADSetDataFormat);
			osLib_addFunction("padscore", "WPADGetDataFormat", padscoreExport_WPADGetDataFormat);
			osLib_addFunction("padscore", "WPADRead", padscoreExport_WPADRead);
			osLib_addFunction("padscore", "WPADSetExtensionCallback", padscoreExport_WPADSetExtensionCallback);
			osLib_addFunction("padscore", "WPADSetSamplingCallback", padscoreExport_KPADSetSamplingCallback);
			osLib_addFunction("padscore", "WPADControlDpd", padscoreExport_WPADControlDpd);

			osLib_addFunction("padscore", "WPADSetCallbackByKPAD", padscore::export_WPADSetCallbackByKPAD);
		};

	}s_COSCoreinitModule;

	void CanonicalizeVirtualKpadStateForMatchStart(uint8_t activeVirtualChannelMask) noexcept
	{
		if (activeVirtualChannelMask == 0u)
			return;
		g_virtualKpadMatchWasCanonicalized = true;
		for (size_t ch = 0u; ch < InputManager::kMaxWPADControllers; ++ch)
		{
			const bool active = ((activeVirtualChannelMask & static_cast<uint8_t>(1u << ch)) != 0u);
			int rbSlot = -1;
			uint8_t rbDevType = kWAPDevURCC;
			(void)TryGetVirtualRollbackKpadChannel(static_cast<uint32>(ch), rbSlot, rbDevType);
			g_kpadLastRead[ch] = 0u;
			g_rollbackKpadPrevHold[ch] = 0u;
			g_virtualConnectReported[ch] = active;
			g_virtualExtReported[ch] = active;
			g_guestChannelState[ch].connected = active;
			g_guestChannelState[ch].extReported = active;
			g_guestChannelState[ch].devType = active ? rbDevType : static_cast<uint8_t>(kWAPDevNotFound);
		}
		SyncGuestChannelConnectedMask();
	}

	void OnVirtualRollbackKpadEnded() noexcept
	{
		if (!g_virtualKpadMatchWasCanonicalized)
			return;
		g_virtualKpadMatchWasCanonicalized = false;
		auto& im = InputManager::instance();
		for (size_t ch = 0u; ch < InputManager::kMaxWPADControllers; ++ch)
		{
			g_virtualConnectReported[ch] = false;
			g_virtualExtReported[ch] = false;
			if (const auto controller = im.get_wpad_controller(ch))
			{
				controller->m_status = WPADController::ConnectCallbackStatus::ReportConnect;
				controller->m_extension_status = WPADController::ConnectCallbackStatus::ReportConnect;
			}
		}
	}

	void Rollback_CaptureState(std::vector<uint8_t>& out)
	{
		const size_t bytes = sizeof(g_kpadLastRead) + sizeof(g_rollbackKpadPrevHold) +
		                     sizeof(g_virtualConnectReported) + sizeof(g_virtualExtReported) +
		                     sizeof(g_guestChannelState);
		out.resize(bytes);
		size_t off = 0;
		std::memcpy(out.data() + off, g_kpadLastRead, sizeof(g_kpadLastRead)); off += sizeof(g_kpadLastRead);
		std::memcpy(out.data() + off, g_rollbackKpadPrevHold, sizeof(g_rollbackKpadPrevHold)); off += sizeof(g_rollbackKpadPrevHold);
		std::memcpy(out.data() + off, g_virtualConnectReported, sizeof(g_virtualConnectReported)); off += sizeof(g_virtualConnectReported);
		std::memcpy(out.data() + off, g_virtualExtReported, sizeof(g_virtualExtReported)); off += sizeof(g_virtualExtReported);
		std::memcpy(out.data() + off, g_guestChannelState.data(), sizeof(g_guestChannelState));
	}

	void Rollback_RestoreState(const std::vector<uint8_t>& in)
	{
		const size_t legacyBytes = sizeof(g_kpadLastRead) + sizeof(g_rollbackKpadPrevHold) +
		                           sizeof(g_virtualConnectReported) + sizeof(g_virtualExtReported);
		if (in.size() < legacyBytes)
			return;
		size_t off = 0;
		std::memcpy(g_kpadLastRead, in.data() + off, sizeof(g_kpadLastRead)); off += sizeof(g_kpadLastRead);
		std::memcpy(g_rollbackKpadPrevHold, in.data() + off, sizeof(g_rollbackKpadPrevHold)); off += sizeof(g_rollbackKpadPrevHold);
		std::memcpy(g_virtualConnectReported, in.data() + off, sizeof(g_virtualConnectReported)); off += sizeof(g_virtualConnectReported);
		std::memcpy(g_virtualExtReported, in.data() + off, sizeof(g_virtualExtReported)); off += sizeof(g_virtualExtReported);
		if (in.size() >= legacyBytes + sizeof(g_guestChannelState))
		{
			std::memcpy(g_guestChannelState.data(), in.data() + off, sizeof(g_guestChannelState));
			SyncGuestChannelConnectedMask();
		}
	}

	COSModule* GetModule()
	{
		return &s_COSCoreinitModule;
	}

}
