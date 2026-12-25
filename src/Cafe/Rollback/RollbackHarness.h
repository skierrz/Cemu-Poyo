#pragma once

#include "Cafe/Rollback/Rollback.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace RollbackHarness
{
	inline constexpr int kMaxVirtualPorts = 8;
	inline constexpr int kMaxVirtualVpadChannels = 2;
	inline constexpr int kMaxVirtualKpadChannels = 7;

	// WPAD device type constants matching WPADController.h (kept self-contained for standalone tests).
	inline constexpr uint8_t kVctrlWpadCore = 0u;
	inline constexpr uint8_t kVctrlWpadFreestyle = 1u;
	inline constexpr uint8_t kVctrlWpadClassic = 2u;
	inline constexpr uint8_t kVctrlWpadMpls = 5u;
	inline constexpr uint8_t kVctrlWpadMplsFreestyle = 6u;
	inline constexpr uint8_t kVctrlWpadMplsClassic = 7u;
	inline constexpr uint8_t kVctrlWpadUrcc = 31u;

	enum class VirtualDeviceKind : uint8_t
	{
		None = 0,
		Wup028Raw = 1,
		MappedVpad = 2,
		MappedPro = 3,
		MappedClassic = 4,
		MappedWiimote = 5,
		MappedNunchuk = 6,
		MappedKeyboard = 7,
		VpadDirect = 8,
		KpadDirect = 9,
		HpadDirect = 10,
	};

	enum class VirtualScriptClock : uint8_t
	{
		Auto = 0,
		BootFrame = 1,
		SimFrame = 2,
	};

	inline constexpr VirtualDeviceKind ParseVirtualDeviceKind(std::string_view name) noexcept
	{
		if (name == "wup028_raw") return VirtualDeviceKind::Wup028Raw;
		if (name == "mapped_vpad") return VirtualDeviceKind::MappedVpad;
		if (name == "mapped_pro") return VirtualDeviceKind::MappedPro;
		if (name == "mapped_classic") return VirtualDeviceKind::MappedClassic;
		if (name == "mapped_wiimote") return VirtualDeviceKind::MappedWiimote;
		if (name == "mapped_nunchuk") return VirtualDeviceKind::MappedNunchuk;
		if (name == "mapped_keyboard") return VirtualDeviceKind::MappedKeyboard;
		if (name == "vpad_direct") return VirtualDeviceKind::VpadDirect;
		if (name == "kpad_direct") return VirtualDeviceKind::KpadDirect;
		if (name == "hpad_direct") return VirtualDeviceKind::HpadDirect;
		return VirtualDeviceKind::None;
	}

	inline constexpr const char* VirtualDeviceKindName(VirtualDeviceKind kind) noexcept
	{
		switch (kind)
		{
		case VirtualDeviceKind::Wup028Raw:      return "wup028_raw";
		case VirtualDeviceKind::MappedVpad:     return "mapped_vpad";
		case VirtualDeviceKind::MappedPro:      return "mapped_pro";
		case VirtualDeviceKind::MappedClassic:  return "mapped_classic";
		case VirtualDeviceKind::MappedWiimote:  return "mapped_wiimote";
		case VirtualDeviceKind::MappedNunchuk:  return "mapped_nunchuk";
		case VirtualDeviceKind::MappedKeyboard: return "mapped_keyboard";
		case VirtualDeviceKind::VpadDirect:     return "vpad_direct";
		case VirtualDeviceKind::KpadDirect:     return "kpad_direct";
		case VirtualDeviceKind::HpadDirect:     return "hpad_direct";
		case VirtualDeviceKind::None:
		default:                                return "none";
		}
	}

	inline constexpr uint8_t ParseWpadDevTypeName(std::string_view name, uint8_t fallback = kVctrlWpadUrcc) noexcept
	{
		if (name == "urcc" || name == "URCC" || name == "pro" || name == "Pro") return kVctrlWpadUrcc;
		if (name == "classic" || name == "Classic" || name == "classic_pro") return kVctrlWpadClassic;
		if (name == "mpls_classic") return kVctrlWpadMplsClassic;
		if (name == "core" || name == "Core" || name == "wiimote" || name == "sideways") return kVctrlWpadCore;
		if (name == "mpls") return kVctrlWpadMpls;
		if (name == "freestyle" || name == "Freestyle" || name == "nunchuk" || name == "nunchuck") return kVctrlWpadFreestyle;
		if (name == "mpls_freestyle") return kVctrlWpadMplsFreestyle;
		return fallback;
	}

	inline constexpr bool IsVirtualGcDeviceKind(VirtualDeviceKind kind) noexcept
	{
		return kind == VirtualDeviceKind::Wup028Raw ||
		       kind == VirtualDeviceKind::HpadDirect;
	}

	inline constexpr bool IsVirtualMappedDeviceKind(VirtualDeviceKind kind) noexcept
	{
		return kind == VirtualDeviceKind::MappedVpad ||
		       kind == VirtualDeviceKind::MappedPro ||
		       kind == VirtualDeviceKind::MappedClassic ||
		       kind == VirtualDeviceKind::MappedWiimote ||
		       kind == VirtualDeviceKind::MappedNunchuk ||
		       kind == VirtualDeviceKind::MappedKeyboard;
	}

	inline constexpr bool IsVirtualKpadDeviceKind(VirtualDeviceKind kind) noexcept
	{
		return kind == VirtualDeviceKind::KpadDirect ||
		       kind == VirtualDeviceKind::MappedPro ||
		       kind == VirtualDeviceKind::MappedClassic ||
		       kind == VirtualDeviceKind::MappedWiimote ||
		       kind == VirtualDeviceKind::MappedNunchuk;
	}

	inline constexpr bool IsVirtualVpadDeviceKind(VirtualDeviceKind kind) noexcept
	{
		return kind == VirtualDeviceKind::VpadDirect ||
		       kind == VirtualDeviceKind::MappedVpad ||
		       kind == VirtualDeviceKind::MappedKeyboard;
	}

	inline constexpr uint8_t DefaultWpadDevTypeForKind(VirtualDeviceKind kind) noexcept
	{
		switch (kind)
		{
		case VirtualDeviceKind::MappedClassic: return kVctrlWpadClassic;
		case VirtualDeviceKind::MappedWiimote: return kVctrlWpadCore;
		case VirtualDeviceKind::MappedNunchuk: return kVctrlWpadFreestyle;
		case VirtualDeviceKind::MappedPro:
		case VirtualDeviceKind::KpadDirect:
		default:                               return kVctrlWpadUrcc;
		}
	}

	// Unified "gc" / "gc_mode" / "device_kind" resolver so both Python HarnessClient
	// ("gc_mode") and legacy harness callers ("gc") select GC mode consistently.
	inline constexpr bool ResolveGcModeFlag(std::optional<bool> gcArg,
	                                        std::optional<bool> gcModeArg,
	                                        VirtualDeviceKind kindArg,
	                                        bool defaultVal) noexcept
	{
		if (gcArg.has_value() && gcModeArg.has_value())
			return *gcArg || *gcModeArg;
		if (gcModeArg.has_value())
			return *gcModeArg;
		if (gcArg.has_value())
			return *gcArg;
		if (kindArg != VirtualDeviceKind::None)
			return IsVirtualGcDeviceKind(kindArg);
		return defaultVal;
	}

	// Complete typed input specification for building a deterministic virtual controller frame.
	// Explicit raw_tl / raw_tr / raw_sx / raw_sy / raw_cx / raw_cy bytes bypass auto-trigger
	// synthesis so live E2E tests can inject springless (BTN_L=1, tl=0), PHOB bootZeroInvalid (-6),
	// and exact B0XX / ModX / ModY coordinates.
	struct VirtualPadSpec
	{
		bool gcMode = false;
		bool connected = true;
		bool bootZeroInvalid = false;
		uint32_t buttons = 0u;
		float stickX = 0.0f;
		float stickY = 0.0f;
		float cStickX = 0.0f;
		float cStickY = 0.0f;
		float triggerL = 0.0f;
		float triggerR = 0.0f;
		bool hasRawSx = false;
		bool hasRawSy = false;
		bool hasRawCx = false;
		bool hasRawCy = false;
		bool hasRawTl = false;
		bool hasRawTr = false;
		uint8_t rawSx = 128u;
		uint8_t rawSy = 128u;
		uint8_t rawCx = 128u;
		uint8_t rawCy = 128u;
		uint8_t rawTl = 0u;
		uint8_t rawTr = 0u;
	};

	inline void BuildPadFromSpec(const VirtualPadSpec& spec,
	                             Rollback::PadInput& padOut,
	                             GameCube::PadStatus& gcOut) noexcept
	{
		padOut = {};
		const auto sanitize = [](float v, float lo, float hi) noexcept -> float {
			if (!std::isfinite(v))
				return 0.0f;
			const float c = std::clamp(v, lo, hi);
			return (c == 0.0f) ? 0.0f : c;
		};
		const float sx = sanitize(spec.stickX, -1.0f, 1.0f);
		const float sy = sanitize(spec.stickY, -1.0f, 1.0f);
		const float cx = sanitize(spec.cStickX, -1.0f, 1.0f);
		const float cy = sanitize(spec.cStickY, -1.0f, 1.0f);
		const float tl = sanitize(spec.triggerL, 0.0f, 1.0f);
		const float tr = sanitize(spec.triggerR, 0.0f, 1.0f);

		if (!spec.connected)
		{
			gcOut = GameCube::PadStatus{};
			gcOut.bootZeroInvalid = spec.bootZeroInvalid;
			if (spec.gcMode)
			{
				padOut.hasRawGC = true;
				padOut.rawGC = gcOut;
			}
			return;
		}

		if (spec.bootZeroInvalid)
		{
			gcOut = GameCube::PadStatus{};
			gcOut.bootZeroInvalid = true;
			if (spec.gcMode)
			{
				padOut.hasRawGC = true;
				padOut.rawGC = gcOut;
			}
			return;
		}

		padOut.buttons = spec.buttons;
		padOut.lx = sx;
		padOut.ly = sy;
		padOut.rx = cx;
		padOut.ry = cy;
		padOut.triggerL = tl;
		padOut.triggerR = tr;

		gcOut = GameCube::PadStatus::Neutral();
		auto toGcAxis = [](float v) noexcept -> uint8_t {
			return static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + v * 100.0f)), 0, 255));
		};
		gcOut.buttons = static_cast<uint16_t>(spec.buttons & GameCube::BTN_MASK);
		gcOut.stickX = spec.hasRawSx ? spec.rawSx : toGcAxis(sx);
		gcOut.stickY = spec.hasRawSy ? spec.rawSy : toGcAxis(sy);
		gcOut.cStickX = spec.hasRawCx ? spec.rawCx : toGcAxis(cx);
		gcOut.cStickY = spec.hasRawCy ? spec.rawCy : toGcAxis(cy);
		// Preserve explicit raw trigger bytes verbatim (never force 220 when raw_tl/raw_tr are supplied).
		gcOut.triggerL = spec.hasRawTl
			? spec.rawTl
			: ((gcOut.buttons & GameCube::BTN_L) ? 220u : static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(tl * 220.0f)), 0, 255)));
		gcOut.triggerR = spec.hasRawTr
			? spec.rawTr
			: ((gcOut.buttons & GameCube::BTN_R) ? 220u : static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(tr * 220.0f)), 0, 255)));
		if (spec.gcMode)
		{
			padOut.hasRawGC = true;
			padOut.rawGC = gcOut;
		}
	}

	struct VirtualDeviceSlot
	{
		bool active = false;
		bool gcMode = false;
		bool connected = true;
		VirtualDeviceKind deviceKind = VirtualDeviceKind::None;
		uint8_t wpadDevType = kVctrlWpadUrcc;
		int8_t kpadChannel = -1; // -1 = default mapping (port 0 for explicit KPAD kinds, port-1 for legacy)
		int8_t vpadChannel = -1; // -1 = default mapping (port if < 2)
		int8_t controllerSlot = -1; // optional simulated InputManager slot 0..7
		uint8_t bootZeroFramesRemaining = 0u;
		uint32_t connectSeq = 0u;
		GameCube::PadStatus origin = GameCube::PadStatus::Neutral();
		Rollback::PadInput pad{};
		GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
	};

	struct VirtualScriptStep
	{
		uint64_t startFrame = 0u;
		uint64_t endFrame = 0u;
		int port = 0;
		bool gcMode = false;
		bool connected = true;
		bool bootZeroInvalid = false;
		VirtualDeviceKind deviceKind = VirtualDeviceKind::None;
		uint8_t wpadDevType = kVctrlWpadUrcc;
		int8_t kpadChannel = -1;
		int8_t vpadChannel = -1;
		VirtualScriptClock clock = VirtualScriptClock::Auto;
		Rollback::PadInput pad{};
		GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
	};

	// Zero-bleed 8-port / 9-controller virtual device bus.
	// Strictly inert (m_active == false) unless armed by a harness RPC.
	class VirtualControllerHub
	{
	public:
		bool IsActive() const noexcept
		{
			return m_active.load(std::memory_order_acquire);
		}

		void Reset() noexcept
		{
			std::lock_guard lk(m_mtx);
			for (auto& s : m_slots)
				s = VirtualDeviceSlot{};
			m_scripts.clear();
			m_active.store(false, std::memory_order_release);
		}

		void ConfigureSlot(int port,
		                   VirtualDeviceKind kind,
		                   bool connected,
		                   uint8_t wpadDevType,
		                   uint8_t bootZeroFrames,
		                   const GameCube::PadStatus* customOrigin = nullptr,
		                   int8_t kpadChannel = -1,
		                   int8_t vpadChannel = -1,
		                   int8_t controllerSlot = -1) noexcept
		{
			if (port < 0 || port >= kMaxVirtualPorts)
				return;
			std::lock_guard lk(m_mtx);
			auto& slot = m_slots[static_cast<size_t>(port)];
			const bool prevConn = slot.active && slot.connected;
			const uint8_t prevDev = slot.wpadDevType;
			slot.active = (kind != VirtualDeviceKind::None);
			slot.deviceKind = kind;
			slot.gcMode = IsVirtualGcDeviceKind(kind);
			slot.connected = connected;
			slot.wpadDevType = wpadDevType;
			slot.kpadChannel = kpadChannel;
			slot.vpadChannel = vpadChannel;
			slot.controllerSlot = controllerSlot;
			slot.bootZeroFramesRemaining = bootZeroFrames;
			if (customOrigin)
				slot.origin = *customOrigin;
			else
				slot.origin = GameCube::PadStatus::Neutral();
			if (!slot.connected)
			{
				slot.gc = GameCube::PadStatus{};
				slot.pad = {};
			}
			else if (bootZeroFrames > 0u)
			{
				slot.gc = GameCube::PadStatus{};
				slot.gc.bootZeroInvalid = true;
			}
			else
			{
				slot.gc = GameCube::PadStatus::Neutral();
			}
			if (prevConn != (slot.active && slot.connected) || prevDev != slot.wpadDevType)
				++slot.connectSeq;
			RecomputeActiveLocked();
		}

		void SetPad(int port, const VirtualPadSpec& spec, VirtualDeviceKind explicitKind = VirtualDeviceKind::None,
		            uint8_t explicitWpadDevType = 0xFFu) noexcept
		{
			if (port < 0 || port >= kMaxVirtualPorts)
				return;
			std::lock_guard lk(m_mtx);
			auto& slot = m_slots[static_cast<size_t>(port)];
			const bool prevConn = slot.active && slot.connected;
			if (explicitKind != VirtualDeviceKind::None)
			{
				slot.deviceKind = explicitKind;
			}
			else if (slot.deviceKind == VirtualDeviceKind::None)
			{
				slot.deviceKind = spec.gcMode ? VirtualDeviceKind::HpadDirect : VirtualDeviceKind::VpadDirect;
			}
			if (explicitWpadDevType != 0xFFu)
				slot.wpadDevType = explicitWpadDevType;
			slot.active = true;
			slot.gcMode = spec.gcMode || IsVirtualGcDeviceKind(slot.deviceKind);
			slot.connected = spec.connected;
			VirtualPadSpec effective = spec;
			effective.gcMode = slot.gcMode;
			BuildPadFromSpec(effective, slot.pad, slot.gc);
			if (prevConn != slot.connected)
				++slot.connectSeq;
			RecomputeActiveLocked();
		}

		void SetHotplug(int port, bool connected, uint8_t bootZeroFrames = 0u,
		                VirtualDeviceKind explicitKind = VirtualDeviceKind::None,
		                uint8_t explicitWpadDevType = 0xFFu) noexcept
		{
			if (port < 0 || port >= kMaxVirtualPorts)
				return;
			std::lock_guard lk(m_mtx);
			auto& slot = m_slots[static_cast<size_t>(port)];
			if (explicitKind != VirtualDeviceKind::None)
			{
				slot.deviceKind = explicitKind;
				slot.gcMode = IsVirtualGcDeviceKind(explicitKind);
			}
			if (explicitWpadDevType != 0xFFu)
				slot.wpadDevType = explicitWpadDevType;
			slot.active = true;
			slot.connected = connected;
			slot.bootZeroFramesRemaining = connected ? bootZeroFrames : 0u;
			if (!connected)
			{
				slot.gc = GameCube::PadStatus{};
				slot.pad = {};
			}
			else if (bootZeroFrames > 0u)
			{
				slot.gc = GameCube::PadStatus{};
				slot.gc.bootZeroInvalid = true;
			}
			else if (!slot.gc.IsConnected())
			{
				slot.gc = GameCube::PadStatus::Neutral();
			}
			++slot.connectSeq;
			RecomputeActiveLocked();
		}

		void ClearSlot(int port) noexcept
		{
			if (port < 0 || port >= kMaxVirtualPorts)
				return;
			std::lock_guard lk(m_mtx);
			m_slots[static_cast<size_t>(port)] = VirtualDeviceSlot{};
			RecomputeActiveLocked();
		}

		void SetScript(std::vector<VirtualScriptStep> steps)
		{
			std::lock_guard lk(m_mtx);
			m_scripts = std::move(steps);
			RecomputeActiveLocked();
		}

		size_t GetScriptStepCount() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_scripts.size();
		}

		bool HasActiveScriptSteps(uint64_t bootFrame, uint64_t simFrame, bool rollbackRunning) const noexcept
		{
			std::lock_guard lk(m_mtx);
			for (const auto& s : m_scripts)
			{
				const uint64_t f = ResolveStepFrame(s.clock, bootFrame, simFrame, rollbackRunning);
				if (f <= s.endFrame)
					return true;
			}
			return false;
		}

		std::array<VirtualDeviceSlot, kMaxVirtualPorts> SnapshotSlots() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_slots;
		}

		bool HasVirtualGcDevice() const noexcept
		{
			if (!IsActive())
				return false;
			std::lock_guard lk(m_mtx);
			for (const auto& s : m_slots)
			{
				if (s.active && (s.gcMode || IsVirtualGcDeviceKind(s.deviceKind)))
					return true;
			}
			for (const auto& st : m_scripts)
			{
				if (st.gcMode || IsVirtualGcDeviceKind(st.deviceKind))
					return true;
			}
			return false;
		}

		bool HasRawWup028Slot(int port) const noexcept
		{
			if (!IsActive() || port < 0 || port >= kMaxVirtualPorts)
				return false;
			std::lock_guard lk(m_mtx);
			const auto& s = m_slots[static_cast<size_t>(port)];
			return s.active && s.deviceKind == VirtualDeviceKind::Wup028Raw;
		}

		bool TryGetRawWup028Origin(int port, GameCube::PadStatus& outOrigin) const noexcept
		{
			if (!IsActive() || port < 0 || port >= kMaxVirtualPorts)
				return false;
			std::lock_guard lk(m_mtx);
			const auto& s = m_slots[static_cast<size_t>(port)];
			if (!s.active || s.deviceKind != VirtualDeviceKind::Wup028Raw)
				return false;
			outOrigin = s.origin;
			return true;
		}

		bool TryGetInjectedPad(int32_t port, uint64_t bootFrame, uint64_t simFrame,
		                       bool rollbackRunning, Rollback::PadInput& out) noexcept
		{
			if (!IsActive() || port < 0 || port >= kMaxVirtualPorts)
				return false;
			std::lock_guard lk(m_mtx);
			for (const auto& st : m_scripts)
			{
				if (st.port != port)
					continue;
				if (!st.connected)
					continue;
				if (st.gcMode ||
				    IsVirtualGcDeviceKind(st.deviceKind) ||
				    IsVirtualMappedDeviceKind(st.deviceKind) ||
				    st.deviceKind == VirtualDeviceKind::KpadDirect)
				{
					continue;
				}
				const uint64_t f = ResolveStepFrame(st.clock, bootFrame, simFrame, rollbackRunning);
				if (f >= st.startFrame && f <= st.endFrame)
				{
					out = st.pad;
					return true;
				}
			}
			auto& slot = m_slots[static_cast<size_t>(port)];
			// Defer Wup028Raw and Mapped* devices to GameCubeAdapter::SampleLocalHostPad so they
			// execute the real NormalizeLocalPhysicalPad / MappedShoulderRouting pipeline; defer
			// HpadDirect to TryGetInjectedGCPad and KpadDirect to TrySampleVirtualKpad so GC/KPAD
			// slots never bleed into VPADRead. Disconnected VPAD slots defer to TrySampleVirtualVpad
			// so VPADRead returns VPAD_READ_ERR_NO_CONTROLLER.
			if (slot.active &&
			    slot.connected &&
			    !slot.gcMode &&
			    !IsVirtualGcDeviceKind(slot.deviceKind) &&
			    !IsVirtualMappedDeviceKind(slot.deviceKind) &&
			    slot.deviceKind != VirtualDeviceKind::KpadDirect)
			{
				out = slot.pad;
				return true;
			}
			return false;
		}

		bool TryGetInjectedGCPad(int32_t port, uint64_t bootFrame, uint64_t simFrame,
		                         bool rollbackRunning, GameCube::PadStatus& out) noexcept
		{
			if (!IsActive() || port < 0 || port >= kMaxVirtualPorts)
				return false;
			std::lock_guard lk(m_mtx);
			for (const auto& st : m_scripts)
			{
				if (st.port != port)
					continue;
				if (IsVirtualMappedDeviceKind(st.deviceKind))
					continue;
				if (st.deviceKind == VirtualDeviceKind::Wup028Raw && port < 4)
					continue;
				if (!st.gcMode && !IsVirtualGcDeviceKind(st.deviceKind))
					continue;
				const uint64_t f = ResolveStepFrame(st.clock, bootFrame, simFrame, rollbackRunning);
				if (f >= st.startFrame && f <= st.endFrame)
				{
					out = st.gc;
					return true;
				}
			}
			auto& slot = m_slots[static_cast<size_t>(port)];
			if (slot.active &&
			    !IsVirtualMappedDeviceKind(slot.deviceKind) &&
			    !(slot.deviceKind == VirtualDeviceKind::Wup028Raw && port < 4) &&
			    (slot.gcMode || IsVirtualGcDeviceKind(slot.deviceKind)))
			{
				if (slot.connected && slot.bootZeroFramesRemaining > 0u)
				{
					--slot.bootZeroFramesRemaining;
					out = GameCube::PadStatus{};
					out.bootZeroInvalid = true;
					return true;
				}
				out = slot.gc;
				return true;
			}
			return false;
		}

		// Samples a virtual slot for GameCubeAdapter::SampleLocalHostPad / SampleEffectivePorts.
		// Supports wup028_raw (with origin + bootZeroInvalid), hpad_direct, AND mapped_* kinds.
		bool TrySampleVirtualGcPort(int32_t port, uint64_t bootFrame, uint64_t simFrame,
		                            bool rollbackRunning,
		                            VirtualDeviceKind& outKind,
		                            bool& outConnected,
		                            Rollback::PadInput& outPad,
		                            GameCube::PadStatus& outGc,
		                            GameCube::PadStatus& outOrigin) noexcept
		{
			if (!IsActive() || port < 0 || port >= kMaxVirtualPorts)
				return false;
			std::lock_guard lk(m_mtx);
			for (const auto& st : m_scripts)
			{
				if (st.port != port)
					continue;
				const VirtualDeviceKind kind = (st.deviceKind != VirtualDeviceKind::None)
					? st.deviceKind
					: (st.gcMode ? VirtualDeviceKind::HpadDirect : VirtualDeviceKind::None);
				if (!IsVirtualGcDeviceKind(kind) && !IsVirtualMappedDeviceKind(kind))
					continue;
				const uint64_t f = ResolveStepFrame(st.clock, bootFrame, simFrame, rollbackRunning);
				if (f >= st.startFrame && f <= st.endFrame)
				{
					outKind = kind;
					outConnected = st.connected;
					outPad = st.pad;
					outGc = st.gc;
					outOrigin = m_slots[static_cast<size_t>(port)].origin;
					return true;
				}
			}
			auto& slot = m_slots[static_cast<size_t>(port)];
			if (!slot.active)
				return false;
			if (!IsVirtualGcDeviceKind(slot.deviceKind) && !IsVirtualMappedDeviceKind(slot.deviceKind))
				return false;
			outKind = slot.deviceKind;
			outConnected = slot.connected;
			outOrigin = slot.origin;
			if (slot.connected && slot.bootZeroFramesRemaining > 0u)
			{
				--slot.bootZeroFramesRemaining;
				outPad = {};
				outGc = GameCube::PadStatus{};
				outGc.bootZeroInvalid = true;
				return true;
			}
			outPad = slot.pad;
			outGc = slot.gc;
			return true;
		}

		// Samples a virtual VPAD channel (0..1) if a slot explicitly targets VPAD.
		bool TrySampleVirtualVpad(int32_t channel, uint64_t bootFrame, uint64_t simFrame,
		                          bool rollbackRunning,
		                          Rollback::PadInput& outPad,
		                          bool& outConnected) noexcept
		{
			if (!IsActive() || channel < 0 || channel >= kMaxVirtualVpadChannels)
				return false;
			std::lock_guard lk(m_mtx);
			for (const auto& st : m_scripts)
			{
				const VirtualDeviceKind kind = (st.deviceKind != VirtualDeviceKind::None)
					? st.deviceKind
					: (st.gcMode ? VirtualDeviceKind::HpadDirect : VirtualDeviceKind::VpadDirect);
				if (!IsVirtualVpadDeviceKind(kind))
					continue;
				const int targetCh = (st.vpadChannel >= 0) ? st.vpadChannel : st.port;
				if (targetCh != channel)
					continue;
				const uint64_t f = ResolveStepFrame(st.clock, bootFrame, simFrame, rollbackRunning);
				if (f >= st.startFrame && f <= st.endFrame)
				{
					outConnected = st.connected;
					outPad = st.connected ? st.pad : Rollback::PadInput{};
					return true;
				}
			}
			for (int p = 0; p < kMaxVirtualPorts; ++p)
			{
				const auto& slot = m_slots[static_cast<size_t>(p)];
				if (!slot.active || !IsVirtualVpadDeviceKind(slot.deviceKind))
					continue;
				const int targetCh = (slot.vpadChannel >= 0) ? slot.vpadChannel : p;
				if (targetCh != channel)
					continue;
				outConnected = slot.connected;
				outPad = slot.connected ? slot.pad : Rollback::PadInput{};
				return true;
			}
			return false;
		}

		// Resolves virtual KPAD channel (0..6) metadata for WPADProbe / TickFunction / _KPADRead.
		bool TryGetVirtualKpadInfo(int32_t channel, uint8_t& outDevType, bool& outConnected, uint32_t& outConnectSeq) const noexcept
		{
			if (!IsActive() || channel < 0 || channel >= kMaxVirtualKpadChannels)
				return false;
			std::lock_guard lk(m_mtx);
			for (int p = 0; p < kMaxVirtualPorts; ++p)
			{
				const auto& slot = m_slots[static_cast<size_t>(p)];
				if (!slot.active || !IsVirtualKpadDeviceKind(slot.deviceKind))
					continue;
				const int targetCh = (slot.kpadChannel >= 0) ? slot.kpadChannel : p;
				if (targetCh != channel)
					continue;
				outDevType = slot.wpadDevType;
				outConnected = slot.connected;
				outConnectSeq = slot.connectSeq;
				return true;
			}
			return false;
		}

		// Samples a virtual KPAD channel (0..6) across all WPAD devTypes (URCC/Classic/Core/Freestyle).
		bool TrySampleVirtualKpad(int32_t channel, uint64_t bootFrame, uint64_t simFrame,
		                          bool rollbackRunning,
		                          uint8_t& outDevType,
		                          Rollback::PadInput& outPad,
		                          bool& outConnected) noexcept
		{
			if (!IsActive() || channel < 0 || channel >= kMaxVirtualKpadChannels)
				return false;
			std::lock_guard lk(m_mtx);
			for (const auto& st : m_scripts)
			{
				if (!IsVirtualKpadDeviceKind(st.deviceKind))
					continue;
				const int targetCh = (st.kpadChannel >= 0) ? st.kpadChannel : st.port;
				if (targetCh != channel)
					continue;
				const uint64_t f = ResolveStepFrame(st.clock, bootFrame, simFrame, rollbackRunning);
				if (f >= st.startFrame && f <= st.endFrame)
				{
					outDevType = st.wpadDevType;
					outConnected = st.connected;
					outPad = st.connected ? st.pad : Rollback::PadInput{};
					return true;
				}
			}
			for (int p = 0; p < kMaxVirtualPorts; ++p)
			{
				const auto& slot = m_slots[static_cast<size_t>(p)];
				if (!slot.active || !IsVirtualKpadDeviceKind(slot.deviceKind))
					continue;
				const int targetCh = (slot.kpadChannel >= 0) ? slot.kpadChannel : p;
				if (targetCh != channel)
					continue;
				outDevType = slot.wpadDevType;
				outConnected = slot.connected;
				outPad = slot.connected ? slot.pad : Rollback::PadInput{};
				return true;
			}
			return false;
		}

	private:
		static uint64_t ResolveStepFrame(VirtualScriptClock clock, uint64_t bootFrame,
		                                 uint64_t simFrame, bool rollbackRunning) noexcept
		{
			if (clock == VirtualScriptClock::SimFrame)
				return simFrame;
			if (clock == VirtualScriptClock::BootFrame)
				return bootFrame;
			return rollbackRunning ? simFrame : bootFrame;
		}

		void RecomputeActiveLocked() noexcept
		{
			bool any = !m_scripts.empty();
			if (!any)
			{
				for (const auto& s : m_slots)
				{
					if (s.active)
					{
						any = true;
						break;
					}
				}
			}
			m_active.store(any, std::memory_order_release);
		}

		std::atomic<bool> m_active{ false };
		mutable std::mutex m_mtx;
		std::array<VirtualDeviceSlot, kMaxVirtualPorts> m_slots{};
		std::vector<VirtualScriptStep> m_scripts;
	};

	inline VirtualControllerHub& GetVirtualControllerHub() noexcept
	{
		static VirtualControllerHub s_hub;
		return s_hub;
	}

	inline bool IsVirtualControllerActive() noexcept
	{
		return GetVirtualControllerHub().IsActive();
	}

	// Start the BrawlOnline v1 JSON-over-TCP harness server if --harness-port / PPR_HARNESS_PORT is set.
	void Start();
	void Shutdown();
	bool IsRunning();

	// Called from Rollback::SampleLocalNetInput / TryGetRollbackInput / TryGetRollbackGCInput to apply
	// deterministic harness pad_set / pad_script / vctrl overrides for ports 0..7.
	bool TryGetInjectedPad(int32_t port, uint64_t frameIndex, Rollback::PadInput& out);
	bool TryGetInjectedGCPad(int32_t port, uint64_t frameIndex, GameCube::PadStatus& out);

	// Called from the presenter when a screenshot was requested via the harness `screenshot` command.
	void NotifyFramePresented();
}
