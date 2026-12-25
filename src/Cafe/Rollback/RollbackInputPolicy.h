#pragma once

#include "input/api/GameCube/GCPadStatus.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace Rollback
{
	// Resolves fallback GameCube adapter port states when no rollback GC frame input
	// or headless script is active in GameCubeAdapterDevice::SampleEffectivePorts.
	// Returns true when live host USB polling must be short-circuited.
	//
	// During networked rollback pre-Frame-0 launch (once CompleteHandshake sets
	// IsNetConnected()=true and before StepSession() delivers Frame 0), keep every
	// active GC slot connected and neutral so guest PadManager never observes an
	// HPAD unplug blackout.
	inline bool FillPreFrameZeroRollbackGcPorts(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		uint8_t netActiveSlotMask,
		uint8_t gcModeSlotMask,
		std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts) noexcept
	{
		if (!isSessionRunning && !(isNetConnected && isGameplayRollbackEligible))
			return false;

		if (isNetConnected)
		{
			const uint8_t activeGcMask = static_cast<uint8_t>(netActiveSlotMask & gcModeSlotMask);
			for (size_t p = 0; p < GameCube::kNumPorts; ++p)
			{
				if ((activeGcMask & (1u << p)) != 0u)
					outPorts[p] = GameCube::PadStatus::Neutral();
			}
		}
		return true;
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
		bool hasRollbackInput) noexcept
	{
		if (isVirtualRollbackPro || hasRollbackInput)
			return false;
		if (!isNetConnected || !isGcMode)
			return false;
		return isSessionRunning || isGameplayRollbackEligible;
	}

	// Returns true when a non-GC VPAD channel must deliver connected-neutral input
	// instead of polling live host hardware during the networked rollback / pre-Frame-0
	// window (before StepSession delivers Frame 0 or when a non-GC slot has no rollback
	// frame yet). Prevents unsynchronized live host VPAD buttons/sticks from leaking in
	// non-GC and mixed GC+VPAD/Pro matches without causing a disconnect blackout.
	inline bool ShouldNeutralizeLiveVpadInRollback(
		bool isSessionRunning,
		bool isNetConnected,
		bool isGameplayRollbackEligible,
		bool isSlotGc,
		bool hasRollbackInput) noexcept
	{
		if (hasRollbackInput || isSlotGc)
			return false;
		if (!isNetConnected)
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
		bool hasRollbackInput) noexcept
	{
		if (hasRollbackInput || isVirtualRollbackPro || isGcMode)
			return false;
		if (!isNetConnected)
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
			if (const int s = findFirst(false, false, true); s >= 0) return s;
			if (isValid(requestedPort) && slotHasDevice[requestedPort]) return static_cast<int>(requestedPort);
			if (const int s = findFirst(true, true, false); s >= 0) return s;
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
		if (gcBit == GameCube::BTN_L) return 1u;
		if (gcBit == GameCube::BTN_R) return 2u;
		if (gcBit == GameCube::BTN_Z) return 3u;
		return 0u;
	}

	inline constexpr uint16_t DecodeMappedShoulderCode(uint16_t code) noexcept
	{
		switch (code & 3u)
		{
		case 1u: return GameCube::BTN_L;
		case 2u: return GameCube::BTN_R;
		case 3u: return GameCube::BTN_Z;
		default: return 0u;
		}
	}

	inline constexpr uint16_t PackMappedShoulderRouting(const MappedShoulderRouting& r) noexcept
	{
		return static_cast<uint16_t>(
			(EncodeMappedShoulderCode(r.gcBitForL)  << 0u) |
			(EncodeMappedShoulderCode(r.gcBitForR)  << 2u) |
			(EncodeMappedShoulderCode(r.gcBitForZL) << 4u) |
			(EncodeMappedShoulderCode(r.gcBitForZR) << 6u));
	}

	inline constexpr MappedShoulderRouting UnpackMappedShoulderRouting(uint16_t packed) noexcept
	{
		MappedShoulderRouting r{};
		r.gcBitForL  = DecodeMappedShoulderCode((packed >> 0u) & 3u);
		r.gcBitForR  = DecodeMappedShoulderCode((packed >> 2u) & 3u);
		r.gcBitForZL = DecodeMappedShoulderCode((packed >> 4u) & 3u);
		r.gcBitForZR = DecodeMappedShoulderCode((packed >> 6u) & 3u);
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
} // namespace Rollback
