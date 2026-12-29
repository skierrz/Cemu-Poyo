#pragma once

// G2.1-safe per-port GameCube X+Y+Start (3.0s) neutral stick/trigger recalibrator.
//
// Operates strictly in the nsyshid/GameCubeAdapter online/adapter layer with ZERO edits to
// G2.1-protected GameCubeControllerProvider.cpp:
//   - Tracks raw unsigned WUP-028 button/stick/trigger bytes per port (0..7 across 2 adapters).
//   - Requires continuous hold of BTN_X | BTN_Y | BTN_START (0x010C) for >= 3.0 seconds
//     (180 frames at 60 Hz) regardless of USB polling cadence (60 / 125 / 500 / 1000 Hz).
//   - Captures the port's physical rest position as its calibrated origin BEFORE
//     NormalizeLocalPhysicalPad quantizes the 8-byte GC pad report sent to both local sim
//     and remote peer -> zero desync risk.
//   - Automatically yields if GameCubeControllerProvider's own origin changes (e.g. physical
//     reconnect or upstream PR #41 X+Y+Start landing) -> 100% additive-safe, zero double-offset.

#include "input/api/GameCube/GCPadStatus.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace nsyshid
{
	inline constexpr uint16_t kGcRecalibrateComboMask =
		static_cast<uint16_t>(GameCube::BTN_X | GameCube::BTN_Y | GameCube::BTN_START); // 0x010C
	inline constexpr int64_t kGcRecalibrateHoldDurationNs = 3'000'000'000LL; // 3.0s (180 frames @ 60 Hz)
	inline constexpr int64_t kGcRecalibrateGapResetNs = 150'000'000LL;       // 150 ms stall/gap resets hold timer

	inline bool OriginsMatch(const GameCube::PadStatus& a, const GameCube::PadStatus& b) noexcept
	{
		return a.type == b.type &&
		       a.stickX == b.stickX &&
		       a.stickY == b.stickY &&
		       a.cStickX == b.cStickX &&
		       a.cStickY == b.cStickY &&
		       a.triggerL == b.triggerL &&
		       a.triggerR == b.triggerR;
	}

	template<size_t NumPorts>
	class GcNeutralRecalibrator
	{
	public:
		struct PortState
		{
			bool holding = false;
			bool triggeredForCurrentHold = false;
			bool hasCalibratedOrigin = false;
			int64_t holdStartNs = 0;
			int64_t lastComboNs = 0;
			int64_t lastSeenNs = 0;
			GameCube::PadStatus providerOriginSnapshot{};
			GameCube::PadStatus calibratedOrigin{};
		};

		void ResetAll() noexcept
		{
			for (auto& st : m_ports)
				st = PortState{};
		}

		void ClearPort(size_t port) noexcept
		{
			if (port >= NumPorts)
				return;
			m_ports[port] = PortState{};
		}

		bool HasCalibratedOrigin(size_t port) const noexcept
		{
			return port < NumPorts && m_ports[port].hasCalibratedOrigin;
		}

		GameCube::PadStatus GetCalibratedOrigin(size_t port) const noexcept
		{
			if (port >= NumPorts || !m_ports[port].hasCalibratedOrigin)
				return GameCube::PadStatus::Neutral();
			return m_ports[port].calibratedOrigin;
		}

		int64_t HoldElapsedNs(size_t port, int64_t nowNs) const noexcept
		{
			if (port >= NumPorts || !m_ports[port].holding)
				return 0;
			const int64_t dt = nowNs - m_ports[port].holdStartNs;
			return dt > 0 ? dt : 0;
		}

		// Observe a raw pre-recentered WUP-028 report for `port` at monotonic timestamp `nowNs`
		// and output the effective origin to pass into RecenterRawGcPad / NormalizeLocalPhysicalPad.
		// Sets `outRecalibrated = true` on the single sample where the 3.0s X+Y+Start hold completes.
		void ObserveAndResolveOrigin(size_t port,
		                             const GameCube::PadStatus& raw,
		                             const GameCube::PadStatus& providerOrigin,
		                             int64_t nowNs,
		                             GameCube::PadStatus& outEffectiveOrigin,
		                             bool& outRecalibrated) noexcept
		{
			outRecalibrated = false;
			if (port >= NumPorts)
			{
				outEffectiveOrigin = providerOrigin;
				return;
			}

			auto& st = m_ports[port];
			if (!raw.IsConnected() || raw.bootZeroInvalid)
			{
				st = PortState{};
				outEffectiveOrigin = providerOrigin;
				return;
			}

			// Clamp cross-thread clock skew monotonically per port (USB thread vs game thread).
			if (st.lastSeenNs > 0 && nowNs < st.lastSeenNs)
				nowNs = st.lastSeenNs;

			// Auto-yield cleanly if GameCubeControllerProvider updated its own origin
			// (physical reconnect or upstream PR #41 X+Y+Start recalibration).
			if (st.hasCalibratedOrigin && !OriginsMatch(st.providerOriginSnapshot, providerOrigin))
			{
				st.hasCalibratedOrigin = false;
				st.providerOriginSnapshot = GameCube::PadStatus{};
				st.calibratedOrigin = GameCube::PadStatus{};
			}

			const bool comboHeld = (raw.buttons & kGcRecalibrateComboMask) == kGcRecalibrateComboMask;
			if (!comboHeld)
			{
				st.holding = false;
				st.triggeredForCurrentHold = false;
			}
			else
			{
				if (st.holding && (nowNs - st.lastComboNs > kGcRecalibrateGapResetNs))
				{
					st.holding = false;
					st.triggeredForCurrentHold = false;
				}
				if (!st.holding)
				{
					st.holding = true;
					st.holdStartNs = nowNs;
					st.triggeredForCurrentHold = false;
				}
				st.lastComboNs = nowNs;
				if (!st.triggeredForCurrentHold && (nowNs - st.holdStartNs >= kGcRecalibrateHoldDurationNs))
				{
					GameCube::PadStatus newOrig{};
					newOrig.type = raw.type;
					newOrig.rumblePower = raw.rumblePower;
					newOrig.isOrigin = true;
					newOrig.buttons = 0u;
					newOrig.stickX = raw.stickX;
					newOrig.stickY = raw.stickY;
					newOrig.cStickX = raw.cStickX;
					newOrig.cStickY = raw.cStickY;
					newOrig.triggerL = raw.triggerL;
					newOrig.triggerR = raw.triggerR;

					st.providerOriginSnapshot = providerOrigin;
					st.calibratedOrigin = newOrig;
					st.hasCalibratedOrigin = true;
					st.triggeredForCurrentHold = true;
					outRecalibrated = true;
				}
			}

			st.lastSeenNs = nowNs;
			outEffectiveOrigin = st.hasCalibratedOrigin ? st.calibratedOrigin : providerOrigin;
		}

	private:
		std::array<PortState, NumPorts> m_ports{};
	};
} // namespace nsyshid
