#pragma once

// Header-only 4Glory Smash 4 Online policy & concurrency utilities shared between
// ForGloryCoreBackend, ForGlorySmash4Extensions, Smash4/, and headless unit tests:
//   - Ping-based auto/fixed input delay curves (0..6f)
//   - Strict join-room.json / room-request.json IPC classifier
//   - Menu-to-CSS transition guard, guest scratch arena, modal action queue, overlay snapshot
//   - Online match Start pause & camera mode policy

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ForGloryOnline
{
	inline constexpr const char* kDefaultClientVersion = "0.3.15-cemu-poyo";

	// ---- Online Match Pause & Camera Policy ----
	enum class OnlineMatchPauseMode : uint8_t
	{
		Ranked = 0,
		Unranked = 1,
		Direct = 2,
		Room = 3,
	};

	// Resolves whether rollback-synced native Start Pause + Camera is allowed:
	//   - Ranked:   strictly blocked (false)
	//   - Unranked: continuous non-pausing play with LRA+Start hint (false)
	//   - Direct:   rollback-synced Start Pause + Camera enabled (true)
	//   - Room:     follows host's Room Rules -> Pause setting (roomPauseNormal)
	inline constexpr bool ResolveOnlineMatchPauseAllowed(OnlineMatchPauseMode mode, bool roomPauseNormal) noexcept
	{
		switch (mode)
		{
		case OnlineMatchPauseMode::Ranked:   return false;
		case OnlineMatchPauseMode::Unranked: return false;
		case OnlineMatchPauseMode::Direct:   return true;
		case OnlineMatchPauseMode::Room:     return roomPauseNormal;
		default:                             return false;
		}
	}

	// ---- Real Ping-Based Auto / Fixed Input Delay (0..6f) ----
	enum class DelayMode : uint8_t
	{
		Auto = 0,
		Fixed = 1,
	};

	enum class AutoDelayProfile : uint8_t
	{
		Aggressive = 0,
		Normal = 1,
		Smooth = 2,
	};

	struct DelayPolicyConfig
	{
		DelayMode mode = DelayMode::Auto;
		AutoDelayProfile profile = AutoDelayProfile::Normal;
		int fixedFrames = 2; // clamped to 0..6
	};

	inline constexpr int kMinInputDelayFrames = 0;
	inline constexpr int kMaxInputDelayFrames = 6;

	namespace detail
	{
		inline std::string TrimLowerAscii(std::string_view raw)
		{
			size_t b = 0u;
			while (b < raw.size() && std::isspace(static_cast<unsigned char>(raw[b])))
				++b;
			size_t e = raw.size();
			while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1u])))
				--e;
			std::string out;
			out.reserve(e - b);
			for (size_t i = b; i < e; ++i)
				out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[i]))));
			return out;
		}

		inline std::string TrimAsciiCopy(std::string_view raw)
		{
			size_t b = 0u;
			while (b < raw.size() && std::isspace(static_cast<unsigned char>(raw[b])))
				++b;
			size_t e = raw.size();
			while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1u])))
				--e;
			return std::string(raw.substr(b, e - b));
		}
	} // namespace detail

	inline const char* DelayModeName(DelayMode mode) noexcept
	{
		return (mode == DelayMode::Fixed) ? "fixed" : "auto";
	}

	inline const char* AutoDelayProfileName(AutoDelayProfile profile) noexcept
	{
		switch (profile)
		{
		case AutoDelayProfile::Aggressive: return "aggressive";
		case AutoDelayProfile::Smooth:     return "smooth";
		case AutoDelayProfile::Normal:
		default:                           return "normal";
		}
	}

	inline bool ParseDelayMode(std::string_view raw, DelayMode& out) noexcept
	{
		const std::string s = detail::TrimLowerAscii(raw);
		if (s == "auto" || s == "automatic")
		{
			out = DelayMode::Auto;
			return true;
		}
		if (s == "fixed" || s == "manual")
		{
			out = DelayMode::Fixed;
			return true;
		}
		return false;
	}

	inline AutoDelayProfile ParseAutoDelayProfile(std::string_view raw,
	                                              AutoDelayProfile fallback = AutoDelayProfile::Normal) noexcept
	{
		const std::string s = detail::TrimLowerAscii(raw);
		if (s == "aggressive")
			return AutoDelayProfile::Aggressive;
		if (s == "smooth")
			return AutoDelayProfile::Smooth;
		if (s == "normal")
			return AutoDelayProfile::Normal;
		return fallback;
	}

	inline bool ParseClampedDelayFrames(std::string_view raw, int& outFrames) noexcept
	{
		const std::string s = detail::TrimAsciiCopy(raw);
		if (s.empty())
			return false;
		char* endPtr = nullptr;
		const long v = std::strtol(s.c_str(), &endPtr, 10);
		if (!endPtr || *endPtr != '\0')
			return false;
		outFrames = std::clamp<int>(static_cast<int>(v), kMinInputDelayFrames, kMaxInputDelayFrames);
		return true;
	}

	inline DelayPolicyConfig ResolveDelayPolicy(std::string_view modeEnv,
	                                            std::string_view profileEnv,
	                                            std::string_view forgloryDelayEnv,
	                                            std::string_view cemuNetDelayEnv,
	                                            std::optional<int> cliInputDelay) noexcept
	{
		DelayPolicyConfig cfg{};
		cfg.profile = ParseAutoDelayProfile(profileEnv, AutoDelayProfile::Normal);

		bool hasExplicitFixed = false;
		int parsedFrames = 2;
		if (ParseClampedDelayFrames(forgloryDelayEnv, parsedFrames))
		{
			cfg.fixedFrames = parsedFrames;
			hasExplicitFixed = true;
		}
		else if (ParseClampedDelayFrames(cemuNetDelayEnv, parsedFrames))
		{
			cfg.fixedFrames = parsedFrames;
			hasExplicitFixed = true;
		}
		else if (cliInputDelay.has_value())
		{
			cfg.fixedFrames = std::clamp<int>(*cliInputDelay, kMinInputDelayFrames, kMaxInputDelayFrames);
			hasExplicitFixed = true;
		}

		DelayMode explicitMode = DelayMode::Auto;
		if (ParseDelayMode(modeEnv, explicitMode))
		{
			cfg.mode = explicitMode;
		}
		else
		{
			cfg.mode = hasExplicitFixed ? DelayMode::Fixed : DelayMode::Auto;
		}
		return cfg;
	}

	// Pure, unit-testable local input delay selector (0..6f).
	// - Fixed mode: clamped fixedFrames (0..6).
	// - Auto mode: ping + 2x jitter P95 curves when peer rttMs > 0
	//   (effectiveRttMs = rttMs + 2.0 * jitterMs). On Normal, 50+ ms effective RTT
	//   (>= 25 ms one-way wire latency = 1.5f + ~0.5f average 60fps poll phase ~= 2.0+ frames)
	//   selects >= 2f so 50+ ms links never drop to 1f, while clean low-jitter LAN/regional
	//   and fast NA links (< 50 ms effective RTT, e.g. 15-40 ms + low jitter) cleanly pick 1f.
	//   Falls back cleanly to clamped mmDefaultDelay when RTT is unknown (<= 0 or non-finite).
	inline int ComputeEffectiveLocalDelay(DelayMode mode,
	                                      AutoDelayProfile profile,
	                                      int fixedFrames,
	                                      float rttMs,
	                                      float jitterMs,
	                                      int mmDefaultDelay) noexcept
	{
		if (mode == DelayMode::Fixed)
			return std::clamp<int>(fixedFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		if (!(rttMs > 0.0f) || !std::isfinite(rttMs))
			return std::clamp<int>(mmDefaultDelay, kMinInputDelayFrames, kMaxInputDelayFrames);

		const float safeJitter = (std::isfinite(jitterMs) && jitterMs > 0.0f)
			? std::clamp(jitterMs, 0.0f, 150.0f)
			: 0.0f;
		const float effRttMs = rttMs + 2.0f * safeJitter;

		switch (profile)
		{
		case AutoDelayProfile::Aggressive:
			if (effRttMs <= 65.0f)  return 1;
			if (effRttMs <= 115.0f) return 2;
			if (effRttMs <= 160.0f) return 3;
			return 4;
		case AutoDelayProfile::Smooth:
			if (effRttMs <= 35.0f)  return 1;
			if (effRttMs <= 75.0f)  return 2;
			if (effRttMs <= 115.0f) return 3;
			if (effRttMs <= 155.0f) return 4;
			if (effRttMs <= 200.0f) return 5;
			return 6;
		case AutoDelayProfile::Normal:
		default:
			if (effRttMs < 50.0f)   return 1;
			if (effRttMs <= 100.0f) return 2;
			if (effRttMs <= 140.0f) return 3;
			if (effRttMs <= 180.0f) return 4;
			if (effRttMs <= 230.0f) return 5;
			return 6;
		}
	}

	inline int ComputeEffectiveLocalDelay(DelayMode mode,
	                                      AutoDelayProfile profile,
	                                      int fixedFrames,
	                                      float rttMs,
	                                      int mmDefaultDelay) noexcept
	{
		return ComputeEffectiveLocalDelay(mode, profile, fixedFrames, rttMs, 0.0f, mmDefaultDelay);
	}

	// Cross-game per-peer RTT & jitter retention for Auto Input Delay.
	// Prevents a brief lucky 2-sample pre-match probe (e.g. 0.2 ms jitter / -4 ms RTT dip)
	// from erasing known set jitter or RTT, while allowing smooth cross-game decay once a
	// link genuinely stabilizes and instant adoption when a route upgrade drops RTT >= 25%.
	struct PeerLinkQualityEstimate
	{
		float effectiveRttMs = 0.0f;
		float effectiveJitterMs = 0.0f;
		float retainedJitterMs = 0.0f;
	};

	struct PeerLinkQualityState
	{
		static constexpr float kMatchRttEwmaAlpha = 0.40f;
		static constexpr float kRouteUpgradeDropRatio = 0.75f;
		static constexpr float kProbeRttFloorRatio = 0.92f;
		static constexpr float kMatchJitterDecayFactor = 0.65f;

		float ewmaRttMs = 0.0f;
		float retainedJitterMs = 0.0f;
		uint32_t matchCount = 0u;

		static float SanitizeRtt(float rttMs) noexcept
		{
			return (std::isfinite(rttMs) && rttMs > 0.0f) ? std::clamp(rttMs, 1.0f, 1000.0f) : 0.0f;
		}

		static float SanitizeJitter(float jitterMs) noexcept
		{
			return (std::isfinite(jitterMs) && jitterMs > 0.0f) ? std::clamp(jitterMs, 0.1f, 150.0f) : 0.0f;
		}

		void SeedRtt(float rttMs) noexcept
		{
			const float r = SanitizeRtt(rttMs);
			if (!(r > 0.0f))
				return;
			if (!(ewmaRttMs > 0.0f))
				ewmaRttMs = r;
			else if (r <= ewmaRttMs * kRouteUpgradeDropRatio)
				ewmaRttMs = r;
			else
				ewmaRttMs = ewmaRttMs + kMatchRttEwmaAlpha * (r - ewmaRttMs);
		}

		// Called once per completed match (or stay-paired reset) with sustained match RTT
		// and max(endJitter, matchPeakJitter): fast-attack on spikes, slow 0.65x decay per
		// clean game so a noisy peer never drops to 1f after one calm probe.
		void ObserveMatch(float rttMs, float endJitterMs, float peakJitterMs = 0.0f) noexcept
		{
			const float r = SanitizeRtt(rttMs);
			if (r > 0.0f)
			{
				if (!(ewmaRttMs > 0.0f) || r <= ewmaRttMs * kRouteUpgradeDropRatio)
					ewmaRttMs = r;
				else
					ewmaRttMs = ewmaRttMs + kMatchRttEwmaAlpha * (r - ewmaRttMs);
			}

			const float obsJit = std::max(SanitizeJitter(endJitterMs), SanitizeJitter(peakJitterMs));
			if (obsJit > 0.0f)
			{
				if (obsJit >= retainedJitterMs)
					retainedJitterMs = obsJit;
				else
					retainedJitterMs = std::max(obsJit, retainedJitterMs * kMatchJitterDecayFactor);
			}
			++matchCount;
		}

		// Called on short pre-match probes (2-3 samples before Frame 0): NEVER erases or
		// decays retained jitter/RTT! Only raises retainedJitterMs on an active spike and
		// resets ewmaRttMs on a genuine >= 25% route upgrade (e.g. relay -> direct P2P).
		PeerLinkQualityEstimate ObserveProbe(float probeRttMs, float probeJitterMs) noexcept
		{
			const float r = SanitizeRtt(probeRttMs);
			const float j = SanitizeJitter(probeJitterMs);

			if (r > 0.0f)
			{
				if (!(ewmaRttMs > 0.0f) || r <= ewmaRttMs * kRouteUpgradeDropRatio)
					ewmaRttMs = r;
			}
			if (j > retainedJitterMs)
				retainedJitterMs = j;

			return ResolveEffective(r, j);
		}

		// Pure read-only conservative combiner for auto-delay selection.
		PeerLinkQualityEstimate ResolveEffective(float liveRttMs, float liveJitterMs) const noexcept
		{
			const float r = SanitizeRtt(liveRttMs);
			const float j = SanitizeJitter(liveJitterMs);
			PeerLinkQualityEstimate est{};
			est.retainedJitterMs = retainedJitterMs;
			est.effectiveJitterMs = std::max(j, retainedJitterMs);

			if (r > 0.0f && ewmaRttMs > 0.0f)
			{
				if (r <= ewmaRttMs * kRouteUpgradeDropRatio)
					est.effectiveRttMs = r;
				else
					est.effectiveRttMs = std::max(r, ewmaRttMs * kProbeRttFloorRatio);
			}
			else if (r > 0.0f)
			{
				est.effectiveRttMs = r;
			}
			else
			{
				est.effectiveRttMs = ewmaRttMs;
			}
			return est;
		}
	};

	// Opt-in advanced in-match network telemetry gate (RB depth, jitter, route, delay).
	// Default OFF so Track 1 players only see a clean top-left ping readout like Brawl Online.
	inline bool ResolveShowAdvancedNetStats(bool configSetting, const char* envValue) noexcept
	{
		if (envValue && envValue[0] != '\0')
		{
			std::string_view sv(envValue);
			while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
			while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
			if (sv == "1" || sv == "true" || sv == "TRUE" || sv == "True" || sv == "yes" || sv == "on")
				return true;
			if (sv == "0" || sv == "false" || sv == "FALSE" || sv == "False" || sv == "no" || sv == "off")
				return false;
		}
		return configSetting;
	}

	// ---- Strict join-room.json / Legacy room-request.json Classifier ----
	enum class JoinRoomIpcDispatchKind : uint8_t
	{
		Invalid = 0,
		CreateRoom = 1,
		JoinRoom = 2,
		Direct = 3,
		Queue = 4,
	};

	struct JoinRoomIpcPlan
	{
		JoinRoomIpcDispatchKind dispatch = JoinRoomIpcDispatchKind::Invalid;
		std::string code;       // room code or direct connect code
		std::string queueToken; // canonical queue token when dispatch == Queue
		bool paired = false;
	};

	inline bool IsKnownQueueToken(std::string_view raw, std::string& canonicalQueueOut, bool& pairedSuffixOut) noexcept
	{
		canonicalQueueOut.clear();
		pairedSuffixOut = false;
		std::string s = detail::TrimLowerAscii(raw);
		if (s.empty())
			return false;

		if (s.size() > 7u && (s.compare(s.size() - 7u, 7u, "-paired") == 0 ||
		                      s.compare(s.size() - 7u, 7u, "_paired") == 0))
		{
			pairedSuffixOut = true;
			s.resize(s.size() - 7u);
		}

		if (s == "unranked" || s == "unranked_1v1" || s == "for_glory_1v1" || s == "1v1")
		{
			canonicalQueueOut = "unranked";
			return true;
		}
		if (s == "ranked" || s == "ranked_1v1")
		{
			canonicalQueueOut = "ranked";
			return true;
		}
		if (s == "twos" || s == "2v2" || s == "unranked_2v2" || s == "for_glory_team" || s == "teams")
		{
			canonicalQueueOut = "twos";
			return true;
		}
		if (s == "for_glory_smash" || s == "unranked_ffa" || s == "ffa")
		{
			canonicalQueueOut = "for_glory_smash";
			return true;
		}
		if (s == "for_fun_smash" || s == "casual_ffa")
		{
			canonicalQueueOut = "for_fun_smash";
			return true;
		}
		if (s == "for_fun_team" || s == "casual_2v2")
		{
			canonicalQueueOut = "for_fun_team";
			return true;
		}
		return false;
	}

	// Classifies join-room.json and legacy room-request.json payloads so queue tokens
	// (unranked / ranked / twos / *-paired) NEVER fall through into JoinRoom ("room not found").
	inline JoinRoomIpcPlan ClassifyJoinRoomIpcPayload(std::string_view rawKind,
	                                                  std::string_view rawAction,
	                                                  std::string_view rawCode,
	                                                  std::string_view rawConnectCode,
	                                                  std::string_view rawQueue,
	                                                  bool pairedFlag) noexcept
	{
		JoinRoomIpcPlan plan{};
		const std::string kind = detail::TrimLowerAscii(rawKind);
		const std::string action = detail::TrimLowerAscii(rawAction);
		const std::string code = detail::TrimAsciiCopy(rawCode);
		const std::string connectCode = detail::TrimAsciiCopy(rawConnectCode);
		const std::string queue = detail::TrimAsciiCopy(rawQueue);
		const std::string effectiveCode = !code.empty() ? code : connectCode;

		std::string canonQueue;
		bool pairedSfx = false;

		if (kind == "queue")
		{
			const std::string& token = !queue.empty() ? queue : effectiveCode;
			if (token.empty())
			{
				plan.dispatch = JoinRoomIpcDispatchKind::Queue;
				plan.queueToken = "unranked";
				plan.paired = pairedFlag;
				return plan;
			}
			if (IsKnownQueueToken(token, canonQueue, pairedSfx))
			{
				plan.dispatch = JoinRoomIpcDispatchKind::Queue;
				plan.queueToken = canonQueue;
				plan.paired = pairedFlag || pairedSfx;
				return plan;
			}
			if (detail::TrimLowerAscii(token) == "direct")
			{
				plan.dispatch = JoinRoomIpcDispatchKind::Queue;
				plan.queueToken = "direct";
				plan.paired = pairedFlag;
				return plan;
			}
			return plan; // Invalid unknown queue mode
		}

		if (kind == "create" || (kind == "room" && action == "create"))
		{
			plan.dispatch = JoinRoomIpcDispatchKind::CreateRoom;
			plan.code = effectiveCode;
			return plan;
		}

		if (kind == "direct")
		{
			plan.dispatch = JoinRoomIpcDispatchKind::Direct;
			plan.code = effectiveCode;
			plan.paired = pairedFlag;
			return plan;
		}

		// Defensive guard: even when kind is empty (legacy room-request.json) or erroneously "join",
		// queue tokens MUST route to Queue and NEVER to JoinRoom ("room not found" impossible).
		if (kind == "join" || kind == "room" || kind.empty())
		{
			if (!effectiveCode.empty() && IsKnownQueueToken(effectiveCode, canonQueue, pairedSfx))
			{
				plan.dispatch = JoinRoomIpcDispatchKind::Queue;
				plan.queueToken = canonQueue;
				plan.paired = pairedFlag || pairedSfx;
				return plan;
			}
			if (kind.empty() && !queue.empty() && IsKnownQueueToken(queue, canonQueue, pairedSfx))
			{
				plan.dispatch = JoinRoomIpcDispatchKind::Queue;
				plan.queueToken = canonQueue;
				plan.paired = pairedFlag || pairedSfx;
				return plan;
			}
			if (kind.empty() && detail::TrimLowerAscii(effectiveCode) == "create")
			{
				plan.dispatch = JoinRoomIpcDispatchKind::CreateRoom;
				return plan;
			}
			if (kind.empty() && effectiveCode.find('#') != std::string::npos)
			{
				plan.dispatch = JoinRoomIpcDispatchKind::Direct;
				plan.code = effectiveCode;
				plan.paired = pairedFlag;
				return plan;
			}
			if (!effectiveCode.empty())
			{
				plan.dispatch = JoinRoomIpcDispatchKind::JoinRoom;
				plan.code = effectiveCode;
				return plan;
			}
		}

		return plan; // Invalid
	}

	// ---- Launcher Queue Handoff Idle-CSS Policy & S4MS Display-Name Helper ----
	// Normal launcher clicks ("Play unranked", "Play ranked", "Play 2v2", Direct 1v1 invite)
	// MUST ALWAYS land IDLE on the target mode's Online CSS so the player picks their fighter
	// and explicitly presses START to search. Bit 7 (0x80) is strictly reserved for explicit
	// automated harness opt-in (`"autoQueue": true` or `SM4SHNET_AUTO_QUEUE=1`).
	inline constexpr uint8_t kLauncherDirectQueueAutoQueueBit = 0x80u;
	inline constexpr uint8_t kLauncherDirectQueueModeMask = 0x7Fu;

	struct LauncherQueueHandoffDecision
	{
		uint8_t queueCode = 0u;   // 0=Direct, 1=Unranked, 2=Ranked, 3=Twos
		bool autoQueue = false;   // true ONLY for explicit harness opt-in
		bool landIdleOnCss = true;
	};

	inline constexpr LauncherQueueHandoffDecision ResolveLauncherQueueHandoff(uint8_t rawLauncherDirectQueue) noexcept
	{
		const uint8_t code = static_cast<uint8_t>(rawLauncherDirectQueue & kLauncherDirectQueueModeMask);
		const bool optInAutoQueue =
			(code != 0u) && ((rawLauncherDirectQueue & kLauncherDirectQueueAutoQueueBit) != 0u);
		return LauncherQueueHandoffDecision{ code, optInAutoQueue, !optInAutoQueue };
	}

	inline std::string ResolveS4msDisplayName(std::string_view setupDisplayName,
	                                          std::string_view accDisplayName,
	                                          std::string_view accConnectCode)
	{
		const std::string cur = detail::TrimAsciiCopy(setupDisplayName);
		if (!cur.empty())
			return cur;
		const std::string accName = detail::TrimAsciiCopy(accDisplayName);
		if (!accName.empty())
			return accName;
		return detail::TrimAsciiCopy(accConnectCode);
	}

	// Prefer the canonical "m-{match_id}-{session_seed:016x}" identifier from the active
	// matchmaking assignment when reporting Ranked game/leave results to accounts so
	// POST /v1/ranked/report-game and /v1/ranked/report-leave match mm_matches.match_id directly.
	inline std::string ResolveCanonicalRankedMatchId(std::string_view handoverMatchId,
	                                                 bool hasStoredAssignment,
	                                                 uint32_t storedMatchId,
	                                                 std::string_view storedCanonicalMatchId)
	{
		const std::string ho = detail::TrimAsciiCopy(handoverMatchId);
		const std::string canon = detail::TrimAsciiCopy(storedCanonicalMatchId);
		if (hasStoredAssignment && !canon.empty())
		{
			if (ho.empty() || ho == canon || ho == std::to_string(storedMatchId))
				return canon;
		}
		return ho;
	}

	// ---- Strict Single-Shot Menu -> Online CSS Transition State Machine ----
	// Prevents:
	//   1. Double-fire OnButtonDecide re-entering MenuExit(0x03) or reopening views mid-exit.
	//   2. Cold-boot join-room.json exiting MenuButtonSequenceScene before MenuViewWifiScene
	//      (viewId=2) has loaded and completed at least 1 settled MenuBtnSeqUpdate tick.
	//   3. Duplicate writes to MenuButtonSequenceScene's native exit state (0x029AD5C0).
	class MenuCssTransitionGuard
	{
	public:
		static constexpr uint32_t kNoMenuView = 0xFFFFFFFFu;
		static constexpr uint32_t kMenuViewMain = 0u;
		static constexpr uint32_t kMenuViewSmash = 1u;
		static constexpr uint32_t kMenuViewWifiTop = 2u;
		// Require at least 1 completed settled MenuBtnSeqUpdate tick (dispatch on tick >= 2)
		// so MenuViewWifiScene finishes a full active update cycle before transitioning to exit.
		static constexpr uint32_t kMinColdBootWifiSettledTicks = 2u;

		enum class IpcEnterResult : uint8_t
		{
			AlreadyInCss = 0,
			AlreadyInFlight = 1,
			DeferredColdBoot = 2,
			DeferredUntilViewSettled = 3,
			ArmedImmediateExit = 4,
		};

		void Reset() noexcept
		{
			ScopedSpin lk(m_lock);
			m_inFlight = false;
			m_pendingBtnExit = false;
			m_exitDispatched = false;
			m_pendingIpcAutoEnter = false;
			m_waitForWifiView = false;
			m_needsBootToOnline = false;
			m_activeViewId = kNoMenuView;
			m_activeSettledTicks = 0u;
			m_wifiSettledTicks = 0u;
		}

		void OnMenuOpenView(uint32_t viewId) noexcept
		{
			ScopedSpin lk(m_lock);
			m_activeViewId = viewId;
			m_activeSettledTicks = 0u;
			m_wifiSettledTicks = 0u;
			if (viewId == kMenuViewMain || viewId == kMenuViewSmash)
			{
				// Returning to Main / Local Smash cleanly disarms any online CSS transition.
				m_inFlight = false;
				m_pendingBtnExit = false;
				m_exitDispatched = false;
				m_pendingIpcAutoEnter = false;
				m_waitForWifiView = false;
				m_needsBootToOnline = false;
			}
		}

		IpcEnterResult RequestEnterCssFromIpc(bool alreadyInCss) noexcept
		{
			ScopedSpin lk(m_lock);
			if (alreadyInCss)
				return IpcEnterResult::AlreadyInCss;
			if (m_inFlight)
				return IpcEnterResult::AlreadyInFlight;

			if (m_activeViewId == kNoMenuView)
			{
				m_needsBootToOnline = true;
				m_pendingIpcAutoEnter = true;
				m_waitForWifiView = true;
				return IpcEnterResult::DeferredColdBoot;
			}
			if (m_activeSettledTicks == 0u ||
			    (m_activeViewId == kMenuViewWifiTop && m_wifiSettledTicks < kMinColdBootWifiSettledTicks))
			{
				m_pendingIpcAutoEnter = true;
				m_waitForWifiView = (m_activeViewId == kMenuViewWifiTop);
				return IpcEnterResult::DeferredUntilViewSettled;
			}

			m_inFlight = true;
			m_pendingBtnExit = true;
			m_exitDispatched = false;
			m_pendingIpcAutoEnter = false;
			m_waitForWifiView = false;
			return IpcEnterResult::ArmedImmediateExit;
		}

		bool TryBeginFromButtonDecide() noexcept
		{
			ScopedSpin lk(m_lock);
			if (m_inFlight)
				return false;
			m_inFlight = true;
			m_pendingBtnExit = true;
			m_exitDispatched = false;
			m_pendingIpcAutoEnter = false;
			m_waitForWifiView = false;
			return true;
		}

		// Invoked at entry of MenuButtonSequenceScene::update (0x029AD320), which only runs
		// after 0x029AD518 finishes loading the active view.
		// Returns true STRICTLY ONCE per transition when 0x029AD5C0 should be written.
		bool OnMenuBtnSeqUpdateTick(uint32_t liveViewId) noexcept
		{
			ScopedSpin lk(m_lock);
			if (liveViewId != kNoMenuView)
			{
				if (m_activeViewId != liveViewId)
				{
					m_activeViewId = liveViewId;
					m_activeSettledTicks = 0u;
					m_wifiSettledTicks = 0u;
				}
				if (m_activeSettledTicks < 0xFFFFFFFFu)
					++m_activeSettledTicks;
				if (liveViewId == kMenuViewWifiTop && m_wifiSettledTicks < 0xFFFFFFFFu)
					++m_wifiSettledTicks;
			}

			if (m_exitDispatched)
				return false;

			if (m_pendingBtnExit)
			{
				m_pendingBtnExit = false;
				m_inFlight = true;
				m_exitDispatched = true;
				return true;
			}

			if (m_pendingIpcAutoEnter && !m_inFlight)
			{
				const bool wifiReady = (m_activeViewId == kMenuViewWifiTop &&
				                        m_wifiSettledTicks >= kMinColdBootWifiSettledTicks);
				const bool anyMenuReady = (!m_waitForWifiView &&
				                           m_activeViewId != kNoMenuView &&
				                           m_activeSettledTicks >= kMinColdBootWifiSettledTicks);
				if (wifiReady || anyMenuReady)
				{
					m_pendingIpcAutoEnter = false;
					m_waitForWifiView = false;
					m_inFlight = true;
					m_exitDispatched = true;
					return true;
				}
			}

			return false;
		}

		// Strictly disarms the single-shot transition guard once MeleeLocalSequenceScene::PushCSS settles.
		void OnPushCssSettled() noexcept
		{
			ScopedSpin lk(m_lock);
			m_inFlight = false;
			m_pendingBtnExit = false;
			m_exitDispatched = false;
			m_pendingIpcAutoEnter = false;
			m_waitForWifiView = false;
			m_activeViewId = kNoMenuView;
			m_activeSettledTicks = 0u;
			m_wifiSettledTicks = 0u;
		}

		// Disarms cleanly when Hold B leaves Online CSS back to MenuViewWifiScene.
		void OnLeaveCssToMenu() noexcept
		{
			ScopedSpin lk(m_lock);
			m_inFlight = false;
			m_pendingBtnExit = false;
			m_exitDispatched = false;
			m_pendingIpcAutoEnter = false;
			m_waitForWifiView = false;
			m_activeViewId = kNoMenuView;
			m_activeSettledTicks = 0u;
			m_wifiSettledTicks = 0u;
		}

		bool IsTransitionInFlight() const noexcept
		{
			ScopedSpin lk(m_lock);
			return m_inFlight;
		}

		bool IsPendingIpcAutoEnter() const noexcept
		{
			ScopedSpin lk(m_lock);
			return m_pendingIpcAutoEnter;
		}

		bool NeedsBootToOnline() const noexcept
		{
			ScopedSpin lk(m_lock);
			return m_needsBootToOnline;
		}

		uint32_t ActiveMenuViewId() const noexcept
		{
			ScopedSpin lk(m_lock);
			return m_activeViewId;
		}

		uint32_t WifiSettledTicks() const noexcept
		{
			ScopedSpin lk(m_lock);
			return m_wifiSettledTicks;
		}

	private:
		struct ScopedSpin
		{
			std::atomic_flag& flag;
			explicit ScopedSpin(std::atomic_flag& f) noexcept : flag(f)
			{
				while (flag.test_and_set(std::memory_order_acquire)) {}
			}
			~ScopedSpin() noexcept
			{
				flag.clear(std::memory_order_release);
			}
		};

		mutable std::atomic_flag m_lock = ATOMIC_FLAG_INIT;
		bool m_inFlight = false;
		bool m_pendingBtnExit = false;
		bool m_exitDispatched = false;
		bool m_pendingIpcAutoEnter = false;
		bool m_waitForWifiView = false;
		bool m_needsBootToOnline = false;
		uint32_t m_activeViewId = kNoMenuView;
		uint32_t m_activeSettledTicks = 0u;
		uint32_t m_wifiSettledTicks = 0u;
	};

	// Minimum CharacterSelectBaseScene::update frames before pushing dynamic CSS Lumen texts.
	inline constexpr uint32_t kMinCssLumenPushFrame = 20u;
	inline constexpr uint32_t kMinValidGuestMem2Va = 0x10000000u;

	inline bool CanPushCssLumenTexts(uint32_t cssUpdateFrame, uint32_t targetDocVa) noexcept
	{
		return cssUpdateFrame >= kMinCssLumenPushFrame && targetDocVa >= kMinValidGuestMem2Va;
	}

	// Dynamic code-cave scratch bump allocator (never falls back to hardcoded 0x01810000).
	class GuestScratchArena
	{
	public:
		void ConfigureRange(uint32_t base, uint32_t size) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (base == 0u || size == 0u || base > (0xFFFFFFFFu - size))
			{
				m_base = 0u;
				m_end = 0u;
				m_cursor = 0u;
				return;
			}
			m_base = base;
			m_end = base + size;
			m_cursor = base;
		}

		void ResetCursor() noexcept
		{
			std::lock_guard lk(m_mtx);
			m_cursor = m_base;
		}

		void ClearRange() noexcept
		{
			std::lock_guard lk(m_mtx);
			m_base = 0u;
			m_end = 0u;
			m_cursor = 0u;
		}

		uint32_t Alloc(uint32_t size, uint32_t align = 64u) noexcept
		{
			if (size == 0u)
				return 0u;
			if (align < 1u || (align & (align - 1u)) != 0u)
				align = 64u;
			std::lock_guard lk(m_mtx);
			if (m_base == 0u || m_end <= m_base)
				return 0u;
			const uint64_t mask = static_cast<uint64_t>(align) - 1ull;
			const uint64_t aligned64 = (static_cast<uint64_t>(m_cursor) + mask) & ~mask;
			if (aligned64 < static_cast<uint64_t>(m_base) ||
			    aligned64 > static_cast<uint64_t>(m_end) ||
			    static_cast<uint64_t>(size) > (static_cast<uint64_t>(m_end) - aligned64))
			{
				return 0u;
			}
			const uint32_t aligned = static_cast<uint32_t>(aligned64);
			m_cursor = aligned + size;
			return aligned;
		}

		bool Contains(uint32_t va, size_t size) const noexcept
		{
			std::lock_guard lk(m_mtx);
			if (m_base == 0u || m_end <= m_base || va < m_base || va >= m_end)
				return false;
			if (size == 0u)
				return true;
			const uint64_t end64 = static_cast<uint64_t>(va) + static_cast<uint64_t>(size);
			return end64 <= static_cast<uint64_t>(m_end);
		}

		bool IsConfigured() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_base != 0u && m_end > m_base;
		}

		uint32_t Base() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_base;
		}

		uint32_t End() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_end;
		}

		uint32_t Size() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return (m_end > m_base) ? (m_end - m_base) : 0u;
		}

	private:
		mutable std::mutex m_mtx;
		uint32_t m_base = 0u;
		uint32_t m_end = 0u;
		uint32_t m_cursor = 0u;
	};

	// Thread-safe queue of in-game ImGui modal actions produced on the Vulkan render thread
	// and drained strictly on the CPU OnFrameBoundary() thread.
	enum class PendingModalActionKind : uint8_t
	{
		None = 0,
		CreatePublicRoom = 1,
		JoinRoomCode = 2,
		DirectConnectCode = 3,
		CloseModal = 4,
	};

	struct PendingModalAction
	{
		PendingModalActionKind kind = PendingModalActionKind::None;
		std::string code;
	};

	class PendingModalActionQueue
	{
	public:
		static constexpr size_t kMaxQueuedActions = 16u;

		void Enqueue(PendingModalActionKind kind, std::string code = {})
		{
			if (kind == PendingModalActionKind::None)
				return;
			std::lock_guard lk(m_mtx);
			if (m_actions.size() >= kMaxQueuedActions)
				m_actions.erase(m_actions.begin());
			m_actions.push_back(PendingModalAction{ kind, std::move(code) });
		}

		std::vector<PendingModalAction> Drain()
		{
			std::lock_guard lk(m_mtx);
			std::vector<PendingModalAction> out;
			out.swap(m_actions);
			return out;
		}

		void Clear()
		{
			std::lock_guard lk(m_mtx);
			m_actions.clear();
		}

		bool HasPending() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return !m_actions.empty();
		}

	private:
		mutable std::mutex m_mtx;
		std::vector<PendingModalAction> m_actions;
	};

	// Render-thread-safe snapshot of OnlineSession / Matchmaking UI status written only on CPU OnFrameBoundary().
	struct OnlineOverlayStatusSnapshot
	{
		bool wantsStatusStrip = false;
		std::string statusStripLine;
		bool inLiveRoom = false;
		std::string liveRoomCode;
		uint32_t liveRoomPlayers = 0u;
		uint32_t liveRoomMaxPlayers = 4u;
		uint32_t cardFillSoft = 0xD814171Fu;
		uint32_t cardBorder = 0xCC525C70u;
		uint32_t textPrimary = 0xFFFFFFFFu;
	};

	class OverlayStatusSnapshotStore
	{
	public:
		void Update(OnlineOverlayStatusSnapshot snap)
		{
			const bool wants = snap.wantsStatusStrip;
			{
				std::lock_guard lk(m_mtx);
				m_snap = std::move(snap);
			}
			m_wantsStatusStrip.store(wants, std::memory_order_release);
		}

		void Reset()
		{
			m_wantsStatusStrip.store(false, std::memory_order_release);
			std::lock_guard lk(m_mtx);
			m_snap = OnlineOverlayStatusSnapshot{};
		}

		bool WantsStatusStrip() const noexcept
		{
			return m_wantsStatusStrip.load(std::memory_order_acquire);
		}

		OnlineOverlayStatusSnapshot Read() const
		{
			std::lock_guard lk(m_mtx);
			return m_snap;
		}

	private:
		mutable std::mutex m_mtx;
		OnlineOverlayStatusSnapshot m_snap{};
		std::atomic<bool> m_wantsStatusStrip{ false };
	};

	// ---- Local / Offline Input Delay ("Match Online Delay", 0..6f, 0f default) ----
	// Exact parity with BrawlOnline's OfflineInputDelay:
	//   - Configurable 0..6f, default 0f when disabled.
	//   - Optional "Match Online Delay" mirrors the player's online fixed delay (or last
	//     online game's delay / Auto profile usual delay when on Auto).
	//   - Automatically drops to 0f with zero overhead whenever rollback or any online
	//     activity (search, connected session, online CSS/Room, replay playback) is active.
	struct OfflineDelayPolicyConfig
	{
		bool enabled = false;
		bool matchOnlineDelay = false;
		int explicitFrames = 0; // clamped to 0..6 when !matchOnlineDelay
	};

	struct OfflineDelayRuntimeState
	{
		bool rollbackActive = false;
		bool inOnlineSession = false;
		bool searching = false;
		bool inOnlineMenuOrRoom = false;
		bool replayPlayback = false;

		constexpr bool IsOnlineSuppressed() const noexcept
		{
			return rollbackActive || inOnlineSession || searching ||
			       inOnlineMenuOrRoom || replayPlayback;
		}
	};

	namespace detail
	{
		inline bool ParseOptionalBoolToken(std::string_view raw, bool& out) noexcept
		{
			const std::string s = TrimLowerAscii(raw);
			if (s == "1" || s == "true" || s == "yes" || s == "on" || s == "enabled")
			{
				out = true;
				return true;
			}
			if (s == "0" || s == "false" || s == "no" || s == "off" || s == "disabled" || s == "none")
			{
				out = false;
				return true;
			}
			return false;
		}
	} // namespace detail

	// Resolves offline input delay policy from launcher env vars and optional config overrides:
	//   - offlineDelayEnv: FORGLORY_OFFLINE_INPUT_DELAY (or SM4SHNET_OFFLINE_INPUT_DELAY):
	//       * "0".."6" -> explicit fixed frames (0 disables)
	//       * "match" / "match_online" / "match-online" / "auto" / "true" / "on" -> matchOnlineDelay=true
	//       * "off" / "false" / "none" -> disabled (0f)
	//   - matchOnlineEnv: FORGLORY_MATCH_OFFLINE_DELAY / FORGLORY_OFFLINE_MATCH_ONLINE_DELAY:
	//       * truthy -> matchOnlineDelay=true (unless an explicit >0 numeric offlineDelayEnv overrides)
	inline OfflineDelayPolicyConfig ResolveOfflineDelayPolicy(
		std::string_view offlineDelayEnv,
		std::string_view matchOnlineEnv,
		std::optional<int> configOfflineFrames = std::nullopt,
		std::optional<bool> configMatchOnline = std::nullopt) noexcept
	{
		OfflineDelayPolicyConfig cfg{};

		if (configMatchOnline.has_value() && *configMatchOnline)
		{
			cfg.enabled = true;
			cfg.matchOnlineDelay = true;
		}
		else if (configOfflineFrames.has_value())
		{
			const int f = std::clamp<int>(*configOfflineFrames, kMinInputDelayFrames, kMaxInputDelayFrames);
			cfg.explicitFrames = f;
			cfg.enabled = (f > 0);
			cfg.matchOnlineDelay = false;
		}

		bool matchFlag = false;
		if (detail::ParseOptionalBoolToken(matchOnlineEnv, matchFlag))
		{
			cfg.matchOnlineDelay = matchFlag;
			if (matchFlag)
				cfg.enabled = true;
			else if (cfg.explicitFrames <= 0)
				cfg.enabled = false;
		}

		const std::string raw = detail::TrimLowerAscii(offlineDelayEnv);
		if (!raw.empty())
		{
			int parsedFrames = 0;
			if (ParseClampedDelayFrames(raw, parsedFrames))
			{
				cfg.explicitFrames = parsedFrames;
				cfg.matchOnlineDelay = false;
				cfg.enabled = (parsedFrames > 0);
			}
			else if (raw == "match" || raw == "match_online" || raw == "match-online" ||
			         raw == "matchoffline" || raw == "auto" || raw == "true" || raw == "on" || raw == "yes")
			{
				cfg.enabled = true;
				cfg.matchOnlineDelay = true;
				cfg.explicitFrames = 0;
			}
			else if (raw == "off" || raw == "false" || raw == "no" || raw == "none" || raw == "disabled")
			{
				cfg.enabled = false;
				cfg.matchOnlineDelay = false;
				cfg.explicitFrames = 0;
			}
		}

		return cfg;
	}

	// Returns the online delay (0..6f) that offline practice matches when Match Online Delay is active:
	//   - Fixed mode: exact clamped online fixedFrames (0..6).
	//   - Auto mode: lastOnlineDelayFrames if known, else profile usual frames (Smooth -> 2f, Normal/Aggressive -> 1f).
	inline int ComputeMatchedOnlineDelayFrames(const DelayPolicyConfig& onlinePolicy,
	                                           std::optional<int> lastOnlineDelayFrames = std::nullopt) noexcept
	{
		if (onlinePolicy.mode == DelayMode::Fixed)
			return std::clamp<int>(onlinePolicy.fixedFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		if (lastOnlineDelayFrames.has_value())
			return std::clamp<int>(*lastOnlineDelayFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		return (onlinePolicy.profile == AutoDelayProfile::Smooth) ? 2 : 1;
	}

	// Computes live offline input delay frames (0..6).
	// Strictly returns 0 whenever disabled OR whenever any online / rollback / replay state is active.
	inline int ComputeEffectiveOfflineDelayFrames(const OfflineDelayPolicyConfig& offlinePolicy,
	                                              const DelayPolicyConfig& onlinePolicy,
	                                              std::optional<int> lastOnlineDelayFrames,
	                                              const OfflineDelayRuntimeState& runtime) noexcept
	{
		if (!offlinePolicy.enabled || runtime.IsOnlineSuppressed())
			return 0;

		if (offlinePolicy.matchOnlineDelay)
			return ComputeMatchedOnlineDelayFrames(onlinePolicy, lastOnlineDelayFrames);

		return std::clamp<int>(offlinePolicy.explicitFrames, kMinInputDelayFrames, kMaxInputDelayFrames);
	}

	// BrawlOnline-compatible input-delay.json payload classification (supports online delay,
	// offlineDelay alone, or both together without disturbing an active online match).
	struct InputDelayIpcDecision
	{
		bool valid = false;
		bool hasOnlineSetting = false;
		DelayPolicyConfig onlinePolicy{};
		bool hasOfflineSetting = false;
		OfflineDelayPolicyConfig offlinePolicy{};
	};

	inline InputDelayIpcDecision ParseInputDelayIpcValues(
		std::optional<int> rawInputDelaySetting,
		std::optional<int> rawOfflineDelayFrames,
		std::optional<bool> rawMatchOfflineDelay) noexcept
	{
		InputDelayIpcDecision out{};
		if (rawInputDelaySetting.has_value())
		{
			const int s = *rawInputDelaySetting;
			// BrawlOnline encoding: -3 -> Fixed 0f, -2 -> Auto Smooth, -1 -> Auto Aggressive,
			// 0 -> Auto Normal, 1..6 -> Fixed N frames (also clamp 7..9 -> 6f).
			if (s == -3)
			{
				out.hasOnlineSetting = true;
				out.onlinePolicy.mode = DelayMode::Fixed;
				out.onlinePolicy.fixedFrames = 0;
			}
			else if (s == -2)
			{
				out.hasOnlineSetting = true;
				out.onlinePolicy.mode = DelayMode::Auto;
				out.onlinePolicy.profile = AutoDelayProfile::Smooth;
			}
			else if (s == -1)
			{
				out.hasOnlineSetting = true;
				out.onlinePolicy.mode = DelayMode::Auto;
				out.onlinePolicy.profile = AutoDelayProfile::Aggressive;
			}
			else if (s == 0)
			{
				out.hasOnlineSetting = true;
				out.onlinePolicy.mode = DelayMode::Auto;
				out.onlinePolicy.profile = AutoDelayProfile::Normal;
			}
			else if (s >= 1 && s <= 9)
			{
				out.hasOnlineSetting = true;
				out.onlinePolicy.mode = DelayMode::Fixed;
				out.onlinePolicy.fixedFrames = std::clamp<int>(s, kMinInputDelayFrames, kMaxInputDelayFrames);
			}
			else
			{
				return out;
			}
		}

		if (rawMatchOfflineDelay.has_value())
		{
			out.hasOfflineSetting = true;
			out.offlinePolicy.enabled = *rawMatchOfflineDelay;
			out.offlinePolicy.matchOnlineDelay = *rawMatchOfflineDelay;
			out.offlinePolicy.explicitFrames = 0;
		}
		if (rawOfflineDelayFrames.has_value())
		{
			const int f = *rawOfflineDelayFrames;
			if (f < 0 || f > 9)
				return InputDelayIpcDecision{};
			const int clamped = std::clamp<int>(f, kMinInputDelayFrames, kMaxInputDelayFrames);
			out.hasOfflineSetting = true;
			out.offlinePolicy.enabled = (clamped > 0);
			out.offlinePolicy.matchOnlineDelay = false;
			out.offlinePolicy.explicitFrames = clamped;
		}

		out.valid = out.hasOnlineSetting || out.hasOfflineSetting;
		return out;
	}

	// Deterministic, zero-allocation local/offline input delay ring buffer.
	// - Exact fast-path zero overhead when delayFrames == 0 (single branch, returns sample untouched).
	// - Supports both exact frame-stepped advancement (TakeAtFrame) and BrawlOnline's monotonic
	//   nearest-neighbor timestamp lookup (TakeAtTick, preventing jitter frame-skip/double-emit).
	// - Resets cleanly on clock rewind (boot/savestate) or stale polling gap.
	template <typename T, size_t Capacity = 512u>
	class OfflineInputDelayRing
	{
	public:
		static_assert(Capacity >= 16u, "OfflineInputDelayRing capacity must cover >= 6 frames");

		struct TakeResult
		{
			T sample{};
			uint64_t sampleSeq = 0u;
			bool advanced = true;
		};

		TakeResult TakeAtTick(uint64_t nowTicks,
		                      uint32_t delayFrames,
		                      uint64_t ticksPerFrame,
		                      uint64_t staleTicks,
		                      const T& sample) noexcept
		{
			if (delayFrames == 0u || ticksPerFrame == 0u)
			{
				if (m_count != 0u)
					Clear();
				return TakeResult{ sample, ++m_seqGen, true };
			}

			const uint32_t clampedFrames =
				std::min<uint32_t>(delayFrames, static_cast<uint32_t>(kMaxInputDelayFrames));
			const uint64_t delayTicks = static_cast<uint64_t>(clampedFrames) * ticksPerFrame;

			if (m_count != 0u)
			{
				const uint64_t lastTicks = At(m_count - 1u).ticks;
				if (lastTicks > nowTicks || (staleTicks > 0u && (nowTicks - lastTicks) > staleTicks))
					Clear();
			}

			if (m_count == Capacity)
				PopOldest();

			const uint64_t seq = ++m_seqGen;
			At(m_count++) = Entry{ nowTicks, seq, sample };

			if (nowTicks >= delayTicks)
			{
				const uint64_t target = nowTicks - delayTicks;
				while (m_count > 1u && At(1u).ticks <= target)
					PopOldest();
				// Nearest-neighbor selection (BrawlOnline bug #638 fix):
				// if the next sample is strictly closer to `now - delay` than At(0),
				// advance to it monotonically so jitter never skips/doubles frames.
				if (m_count > 1u && At(0u).ticks <= target &&
				    (At(1u).ticks - target) < (target - At(0u).ticks))
				{
					PopOldest();
				}
			}

			const Entry& chosen = At(0u);
			const bool advanced = (!m_hasEmitted || chosen.seq != m_lastEmittedSeq);
			m_hasEmitted = true;
			m_lastEmittedSeq = chosen.seq;
			return TakeResult{ chosen.sample, chosen.seq, advanced };
		}

		TakeResult TakeAtFrame(uint64_t frameIndex, uint32_t delayFrames, const T& sample) noexcept
		{
			return TakeAtTick(frameIndex, delayFrames, 1ull, 30ull, sample);
		}

		void Clear() noexcept
		{
			m_head = 0u;
			m_count = 0u;
			m_hasEmitted = false;
			m_lastEmittedSeq = 0u;
		}

		size_t Count() const noexcept { return m_count; }

	private:
		struct Entry
		{
			uint64_t ticks = 0u;
			uint64_t seq = 0u;
			T sample{};
		};

		Entry& At(size_t idx) noexcept { return m_ring[(m_head + idx) % Capacity]; }
		const Entry& At(size_t idx) const noexcept { return m_ring[(m_head + idx) % Capacity]; }

		void PopOldest() noexcept
		{
			m_head = (m_head + 1u) % Capacity;
			--m_count;
		}

		std::array<Entry, Capacity> m_ring{};
		size_t m_head = 0u;
		size_t m_count = 0u;
		uint64_t m_seqGen = 0u;
		uint64_t m_lastEmittedSeq = 0u;
		bool m_hasEmitted = false;
	};

	struct OfflineDigitalAnalogSample
	{
		uint32_t hold = 0u;
		float lx = 0.0f;
		float ly = 0.0f;
		float rx = 0.0f;
		float ry = 0.0f;
	};

	struct OfflineGcPadSample
	{
		bool connected = false;
		uint16_t buttons = 0u;
		uint8_t stickX = 128u;
		uint8_t stickY = 128u;
		uint8_t cStickX = 128u;
		uint8_t cStickY = 128u;
		uint8_t triggerL = 0u;
		uint8_t triggerR = 0u;
	};

	// Zero-heap-allocation controller bank for offline input delay across VPAD (2), KPAD (4), and GC (4).
	// Preserves exact zero-overhead bypass when delayFrames == 0 and guarantees coherent VPAD/KPAD
	// edge-triggered (trig/release) masks when delayFrames > 0.
	class OfflineInputDelayControllerBank
	{
	public:
		// 60 Hz video field period in microseconds (16,667 us) and 500 ms stale reset threshold.
		static constexpr uint64_t kDefaultFramePeriodUs = 16667ull;
		static constexpr uint64_t kDefaultStaleGapUs = 500000ull;

		void ResetAll() noexcept
		{
			for (auto& ch : m_vpad)
				ch.Reset();
			for (auto& ch : m_kpad)
				ch.Reset();
			for (auto& p : m_gc)
				p.Clear();
		}

		bool ApplyVpad(int channel,
		               uint32_t delayFrames,
		               uint64_t nowUs,
		               uint32_t& hold,
		               uint32_t& trig,
		               uint32_t& release,
		               float& lx,
		               float& ly,
		               float& rx,
		               float& ry,
		               uint64_t framePeriodUs = kDefaultFramePeriodUs) noexcept
		{
			if (delayFrames == 0u || channel < 0 || channel >= static_cast<int>(m_vpad.size()))
			{
				if (channel >= 0 && channel < static_cast<int>(m_vpad.size()) && m_vpad[channel].ring.Count() != 0u)
					m_vpad[channel].Reset();
				return false;
			}
			return m_vpad[channel].Apply(delayFrames, nowUs, framePeriodUs, hold, trig, release, lx, ly, rx, ry);
		}

		bool ApplyKpad(int channel,
		               uint32_t delayFrames,
		               uint64_t nowUs,
		               uint32_t& hold,
		               uint32_t& trig,
		               uint32_t& release,
		               float& lx,
		               float& ly,
		               float& rx,
		               float& ry,
		               uint64_t framePeriodUs = kDefaultFramePeriodUs) noexcept
		{
			if (delayFrames == 0u || channel < 0 || channel >= static_cast<int>(m_kpad.size()))
			{
				if (channel >= 0 && channel < static_cast<int>(m_kpad.size()) && m_kpad[channel].ring.Count() != 0u)
					m_kpad[channel].Reset();
				return false;
			}
			return m_kpad[channel].Apply(delayFrames, nowUs, framePeriodUs, hold, trig, release, lx, ly, rx, ry);
		}

		bool ApplyGcPort(int port,
		                 uint32_t delayFrames,
		                 uint64_t nowUs,
		                 OfflineGcPadSample& pad,
		                 uint64_t framePeriodUs = kDefaultFramePeriodUs) noexcept
		{
			if (port < 0 || port >= static_cast<int>(m_gc.size()))
				return false;
			if (delayFrames == 0u || !pad.connected)
			{
				if (m_gc[port].Count() != 0u)
					m_gc[port].Clear();
				return false;
			}
			const auto res = m_gc[port].TakeAtTick(nowUs, delayFrames, framePeriodUs, kDefaultStaleGapUs, pad);
			pad = res.sample;
			pad.connected = true;
			return true;
		}

	private:
		struct ChannelDelayState
		{
			OfflineInputDelayRing<OfflineDigitalAnalogSample, 512u> ring{};
			uint32_t prevEmittedHold = 0u;
			bool hasPrevEmitted = false;

			void Reset() noexcept
			{
				ring.Clear();
				prevEmittedHold = 0u;
				hasPrevEmitted = false;
			}

			bool Apply(uint32_t delayFrames,
			           uint64_t nowUs,
			           uint64_t framePeriodUs,
			           uint32_t& hold,
			           uint32_t& trig,
			           uint32_t& release,
			           float& lx,
			           float& ly,
			           float& rx,
			           float& ry) noexcept
			{
				const OfflineDigitalAnalogSample live{ hold, lx, ly, rx, ry };
				const auto res = ring.TakeAtTick(nowUs, delayFrames, framePeriodUs, kDefaultStaleGapUs, live);
				hold = res.sample.hold;
				lx = res.sample.lx;
				ly = res.sample.ly;
				rx = res.sample.rx;
				ry = res.sample.ry;
				if (!res.advanced)
				{
					trig = 0u;
					release = 0u;
				}
				else
				{
					const uint32_t prev = hasPrevEmitted ? prevEmittedHold : 0u;
					trig = hold & ~prev;
					release = prev & ~hold;
					prevEmittedHold = hold;
					hasPrevEmitted = true;
				}
				return true;
			}
		};

		std::array<ChannelDelayState, 2> m_vpad{};
		std::array<ChannelDelayState, 4> m_kpad{};
		std::array<OfflineInputDelayRing<OfflineGcPadSample, 512u>, 4> m_gc{};
	};

	// ---- BrawlOnline-Aligned 2v2 Teams Room Stage Banning Plumbing ----
	// Resolves deterministic Team Red (side 0) vs Team Blue (side 1) captains & observer roles
	// from any 4-player 2v2 room seat layout, plus a 18-byte little-endian "S4T2" sync codec
	// so all 4 players (both captains + both non-captain teammates) stay 100% synced.
	struct Teams2v2SeatInput
	{
		bool active = false;
		uint8_t team = 0xFFu; // 0=Red, 1=Blue, 2=Green
	};

	enum class Teams2v2Role : uint8_t
	{
		None = 0,
		CaptainActiveTurn = 1,  // Active side's captain: may submit strikes/bans/picks now
		CaptainWaitingTurn = 2, // Other side's captain: waiting for opponent captain
		ObserverTeammate = 3,   // Non-captain teammate observing own captain (or opponent)
		ObserverOpponent = 4,   // Non-captain on opposing team observing live state
	};

	struct Teams2v2StageStrikePlan
	{
		bool valid = false;
		bool allowTeammateSharedPress = false; // false = Team Captain authority; true = BrawlOnline shared-press
		std::array<uint8_t, 2> teamColor{ 0u, 1u };
		std::array<uint8_t, 2> captainSlot{ 0u, 1u };
		std::array<std::array<uint8_t, 2>, 2> memberSlots{ { { 0u, 2u }, { 1u, 3u } } };
		std::array<uint8_t, 4> sideOfSlot{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };

		int SideOfSlot(int slot) const noexcept
		{
			if (!valid || slot < 0 || slot >= 4)
				return -1;
			const uint8_t s = sideOfSlot[static_cast<size_t>(slot)];
			return (s < 2u) ? static_cast<int>(s) : -1;
		}

		bool IsCaptain(int slot) const noexcept
		{
			const int side = SideOfSlot(slot);
			return side >= 0 && captainSlot[static_cast<size_t>(side)] == static_cast<uint8_t>(slot);
		}

		uint8_t CaptainSlotForSide(uint8_t side) const noexcept
		{
			return (valid && side < 2u) ? captainSlot[side] : 0xFFu;
		}

		int PartnerSlotOf(int slot) const noexcept
		{
			const int side = SideOfSlot(slot);
			if (side < 0)
				return -1;
			const auto& members = memberSlots[static_cast<size_t>(side)];
			if (members[0] == static_cast<uint8_t>(slot))
				return static_cast<int>(members[1]);
			if (members[1] == static_cast<uint8_t>(slot))
				return static_cast<int>(members[0]);
			return -1;
		}

		bool CanSlotActForSide(int slot, uint8_t activeTurnSide) const noexcept
		{
			if (!valid || activeTurnSide >= 2u)
				return false;
			const int side = SideOfSlot(slot);
			if (side != static_cast<int>(activeTurnSide))
				return false;
			if (allowTeammateSharedPress)
				return true;
			return captainSlot[activeTurnSide] == static_cast<uint8_t>(slot);
		}

		Teams2v2Role RoleForSlot(int slot, uint8_t activeTurnSide) const noexcept
		{
			if (!valid || activeTurnSide >= 2u)
				return Teams2v2Role::None;
			const int side = SideOfSlot(slot);
			if (side < 0)
				return Teams2v2Role::None;
			const bool isMySide = (side == static_cast<int>(activeTurnSide));
			if (CanSlotActForSide(slot, activeTurnSide))
				return Teams2v2Role::CaptainActiveTurn;
			if (IsCaptain(slot))
				return Teams2v2Role::CaptainWaitingTurn;
			return isMySide ? Teams2v2Role::ObserverTeammate : Teams2v2Role::ObserverOpponent;
		}

		uint8_t TeamMaskForSide(uint8_t side) const noexcept
		{
			if (!valid || side >= 2u)
				return 0u;
			uint8_t mask = 0u;
			for (uint8_t s : memberSlots[side])
			{
				if (s < 4u)
					mask |= static_cast<uint8_t>(1u << s);
			}
			return mask;
		}

		const char* TeamLabelForSide(uint8_t side) const noexcept
		{
			if (!valid || side >= 2u)
				return (side == 1u) ? "Team Blue" : "Team Red";
			switch (teamColor[side])
			{
			case 0u:  return "Team Red";
			case 1u:  return "Team Blue";
			case 2u:  return "Team Green";
			default:  return (side == 1u) ? "Team Blue" : "Team Red";
			}
		}

		std::string FormatStatusPrompt(int localSlot,
		                               uint8_t activeTurnSide,
		                               bool isBan,
		                               bool isPick,
		                               uint8_t count) const
		{
			if (!valid || activeTurnSide >= 2u)
				return "Stage Select";
			const char* teamLabel = TeamLabelForSide(activeTurnSide);
			const Teams2v2Role role = RoleForSlot(localSlot, activeTurnSide);
			const char* verb = isPick ? "Pick stage" : (isBan ? "Ban" : "Strike");
			if (role == Teams2v2Role::CaptainActiveTurn)
			{
				if (isPick)
					return std::string(teamLabel) + " Captain: Pick stage";
				return std::string(teamLabel) + " Captain: " + verb + " " + std::to_string(count);
			}
			if (isPick)
				return std::string("Waiting for ") + teamLabel + " Captain to pick";
			return std::string("Waiting for ") + teamLabel + " Captain to " +
			       (isBan ? "ban " : "strike ") + std::to_string(count);
		}
	};

	// Builds a deterministic 2v2 Teams stage-strike plan when exact 4 seats form 2 teams of 2.
	// Side 0 is always the team containing the lowest active slot (or Team Red when Red/Blue exist
	// with equal priority; lowest slot tie-break matches BrawlOnline SetTicket::members).
	inline Teams2v2StageStrikePlan ResolveTeams2v2StageStrikePlan(
		const std::array<Teams2v2SeatInput, 4>& seats,
		std::array<uint8_t, 2> explicitCaptainSlots = { 0xFFu, 0xFFu },
		bool allowTeammateSharedPress = false) noexcept
	{
		Teams2v2StageStrikePlan plan{};
		std::array<std::vector<uint8_t>, 3> colorMembers{};
		size_t activeCount = 0u;
		for (uint8_t slot = 0u; slot < 4u; ++slot)
		{
			if (!seats[slot].active)
				continue;
			if (seats[slot].team >= 3u)
				return plan;
			++activeCount;
			colorMembers[seats[slot].team].push_back(slot);
		}
		if (activeCount != 4u)
			return plan;

		std::array<uint8_t, 2> activeColors{ 0xFFu, 0xFFu };
		size_t foundColors = 0u;
		for (uint8_t c = 0u; c < 3u; ++c)
		{
			if (colorMembers[c].empty())
				continue;
			if (colorMembers[c].size() != 2u || foundColors >= 2u)
				return plan;
			activeColors[foundColors++] = c;
		}
		if (foundColors != 2u)
			return plan;

		// Order sides canonically: prefer Team Red (color 0) as Side 0 when Red & Blue play;
		// otherwise order by lowest member slot (BrawlOnline SetTicket rule).
		uint8_t side0Color = activeColors[0];
		uint8_t side1Color = activeColors[1];
		if (!(side0Color == 0u && side1Color == 1u))
		{
			if (colorMembers[side1Color][0] < colorMembers[side0Color][0])
				std::swap(side0Color, side1Color);
		}

		plan.valid = true;
		plan.allowTeammateSharedPress = allowTeammateSharedPress;
		plan.teamColor = { side0Color, side1Color };
		plan.memberSlots[0] = { colorMembers[side0Color][0], colorMembers[side0Color][1] };
		plan.memberSlots[1] = { colorMembers[side1Color][0], colorMembers[side1Color][1] };
		for (uint8_t side = 0u; side < 2u; ++side)
		{
			const uint8_t m0 = plan.memberSlots[side][0];
			const uint8_t m1 = plan.memberSlots[side][1];
			plan.sideOfSlot[m0] = side;
			plan.sideOfSlot[m1] = side;
			const uint8_t reqCap = explicitCaptainSlots[side];
			plan.captainSlot[side] = (reqCap == m0 || reqCap == m1) ? reqCap : m0;
		}
		return plan;
	}

	// Compact 18-byte little-endian network sync packet ("S4T2") forwarded over
	// GameSetupAction (kStageStrike / kStageBan / kStagePick) so all 4 players in a
	// 2v2 Teams Room stay 100% synced on captain strikes, bans, picks, and decisions.
	inline constexpr size_t kTeams2v2StageSyncPacketBytes = 18u;
	inline constexpr uint8_t kTeams2v2SyncFlagIs2v2 = 1u << 0;
	inline constexpr uint8_t kTeams2v2SyncFlagIsOmega = 1u << 1;
	inline constexpr uint8_t kTeams2v2SyncFlagIsPick = 1u << 2;
	inline constexpr uint8_t kTeams2v2SyncFlagIsDecision = 1u << 3;
	inline constexpr uint8_t kTeams2v2SyncFlagIsBan = 1u << 4;

	struct Teams2v2StageSyncPacket
	{
		uint8_t version = 1u;
		uint8_t flags = kTeams2v2SyncFlagIs2v2;
		uint8_t gameNumber = 1u;
		uint8_t stepIndex = 0u;
		uint8_t actorSlot = 0u;   // 0..3
		uint8_t actorSide = 0u;   // 0=Side0/Red, 1=Side1/Blue
		uint16_t stageId = 0xFFFFu;
		std::array<uint8_t, 2> captainSlots{ 0u, 1u };
		std::array<uint8_t, 2> teamMasks{ 0x05u, 0x0Au };
		uint16_t actionSequence = 0u;
	};

	inline bool EncodeTeams2v2StageSyncPacket(const Teams2v2StageSyncPacket& pkt,
	                                          std::array<uint8_t, kTeams2v2StageSyncPacketBytes>& out) noexcept
	{
		if (pkt.version != 1u || pkt.actorSlot >= 4u || pkt.actorSide >= 2u ||
		    pkt.captainSlots[0] >= 4u || pkt.captainSlots[1] >= 4u)
		{
			return false;
		}
		out[0] = 'S';
		out[1] = '4';
		out[2] = 'T';
		out[3] = '2';
		out[4] = pkt.version;
		out[5] = pkt.flags;
		out[6] = pkt.gameNumber;
		out[7] = pkt.stepIndex;
		out[8] = pkt.actorSlot;
		out[9] = pkt.actorSide;
		out[10] = static_cast<uint8_t>(pkt.stageId & 0xFFu);
		out[11] = static_cast<uint8_t>((pkt.stageId >> 8u) & 0xFFu);
		out[12] = pkt.captainSlots[0];
		out[13] = pkt.captainSlots[1];
		out[14] = pkt.teamMasks[0];
		out[15] = pkt.teamMasks[1];
		out[16] = static_cast<uint8_t>(pkt.actionSequence & 0xFFu);
		out[17] = static_cast<uint8_t>((pkt.actionSequence >> 8u) & 0xFFu);
		return true;
	}

	inline bool DecodeTeams2v2StageSyncPacket(const uint8_t* data,
	                                          size_t len,
	                                          Teams2v2StageSyncPacket& out) noexcept
	{
		if (!data || len < kTeams2v2StageSyncPacketBytes)
			return false;
		if (data[0] != 'S' || data[1] != '4' || data[2] != 'T' || data[3] != '2')
			return false;
		if (data[4] != 1u)
			return false;
		if (data[8] >= 4u || data[9] >= 2u || data[12] >= 4u || data[13] >= 4u)
			return false;
		out = Teams2v2StageSyncPacket{};
		out.version = data[4];
		out.flags = data[5];
		out.gameNumber = data[6];
		out.stepIndex = data[7];
		out.actorSlot = data[8];
		out.actorSide = data[9];
		out.stageId = static_cast<uint16_t>(data[10]) | (static_cast<uint16_t>(data[11]) << 8u);
		out.captainSlots[0] = data[12];
		out.captainSlots[1] = data[13];
		out.teamMasks[0] = data[14];
		out.teamMasks[1] = data[15];
		out.actionSequence = static_cast<uint16_t>(data[16]) | (static_cast<uint16_t>(data[17]) << 8u);
		return true;
	}
} // namespace ForGloryOnline
