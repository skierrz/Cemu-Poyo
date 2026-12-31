#pragma once

#include "input/api/GameCube/GCPadStatus.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace Rollback
{
	// Lock-free pre-Frame-0 launch isolation gate armed for online matches from the instant
	// State::LaunchingMatch begins until DisengageGameplayMatchRollback / CSS return.
	// Guarantees identical HPAD/KPAD/VPAD topology and suppresses live USB subframe rings
	// across mixed controller setups BEFORE Rollback::IsNetConnected() flips wall-clock true.
	inline std::atomic<bool>& PreFrameZeroRollbackIsolationStorage() noexcept
	{
		static std::atomic<bool> s_active{ false };
		return s_active;
	}

	inline void SetPreFrameZeroRollbackIsolationActive(bool active) noexcept
	{
		PreFrameZeroRollbackIsolationStorage().store(active, std::memory_order_release);
	}

	inline bool IsPreFrameZeroRollbackIsolationActive() noexcept
	{
		return PreFrameZeroRollbackIsolationStorage().load(std::memory_order_acquire);
	}

	struct EffectiveRollbackSlotMasks
	{
		uint8_t activeSlotMask = 0u;
		uint8_t gcSlotMask = 0u;
		bool isPlayback = false;
	};

	// Resolves authoritative active slot mask & GC mode slot mask across live netplay,
	// deterministic replay playback, and live spectate playback so nn_hpad Adapter 0/1,
	// VPAD suppression, and KPAD suppression all see the recorded/live match topology
	// even when EmulateGameCubeAdapter is false.
	inline constexpr EffectiveRollbackSlotMasks ResolveEffectiveRollbackSlotMasks(
		bool isNetConnected,
		uint8_t netActiveSlotMask,
		uint8_t netGcSlotMask,
		bool isReplayPlaybackActive,
		uint8_t replayPortsMask,
		uint8_t replayGcMask,
		bool isSpectatePlaybackActive = false,
		uint8_t spectatePortsMask = 0u,
		uint8_t spectateGcMask = 0u) noexcept
	{
		if (isNetConnected)
			return { netActiveSlotMask, netGcSlotMask, false };
		if (isReplayPlaybackActive)
			return { replayPortsMask, replayGcMask, true };
		if (isSpectatePlaybackActive)
			return { spectatePortsMask, spectateGcMask, true };
		return { netActiveSlotMask, netGcSlotMask, false };
	}

	// Gate for serving recorded replay / live spectate inputs in TryGetRollbackInput /
	// TryGetRollbackGCInput: NEVER serve Frame-0 inputs before g_sessionRunning flips true
	// so State::LaunchingMatch receives strictly Neutral() via FillPreFrameZeroRollbackAdapterGcPorts
	// (preventing Frame-0 input leak and premature HPAD prevHold edge latch).
	inline constexpr bool ShouldServeReplayPlaybackInput(
		bool isNetConnected,
		bool isSessionRunning,
		bool isPlaybackActive,
		int32_t slot,
		uint8_t playbackPortsMask,
		uint8_t playbackGcMask,
		bool wantGc) noexcept
	{
		if (isNetConnected || !isSessionRunning || !isPlaybackActive)
			return false;
		if (slot < 0 || slot >= 8)
			return false;
		const uint8_t bit = static_cast<uint8_t>(1u << slot);
		if ((playbackPortsMask & bit) == 0u)
			return false;
		const bool slotIsGc = (playbackGcMask & bit) != 0u;
		return slotIsGc == wantGc;
	}

	// Gate for suppressing GamePad (VPAD) channel when a slot uses GC rollback across
	// live netplay, replay playback, and live spectate playback (matching live GC netplay
	// even when EmulateGameCubeAdapter is false).
	inline constexpr bool ShouldSuppressVpadForGcRollbackSlot(
		bool isNetConnected,
		bool isReplayPlaybackActive,
		bool isSpectatePlaybackActive,
		bool isSlotGc,
		bool isSessionRunning,
		bool isGameplayRollbackEligible,
		bool suppressVpadInGcMode,
		bool gcEmulationEnabled) noexcept
	{
		if (suppressVpadInGcMode && gcEmulationEnabled)
			return true;
		const bool netOrPlayback =
			isNetConnected || isReplayPlaybackActive || isSpectatePlaybackActive;
		return netOrPlayback && isSlotGc && (isSessionRunning || isGameplayRollbackEligible);
	}

	// Gate for exposing virtual rollback Pro Controller (URCC) on KPAD channels 0..6
	// (rollback slots 1..7) for non-GC slots across live netplay, replay, and spectate.
	inline constexpr bool IsVirtualRollbackProSlotActive(
		uint8_t slotBit,
		uint8_t gcModeSlotMask,
		uint8_t activeSlotMask,
		bool isNetConnected,
		bool isReplayPlaybackActive,
		bool isSpectatePlaybackActive,
		bool isOnlineMatchActiveForSlot,
		bool isGameplayRollbackEnabled,
		bool isChannel0NetEnabled) noexcept
	{
		if ((gcModeSlotMask & slotBit) != 0u)
			return false;
		const bool netOrPlayback =
			isNetConnected || isReplayPlaybackActive || isSpectatePlaybackActive;
		if (netOrPlayback && (activeSlotMask & slotBit) != 0u)
			return true;
		if (isOnlineMatchActiveForSlot)
			return true;
		if (!isGameplayRollbackEnabled)
			return isChannel0NetEnabled;
		return false;
	}

	// Resolves fallback GameCube adapter port states when no rollback GC frame input
	// or headless script is active in GameCubeAdapterDevice::SampleEffectivePorts.
	// Returns true when live host USB polling must be short-circuited.
	//
	// During networked rollback pre-Frame-0 launch (from State::LaunchingMatch entry,
	// without waiting for CompleteHandshake to flip IsNetConnected()=true, and before
	// StepSession() delivers Frame 0), keep every active GC slot connected and neutral
	// so guest PadManager never observes an HPAD unplug blackout or wall-clock race.
	inline bool FillPreFrameZeroRollbackAdapterGcPorts(
		uint32_t adapterIndex,
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		uint8_t netActiveSlotMask,
		uint8_t gcModeSlotMask,
		std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts,
		bool isNetMatchLaunching = false) noexcept
	{
		const bool netRollbackActive =
			isNetConnected || isNetMatchLaunching || IsPreFrameZeroRollbackIsolationActive();
		if (!isSessionRunning && !(netRollbackActive && isGameplayRollbackEligible))
			return false;

		if (netRollbackActive && adapterIndex < 2u)
		{
			const uint8_t shift = static_cast<uint8_t>(adapterIndex * 4u);
			const uint8_t activeGcMask = static_cast<uint8_t>((netActiveSlotMask & gcModeSlotMask) >> shift);
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
			{
				if ((activeGcMask & (1u << p)) != 0u)
					outPorts[p] = GameCube::PadStatus::Neutral();
			}
		}
		return true;
	}

	inline bool FillPreFrameZeroRollbackGcPorts(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		uint8_t netActiveSlotMask,
		uint8_t gcModeSlotMask,
		std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts,
		bool isNetMatchLaunching = false) noexcept
	{
		return FillPreFrameZeroRollbackAdapterGcPorts(
			0u, isSessionRunning, isNetConnected, isGameplayRollbackEligible,
			netActiveSlotMask, gcModeSlotMask, outPorts, isNetMatchLaunching);
	}

	// Determines whether nn_hpad Adapter #2 (ggggChan == 1, channels 4..7) is active:
	// - When rollback/netplay topology is active, adapter 1 is strictly driven by active
	//   rollback GC slots 4..7 so a second physical USB adapter can never leak into 2P-4P
	//   online matches while 5-8P online rooms stay 100% deterministic.
	// - Outside rollback/netplay, adapter 1 is suppressed whenever OnlinePlugin blocks
	//   secondary GC controllers (Online CSS, Stage Strike, Online modals, Practice queue)
	//   so physical ports 4..7 never leak unblocked inputs into online menus, while offline
	//   local 5-8P Smash remains 100% live whenever a second WUP-028 adapter is connected.
	inline constexpr bool EvaluateHpadAdapter1Active(
		bool rollbackTopologyActive,
		uint8_t netActiveSlotMask,
		uint8_t gcModeSlotMask,
		bool emulationEnabled,
		bool physicalAdapter1Connected,
		bool blockSecondaryAdapter = false) noexcept
	{
		if (rollbackTopologyActive)
			return ((netActiveSlotMask & gcModeSlotMask & 0xF0u) != 0u);
		if (blockSecondaryAdapter)
			return false;
		return emulationEnabled && physicalAdapter1Connected;
	}

	// Returns true when live host KPAD channels must be suppressed (reported as
	// NO_CONTROLLER) during GC-mode networked rollback (matching vpad.cpp) so live
	// Pro/Classic controllers never leak into guest PadManager while leaving offline
	// gameplay and KPAD-mode online play connected.
	inline bool ShouldSuppressLiveKpadInRollback(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		bool isGcMode,
		bool isVirtualRollbackPro,
		bool hasRollbackInput,
		bool isNetMatchLaunching = false) noexcept
	{
		if (isVirtualRollbackPro || hasRollbackInput)
			return false;
		const bool netRollbackActive =
			isNetConnected || isNetMatchLaunching || IsPreFrameZeroRollbackIsolationActive();
		if (!netRollbackActive || !isGcMode)
			return false;
		return isSessionRunning || isGameplayRollbackEligible;
	}

	// Returns true when a VPAD channel must deliver connected-neutral input instead
	// of polling live host hardware during the networked rollback / pre-Frame-0 launch
	// window (before StepSession delivers Frame 0 or before IsNetConnected() flips true).
	// Prevents unsynchronized live host VPAD buttons/sticks from leaking in non-GC,
	// mixed GC+VPAD/Pro, and pre-connect GC matches without causing a disconnect blackout.
	inline bool ShouldNeutralizeLiveVpadInRollback(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		bool isSlotGc,
		bool hasRollbackInput,
		bool isNetMatchLaunching = false) noexcept
	{
		if (hasRollbackInput)
			return false;
		const bool preFrameZeroLaunching =
			isNetMatchLaunching || IsPreFrameZeroRollbackIsolationActive();
		const bool netRollbackActive = isNetConnected || preFrameZeroLaunching;
		if (!netRollbackActive)
			return false;
		// Once IsNetConnected()==true, GC slots are already suppressed via NO_CONTROLLER
		// in vpad.cpp; during pre-connect LaunchingMatch (!isNetConnected), neutralize
		// GC slots too so host GamePad input cannot leak before handshake finishes.
		if (isSlotGc && isNetConnected)
			return false;
		return isSessionRunning || isGameplayRollbackEligible;
	}

	// Returns true when a non-GC KPAD channel must deliver connected-neutral input
	// instead of polling live host hardware during the networked rollback / pre-Frame-0
	// window (non-GC or mixed GC+Pro matches where ShouldSuppressLiveKpadInRollback
	// keeps the channel connected).
	inline bool ShouldNeutralizeLiveKpadPreFrameZero(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		bool isGcMode,
		bool isVirtualRollbackPro,
		bool hasRollbackInput,
		bool isNetMatchLaunching = false) noexcept
	{
		if (hasRollbackInput || isVirtualRollbackPro || isGcMode)
			return false;
		const bool netRollbackActive =
			isNetConnected || isNetMatchLaunching || IsPreFrameZeroRollbackIsolationActive();
		if (!netRollbackActive)
			return false;
		return isSessionRunning || isGameplayRollbackEligible;
	}

	// Local pad source codes matching OnlinePlugin::LocalPadSource:
	//   0 = Vpad, 1 = Kpad, 2 = GameCube
	inline constexpr uint8_t kLocalPadSourceVpad = 0u;
	inline constexpr uint8_t kLocalPadSourceKpad = 1u;
	inline constexpr uint8_t kLocalPadSourceGameCube = 2u;

	// Returns true when SampleLocalHostPad should sample a mapped Cemu controller
	// (VPAD/Pro/Classic/Wiimote/Keyboard) BEFORE polling a physical WUP-028 USB port.
	// Stops an idle physical GameCube controller sitting in port 0 from hijacking
	// an active VPAD or KPAD player once online gameplay begins.
	inline constexpr bool ShouldPreferMappedOverPhysicalGc(
		bool allowMappedFallback,
		bool isNetOrGameplayRollback,
		uint8_t activeLocalPadSource) noexcept
	{
		return allowMappedFallback &&
		       isNetOrGameplayRollback &&
		       (activeLocalPadSource != kLocalPadSourceGameCube);
	}

	// Returns true when GameCubeAdapterDevice::SampleLocalHostPad may project a virtual
	// Mapped* device (MappedVpad / MappedPro / MappedClassic / MappedWiimote / MappedNunchuk /
	// MappedKeyboard) into an HPAD GameCube port. Restricted strictly to callers with
	// allowMappedFallback==true (in-match rollback capture or explicit map_controllers mode)
	// so virtual VPAD/KPAD menu inputs never dual-fire into HPAD alongside VPADRead/KPADRead.
	inline constexpr bool ShouldAllowVirtualMappedGcProjection(bool allowMappedFallback) noexcept
	{
		return allowMappedFallback;
	}

	// Controller kind tags for ResolveMappedHostControllerSlot (slots 0..7):
	//   0 = None, 1 = VPAD, 2 = Pro, 3 = Classic, 4 = Wiimote
	inline constexpr uint8_t kMappedCtrlKindNone = 0u;
	inline constexpr uint8_t kMappedCtrlKindVpad = 1u;
	inline constexpr uint8_t kMappedCtrlKindPro = 2u;
	inline constexpr uint8_t kMappedCtrlKindClassic = 3u;
	inline constexpr uint8_t kMappedCtrlKindWiimote = 4u;

	// Resolves which InputManager player slot (0..7) should back SampleFromMappedController.
	// Offline multi-port callers (preferGlobalLocalResolution == false) bind strictly to
	// requestedPort. Online / local-host callers scan across slots 0..7 so controllers
	// placed in controller1.xml..controller7.xml (e.g. XInput/Pro/Classic/Wiimote when
	// controller0.xml is empty or holds an unmapped placeholder) work seamlessly online.
	inline int ResolveMappedHostControllerSlot(
		const std::array<bool, 8>& slotPresent,
		const std::array<bool, 8>& slotHasDevice,
		const std::array<uint8_t, 8>& slotKind,
		uint32_t requestedPort,
		bool preferGlobalLocalResolution,
		uint8_t activeLocalPadSource) noexcept
	{
		auto isValid = [&](uint32_t idx) noexcept -> bool {
			return idx < 8u && slotPresent[idx] && slotKind[idx] != kMappedCtrlKindNone;
		};
		if (!preferGlobalLocalResolution)
			return isValid(requestedPort) ? static_cast<int>(requestedPort) : -1;

		auto findFirst = [&](bool wantDevice, bool wantVpad, bool wantWpad) noexcept -> int {
			for (uint32_t i = 0u; i < 8u; ++i)
			{
				if (!isValid(i))
					continue;
				if (wantDevice && !slotHasDevice[i])
					continue;
				const bool isVpad = (slotKind[i] == kMappedCtrlKindVpad);
				const bool isWpad = (slotKind[i] >= kMappedCtrlKindPro);
				if ((wantVpad && isVpad) || (wantWpad && isWpad))
					return static_cast<int>(i);
			}
			return -1;
		};

		if (activeLocalPadSource == kLocalPadSourceKpad)
		{
			if (const int s = findFirst(true, false, true); s >= 0) return s;
			// Prefer any other live mapped controller (e.g. mapped VPAD) over an unmapped WPAD placeholder.
			if (isValid(requestedPort) && slotHasDevice[requestedPort]) return static_cast<int>(requestedPort);
			if (const int s = findFirst(true, true, false); s >= 0) return s;
			if (const int s = findFirst(false, false, true); s >= 0) return s;
			if (const int s = findFirst(false, true, false); s >= 0) return s;
			return -1;
		}
		if (activeLocalPadSource == kLocalPadSourceVpad)
		{
			if (isValid(requestedPort) && slotKind[requestedPort] == kMappedCtrlKindVpad && slotHasDevice[requestedPort])
				return static_cast<int>(requestedPort);
			if (const int s = findFirst(true, true, false); s >= 0) return s;
			// If controller0.xml has no bound device (empty/placeholder) while a real controller
			// lives in controller1.xml..controller7.xml, prefer the bound controller over a dead slot.
			if (const int s = findFirst(true, false, true); s >= 0) return s;
			if (isValid(requestedPort) && slotKind[requestedPort] == kMappedCtrlKindVpad)
				return static_cast<int>(requestedPort);
			if (const int s = findFirst(false, true, false); s >= 0) return s;
			if (const int s = findFirst(false, false, true); s >= 0) return s;
			return -1;
		}

		// GameCube fallback (no physical WUP-028 responding): prefer requestedPort with device,
		// then any slot 0..7 with a bound physical device, then any present slot.
		if (isValid(requestedPort) && slotHasDevice[requestedPort])
			return static_cast<int>(requestedPort);
		if (const int s = findFirst(true, true, true); s >= 0) return s;
		if (isValid(requestedPort))
			return static_cast<int>(requestedPort);
		return findFirst(false, true, true);
	}

	// Host rumble routing decision for HPAD / WUP-028 motor commands (single source of truth
	// shared by GameCubeAdapter::ForwardPortRumble and SyncHostRumbleFromState).
	enum class HostRumbleTarget : uint8_t
	{
		Suppress = 0,
		PhysicalWup028 = 1,
		MappedController = 2,
	};

	// Pure host-rumble gate shared by nsyshid/GameCubeAdapter and padscore/WPADControlMotor:
	// - SkipResim: rollback resimulation / scripted test runs skip hardware writes completely.
	// - ForceStopOnly: disabled rumble, replay playback, or live spectate playback converts
	//   start -> stop while letting stop commands flush cleanly so no motor stays buzzing.
	// - Allow: normal pass-through of start and stop commands.
	enum class HostRumbleCommandPolicy : uint8_t
	{
		Allow = 0,
		SkipResim = 1,
		ForceStopOnly = 2,
	};

	inline constexpr HostRumbleCommandPolicy EvaluateHostRumbleCommandPolicy(
		bool isResimulating,
		bool isRumbleDisabled,
		bool isReplayPlaybackActive,
		bool isSpectatePlaybackActive,
		bool isScriptedRun = false) noexcept
	{
		if (isResimulating || isScriptedRun)
			return HostRumbleCommandPolicy::SkipResim;
		if (isRumbleDisabled || isReplayPlaybackActive || isSpectatePlaybackActive)
			return HostRumbleCommandPolicy::ForceStopOnly;
		return HostRumbleCommandPolicy::Allow;
	}

	inline HostRumbleTarget EvaluateNetplayHostRumbleTarget(
		bool isResimulating,
		bool isRumbleDisabled,
		bool isNetConnected,
		int targetGuestSlot,
		int localPlayerSlot,
		uint8_t activeLocalPadSource,
		bool physicalHostAdapterConnected,
		bool isReplayOrSpectatePlayback = false) noexcept
	{
		if (isResimulating || isRumbleDisabled || isReplayOrSpectatePlayback)
			return HostRumbleTarget::Suppress;
		if (isNetConnected)
		{
			if (targetGuestSlot != localPlayerSlot)
				return HostRumbleTarget::Suppress;
			if (activeLocalPadSource != kLocalPadSourceGameCube || !physicalHostAdapterConnected)
				return HostRumbleTarget::MappedController;
			return HostRumbleTarget::PhysicalWup028;
		}
		return physicalHostAdapterConnected ? HostRumbleTarget::PhysicalWup028 : HostRumbleTarget::Suppress;
	}

	// Deterministic 8-port probe order for mid-match physical GC adapter sampling:
	// always probes the active local port first, then the remaining 7 ports in ascending order.
	inline constexpr std::array<uint32_t, 8> GcAdapterPortOrder(uint32_t currentLocalPort) noexcept
	{
		const uint32_t primary = currentLocalPort & 7u;
		std::array<uint32_t, 8> order{};
		order[0] = primary;
		size_t outIdx = 1u;
		for (uint32_t p = 0u; p < 8u; ++p)
		{
			if (p != primary)
				order[outIdx++] = p;
		}
		return order;
	}

	// True strictly when a connected GC pad reports a real digital button press (bits 0..11,
	// excluding upper status/origin bits 0xF000 and excluding analog stick drift).
	inline constexpr bool HasRealGcButtonPress(const GameCube::PadStatus& pad) noexcept
	{
		return pad.IsConnected() && ((pad.buttons & GameCube::BTN_MASK) != 0u);
	}

	// Pure mid-match GC port selection policy:
	// - Uses currentLocalPort unconditionally whenever it is sampled (no switch).
	// - Only commits a mid-match switch to a spare GC port when the primary port failed to
	//   sample AND the spare port is connected with a real digital button press (excluding
	//   status bits), preventing idle/plugged-in spare controllers from hijacking the match.
	inline constexpr bool SelectMidMatchGcPort(
		uint32_t currentLocalPort,
		const std::array<bool, 8>& portSampled,
		const std::array<GameCube::PadStatus, 8>& portPads,
		uint32_t& outSelectedPort,
		bool& outCommittedSwitch) noexcept
	{
		outCommittedSwitch = false;
		const auto order = GcAdapterPortOrder(currentLocalPort);
		const uint32_t primary = order[0];
		if (portSampled[primary])
		{
			outSelectedPort = primary;
			return true;
		}
		for (size_t i = 1u; i < order.size(); ++i)
		{
			const uint32_t spare = order[i];
			if (portSampled[spare] && HasRealGcButtonPress(portPads[spare]))
			{
				outSelectedPort = spare;
				outCommittedSwitch = true;
				return true;
			}
		}
		outSelectedPort = primary;
		return false;
	}

	// Resolves the Smash 4 rollback player slot (0..7) corresponding to a guest WPAD/KPAD channel.
	// When a mapped GamePad (VPAD) occupies slot 0 or the channel is a virtual rollback Pro slot
	// (P2..P8), WPAD channel N maps to slot N + 1. When no mapped VPAD is present (solo Pro/8BitDo
	// in P1), WPAD channel N maps directly to slot N so P1 (localSlot == 0) rumble is delivered.
	inline int ResolveWpadChannelGuestRollbackSlot(
		uint32_t wpadChannel,
		bool hasActiveVpad0,
		bool isVirtualRollbackProChannel,
		int explicitVirtualRollbackSlot = -1) noexcept
	{
		if (explicitVirtualRollbackSlot >= 0)
			return explicitVirtualRollbackSlot;
		if (isVirtualRollbackProChannel || hasActiveVpad0)
			return static_cast<int>(wpadChannel) + 1;
		return static_cast<int>(wpadChannel);
	}

	// Retail Smash 4 PadKpad::decode (0x033716B8, 0x03371950, 0x03371A94) branches on raw
	// devType == 1 (Nunchuk) and devType == 2 (Classic), NOT 6/7 (MPLS variants), whenever
	// the title never enabled MotionPlus. Normalize 5->0, 6->1, 7->2 cleanly.
	inline constexpr uint8_t NormalizeKpadDevTypeForTitle(uint8_t rawDevType, bool titleEnabledMpls) noexcept
	{
		if (titleEnabledMpls)
			return rawDevType;
		switch (rawDevType)
		{
		case 5u: return 0u; // kWAPDevMPLS -> kWAPDevCore
		case 6u: return 1u; // kWAPDevMPLSFreeStyle -> kWAPDevFreestyle
		case 7u: return 2u; // kWAPDevMPLSClassic -> kWAPDevClassic
		default: return rawDevType;
		}
	}

	// Lock-free atomic per-slot native KPAD topology (PadType::kWiimote=3, kNunchuk=4)
	// shared across live rollback netplay, pre-Frame-0 launch isolation, .sm4rep replay
	// playback, and live spectate playback.
	struct NativeKpadTopologyStorage
	{
		std::atomic<uint64_t> packedPadTypes{ 0ull }; // byte s = slot s PadType (0=kGcc, 3=kWiimote, 4=kNunchuk)
		std::atomic<uint8_t> activeHumanMask{ 0u };
	};

	inline NativeKpadTopologyStorage& ActiveNativeKpadTopologyStorage() noexcept
	{
		static NativeKpadTopologyStorage s_storage{};
		return s_storage;
	}

	inline void SetActiveRollbackSlotPadTypes(uint8_t activeHumanMask,
	                                          const std::array<uint8_t, 8>& slotPadTypes) noexcept
	{
		uint64_t packed = 0ull;
		for (size_t s = 0u; s < 8u; ++s)
			packed |= (static_cast<uint64_t>(slotPadTypes[s]) << (s * 8u));
		auto& st = ActiveNativeKpadTopologyStorage();
		st.packedPadTypes.store(packed, std::memory_order_release);
		st.activeHumanMask.store(activeHumanMask, std::memory_order_release);
	}

	inline void ClearActiveRollbackSlotPadTypes() noexcept
	{
		auto& st = ActiveNativeKpadTopologyStorage();
		st.activeHumanMask.store(0u, std::memory_order_release);
		st.packedPadTypes.store(0ull, std::memory_order_release);
	}

	inline std::array<uint8_t, 8> GetActiveRollbackSlotPadTypes() noexcept
	{
		const uint64_t packed = ActiveNativeKpadTopologyStorage().packedPadTypes.load(std::memory_order_acquire);
		std::array<uint8_t, 8> out{};
		for (size_t s = 0u; s < 8u; ++s)
			out[s] = static_cast<uint8_t>((packed >> (s * 8u)) & 0xFFu);
		return out;
	}

	inline uint8_t GetActiveRollbackSlotPadType(int slot) noexcept
	{
		if (slot < 0 || slot >= 8)
			return 0u;
		const uint64_t packed = ActiveNativeKpadTopologyStorage().packedPadTypes.load(std::memory_order_acquire);
		return static_cast<uint8_t>((packed >> (static_cast<size_t>(slot) * 8u)) & 0xFFu);
	}

	inline uint8_t GetActiveRollbackKpadHumanMask() noexcept
	{
		return ActiveNativeKpadTopologyStorage().activeHumanMask.load(std::memory_order_acquire);
	}

	inline bool IsNativeKpadPadType(uint8_t padType) noexcept
	{
		return padType == 3u || padType == 4u; // smash4_online::PadType::kWiimote / kNunchuk
	}

	inline bool IsSlotActiveNativeKpad(int slot) noexcept
	{
		if (slot < 0 || slot >= 8)
			return false;
		const auto& st = ActiveNativeKpadTopologyStorage();
		const uint8_t mask = st.activeHumanMask.load(std::memory_order_acquire);
		if ((mask & (1u << static_cast<unsigned>(slot))) == 0u)
			return false;
		const uint64_t packed = st.packedPadTypes.load(std::memory_order_acquire);
		const uint8_t pt = static_cast<uint8_t>((packed >> (static_cast<size_t>(slot) * 8u)) & 0xFFu);
		return IsNativeKpadPadType(pt);
	}

	inline bool HasAnyActiveNativeKpadSlot() noexcept
	{
		const auto& st = ActiveNativeKpadTopologyStorage();
		const uint8_t mask = st.activeHumanMask.load(std::memory_order_acquire);
		if (mask == 0u)
			return false;
		const uint64_t packed = st.packedPadTypes.load(std::memory_order_acquire);
		for (size_t s = 0u; s < 8u; ++s)
		{
			if ((mask & (1u << s)) == 0u)
				continue;
			const uint8_t pt = static_cast<uint8_t>((packed >> (s * 8u)) & 0xFFu);
			if (IsNativeKpadPadType(pt))
				return true;
		}
		return false;
	}

	// Deterministic channel (0..6) -> (rollbackSlot 0..7, WPADDeviceType 0/1/31) lookup for active
	// virtual KPAD rollback slots when at least one active human slot uses native Wiimote/Nunchuk.
	// When no active slot uses native Wiimote/Nunchuk (3/4), returns false so legacy
	// IsVirtualRollbackProChannel (ch -> slot ch+1) remains 100% unchanged for GC/VPAD/Pro replays.
	// Otherwise assigns channels 0..6 in ascending slot order across native 3/4 and s>0 Pro (2u)
	// slots so native KPAD and legacy Pro never collide on channel 0 (padSlot 2).
	inline bool TryResolveVirtualNativeKpadChannel(uint32_t channel,
	                                               uint8_t activeHumanMask,
	                                               const std::array<uint8_t, 8>& slotPadTypes,
	                                               int& outRollbackSlot,
	                                               uint8_t& outDevType) noexcept
	{
		outRollbackSlot = -1;
		outDevType = 31u; // kWAPDevURCC
		if (channel >= 7u || activeHumanMask == 0u)
			return false;
		bool hasAnyNativeKpad = false;
		for (int s = 0; s < 8; ++s)
		{
			if ((activeHumanMask & static_cast<uint8_t>(1u << s)) != 0u &&
			    IsNativeKpadPadType(slotPadTypes[static_cast<size_t>(s)]))
			{
				hasAnyNativeKpad = true;
				break;
			}
		}
		if (!hasAnyNativeKpad)
			return false;
		uint32_t nextCh = 0u;
		for (int s = 0; s < 8; ++s)
		{
			if ((activeHumanMask & static_cast<uint8_t>(1u << s)) == 0u)
				continue;
			const uint8_t pt = slotPadTypes[static_cast<size_t>(s)];
			if (!IsNativeKpadPadType(pt) && !(s > 0 && pt == 2u))
				continue;
			if (nextCh == channel)
			{
				outRollbackSlot = s;
				if (pt == 4u)
					outDevType = 1u; // kWAPDevFreestyle
				else if (pt == 3u)
					outDevType = 0u; // kWAPDevCore
				else
					outDevType = 31u; // kWAPDevURCC (legacy non-GC Pro)
				return true;
			}
			++nextCh;
			if (nextCh >= 7u)
				break;
		}
		return false;
	}

	inline bool TryGetActiveVirtualNativeKpadChannel(uint32_t channel,
	                                                 bool rollbackOrPlaybackActive,
	                                                 int& outRollbackSlot,
	                                                 uint8_t& outDevType) noexcept
	{
		outRollbackSlot = -1;
		outDevType = 31u;
		if (!rollbackOrPlaybackActive)
			return false;
		const uint8_t mask = GetActiveRollbackKpadHumanMask();
		if (mask == 0u)
			return false;
		return TryResolveVirtualNativeKpadChannel(
			channel, mask, GetActiveRollbackSlotPadTypes(), outRollbackSlot, outDevType);
	}

	// Active 4-shoulder (L, R, ZL, ZR) -> 3-shoulder (GC L, GC R, GC Z) runtime routing
	// for mapped VPAD / Pro / Classic controllers in 4Glory HPAD crossplay mode.
	//
	// Default retail Smash 4 Pro/GamePad parity (when untagged or using factory defaults):
	//   L  -> GC L (default Shield 0x03)
	//   R  -> GC R (default Shield 0x03)
	//   ZL -> GC Z (default Grab   0x04)
	//   ZR -> GC Z (default Grab   0x04)
	// When a custom KeyConfig is projected (e.g. L=Jump, R=Shield, ZL=Grab, ZR=Grab or
	// ProGCC L/R=Jump, ZL/ZR=Shield), ResolveLocalKeyConfigForNetplay publishes the exact
	// per-button target so all 4 shoulders execute their exact offline actions without collision.
	struct MappedShoulderRouting
	{
		uint16_t gcBitForL  = GameCube::BTN_L;
		uint16_t gcBitForR  = GameCube::BTN_R;
		uint16_t gcBitForZL = GameCube::BTN_Z;
		uint16_t gcBitForZR = GameCube::BTN_Z;

		constexpr bool operator==(const MappedShoulderRouting&) const noexcept = default;
	};

	inline constexpr uint16_t EncodeMappedShoulderCode(uint16_t gcBit) noexcept
	{
		switch (gcBit)
		{
		case GameCube::BTN_L:     return 1u;
		case GameCube::BTN_R:     return 2u;
		case GameCube::BTN_Z:     return 3u;
		case GameCube::BTN_A:     return 4u;
		case GameCube::BTN_B:     return 5u;
		case GameCube::BTN_X:     return 6u;
		case GameCube::BTN_Y:     return 7u;
		case GameCube::BTN_UP:    return 8u;
		case GameCube::BTN_DOWN:  return 9u;
		case GameCube::BTN_LEFT:  return 10u;
		case GameCube::BTN_RIGHT: return 11u;
		default:                  return 0u;
		}
	}

	inline constexpr uint16_t DecodeMappedShoulderCode(uint16_t code) noexcept
	{
		switch (code & 0xFu)
		{
		case 1u:  return GameCube::BTN_L;
		case 2u:  return GameCube::BTN_R;
		case 3u:  return GameCube::BTN_Z;
		case 4u:  return GameCube::BTN_A;
		case 5u:  return GameCube::BTN_B;
		case 6u:  return GameCube::BTN_X;
		case 7u:  return GameCube::BTN_Y;
		case 8u:  return GameCube::BTN_UP;
		case 9u:  return GameCube::BTN_DOWN;
		case 10u: return GameCube::BTN_LEFT;
		case 11u: return GameCube::BTN_RIGHT;
		default:  return 0u;
		}
	}

	inline constexpr uint16_t PackMappedShoulderRouting(const MappedShoulderRouting& r) noexcept
	{
		return static_cast<uint16_t>(
			(EncodeMappedShoulderCode(r.gcBitForL)  << 0u) |
			(EncodeMappedShoulderCode(r.gcBitForR)  << 4u) |
			(EncodeMappedShoulderCode(r.gcBitForZL) << 8u) |
			(EncodeMappedShoulderCode(r.gcBitForZR) << 12u));
	}

	inline constexpr MappedShoulderRouting UnpackMappedShoulderRouting(uint16_t packed) noexcept
	{
		MappedShoulderRouting r{};
		r.gcBitForL  = DecodeMappedShoulderCode((packed >> 0u) & 0xFu);
		r.gcBitForR  = DecodeMappedShoulderCode((packed >> 4u) & 0xFu);
		r.gcBitForZL = DecodeMappedShoulderCode((packed >> 8u) & 0xFu);
		r.gcBitForZR = DecodeMappedShoulderCode((packed >> 12u) & 0xFu);
		return r;
	}

	inline std::atomic<uint16_t>& ActiveMappedShoulderRoutingStorage() noexcept
	{
		static std::atomic<uint16_t> s_routing{ PackMappedShoulderRouting(MappedShoulderRouting{}) };
		return s_routing;
	}

	inline MappedShoulderRouting GetActiveMappedShoulderRouting() noexcept
	{
		return UnpackMappedShoulderRouting(ActiveMappedShoulderRoutingStorage().load(std::memory_order_acquire));
	}

	inline void SetActiveMappedShoulderRouting(const MappedShoulderRouting& r) noexcept
	{
		ActiveMappedShoulderRoutingStorage().store(PackMappedShoulderRouting(r), std::memory_order_release);
	}

	inline void ResetActiveMappedShoulderRouting() noexcept
	{
		SetActiveMappedShoulderRouting(MappedShoulderRouting{});
	}

	// Latest raw pre-projection canonical VPAD button bitmask sampled from a mapped local
	// host controller (VPAD / Pro / Classic / virtual mapped pad) riding 4Glory HPAD crossplay.
	// Cleared to 0 whenever a physical WUP-028 GameCube controller is sampled or a net session
	// resets, so in-match LRAS on mapped controllers can cleanly honor ZL+ZR+A+START,
	// L+R+A+START, and mixed shoulder chords regardless of 4->3 shoulder projection or custom binds.
	inline std::atomic<uint32_t>& LastLocalMappedVpadHoldStorage() noexcept
	{
		static std::atomic<uint32_t> s_rawVpadHold{ 0u };
		return s_rawVpadHold;
	}

	inline uint32_t GetLastLocalMappedVpadHold() noexcept
	{
		return LastLocalMappedVpadHoldStorage().load(std::memory_order_acquire);
	}

	inline void SetLastLocalMappedVpadHold(uint32_t vpadButtons) noexcept
	{
		LastLocalMappedVpadHoldStorage().store(vpadButtons, std::memory_order_release);
	}

	// Delay-aligned local mapped-controller VPAD history ring for netplay in-match LRAS.
	// Stores the raw pre-projection VPAD button hold sampled for each submitted local input
	// keyed by its exact rollback targetSimFrame = sampleFrame + delayFrames (matching the
	// exact delay of TryGetRollbackGCInput seen by remote peers). Frames [0 .. delayFrames - 1]
	// naturally resolve to 0u (neutral pre-delay frames) so local mapped LRAS never fires
	// 1..D frames early or mutates guest MeleePause RAM ahead of remote peers.
	class DelayedLocalMappedVpadRing
	{
	public:
		static constexpr size_t kCapacity = 64u;
		static constexpr int32_t kMaxDelayFrames = 9;
		static constexpr uint64_t kEmptyFrame = UINT64_MAX;

		struct Entry
		{
			uint64_t simFrame = kEmptyFrame;
			uint32_t rawVpadButtons = 0u;
		};

		void Reset() noexcept
		{
			for (auto& e : m_entries)
			{
				e.simFrame = kEmptyFrame;
				e.rawVpadButtons = 0u;
			}
		}

		void RecordTargetFrame(uint64_t targetSimFrame, uint32_t rawVpadButtons) noexcept
		{
			auto& slot = m_entries[static_cast<size_t>(targetSimFrame & (kCapacity - 1u))];
			slot.simFrame = targetSimFrame;
			slot.rawVpadButtons = rawVpadButtons;
		}

		void RecordSample(uint64_t sampleFrame, int32_t delayFrames, uint32_t rawVpadButtons) noexcept
		{
			const int32_t clampedDelay = std::clamp<int32_t>(delayFrames, 0, kMaxDelayFrames);
			const uint64_t targetSimFrame = sampleFrame + static_cast<uint64_t>(clampedDelay);
			RecordTargetFrame(targetSimFrame, rawVpadButtons);
		}

		uint32_t LookupForSimFrame(uint64_t simFrame) const noexcept
		{
			const auto& slot = m_entries[static_cast<size_t>(simFrame & (kCapacity - 1u))];
			if (slot.simFrame == simFrame)
				return slot.rawVpadButtons;
			return 0u;
		}

	private:
		std::array<Entry, kCapacity> m_entries{};
	};

	struct DelayedLocalMappedVpadRingStorage
	{
		std::mutex mtx;
		DelayedLocalMappedVpadRing ring{};
	};

	inline DelayedLocalMappedVpadRingStorage& GlobalDelayedLocalMappedVpadRing() noexcept
	{
		static DelayedLocalMappedVpadRingStorage s_storage{};
		return s_storage;
	}

	inline void ResetDelayedLocalMappedVpadHold() noexcept
	{
		auto& st = GlobalDelayedLocalMappedVpadRing();
		std::lock_guard lk(st.mtx);
		st.ring.Reset();
	}

	inline void RecordDelayedLocalMappedVpadHold(uint64_t targetSimFrame, uint32_t rawVpadButtons) noexcept
	{
		auto& st = GlobalDelayedLocalMappedVpadRing();
		std::lock_guard lk(st.mtx);
		st.ring.RecordTargetFrame(targetSimFrame, rawVpadButtons);
	}

	inline uint32_t GetDelayedLocalMappedVpadHold(uint64_t simFrame) noexcept
	{
		auto& st = GlobalDelayedLocalMappedVpadRing();
		std::lock_guard lk(st.mtx);
		return st.ring.LookupForSimFrame(simFrame);
	}

	inline constexpr uint16_t ApplyMappedShouldersToGcButtons(
		bool lDown,
		bool rDown,
		bool zlDown,
		bool zrDown,
		bool minusDown,
		const MappedShoulderRouting& routing) noexcept
	{
		uint16_t btns = 0u;
		if (lDown)  btns |= routing.gcBitForL;
		if (rDown)  btns |= routing.gcBitForR;
		if (zlDown) btns |= routing.gcBitForZL;
		if (zrDown) btns |= routing.gcBitForZR;
		if (minusDown) btns |= GameCube::BTN_Z;
		return btns;
	}

	// Single-source-of-truth VPAD bitmask -> GameCube HPAD button bitmask projection
	// honoring active MappedShoulderRouting (default retail Pro/GamePad parity:
	// L -> GC L, R -> GC R, ZL -> GC Z, ZR -> GC Z, Minus -> GC Z; never mirrors ZL onto L).
	inline constexpr uint16_t MapVpadButtonsToGcWithRouting(
		uint32_t vpadBits,
		const MappedShoulderRouting& routing) noexcept
	{
		uint16_t b = 0u;
		if (vpadBits & 0x8000u) b |= GameCube::BTN_A;
		if (vpadBits & 0x4000u) b |= GameCube::BTN_B;
		if (vpadBits & 0x2000u) b |= GameCube::BTN_X;
		if (vpadBits & 0x1000u) b |= GameCube::BTN_Y;
		if (vpadBits & 0x0800u) b |= GameCube::BTN_LEFT;
		if (vpadBits & 0x0400u) b |= GameCube::BTN_RIGHT;
		if (vpadBits & 0x0200u) b |= GameCube::BTN_UP;
		if (vpadBits & 0x0100u) b |= GameCube::BTN_DOWN;
		if (vpadBits & 0x0008u) b |= GameCube::BTN_START;
		b |= ApplyMappedShouldersToGcButtons(
			(vpadBits & 0x0020u) != 0u, // L
			(vpadBits & 0x0010u) != 0u, // R
			(vpadBits & 0x0080u) != 0u, // ZL
			(vpadBits & 0x0040u) != 0u, // ZR
			(vpadBits & 0x0004u) != 0u, // Minus
			routing);
		return b;
	}

	// Canonical reverse mapping for Smash4CrossplayHpad -> VPAD bitmask matching default
	// retail Pro/GamePad shoulder parity (GC L -> L, GC R -> R, GC Z -> ZR).
	inline constexpr uint32_t MapGcButtonsToVpadDefault(uint16_t gcButtons) noexcept
	{
		uint32_t v = 0u;
		if (gcButtons & GameCube::BTN_A)     v |= 0x8000u;
		if (gcButtons & GameCube::BTN_B)     v |= 0x4000u;
		if (gcButtons & GameCube::BTN_X)     v |= 0x2000u;
		if (gcButtons & GameCube::BTN_Y)     v |= 0x1000u;
		if (gcButtons & GameCube::BTN_LEFT)  v |= 0x0800u;
		if (gcButtons & GameCube::BTN_RIGHT) v |= 0x0400u;
		if (gcButtons & GameCube::BTN_UP)    v |= 0x0200u;
		if (gcButtons & GameCube::BTN_DOWN)  v |= 0x0100u;
		if (gcButtons & GameCube::BTN_START) v |= 0x0008u;
		if (gcButtons & GameCube::BTN_L)     v |= 0x0020u;
		if (gcButtons & GameCube::BTN_R)     v |= 0x0010u;
		if (gcButtons & GameCube::BTN_Z)     v |= 0x0040u;
		return v;
	}

	// Digital-only trigger byte helper for mapped controllers (VPAD / Pro / Classic / Wiimote).
	// Wii U GamePad and ProController have digital-only triggers offline; gating online trigger
	// bytes strictly on digital activation guarantees partial analog pulls on XInput/ProGCC
	// triggers never fire ghost shields online.
	inline constexpr uint8_t ToDigitalMappedTriggerByte(bool digitalPressed) noexcept
	{
		return digitalPressed ? 220u : 0u;
	}

	// Guest cross_f.rpx trigger-patch auto-yield flag for springless GCC digital-click
	// pass-through. Default false (pass-through enabled on unpatched Vanilla; 100% no-op
	// on spring-intact OEM GCC inputs where clamped analog >= kRetailTriggerLine).
	inline std::atomic<bool>& GuestTriggerPatchAutoYieldStorage() noexcept
	{
		static std::atomic<bool> s_detected{ false };
		return s_detected;
	}

	inline void SetGuestTriggerPatchAutoYield(bool detected) noexcept
	{
		GuestTriggerPatchAutoYieldStorage().store(detected, std::memory_order_release);
	}

	inline bool IsGuestTriggerPatchAutoYield() noexcept
	{
		return GuestTriggerPatchAutoYieldStorage().load(std::memory_order_acquire);
	}

	inline bool IsLocalGcDigitalClickPassthroughAllowed() noexcept
	{
		return !IsGuestTriggerPatchAutoYield();
	}

	// Promotes springless GCC / tall-plug / ProGCC 3.2 digital trigger clicks (BTN_L/BTN_R
	// with clamped analog < 48) to retail full press (raw 180 -> clamped 150) while leaving
	// every spring-intact OEM GCC input 100% bit-for-bit untouched.
	inline void ApplySpringlessDigitalClickPassthrough(GameCube::PadStatus& raw, bool allowed) noexcept
	{
		if (!allowed || !raw.IsConnected())
			return;
		constexpr int kRetailTriggerDeadzone = 30;
		constexpr int kRetailTriggerLine = 48;
		constexpr uint8_t kRetailFullRawTrigger = 180u; // 30 + 150 (clamped = 150)
		auto clampTrig = [](uint8_t v) noexcept -> int {
			const int iv = static_cast<int>(v);
			if (iv <= kRetailTriggerDeadzone)
				return 0;
			return std::min(iv - kRetailTriggerDeadzone, 150);
		};
		if ((raw.buttons & GameCube::BTN_L) != 0u && clampTrig(raw.triggerL) < kRetailTriggerLine)
			raw.triggerL = kRetailFullRawTrigger;
		if ((raw.buttons & GameCube::BTN_R) != 0u && clampTrig(raw.triggerR) < kRetailTriggerLine)
			raw.triggerR = kRetailFullRawTrigger;
	}

	// WPAD device type constants mirrored for header-only padscore sync policy.
	inline constexpr uint8_t kPadscoreWpadDevUrcc = 31u;
	inline constexpr uint8_t kPadscoreWpadDevNotFound = 253u;
	inline constexpr int32_t kPadscoreWpadErrNone = 0;
	inline constexpr int32_t kPadscoreWpadErrNoController = -1;

	// Guest-visible WPAD connection state per KPAD channel (0..6), snapshotted in
	// padscore::Rollback_CaptureState / Rollback_RestoreState (including BaseSnapshot).
	// Tracking what guest RAM currently believes is connected lets padscore::TickFunction
	// reconcile host InputManager controllers after BaseSnapshot restores, controller
	// hot-swaps/deletions, and virtual rollback Pro teardown without relying on
	// un-snapshotted edge flags on host WPADController instances.
	struct PadscoreGuestChannelState
	{
		bool connected = false;
		bool extReported = false;
		uint8_t devType = kPadscoreWpadDevNotFound;
	};
	static_assert(std::is_trivially_copyable_v<PadscoreGuestChannelState>);

	struct PadscoreChannelSyncInput
	{
		bool hasConnectCallback = false;
		bool hasExtensionCallback = false;
		bool disconnectCalled = false;

		bool isVirtualRollbackPro = false;
		uint8_t virtualRollbackDevType = kPadscoreWpadDevUrcc;

		bool hasVctrlKpad = false;
		bool vctrlConnected = false;
		uint8_t vctrlDevType = kPadscoreWpadDevUrcc;
		bool vctrlSeqChanged = false;

		bool suppressLiveHost = false;

		bool hasHostController = false;
		uint8_t hostDevType = kPadscoreWpadDevNotFound;
		bool hostForceReconnect = false;
		bool hostStatusReportConnect = false;
		bool hostExtReportConnect = false;
	};

	struct PadscoreChannelConnectAction
	{
		bool setDisconnectCalled = false;
		bool fireConnectCallback = false;
		int32_t connectErr = kPadscoreWpadErrNone;
		bool updateVctrlTracking = false;
		bool setHostStatusReportConnect = false;
		bool clearHostStatus = false;
	};

	struct PadscoreChannelExtAction
	{
		bool fireExtensionCallback = false;
		uint8_t extensionDevType = kPadscoreWpadDevNotFound;
		bool clearHostExtStatus = false;
	};

	// Returns true when live host WPAD connect/disconnect/extension/sampling callbacks must
	// be suppressed to preserve rollback, PreFrameZero, replay, and spectate determinism.
	inline bool ShouldSuppressLiveHostWpadCallbacks(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		bool isGcMode,
		bool isVirtualRollbackPro,
		bool isNetMatchLaunching,
		bool isReplayOrSpectatePlayback = false) noexcept
	{
		if (isVirtualRollbackPro)
			return false;
		if (isReplayOrSpectatePlayback)
			return true;
		return ShouldSuppressLiveKpadInRollback(
		           isSessionRunning,
		           isNetConnected,
		           isGameplayRollbackEligible,
		           isGcMode,
		           /*isVirtualRollbackPro=*/false,
		           /*hasRollbackInput=*/false,
		           isNetMatchLaunching) ||
		       ShouldNeutralizeLiveKpadPreFrameZero(
		           isSessionRunning,
		           isNetConnected,
		           isGameplayRollbackEligible,
		           isGcMode,
		           /*isVirtualRollbackPro=*/false,
		           /*hasRollbackInput=*/false,
		           isNetMatchLaunching);
	}

	inline constexpr PadscoreChannelConnectAction ResolvePadscoreChannelConnectStep(
		const PadscoreChannelSyncInput& in,
		PadscoreGuestChannelState& guest) noexcept
	{
		PadscoreChannelConnectAction act{};
		if (!in.hasConnectCallback)
			return act;

		if (!in.disconnectCalled)
		{
			act.setDisconnectCalled = true;
			guest = PadscoreGuestChannelState{};
			act.fireConnectCallback = true;
			act.connectErr = kPadscoreWpadErrNoController;
			return act;
		}

		if (in.isVirtualRollbackPro)
		{
			if (guest.connected && guest.devType != in.virtualRollbackDevType)
			{
				guest = PadscoreGuestChannelState{};
				act.fireConnectCallback = true;
				act.connectErr = kPadscoreWpadErrNoController;
				return act;
			}
			if (!guest.connected)
			{
				guest.connected = true;
				guest.extReported = false;
				guest.devType = in.virtualRollbackDevType;
				act.fireConnectCallback = true;
				act.connectErr = kPadscoreWpadErrNone;
				return act;
			}
			return act;
		}

		if (in.hasVctrlKpad)
		{
			if (guest.connected &&
			    (!in.vctrlConnected || in.vctrlSeqChanged || guest.devType != in.vctrlDevType))
			{
				guest = PadscoreGuestChannelState{};
				act.fireConnectCallback = true;
				act.connectErr = kPadscoreWpadErrNoController;
				if (!in.vctrlConnected)
					act.updateVctrlTracking = true;
				return act;
			}
			if (!guest.connected && in.vctrlConnected)
			{
				guest.connected = true;
				guest.extReported = false;
				guest.devType = in.vctrlDevType;
				act.fireConnectCallback = true;
				act.connectErr = kPadscoreWpadErrNone;
				act.updateVctrlTracking = true;
				return act;
			}
			if (in.vctrlSeqChanged)
				act.updateVctrlTracking = true;
			if (!guest.connected)
				guest = PadscoreGuestChannelState{};
			return act;
		}

		if (in.suppressLiveHost)
			return act;

		if (in.hasHostController)
		{
			if (guest.connected && (in.hostForceReconnect || guest.devType != in.hostDevType))
			{
				guest = PadscoreGuestChannelState{};
				act.fireConnectCallback = true;
				act.connectErr = kPadscoreWpadErrNoController;
				if (in.hostForceReconnect)
					act.setHostStatusReportConnect = true;
				return act;
			}
			if (!guest.connected)
			{
				guest.connected = true;
				guest.extReported = false;
				guest.devType = in.hostDevType;
				act.fireConnectCallback = true;
				act.connectErr = kPadscoreWpadErrNone;
				act.clearHostStatus = true;
				return act;
			}
			if (in.hostStatusReportConnect)
				act.clearHostStatus = true;
			return act;
		}

		if (guest.connected)
		{
			guest = PadscoreGuestChannelState{};
			act.fireConnectCallback = true;
			act.connectErr = kPadscoreWpadErrNoController;
		}
		else
		{
			guest = PadscoreGuestChannelState{};
		}
		return act;
	}

	// Pure decision predicate for flushing [RollbackNet] / [RollbackPerf] / [InputSuggest] /
	// [SubframeAudit] match summaries during disengage or graceful shutdown (OnTitleStopped /
	// ShutdownAll). Returns true strictly when a live match simulated >= 1 frame (or the
	// transport is connected) and the summary has not already been logged for this match.
	inline constexpr bool ShouldFlushRollbackSummaryOnTeardown(
		bool isNetConnected,
		uint64_t framesSimulated,
		bool alreadyLoggedForMatch) noexcept
	{
		return !alreadyLoggedForMatch && (isNetConnected || framesSimulated > 0ull);
	}

	// Self-test pad mode code matching Smash4Online::SelfTestPadMode::MappedKpad (2).
	inline constexpr uint8_t kSelfTestPadModeMappedKpad = 2u;

	// Returns true when padscore should expose a connected virtual Wii U Pro Controller (URCC)
	// on KPAD channel 0 for opt-in FORGLORY_SELFTEST_PAD=mapped_kpad E2E runs (matching
	// gc_port1 virtual HPAD presence in GameCubeAdapter.cpp). Strictly false (inert) unless
	// selfTestPadMode == MappedKpad, channel == 0, and no rollback Pro channel, live-host
	// suppression, VirtualControllerHub KPAD slot, or host WPADController is active.
	inline constexpr bool ShouldExposeSelfTestMappedKpadChannel(
		uint8_t selfTestPadMode,
		int32_t channel,
		bool isVirtualRollbackPro,
		bool suppressLiveHost,
		bool hasVctrlKpad,
		bool hasHostController) noexcept
	{
		return selfTestPadMode == kSelfTestPadModeMappedKpad &&
		       channel == 0 &&
		       !isVirtualRollbackPro &&
		       !suppressLiveHost &&
		       !hasVctrlKpad &&
		       !hasHostController;
	}

	// Returns true when _KPADRead must bypass the 1ms host-clock sampling throttle because
	// an authoritative rollback/replay/spectate input sample is being served. During fast
	// resimulation or replay seek, consecutive frames run in < 1ms of host wall time, so
	// throttling on OSGetTime() would return NO_SAMPLE_DATA and drop deterministic KPAD inputs.
	inline constexpr bool ShouldBypassKpadRead1msThrottle(
		bool hasRollbackInput,
		bool isVirtualRollbackKpad,
		bool isSessionRunning,
		bool isNetConnected,
		bool isReplayPlayback,
		bool isSpectatePlayback) noexcept
	{
		return (hasRollbackInput || isVirtualRollbackKpad) &&
		       (isSessionRunning || isNetConnected || isReplayPlayback || isSpectatePlayback);
	}

	inline constexpr PadscoreChannelExtAction ResolvePadscoreChannelExtStep(
		const PadscoreChannelSyncInput& in,
		PadscoreGuestChannelState& guest) noexcept
	{
		PadscoreChannelExtAction act{};
		if (!in.hasExtensionCallback)
			return act;

		if (in.isVirtualRollbackPro)
		{
			if ((guest.connected || !in.hasConnectCallback) && !guest.extReported)
			{
				guest.extReported = true;
				act.fireExtensionCallback = true;
				act.extensionDevType = in.virtualRollbackDevType;
			}
			return act;
		}

		if (in.hasVctrlKpad)
		{
			if (guest.connected && !guest.extReported)
			{
				guest.extReported = true;
				act.fireExtensionCallback = true;
				act.extensionDevType = guest.devType;
			}
			return act;
		}

		if (in.suppressLiveHost)
			return act;

		if (in.hasHostController)
		{
			if (guest.connected && (!guest.extReported || in.hostExtReportConnect))
			{
				guest.extReported = true;
				act.fireExtensionCallback = true;
				act.extensionDevType = guest.devType;
				act.clearHostExtStatus = true;
			}
			else if (!in.hasConnectCallback && in.hostExtReportConnect)
			{
				act.fireExtensionCallback = true;
				act.extensionDevType = in.hostDevType;
				act.clearHostExtStatus = true;
			}
		}
		return act;
	}
} // namespace Rollback
