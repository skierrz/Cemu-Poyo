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
	inline constexpr const char* kDefaultClientVersion = "0.3.17-cemu-poyo";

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

	// Minimum live-match jitter headroom (ms) assumed when a short idle pre-match probe
	// reads artificially quiet (e.g. 0.5-1.5 ms before 60 FPS gameplay begins, #616).
	// Contributes at most 2 * 3.0 = 6.0 ms effective RTT margin on low-jitter probes and
	// zero extra penalty once real measured or retained jitter is >= 3.0 ms.
	inline constexpr float kMinLiveJitterHeadroomMs = 3.0f;

	inline float ComputeEffectiveRttMs(float rttMs, float jitterMs) noexcept
	{
		if (!(rttMs > 0.0f) || !std::isfinite(rttMs))
			return 0.0f;
		const float safeJitter = (std::isfinite(jitterMs) && jitterMs > 0.0f)
			? std::clamp(jitterMs, 0.0f, 150.0f)
			: 0.0f;
		const float headroomJitter = std::max(safeJitter, kMinLiveJitterHeadroomMs);
		return rttMs + 2.0f * headroomJitter;
	}

	// Pure, unit-testable local input delay selector (0..6f).
	// - Fixed mode: clamped fixedFrames (0..6).
	// - Auto mode: ping + 2x max(jitter, kMinLiveJitterHeadroomMs) P95 curves when peer
	//   rttMs > 0, calibrated to 59.941 FPS frame physics (1 RTT-frame = 33.37 ms, 2f-deep
	//   rollback onset at (delay + 0.5) * 33.37 ms -> ~50 / 83 / 117 / 150 / 184 ms).
	//   Normal steps cleanly by 35 ms (<50 / <85 / <120 / <155 / <190 ms):
	//   - Clean LAN / low-ping regional (<44 ms RTT, e.g. 15-35 ms + low jitter) stays 1f.
	//   - Borderline 44-78 ms links (e.g. 47 ms + 0.8 ms pre-match probe) select 2f instead
	//     of suffering ~24% rollbacks at 1f when live in-match jitter rises.
	//   - 79-113 ms links (e.g. 91 ms RTT) select 3f instead of 25-48% rollbacks / 2f-deep
	//     spikes at 2f.
	//   - Profiles maintain strict ordering (1 <= Aggressive <= Normal <= Smooth <= 6) with
	//     adjacent spread <= 1f everywhere.
	//   Falls back cleanly to clamped mmDefaultDelay when RTT is unknown (<= 0 or non-finite).
	inline int ComputeEffectiveLocalDelay(DelayMode mode,
	                                      AutoDelayProfile profile,
	                                      int fixedFrames,
	                                      float rttMs,
	                                      float jitterMs,
	                                      int mmDefaultDelay,
	                                      int numPlayers = 2) noexcept
	{
		if (mode == DelayMode::Fixed)
			return std::clamp<int>(fixedFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		if (!(rttMs > 0.0f) || !std::isfinite(rttMs))
			return std::clamp<int>(mmDefaultDelay, kMinInputDelayFrames, kMaxInputDelayFrames);

		const float effRttMs = ComputeEffectiveRttMs(rttMs, jitterMs);

		int delay = 2;
		switch (profile)
		{
		case AutoDelayProfile::Aggressive:
			if (effRttMs < 66.0f)        delay = 1;
			else if (effRttMs < 105.0f)  delay = 2;
			else if (effRttMs < 145.0f)  delay = 3;
			else if (effRttMs < 185.0f)  delay = 4;
			else if (effRttMs < 225.0f)  delay = 5;
			else                         delay = 6;
			if (numPlayers >= 3 && delay == 1 && effRttMs >= 45.0f)
				delay = 2;
			return delay;
		case AutoDelayProfile::Smooth:
			if (effRttMs < 35.0f)        return 1;
			if (effRttMs < 70.0f)        return 2;
			if (effRttMs < 105.0f)       return 3;
			if (effRttMs < 140.0f)       return 4;
			if (effRttMs < 175.0f)       return 5;
			return 6;
		case AutoDelayProfile::Normal:
		default:
			if (effRttMs < 50.0f)        delay = 1;
			else if (effRttMs < 85.0f)   delay = 2;
			else if (effRttMs < 120.0f)  delay = 3;
			else if (effRttMs < 155.0f)  delay = 4;
			else if (effRttMs < 190.0f)  delay = 5;
			else                         delay = 6;
			// 3P/4P WAN meshes amplify asymmetric 1f vs 2f rollback thrashing (3 simultaneous
			// peer links); keep true <29ms LAN (<35ms effRtt) at 1f while stepping >=35ms
			// multi-peer WAN to 2f.
			if (numPlayers >= 3 && delay == 1 && effRttMs >= 35.0f)
				delay = 2;
			return delay;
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
		static constexpr float kMaxRetainedJitterMs = 40.0f;
		static constexpr float kMaxProbeJitterMs = 20.0f;
		static constexpr float kSteadyJitterEwmaAlpha = 0.15f;
		static constexpr float kSteadyJitterSampleClampMs = 45.0f;
		static constexpr int32_t kMinHealthyFramesForQualityRecord = 300; // 5s at 60 fps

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

		static float UpdateSteadyJitterEwma(float curEwmaMs, float sampleJitterMs, uint32_t& sampleCount) noexcept
		{
			const float s = SanitizeJitter(sampleJitterMs);
			if (!(s > 0.0f))
				return curEwmaMs;
			const float clamped = std::min(s, kSteadyJitterSampleClampMs);
			if (sampleCount == 0u || !(curEwmaMs > 0.0f) || !std::isfinite(curEwmaMs))
			{
				sampleCount = 1u;
				return clamped;
			}
			++sampleCount;
			return curEwmaMs + kSteadyJitterEwmaAlpha * (clamped - curEwmaMs);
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

		// Called once per completed healthy match (or stay-paired reset) with sustained match RTT
		// and jitter: fast-attack on real sustained jitter, bounded at kMaxRetainedJitterMs so a
		// transient stall or timeout can never latch players into 5-6f delay across rematches,
		// with smooth 0.65x decay per clean game.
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

			const float obsJit = std::min(
				std::max(SanitizeJitter(endJitterMs), SanitizeJitter(peakJitterMs)),
				kMaxRetainedJitterMs);
			if (obsJit > 0.0f)
			{
				if (obsJit >= retainedJitterMs)
					retainedJitterMs = obsJit;
				else
					retainedJitterMs = std::max(obsJit, retainedJitterMs * kMatchJitterDecayFactor);
			}
			++matchCount;
		}

		// Guarded match completion observer: skips history mutation when a match ended via peer
		// disconnect, desync, or short abort (< 5s), preventing timeout jitter bursts (e.g. 130ms
		// during disconnect) from poisoning subsequent games with inflated auto-delay.
		bool ObserveCompletedMatch(float rttMs,
		                           float endJitterMs,
		                           float steadyJitterMs,
		                           int32_t framesSimulated,
		                           bool peerDisconnected,
		                           uint32_t desyncCount) noexcept
		{
			if (peerDisconnected || desyncCount > 0u || framesSimulated < kMinHealthyFramesForQualityRecord)
				return false;
			const float robustJit = (steadyJitterMs > 0.0f && std::isfinite(steadyJitterMs))
				? steadyJitterMs
				: endJitterMs;
			ObserveMatch(rttMs, robustJit, robustJit);
			return true;
		}

		// Called on short pre-match probes (2-5 samples before Frame 0): NEVER erases or
		// decays retained jitter/RTT! Caps short probe jitter at kMaxProbeJitterMs (20ms) so
		// BattleScene-load CPU/shader stutter (#309) cannot launch a clean direct link at 5f
		// or poison retainedJitterMs to 40ms across rematches, while sustained match jitter
		// observed via ObserveMatch still retains up to kMaxRetainedJitterMs (40ms).
		PeerLinkQualityEstimate ObserveProbe(float probeRttMs, float probeJitterMs) noexcept
		{
			const float r = SanitizeRtt(probeRttMs);
			const float j = SanitizeJitter(probeJitterMs);

			if (r > 0.0f)
			{
				if (!(ewmaRttMs > 0.0f) || r <= ewmaRttMs * kRouteUpgradeDropRatio)
					ewmaRttMs = r;
			}
			const float effProbeJit = std::min(j, kMaxProbeJitterMs);
			if (effProbeJit > retainedJitterMs)
				retainedJitterMs = effProbeJit;

			return ResolveEffective(r, effProbeJit);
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

	inline bool IsRankedQueueToken(std::string_view raw) noexcept
	{
		std::string s = detail::TrimLowerAscii(raw);
		if (s.empty())
			return false;
		if (s.size() > 7u && (s.compare(s.size() - 7u, 7u, "-paired") == 0 ||
		                      s.compare(s.size() - 7u, 7u, "_paired") == 0))
		{
			s.resize(s.size() - 7u);
		}
		return s == "ranked" || s == "ranked_1v1" || s == "ranked-1v1" || s == "ranked1v1" ||
		       s == "ranked_2v2" || s == "ranked-2v2" || s == "ranked2v2" ||
		       s == "ranked_twos" || s == "ranked-twos" || s == "rankedtwos" ||
		       s == "ranked_teams" || s == "ranked-teams";
	}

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
		if (s == "ranked" || s == "ranked_1v1" || s == "ranked-1v1" || s == "ranked1v1")
		{
			canonicalQueueOut = "ranked";
			return true;
		}
		if (s == "ranked_2v2" || s == "ranked-2v2" || s == "ranked2v2" ||
		    s == "ranked_twos" || s == "ranked-twos" || s == "rankedtwos" ||
		    s == "ranked_teams" || s == "ranked-teams")
		{
			canonicalQueueOut = "ranked_2v2";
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

	inline std::string FormatCanonicalHex16Lower(uint64_t value)
	{
		static constexpr char kHex[] = "0123456789abcdef";
		std::string out(16u, '0');
		for (int i = 15; i >= 0; --i)
		{
			out[static_cast<size_t>(i)] = kHex[value & 0xFu];
			value >>= 4u;
		}
		return out;
	}

	inline bool IsValidUuid36(std::string_view raw) noexcept
	{
		if (raw.size() != 36u)
			return false;
		for (size_t i = 0u; i < 36u; ++i)
		{
			const char c = raw[i];
			if (i == 8u || i == 13u || i == 18u || i == 23u)
			{
				if (c != '-')
					return false;
			}
			else
			{
				const bool isHex = (c >= '0' && c <= '9') ||
				                   (c >= 'a' && c <= 'f') ||
				                   (c >= 'A' && c <= 'F');
				if (!isHex)
					return false;
			}
		}
		return true;
	}

	// Resolve canonical "m-{match_id}-{session_seed:016x}" for public Unranked 1v1 and 2v2 Doubles
	// POST /v1/ranked/report-game requests so accounts hits mm_matches.match_id directly by primary key.
	inline std::string ResolveCanonicalPublicMatchId(std::string_view handoverMatchId,
	                                                 bool hasStoredAssignment,
	                                                 uint32_t storedMatchId,
	                                                 std::string_view storedCanonicalMatchId,
	                                                 uint64_t storedSessionSeed)
	{
		const std::string ho = detail::TrimAsciiCopy(handoverMatchId);
		const std::string canon = detail::TrimAsciiCopy(storedCanonicalMatchId);
		const bool matchesStoredNumeric = (storedMatchId != 0u && ho == std::to_string(storedMatchId));
		if (hasStoredAssignment && !canon.empty())
		{
			if (ho.empty() || ho == canon || matchesStoredNumeric)
				return canon;
		}
		if (hasStoredAssignment && storedMatchId != 0u && storedSessionSeed != 0ull)
		{
			if (ho.empty() || matchesStoredNumeric)
				return "m-" + std::to_string(storedMatchId) + "-" + FormatCanonicalHex16Lower(storedSessionSeed);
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
		// True ONLY during an active offline match (MeleeScene / TrainingScene / inMelee != 0).
		// Menus and CSS keep inOfflineMatch == false so offline delay never adds menu latency.
		bool inOfflineMatch = false;

		constexpr bool IsOnlineSuppressed() const noexcept
		{
			return rollbackActive || inOnlineSession || searching ||
			       inOnlineMenuOrRoom || replayPlayback;
		}

		constexpr bool AllowsOfflineDelay() const noexcept
		{
			return inOfflineMatch && !IsOnlineSuppressed();
		}
	};

	// Returns true ONLY for active offline gameplay match scenes where Smash4LoopTop is active
	// (Local Smash MeleeScene / Offline TrainingScene), never Menus, Title, or CSS.
	inline constexpr bool IsOfflineMatchGameplayScene(std::string_view sceneName) noexcept
	{
		return sceneName == "MeleeScene" ||
		       sceneName == "TrainingScene" ||
		       sceneName == "MeleeTrainingScene";
	}

	// Usual online delay for each Auto profile when no prior online match has been recorded
	// (exact BrawlOnline input_delay.ts profileUsualFrames parity: 1f Aggressive/Normal, 2f Smooth).
	inline constexpr int ProfileUsualDelayFrames(AutoDelayProfile profile) noexcept
	{
		switch (profile)
		{
		case AutoDelayProfile::Smooth:     return 2;
		case AutoDelayProfile::Aggressive: return 1;
		case AutoDelayProfile::Normal:
		default:                           return 1;
		}
	}

	// BrawlOnline Rooms.cpp:1200 game-status.json inputDelay.current contract:
	// returns std::nullopt (emitted as JSON null) whenever NO online rollback match is active,
	// and clamped integer 0..6 ONLY during an active online rollback match.
	inline std::optional<int> ResolveReportedOnlineInputDelayForStatus(
		bool onlineRollbackMatchActive,
		int transportInputDelay) noexcept
	{
		if (!onlineRollbackMatchActive)
			return std::nullopt;
		return std::clamp<int>(transportInputDelay, kMinInputDelayFrames, kMaxInputDelayFrames);
	}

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
				if (parsedFrames > 0 || !matchFlag)
				{
					cfg.matchOnlineDelay = false;
					cfg.enabled = (parsedFrames > 0);
				}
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
	//   - Auto mode: lastOnlineDelayFrames if known, else ProfileUsualDelayFrames (1f Aggressive/Normal, 2f Smooth).
	inline int ComputeMatchedOnlineDelayFrames(const DelayPolicyConfig& onlinePolicy,
	                                           std::optional<int> lastOnlineDelayFrames = std::nullopt) noexcept
	{
		if (onlinePolicy.mode == DelayMode::Fixed)
			return std::clamp<int>(onlinePolicy.fixedFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		if (lastOnlineDelayFrames.has_value())
			return std::clamp<int>(*lastOnlineDelayFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		return ProfileUsualDelayFrames(onlinePolicy.profile);
	}

	// Computes live offline input delay frames (0..6).
	// Strictly returns 0 whenever disabled, outside an active offline match (Menus/CSS),
	// OR whenever any online / rollback / replay state is active.
	inline int ComputeEffectiveOfflineDelayFrames(const OfflineDelayPolicyConfig& offlinePolicy,
	                                              const DelayPolicyConfig& onlinePolicy,
	                                              std::optional<int> lastOnlineDelayFrames,
	                                              const OfflineDelayRuntimeState& runtime) noexcept
	{
		if (!offlinePolicy.enabled || !runtime.AllowsOfflineDelay())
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

	// Compact per-guest-frame GC sub-frame burst packet (oldest -> newest, up to 16 USB samples).
	// Preserves 1000 Hz 1-ms tap/release edges (accumTrig/accumRel) across guest-frame delay.
	struct OfflineGcFramePacket
	{
		static constexpr size_t kMaxSamples = 16u;
		bool connected = false;
		uint8_t count = 0u; // 1..kMaxSamples when connected
		std::array<OfflineGcPadSample, kMaxSamples> samples{};

		static OfflineGcFramePacket FromSingle(const OfflineGcPadSample& s) noexcept
		{
			OfflineGcFramePacket pkt{};
			pkt.connected = s.connected;
			if (s.connected)
			{
				pkt.count = 1u;
				pkt.samples[0] = s;
			}
			return pkt;
		}

		OfflineGcPadSample FinalSample() const noexcept
		{
			if (!connected || count == 0u)
				return OfflineGcPadSample{};
			const size_t idx = std::min<size_t>(static_cast<size_t>(count), kMaxSamples) - 1u;
			return samples[idx];
		}

		OfflineGcFramePacket SteadyTailPacket() const noexcept
		{
			if (!connected || count == 0u)
				return OfflineGcFramePacket{};
			return FromSingle(FinalSample());
		}
	};

	// Deterministic, zero-allocation guest-frame-stepped offline input delay ring (16 slots).
	// - Keyed strictly by monotonic guestFrame (incremented once per guest frame at 59.94/60 Hz).
	// - Zero wall-clock dependence (0.00 ms drift at 59.94 Hz, immune to shader-compile hitches).
	// - Idempotent across multiple polls within the same guestFrame (no double-push, no double-edge).
	// - Resets cleanly on frame rewind or stale gap (> kMaxFrameGap frames).
	template <typename T, size_t Slots = 16u>
	class OfflineGuestFrameDelayRing
	{
	public:
		static_assert((Slots & (Slots - 1u)) == 0u && Slots >= 16u,
			"OfflineGuestFrameDelayRing Slots must be power-of-2 >= 16");
		static constexpr uint64_t kMaxFrameGap = 30ull;

		struct TakeResult
		{
			T sample{};
			uint64_t emitFrame = 0u;
			bool advanced = true;
		};

		void Clear() noexcept
		{
			m_hasFrame = false;
			m_hasEmitted = false;
			m_firstFrame = 0u;
			m_lastPushedFrame = 0u;
			m_lastEmittedFrame = 0u;
			m_lastEmitted = T{};
		}

		bool HasState() const noexcept { return m_hasFrame; }
		uint64_t LastPushedFrame() const noexcept { return m_lastPushedFrame; }

		// Pushes liveSample at guestFrame (idempotently when guestFrame == m_lastPushedFrame;
		// optionally upgrading the stored slot in-place when upgradeSameFrameSlot is true, e.g.
		// when HPADRead's 16-sample 1000 Hz burst replaces a provisional 125 Hz TickFunction poll)
		// and returns the delayed sample from (guestFrame - delayFrames).
		template <typename GapHoldFn>
		TakeResult TakeAtGuestFrame(uint64_t guestFrame,
		                            uint32_t delayFrames,
		                            const T& liveSample,
		                            GapHoldFn&& makeGapHold,
		                            bool upgradeSameFrameSlot = false) noexcept
		{
			if (delayFrames == 0u)
			{
				if (m_hasFrame)
					Clear();
				return TakeResult{ liveSample, guestFrame, true };
			}

			const uint32_t d = std::min<uint32_t>(delayFrames, static_cast<uint32_t>(kMaxInputDelayFrames));

			if (m_hasFrame &&
			    (guestFrame < m_lastPushedFrame || (guestFrame - m_lastPushedFrame) > kMaxFrameGap))
			{
				Clear();
			}

			if (m_hasFrame && guestFrame == m_lastPushedFrame)
			{
				if (upgradeSameFrameSlot)
				{
					m_ring[guestFrame & (Slots - 1u)] = liveSample;
					if (m_lastEmittedFrame == guestFrame)
						m_lastEmitted = liveSample;
				}
				return TakeResult{ m_lastEmitted, m_lastEmittedFrame, false };
			}

			if (!m_hasFrame)
			{
				m_hasFrame = true;
				m_firstFrame = guestFrame;
				m_ring[guestFrame & (Slots - 1u)] = liveSample;
			}
			else
			{
				if (guestFrame > m_lastPushedFrame + 1ull)
				{
					const T gapVal = makeGapHold(m_ring[m_lastPushedFrame & (Slots - 1u)]);
					for (uint64_t f = m_lastPushedFrame + 1ull; f < guestFrame; ++f)
						m_ring[f & (Slots - 1u)] = gapVal;
				}
				m_ring[guestFrame & (Slots - 1u)] = liveSample;
			}
			m_lastPushedFrame = guestFrame;

			uint64_t emitFrame = ((guestFrame - m_firstFrame) >= static_cast<uint64_t>(d))
				? (guestFrame - static_cast<uint64_t>(d))
				: m_firstFrame;
			if (m_hasEmitted && emitFrame < m_lastEmittedFrame)
				emitFrame = m_lastEmittedFrame;

			const bool advanced = (!m_hasEmitted || emitFrame != m_lastEmittedFrame);
			m_hasEmitted = true;
			m_lastEmittedFrame = emitFrame;
			m_lastEmitted = m_ring[emitFrame & (Slots - 1u)];
			return TakeResult{ m_lastEmitted, emitFrame, advanced };
		}

		// Returns the delayed sample currently pinned for guestFrame (used when a provisional poll
		// preceded the first HPADRead burst on this guestFrame and HPADRead now needs the full burst).
		const T& CurrentEmitted() const noexcept { return m_lastEmitted; }
		uint64_t CurrentEmittedFrame() const noexcept { return m_lastEmittedFrame; }

	private:
		std::array<T, Slots> m_ring{};
		bool m_hasFrame = false;
		bool m_hasEmitted = false;
		uint64_t m_firstFrame = 0u;
		uint64_t m_lastPushedFrame = 0u;
		uint64_t m_lastEmittedFrame = 0u;
		T m_lastEmitted{};
	};

	// Zero-heap-allocation guest-frame-stepped controller bank for offline input delay across
	// VPAD (2), KPAD (4), and GC (4).
	// - Preserves exact zero-overhead bypass when delayFrames == 0.
	// - Strictly guest-frame-stepped (zero SteadyNowUs / 16667 us wall-clock beat at 59.94 Hz).
	// - Idempotent across repeated VPAD/KPAD/HPAD polls within the same guestFrame.
	// - Preserves complete 1000 Hz 16-sample GC bursts (accumTrig/accumRel edges intact).
	class OfflineInputDelayControllerBank
	{
	public:
		void ResetAll() noexcept
		{
			for (auto& ch : m_vpad)
				ch.Reset();
			for (auto& ch : m_kpad)
				ch.Reset();
			for (auto& p : m_gc)
				p.Reset();
		}

		bool ApplyVpadAtFrame(int channel,
		                      uint32_t delayFrames,
		                      uint64_t guestFrame,
		                      uint32_t& hold,
		                      uint32_t& trig,
		                      uint32_t& release,
		                      float& lx,
		                      float& ly,
		                      float& rx,
		                      float& ry) noexcept
		{
			if (delayFrames == 0u || channel < 0 || channel >= static_cast<int>(m_vpad.size()))
			{
				if (channel >= 0 && channel < static_cast<int>(m_vpad.size()) && m_vpad[channel].ring.HasState())
					m_vpad[channel].Reset();
				return false;
			}
			return m_vpad[channel].Apply(delayFrames, guestFrame, hold, trig, release, lx, ly, rx, ry);
		}

		bool ApplyKpadAtFrame(int channel,
		                      uint32_t delayFrames,
		                      uint64_t guestFrame,
		                      uint32_t& hold,
		                      uint32_t& trig,
		                      uint32_t& release,
		                      float& lx,
		                      float& ly,
		                      float& rx,
		                      float& ry) noexcept
		{
			if (delayFrames == 0u || channel < 0 || channel >= static_cast<int>(m_kpad.size()))
			{
				if (channel >= 0 && channel < static_cast<int>(m_kpad.size()) && m_kpad[channel].ring.HasState())
					m_kpad[channel].Reset();
				return false;
			}
			return m_kpad[channel].Apply(delayFrames, guestFrame, hold, trig, release, lx, ly, rx, ry);
		}

		bool ApplyGcPortAtFrame(int port,
		                        uint32_t delayFrames,
		                        uint64_t guestFrame,
		                        OfflineGcPadSample& pad) noexcept
		{
			if (port < 0 || port >= static_cast<int>(m_gc.size()))
				return false;
			if (delayFrames == 0u || !pad.connected)
			{
				if (m_gc[port].ring.HasState())
					m_gc[port].Reset();
				return false;
			}
			return m_gc[port].ApplySingleSample(delayFrames, guestFrame, pad);
		}

		bool ApplyGcSubframePacketAtFrame(int port,
		                                  uint32_t delayFrames,
		                                  uint64_t guestFrame,
		                                  OfflineGcFramePacket& packet) noexcept
		{
			if (port < 0 || port >= static_cast<int>(m_gc.size()))
				return false;
			if (delayFrames == 0u || !packet.connected || packet.count == 0u)
			{
				if (m_gc[port].ring.HasState())
					m_gc[port].Reset();
				return false;
			}
			return m_gc[port].ApplySubframeBurst(delayFrames, guestFrame, packet);
		}

	private:
		struct ChannelDelayState
		{
			OfflineGuestFrameDelayRing<OfflineDigitalAnalogSample, 16u> ring{};
			uint32_t prevEmittedHold = 0u;
			bool hasPrevEmitted = false;

			void Reset() noexcept
			{
				ring.Clear();
				prevEmittedHold = 0u;
				hasPrevEmitted = false;
			}

			bool Apply(uint32_t delayFrames,
			           uint64_t guestFrame,
			           uint32_t& hold,
			           uint32_t& trig,
			           uint32_t& release,
			           float& lx,
			           float& ly,
			           float& rx,
			           float& ry) noexcept
			{
				const OfflineDigitalAnalogSample live{ hold, lx, ly, rx, ry };
				const auto res = ring.TakeAtGuestFrame(
					guestFrame, delayFrames, live,
					[](const OfflineDigitalAnalogSample& prev) noexcept { return prev; },
					/*upgradeSameFrameSlot=*/false);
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

		struct GcPortDelayState
		{
			OfflineGuestFrameDelayRing<OfflineGcFramePacket, 16u> ring{};
			bool hasBurstSlot = false;
			uint64_t lastBurstPushedFrame = 0u;
			bool hasDeliveredBurst = false;
			uint64_t lastDeliveredBurstFrame = 0u;
			uint64_t lastDeliveredEmitFrame = 0u;

			void Reset() noexcept
			{
				ring.Clear();
				hasBurstSlot = false;
				lastBurstPushedFrame = 0u;
				hasDeliveredBurst = false;
				lastDeliveredBurstFrame = 0u;
				lastDeliveredEmitFrame = 0u;
			}

			static OfflineGcFramePacket GapHold(const OfflineGcFramePacket& prev) noexcept
			{
				return prev.SteadyTailPacket();
			}

			bool ApplySingleSample(uint32_t delayFrames,
			                       uint64_t guestFrame,
			                       OfflineGcPadSample& pad) noexcept
			{
				const bool hadState = ring.HasState();
				const uint64_t prevPushed = ring.LastPushedFrame();
				if (hadState &&
				    (guestFrame < prevPushed || (guestFrame - prevPushed) > OfflineGuestFrameDelayRing<OfflineGcFramePacket, 16u>::kMaxFrameGap))
				{
					Reset();
				}
				const OfflineGcFramePacket live = OfflineGcFramePacket::FromSingle(pad);
				const auto res = ring.TakeAtGuestFrame(
					guestFrame, delayFrames, live, &GapHold, /*upgradeSameFrameSlot=*/false);
				pad = res.sample.FinalSample();
				pad.connected = true;
				return true;
			}

			bool ApplySubframeBurst(uint32_t delayFrames,
			                        uint64_t guestFrame,
			                        OfflineGcFramePacket& packet) noexcept
			{
				const bool hadState = ring.HasState();
				const uint64_t prevPushed = ring.LastPushedFrame();
				if (hadState &&
				    (guestFrame < prevPushed || (guestFrame - prevPushed) > OfflineGuestFrameDelayRing<OfflineGcFramePacket, 16u>::kMaxFrameGap))
				{
					Reset();
				}
				// If a 125 Hz TickFunction single-sample poll provisionally populated guestFrame before
				// HPADRead drained the real 1000 Hz burst, upgrade guestFrame's slot in-place so all
				// sub-frame samples survive while preserving exact 1-step-per-frame progression!
				const bool canUpgradeProvisional =
					ring.HasState() &&
					ring.LastPushedFrame() == guestFrame &&
					(!hasBurstSlot || lastBurstPushedFrame != guestFrame);
				const auto res = ring.TakeAtGuestFrame(
					guestFrame, delayFrames, packet, &GapHold, canUpgradeProvisional);
				if (!hasBurstSlot || lastBurstPushedFrame != guestFrame)
				{
					hasBurstSlot = true;
					lastBurstPushedFrame = guestFrame;
				}

				const bool alreadyDeliveredThisGuestFrame =
					hasDeliveredBurst && lastDeliveredBurstFrame == guestFrame;
				const bool alreadyDeliveredThisEmitFrame =
					hasDeliveredBurst && lastDeliveredEmitFrame == res.emitFrame;

				if (!alreadyDeliveredThisGuestFrame && !alreadyDeliveredThisEmitFrame)
				{
					packet = res.sample;
					packet.connected = true;
					hasDeliveredBurst = true;
					lastDeliveredBurstFrame = guestFrame;
					lastDeliveredEmitFrame = res.emitFrame;
				}
				else
				{
					// Same-frame duplicate HPADRead or warmup repeat: emit steady final sample (count=1)
					// so 1-ms sub-frame tap edges from emitFrame never double-trigger!
					packet = res.sample.SteadyTailPacket();
					packet.connected = true;
					hasDeliveredBurst = true;
					lastDeliveredBurstFrame = guestFrame;
				}
				return true;
			}
		};

		std::array<ChannelDelayState, 2> m_vpad{};
		std::array<ChannelDelayState, 7> m_kpad{};
		std::array<GcPortDelayState, 8> m_gc{};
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
		                               uint8_t count,
		                               bool isFinalPickOrStrike = false) const
		{
			if (!valid || activeTurnSide >= 2u)
				return "Stage Select";
			const char* teamLabel = TeamLabelForSide(activeTurnSide);
			const Teams2v2Role role = RoleForSlot(localSlot, activeTurnSide);
			const char* verb = isPick ? "Pick stage" : (isBan ? "Ban" : "Strike");
			if (role == Teams2v2Role::CaptainActiveTurn)
			{
				if (isFinalPickOrStrike)
					return std::string(teamLabel) + " Captain: Pick or Strike";
				if (isPick)
					return std::string(teamLabel) + " Captain: Pick stage";
				return std::string(teamLabel) + " Captain: " + verb + " " + std::to_string(count);
			}
			if (isPick || isFinalPickOrStrike)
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

	// ---- #345 Update-Before-Online Policy & Presence State Helpers ----
	inline bool ParseSemverTriple(std::string_view raw,
	                              uint8_t& outMajor,
	                              uint8_t& outMinor,
	                              uint8_t& outPatch) noexcept
	{
		outMajor = 0u;
		outMinor = 0u;
		outPatch = 0u;
		size_t pos = 0u;
		while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t' || raw[pos] == 'v' || raw[pos] == 'V'))
			++pos;
		auto parsePart = [&](uint32_t maxVal, uint8_t& dst) noexcept -> bool {
			if (pos >= raw.size() || raw[pos] < '0' || raw[pos] > '9')
				return false;
			uint32_t val = 0u;
			while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9')
			{
				val = val * 10u + static_cast<uint32_t>(raw[pos] - '0');
				if (val > maxVal)
					return false;
				++pos;
			}
			dst = static_cast<uint8_t>(val);
			return true;
		};
		uint8_t maj = 0u, min = 0u, pat = 0u;
		if (!parsePart(7u, maj)) return false;
		if (pos >= raw.size() || raw[pos] != '.') return false;
		++pos;
		if (!parsePart(31u, min)) return false;
		if (pos >= raw.size() || raw[pos] != '.') return false;
		++pos;
		if (!parsePart(255u, pat)) return false;
		if (pos < raw.size())
		{
			const char tail = raw[pos];
			if (tail != '-' && tail != '+' && tail != ' ' && tail != '\t' && tail != '\r' && tail != '\n' && tail != ')')
				return false;
		}
		outMajor = maj;
		outMinor = min;
		outPatch = pat;
		return true;
	}

	inline uint16_t PackClientReleaseVersion(std::string_view raw) noexcept
	{
		uint8_t maj = 0u, min = 0u, pat = 0u;
		if (!ParseSemverTriple(raw, maj, min, pat))
			return 0u;
		return static_cast<uint16_t>(
			((static_cast<uint16_t>(maj) & 0x7u) << 13u) |
			((static_cast<uint16_t>(min) & 0x1Fu) << 8u) |
			(static_cast<uint16_t>(pat) & 0xFFu));
	}

	// Parses mm ProtocolError detail: "Update required (vX.Y.Z) - reopen 4Glory" -> "X.Y.Z".
	inline bool ParseUpdateRequiredFromMmDetail(std::string_view detail, std::string& outVersion)
	{
		outVersion.clear();
		constexpr std::string_view kPrefix = "Update required (v";
		const size_t idx = detail.find(kPrefix);
		if (idx == std::string_view::npos)
			return false;
		const size_t start = idx + kPrefix.size();
		const size_t end = detail.find(')', start);
		if (end == std::string_view::npos || end <= start || (end - start) > 24u)
			return false;
		const std::string_view ver = detail.substr(start, end - start);
		uint8_t maj = 0u, min = 0u, pat = 0u;
		if (!ParseSemverTriple(ver, maj, min, pat))
			return false;
		outVersion = std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
		return true;
	}

	// Returns true ONLY when current < minOnlineVer (exempting dev builds 0.1.0) and NOT mid-match.
	// Optional updates (minOnlineVer <= current < latest) return false (zero nagging).
	inline bool EvaluateUpdateRequiredPolicy(std::string_view currentVer,
	                                         std::string_view minOnlineVer,
	                                         bool inActiveMatch) noexcept
	{
		if (inActiveMatch)
			return false;
		uint8_t cMaj = 0u, cMin = 0u, cPat = 0u;
		uint8_t mMaj = 0u, mMin = 0u, mPat = 0u;
		if (!ParseSemverTriple(currentVer, cMaj, cMin, cPat) ||
		    !ParseSemverTriple(minOnlineVer, mMaj, mMin, mPat))
		{
			return false;
		}
		if (cMaj == 0u && cMin == 1u && cPat == 0u)
			return false; // Dev build exemption
		if (cMaj != mMaj) return cMaj < mMaj;
		if (cMin != mMin) return cMin < mMin;
		return cPat < mPat;
	}

	inline std::string FormatUpdateRequiredPopupBody(std::string_view requiredVersion,
	                                                 bool launchedViaLauncher)
	{
		std::string ver(requiredVersion);
		if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V'))
			ver.erase(ver.begin());
		if (ver.empty())
			ver = "latest";
		if (launchedViaLauncher)
		{
			return "A 4Glory update (v" + ver + ") is required to play online.\nClose the game and update now?";
		}
		return "A 4Glory update (v" + ver + ") is required to play online.\nPlease open the 4Glory launcher to update.";
	}

	// ---- Service Maintenance Mode (GET /v1/status + mm ProtocolError + Online Menu Gate) ----
	inline std::string SanitizeMaintenancePopupField(std::string_view raw, size_t maxLen)
	{
		std::string out;
		out.reserve(std::min<size_t>(raw.size(), maxLen));
		bool lastWasSpace = true;
		for (char c : raw)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			if (u < 0x20u || u > 0x7Eu)
			{
				if (c == '\n' || c == '\r' || c == '\t')
				{
					if (!lastWasSpace && out.size() < maxLen)
					{
						out.push_back(' ');
						lastWasSpace = true;
					}
				}
				continue;
			}
			if (c == ' ')
			{
				if (lastWasSpace)
					continue;
				lastWasSpace = true;
			}
			else
			{
				lastWasSpace = false;
			}
			out.push_back(c);
			if (out.size() >= maxLen)
				break;
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out;
	}

	// Parses mm ProtocolError maintenance detail:
	//   "Maintenance (ETA 20 min) - try again soon" -> true, outEta = "20 min"
	//   "4Glory maintenance - try again soon"       -> true, outEta = ""
	inline bool ParseMaintenanceFromMmDetail(std::string_view detail, std::string& outEta)
	{
		outEta.clear();
		if (detail.empty())
			return false;
		std::string low;
		low.reserve(detail.size());
		for (char c : detail)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			low.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A')) : c);
		}
		if (low.find("update required") != std::string::npos)
			return false;
		if (low.find("maintenance") == std::string::npos)
			return false;
		const size_t etaPos = low.find("(eta ");
		if (etaPos != std::string::npos)
		{
			const size_t start = etaPos + 5u;
			size_t end = detail.find(')', start);
			if (end == std::string_view::npos)
				end = detail.size();
			if (end > start)
				outEta = SanitizeMaintenancePopupField(detail.substr(start, end - start), 64u);
		}
		return true;
	}

	// Formats the player-facing native single-button OK PopupManager body for maintenance mode.
	// Plain ASCII, zero internal jargon, omits ETA line when empty.
	inline std::string FormatMaintenancePopupBody(std::string_view message,
	                                              std::string_view eta)
	{
		std::string cleanMsg = SanitizeMaintenancePopupField(message, 160u);
		const std::string cleanEta = SanitizeMaintenancePopupField(eta, 64u);
		if (cleanMsg.empty())
			cleanMsg = "4Glory is undergoing temporary maintenance.";
		std::string out = cleanMsg;
		if (!cleanEta.empty())
			out += "\nETA: " + cleanEta;
		std::string lowMsg;
		lowMsg.reserve(cleanMsg.size());
		for (char c : cleanMsg)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			lowMsg.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A')) : c);
		}
		if (lowMsg.find("offline") == std::string::npos)
			out += "\nOffline modes remain available.";
		return out;
	}

	// Pure menu-button gate for maintenance mode (USA v304):
	// Blocks Online entry on Main Menu (MenuViewMainScene 0x1010E208 btnId=1),
	// Online submenu (MenuViewWifiScene 0x1010F20C btnId=13/14), and
	// With Anyone submenu (MenuViewWifiOtherScene 0x1010F05C btnId=23/24).
	// Offline Smash (btnId=0), Smash Tour (2), Games & More / Training (3), Vault (4+)
	// and active in-progress matches ALWAYS pass through untouched.
	inline constexpr bool ShouldBlockOnlineMenuActionForMaintenance(bool maintenanceActive,
	                                                                bool inActiveMatch,
	                                                                uint32_t vtable,
	                                                                uint32_t globalButtonId) noexcept
	{
		if (!maintenanceActive || inActiveMatch)
			return false;
		if (vtable == 0x1010E208u && globalButtonId == 1u)
			return true;
		if (vtable == 0x1010F20Cu && (globalButtonId == 13u || globalButtonId == 14u))
			return true;
		if (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u))
			return true;
		return false;
	}

	// Pure presence state resolver for SM4M PresenceHeartbeat (0x24):
	//   0 = kMenuIdle, 1 = kInMatch, 2 = kWaitingRoom
	// Keeps non-room kMatched / active match / stay-paired rematch in kInMatch (preventing mm
	// players_left duration_s=0 false exits) while never leaking kInMatch after real exit.
	inline constexpr uint8_t ResolvePresenceStatePure(uint8_t roomScreen,
	                                                  bool handoverConsumed,
	                                                  bool transportConnected,
	                                                  bool mmMatched,
	                                                  bool hasStoredHandoverPlan,
	                                                  bool roomInRoom,
	                                                  bool mmInRoom,
	                                                  bool mmQueuing) noexcept
	{
		if (roomScreen == 5u ||
		    mmMatched ||
		    (handoverConsumed && transportConnected) ||
		    (hasStoredHandoverPlan && transportConnected))
		{
			return 1u; // kInMatch
		}
		if (roomInRoom || mmInRoom || mmQueuing || roomScreen == 3u || roomScreen == 4u)
		{
			return 2u; // kWaitingRoom
		}
		return 0u; // kMenuIdle
	}

	// Retail Smash 4 item frequency scale (RuleViewItemSwitchScene::change_freq 0x021F2878:
	// strictly 0=Off, 1=Low, 2=Medium, 3=High).
	inline constexpr uint8_t ClampRetailItemFrequency(uint8_t freq) noexcept
	{
		return (freq <= 3u) ? freq : 3u;
	}

	inline constexpr uint8_t NormalizeRoomS4rrItemFrequency(uint8_t currentItemFrequency,
	                                                        bool wireItemsEnabled) noexcept
	{
		if (!wireItemsEnabled)
			return 0u;
		return (currentItemFrequency >= 1u && currentItemFrequency <= 3u) ? currentItemFrequency : 2u;
	}

	// Resolves authoritative room itemFrequency & 96-bit itemSwitchMask from inbound S4RX
	// (lossless item_frequency + item_switch_mask) or legacy 24B S4RR (boolean items_enabled).
	inline constexpr void ResolveS4rxOrS4rrRoomItemSettings(
		bool decodedS4rx,
		uint8_t s4rxItemFrequency,
		const std::array<uint32_t, 3>& s4rxItemSwitchMask,
		bool s4rrItemsEnabled,
		uint8_t currentItemFrequency,
		const std::array<uint32_t, 3>& currentItemSwitchMask,
		uint8_t& outItemFrequency,
		std::array<uint32_t, 3>& outItemSwitchMask) noexcept
	{
		if (decodedS4rx)
		{
			outItemFrequency = ClampRetailItemFrequency(s4rxItemFrequency);
			outItemSwitchMask = (outItemFrequency > 0u)
				? s4rxItemSwitchMask
				: std::array<uint32_t, 3>{ 0u, 0u, 0u };
			return;
		}
		outItemFrequency = NormalizeRoomS4rrItemFrequency(currentItemFrequency, s4rrItemsEnabled);
		outItemSwitchMask = (outItemFrequency > 0u)
			? currentItemSwitchMask
			: std::array<uint32_t, 3>{ 0u, 0u, 0u };
	}

	// Bounded exponential retry policy for idempotent Ranked report POSTs
	// (/v1/ranked/report-game and /v1/ranked/report-leave) so brief 4glory-accounts
	// restarts (502/503/504/429/transport errors) never drop mid-set or leave reports.
	inline constexpr uint32_t kRankedReportPostMaxRetries = 4u;

	inline constexpr bool ShouldRetryTransientRankedReportPost(
		bool transportOk,
		int httpStatus,
		uint32_t attemptIndex,
		uint32_t maxRetries = kRankedReportPostMaxRetries) noexcept
	{
		if (attemptIndex >= maxRetries)
			return false;
		if (!transportOk)
			return true;
		return httpStatus == 408 || httpStatus == 429 || (httpStatus >= 500 && httpStatus <= 599);
	}

	inline constexpr uint32_t RankedReportRetryDelayMs(uint32_t attemptIndex) noexcept
	{
		constexpr uint32_t kDelaysMs[4] = { 500u, 1500u, 3000u, 6000u };
		return (attemptIndex < 4u) ? kDelaysMs[attemptIndex] : 6000u;
	}
} // namespace ForGloryOnline
