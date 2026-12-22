#pragma once

// Header-only 4Glory Smash 4 Online policy & concurrency utilities shared between
// ForGloryCoreBackend, ForGlorySmash4Extensions, Smash4/, and headless unit tests:
//   - Ping-based auto/fixed input delay curves (0..6f)
//   - Strict join-room.json / room-request.json IPC classifier
//   - Menu-to-CSS transition guard, guest scratch arena, modal action queue, overlay snapshot
//   - Online match Start pause & camera mode policy

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ForGloryOnline
{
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
	// - Auto mode: BrawlOnline/Slippi-grade ping curves when peer rttMs > 0;
	//   falls back cleanly to clamped mmDefaultDelay when RTT is unknown (<= 0 or non-finite).
	inline int ComputeEffectiveLocalDelay(DelayMode mode,
	                                      AutoDelayProfile profile,
	                                      int fixedFrames,
	                                      float rttMs,
	                                      int mmDefaultDelay) noexcept
	{
		if (mode == DelayMode::Fixed)
			return std::clamp<int>(fixedFrames, kMinInputDelayFrames, kMaxInputDelayFrames);

		if (!(rttMs > 0.0f) || !std::isfinite(rttMs))
			return std::clamp<int>(mmDefaultDelay, kMinInputDelayFrames, kMaxInputDelayFrames);

		switch (profile)
		{
		case AutoDelayProfile::Aggressive:
			if (rttMs <= 65.0f)  return 1;
			if (rttMs <= 115.0f) return 2;
			if (rttMs <= 160.0f) return 3;
			return 4;
		case AutoDelayProfile::Smooth:
			if (rttMs <= 35.0f)  return 1;
			if (rttMs <= 75.0f)  return 2;
			if (rttMs <= 115.0f) return 3;
			if (rttMs <= 155.0f) return 4;
			return 5;
		case AutoDelayProfile::Normal:
		default:
			if (rttMs <= 50.0f)  return 1;
			if (rttMs <= 100.0f) return 2;
			if (rttMs <= 140.0f) return 3;
			return 4;
		}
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
} // namespace ForGloryOnline
