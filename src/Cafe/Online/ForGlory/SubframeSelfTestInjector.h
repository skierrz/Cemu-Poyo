#pragma once

// Opt-in 1000 Hz Virtual GameCube (nn_hpad / OnHardwareGCReport + TimedHistory) and
// 1000 Hz Mapped (KPAD/VPAD via InputPollPacer + MappedHistory) subframe input self-test
// injector and per-frame confirmed input auditor.
//
// Strictly inert (SubframeSelfTestMode::Off, zero threads, zero overhead) unless
// FORGLORY_SELFTEST_SUBFRAME_SCRIPT is explicitly set in the process environment.
//
// Standalone-safe: depends only on GCPadStatus.h and HighResPacingTimer.h so both
// CemuCafe and headless CTests compile and verify the exact same implementation.

#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
#include "input/api/GameCube/GCPadStatus.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace Rollback
{
	enum class SubframeSelfTestMode : uint8_t
	{
		Off = 0,
		Gc1000Hz = 1,
		Mapped1000Hz = 2,
	};

	struct SubframeSelfTestConfig
	{
		SubframeSelfTestMode mode = SubframeSelfTestMode::Off;
		uint32_t seed = 1u;
		uint32_t periodUs = 1000u;

		bool Enabled() const noexcept { return mode != SubframeSelfTestMode::Off; }
	};

	inline const char* SubframeSelfTestModeName(SubframeSelfTestMode mode) noexcept
	{
		switch (mode)
		{
		case SubframeSelfTestMode::Gc1000Hz:
			return "gc_1000hz";
		case SubframeSelfTestMode::Mapped1000Hz:
			return "mapped_1000hz";
		case SubframeSelfTestMode::Off:
		default:
			return "off";
		}
	}

	// Parses FORGLORY_SELFTEST_SUBFRAME_SCRIPT:
	//   - Empty / "0" / "off" -> Off (strictly inert)
	//   - "gc" / "gc_subframe" -> Gc1000Hz
	//   - "mapped" / "mapped_subframe" / "kpad" / "vpad" -> Mapped1000Hz
	//   - "1" / "auto" / "default" -> resolves from selfTestPadMode (1=GcPort -> Gc1000Hz, 2=MappedKpad -> Mapped1000Hz)
	//   - Optional comma/semicolon modifiers: seed=<1..9999>, period_us=<500..2000>
	inline SubframeSelfTestConfig ParseSubframeSelfTestEnv(const char* envVal, uint8_t selfTestPadMode) noexcept
	{
		SubframeSelfTestConfig cfg{};
		if (!envVal || !envVal[0])
			return cfg;

		auto toLowerAscii = [](char c) noexcept -> char {
			return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
		};

		std::string raw;
		for (const char* p = envVal; *p; ++p)
		{
			if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
				raw.push_back(toLowerAscii(*p));
		}
		if (raw.empty() || raw == "0" || raw == "off" || raw == "false")
			return cfg;

		size_t pos = 0u;
		bool firstTok = true;
		while (pos < raw.size())
		{
			size_t sep = raw.find_first_of(",;", pos);
			if (sep == std::string::npos)
				sep = raw.size();
			const std::string tok = raw.substr(pos, sep - pos);
			pos = (sep < raw.size()) ? (sep + 1u) : sep;
			if (tok.empty())
				continue;

			if (firstTok)
			{
				firstTok = false;
				if (tok == "gc" || tok == "gc_subframe" || tok == "gc_1000hz" || tok == "hpad")
				{
					cfg.mode = SubframeSelfTestMode::Gc1000Hz;
				}
				else if (tok == "mapped" || tok == "mapped_subframe" || tok == "mapped_1000hz" ||
				         tok == "kpad" || tok == "vpad")
				{
					cfg.mode = SubframeSelfTestMode::Mapped1000Hz;
				}
				else if (tok == "1" || tok == "auto" || tok == "default" || tok == "true")
				{
					if (selfTestPadMode == 1u)
						cfg.mode = SubframeSelfTestMode::Gc1000Hz;
					else if (selfTestPadMode == 2u)
						cfg.mode = SubframeSelfTestMode::Mapped1000Hz;
					else
						return SubframeSelfTestConfig{};
				}
				else
				{
					return SubframeSelfTestConfig{};
				}
				continue;
			}

			if (tok.rfind("seed=", 0u) == 0u)
			{
				const long v = std::strtol(tok.c_str() + 5u, nullptr, 10);
				if (v >= 1L && v <= 9999L)
					cfg.seed = static_cast<uint32_t>(v);
			}
			else if (tok.rfind("period_us=", 0u) == 0u)
			{
				const long v = std::strtol(tok.c_str() + 10u, nullptr, 10);
				if (v >= 500L && v <= 2000L)
					cfg.periodUs = static_cast<uint32_t>(v);
			}
		}

		return cfg;
	}

	inline SubframeSelfTestConfig GetCachedSubframeSelfTestConfig(uint8_t selfTestPadMode) noexcept
	{
		static const std::string kRawEnv = []() -> std::string {
#if defined(_WIN32)
			char* buf = nullptr;
			size_t len = 0u;
			std::string out;
			if (_dupenv_s(&buf, &len, "FORGLORY_SELFTEST_SUBFRAME_SCRIPT") == 0 && buf)
			{
				out.assign(buf);
				std::free(buf);
			}
			return out;
#else
			const char* v = std::getenv("FORGLORY_SELFTEST_SUBFRAME_SCRIPT");
			return v ? std::string(v) : std::string();
#endif
		}();
		return ParseSubframeSelfTestEnv(kRawEnv.c_str(), selfTestPadMode);
	}

	// Retail Smash 4 nn_hpad constants mirrored from hpad_policy.h / nn_hpad.cpp (verified via static_assert in CTests).
	inline constexpr uint64_t kSubframeNtscPeriodUs = 16683ull;
	inline constexpr uint8_t kSubframeTriggerDeadzone = 30u;
	inline constexpr uint8_t kSubframeTriggerMax = 150u;
	inline constexpr uint8_t kSubframeTriggerShieldLine = 48u;
	inline constexpr uint8_t kSubframeHalfTriggerUpper = 140u;
	inline constexpr uint8_t kSubframeFullTriggerLower = 145u;

	inline constexpr uint8_t ClampSubframeTrigger(uint8_t raw) noexcept
	{
		if (raw <= kSubframeTriggerDeadzone)
			return 0u;
		const uint32_t d = static_cast<uint32_t>(raw - kSubframeTriggerDeadzone);
		return static_cast<uint8_t>(std::min<uint32_t>(d, kSubframeTriggerMax));
	}

	// Audits a local input sample ONLY after StepSession() commits a new live frame
	// (never on stalled/uncommitted steps or resim-only bursts where localIn was not consumed).
	inline constexpr bool ShouldAuditCommittedSubframeStep(
		bool stepped, bool hasOps, bool lastOpRollingBack) noexcept
	{
		return stepped && hasOps && !lastOpRollingBack;
	}

	// Retail stick zone classification matching Smash4HpadClassifier (neutral / tilt / dash-smash).
	inline constexpr int8_t ClassifySubframeStickZone(uint8_t rawAxis) noexcept
	{
		const int centered = static_cast<int>(rawAxis) - 128;
		int clamped = 0;
		if (centered >= 15)
			clamped = std::min(centered - 15, 56);
		else if (centered <= -15)
			clamped = std::max(centered + 15, -56);
		if (clamped >= 42) return 3;
		if (clamped >= 13) return 2;
		if (clamped >= 11) return 1;
		if (clamped <= -42) return -3;
		if (clamped <= -13) return -2;
		if (clamped <= -11) return -1;
		return 0;
	}

	// Virtual mapped (KPAD/VPAD) state updated at 1000 Hz by InputManager::update_thread()'s InputPollPacer.
	struct VirtualMappedSubframeState
	{
		uint32_t vpadButtons = 0u; // Canonical VPAD bitmask (A=0x8000, B=0x4000, X=0x2000, Y=0x1000, L=0x0020, R=0x0010, ZR=0x0040)
		float lx = 0.0f;
		float ly = 0.0f;
		float rx = 0.0f;
		float ry = 0.0f;
	};

	struct SubframeAuditSnapshot
	{
		SubframeSelfTestMode mode = SubframeSelfTestMode::Off;
		uint64_t reportsInjected = 0ull;
		uint64_t timedHistoryHits = 0ull;
		uint64_t mappedHistoryHits = 0ull;
		uint64_t tapsInjected = 0ull;
		uint64_t tapsCaptured = 0ull;
		uint64_t tapsDropped = 0ull;
		uint64_t tapsDuringStall = 0ull;
		uint64_t stickCrossings = 0ull;
		uint64_t halfTriggers = 0ull;
		uint64_t analogOnlyHalfTriggers = 0ull;
		uint64_t fullTriggers = 0ull;
		uint64_t hpadHalfTriggers = 0ull;
		uint64_t hpadFullTriggers = 0ull;
		uint64_t confirmedFramesAudited = 0ull;
	};

	inline std::string FormatSubframeAuditLine(int localSlot, const SubframeAuditSnapshot& s)
	{
		char buf[512]{};
		std::snprintf(buf, sizeof(buf),
			"[SubframeAudit] P%d mode=%s reportsInjected=%llu timedHistoryHits=%llu mappedHistoryHits=%llu "
			"tapsInjected=%llu tapsCaptured=%llu tapsDropped=%llu tapsDuringStall=%llu stickCrossings=%llu "
			"halfTriggers=%llu analogOnlyHalfTriggers=%llu fullTriggers=%llu hpadHalfTriggers=%llu "
			"hpadFullTriggers=%llu confirmedFramesAudited=%llu",
			localSlot,
			SubframeSelfTestModeName(s.mode),
			static_cast<unsigned long long>(s.reportsInjected),
			static_cast<unsigned long long>(s.timedHistoryHits),
			static_cast<unsigned long long>(s.mappedHistoryHits),
			static_cast<unsigned long long>(s.tapsInjected),
			static_cast<unsigned long long>(s.tapsCaptured),
			static_cast<unsigned long long>(s.tapsDropped),
			static_cast<unsigned long long>(s.tapsDuringStall),
			static_cast<unsigned long long>(s.stickCrossings),
			static_cast<unsigned long long>(s.halfTriggers),
			static_cast<unsigned long long>(s.analogOnlyHalfTriggers),
			static_cast<unsigned long long>(s.fullTriggers),
			static_cast<unsigned long long>(s.hpadHalfTriggers),
			static_cast<unsigned long long>(s.hpadFullTriggers),
			static_cast<unsigned long long>(s.confirmedFramesAudited));
		return std::string(buf);
	}

	// Deterministic 1000 Hz mid-frame waveform generator + exact 1-frame tap integrity auditor.
	//
	// Pattern cycle (24 frames, seed-offset per peer so P1 & P2 generate asymmetric inputs):
	//   - 1-frame short taps at mid-frame +4 ms / +8 ms / +12 ms (duration = 16.683 ms so each tap
	//     fires an early input mid-frame AND straddles the next frame's scheduled due boundary):
	//       slot 1 (+4 ms): A, slot 5 (+8 ms): B, slot 9 (+12 ms): X(Jump),
	//       slot 13 (+4 ms): Z, slot 17 (+8 ms): L(full click), slot 21 (+12 ms): R(full click)
	//   - Analog stick zone crossings (neutral -> tilt -> dash/smash -> neutral) at +4/+8/+12 ms:
	//       slots 2..4 (right), slots 10..12 (left), slots 14..16 (up), slots 6..7 (C-stick right/left)
	//   - GC analog trigger half-press & full-press transitions (nn_hpad GC-only paths, never LRAS):
	//       slot 18 (+4 ms): half-press L (raw 110 -> clamped 80, BTN_L=0)
	//       slot 19 (+8 ms): full-press L (raw 220 -> clamped 150, BTN_L=1)
	//       slot 20 (+12 ms): half-press R (raw 115 -> clamped 85, BTN_R=0)
	//       slot 22 (+4 ms): full-press R (raw 225 -> clamped 150, BTN_R=1)
	class SubframeSelfTestCore
	{
	public:
		using Clock = GameCube::Clock;
		static constexpr size_t kMaxPendingTaps = 64u;
		// Edge safety margin (2.0 ms) inside the 16.683 ms tap window so 1 ms cross-thread poll
		// granularity on Mapped1000Hz cannot false-flag a boundary race while still catching 100%
		// of genuinely dropped 1-frame short taps (each tap has >= 4.0 ms margin on both sides).
		static constexpr int64_t kTapEdgeMarginNs = 2'000'000LL;

		void Reset(SubframeSelfTestConfig cfg) noexcept
		{
			std::lock_guard lk(m_mtx);
			m_cfg = cfg;
			m_audit = SubframeAuditSnapshot{};
			m_audit.mode = cfg.mode;
			m_lastAnchorDueNs = 0LL;
			m_frameSeq = 0ull;
			m_lastTapStartedFrame = UINT64_MAX;
			m_activeTap = ActiveTap{};
			m_pendingTaps.fill(PendingTapRecord{});
			m_pendingTapHead = 0u;
			m_pendingTapCount = 0u;
			m_prevStickZoneX = 0;
			m_prevStickZoneY = 0;
			m_hasPrevStick = false;
			m_latestGc = GameCube::PadStatus::Neutral();
			m_hasLatestGc = false;
			m_gcHistory.Clear();
			m_latestMapped = VirtualMappedSubframeState{};
			m_hasLatestMapped = false;
		}

		SubframeSelfTestConfig Config() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_cfg;
		}

		struct StepOutput
		{
			bool active = false;
			GameCube::PadStatus gcPad = GameCube::PadStatus::Neutral();
			VirtualMappedSubframeState mapped{};
		};

		// Advances the 1000 Hz waveform at timestamp `nowTp`, anchored to `currentFrameDueNs`
		// (from Rollback::GetCurrentFrameDueNs()). For GC mode, pushes `gcPad` into the internal
		// TimedHistory<128> ring buffer so SampleLocalHostPadAt(due) can recover historical states.
		StepOutput Step1000Hz(Clock::time_point nowTp, int64_t currentFrameDueNs, bool sessionActive) noexcept
		{
			StepOutput out{};
			std::lock_guard lk(m_mtx);
			if (!m_cfg.Enabled() || !sessionActive)
			{
				m_hasLatestMapped = false;
				return out;
			}

			const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
				nowTp.time_since_epoch()).count();
			if (nowNs <= 0LL)
				return out;

			// Track monotonic frame progression from live Rollback frame-due anchor.
			// While Frame-0 barrier hasn't set a due anchor yet (currentFrameDueNs <= 0), emit neutral
			// reports into history without starting unanchored short-tap windows.
			if (currentFrameDueNs <= 0LL)
			{
				out.active = true;
				out.gcPad = GameCube::PadStatus::Neutral();
				out.mapped = VirtualMappedSubframeState{};
				RecordStepLocked(nowTp, out);
				return out;
			}

			if (m_lastAnchorDueNs == 0LL)
			{
				m_lastAnchorDueNs = currentFrameDueNs;
				m_frameSeq = 1ull;
			}
			else if (currentFrameDueNs > m_lastAnchorDueNs)
			{
				const int64_t deltaNs = currentFrameDueNs - m_lastAnchorDueNs;
				const uint64_t stepFrames = std::max<uint64_t>(
					1ull, static_cast<uint64_t>((deltaNs + 8'341'500LL) / 16'683'000LL));
				m_frameSeq += stepFrames;
				m_lastAnchorDueNs = currentFrameDueNs;
			}

			const int64_t rawOffsetUs = (nowNs - m_lastAnchorDueNs) / 1000LL;
			// Stall guard: if > 45 ms elapsed without a new frame due anchor, the peer is stalled
			// waiting on network recovery; release any expired tap and hold neutral until resumed.
			const bool inStallGap = (rawOffsetUs > 45000LL);
			const uint64_t offsetUs = (rawOffsetUs > 0LL)
				? static_cast<uint64_t>(std::min<int64_t>(rawOffsetUs, static_cast<int64_t>(kSubframeNtscPeriodUs)))
				: 0ull;

			// Release active 1-frame tap once 16.683 ms has elapsed from actual press timestamp.
			if (m_activeTap.active && nowNs >= m_activeTap.plannedReleaseNs)
			{
				CloseActiveTapLocked(nowNs);
			}

			const uint64_t slot = (m_frameSeq + static_cast<uint64_t>(m_cfg.seed) * 7ull) % 24ull;

			// 1. Mid-frame 1-frame short button taps (+4 ms, +8 ms, +12 ms into the 16.683 ms frame).
			if (!inStallGap && !m_activeTap.active && m_lastTapStartedFrame != m_frameSeq)
			{
				uint16_t gcTapBtn = 0u;
				uint32_t vpadTapBtn = 0u;
				uint64_t startOffsetUs = 0ull;
				switch (slot)
				{
				case 1ull:  gcTapBtn = GameCube::BTN_A; vpadTapBtn = 0x8000u; startOffsetUs = 4000ull; break;
				case 5ull:  gcTapBtn = GameCube::BTN_B; vpadTapBtn = 0x4000u; startOffsetUs = 8000ull; break;
				case 9ull:  gcTapBtn = GameCube::BTN_X; vpadTapBtn = 0x2000u; startOffsetUs = 12000ull; break;
				case 13ull: gcTapBtn = GameCube::BTN_Z; vpadTapBtn = 0x0040u; startOffsetUs = 4000ull; break;
				case 17ull: gcTapBtn = GameCube::BTN_L; vpadTapBtn = 0x0020u; startOffsetUs = 8000ull; break;
				case 21ull: gcTapBtn = GameCube::BTN_R; vpadTapBtn = 0x0010u; startOffsetUs = 12000ull; break;
				default: break;
				}
				if (gcTapBtn != 0u && offsetUs >= startOffsetUs && offsetUs <= (startOffsetUs + 3000ull))
				{
					m_lastTapStartedFrame = m_frameSeq;
					m_activeTap.active = true;
					m_activeTap.gcButtonMask = gcTapBtn;
					m_activeTap.vpadButtonMask = vpadTapBtn;
					m_activeTap.pressNs = nowNs;
					m_activeTap.plannedReleaseNs = nowNs + static_cast<int64_t>(kSubframeNtscPeriodUs) * 1000LL;
					m_activeTap.recordIdx = OpenPendingTapRecordLocked(gcTapBtn, nowNs, m_activeTap.plannedReleaseNs);
				}
			}

			GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
			VirtualMappedSubframeState mp{};

			if (m_activeTap.active)
			{
				gc.buttons |= m_activeTap.gcButtonMask;
				// Full click on L/R tap also drives matching analog trigger to full-press so
				// Smash 4's PadGc recognizes shield identically to a real GCC click.
				if (m_activeTap.gcButtonMask & GameCube::BTN_L)
					gc.triggerL = 220u;
				if (m_activeTap.gcButtonMask & GameCube::BTN_R)
					gc.triggerR = 220u;
				mp.vpadButtons |= m_activeTap.vpadButtonMask;
			}

			// 2. Mid-frame analog stick zone crossings (Rules::Cross: neutral -> tilt -> dash/smash -> neutral)
			//    + C-stick crossings at +4 ms, +8 ms, +12 ms into the frame.
			if (!inStallGap)
			{
				switch (slot)
				{
				case 2ull:
					if (offsetUs >= 4000ull)
					{
						gc.stickX = 165u; // tilt right (+22)
						mp.lx = 0.42f;
					}
					break;
				case 3ull:
					if (offsetUs < 8000ull)
					{
						gc.stickX = 165u;
						mp.lx = 0.42f;
					}
					else
					{
						gc.stickX = 220u; // dash/smash right (+56)
						mp.lx = 0.96f;
					}
					break;
				case 4ull:
					if (offsetUs < 12000ull)
					{
						gc.stickX = 220u;
						mp.lx = 0.96f;
					}
					else
					{
						gc.stickX = 128u; // return to neutral mid-frame
						mp.lx = 0.0f;
					}
					break;
				case 6ull:
					if (offsetUs >= 8000ull)
					{
						gc.cStickX = 215u; // C-stick smash right
						mp.rx = 0.92f;
					}
					break;
				case 7ull:
					if (offsetUs < 8000ull)
					{
						gc.cStickX = 215u;
						mp.rx = 0.92f;
					}
					else
					{
						gc.cStickX = 41u; // C-stick smash left
						mp.rx = -0.92f;
					}
					break;
				case 10ull:
					if (offsetUs >= 4000ull)
					{
						gc.stickX = 91u; // tilt left (-22)
						mp.lx = -0.42f;
					}
					break;
				case 11ull:
					if (offsetUs < 8000ull)
					{
						gc.stickX = 91u;
						mp.lx = -0.42f;
					}
					else
					{
						gc.stickX = 36u; // dash/smash left (-56)
						mp.lx = -0.96f;
					}
					break;
				case 12ull:
					if (offsetUs < 12000ull)
					{
						gc.stickX = 36u;
						mp.lx = -0.96f;
					}
					else
					{
						gc.stickX = 128u;
						mp.lx = 0.0f;
					}
					break;
				case 14ull:
					if (offsetUs >= 4000ull)
					{
						gc.stickY = 165u; // up tilt (+22)
						mp.ly = 0.42f;
					}
					break;
				case 15ull:
					if (offsetUs < 8000ull)
					{
						gc.stickY = 165u;
						mp.ly = 0.42f;
					}
					else
					{
						gc.stickY = 220u; // up smash / tap jump (+56)
						mp.ly = 0.96f;
					}
					break;
				case 16ull:
					if (offsetUs < 12000ull)
					{
						gc.stickY = 220u;
						mp.ly = 0.96f;
					}
					break;
				default:
					break;
				}

				// 3. Half-press & full-press GC analog trigger transitions (nn_hpad GC-only paths).
				//    Slots 18..20 and 22..23 never coincide with BTN_A or BTN_START -> zero LRAS risk.
				if (m_cfg.mode == SubframeSelfTestMode::Gc1000Hz && !m_activeTap.active)
				{
					switch (slot)
					{
					case 18ull:
						if (offsetUs >= 4000ull)
						{
							// Half-press L: raw 110 -> ClampTrigger(110) = 80 (>= 48, < 140), BTN_L = 0
							gc.triggerL = 110u;
						}
						break;
					case 19ull:
						if (offsetUs < 8000ull)
						{
							gc.triggerL = 110u; // stay in half-press across due(19)
						}
						else
						{
							// Mid-frame transition to full-press L (raw 220 -> clamped 150 + digital BTN_L)
							gc.triggerL = 220u;
							gc.buttons |= GameCube::BTN_L;
						}
						break;
					case 20ull:
						if (offsetUs < 12000ull)
						{
							gc.triggerL = 220u;
							gc.buttons |= GameCube::BTN_L;
						}
						else
						{
							// Release L, transition mid-frame to half-press R (raw 115 -> clamped 85, BTN_R = 0)
							gc.triggerR = 115u;
						}
						break;
					case 22ull:
						if (offsetUs >= 4000ull)
						{
							gc.triggerR = 115u;
						}
						break;
					case 23ull:
						if (offsetUs < 8000ull)
						{
							gc.triggerR = 115u;
						}
						else
						{
							gc.triggerR = 225u;
							gc.buttons |= GameCube::BTN_R;
						}
						break;
					default:
						break;
					}
				}
			}

			out.active = true;
			out.gcPad = gc;
			out.mapped = mp;
			RecordStepLocked(nowTp, out);
			return out;
		}

		// Reads historical GC pad at `due` from TimedHistory<128> (exact WUP-028 parity).
		bool TrySampleGcAt(Clock::time_point due, GameCube::PadStatus& outPad) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_hasLatestGc)
				return false;
			if (const GameCube::PadStatus* hist = m_gcHistory.At(due))
			{
				outPad = *hist;
				++m_audit.timedHistoryHits;
				return true;
			}
			return false;
		}

		// Reads latest pushed virtual GC hardware report.
		bool TrySampleGcLatest(GameCube::PadStatus& outPad) const noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_hasLatestGc)
				return false;
			outPad = m_latestGc;
			return true;
		}

		// Reads latest 1000 Hz virtual mapped pad state (pushed by InputManager::update_thread()).
		bool TryReadLatestMapped(VirtualMappedSubframeState& outMapped) const noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_hasLatestMapped)
				return false;
			outMapped = m_latestMapped;
			return true;
		}

		void NoteMappedHistoryHit() noexcept
		{
			std::lock_guard lk(m_mtx);
			++m_audit.mappedHistoryHits;
		}

		// Called on every committed local input submitted to Rollback StepSession().
		// Audits 1-frame short taps against scheduled due timestamp, stick zone crossings,
		// and GC analog trigger half-press / full-press states.
		void ObserveCommittedLocalInput(int64_t dueNs, const GameCube::PadStatus& committedGc) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_cfg.Enabled())
				return;
			++m_audit.confirmedFramesAudited;

			const uint16_t btns = committedGc.buttons;
			const uint8_t tl = ClampSubframeTrigger(committedGc.triggerL);
			const uint8_t tr = ClampSubframeTrigger(committedGc.triggerR);

			const bool halfL = (tl >= kSubframeTriggerShieldLine && tl < kSubframeHalfTriggerUpper);
			const bool halfR = (tr >= kSubframeTriggerShieldLine && tr < kSubframeHalfTriggerUpper);
			if (halfL || halfR)
			{
				++m_audit.halfTriggers;
				if ((halfL && (btns & GameCube::BTN_L) == 0u) ||
				    (halfR && (btns & GameCube::BTN_R) == 0u))
				{
					++m_audit.analogOnlyHalfTriggers;
				}
			}
			const bool fullL = (tl >= kSubframeFullTriggerLower && (btns & GameCube::BTN_L) != 0u);
			const bool fullR = (tr >= kSubframeFullTriggerLower && (btns & GameCube::BTN_R) != 0u);
			if (fullL || fullR)
				++m_audit.fullTriggers;

			const int8_t zx = ClassifySubframeStickZone(committedGc.stickX);
			const int8_t zy = ClassifySubframeStickZone(committedGc.stickY);
			if (m_hasPrevStick && (zx != m_prevStickZoneX || zy != m_prevStickZoneY))
				++m_audit.stickCrossings;
			m_prevStickZoneX = zx;
			m_prevStickZoneY = zy;
			m_hasPrevStick = true;

			if (dueNs <= 0LL)
				return;

			// Audit all active/recent 1-frame tap windows whose [pressNs + margin, releaseNs - margin)
			// straddles this committed frame's scheduled due instant `dueNs`.
			for (size_t i = 0u; i < m_pendingTapCount; ++i)
			{
				PendingTapRecord& rec = m_pendingTaps[i];
				if (rec.finalized)
					continue;
				const int64_t effPress = rec.pressNs + kTapEdgeMarginNs;
				const int64_t effRelease = rec.releaseNs - kTapEdgeMarginNs;
				if (effRelease > effPress && dueNs >= effPress && dueNs < effRelease)
				{
					rec.straddledDue = true;
					if ((btns & rec.gcButtonMask) == rec.gcButtonMask)
						rec.captured = true;
				}
				if (rec.released && dueNs >= (rec.releaseNs + 20'000'000LL))
					FinalizeRecordLocked(rec);
			}
		}

		// Called when an external harness pad_set override (e.g. LRAS match teardown) replaces
		// SampleLocalNetInput() for this frame: discard any synthetic tap straddling `dueNs`
		// so the harness override neither falsifies tapsCaptured nor triggers a false tapsDropped.
		void NotifyHarnessOverrideFrame(int64_t dueNs) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_cfg.Enabled() || dueNs <= 0LL)
				return;
			for (size_t i = 0u; i < m_pendingTapCount; ++i)
			{
				PendingTapRecord& rec = m_pendingTaps[i];
				if (rec.finalized)
					continue;
				const int64_t effPress = rec.pressNs + kTapEdgeMarginNs;
				const int64_t effRelease = rec.releaseNs - kTapEdgeMarginNs;
				if (effRelease > effPress && dueNs >= effPress && dueNs < effRelease)
				{
					rec.finalized = true;
				}
			}
		}

		// Called inside nn_hpad::HPADRead on live (non-resim) frames for the local GC port.
		void ObserveHpadRead(uint32_t holdButtons, uint8_t clampedTl, uint8_t clampedTr) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_cfg.Enabled())
				return;
			const bool halfL = (clampedTl >= kSubframeTriggerShieldLine && clampedTl < kSubframeHalfTriggerUpper);
			const bool halfR = (clampedTr >= kSubframeTriggerShieldLine && clampedTr < kSubframeHalfTriggerUpper);
			if (halfL || halfR)
				++m_audit.hpadHalfTriggers;
			const bool fullL = (clampedTl >= kSubframeFullTriggerLower && (holdButtons & GameCube::BTN_L) != 0u);
			const bool fullR = (clampedTr >= kSubframeFullTriggerLower && (holdButtons & GameCube::BTN_R) != 0u);
			if (fullL || fullR)
				++m_audit.hpadFullTriggers;
		}

		SubframeAuditSnapshot FinalizeAndSnapshot() noexcept
		{
			std::lock_guard lk(m_mtx);
			for (size_t i = 0u; i < m_pendingTapCount; ++i)
			{
				PendingTapRecord& rec = m_pendingTaps[i];
				if (!rec.finalized && rec.straddledDue)
					FinalizeRecordLocked(rec);
			}
			return m_audit;
		}

		SubframeAuditSnapshot Snapshot() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_audit;
		}

	private:
		struct ActiveTap
		{
			bool active = false;
			uint16_t gcButtonMask = 0u;
			uint32_t vpadButtonMask = 0u;
			int64_t pressNs = 0LL;
			int64_t plannedReleaseNs = 0LL;
			size_t recordIdx = 0u;
		};

		struct PendingTapRecord
		{
			uint16_t gcButtonMask = 0u;
			int64_t pressNs = 0LL;
			int64_t releaseNs = 0LL;
			bool released = false;
			bool straddledDue = false;
			bool captured = false;
			bool finalized = false;
		};

		size_t OpenPendingTapRecordLocked(uint16_t gcBtn, int64_t pressNs, int64_t plannedReleaseNs) noexcept
		{
			const size_t idx = m_pendingTapHead;
			if (m_pendingTapCount == kMaxPendingTaps && !m_pendingTaps[idx].finalized)
				FinalizeRecordLocked(m_pendingTaps[idx]);
			PendingTapRecord rec{};
			rec.gcButtonMask = gcBtn;
			rec.pressNs = pressNs;
			rec.releaseNs = plannedReleaseNs;
			m_pendingTaps[idx] = rec;
			m_pendingTapHead = (m_pendingTapHead + 1u) % kMaxPendingTaps;
			if (m_pendingTapCount < kMaxPendingTaps)
				++m_pendingTapCount;
			return idx;
		}

		void CloseActiveTapLocked(int64_t actualReleaseNs) noexcept
		{
			if (!m_activeTap.active)
				return;
			if (m_activeTap.recordIdx < m_pendingTapCount)
			{
				PendingTapRecord& rec = m_pendingTaps[m_activeTap.recordIdx];
				if (rec.pressNs == m_activeTap.pressNs && !rec.finalized)
				{
					rec.releaseNs = actualReleaseNs;
					rec.released = true;
				}
			}
			m_activeTap = ActiveTap{};
		}

		void FinalizeRecordLocked(PendingTapRecord& rec) noexcept
		{
			if (rec.finalized)
				return;
			rec.finalized = true;
			if (rec.straddledDue)
			{
				++m_audit.tapsInjected;
				if (rec.captured)
					++m_audit.tapsCaptured;
				else
					++m_audit.tapsDropped;
			}
			else
			{
				++m_audit.tapsDuringStall;
			}
		}

		void RecordStepLocked(Clock::time_point nowTp, const StepOutput& out) noexcept
		{
			++m_audit.reportsInjected;
			if (m_cfg.mode == SubframeSelfTestMode::Gc1000Hz)
			{
				m_latestGc = out.gcPad;
				m_hasLatestGc = true;
				m_gcHistory.Push(nowTp, out.gcPad);
			}
			else if (m_cfg.mode == SubframeSelfTestMode::Mapped1000Hz)
			{
				m_latestMapped = out.mapped;
				m_hasLatestMapped = true;
			}
		}

		mutable std::mutex m_mtx;
		SubframeSelfTestConfig m_cfg{};
		SubframeAuditSnapshot m_audit{};
		int64_t m_lastAnchorDueNs = 0LL;
		uint64_t m_frameSeq = 0ull;
		uint64_t m_lastTapStartedFrame = UINT64_MAX;
		ActiveTap m_activeTap{};
		std::array<PendingTapRecord, kMaxPendingTaps> m_pendingTaps{};
		size_t m_pendingTapHead = 0u;
		size_t m_pendingTapCount = 0u;
		int8_t m_prevStickZoneX = 0;
		int8_t m_prevStickZoneY = 0;
		bool m_hasPrevStick = false;
		GameCube::PadStatus m_latestGc = GameCube::PadStatus::Neutral();
		bool m_hasLatestGc = false;
		GameCube::TimedHistory<GameCube::PadStatus, 128> m_gcHistory{};
		VirtualMappedSubframeState m_latestMapped{};
		bool m_hasLatestMapped = false;
	};

	// Dedicated 1000 Hz virtual hardware GC report thread (active strictly when
	// FORGLORY_SELFTEST_SUBFRAME_SCRIPT resolves to Gc1000Hz and a rollback net session is running).
	class VirtualGc1000HzFeeder
	{
	public:
		using Clock = GameCube::Clock;
		using DueProviderFn = std::function<int64_t()>;
		using ActiveCheckFn = std::function<bool()>;
		using HardwareReportFn = std::function<void(uint32_t adapterIdx, uint32_t port,
		                                            const GameCube::PadStatus& pad,
		                                            Clock::time_point at)>;

		VirtualGc1000HzFeeder() = default;
		~VirtualGc1000HzFeeder() { Stop(); }

		VirtualGc1000HzFeeder(const VirtualGc1000HzFeeder&) = delete;
		VirtualGc1000HzFeeder& operator=(const VirtualGc1000HzFeeder&) = delete;

		bool Start(SubframeSelfTestCore* core,
		           uint32_t gcChan,
		           uint32_t periodUs,
		           DueProviderFn dueFn,
		           ActiveCheckFn activeFn,
		           HardwareReportFn reportFn)
		{
			Stop();
			if (!core || !reportFn)
				return false;
			m_core = core;
			m_gcChan = gcChan & 7u;
			m_periodUs = (periodUs >= 500u && periodUs <= 2000u) ? periodUs : 1000u;
			m_dueFn = std::move(dueFn);
			m_activeFn = std::move(activeFn);
			m_reportFn = std::move(reportFn);
			m_timer.Reconfigure(PacingTimerMode::Auto);
			m_timer.ResetCancel();
			m_stopRequested.store(false, std::memory_order_release);
			m_running.store(true, std::memory_order_release);
			m_thread = std::thread([this]() { ThreadMain(); });
			return true;
		}

		void Stop() noexcept
		{
			m_stopRequested.store(true, std::memory_order_release);
			m_running.store(false, std::memory_order_release);
			m_timer.Cancel();
			if (m_thread.joinable())
				m_thread.join();
			m_core = nullptr;
			m_dueFn = nullptr;
			m_activeFn = nullptr;
			m_reportFn = nullptr;
		}

		bool IsRunning() const noexcept { return m_running.load(std::memory_order_acquire); }

	private:
		void ThreadMain()
		{
			const uint32_t adapterIdx = m_gcChan / static_cast<uint32_t>(GameCube::kNumPorts);
			const uint32_t port = m_gcChan % static_cast<uint32_t>(GameCube::kNumPorts);
			uint64_t nextDueUs = HighResPacingTimer::SteadyNowUs();

			while (!m_stopRequested.load(std::memory_order_acquire))
			{
				nextDueUs += m_periodUs;
				const uint64_t nowUs = HighResPacingTimer::SteadyNowUs();
				if (nowUs > nextDueUs + static_cast<uint64_t>(m_periodUs) * 4ull)
					nextDueUs = nowUs + m_periodUs;

				if (!m_timer.WaitUntilSteadyUs(nextDueUs, /*spinTailUs=*/0ull, &m_stopRequested))
					break;
				if (m_stopRequested.load(std::memory_order_acquire))
					break;

				const bool active = m_activeFn ? m_activeFn() : true;
				if (!active)
					continue;

				const int64_t dueNs = m_dueFn ? m_dueFn() : 0LL;
				const auto nowTp = Clock::now();
				const auto step = m_core->Step1000Hz(nowTp, dueNs, /*sessionActive=*/true);
				if (step.active && m_reportFn && !m_stopRequested.load(std::memory_order_acquire))
					m_reportFn(adapterIdx, port, step.gcPad, nowTp);
			}
		}

		SubframeSelfTestCore* m_core = nullptr;
		uint32_t m_gcChan = 0u;
		uint32_t m_periodUs = 1000u;
		DueProviderFn m_dueFn;
		ActiveCheckFn m_activeFn;
		HardwareReportFn m_reportFn;
		HighResPacingTimer m_timer{};
		std::atomic<bool> m_stopRequested{ true };
		std::atomic<bool> m_running{ false };
		std::thread m_thread;
	};

	// Process-wide singleton runtime container for FORGLORY_SELFTEST_SUBFRAME_SCRIPT.
	// Strictly inert when env var is unset.
	struct SubframeSelfTestRuntime
	{
		SubframeSelfTestCore core{};
		VirtualGc1000HzFeeder gcFeeder{};
		std::atomic<bool> armed{ false };
		std::atomic<uint8_t> activeMode{ 0u };
		std::atomic<uint32_t> localPlayerSlot{ 0u };
	};

	inline SubframeSelfTestRuntime& GetSubframeSelfTestRuntime() noexcept
	{
		static SubframeSelfTestRuntime rt{};
		return rt;
	}
} // namespace Rollback
