#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/TitleList/TitleList.h"
#include "Cafe/Rollback/RollbackNet.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

namespace Smash4Online::Detail
{
	namespace
	{
		ForGloryOnline::Hygiene::DriveKeepAwake g_driveKeepAwake;
		std::atomic<bool> g_matchTelemetryPending{ false };

		std::filesystem::path ResolveForegroundGameKeepAwakePath() noexcept
		{
			const TitleId tid = CafeSystem::GetForegroundTitleId();
			if (tid != 0u)
			{
				TitleInfo ti{};
				if (CafeTitleList::GetFirstByTitleId(tid, ti) && ti.IsValid())
				{
					const fs::path p = ti.GetPath();
					if (!p.empty())
						return p;
				}
			}
			if (const auto loadFile = LaunchSettings::GetLoadFile(); loadFile.has_value() && !loadFile->empty())
				return *loadFile;
			return {};
		}

		void StartMatchDriveKeepAwake() noexcept
		{
			const std::filesystem::path target = ResolveForegroundGameKeepAwakePath();
			if (target.empty())
				return;
			(void)g_driveKeepAwake.Start(
				target,
				ForGloryOnline::Hygiene::kDriveKeepAwakeDefaultIntervalMs,
				[](const std::string& msg) {
					cemuLog_log(LogType::Force, "{}", msg);
				});
		}

		void StopMatchDriveKeepAwake() noexcept
		{
			g_driveKeepAwake.Stop();
		}
	} // namespace

	void EmitPostMatchTelemetryOnce(bool preMatchTimedOut) noexcept
	{
		if (!g_matchTelemetryPending.exchange(false, std::memory_order_acq_rel))
			return;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!IsForGloryMode())
			return;

		const auto netHud = Rollback::GetNetHudMetrics();
		EmitVulkanShaderMatchSummaryOnce();

		VulkanShaderObsStats vkObs{};
		const bool hasVkObs = VulkanRenderer_GetLastMatchStats(vkObs);
		Smash4AudioRollback::AudioMatchTelemetry audioTel{};
		const bool hasAudioTel = Smash4AudioRollback::GetLastMatchTelemetry(audioTel);

		std::string baseMatchId;
		std::string handoverRegion;
		uint32_t gameNum = 1u;
		uint64_t matchSeed = 0u;
		bool rankedMode = false;
		bool inRoom = false;
		bool inTwos = false;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool teamBattle = false;
		int activePlayers = 2;
		bool desyncDetected = false;
		bool peerDisconnected = false;
		bool localLrasAbort = false;
		bool matchEndedNormally = false;
		{
			std::lock_guard lk(g_mtx);
			baseMatchId = g_activeHandover.matchId;
			handoverRegion = g_activeHandover.region;
			gameNum = std::max<uint32_t>(1u, g_activeGameNumber);
			matchSeed = g_activeSetup.matchSeed;
			rankedMode = g_activeSetup.rankedMode;
			inRoom = g_inRoomSessionMode;
			inTwos = g_inTwosPartyMode;
			searchMode = g_hasActiveHandover ? g_activeHandover.mode : g_activeSearchMode;
			teamBattle = g_activeSetup.teamBattle;
			int cnt = 0;
			for (const auto& ps : g_activeSetup.players)
			{
				if (ps.active)
					++cnt;
			}
			activePlayers = std::max(2, cnt);
			desyncDetected = g_desyncDetectedInGame || (netHud.desyncs > 0u);
			peerDisconnected = g_peerDisconnectedLatched || netHud.peerDisconnected;
			localLrasAbort = g_abortingToCss.load(std::memory_order_acquire) ||
			                 g_pendingLrasAbort.load(std::memory_order_acquire);
			matchEndedNormally = g_matchEndedSeen ||
			                     IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame);
		}

		ForGloryOnline::CoreBackend::MatchTelemetryPayload p{};
		p.matchId = ForGloryOnline::CoreBackend::BuildMatchTelemetryMatchId(baseMatchId, gameNum, matchSeed);
		p.mode = ResolveMatchTelemetryMode(rankedMode, inRoom, inTwos, searchMode, teamBattle, activePlayers);
		p.modHash = ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(
			ForGloryOnline::CoreBackend::GetActiveManifestSha256());
		const bool hasMatchedRegion = !handoverRegion.empty() && handoverRegion != "auto";
		p.region = hasMatchedRegion
			? ForGloryOnline::CoreBackend::SanitizeMatchTelemetryRegion(handoverRegion)
			: ForGloryOnline::CoreBackend::GetConfiguredRegion();
		p.clientVersion = ForGloryOnline::CoreBackend::ResolveMatchTelemetryClientVersion();

		p.route = ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute(netHud.route);
		p.switchedToDirect = netHud.switchedToDirect;
		p.rttMs = std::max(0, netHud.avgPingMs);
		if (netHud.relayLegMs >= 0)
			p.relayLegMs = netHud.relayLegMs;
		p.jitterMs = (std::isfinite(netHud.jitterMs) && netHud.jitterMs > 0.0f)
			? static_cast<int32_t>(std::lround(netHud.jitterMs))
			: 0;
		p.delayFrames = std::max(0, netHud.inputDelay);

		p.framesPlayed = (netHud.framesPlayed > 0u) ? netHud.framesPlayed : netHud.simFrame;
		p.rollbacks = netHud.rollbacksTriggered;
		p.avgDepthX100 = ComputeAvgRollbackDepthX100(netHud.rollbacksTriggered, netHud.rollbackFramesTotal);
		p.maxDepth = netHud.maxRollbackDepth;
		p.stalls = netHud.stallWaits;
		p.endReason = ResolveMatchTelemetryEndReason(
			desyncDetected, peerDisconnected, localLrasAbort, matchEndedNormally, preMatchTimedOut);

		if (hasAudioTel)
		{
			p.audioPlays = audioTel.plays;
			p.audioBgmDefers = audioTel.bgmDefers;
			p.audioRingUnderruns = audioTel.ringUnderruns;
			p.audioLeakedPins = audioTel.leakedPins;
		}
		if (hasVkObs)
		{
			p.shaderRuntimeCompiled = vkObs.runtimeShadersCompiled;
			p.shaderSyncStalls = vkObs.syncCompileStalls;
			p.shaderAsyncSkips = vkObs.asyncDrawSkips;
			p.shaderMaxCompileUs = vkObs.maxCompileUs;
		}

		(void)ForGloryOnline::CoreBackend::SubmitMatchTelemetryAsync(p);
#else
		(void)preMatchTimedOut;
#endif
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	static bool ReadGuestMemForCrossplayDigest(uint32_t va, size_t len, uint8_t* dst) noexcept
	{
		if (!dst || len == 0u || !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
			return false;
		std::memcpy(dst, memory_getPointerFromVirtualOffset(va), len);
		return true;
	}
#endif

	void EnsureBrawlOnlineCoreInit()
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetGuestMemReader(&ReadGuestMemForCrossplayDigest);
		}
#endif
		if (g_coreInited.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return;
		g_coreInited.store(true, std::memory_order_release);

		const bool fgMode = IsForGloryMode();
		std::string onlineDir;
		if (fgMode)
		{
			if (const char* envFg = std::getenv("FORGLORY_ONLINE_DIR"); envFg && envFg[0])
				onlineDir = envFg;
			else if (const char* envSm = std::getenv("SM4SHNET_ONLINE_DIR"); envSm && envSm[0])
				onlineDir = envSm;
		}
		if (onlineDir.empty())
		{
			if (const char* envDir = std::getenv("CEMU_BRAWL_ONLINE_DIR"); envDir && envDir[0])
				onlineDir = envDir;
			else if (auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value() && !cliDir->empty())
				onlineDir = cliDir->string();
			else
				onlineDir = ActiveSettings::GetUserDataPath(fgMode ? "4glory" : "brawlonline").string();
		}
		if (!ForGloryOnline::Hygiene::GlobalOnlineEventLogger().IsEnabled())
		{
			const char* envEvents = std::getenv("FORGLORY_EVENTS_JSONL");
			if (!envEvents || !envEvents[0])
				envEvents = std::getenv("SM4SHNET_EVENTS_JSONL");
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Configure(
				onlineDir, LaunchSettings::GetHarnessPort().has_value(), envEvents);
		}

		// Endpoint precedence (highest -> lowest):
		//   1. Explicit CLI flags (--mm-host / --mm-port)
		//   2. FORGLORY_MM_HOST/PORT or SM4SHNET_MM_HOST/PORT (or FORGLORY_MM_SERVER / SM4SHNET_MM_SERVER)
		//   3. CEMU_BRAWL_ONLINE_MM_HOST / CEMU_BRAWL_ONLINE_MM_PORT
		//   4. user.json (resolved inside ForGloryCoreBackend only when no explicit CLI/env override)
		//   5. Built-in default (mm.4glory.gg:43113 for 4Glory)
		std::string mmHost = fgMode ? "mm.4glory.gg" : "mm.brawlonline.net";
		uint16_t mmPort = fgMode ? 43113u : 43114u;
		if (const char* envHost = std::getenv("CEMU_BRAWL_ONLINE_MM_HOST"); envHost && envHost[0])
			mmHost = envHost;
		if (const char* envPort = std::getenv("CEMU_BRAWL_ONLINE_MM_PORT"); envPort && envPort[0])
		{
			const unsigned long p = std::strtoul(envPort, nullptr, 10);
			if (p > 0 && p <= 65535)
				mmPort = static_cast<uint16_t>(p);
		}
		if (fgMode)
		{
			const char* envSrv = std::getenv("FORGLORY_MM_SERVER");
			if (!envSrv || !envSrv[0])
				envSrv = std::getenv("SM4SHNET_MM_SERVER");
			if (envSrv && envSrv[0])
			{
				std::string s(envSrv);
				if (s.rfind("udp://", 0) == 0 || s.rfind("tcp://", 0) == 0)
					s.erase(0, 6);
				const size_t colon = s.rfind(':');
				if (colon != std::string::npos && s.find(':') == colon && colon > 0)
				{
					mmHost = s.substr(0, colon);
					const unsigned long p = std::strtoul(s.c_str() + colon + 1, nullptr, 10);
					if (p > 0 && p <= 65535)
						mmPort = static_cast<uint16_t>(p);
				}
				else if (!s.empty())
				{
					mmHost = s;
				}
			}
			const char* envFgHost = std::getenv("FORGLORY_MM_HOST");
			if (!envFgHost || !envFgHost[0])
				envFgHost = std::getenv("SM4SHNET_MM_HOST");
			if (envFgHost && envFgHost[0])
				mmHost = envFgHost;
			const char* envFgPort = std::getenv("FORGLORY_MM_PORT");
			if (!envFgPort || !envFgPort[0])
				envFgPort = std::getenv("SM4SHNET_MM_PORT");
			if (envFgPort && envFgPort[0])
			{
				const unsigned long p = std::strtoul(envFgPort, nullptr, 10);
				if (p > 0 && p <= 65535)
					mmPort = static_cast<uint16_t>(p);
			}
		}
		if (auto cliHost = LaunchSettings::GetMatchmakingHost(); cliHost.has_value() && !cliHost->empty())
			mmHost = *cliHost;
		if (auto cliPort = LaunchSettings::GetMatchmakingPort(); cliPort.has_value() && *cliPort > 0)
			mmPort = *cliPort;

		std::string accountsUrl = fgMode ? "https://4glory.gg" : "https://accounts.brawlonline.net";
		if (fgMode)
		{
			if (const char* envFgAcc = std::getenv("FORGLORY_ACCOUNTS_URL"); envFgAcc && envFgAcc[0])
				accountsUrl = envFgAcc;
		}
		if (const char* envAcc = std::getenv("CEMU_BRAWL_ONLINE_ACCOUNTS_URL"); envAcc && envAcc[0])
			accountsUrl = envAcc;

		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [fgMode](const std::string& text, uint32_t, uint32_t) {
			cemuLog_log(LogType::Force, "[{}] {}", fgMode ? "4GloryCore" : "BrawlOnlineCore", text);
		};
		{
			std::lock_guard lk(g_mtx);
			g_onlineDir = onlineDir;
		}
		ForGloryOnline::OnlineChatUi::Configure(onlineDir);
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::CoreBackend::SetLocalChatDisabled(ForGloryOnline::OnlineChatUi::IsDisabled());
#endif
		BrawlOnlineCore::Init(onlineDir, mmHost, mmPort, accountsUrl, std::move(cb));
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		EnsurePersistedPickLoaded(acc.uid);
	}


	bool IsSelfTestEnvSet()
	{
		const char* v = std::getenv("CEMU_SMASH4_GP_TEST");
		return v && v[0] && v[0] != '0';
	}

	bool IsRankedOpponentBlind() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		return ForGloryOnline::Extensions::ResolveRankedOpponentVisibilityFromEnv() ==
			smash4_online::stage_strike::RankedOpponentVisibility::kBlind;
#else
		static const bool kCached = []() noexcept {
			const char* v = std::getenv("FORGLORY_RANKED_OPPONENT_VISIBILITY");
			if (!v || !v[0])
				v = std::getenv("SM4SHNET_RANKED_OPPONENT_VISIBILITY");
			if (!v || !v[0])
				return false;
			std::string s(v);
			for (char& c : s)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return s == "blind" || s == "hidden" || s == "2";
		}();
		return kCached;
#endif
	}

	namespace
	{
		struct CachedChatViewState
		{
			std::mutex mtx;
			bool valid = false;
			uint64_t serial = UINT64_MAX;
			uint64_t contextSig = 0u;
			uint64_t refreshedFrame = UINT64_MAX;
			uint64_t refreshedMs = 0u;
			BrawlOnlineCore::ChatViewSnapshot snap{};
		};

		CachedChatViewState g_chatViewCache{};
		std::atomic<bool> g_chatCacheDirty{ false };
		std::atomic<bool> g_chatHasLinesOrActive{ false };
		std::atomic<bool> g_quickChatOpenCached{ false };

		uint64_t NowMonotonicMs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		uint64_t ComputeChatContextSig(bool inRoomMode, const BrawlOnlineCore::RoomSnapshot& room,
		                               const std::string& activeMatchId, bool inMatchNet) noexcept
		{
			uint64_t h = 14695981039346656037ULL;
			auto mix = [&](uint64_t v) {
				h ^= v;
				h *= 1099511628211ULL;
			};
			auto mixStr = [&](const std::string& s) {
				for (unsigned char c : s)
					mix(static_cast<uint64_t>(c));
				mix(0xFFu);
			};
			mix(inRoomMode ? 1u : 0u);
			mix(room.inRoom ? 1u : 0u);
			mix(inMatchNet ? 1u : 0u);
			mix(static_cast<uint64_t>(room.localSlot + 1));
			mixStr(room.code);
			for (const auto& sl : room.slots)
			{
				mix(sl.occupied ? 1u : 0u);
				if (sl.occupied)
				{
					mixStr(sl.name);
					mixStr(sl.code);
				}
			}
			mixStr(activeMatchId);
			return h;
		}
	} // namespace

	bool HasActiveChatFast() noexcept
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (ForGloryOnline::OnlineChatUi::IsDisabled())
			return false;
		const State st = g_state.load(std::memory_order_acquire);
		std::lock_guard lk(g_mtx);
		const bool inChatSession = ResolveOnlineChatActive(
			g_inRoomSessionMode || g_mockRoomActive,
			g_hasActiveHandover,
			st == State::InMatchRollback && g_activeSetup.startNetSession,
			st == State::InMatchRollback && g_inMeleeScene.load(std::memory_order_acquire));
		return inChatSession;
	}

	bool WantsOverlayRenderFast() noexcept
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (ForGloryOnline::OnlineChatUi::IsShown() ||
		    g_bootJoinCurtainActive.load(std::memory_order_acquire) ||
		    g_inOnlineStageStrike.load(std::memory_order_acquire) ||
		    g_inPracticeQueue.load(std::memory_order_acquire) ||
		    g_pauseQuitHintFrames.load(std::memory_order_acquire) > 0 ||
		    g_chatHasLinesOrActive.load(std::memory_order_acquire) ||
		    g_quickChatOpenCached.load(std::memory_order_acquire))
		{
			return true;
		}

		const State st = g_state.load(std::memory_order_acquire);
		const auto now = std::chrono::steady_clock::now();
		std::lock_guard lk(g_mtx);
		if (g_desyncDetectedInGame || g_inRoomSessionMode || g_hasActiveHandover || g_mockRoomActive)
			return true;
		if (g_codePrompt == CodePromptKind::WithFriendsMenu ||
		    g_codePrompt == CodePromptKind::DirectConnectCode ||
		    g_codePrompt == CodePromptKind::JoinRoomCode ||
		    g_codePrompt == CodePromptKind::RulesetCode ||
		    g_codePrompt == CodePromptKind::RankedPingPopup)
		{
			return true;
		}
		if (!g_quickChatBanner.empty() && now < g_quickChatUntil)
			return true;
		if (!g_roomRulesToast.empty() && now < g_roomRulesToastUntil)
			return true;
		const bool onOnlineCss = g_onlineCssSession && g_onCssLive &&
			!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
			(st != State::LaunchingMatch && st != State::InMatchRollback && st != State::StageStriking);
		if (onOnlineCss)
			return true;
		if (st == State::InMatchRollback)
		{
			if (g_activeSetup.startNetSession)
				return true;
			if (g_inMeleeScene.load(std::memory_order_acquire))
			{
				const bool rankedBlind = g_activeSetup.rankedMode && IsRankedOpponentBlind();
				for (uint32_t s = 0u; s < 8u; ++s)
				{
					if (g_activeSetup.players[s].active && (!g_activeSetup.players[s].displayName.empty() || rankedBlind))
						return true;
				}
			}
		}
		return false;
	}

	bool IsGameplayRollbackEnvSet()
	{
		const char* v = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
		if (v && std::strcmp(v, "0") == 0)
			return false;
		return IsForGloryMode() || Rollback::IsEnabled() || (v && v[0] && v[0] != '0') || IsSelfTestEnvSet();
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool IsGameplayRollbackEnabled()
	{
		return g_enabled.load(std::memory_order_relaxed);
	}

	bool IsGameplayRollbackEligible()
	{
		return g_eligible.load(std::memory_order_relaxed);
	}

	State GetState()
	{
		return g_state.load(std::memory_order_acquire);
	}

	MatchLifecyclePhase GetMatchLifecyclePhase() noexcept
	{
		return g_lifecyclePhase.load(std::memory_order_acquire);
	}

	const char* StateToString(State s)
	{
		switch (s)
		{
		case State::Disabled:        return "disabled";
		case State::Booting:         return "booting";
		case State::LocalCssIdle:    return "local_css_idle";
		case State::Searching:       return "searching";
		case State::RankedCharPick:  return "ranked_char_pick";
		case State::StageStriking:   return "stage_striking";
		case State::LaunchingMatch:  return "launching_match";
		case State::InMatchRollback: return "in_match_rollback";
		case State::ReturningToCss:  return "returning_to_css";
		}
		return "unknown";
	}


	std::string GetCurrentSceneName()
	{
		std::lock_guard lk(g_mtx);
		return g_currentScene;
	}


	uint8_t GetActiveHumanSlotMask()
	{
		return g_activeHumanSlotMask.load(std::memory_order_acquire);
	}

	uint8_t GetGcSlotMask()
	{
		return g_gcSlotMask.load(std::memory_order_acquire);
	}

	bool IsLocalPreferringGcAdapter()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube;
	}

	void SetLocalInputDelay(int delay)
	{
		Rollback::SetUserInputDelay(std::clamp(delay, 0, 9));
	}

	void SetTestKeyConfig(bool enabled, const std::array<uint8_t, 60>& kc)
	{
		std::lock_guard lk(g_mtx);
		g_testKeyConfigOverride = enabled;
		if (enabled)
		{
			g_testKeyConfig = kc;
			g_hasRememberedKeyConfig = true;
			g_rememberedKeyConfig = kc;
		}
		else
		{
			g_testKeyConfig.fill(0);
		}
	}

	LocalPadSource GetActiveLocalPadSource()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
	}

	uint32_t GetActiveLocalGcPort()
	{
		return g_activeLocalGcPort.load(std::memory_order_acquire);
	}


	bool RequestMatchLaunch(const MatchSetup& setup)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
			return false;
		MatchSetup resolved = setup;
		ResolveRandomFighters(resolved, "launch-" + std::to_string(resolved.matchSeed));
		ResolveColorClashes(resolved);
		std::lock_guard lk(g_mtx);
		g_queuedSetup = std::move(resolved);
		g_activeMatchSeedAtomic.store(g_queuedSetup.matchSeed, std::memory_order_release);
		g_pendingLaunch = true;
		return true;
	}

	void RequestReturnToCss()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			g_abortingToCss.store(true, std::memory_order_release);
			g_loggedUnpausedAbort.store(false, std::memory_order_release);
			g_loggedLrasFadeAbort.store(false, std::memory_order_release);
			g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
			const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
			if (bc >= 0x10000000u)
				ApplyMeleeAbortFlags(bc);
		}
		std::lock_guard lk(g_mtx);
		g_pendingReturnToCss = true;
		g_abortReturnDeadlineFrame = Rollback::GetBootSwapCount() + kAbortReturnFallbackDeadlineFrames;
	}

	static bool StartMatchmakingInternal(BrawlOnlineCore::SearchMode mode, const std::string& connectCode, bool allowPracticeQueue)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		// Fail closed outside Booting / CssInteractive or while inside MeleeScene (prevents #50 white-screen hijack).
		if (!CanStartMatchmaking(GetMatchLifecyclePhase(), g_inMeleeScene.load(std::memory_order_acquire)))
			return false;
		EnsureBrawlOnlineCoreInit();
		// If transitioning from a preserved between-game paired CSS transport into fresh matchmaking
		// (e.g. Direct Game 2 START or Unranked START), close the idle peer transport silently so the
		// partner still picking their character on CSS does not receive a spurious disconnect notice.
		bool hadPreservedPeer = false;
		{
			std::lock_guard lk(g_mtx);
			hadPreservedPeer = g_pairedCssPeerActive;
			if (hadPreservedPeer)
			{
				g_pairedCssPeerActive = false;
				g_pairedCssOpponentName.clear();
				g_pairedCssLocalReady = false;
				g_pairedCssRemoteReady = false;
			}
		}
		if (hadPreservedPeer)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
				ForGloryOnline::CoreBackend::ShutdownPreservedTransportSilently();
#endif
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::NotifyMatchSessionEnded();
			BumpFilterSnapEpoch();
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			smash4_online::MatchQueueMode qmode = smash4_online::MatchQueueMode::kForGlory1v1;
			if (mode == BrawlOnlineCore::SearchMode::Ranked) qmode = smash4_online::MatchQueueMode::kRanked1v1;
			else if (mode == BrawlOnlineCore::SearchMode::Direct) qmode = smash4_online::MatchQueueMode::kDirect;
			else if (mode == BrawlOnlineCore::SearchMode::Twos || mode == BrawlOnlineCore::SearchMode::Teams)
				qmode = smash4_online::MatchQueueMode::kForGloryTeam;
			std::string gateNotice;
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
			{
				std::lock_guard lk(g_mtx);
				g_deferredQueue.Clear();
				g_onlineCssLock = false;
				SetTransientCssErrorLocked(gateNotice);
				return false;
			}
		}
#endif
		const bool hasBase = Rollback::HasBaseSnapshot();
		bool deferred = false;
		bool prevOnlineCssSession = false;
		bool inRoomNow = false;
		bool canPracticeQueue = false;
		{
			std::lock_guard lk(g_mtx);
			prevOnlineCssSession = g_onlineCssSession;
			g_pairedRematchState = PairedRematchState::Idle;
			g_activeSearchMode = mode;
			g_activeConnectCode = connectCode;
			g_searchStartedAt = std::chrono::steady_clock::now();
			g_onlineCssSession = true;
			g_onlineCssLock = true;
			g_onlineCssTransientError.clear();
			inRoomNow = g_inRoomSessionMode;
			const auto action = g_deferredQueue.Request(hasBase, mode, connectCode, allowPracticeQueue);
			deferred = (action == QueueDispatchAction::DeferUntilBaseSnapshot);
			canPracticeQueue = !deferred &&
			                   allowPracticeQueue &&
			                   !inRoomNow &&
			                   !g_inPracticeQueue.load(std::memory_order_acquire) &&
			                   (mode == BrawlOnlineCore::SearchMode::Unranked || mode == BrawlOnlineCore::SearchMode::Ranked) &&
			                   hasBase &&
			                   g_hasPracticeUpdateMatchState &&
			                   g_hasPracticeActivateHelpers &&
			                   g_hasBuildMatchFromCss &&
			                   g_hasStateQueueClear &&
			                   g_hasStateQueuePush &&
			                   g_hasReplaceSceneIfNamed &&
			                   g_hasScenePush &&
			                   g_hasSceneReqSetName;
		}
		if (deferred)
		{
			TransitionPhase(MatchLifecyclePhase::Searching);
			g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
			BumpFilterSnapEpoch();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4Online] Deferred SM4M queue start (mode={}) until CSS BaseSnapshot is ready",
				static_cast<int>(mode));
			return true;
		}
		if (!BrawlOnlineCore::StartSearch(mode, connectCode))
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssSession = prevOnlineCssSession;
			g_onlineCssLock = false;
			SetTransientCssErrorLocked("Could not start matchmaking (sign in via launcher)");
			return false;
		}
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		TransitionPhase(MatchLifecyclePhase::Searching);
		g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
		BumpFilterSnapEpoch();
		if (canPracticeQueue)
			g_pendingEnterPractice.store(true, std::memory_order_release);
		UpdateOnlineCssMsbtOverrides();
		return true;
	}

	bool StartMatchmaking(BrawlOnlineCore::SearchMode mode, const std::string& connectCode)
	{
		return StartMatchmakingInternal(mode, connectCode, true);
	}

	void CancelMatchmaking()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::CancelSearch();
		g_pendingEnterPractice.store(false, std::memory_order_release);
		const bool inPracticeNow = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool awaitingPracticeNow = g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel);
		const bool wasInPractice = NeedsPracticeExitToCss(inPracticeNow, awaitingPracticeNow);
		if (wasInPractice)
			g_pendingExitPracticeToCss.store(true, std::memory_order_release);
		BrawlOnlineCore::SearchMode modeCopy = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			modeCopy = g_activeSearchMode;
			g_deferredQueue.Clear();
			g_onlineCssLock = wasInPractice;
			g_pairedCssLocalReady = false;
			g_onlineCssTransientError.clear();
		}
		if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Searching)
			TransitionPhase(Rollback::HasBaseSnapshot() ? MatchLifecyclePhase::CssInteractive : MatchLifecyclePhase::Booting);
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] CancelMatchmaking (mode={}, inPractice={}, awaitingPractice={})",
			static_cast<int>(modeCopy), inPracticeNow ? 1 : 0, awaitingPracticeNow ? 1 : 0);
	}

	void DisconnectPairedPeerStayOnCss(bool remoteInitiated) noexcept
	{
		std::string oppName;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoom = false;
		bool wasSearching = (g_state.load(std::memory_order_acquire) == State::Searching);
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			mode = g_activeSearchMode;
			if (inRoom || mode == BrawlOnlineCore::SearchMode::Ranked)
				return;
			if (!g_pairedCssOpponentName.empty())
				oppName = g_pairedCssOpponentName;
			else if (!g_directOpponentName.empty())
				oppName = g_directOpponentName;
			else
			{
				for (const auto& p : g_activeHandover.players)
				{
					if (!p.isLocal && !p.displayName.empty())
					{
						oppName = p.displayName;
						break;
					}
				}
			}
		}
		if (oppName.empty())
			oppName = "Opponent";

		if (!remoteInitiated)
		{
			// Notify any peer waiting on Direct StageSelectScene immediately (3x S4SS peer-leave burst)
			// and send 3x kDisconnect burst over the preserved WiiuNetAdapter transport.
			SendS4ssPeerLeaveBurst();
			CloseS4ssSocket();
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (wasSearching)
					BrawlOnlineCore::CancelSearch();
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
		}
		else
		{
			CloseS4ssSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
				ForGloryOnline::CoreBackend::ShutdownPreservedTransportSilently();
#endif
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (wasSearching)
					BrawlOnlineCore::CancelSearch();
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
		}

		g_pendingEnterPractice.store(false, std::memory_order_release);
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
		for (auto& s : g_srcInput)
			s.holdZ.Reset(/*keepWaitRelease=*/!remoteInitiated);

		{
			std::lock_guard lk(g_mtx);
			// Stay on Online CSS with local coin/fighter and MRU recent codes preserved,
			// but unlock fighter selection and clear paired / Direct-latched peer state.
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedRematchCount = 0u;
			g_pairedLastStageId = 0xFFu;
			g_pairedOpponentName.clear();
			g_holdZTracker.Reset();
			g_charPickActive = false;
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			g_charPickPeerName.clear();
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_onlineCssLock = false;
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_hasPendingNetHandover = false;
			g_pendingNetHandover = {};
			g_pendingReenterStageSelectAfterCss = false;
			g_deferredQueue.Clear();
			g_sssAnyonePicksCoord.Clear();
			g_sssPageSyncCrdt.Clear();
			g_cssMsbtRefreshPending = true;
			if (remoteInitiated)
				SetTransientCssErrorLocked(oppName + " disconnected", 4);
			else
				g_onlineCssTransientError.clear();
		}

		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		if (curPhase == MatchLifecyclePhase::Searching ||
		    curPhase == MatchLifecyclePhase::ReturningToCss ||
		    curPhase == MatchLifecyclePhase::StageStriking)
		{
			TransitionPhase(Rollback::HasBaseSnapshot() ? MatchLifecyclePhase::CssInteractive : MatchLifecyclePhase::Booting);
		}
		g_pendingCssSfx.store(2u, std::memory_order_release);
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Slippi Hold-Z CSS disconnect complete (remote={}, mode={}, peer='{}') - stayed on unlocked CSS",
			remoteInitiated ? 1 : 0, static_cast<int>(mode), oppName);
	}


	OverlayHudState GetOverlayHudState()
	{
		OverlayHudState out{};
		if (!g_enabled.load(std::memory_order_relaxed))
			return out;
		out.active = true;
		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		out.state = MatchLifecyclePhaseToState(curPhase);

		const auto netHud = (out.state == State::InMatchRollback) ? Rollback::GetNetHudMetrics() : Rollback::NetHudMetrics{};
		const auto now = std::chrono::steady_clock::now();
		BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
		std::string code;
		std::chrono::steady_clock::time_point searchStart{};
		std::string transientErr;
		int activeLocalSlot = 0;
		std::string activeMatchId;
		MatchSetup snapSetup{};
		{
			std::lock_guard lk(g_mtx);
			sm = g_activeSearchMode;
			code = g_activeConnectCode;
			searchStart = g_searchStartedAt;
			out.searchMode = sm;
			out.onlineCssSession = g_onlineCssSession;
			out.onOnlineCss = !g_inNativeRuleFlow.load(std::memory_order_acquire) &&
				CanRouteOnlineCssInput(curPhase, g_onlineCssSession, g_onCssLive, g_inMeleeScene.load(std::memory_order_acquire));
			out.inRoomMode = g_inRoomSessionMode;
			out.inPracticeQueue = g_inPracticeQueue.load(std::memory_order_acquire);
			out.cssLocked = g_onlineCssLock || (out.state == State::Searching) || g_roomLocalReady || g_pairedCssLocalReady;
			out.localCoinPlaced = g_localCoinPlaced;
			out.localFighterId = g_localLiveFighterId;
			out.localCostumeId = g_localLiveCostumeId;
			out.targetCode = code;
			const uint32_t activeVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
			const int32_t activeViewId = g_activeMenuViewId.load(std::memory_order_acquire);
			if (ShouldAutoDismissWithFriendsModal(
			        g_codePrompt,
			        g_currentScene,
			        activeVtbl,
			        activeViewId,
			        out.state))
			{
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Auto-dismissing WithFriendsMenu (scene='{}', vtbl=0x{:08x}, viewId={}, state={})",
					g_currentScene, activeVtbl, activeViewId, static_cast<int>(out.state));
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				BumpFilterSnapEpoch();
			}
			out.codePrompt = g_codePrompt;
			out.codePromptError = g_codePromptError;
			out.roomLocalReady = g_roomLocalReady;
			out.roomBarFocused = g_roomBarFocused;
			out.roomBarFocusIdx = g_roomBarFocusIdx;
			if (g_directKickHoldSlot >= 0)
			{
				out.roomKickHoldSlot = g_directKickHoldSlot;
				out.roomKickHoldProgress = std::min(1.0f, static_cast<float>(g_directKickHoldFrames) / 48.0f);
			}
			else
			{
				out.roomKickHoldSlot = g_roomKickHoldSlot;
				out.roomKickHoldProgress = (g_roomKickHoldSlot >= 0) ? std::min(1.0f, static_cast<float>(g_roomKickHoldFrames) / 48.0f) : 0.0f;
			}
			out.roomRules = g_roomRules;
			out.roomRulesTab = g_roomRulesTab;
			out.roomStageSwitchCursor = g_roomStageSwitchCursor;
			if (!g_roomRulesToast.empty() && now < g_roomRulesToastUntil)
				out.roomRulesToast = g_roomRulesToast;
			out.availableRulesets = g_availableRulesets;
			out.selectedRulesetIdx = g_selectedRulesetIdx;
			out.localInputDelay = Rollback::GetEffectiveInputDelay();
			out.withFriendsCursor = g_withFriendsCursor;
			out.roomRulesCursor = g_roomRulesCursor;
			out.pingPopupCursor = g_pingPopupCursor;
			out.pingCheckMySubmitted = (g_pingCheckActive && g_pingCheckMyAnswer != 0u);
			out.pingCheckWaitingPeer = (g_pingCheckActive && g_pingCheckMyAnswer == 1u && g_pingCheckPeerAnswer == 0u);
			out.keypadText = g_keypadText;
			out.keypadGhostSuffix = g_keypadGhostSuffix;
			out.keypadSuggestionFull = g_keypadSuggestionFull;
			out.keypadCursorRow = g_keypadRow;
			out.keypadCursorCol = g_keypadCol;
			out.recentCodes = g_recentCodes;
			out.recentCodeIdx = g_recentCodeIdx;
			if (g_onlineMenuBlockedNotice && now < g_onlineMenuBannerUntil)
			{
				out.onlineMenuBlockedNotice = true;
				out.onlineMenuBannerText = g_onlineMenuBannerText;
			}
			if (out.roomBarFocused)
			{
				static constexpr const char* kBarTips[4] = {
					"Room Rules & Set Format",
					"Cycle Teams Mode (Host)",
					"Cycle Room Visibility (Host)",
					"Toggle Sit Out / Play",
				};
				if (out.roomBarFocusIdx >= 0 && out.roomBarFocusIdx < 4)
					out.roomBarHoverTooltip = kBarTips[out.roomBarFocusIdx];
				else if (out.roomBarFocusIdx >= 4 && out.roomBarFocusIdx < 8)
					out.roomBarHoverTooltip = "P" + std::to_string(out.roomBarFocusIdx - 3) + ": Hold A to Kick / Click to Toggle";
			}
			out.inMatchNet = (out.state == State::InMatchRollback && g_activeSetup.startNetSession);
			const bool rankedBlind = g_activeSetup.rankedMode && IsRankedOpponentBlind();
			out.rankedBlindActive = rankedBlind;
			activeLocalSlot = (!g_activeHandover.matchId.empty())
				? std::clamp(g_activeHandover.localSlot, 0, 7)
				: ((g_inRoomSessionMode && g_lastRoomLocalSlot >= 0) ? g_lastRoomLocalSlot : 0);
			activeMatchId = g_activeHandover.matchId;
			snapSetup = g_activeSetup;
			if (out.state == State::InMatchRollback && g_inMeleeScene.load(std::memory_order_acquire))
			{
				bool hasOnlinePlayerIdentity = g_activeSetup.startNetSession || g_onlineCssSession ||
					g_inRoomSessionMode || !g_activeHandover.matchId.empty();
				if (!hasOnlinePlayerIdentity)
				{
					for (uint32_t s = 0u; s < 8u; ++s)
					{
						if (g_activeSetup.players[s].active && !g_activeSetup.players[s].displayName.empty())
						{
							hasOnlinePlayerIdentity = true;
							break;
						}
					}
				}
				if (hasOnlinePlayerIdentity)
				{
					uint8_t hudCount = 0u;
					for (uint32_t s = 0u; s < 8u && hudCount < 8u; ++s)
					{
						const auto& ps = g_activeSetup.players[s];
						if (!ps.active)
							continue;
						auto& dst = out.matchHudPlayers[hudCount++];
						dst.active = true;
						dst.slot = static_cast<uint8_t>(s);
						dst.teamId = ps.teamId;
						dst.isTeamBattle = g_activeSetup.teamBattle;
						if (rankedBlind && static_cast<int>(s) != activeLocalSlot)
						{
							dst.displayName = "[Hidden]";
							dst.connectCode.clear();
						}
						else
						{
							// BrawlOnline match_hud.cpp parity: Display Name ONLY under percent HUD (zero connect code).
							dst.displayName = !ps.displayName.empty() ? ps.displayName : ps.connectCode;
							dst.connectCode.clear();
						}
					}
					out.matchHudPlayerCount = hudCount;
				}
			}
			out.setGameNumber = std::max<uint32_t>(1u, g_activeGameNumber);
			out.setWinsP1 = g_setWins[0];
			out.setWinsP2 = g_setWins[1];
			const bool matchDecided = ShouldSuppressDisconnectUi(curPhase, g_activeGameNumber, g_recordedResultForGame);
			out.peerDisconnected = !matchDecided && (g_peerDisconnectedLatched || netHud.peerDisconnected);
			out.disconnectCountdownFrames = matchDecided ? 0 : g_disconnectCountdownFrames;
			out.inTwosPartyMode = g_inTwosPartyMode;
			out.directPeerConnected = g_directPeerConnected;
			const bool pairedActive = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			out.pairedRematchActive = pairedActive;
			out.pairedLocalReady = pairedActive && g_charPickMyLocked;
			out.pairedPeerReady = pairedActive && g_charPickPeerLocked;
			out.pairedPeerFighterId = pairedActive ? g_charPickPeerFighter : 0xFFu;
			out.pairedPeerCostumeId = pairedActive ? g_charPickPeerCostume : 0u;
			out.holdZDisconnectProgress = pairedActive ? g_holdZTracker.Progress() : 0.0f;
			out.pairedGamesPlayed = g_pairedRematchCount;
			out.pairedCssPeerActive = pairedActive || g_pairedCssPeerActive;
			const bool pairedNow = pairedActive || g_pairedCssPeerActive || g_directPeerConnected;
			const bool directCodeLatched = !g_activeConnectCode.empty();
			const bool searchingUnpaired = (out.state == State::Searching) && !pairedNow;
			const bool qcOpenNow = g_quickChatOpen.load(std::memory_order_acquire);
			out.cssDisconnectPillActive = !pairedActive && CanHoldZDisconnectOnCss(
				out.onOnlineCss, out.inRoomMode, sm, g_codePrompt, qcOpenNow,
				pairedNow, directCodeLatched, searchingUnpaired);
			out.cssDisconnectHoldProgress = out.cssDisconnectPillActive
				? std::clamp(
					static_cast<float>(g_cssDisconnectHoldFrames.load(std::memory_order_acquire)) /
					static_cast<float>(kCssDisconnectHoldFrames),
					0.0f, 1.0f)
				: 0.0f;
			if (pairedActive && !g_pairedOpponentName.empty())
				out.opponentName = g_pairedOpponentName;
			else if (out.onOnlineCss && out.opponentName.empty())
			{
				if (!g_pairedCssOpponentName.empty())
					out.opponentName = g_pairedCssOpponentName;
				else if (!g_directOpponentName.empty())
					out.opponentName = g_directOpponentName;
			}
			out.pingCheckRttMs = g_pingCheckMeasuredMs;
			if (g_pingCheckActive)
			{
				const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - g_pingCheckOpenedAt).count();
				out.pingCheckSecondsLeft = static_cast<int>(std::clamp<long long>(15 - elapsed, 0, 15));
			}
			out.charPickActive = g_charPickActive;
			out.charPickMyLocked = g_charPickMyLocked;
			out.charPickPeerLocked = g_charPickPeerLocked;
			if (g_charPickActive)
			{
				const int mySlot = g_charPickHandover.localSlot;
				out.charPickTurnSlot = (g_charPickWinnerSlot < 0) ? mySlot
					: ((g_charPickPeerFighter == 0xFFu) ? g_charPickWinnerSlot : mySlot);
				const auto rem = std::chrono::duration_cast<std::chrono::seconds>(g_charPickDeadline - now).count();
				out.charPickSeconds = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				if (g_charPickPeerFighter != 0xFFu)
					out.charPickWinnerFighter = Smash4FighterName(g_charPickPeerFighter);
			}
			out.desyncDetectedInGame = g_desyncDetectedInGame;
			out.desyncRecoveryCount = g_desyncRecoveryCount;
			out.desyncCountdownFrames = g_desyncCountdownFrames;
			out.pauseQuitHintFrames = g_pauseQuitHintFrames.load(std::memory_order_acquire);
			out.localPadIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
			if (!g_quickChatBanner.empty() && now < g_quickChatUntil)
				out.quickChatBanner = g_quickChatBanner;
			if (!g_onlineCssTransientError.empty() && now < g_onlineCssErrorUntil)
				transientErr = g_onlineCssTransientError;
		}
		if (out.inMatchNet)
		{
			if (!netHud.remoteName.empty())
				out.opponentName = netHud.remoteName;
			if (!netHud.remoteCode.empty())
				out.opponentCode = netHud.remoteCode;
			out.opponentPingMs = netHud.avgPingMs;
			out.liveJitterMs = netHud.jitterMs;
			out.liveNetRoute = netHud.route;
			out.rollbackDepth = static_cast<int>(netHud.maxRollbackDepth);
			out.inputDelay = netHud.inputDelay;
		}
		{
			static const bool kShowAdvNetStats = []() {
#if defined(ENABLE_4GLORY_PLUGIN)
				const char* envVal = std::getenv("FORGLORY_ADVANCED_NET_STATS");
				return ForGloryOnline::ResolveShowAdvancedNetStats(false, envVal);
#else
				return false;
#endif
			}();
			out.showAdvancedNetStats = kShowAdvNetStats;
		}
		out.preMatchWaitingPeer = g_preMatchWaitingPeer.load(std::memory_order_acquire);
		out.preMatchWaitSeconds = static_cast<uint32_t>(g_preMatchWaitElapsedMs.load(std::memory_order_acquire) / 1000ull);
		out.liveSimFrame = netHud.simFrame;
		out.liveStallMs = netHud.stallMs;
		if (out.preMatchWaitingPeer)
		{
			if (out.opponentPingMs < 0 && netHud.avgPingMs >= 0)
				out.opponentPingMs = netHud.avgPingMs;
			if (out.opponentName.empty())
			{
				if (!netHud.remoteName.empty())
				{
					out.opponentName = netHud.remoteName;
				}
				else
				{
					std::lock_guard lk(g_mtx);
					if (!g_rankedOpponentName.empty())
						out.opponentName = g_rankedOpponentName;
					else if (!g_pairedOpponentName.empty())
						out.opponentName = g_pairedOpponentName;
					else if (!g_directOpponentName.empty())
						out.opponentName = g_directOpponentName;
					else if (g_hasActiveHandover)
					{
						int remoteCount = 0;
						std::string firstRemote;
						for (const auto& p : g_activeHandover.players)
						{
							if (p.isLocal)
								continue;
							++remoteCount;
							if (firstRemote.empty() && !p.displayName.empty())
								firstRemote = p.displayName;
						}
						out.opponentName = (remoteCount > 1) ? "players" : firstRemote;
					}
				}
			}
		}

		if (out.codePrompt == CodePromptKind::WithFriendsMenu)
		{
			out.codePromptTitle = std::string(BrandName()) + " - With Friends";
			out.codePromptHint = "Choose Direct 1v1, Create Room, or Join Room (2-4P Rollback)";
		}
		else if (out.codePrompt == CodePromptKind::DirectConnectCode)
		{
			out.codePromptTitle = "DIRECT 1V1 - CONNECT CODE";
			out.codePromptHint = "Enter opponent connect code (e.g. ABCD#123)";
		}
		else if (out.codePrompt == CodePromptKind::JoinRoomCode)
		{
			out.codePromptTitle = "JOIN ROOM - ROOM CODE";
			out.codePromptHint = "Enter 6-character room code (e.g. BMEMY7)";
		}
		else if (out.codePrompt == CodePromptKind::RoomRulesModal)
		{
			out.codePromptTitle = "ROOM RULES & SET FORMAT";
			out.codePromptHint = "Configure set format, stage choice, stocks & timer";
		}
		else if (out.codePrompt == CodePromptKind::RankedPingPopup)
		{
			out.codePromptTitle = "HIGH PING WARNING";
			out.codePromptHint = "Connection ping is high. Play anyway or cancel without penalty?";
		}
		else if (out.codePrompt == CodePromptKind::RulesetCode)
		{
			out.codePromptTitle = "RULESET CODE";
			out.codePromptHint = "Enter 6-letter ruleset code (consonants only)";
		}

		BrawlOnlineCore::SearchStatus st{};
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			out.loggedIn = acc.loggedIn;
			out.accountName = acc.displayName;
			out.connectCode = acc.connectCode;
			out.rankedRating = acc.rankedRating;
			out.showRank = acc.showRank;
			const auto rk = BrawlOnlineCore::GetRankedRankInfo();
			out.rankedSetsPlayed = rk.setsPlayed;
			out.rankedRatingReady = (rk.state == 2u);
			if (rk.state == 2u)
			{
				if (rk.rating > 0.0f)
					out.rankedRating = rk.rating;
				out.hasRankedRatingChange = rk.hasChange;
				out.rankedRatingChange = rk.change;
			}
			if (acc.loggedIn)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
				{
					out.accountTag = smash4_online::plugins::format_online_menu_header(acc.displayName, acc.connectCode);
				}
				else
#endif
				{
					out.accountTag = acc.displayName;
					if (!acc.connectCode.empty() && acc.connectCode != acc.displayName)
						out.accountTag += " (" + acc.connectCode + ")";
				}
				if (acc.rankedRating > 0.0f)
					out.accountTag += "  " + std::to_string(static_cast<int>(acc.rankedRating + 0.5f)) + " Elo";
			}
			else
			{
				out.accountTag = std::string(BrandName()) + " (Sign in via launcher)";
			}

			st = BrawlOnlineCore::GetSearchStatus();
			if (!st.errorMessage.empty())
				out.errorLine = st.errorMessage;
			if (st.match.has_value())
			{
				for (const auto& p : st.match->players)
				{
					if (!p.isLocal)
					{
						out.opponentName = p.displayName;
						out.opponentCode = p.connectCode;
						break;
					}
				}
			}

			// Milestone 3: Room summary (matches docs/design/rooms.md - hides code when Invite-only)
			const auto room = GetEffectiveRoomSnapshot();
			out.roomSnapshot = room;
			if (room.inRoom || room.joining)
			{
				int occ = 0, rdy = 0, openCnt = 0;
				for (const auto& sl : room.slots)
				{
					if (sl.open) ++openCnt;
					if (sl.occupied) { ++occ; if (sl.ready) ++rdy; }
				}
				if (room.inRoom)
				{
					const std::string codeStr = (!room.inviteOnly && !room.code.empty()) ? (" " + room.code) : " (Invite Only)";
					out.roomSummary = "Room" + codeStr + " [" + std::to_string(occ) + "/" + std::to_string(std::max(openCnt, 2)) + ", " + std::to_string(rdy) + " ready]";
					if (!room.statusText.empty())
						out.roomSummary += " - " + room.statusText;
				}
				else
				{
					out.roomSummary = room.statusText.empty() ? "Connecting to room..." : room.statusText;
				}
				if (room.error && !room.statusText.empty())
					out.errorLine = room.statusText;
			}

			// Milestone 3: Stage Striking & Counterpicking line
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (ss.active)
			{
				std::string line = !ss.text.empty() ? ss.text : (ss.myTurn ? "Your turn" : "Opponent's turn");
				if (ss.seconds > 0)
					line += " (" + std::to_string(ss.seconds) + "s)";
				if (!ss.selectable.empty())
				{
					line += " [";
					for (size_t i = 0; i < ss.selectable.size(); ++i)
					{
						if (i > 0) line += ", ";
						line += Smash4StageShortName(ss.selectable[i]);
					}
					line += "]";
				}
				out.stageStrikeLine = std::move(line);
				std::lock_guard lk(g_mtx);
				for (int s = 0; s < 4; ++s)
				{
					const auto& ps = g_activeSetup.players[s];
					if (!ps.active)
						continue;
					out.sssSlotActive[s] = true;
					out.sssPlayerNames[s] = !ps.displayName.empty() ? ps.displayName
						: (!ps.nametag.empty() ? ps.nametag : ("P" + std::to_string(s + 1)));
					out.sssFighterNames[s] = (ps.fighterId != 0xFFu) ? Smash4FighterName(ps.fighterId) : "Random";
				}
				if (!ss.dsrLocked.empty())
				{
					std::string dsr;
					for (size_t i = 0; i < ss.dsrLocked.size(); ++i)
					{
						if (i > 0) dsr += ", ";
						dsr += Smash4StageShortName(ss.dsrLocked[i]);
					}
					out.sssDsrLockedText = "DSR Locked: " + dsr;
				}
				out.sssDsrLockedStages = ss.dsrLocked;
				out.sssStruckStages = ss.struck;
				out.sssRemoteHoverStageId = -1;
				out.sssRemoteHoverSlot = -1;
				std::string hov;
				const int mySssSlot = g_hasActiveHandover ? g_activeHandover.localSlot : -1;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid || g_s4ssRemoteHover[s].stageId == 0xFFu)
						continue;
					if (out.sssRemoteHoverStageId < 0 && s != mySssSlot)
					{
						out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
						out.sssRemoteHoverSlot = s;
					}
					if (!hov.empty()) hov += "  |  ";
					hov += "P" + std::to_string(s + 1) + ": " + Smash4StageShortName(g_s4ssRemoteHover[s].stageId) +
						(g_s4ssRemoteHover[s].isOmega ? " [Ω]" : "");
				}
				if (out.sssRemoteHoverStageId < 0)
				{
					for (int s = 0; s < 4; ++s)
					{
						if (g_s4ssRemoteHover[s].valid && g_s4ssRemoteHover[s].stageId != 0xFFu)
						{
							out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
							out.sssRemoteHoverSlot = s;
							break;
						}
					}
				}
				out.sssRemoteHoverText = std::move(hov);
				if (ss.anyonePicks)
				{
					out.sssLegendText = "A: Pick Stage  |  START: Random  |  L/R: Pages";
				}
				else
				{
					out.sssLegendText = ss.myTurn
						? (ss.isStriking ? "X: Strike Starter" : (ss.type == BrawlOnlineCore::StageStepType::Ban ? "X: Ban Stage" : "A: Pick Stage"))
						: "Waiting for opponent...";
					if (out.inRoomMode && ss.myTurn && !ss.isStriking && ss.type == BrawlOnlineCore::StageStepType::Pick &&
					    ss.alternateStages)
						out.sssLegendText += "  |  Y: Omega";
				}
			}

			// Independent Stage Select cursors (Direct 1v1, Rooms, and Ranked SSS)
			if (g_inOnlineStageStrike.load(std::memory_order_acquire) || out.state == State::StageStriking)
			{
				const uint64_t nowMs = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
				out.sssCursors.active = true;
				out.sssCursors.nowMs = nowMs;
				out.sssCursors.localPage = g_s4ssLocalCursorPage.load(std::memory_order_relaxed);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
				{
					out.sssCursors.rankedModal = true;
					out.sssCursors.isLocalTurn = ForGloryOnline::Extensions::CanLocalSlotActOnRankedSss();
				}
#endif
				float lnx = -1.0f;
				float lny = -1.0f;
				if (g_s4ssLocalCursorValid.load(std::memory_order_acquire) &&
				    DecodeSssCursorCoord(g_s4ssLocalCursorX.load(std::memory_order_relaxed), lnx) &&
				    DecodeSssCursorCoord(g_s4ssLocalCursorY.load(std::memory_order_relaxed), lny) &&
				    !(lnx == 0.0f && lny == 0.0f))
				{
					out.sssCursors.localValid = true;
					out.sssCursors.localNormX = lnx;
					out.sssCursors.localNormY = lny;
				}
				std::lock_guard lk(g_mtx);
				int mySlot = 0;
				if (g_hasPendingNetHandover)
					mySlot = g_pendingNetHandover.localSlot;
				else if (g_hasActiveHandover)
					mySlot = g_activeHandover.localSlot;
				else if (g_sssAnyonePicksCoord.active)
					mySlot = static_cast<int>(g_sssAnyonePicksCoord.localSlot);
				out.sssCursors.localSlot = std::clamp(mySlot, 0, 3);
				bool isDoublesSss = g_activeSetup.teamBattle;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSss2v2TeamsActive())
					isDoublesSss = true;
#endif
				out.sssCursors.teamBattle = isDoublesSss;
				for (int s = 0; s < 4; ++s)
				{
					out.sssCursors.slotTeamIds[s] = g_activeSetup.players[s].active
						? g_activeSetup.players[s].teamId
						: static_cast<uint8_t>(s);
					const auto& rh = g_s4ssRemoteHover[s];
					float rnx = -1.0f;
					float rny = -1.0f;
					if (s != out.sssCursors.localSlot && rh.hasCursor &&
					    DecodeSssCursorCoord(rh.cursorX, rnx) &&
					    DecodeSssCursorCoord(rh.cursorY, rny) &&
					    !(rnx == 0.0f && rny == 0.0f))
					{
						out.sssCursors.remotes[s].valid = true;
						out.sssCursors.remotes[s].normX = rnx;
						out.sssCursors.remotes[s].normY = rny;
						out.sssCursors.remotes[s].page = rh.cursorPage;
						out.sssCursors.remotes[s].lastSeenMs = rh.lastCursorMs;
						out.sssCursors.remotes[s].isOmega = (rh.isOmega != 0u);
					}
				}
			}

			// Muted dark transition curtain during launcher join-room.json / direct CSS boot
			if (g_bootJoinCurtainActive.load(std::memory_order_acquire))
			{
				const auto nowTp = std::chrono::steady_clock::now();
				bool fading = false;
				uint64_t armedMs = 0u;
				uint64_t fadeMs = 0u;
				std::string label;
				{
					std::lock_guard lk(g_mtx);
					fading = g_bootJoinCurtainFading;
					if (nowTp >= g_bootJoinCurtainArmedAt)
						armedMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - g_bootJoinCurtainArmedAt).count());
					if (fading && nowTp >= g_bootJoinCurtainFadeStartAt)
						fadeMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - g_bootJoinCurtainFadeStartAt).count());
					label = g_bootJoinCurtainLabel;
				}
				const float alpha = ComputeBootJoinCurtainAlpha(true, fading, armedMs, fadeMs);
				if (alpha <= 0.001f)
				{
					ClearBootJoinCurtain();
				}
				else
				{
					out.bootJoinCurtainAlpha = alpha;
					out.bootJoinCurtainLabel = std::move(label);
				}
			}

			out.cssChromePlan = Smash4Theme::GetCssChromePlan();
			out.cssHeaderLine1 = g_cssHeaderLine1;
			out.cssHeaderLine2 = g_cssHeaderLine2;
			out.cssHeaderCanCycleVis = out.inRoomMode && (!out.roomSnapshot.inRoom || out.roomSnapshot.isHost);
			if (out.onOnlineCss && !out.inRoomMode && sm == BrawlOnlineCore::SearchMode::Direct &&
			    !out.pairedRematchActive && !out.charPickActive && !g_onlineCssLock &&
			    out.codePrompt == CodePromptKind::None)
			{
				out.cssDirectStatusPill = FormatDirectCssStatusPill(
					g_directPeerConnected, g_directOpponentName, g_activeConnectCode);
			}

			// Milestone 3: QuickChat wheel state & recent chat feed
			std::string sentQc;
			const auto qc = BrawlOnlineCore::QuickChatTick(sentQc);
			out.quickChatSinceMs = qc.sinceMs;
			out.quickChatLastPressMs = qc.lastPressMs;
			out.quickChatNowMs = qc.nowMs;
			out.quickChatOpenMs = qc.openMs;
			out.quickChatPortSlot = static_cast<uint8_t>(std::clamp(out.roomSnapshot.inRoom ? out.roomSnapshot.localSlot : 0, 0, 3));
			out.quickChatErrorNotice = qc.errorNotice;
			if (qc.open && qc.group >= 0 && qc.group < 4 && qc.messages.size() >= 16)
			{
				out.quickChatOpen = true;
				out.quickChatGroup = qc.group;
				for (int i = 0; i < 4; ++i)
					out.quickChatGroupPhrases[i] = qc.messages[static_cast<size_t>(qc.group) * 4 + i];
			}
			g_quickChatOpenCached.store(out.quickChatOpen, std::memory_order_release);
			// Milestone 3: Spectate / RoomWatch status
			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			if (!sp.summary.empty())
				out.spectateLine = sp.summary;
			{
				const uint64_t frameNow = Rollback::GetBootSwapCount();
				const uint64_t nowMs = NowMonotonicMs();
				const uint64_t ctxSig = ComputeChatContextSig(out.inRoomMode, out.roomSnapshot, activeMatchId, out.inMatchNet);
				const bool forceDirty = g_chatCacheDirty.exchange(false, std::memory_order_acq_rel);

				BrawlOnlineCore::ChatViewSnapshot cv{};
				bool useCached = false;
				uint64_t reqSerial = UINT64_MAX;
				{
					std::lock_guard clk(g_chatViewCache.mtx);
					if (!forceDirty && g_chatViewCache.valid && g_chatViewCache.contextSig == ctxSig &&
					    ((frameNow != 0u && g_chatViewCache.refreshedFrame == frameNow) ||
					     (nowMs >= g_chatViewCache.refreshedMs && (nowMs - g_chatViewCache.refreshedMs) < 50u)))
					{
						cv = g_chatViewCache.snap;
						useCached = true;
					}
					else if (g_chatViewCache.valid && g_chatViewCache.contextSig == ctxSig && !forceDirty)
					{
						reqSerial = g_chatViewCache.serial;
					}
				}
				if (!useCached)
				{
					bool chatChanged = false;
					auto fetched = BrawlOnlineCore::ChatGetView(reqSerial, chatChanged);
					std::lock_guard clk(g_chatViewCache.mtx);
					if (chatChanged || !g_chatViewCache.valid || g_chatViewCache.contextSig != ctxSig || forceDirty)
					{
						g_chatViewCache.snap = std::move(fetched);
						g_chatViewCache.serial = g_chatViewCache.snap.serial;
						g_chatViewCache.contextSig = ctxSig;
						g_chatViewCache.valid = true;
					}
					g_chatViewCache.refreshedFrame = frameNow;
					g_chatViewCache.refreshedMs = nowMs;
					cv = g_chatViewCache.snap;
				}
				const bool chatSessionOpen = ResolveOnlineChatActive(
					out.inRoomMode || out.roomSnapshot.inRoom,
					!activeMatchId.empty(),
					out.inMatchNet,
					out.state == State::InMatchRollback && out.matchHudPlayerCount > 0u);
				out.chatActive = chatSessionOpen;
				g_chatHasLinesOrActive.store(chatSessionOpen && (cv.active || !cv.recentLines.empty()), std::memory_order_release);
				if (chatSessionOpen)
				{
					out.recentChatLines = std::move(cv.recentLines);
					out.chatSerial = cv.serial;
					out.chatGroupNumber = cv.groupNumber;
					out.chatLastMessageMs = cv.lastMessageMs;
					out.chatIsRoom = cv.isRoom || out.inRoomMode;
					out.chatIsSpectate = !out.spectateLine.empty();
					out.chatCode = std::move(cv.code);
					out.chatMembers = std::move(cv.members);
				}
				else
				{
					out.recentChatLines.clear();
					out.chatMembers.clear();
					out.chatCode.clear();
					out.chatIsRoom = false;
					out.chatIsSpectate = false;
					if (ForGloryOnline::OnlineChatUi::IsShown())
						ForGloryOnline::OnlineChatUi::SetForceOpen(false);
				}

				bool hasRemoteChatMember = false;
				for (const auto& cm : out.chatMembers)
				{
					if (!cm.isMe)
					{
						hasRemoteChatMember = true;
						break;
					}
				}
				if (!hasRemoteChatMember && out.state == State::InMatchRollback && out.matchHudPlayerCount > 0u)
				{
					out.chatMembers.clear();
					out.chatCode.clear();
					for (uint32_t s = 0u; s < 8u; ++s)
					{
						const auto& ps = snapSetup.players[s];
						if (!ps.active)
							continue;
						BrawlOnlineCore::ChatMemberView cm{};
						const bool isLocal = (static_cast<int>(s) == activeLocalSlot);
						cm.isMe = isLocal;
						cm.color = static_cast<int>(s);
						cm.name = !ps.displayName.empty() ? ps.displayName : ("Player " + std::to_string(s + 1u));
						cm.code = ps.connectCode;
						cm.uid = !ps.connectCode.empty() ? ps.connectCode : ("slot" + std::to_string(s));
						if (!isLocal && out.chatCode.empty() && !ps.connectCode.empty())
							out.chatCode = ps.connectCode;
						out.chatMembers.push_back(std::move(cm));
					}
				}
				if (out.chatCode.empty() && !out.opponentCode.empty())
					out.chatCode = out.opponentCode;

				if (out.rankedBlindActive)
				{
					for (auto& cm : out.chatMembers)
					{
						if (!cm.isMe)
						{
							cm.name = "[Hidden]";
							cm.code.clear();
						}
					}
					if (!out.chatIsRoom)
						out.chatCode.clear();
					for (auto& ln : out.recentChatLines)
					{
						if (ln.kind == 0u)
							ln.sender = "[Hidden]";
					}
				}

				uint64_t groupHash = 14695981039346656037ULL;
				const auto mixStr = [&](const std::string& str) {
					for (unsigned char c : str)
					{
						groupHash ^= static_cast<uint64_t>(c);
						groupHash *= 1099511628211ULL;
					}
				};
				if (out.chatIsRoom && !out.roomSnapshot.code.empty())
					mixStr("room:" + out.roomSnapshot.code);
				else if (!activeMatchId.empty())
					mixStr("match:" + activeMatchId);
				else if (!out.chatCode.empty())
					mixStr("code:" + out.chatCode);
				else if (out.chatActive)
					groupHash = 1u;
				else
					groupHash = 0u;
				out.chatGroupNumber = groupHash;
			}
		}
		else
		{
			out.accountTag = std::string(BrandName()) + " Rollback";
		}

		if (out.errorLine.empty() && !transientErr.empty())
			out.errorLine = transientErr;

		if (out.inRoomMode)
		{
			out.modeLabel = "ROOM";
		}
		else
		{
			switch (sm)
			{
			case BrawlOnlineCore::SearchMode::Ranked:   out.modeLabel = "RANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Unranked: out.modeLabel = "UNRANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Direct:   out.modeLabel = "DIRECT 1V1"; break;
			case BrawlOnlineCore::SearchMode::Teams:    out.modeLabel = "ROOM"; break;
			default:                                    out.modeLabel = "ONLINE"; break;
			}
		}

		// Exact BrawlOnline unified status line strings (docs/game-code.md §6 & §14)
		if (out.state == State::LaunchingMatch)
		{
			out.statusLine = "Loading match...";
		}
		else if (out.state == State::InMatchRollback)
		{
			out.statusLine = "Gameplay Rollback Active";
		}
		else if (out.inRoomMode)
		{
			const auto& rm = out.roomSnapshot;
			out.roomSetActive = rm.set.active;
			out.roomSetPaused = rm.set.paused;
			out.roomSetCanResume = rm.set.canResume;
			out.roomSetFinished = rm.set.finished;
			out.roomSetWinner = rm.set.winner;
			out.roomSetScore = { rm.set.score[0], rm.set.score[1] };
			out.roomSetGame = rm.set.game;
			for (int s = 0; s < 4; ++s)
			{
				if (s < static_cast<int>(rm.slots.size()))
				{
					const auto& sl = rm.slots[s];
					out.roomSlotWins[s] = sl.wins;
					out.roomSlotReady[s] = (s == rm.localSlot) ? out.roomLocalReady : sl.ready;
					out.roomSlotSitOut[s] = sl.sittingOut;
					out.roomSlotWatching[s] = sl.watching;
					out.roomSlotTeams[s] = sl.team;
					out.roomSlotOccupied[s] = sl.occupied;
					out.roomSlotOpen[s] = sl.open;
					out.roomSlotIsHost[s] = sl.host;
					out.roomPanelNames[s] = BuildPanelDisplayName(rm, s, out.roomLocalReady);
					out.roomPanelBadges[s] = BuildPanelStatusText(rm, s, out.roomLocalReady, out.localCoinPlaced);
				}
				else
				{
					out.roomPanelNames[s] = "OPEN";
					out.roomPanelBadges[s] = "OPEN";
				}
			}
			const char* boLbl = (out.roomRules.bestOf == 3) ? "Bo3" : (out.roomRules.bestOf == 5 ? "Bo5" : (out.roomRules.bestOf == 7 ? "Bo7" : "Free Play"));
			out.roomRulesSummaryTag = std::string(boLbl) + " | " + std::to_string(out.roomRules.stocks) + "st " +
				std::to_string(out.roomRules.timeMinutes) + "m" +
				(!rm.ruleset.name.empty() ? (" | " + rm.ruleset.name) : "");
			if (rm.hostSlot >= 0 && rm.hostSlot < static_cast<int>(rm.slots.size()) && !rm.slots[rm.hostSlot].name.empty())
				out.roomHostTag = "Host: " + rm.slots[rm.hostSlot].name;
			else if (rm.isHost)
				out.roomHostTag = "Host: You";

			if (!rm.inRoom)
				out.statusLine = rm.statusText.empty() ? "Connecting to room..." : rm.statusText;
			else if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()) && rm.slots[rm.localSlot].sittingOut)
				out.statusLine = "Sitting out - Press START to play";
			else if (out.roomLocalReady)
				out.statusLine = "Ready - Waiting for players (B/Z: Cancel)";
			else if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (!rm.statusText.empty() && !rm.error)
				out.statusLine = rm.statusText;
			else
				out.statusLine = "Press START to ready";
		}
		else if (out.state == State::Searching)
		{
			const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now - searchStart).count();
			out.searchElapsedSecs = static_cast<uint32_t>(std::max<long long>(0, secs));
			const long long m = out.searchElapsedSecs / 60;
			const long long s = out.searchElapsedSecs % 60;
			char tbuf[32]{};
			std::snprintf(tbuf, sizeof(tbuf), " (%lld:%02lld)", m, s);
			if (st.state == BrawlOnlineCore::SearchState::OpponentConnecting)
				out.statusLine = !out.opponentName.empty() ? ("Connecting to " + out.opponentName + "...") : "Connecting to opponent...";
			else if (sm == BrawlOnlineCore::SearchMode::Direct && !code.empty())
				out.statusLine = "Searching for " + code + tbuf;
			else
				out.statusLine = std::string("Searching for opponent") + tbuf;
		}
		else if (out.onOnlineCss)
		{
			if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (sm == BrawlOnlineCore::SearchMode::Direct)
				out.statusLine = !code.empty() ? ("Press START to connect to " + code) : "Press START to enter code";
			else
				out.statusLine = "Press START to search";
		}
		else if (out.state == State::LocalCssIdle)
		{
			out.statusLine = "Local CSS ready";
		}
		return out;
	}


	void RespondRankedPingCheck(bool accept)
	{
		bool pgActive = false;
		uint32_t measuredMs = 0;
		bool closeNative = false;
		{
			std::lock_guard lk(g_mtx);
			pgActive = g_pingCheckActive;
			measuredMs = g_pingCheckMeasuredMs;
			if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
				g_pendingNativePopup.valid = false;
			if (g_nativePopupOpen.load(std::memory_order_acquire) &&
			    g_activeNativePopupPurpose == NativePopupPurpose::RankedPingCheck)
				closeNative = true;
			if (pgActive)
			{
				g_pingCheckMyAnswer = accept ? 1u : 2u;
				if (!accept || g_pingCheckPeerAnswer != 0u)
				{
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
				}
			}
			else
			{
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				if (!accept)
				{
					g_onlineCssLock = false;
					SetTransientCssErrorLocked("Match cancelled due to high ping", 3);
				}
			}
		}
		if (closeNative)
			g_pendingCloseNativePopup.store(true, std::memory_order_release);
		if (pgActive)
		{
			SendS4pgAnswer(accept ? 1u : 2u, measuredMs);
			cemuLog_log(LogType::Force, "[Smash4S4PG] Local player chose {} (rtt={}ms)", accept ? "PLAY" : "CANCEL", measuredMs);
		}
	}

	void SetPingCheckThresholdMs(uint32_t ms)
	{
		g_pingCheckThresholdMs.store(ms, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4S4PG] Ping check threshold set to {}ms", ms);
	}

	void TriggerTestDesync(bool enabled)
	{
		g_testDesyncTrigger.store(enabled, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] Test desync trigger set to {}", enabled ? 1 : 0);
	}

	bool SendChatText(const std::string& text)
	{
		if (text.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::ChatSend(text))
			return false;
		g_chatCacheDirty.store(true, std::memory_order_release);
		g_chatHasLinesOrActive.store(true, std::memory_order_release);
		return true;
	}

	bool InjectPeerChatMessage(const std::string& sender, const std::string& code, const std::string& text, int color)
	{
		if (text.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::ChatInjectPeerMessage(sender, code, text, color))
			return false;
		g_chatCacheDirty.store(true, std::memory_order_release);
		g_chatHasLinesOrActive.store(true, std::memory_order_release);
		return true;
	}

	bool ReportChatUser(const std::string& uid, const std::string& reason)
	{
		if (uid.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		const bool ok = BrawlOnlineCore::ChatReport(uid, reason);
		g_chatCacheDirty.store(true, std::memory_order_release);
		return ok;
	}

	void SetChatUserHidden(const std::string& uid, bool hidden)
	{
		if (uid.empty() || !BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		BrawlOnlineCore::ChatSetHidden(uid, hidden);
		g_chatCacheDirty.store(true, std::memory_order_release);
	}

	bool IsChatUserHidden(const std::string& uid)
	{
		if (uid.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		return BrawlOnlineCore::ChatIsHidden(uid);
	}

	void SetChatForceOpen(bool open)
	{
		ForGloryOnline::OnlineChatUi::SetForceOpen(open);
	}


	// ---- Milestone 3: Rooms (matching docs/design/rooms.md), Stage Striking, QuickChat & Spectate APIs ----
	void EnsureOnlineCoreInit()
	{
		EnsureBrawlOnlineCoreInit();
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			g_deferredQueue.Clear();
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
			g_roomLocalReady = false;
			g_inRoomSessionMode = true;
			g_onlineCssSession = true;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_roomMatchSeq = 0u;
			g_roomRules.hasHandicapPolicyOverride = false;
			g_roomRules.hasCustomMiiSizeOverride = false;
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		if (wasOn1v1Css)
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
		return BrawlOnlineCore::RoomCreate(isPublic, teams);
	}

	bool RoomJoin(const std::string& roomCode)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		std::string err;
		if (!BrawlOnlineCore::RoomJoin(roomCode, &err))
			return false;
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			g_deferredQueue.Clear();
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
			g_roomLocalReady = false;
			g_inRoomSessionMode = true;
			g_onlineCssSession = true;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_roomMatchSeq = 0u;
			g_roomRules.hasHandicapPolicyOverride = false;
			g_roomRules.hasCustomMiiSizeOverride = false;
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		if (wasOn1v1Css)
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
		return true;
	}

	bool RoomLeave()
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_roomBarFocused = false;
			g_inRoomSessionMode = false;
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			g_pendingOpenNativeRules.store(false, std::memory_order_release);
		g_pendingResultsNetDetach.store(false, std::memory_order_release);
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_roomMatchSeq = 0u;
			g_roomRules.hasHandicapPolicyOverride = false;
			g_roomRules.hasCustomMiiSizeOverride = false;
			g_directKickHoldSlot = -1;
			g_directKickHoldFrames = 0;
		}
		g_chatHasLinesOrActive.store(false, std::memory_order_release);
		g_chatCacheDirty.store(true, std::memory_order_release);
		ForGloryOnline::OnlineChatUi::SetForceOpen(false);
		if (BrawlOnlineCore::IsAvailable())
		{
			BrawlOnlineCore::ChatLeaveMatchGroup();
			return BrawlOnlineCore::RoomLeave();
		}
		return false;
	}

	void RoomSetReady(bool ready)
	{
		bool coinPlaced = false;
		uint8_t liveFid = 0xFFu;
		uint8_t liveCid = 0u;
		uint8_t remFid = 0xFFu;
		uint8_t remCid = 0u;
		uint8_t stocks = 2u;
		{
			std::lock_guard lk(g_mtx);
			if (g_charPickActive)
				return;
			g_roomLocalReady = ready;
			g_onlineCssLock = ready;
			coinPlaced = g_localCoinPlaced;
			liveFid = g_localLiveFighterId;
			liveCid = g_localLiveCostumeId;
			remFid = g_rememberedFighterId;
			remCid = g_rememberedCostumeId;
			stocks = g_roomRules.stocks;
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto snap = BrawlOnlineCore::GetRoomSnapshot();
			uint8_t pickFid = 0xFFu;
			uint8_t pickCid = 0u;
			if (!coinPlaced || liveFid == 0xFFu)
			{
				if (ReadLocalCssPick(pickFid, pickCid))
				{
					liveFid = pickFid;
					liveCid = pickCid;
				}
			}
			uint8_t sendFid = 0xFFu;
			uint8_t sendCid = 0u;
			ResolveRoomMemberBroadcastFighter(coinPlaced, liveFid, liveCid, ready, remFid, remCid, sendFid, sendCid);
			BrawlOnlineCore::RoomSetLocalLock(ready, snap.gameNumber, sendFid, sendCid, stocks);
		}
		UpdateOnlineCssMsbtOverrides();
	}

	bool RoomSetSlot(int slot0to3, bool open)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				auto& sl = g_mockRoomSnapshot.slots[slot0to3];
				if (!open && sl.occupied)
				{
					sl.occupied = false;
					sl.ready = false;
					sl.sittingOut = false;
					sl.watching = false;
					sl.fighterId = 0xFF;
					sl.name.clear();
				}
				sl.open = open;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetSlot(slot0to3, open) : false;
	}

	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis)
	{
		bool mockHandled = false;
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasVis = true;
			g_roomOptVisibility = vis;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.visibility = vis;
				g_mockRoomSnapshot.isPublic = (vis == BrawlOnlineCore::RoomVisibility::Public);
				g_mockRoomSnapshot.friendsOnly = (vis == BrawlOnlineCore::RoomVisibility::Friends);
				g_mockRoomSnapshot.inviteOnly = (vis == BrawlOnlineCore::RoomVisibility::Invite);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				mockHandled = true;
			}
		}
		if (mockHandled)
		{
			UpdateOnlineCssMsbtOverrides();
			return true;
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetVisibility(vis) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleVisibility()
	{
		BrawlOnlineCore::RoomVisibility cur = BrawlOnlineCore::RoomVisibility::Public;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.visibility;
			else if (g_roomOptHasVis)
				cur = g_roomOptVisibility;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().visibility;
		}
		const auto next = static_cast<BrawlOnlineCore::RoomVisibility>((static_cast<uint8_t>(cur) + 1u) % 4u);
		return Smash4Online::RoomSetVisibility(next);
	}

	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode)
	{
		bool mockHandled = false;
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasTeams = true;
			g_roomOptTeamsMode = mode;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.teamsMode = mode;
				g_mockRoomSnapshot.teams = (mode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				mockHandled = true;
			}
		}
		if (mockHandled)
		{
			UpdateOnlineCssMsbtOverrides();
			return true;
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamsMode(mode) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleTeamsMode()
	{
		BrawlOnlineCore::RoomTeamsMode cur = BrawlOnlineCore::RoomTeamsMode::Ffa;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.teamsMode;
			else if (g_roomOptHasTeams)
				cur = g_roomOptTeamsMode;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().teamsMode;
		}
		const auto next = (cur == BrawlOnlineCore::RoomTeamsMode::Ffa)
			? BrawlOnlineCore::RoomTeamsMode::Teams
			: BrawlOnlineCore::RoomTeamsMode::Ffa;
		return Smash4Online::RoomSetTeamsMode(next);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
		uint8_t clampedTeam = static_cast<uint8_t>(team0to2 % 3u);
		{
			std::lock_guard lk(g_mtx);
			const auto curMode = g_mockRoomActive ? g_mockRoomSnapshot.teamsMode
				: (g_roomOptHasTeams ? g_roomOptTeamsMode
				: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot().teamsMode : BrawlOnlineCore::RoomTeamsMode::Ffa));
			if (curMode == BrawlOnlineCore::RoomTeamsMode::Teams || curMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
				clampedTeam = static_cast<uint8_t>(team0to2 % 2u); // Strict Red (0) vs Blue (1) only
			if (g_mockRoomActive)
			{
				const int ls = (g_mockRoomSnapshot.localSlot >= 0 && g_mockRoomSnapshot.localSlot < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					? g_mockRoomSnapshot.localSlot : 0;
				if (ls < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					g_mockRoomSnapshot.slots[ls].team = clampedTeam;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamColor(clampedTeam) : false;
	}

	bool RoomSetSitOut(int slot0to3, bool sitOut)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				g_mockRoomSnapshot.slots[slot0to3].sittingOut = sitOut;
				if (sitOut && slot0to3 == g_mockRoomSnapshot.localSlot)
					g_roomLocalReady = false;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto snap = BrawlOnlineCore::GetRoomSnapshot();
		{
			std::lock_guard lk(g_mtx);
			if (slot0to3 >= 0 && slot0to3 < 4)
				g_lastCommittedPanel[slot0to3] = {};
			if (sitOut && slot0to3 == snap.localSlot)
				g_roomLocalReady = false;
		}
		return BrawlOnlineCore::RoomSetSitOut(slot0to3, sitOut);
	}

	void SetMockRoomState(const BrawlOnlineCore::RoomSnapshot& snap)
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = true;
			g_mockRoomSnapshot = snap;
			g_inRoomSessionMode = true;
			g_roomOptHasTeams = false;
			g_roomOptHasVis = false;
			g_cssLastTeamModeApplied = -1;
			++g_cssMockVersion;
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state injected (code='{}', teamsMode={}, vis={}, slots={})",
			snap.code, static_cast<int>(snap.teamsMode), static_cast<int>(snap.visibility), snap.slots.size());
	}

	void ClearMockRoomState()
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = false;
			g_mockRoomSnapshot = {};
			g_cssLastTeamModeApplied = -1;
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state cleared");
	}


	bool SendQuickChat(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::QuickChatSendDirect(group, dir, sentTextOut))
			return false;
		g_chatCacheDirty.store(true, std::memory_order_release);
		g_chatHasLinesOrActive.store(true, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_quickChatBanner = sentTextOut;
			g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] QuickChat sent (g={}, d={}): '{}'", group, dir, sentTextOut);
		return true;
	}

	void AbortSpectate()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::SpectateAbortWatch();
	}

	void TriggerLras()
	{
		if (g_state.load(std::memory_order_acquire) != State::InMatchRollback)
			return;
		g_loggedUnpausedAbort.store(false, std::memory_order_release);
		g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
		g_pendingLrasAbort.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] LRAS requested (queued clean abort to CSS)");
	}

	void InjectTestHandover(const BrawlOnlineCore::MatchHandover& ho, bool skipStageStrike,
	                        bool enableCharPick, bool skipPingCheck)
	{
		std::lock_guard lk(g_mtx);
		g_injectedTestHandover = ho;
		g_injectedSkipStageStrike = skipStageStrike;
		g_injectedEnableCharPick = enableCharPick;
		g_injectedSkipPingCheck = skipPingCheck;
		g_hasInjectedTestHandover = true;
		g_activeSearchMode = ho.mode;
		g_inRoomSessionMode = (ho.mode == BrawlOnlineCore::SearchMode::Teams);
		cemuLog_log(LogType::Force, "[Smash4Online] Injected test handover (matchId='{}', mode={}, localSlot={}, localPort={}, players={}, skipStrike={}, charPick={}, skipPing={})",
			ho.matchId, static_cast<int>(ho.mode), ho.localSlot, ho.localPort, ho.players.size(),
			skipStageStrike ? 1 : 0, enableCharPick ? 1 : 0, skipPingCheck ? 1 : 0);
	}

	uint32_t GetSyntheticPrincipalId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn && !acc.uid.empty())
			{
				const uint32_t h = static_cast<uint32_t>(Fnv1a64(acc.uid) & 0x7FFFFFFFu);
				return h ? h : 0x424F0001u;
			}
		}
		return 0x424F0001u;
	}

	std::string GetSyntheticAccountId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn)
			{
				if (!acc.connectCode.empty())
					return acc.connectCode.substr(0, 16);
				if (!acc.displayName.empty())
					return acc.displayName.substr(0, 16);
			}
		}
		return BrandName();
	}


	void FillHarnessStatusJson(picojson::object& out)
	{
		out["eligible"] = picojson::value(g_eligible.load(std::memory_order_acquire));
		out["enabled"] = picojson::value(g_enabled.load(std::memory_order_acquire));
		out["state"] = picojson::value(std::string(StateToString(GetState())));
		out["scene"] = picojson::value(GetCurrentSceneName());
		out["has_base_snapshot"] = picojson::value(Rollback::HasBaseSnapshot());
		{
			std::lock_guard lk(g_mtx);
			out["deferred_search_pending"] = picojson::value(g_deferredQueue.IsPending());
		}
		out["in_practice_queue"] = picojson::value(g_inPracticeQueue.load(std::memory_order_acquire));
		out["mm_available"] = picojson::value(BrawlOnlineCore::IsAvailable());
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto st = BrawlOnlineCore::GetSearchStatus();
			out["mm_logged_in"] = picojson::value(acc.loggedIn);
			out["mm_display_name"] = picojson::value(acc.displayName);
			out["mm_code"] = picojson::value(acc.connectCode);
			out["mm_state"] = picojson::value(static_cast<double>(static_cast<int>(st.state)));
			out["mm_error"] = picojson::value(st.errorMessage);
			out["mm_local_port"] = picojson::value(static_cast<double>(st.localPort));

			// Milestone 3 telemetry: Room (full docs/design/rooms.md fields), Stage Striking, QuickChat & Spectate
			const auto room = GetEffectiveRoomSnapshot();
			picojson::object roomObj;
			roomObj["in_room"] = picojson::value(room.inRoom);
			roomObj["joining"] = picojson::value(room.joining);
			roomObj["code"] = picojson::value(room.inviteOnly ? "" : room.code);
			roomObj["is_host"] = picojson::value(room.isHost);
			roomObj["visibility"] = picojson::value(static_cast<double>(static_cast<int>(room.visibility)));
			roomObj["teams_mode"] = picojson::value(static_cast<double>(static_cast<int>(room.teamsMode)));
			roomObj["invite_only"] = picojson::value(room.inviteOnly);
			roomObj["local_slot"] = picojson::value(static_cast<double>(room.localSlot));
			roomObj["host_slot"] = picojson::value(static_cast<double>(room.hostSlot));
			roomObj["game_number"] = picojson::value(static_cast<double>(room.gameNumber));
			roomObj["status_text"] = picojson::value(room.statusText);
			roomObj["ready"] = picojson::value(g_roomLocalReady);
			picojson::array rSlotsArr;
			for (const auto& sl : room.slots)
			{
				picojson::object so;
				so["open"] = picojson::value(sl.open);
				so["occupied"] = picojson::value(sl.occupied);
				so["host"] = picojson::value(sl.host);
				so["ready"] = picojson::value(sl.ready);
				so["sitting_out"] = picojson::value(sl.sittingOut);
				so["watching"] = picojson::value(sl.watching);
				so["in_game"] = picojson::value(sl.inGame);
				so["team"] = picojson::value(static_cast<double>(sl.team));
				so["fighter_id"] = picojson::value(static_cast<double>(sl.fighterId));
				so["costume_id"] = picojson::value(static_cast<double>(sl.costumeId));
				so["wins"] = picojson::value(static_cast<double>(sl.wins));
				so["display_name"] = picojson::value(sl.name);
				rSlotsArr.emplace_back(so);
			}
			roomObj["slots"] = picojson::value(rSlotsArr);
			picojson::object rRulesObj;
			rRulesObj["valid"] = picojson::value(room.rules.valid);
			rRulesObj["stocks"] = picojson::value(static_cast<double>(room.rules.stocks));
			rRulesObj["time_minutes"] = picojson::value(static_cast<double>(room.rules.timeMinutes));
			rRulesObj["team_attack"] = picojson::value(room.rules.teamAttack);
			rRulesObj["pause_normal"] = picojson::value(room.rules.pauseNormal);
			rRulesObj["best_of"] = picojson::value(static_cast<double>(room.ruleset.bestOf));
			roomObj["rules"] = picojson::value(rRulesObj);
			out["room"] = picojson::value(roomObj);

			bool chatDummy = false;
			const auto chatView = BrawlOnlineCore::ChatGetView(0, chatDummy);
			picojson::array chatArr;
			for (const auto& ln : chatView.recentLines)
				chatArr.emplace_back(ln.sender.empty() ? ln.text : (ln.sender + ": " + ln.text));
			out["chat_lines"] = picojson::value(chatArr);
			out["recent_chat_count"] = picojson::value(static_cast<double>(chatView.recentLines.size()));
			out["show_rank"] = picojson::value(acc.showRank);
			const auto rkStat = BrawlOnlineCore::GetRankedRankInfo();
			out["ranked_sets_played"] = picojson::value(static_cast<double>(rkStat.setsPlayed));
			out["room_local_slot"] = picojson::value(static_cast<double>(room.localSlot));

			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			picojson::object ssObj;
			ssObj["active"] = picojson::value(ss.active);
			ssObj["step_type"] = picojson::value(static_cast<double>(static_cast<int>(ss.type)));
			ssObj["my_turn"] = picojson::value(ss.myTurn);
			ssObj["is_striking"] = picojson::value(ss.isStriking);
			ssObj["anyone_picks"] = picojson::value(ss.anyonePicks);
			ssObj["actor_slot"] = picojson::value(static_cast<double>(ss.actorSlot));
			ssObj["count"] = picojson::value(static_cast<double>(ss.count));
			ssObj["seconds"] = picojson::value(static_cast<double>(ss.seconds));
			ssObj["decided_stage"] = picojson::value(static_cast<double>(ss.decidedStage));
			ssObj["text"] = picojson::value(FormatSssHeaderText(ss));
			picojson::array selArr;
			for (uint8_t sid : ss.selectable)
				selArr.emplace_back(static_cast<double>(sid));
			ssObj["selectable"] = picojson::value(selArr);
			picojson::array pageArr;
			for (uint8_t sid : ss.page)
				pageArr.emplace_back(static_cast<double>(sid));
			ssObj["page"] = picojson::value(pageArr);
			picojson::array struckArr;
			for (uint8_t sid : ss.struck)
				struckArr.emplace_back(static_cast<double>(sid));
			ssObj["struck"] = picojson::value(struckArr);
			out["stage_setup"] = picojson::value(ssObj);

			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			picojson::object spObj;
			spObj["watching"] = picojson::value(sp.watching);
			spObj["uploading"] = picojson::value(sp.uploading);
			spObj["summary"] = picojson::value(sp.summary);
			out["spectate"] = picojson::value(spObj);
		}
		const auto netHud = Rollback::GetNetHudMetrics();
		const uint64_t ramHash = Rollback::GetCachedMatchRamHash();
		char ramHashBuf[32]{};
		std::snprintf(ramHashBuf, sizeof(ramHashBuf), "0x%016llx", static_cast<unsigned long long>(ramHash));
		char bcBuf[32]{};
		std::snprintf(bcBuf, sizeof(bcBuf), "0x%08x", g_battleCtrlThis.load(std::memory_order_acquire));
		const uint32_t matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
		const uint32_t liveMatchFrame = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x314u, 4))
			? ReadBE32(matchCtrl + 0x314u)
			: 0u;
		const uint32_t liveRemainingFrames = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 4))
			? ReadBE32(matchCtrl + 0x310u)
			: 0u;
		const bool localCoinHeld = IsLocalCoinHeldInHand();
		float localCursorX = 0.0f;
		float localCursorY = 0.0f;
		const bool hasLocalCursorPos = TryReadLocalCssCursorPos(localCursorX, localCursorY);

		{
			std::lock_guard lk(g_mtx);
			out["in_match_net"] = picojson::value(GetState() == State::InMatchRollback && g_activeSetup.startNetSession);
			out["sim_frame"] = picojson::value(static_cast<double>(netHud.simFrame > 0 ? netHud.simFrame : Rollback::GetSimFrame()));
			out["live_match_frame"] = picojson::value(static_cast<double>(liveMatchFrame));
			out["live_remaining_frames"] = picojson::value(static_cast<double>(liveRemainingFrames));
			out["input_delay"] = picojson::value(static_cast<double>(Rollback::GetEffectiveInputDelay()));
			out["gc_slot_mask"] = picojson::value(static_cast<double>(g_gcSlotMask.load(std::memory_order_acquire)));
			out["has_key_config"] = picojson::value(g_hasRememberedKeyConfig);
			out["key_config_crc32"] = picojson::value(static_cast<double>(g_hasRememberedKeyConfig ? Crc32Bytes(g_rememberedKeyConfig.data(), g_rememberedKeyConfig.size()) : 0u));
			picojson::array ptArr;
			picojson::array ppArr;
			for (int i = 0; i < 4; ++i)
			{
				ptArr.emplace_back(g_panelTexts[i]);
				ppArr.emplace_back(static_cast<double>(g_panelPortraits[i]));
			}
			out["panel_texts"] = picojson::value(ptArr);
			out["panel_portraits"] = picojson::value(ppArr);
			out["ram_hash"] = picojson::value(std::string(ramHashBuf));
			out["desyncs"] = picojson::value(static_cast<double>(netHud.desyncs));
			out["rollbacks"] = picojson::value(static_cast<double>(netHud.rollbacksTriggered));
			out["max_rollback_depth"] = picojson::value(static_cast<double>(netHud.maxRollbackDepth));
			out["ping_ms"] = picojson::value(static_cast<double>(netHud.avgPingMs));
			out["stall_ms"] = picojson::value(static_cast<double>(netHud.stallMs));
			out["peer_disconnected"] = picojson::value(g_peerDisconnectedLatched || netHud.peerDisconnected);
			out["disconnect_countdown_frames"] = picojson::value(static_cast<double>(g_disconnectCountdownFrames));
			out["lras_hold_frames"] = picojson::value(static_cast<double>(g_lrasHoldFrames));
			out["battle_ctrl_ptr"] = picojson::value(std::string(bcBuf));
			out["game_number"] = picojson::value(static_cast<double>(g_activeGameNumber));

			picojson::array winsArr;
			winsArr.emplace_back(static_cast<double>(g_setWins[0]));
			winsArr.emplace_back(static_cast<double>(g_setWins[1]));
			out["set_wins"] = picojson::value(winsArr);

			picojson::array afArr;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& p = g_activeSetup.players[s];
				if (!p.active)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["fighter_id"] = picojson::value(static_cast<double>(p.fighterId));
				po["costume_id"] = picojson::value(static_cast<double>(p.costumeId));
				po["is_cpu"] = picojson::value(p.isCpu);
				po["stage_id"] = picojson::value(static_cast<double>(g_activeSetup.stageId));
				po["nametag"] = picojson::value(p.nametag);
				afArr.emplace_back(po);
			}
			out["active_setup_fighters"] = picojson::value(afArr);

			picojson::object mrObj;
			mrObj["valid"] = picojson::value(g_lastMatchResult.valid);
			mrObj["is_team_battle"] = picojson::value(g_lastMatchResult.isTeamBattle);
			mrObj["num_winners"] = picojson::value(static_cast<double>(g_lastMatchResult.numWinners));
			mrObj["winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerSlot));
			mrObj["winner_team"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerTeam));
			mrObj["display_winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.displayWinnerSlot));
			mrObj["last_place_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.lastPlaceSlot));
			mrObj["game_number"] = picojson::value(static_cast<double>(g_lastMatchResult.gameNumber));
			picojson::array mrPlayers;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& pr = g_lastMatchResult.players[s];
				if (pr.kind == 2)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["kind"] = picojson::value(static_cast<double>(pr.kind));
				po["stocks"] = picojson::value(static_cast<double>(pr.stocks));
				po["rank"] = picojson::value(static_cast<double>(pr.rank));
				po["kos"] = picojson::value(static_cast<double>(pr.kos));
				po["falls"] = picojson::value(static_cast<double>(pr.falls));
				po["sds"] = picojson::value(static_cast<double>(pr.sds));
				po["elim_frame"] = picojson::value(static_cast<double>(pr.elimFrame));
				mrPlayers.emplace_back(po);
			}
			mrObj["players"] = picojson::value(mrPlayers);
			out["last_match_result"] = picojson::value(mrObj);

			out["stage_select_ctor_hits"] = picojson::value(static_cast<double>(g_stageSelectCtorHits));
			out["friend_list_ctor_hits"] = picojson::value(static_cast<double>(g_friendListCtorHits));
			out["disabled_btn_blocks"] = picojson::value(static_cast<double>(g_disabledBtnBlockHits));
			out["css_offline_btn_suppressed"] = picojson::value(static_cast<double>(g_cssOfflineBtnSuppressedHits));
			out["css_offline_exit_blocked"] = picojson::value(static_cast<double>(g_cssOfflineExitBlockedHits));
			out["online_mode"] = picojson::value(ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode());
			out["online_css_session"] = picojson::value(g_onlineCssSession);
			out["on_css_live"] = picojson::value(g_onCssLive);
			out["css_locked"] = picojson::value(g_onlineCssLock);
			out["mock_room_active"] = picojson::value(g_mockRoomActive);
			out["panel_bindings"] = picojson::value(static_cast<double>(g_panelLumenBindings.size()));
			out["coin_placed"] = picojson::value(g_localCoinPlaced);
			out["coin_held"] = picojson::value(localCoinHeld);
			if (hasLocalCursorPos)
			{
				out["cursor_x"] = picojson::value(static_cast<double>(localCursorX));
				out["cursor_y"] = picojson::value(static_cast<double>(localCursorY));
			}
			out["local_fighter"] = picojson::value(static_cast<double>(g_localLiveFighterId));
			out["local_costume"] = picojson::value(static_cast<double>(g_localLiveCostumeId));
			out["room_bar_focused"] = picojson::value(g_roomBarFocused);
			out["room_bar_focus_idx"] = picojson::value(static_cast<double>(g_roomBarFocusIdx));
			out["with_friends_cursor"] = picojson::value(static_cast<double>(g_withFriendsCursor));
			out["keypad_text"] = picojson::value(g_keypadText);
			out["keypad_ghost"] = picojson::value(g_keypadGhostSuffix);
			out["keypad_suggestion"] = picojson::value(g_keypadSuggestionFull);
			out["code_prompt"] = picojson::value(static_cast<double>(static_cast<int>(g_codePrompt)));
			out["code_prompt_error"] = picojson::value(g_codePromptError);
			out["quickchat_banner"] = picojson::value(g_quickChatBanner);
			const auto nowToast = std::chrono::steady_clock::now();
			out["room_rules_toast"] = picojson::value((!g_roomRulesToast.empty() && nowToast < g_roomRulesToastUntil) ? g_roomRulesToast : std::string());
			out["room_stage_switch_cursor"] = picojson::value(static_cast<double>(g_roomStageSwitchCursor));
			out["room_rulesets_count"] = picojson::value(static_cast<double>(g_availableRulesets.size()));
			out["online_menu_blocked"] = picojson::value(g_onlineMenuBlockedNotice && nowToast < g_onlineMenuBannerUntil);
			out["in_native_rules"] = picojson::value(g_inNativeRuleFlow.load(std::memory_order_acquire));
			out["native_popup_open"] = picojson::value(g_nativePopupOpen.load(std::memory_order_acquire));
			out["menu_view_id"] = picojson::value(static_cast<double>(g_activeMenuViewId.load(std::memory_order_acquire)));
			out["on_online_menu"] = picojson::value(g_currentScene == "MenuButtonSequenceScene" &&
				g_activeMenuViewVtbl.load(std::memory_order_acquire) == 0x1010F20Cu);
			picojson::array stArr, cpArr, strkArr;
			for (uint16_t id : g_roomRules.starters) stArr.emplace_back(static_cast<double>(id));
			for (uint16_t id : g_roomRules.counterpicks) cpArr.emplace_back(static_cast<double>(id));
			for (uint8_t k : g_roomRules.strikes) strkArr.emplace_back(static_cast<double>(k));
			out["room_starters"] = picojson::value(stArr);
			out["room_counterpicks"] = picojson::value(cpArr);
			out["room_bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			out["room_dsr"] = picojson::value(g_roomRules.dsr);
			out["room_style"] = picojson::value(static_cast<double>(g_roomRules.style));
			out["room_damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			out["room_item_freq"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			picojson::object rrObj;
			rrObj["style"] = picojson::value(static_cast<double>(g_roomRules.style));
			rrObj["stocks"] = picojson::value(static_cast<double>(g_roomRules.stocks));
			rrObj["time_minutes"] = picojson::value(static_cast<double>(g_roomRules.timeMinutes));
			rrObj["damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			rrObj["team_attack"] = picojson::value(g_roomRules.teamAttack);
			rrObj["pause_normal"] = picojson::value(g_roomRules.pauseNormal);
			rrObj["score_display"] = picojson::value(g_roomRules.scoreDisplay);
			rrObj["damage_gauge"] = picojson::value(g_roomRules.damageGauge);
			rrObj["item_frequency"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			rrObj["hazards"] = picojson::value(g_roomRules.hazards);
			rrObj["stock_control"] = picojson::value(g_roomRules.stockControl);
			rrObj["handicap"] = picojson::value(g_roomRules.handicap);
			rrObj["handicap_max_percent"] = picojson::value(static_cast<double>(g_roomRules.handicapMaxPercent));
			rrObj["best_of"] = picojson::value(static_cast<double>(g_roomRules.bestOf));
			rrObj["stage_choice"] = picojson::value(static_cast<double>(g_roomRules.stageChoice));
			rrObj["bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			rrObj["dsr"] = picojson::value(g_roomRules.dsr);
			rrObj["alternate_stages"] = picojson::value(g_roomRules.alternateStages);
			rrObj["starters"] = picojson::value(stArr);
			rrObj["counterpicks"] = picojson::value(cpArr);
			rrObj["strikes"] = picojson::value(strkArr);
			rrObj["ruleset_code"] = picojson::value(g_roomRules.rulesetCode);
			rrObj["ruleset_name"] = picojson::value(g_roomRules.rulesetName);
			out["room_rules"] = picojson::value(rrObj);
			out["in_online_stage_strike"] = picojson::value(g_inOnlineStageStrike.load(std::memory_order_acquire));
			out["sss_illegal_click_rejects"] = picojson::value(static_cast<double>(g_sssIllegalClickRejects));
			out["offline_rules_saved"] = picojson::value(g_savedOfflineRules.saved);
			out["app_rule_stocks"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x02u)));
			out["app_rule_minutes"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x01u)));
			out["ping_check_active"] = picojson::value(g_pingCheckActive);
			out["ping_check_rtt_ms"] = picojson::value(static_cast<double>(g_pingCheckMeasuredMs));
			out["char_pick_active"] = picojson::value(g_charPickActive);
			{
				const int mySlot = g_charPickHandover.localSlot;
				const int cpTurn = !g_charPickActive ? -1
					: ((g_charPickWinnerSlot < 0) ? mySlot : ((g_charPickPeerFighter == 0xFFu) ? g_charPickWinnerSlot : mySlot));
				out["char_pick_turn_slot"] = picojson::value(static_cast<double>(cpTurn));
				int cpSecs = 0;
				if (g_charPickActive)
				{
					const auto rem = std::chrono::duration_cast<std::chrono::seconds>(
						g_charPickDeadline - std::chrono::steady_clock::now()).count();
					cpSecs = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				}
				out["char_pick_seconds"] = picojson::value(static_cast<double>(cpSecs));
			}
			out["char_pick_my_locked"] = picojson::value(g_charPickMyLocked);
			out["char_pick_peer_locked"] = picojson::value(g_charPickPeerLocked);
			out["desync_detected_in_game"] = picojson::value(g_desyncDetectedInGame);
			out["desync_recovery_count"] = picojson::value(static_cast<double>(g_desyncRecoveryCount));
			out["pause_quit_hint_frames"] = picojson::value(static_cast<double>(g_pauseQuitHintFrames.load(std::memory_order_acquire)));
			out["direct_peer_connected"] = picojson::value(g_directPeerConnected);
			out["in_twos_party_mode"] = picojson::value(g_inTwosPartyMode);
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				picojson::array dsrArr;
				for (uint8_t sid : ss.dsrLocked)
					dsrArr.emplace_back(static_cast<double>(sid));
				out["sss_dsr_locked"] = picojson::value(dsrArr);
			}
			{
				picojson::array hovArr;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid)
						continue;
					picojson::object ho;
					ho["slot"] = picojson::value(static_cast<double>(s));
					ho["stage"] = picojson::value(static_cast<double>(g_s4ssRemoteHover[s].stageId));
					ho["omega"] = picojson::value(g_s4ssRemoteHover[s].isOmega != 0);
					hovArr.emplace_back(ho);
				}
				out["sss_remote_hovers"] = picojson::value(hovArr);
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				const auto rk = BrawlOnlineCore::GetRankedRankInfo();
				out["ranked_rating"] = picojson::value(static_cast<double>(rk.state == 2u ? rk.rating : acc.rankedRating));
				out["ranked_change"] = picojson::value(static_cast<double>(rk.hasChange ? rk.change : 0.0f));
			}
			{
				bool repRec = false;
				std::string repPath;
				uint32_t repFrames = 0;
				uint32_t specChunks = 0;
				BrawlOnlineCore::ReplayGetStats(repRec, repPath, repFrames, specChunks);
				bool repPlay = false;
				uint32_t repPlayFrames = 0;
				uint32_t repMis = 0;
				Rollback::GetReplayPlaybackStats(repPlay, repPlayFrames, repMis);
				out["last_replay_path"] = picojson::value(repPath);
				out["replay_recording"] = picojson::value(repRec);
				out["replay_playback"] = picojson::value(repPlay);
				out["replay_frames_recorded"] = picojson::value(static_cast<double>(repFrames));
				out["replay_playback_frames"] = picojson::value(static_cast<double>(repPlayFrames));
				out["replay_checksum_mismatches"] = picojson::value(static_cast<double>(repMis));
				out["spectate_chunks_uploaded"] = picojson::value(static_cast<double>(specChunks));
			}
		}
	}


	void SetSaltyRunback(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.saltyRunback = enabled;
	}

	namespace Detail
	{
		bool ResolveDefaultAutoSkipResults() noexcept
		{
			auto parseEnv = [](const char* key, bool& out) noexcept -> bool {
				const char* v = std::getenv(key);
				if (!v || !v[0])
					return false;
				if (v[0] == '0' || v[0] == 'f' || v[0] == 'F' || v[0] == 'n' || v[0] == 'N')
				{
					out = false;
					return true;
				}
				if (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y')
				{
					out = true;
					return true;
				}
				return false;
			};
			bool val = true; // BrawlOnline default: skip Results straight back to Online CSS
			if (parseEnv("FORGLORY_SKIP_RESULTS", val))
				return val;
			if (parseEnv("SM4SHNET_SKIP_RESULTS", val))
				return val;
			return true;
		}

		void ClearMatchSessionHandoverStateLocked() noexcept
		{
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_rankedOpponentName.clear();
			g_pairedOpponentName.clear();
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedRematchCount = 0u;
			g_pairedLastStageId = 0xFFu;
			g_holdZTracker.Reset();
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_hasPendingNetHandover = false;
			g_pendingNetHandover = {};
			g_pendingReenterStageSelectAfterCss = false;
			g_pendingBo3NextGame = false;
			g_pendingClearHandoverOnReturn = false;
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_desyncRecoveryCount = 0u;
			g_desyncDetectedInGame = false;
			g_desyncCountdownFrames = 0;
			g_charPickActive = false;
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickWinnerSlot = -1;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			ClearPlayerMiiState(g_charPickPeerMii);
			g_charPickPeerName.clear();
			g_deferredQueue.Clear();
		}

		// Preserves Smash 4's live in-RAM SaveData (system_data.bin + adjacent account_data.bin +
		// GuestMiiManager SaveData Mii slots) across Rollback::RestoreBaseSnapshot() so any
		// nametag/control profile, custom Mii, option, or My Music edit created after BaseSnapshot
		// capture is never rewound in RAM or deleted on disk auto-save. Also bumps the snapshot
		// rewind epoch so any in-flight async FSA save-write completion cannot corrupt rewound RAM.
		bool RestoreBaseSnapshotPreservingSaveData(int32_t& coreIndex)
		{
			auto readGuestBe32 = [](uint32_t va, uint32_t& out) noexcept -> bool {
				if (va < 0x10000000u || !memory_isAddressRangeAccessible(va, 4u))
					return false;
				out = ReadBE32(va);
				return true;
			};
			auto readGuestBytes = [](uint32_t va, uint8_t* dst, size_t len) noexcept -> bool {
				if (!dst || len == 0u || va < 0x10000000u ||
				    !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
					return false;
				std::memcpy(dst, memory_getPointerFromVirtualOffset(va), len);
				return true;
			};
			auto writeGuestBytes = [](uint32_t va, const uint8_t* src, size_t len) noexcept -> bool {
				if (!src || len == 0u || va < 0x10000000u ||
				    !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
					return false;
				uint8_t* dst = memory_getPointerFromVirtualOffset(va);
				Rollback::EnsureWritable(dst, len);
				std::memcpy(dst, src, len);
				return true;
			};

			ForGloryOnline::Hygiene::LiveSaveDataPreservationSnapshot saveSnap{};
			const bool capturedSave = ForGloryOnline::Hygiene::CaptureLiveSaveDataBeforeBaseRestore(
				saveSnap, readGuestBe32, readGuestBytes);

			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().BumpSnapshotRestoreEpoch();
			if (!Rollback::RestoreBaseSnapshot(coreIndex))
				return false;
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().BumpSnapshotRestoreEpoch();

			if (capturedSave)
			{
				const auto res = ForGloryOnline::Hygiene::RestoreLiveSaveDataAfterBaseRestore(
					saveSnap, readGuestBe32, readGuestBytes, writeGuestBytes);
				if (res.systemDataChanged || res.restoredAccountData || res.restoredGuestMiiSlots)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] Preserved live SaveData across BaseSnapshot restore (sys={} profiles={} miis={} acc={} gmSlots={})",
						res.restoredSystemData ? 1 : 0,
						res.profilesChanged ? 1 : 0,
						res.miiTableChanged ? 1 : 0,
						res.restoredAccountData ? 1 : 0,
						res.restoredGuestMiiSlots ? 1 : 0);
				}
			}
			return true;
		}
	} // namespace Detail

	void SetAutoSkipResults(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.autoSkipResults = enabled;
	}

	void OnFrameBoundary(int32_t& coreIndex)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;

		const uint64_t bootFrame = Rollback::GetBootSwapCount();

		// 1. Capture BaseSnapshot once after CSS settles and guest scene/portrait/layout managers are quiesced.
		bool checkBaseCapture = false;
		BaseSnapshotCaptureQuiesceInput quiesceIn{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingBaseCapture && !Rollback::HasBaseSnapshot())
			{
				checkBaseCapture = true;
				quiesceIn.bootFrame = bootFrame;
				quiesceIn.cssEnteredBootFrame = g_cssEnteredBootFrame;
				quiesceIn.onCssLive = g_onCssLive;
				quiesceIn.cssSceneThis = g_cssSceneThis;
				quiesceIn.cssUpdateFrame = g_cssUpdateFrame;
				quiesceIn.seqSceneThis = g_seqSceneThis;
				quiesceIn.sceneMgrThis = g_sceneMgrThis;
			}
		}
		if (checkBaseCapture && bootFrame >= quiesceIn.cssEnteredBootFrame + kBaseSnapshotMinCssWarmupFrames)
		{
			if (quiesceIn.seqSceneThis >= 0x10000000u && memory_isAddressRangeAccessible(quiesceIn.seqSceneThis, 4u))
			{
				const uint32_t liveSeqMgr = ReadBE32(quiesceIn.seqSceneThis);
				if (liveSeqMgr >= 0x01000000u)
					quiesceIn.sceneMgrThis = liveSeqMgr;
			}
			if (quiesceIn.sceneMgrThis >= 0x01000000u && memory_isAddressRangeAccessible(quiesceIn.sceneMgrThis, 0x15Cu))
			{
				quiesceIn.curScene = ReadBE32(quiesceIn.sceneMgrThis + 0x44u);
				if (quiesceIn.curScene >= 0x10000000u && memory_isAddressRangeAccessible(quiesceIn.curScene + 0x51u, 1u))
					quiesceIn.curIsExiting = ReadU8(quiesceIn.curScene + 0x51u);
				quiesceIn.enterCountdown = ReadBE32(quiesceIn.sceneMgrThis + 0x124u);
				quiesceIn.exitCountdown = ReadBE32(quiesceIn.sceneMgrThis + 0x128u);
				quiesceIn.transitionMode = ReadBE32(quiesceIn.sceneMgrThis + 0x12Cu);
				quiesceIn.replaceRequested = ReadU8(quiesceIn.sceneMgrThis + 0x159u);
				quiesceIn.popRequested = ReadU8(quiesceIn.sceneMgrThis + 0x15Au);
				quiesceIn.replaceRootRequested = ReadU8(quiesceIn.sceneMgrThis + 0x15Bu);
			}
			uint32_t portraitTopState = 0u;
			if (memory_isAddressRangeAccessible(0x102F72CCu, 4u))
			{
				const uint32_t pmWrap = ReadBE32(0x102F72CCu);
				if (pmWrap >= 0x01000000u && memory_isAddressRangeAccessible(pmWrap, 4u))
				{
					const uint32_t pmImpl = ReadBE32(pmWrap);
					if (pmImpl >= 0x01000000u && memory_isAddressRangeAccessible(pmImpl, 0x44u))
					{
						const uint32_t depth = ReadBE32(pmImpl + 0x40u);
						if (depth < 16u)
						{
							portraitTopState = ReadBE32(pmImpl + depth * 4u);
							quiesceIn.portraitMgrIdle = (portraitTopState <= 1u);
						}
						else
						{
							quiesceIn.portraitMgrIdle = false;
						}
					}
				}
			}
			if (memory_isAddressRangeAccessible(0x102F704Cu, 4u))
			{
				const uint32_t lm = ReadBE32(0x102F704Cu);
				if (lm >= 0x01000000u && memory_isAddressRangeAccessible(lm, 0x0Cu))
				{
					const uint32_t lmMode = ReadBE32(lm + 0x08u);
					const uint8_t lmFlag0 = ReadU8(lm + 0x00u);
					quiesceIn.cssLayoutExitIdle = (lmMode != 1u) || ((lmFlag0 & 1u) != 0u);
				}
			}
			if (IsBaseSnapshotCaptureGuestStateQuiesced(quiesceIn))
			{
				if (Rollback::CaptureBaseSnapshot(coreIndex))
				{
					{
						std::lock_guard lk(g_mtx);
						g_pendingBaseCapture = false;
						g_baseSnapshotSeqSceneThis = g_seqSceneThis;
						g_baseSnapshotSceneMgrThis = (quiesceIn.sceneMgrThis >= 0x01000000u)
							? quiesceIn.sceneMgrThis
							: g_sceneMgrThis;
						g_baseSnapshotCssSceneThis = g_cssSceneThis;
						g_baseSnapshotCssBuiltForRoom = g_cssBuiltForRoom;
						// Preserve Searching if the user entered CSS from Online -> Ranked/Unranked/Direct!
						if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Booting)
							TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive);
					}
					cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot captured at bootFrame={} (scene={}, state={}, seq=0x{:08x}, mgr=0x{:08x}, css=0x{:08x}, portraitState={}) - ready",
						bootFrame, GetCurrentSceneName(), StateToString(g_state.load(std::memory_order_acquire)),
						g_baseSnapshotSeqSceneThis, g_baseSnapshotSceneMgrThis, g_baseSnapshotCssSceneThis, portraitTopState);
					{
						const std::string fields =
							std::string("{\"portrait_state\":") + std::to_string(portraitTopState) + "}";
						ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
							"base_snapshot_capture",
							bootFrame,
							GetCurrentSceneName(),
							ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
							StateToString(g_state.load(std::memory_order_acquire)),
							fields);
					}
				}
			}
			else if (bootFrame == quiesceIn.cssEnteredBootFrame + 90u)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Waiting to capture BaseSnapshot until guest CSS quiesces (onCss={} css=0x{:08x} cur=0x{:08x} exit={} ent={} ext={} mode={} pmIdle={} pmState={} layIdle={})",
					quiesceIn.onCssLive ? 1 : 0, quiesceIn.cssSceneThis, quiesceIn.curScene,
					static_cast<unsigned>(quiesceIn.curIsExiting), quiesceIn.enterCountdown,
					quiesceIn.exitCountdown, quiesceIn.transitionMode,
					quiesceIn.portraitMgrIdle ? 1 : 0, portraitTopState,
					quiesceIn.cssLayoutExitIdle ? 1 : 0);
			}
		}

		// 1a. Dispatch any cold-boot deferred matchmaking search now that BaseSnapshot is ready.
		if (Rollback::HasBaseSnapshot())
		{
			BrawlOnlineCore::SearchMode deferredMode = BrawlOnlineCore::SearchMode::Unranked;
			std::string deferredCode;
			bool deferredAllowPractice = false;
			bool flushDeferred = false;
			{
				std::lock_guard lk(g_mtx);
				if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Searching &&
				    g_deferredQueue.TakeIfReady(true, deferredMode, deferredCode, deferredAllowPractice))
				{
					TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive);
					flushDeferred = true;
				}
			}
			if (flushDeferred)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot ready - dispatching deferred SM4M queue (mode={})",
					static_cast<int>(deferredMode));
				if (!StartMatchmakingInternal(deferredMode, deferredCode, deferredAllowPractice))
				{
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					UpdateOnlineCssMsbtOverrides();
				}
			}
		}

		// Decrement pause-quit hint toast once per frame.
		if (int pf = g_pauseQuitHintFrames.load(std::memory_order_acquire); pf > 0)
			g_pauseQuitHintFrames.store(pf - 1, std::memory_order_release);

		auto clearPracticeStateForDirectLaunch = [&]() {
			g_pendingEnterPractice.store(false, std::memory_order_release);
			g_pendingExitPracticeToCss.store(false, std::memory_order_release);
			g_awaitingPracticeLaunch.store(false, std::memory_order_release);
			g_awaitingEnterState3.store(false, std::memory_order_release);
			g_meleeIntroAbortGate.Reset();
			g_inMeleeScene.store(false, std::memory_order_release);
			g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
			g_practiceFighterActivated.store(false, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			g_btn08Widget.store(0u, std::memory_order_release);
			Rollback::DisengageGameplayMatchRollback();
			{
				std::lock_guard lk(g_mtx);
				g_onlineCssLock = false;
				g_cssBoundLumenTexts.clear();
				g_panelLumenBindings.clear();
				g_lastCommittedPanel.fill({});
			}
			g_inPracticeQueue.store(false, std::memory_order_release);
		};

		auto exitPracticeToCss = [&](int32_t& ci) -> bool {
			g_pendingEnterPractice.store(false, std::memory_order_release);
			g_pendingExitPracticeToCss.store(false, std::memory_order_release);
			g_awaitingPracticeLaunch.store(false, std::memory_order_release);
			g_awaitingEnterState3.store(false, std::memory_order_release);
			g_meleeIntroAbortGate.Reset();
			g_inMeleeScene.store(false, std::memory_order_release);
			g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
			g_practiceFighterActivated.store(false, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			if (!RestoreBaseSnapshotPreservingSaveData(ci))
			{
				g_inPracticeQueue.store(false, std::memory_order_release);
				return false;
			}
			Rollback::DisengageGameplayMatchRollback();
			WriteBE32(kVaGlobalModeId, 0x01u);
			uint8_t fid = 4u;
			uint8_t cid = 0u;
			{
				std::lock_guard lk(g_mtx);
				if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
					g_seqSceneThis = g_baseSnapshotSeqSceneThis;
				if (g_baseSnapshotSceneMgrThis >= 0x01000000u)
					g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
				g_cssSceneThis = g_baseSnapshotCssSceneThis;
				g_cssBuiltForRoom = g_baseSnapshotCssBuiltForRoom;
				fid = (g_rememberedFighterId != 0xFFu && !IsRandomFighterId(g_rememberedFighterId)) ? g_rememberedFighterId : 4u;
				cid = g_rememberedCostumeId;
				const uint32_t sb0 = kVaCssSelectionBlock;
				WriteU8(sb0 + 0x18u + 0x02u, fid);
				WriteU8(sb0 + 0x18u + 0x04u, cid);
				WriteU8(sb0 + 0x18u + 0x05u, 0u);
				WriteU8(sb0 + 0x18u + 0x06u, 2u);
				WriteU8(sb0 + 0x18u + 0x07u, fid);
				WriteU8(sb0 + 0x18u + 0x08u, cid);
				g_onlineCssSession = true;
				g_onCssLive = true;
				g_cssExitingToMenu = false;
				g_cssEntryLifecycle.OnCssPush(Rollback::GetBootSwapCount());
				g_cssEntryLifecycle.OnCssUpdateLive(1u);
				g_onlineCssLock = false;
				g_localCoinPlaced = true;
				g_localLiveFighterId = fid;
				g_localLiveCostumeId = cid;
				g_cssUpdateFrame = 0u;
				g_cssMsbtRefreshPending = true;
				g_currentScene = "CharacterSelectNormalScene";
				g_pendingLocalCommit = true;
				g_pendingLocalCommitSlot = 0;
				g_pendingLocalCommitFid = fid;
				g_pendingLocalCommitCid = cid;
				g_pendingLocalCommitTeam = 0u;
				g_panelNothingCtrWidgets.fill(0u);
				g_panelNothingCtrCount = 0u;
				g_panelWinWidgets.fill(0u);
				g_panelWinCount = 0u;
				g_panelNametagObj.fill(0u);
				g_panelLumenDoc = 0u;
				g_panelTexts.fill({});
				g_cssLastPanelClosedMask = 0xFFu;
				g_cssBoundLumenTexts.clear();
				g_panelLumenBindings.clear();
				g_lastCommittedPanel.fill({});
			}
			// Reset visit restore latches and pre-seed remembered nametag BEFORE clearing
			// g_inPracticeQueue so OnFrameBoundary never observes BaseSnapshot's 120 ("No Name")
			// and wipes remembered nametag/KeyConfig.
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			(void)RestoreRememberedNameTagToCssSlot(0);
			g_btn08Widget.store(0u, std::memory_order_release);
			g_inPracticeQueue.store(false, std::memory_order_release);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4Online] Exited PracticeScene waiting room -> restored CSS (fid={}, cid={})",
				static_cast<unsigned>(fid), static_cast<unsigned>(cid));
			return true;
		};

		if (g_pendingExitPracticeToCss.exchange(false, std::memory_order_acq_rel))
		{
			if (g_inPracticeQueue.load(std::memory_order_acquire) || !g_onCssLive)
				exitPracticeToCss(coreIndex);
		}

		// Remember local CSS pick & live NameTag KeyConfig while idling, searching on CSS, or in Ranked char-pick
		State curState = g_state.load(std::memory_order_relaxed);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			bool onlineSessFlag = false;
			bool inRoomFlag = false;
			{
				std::lock_guard lk(g_mtx);
				onlineSessFlag = g_onlineCssSession;
				inRoomFlag = g_inRoomSessionMode;
			}
			const bool suppressOfflineDelay =
				(curState != State::LocalCssIdle && curState != State::Booting) ||
				onlineSessFlag ||
				inRoomFlag ||
				inPractice ||
				g_inOnlineStageStrike.load(std::memory_order_acquire) ||
				Rollback::IsSessionRunning() ||
				Rollback::IsReplayPlaybackActive();
			ForGloryOnline::Extensions::SetOfflineDelayOnlineSuppressed(suppressOfflineDelay);

			static int s_lastNotifiedOnlineDelay = -1;
			if (curState == State::InMatchRollback && Rollback::IsSessionRunning())
			{
				const int effDelay = Rollback::GetEffectiveInputDelay();
				if (effDelay != s_lastNotifiedOnlineDelay)
				{
					s_lastNotifiedOnlineDelay = effDelay;
					ForGloryOnline::Extensions::NotifyLastOnlineInputDelay(effDelay);
				}
			}
		}
#endif
		if (!inPractice && IsInteractiveCssNameTagState(curState))
		{
			uint8_t fid = 0xFF, cid = 0;
			if (ReadLocalCssPick(fid, cid))
			{
				g_rememberedFighterId = fid;
				g_rememberedCostumeId = cid;
			}
			bool canPollTag = false;
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				canPollTag = CanPollLiveCssNameTagLocked();
				inRoomNow = g_inRoomSessionMode;
			}
			if (canPollTag)
			{
				int localCssSlot = 0;
				if (inRoomNow)
				{
					const auto rmNow = GetEffectiveRoomSnapshot();
					if (rmNow.localSlot >= 0 && rmNow.localSlot < 4)
						localCssSlot = rmNow.localSlot;
				}
				uint8_t liveIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				if (ReadLocalCssKeyConfigForSlot(localCssSlot, liveIdx, liveKc, liveTag))
				{
					std::lock_guard lk(g_mtx);
					if (CanPollLiveCssNameTagLocked())
					{
						if (liveIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
						{
							g_rememberedNameTagIdx = liveIdx;
							g_hasRememberedKeyConfig = true;
							g_rememberedKeyConfig = liveKc;
							g_rememberedNameTag = liveTag;
						}
						else
						{
							g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
							g_hasRememberedKeyConfig = false;
							g_rememberedKeyConfig.fill(0);
							g_rememberedNameTag.clear();
						}
					}
				}
			}
		}

		// Pump active S4PG high-ping popup and S4CP Ranked / Paired Rematch sockets.
		PumpS4pgSocket();
		{
			bool pumpS4cp = (curState == State::RankedCharPick);
			if (!pumpS4cp)
			{
				std::lock_guard lk(g_mtx);
				pumpS4cp = (g_pairedRematchState == PairedRematchState::ActiveOnCss) || g_charPickActive;
			}
			if (pumpS4cp)
			{
				PumpS4cpSocket();
				curState = g_state.load(std::memory_order_acquire);
			}
		}

		// Flush throttled persisted CSS pick and reload if user logged in after initial boot.
		FlushPendingSavedPick();
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto accNow = BrawlOnlineCore::GetAccountInfo();
			if (accNow.loggedIn && !accNow.uid.empty())
				EnsurePersistedPickLoaded(accNow.uid);
		}

		// Milestone 3: Sync Rooms scene/screen + local CSS lock + QuickChat + StageSelectScene striking
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::GameAliveBeat();
			const std::string curScene = GetCurrentSceneName();
			if (curScene != g_lastReportedRoomScene)
			{
				g_lastReportedRoomScene = curScene;
				BrawlOnlineCore::RoomSetScene(curScene);
			}
			bool onCssLiveFlag = false;
			bool cssExitingFlag = false;
			{
				std::lock_guard lk(g_mtx);
				onCssLiveFlag = g_onCssLive;
				cssExitingFlag = g_cssExitingToMenu;
			}
			const bool onCss = !inPractice &&
			                   !cssExitingFlag &&
			                   (curState == State::LocalCssIdle || curState == State::Searching || curState == State::RankedCharPick) &&
			                   (curScene == "CharacterSelectNormalScene" || onCssLiveFlag);
			const auto room = BrawlOnlineCore::GetRoomSnapshot();
			// Guard against ghost 4-panel Room CSS when SM4M rejects Create/Join (e.g. status=auth_required):
			// never leave the player editing a non-existent room; surface a clear error and exit Room mode.
			{
				bool ghostRoomRejected = false;
				std::string rejectMsg;
				if (!g_mockRoomActive && room.error && !room.inRoom && !room.joining)
				{
					std::lock_guard lk(g_mtx);
					if (g_inRoomSessionMode)
					{
						ghostRoomRejected = true;
						g_inRoomSessionMode = false;
						g_roomLocalReady = false;
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						const bool isAuthErr =
							room.statusText.find("auth") != std::string::npos ||
							room.statusText.find("Auth") != std::string::npos ||
							room.statusText.find("sign in") != std::string::npos ||
							room.statusText.find("Sign in") != std::string::npos;
						rejectMsg = isAuthErr
							? "Sign in via the 4Glory launcher to play online."
							: (room.statusText.empty() ? "Could not join room." : room.statusText);
						SetTransientCssErrorLocked(rejectMsg, 6);
						BumpFilterSnapEpoch();
					}
				}
				if (ghostRoomRejected)
				{
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room rejected by server ('{}') - aborting ghost Room CSS cleanly", rejectMsg);
					QueueNativePopup(0u, rejectMsg, 0u, NativePopupPurpose::OnlineMenuNotice);
					if (onCss)
						g_pendingReplaceSceneNameVa.store(0x100CCAE0u, std::memory_order_release); // MenuButtonSequenceScene
				}
			}
			// Guard against SM4M QueueAck rejection, watchdog timeout (including empty errorMessage),
			// or unexpected backend Idle while Smash4Session is stuck in State::Searching (e.g. post-desync).
			if (curState == State::Searching)
			{
				const auto sst = BrawlOnlineCore::GetSearchStatus();
				bool deferredPendingNow = false;
				uint64_t searchElapsedMs = 0ull;
				{
					std::lock_guard lk(g_mtx);
					deferredPendingNow = g_deferredQueue.IsPending();
					if (g_searchStartedAt.time_since_epoch().count() > 0)
					{
						searchElapsedMs = static_cast<uint64_t>(
							std::chrono::duration_cast<std::chrono::milliseconds>(
								std::chrono::steady_clock::now() - g_searchStartedAt).count());
					}
				}
				const ActiveSearchHealthAction searchHealth = EvaluateActiveSearchHealth(
					curState, deferredPendingNow, sst.state, searchElapsedMs);
				if (searchHealth != ActiveSearchHealthAction::KeepSearching)
				{
					const bool isAuthErr =
						sst.errorMessage.find("auth") != std::string::npos ||
						sst.errorMessage.find("Auth") != std::string::npos ||
						sst.errorMessage.find("sign in") != std::string::npos ||
						sst.errorMessage.find("Sign in") != std::string::npos;
					const std::string msg = isAuthErr
						? "Sign in via the 4Glory launcher to play online."
						: (!sst.errorMessage.empty()
							? sst.errorMessage
							: (searchHealth == ActiveSearchHealthAction::AbortUnexpectedIdle
								? "Search stopped unexpectedly - press START to search again"
								: "Could not reach matchmaking server - try again"));
					cemuLog_log(LogType::Force,
						"[Smash4Online] Active search health abort (action={}, coreState={}, elapsedMs={}, msg='{}')",
						static_cast<int>(searchHealth), static_cast<int>(sst.state),
						static_cast<unsigned long long>(searchElapsedMs), msg);
					if (inPractice)
						exitPracticeToCss(coreIndex);
					CancelMatchmaking();
					{
						std::lock_guard lk(g_mtx);
						g_directPeerConnected = false;
						g_directOpponentName.clear();
						g_onlineCssLock = false;
						g_deferredQueue.Clear();
						SetTransientCssErrorLocked(msg, 6);
					}
					UpdateOnlineCssMsbtOverrides();
					if (isAuthErr)
						QueueNativePopup(0u, msg, 0u, NativePopupPurpose::OnlineMenuNotice);
				}
			}
			SyncGuestRulesFromRoomSnapshot(room, true);
			if (room.inRoom && !g_mockRoomActive && onCss)
				RefreshAvailableRulesets();
			const bool inRoomOrJoining = (room.inRoom || room.joining || g_inRoomSessionMode);
			// Screen enum matches Online::Rooms::Screen (1=Menus, 2=OnlineCss, 3=Room, 4=OnlineBusy, 5=Match).
			const bool inNativeRules = g_inNativeRuleFlow.load(std::memory_order_acquire);
			uint8_t screenCode = 1u;
			if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
				screenCode = 5u;
			else if ((onCss || inNativeRules) && inRoomOrJoining)
				screenCode = 3u;
			else if (curState == State::Searching)
				screenCode = 4u;
			else if (onCss)
				screenCode = 2u;
			if (screenCode != g_lastReportedRoomScreen)
			{
				g_lastReportedRoomScreen = screenCode;
				BrawlOnlineCore::RoomSetScreen(screenCode);
			}

			const uint64_t bootFrameNow = Rollback::GetBootSwapCount();
			const bool hasPendingReplace =
				(g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u);
			const bool pendingMenuSeqToCss =
				g_pendingMenuSeqToCss.load(std::memory_order_acquire);
			const bool pendingMenuViewExit =
				g_pendingMenuViewExit.load(std::memory_order_acquire);
			bool shouldRunCssExit = false;
			bool suppressedCssExit = false;
			OnlineCssEntryLifecycle lcSnap{};
			{
				std::lock_guard lk(g_mtx);
				lcSnap = g_cssEntryLifecycle;
				if (onCss && (g_cssEntryLifecycle.armedEntryGen == 0u ||
				              g_cssEntryLifecycle.liveCssGen >= g_cssEntryLifecycle.armedEntryGen))
				{
					g_wasOnCss = true;
				}
				const bool onMenuButton = (curScene == "MenuButtonSequenceScene");
				shouldRunCssExit = ShouldRunOnlineCssExitOnMenuReturn(
					g_wasOnCss,
					onMenuButton,
					g_onCssLive,
					g_hasCssBaseFinalize,
					g_cssEntryLifecycle,
					bootFrameNow,
					hasPendingReplace,
					pendingMenuSeqToCss,
					pendingMenuViewExit);
				if (shouldRunCssExit)
				{
					g_wasOnCss = false;
					g_cssEntryLifecycle.OnMenuExitCompleted();
				}
				else if (g_wasOnCss && onMenuButton && !hasPendingReplace &&
				         !pendingMenuSeqToCss && !pendingMenuViewExit)
				{
					suppressedCssExit = true;
				}
			}
			if (suppressedCssExit)
			{
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Suppressed stale Online CSS exit on MenuButtonSequenceScene (gen={}/live={}/fin={} inFlight={} onCssLive={})",
					lcSnap.armedEntryGen, lcSnap.liveCssGen, lcSnap.finalizedCssGen,
					lcSnap.menuSeqTransitionInFlight ? 1 : 0, onCssLiveFlag ? 1 : 0);
			}
			// Keep authoritative IsOnlineMode() in sync with MenuButtonSequenceScene views
			// (MenuViewWifiScene / MenuViewWifiOtherScene / With Friends modal = online;
			// backing out to offline Main Menu / Smash submenu = offline).
			if (curScene == "MenuButtonSequenceScene" && !shouldRunCssExit)
			{
				const int32_t mViewId = g_activeMenuViewId.load(std::memory_order_acquire);
				const uint32_t mViewVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
				const bool onWifiMenu = (mViewId == 2) || (mViewVtbl == 0x1010F20Cu) || (mViewVtbl == 0x1010F05Cu);
				bool hasModalOrOnline = false;
				{
					std::lock_guard lk(g_mtx);
					hasModalOrOnline = g_onlineCssSession || g_inRoomSessionMode || (g_codePrompt != CodePromptKind::None);
				}
				const bool wantOnlineMenu = onWifiMenu || hasModalOrOnline ||
				                            hasPendingReplace || pendingMenuSeqToCss || pendingMenuViewExit;
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(wantOnlineMenu);
			}
			// Leaving Online CSS back to menus automatically cancels search, unlocks CSS, and leaves active room.
			if (shouldRunCssExit)
			{
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"quit_reason",
					bootFrameNow,
					curScene,
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(curState),
					"{\"reason\":\"menu_return\"}");
				{
					bool wasPaired = false;
					bool hadLegacyPaired = false;
					{
						std::lock_guard lk(g_mtx);
						wasPaired = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
						hadLegacyPaired = g_pairedCssPeerActive;
					}
					if (wasPaired)
					{
						DisconnectPairedRematch(true, "");
					}
					else if (hadLegacyPaired)
					{
						Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
						if (BrawlOnlineCore::IsAvailable() && g_coreInited)
							BrawlOnlineCore::NotifyMatchSessionEnded();
					}
				}
				ClearOnlineCssMsbtOverrides();
				RestoreOfflineRulesIfSaved();
				CloseS4pgSocket();
				CloseS4cpSocket();
				g_btn08Widget.store(0u, std::memory_order_release);
				g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
				for (auto& s : g_srcInput)
					s.holdZ.Reset(false);
				bool reenterAfterInPlaceHandoff = false;
				BrawlOnlineCore::SearchMode reenterMode = BrawlOnlineCore::SearchMode::Unranked;
				std::string reenterCode;
				uint8_t reenterMaxP = 2u;
				bool reenterTeams = false;
				uint8_t reenterTeamId = 0xFFu;
				{
					std::lock_guard lk(g_mtx);
					g_cssExitingToMenu = false;
					if (g_inPlaceLauncherHandoff.ConsumeReenterOnMenuReturn(Rollback::GetBootSwapCount()))
					{
						reenterAfterInPlaceHandoff = true;
						reenterMode = g_inPlaceLauncherHandoff.mode;
						reenterCode = g_inPlaceLauncherHandoff.code;
						reenterMaxP = g_inPlaceLauncherHandoff.maxPlayers;
						reenterTeams = g_inPlaceLauncherHandoff.teams;
						reenterTeamId = g_inPlaceLauncherHandoff.teamId;
					}
					g_onlineCssSession = false;
					g_deferredQueue.Clear();
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_btn08LastRepurposedWidget = 0u;
					g_btn08LastRepurposedLine2.clear();
					g_panelNothingCtrWidgets.fill(0u);
					g_panelNothingCtrCount = 0u;
					g_panelWinWidgets.fill(0u);
					g_panelWinCount = 0u;
					g_panelLastWins.fill(0xFFFFu);
					g_panelNametagObj.fill(0u);
					g_panelLumenDoc = 0u;
					g_panelTexts.fill({});
					g_cssLastPanelClosedMask = 0xFFu;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_rulesSigInitialized = false;
					g_lastSyncedRulesSig.clear();
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_inTwosPartyMode = false;
					g_directPeerConnected = false;
					g_directOpponentName.clear();
					g_pairedCssPeerActive = false;
					g_pairedCssOpponentName.clear();
					g_pairedCssLocalReady = false;
					g_pairedCssRemoteReady = false;
					g_activeConnectCode.clear();
					g_directRandomStagePoolKey.clear();
					g_rankedOpponentName.clear();
					g_charPickActive = false;
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_charPickPeerHasKeyConfig = false;
					g_charPickPeerKeyConfig.fill(0);
					g_charPickPeerNametag.clear();
					g_pingCheckActive = false;
					g_mockRoomActive = false;
					if (g_codePrompt == CodePromptKind::RoomRulesModal ||
					    g_codePrompt == CodePromptKind::RankedPingPopup ||
					    (g_codePrompt == CodePromptKind::DirectConnectCode && g_keypadOpenedFromCss))
					{
						g_codePrompt = CodePromptKind::None;
						g_codePromptError.clear();
					}
				}
				if (curState == State::Searching)
					CancelMatchmaking();
				if (room.inRoom || room.joining)
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Returned to menus - leaving active {} room", BrandName());
					RoomLeave();
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::SetModRulesetSuspendedForOnlineRoom(false);
#endif
				if (!reenterAfterInPlaceHandoff)
				{
					const int32_t mViewId = g_activeMenuViewId.load(std::memory_order_acquire);
					const uint32_t mViewVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
					const bool stillOnWifiMenu = (mViewId == 2) || (mViewVtbl == 0x1010F20Cu) || (mViewVtbl == 0x1010F05Cu);
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(stillOnWifiMenu);
				}
				if (reenterAfterInPlaceHandoff)
				{
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
					EnsureBrawlOnlineCoreInit();
					if (reenterMode == BrawlOnlineCore::SearchMode::Direct)
						BrawlOnlineCore::SetDirectSearchOptions(reenterMaxP, reenterTeams, reenterTeamId);
					{
						std::lock_guard lk(g_mtx);
						g_deferredQueue.Clear();
						g_onlineCssSession = true;
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						g_roomLocalReady = false;
						g_inRoomSessionMode = false;
						g_inTwosPartyMode = false;
						g_activeSearchMode = reenterMode;
						g_activeConnectCode = (reenterMode == BrawlOnlineCore::SearchMode::Direct) ? reenterCode : std::string{};
						g_codePrompt = CodePromptKind::None;
						g_codePromptError.clear();
						g_cssBoundLumenTexts.clear();
						g_cssReadyBannerShown = false;
						g_cssMsbtRefreshPending = true;
						g_cssLastSearchSecRendered = UINT32_MAX;
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_cssUpdateFrame = 0;
						g_cssSceneThis = 0u;
						g_lastCommittedPanel.fill({});
					}
					BumpFilterSnapEpoch();
					UpdateOnlineCssMsbtOverrides();
					WriteBE32(kVaGlobalModeId, 0x01u);
					const char* lbl = "Entering Online CSS...";
					if (reenterMode == BrawlOnlineCore::SearchMode::Unranked) lbl = "Entering Unranked CSS...";
					else if (reenterMode == BrawlOnlineCore::SearchMode::Ranked) lbl = "Entering Ranked CSS...";
					else if (reenterMode == BrawlOnlineCore::SearchMode::Twos) lbl = "Entering 2v2 CSS...";
					else if (reenterMode == BrawlOnlineCore::SearchMode::Direct) lbl = "Entering Direct CSS...";
					ArmBootJoinCurtain(lbl);
					ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Re-arming launcher queue handoff (mode={}) after mid-exit CSS teardown -> re-entering Online CSS",
						static_cast<int>(reenterMode));
				}
			}

			// Wait until MenuButtonSequenceScene or a settled CSS (cssUpdateFrame >= 25) is live before triggering
			// launcher room/queue hand-off so we NEVER replace MeleeLocalSequenceScene / CharacterSelectNormalScene mid-load!
			uint32_t liveCssFrames = 0u;
			bool cssEntryTransitionGuarded = false;
			{
				std::lock_guard lk(g_mtx);
				liveCssFrames = g_cssUpdateFrame;
				cssExitingFlag = g_cssExitingToMenu;
				onCssLiveFlag = g_onCssLive;
				cssEntryTransitionGuarded = IsOnlineCssEntryTransitionGuarded(
					g_cssEntryLifecycle,
					Rollback::GetBootSwapCount(),
					g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u,
					g_pendingMenuSeqToCss.load(std::memory_order_acquire),
					g_pendingMenuViewExit.load(std::memory_order_acquire));
			}
			const bool cssSettled = IsCssSettledForLauncherHandoff(curScene, onCssLiveFlag, cssExitingFlag, liveCssFrames);
			const bool menuSettled =
				(g_sceneMgrThis >= 0x01000000u &&
				 curScene == "MenuButtonSequenceScene" &&
				 !g_pendingMenuSeqToCss.load(std::memory_order_acquire) &&
				 !g_pendingMenuViewExit.load(std::memory_order_acquire));
			const bool fgReadyForLauncherTransition =
				!cssEntryTransitionGuarded &&
				(curScene != "MeleeLocalSequenceScene") &&
				(menuSettled || cssSettled || (!IsForGloryMode() && onCss && liveCssFrames >= 25u));
			if (!g_launcherSeqInitialized)
			{
				g_launcherSeqInitialized = true;
				if (IsForGloryMode())
				{
					// Do not swallow pre-seeded cold-boot join-room.json requests (seq > 0).
					g_lastLauncherJoinSeq = 0u;
					g_lastLauncherCreateSeq = 0u;
					g_lastLauncherDirectSeq = 0u;
				}
				else
				{
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					g_lastLauncherDirectSeq = room.launcherDirectSeq;
				}
			}
			// Arm muted dark transition curtain immediately during cold-boot join-room.json
			// progression (Title -> MenuSequence -> MenuButtonSequence -> MeleeLocalSequence -> CSS)
			// so rapid menu-zoom transitions are smoothly masked until Online CSS settles.
			const bool pendingLauncherBootIpc =
				(room.launcherJoinSeq != g_lastLauncherJoinSeq) ||
				(room.launcherCreateSeq != g_lastLauncherCreateSeq) ||
				(room.launcherDirectSeq != g_lastLauncherDirectSeq);
			if (IsForGloryMode() && pendingLauncherBootIpc && !onCss &&
			    !g_bootJoinCurtainActive.load(std::memory_order_acquire) &&
			    !g_inMeleeScene.load(std::memory_order_acquire))
			{
				const char* lbl = "Entering Online CSS...";
				if (room.launcherJoinSeq != g_lastLauncherJoinSeq)
					lbl = "Joining Room...";
				else if (room.launcherCreateSeq != g_lastLauncherCreateSeq)
					lbl = "Creating Room...";
				else if (room.launcherDirectSeq != g_lastLauncherDirectSeq)
				{
					const uint8_t qCode = static_cast<uint8_t>(room.launcherDirectQueue & 0x7Fu);
					if (qCode == 1u) lbl = "Entering Unranked CSS...";
					else if (qCode == 2u) lbl = "Entering Ranked CSS...";
					else if (qCode == 3u) lbl = "Entering 2v2 CSS...";
					else lbl = "Entering Direct CSS...";
				}
				ArmBootJoinCurtain(lbl);
			}
			if (g_bootJoinCurtainActive.load(std::memory_order_acquire))
			{
				if (g_inMeleeScene.load(std::memory_order_acquire) || curState == State::StageStriking)
				{
					ClearBootJoinCurtain();
				}
				else if (onCss && liveCssFrames >= 16u && !pendingLauncherBootIpc &&
				         g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u)
				{
					BeginBootJoinCurtainFadeOut();
				}
			}
			if (fgReadyForLauncherTransition &&
			    CanAcceptLauncherIpc(GetMatchLifecyclePhase(), g_inMeleeScene.load(std::memory_order_acquire)))
			{
				if (room.launcherJoinSeq != g_lastLauncherJoinSeq || room.launcherCreateSeq != g_lastLauncherCreateSeq)
				{
					const bool isJoinReq = (room.launcherJoinSeq != g_lastLauncherJoinSeq);
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					ArmBootJoinCurtain(isJoinReq ? "Joining Room..." : "Creating Room...");
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
					g_btn08Widget.store(0u, std::memory_order_release);
					{
						std::lock_guard lk(g_mtx);
						ClearMatchSessionHandoverStateLocked();
						g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
						g_onlineCssSession = true;
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_cssUpdateFrame = 0;
						g_cssSceneThis = 0u;
						g_btn08LastRepurposedWidget = 0u;
						g_btn08LastRepurposedLine2.clear();
						g_panelNothingCtrWidgets.fill(0u);
						g_panelNothingCtrCount = 0u;
						g_panelWinWidgets.fill(0u);
						g_panelWinCount = 0u;
						g_panelLastWins.fill(0xFFFFu);
						g_panelNametagObj.fill(0u);
						g_panelLumenDoc = 0u;
						g_panelTexts.fill({});
						g_cssLastPanelOccMask = 0xFFu;
						g_cssLastPanelClosedMask = 0xFFu;
						g_cssLastPanelHidePromptMask = 0xFFu;
						g_cssLastPanelWinVisMask = 0xFFu;
						g_cssLast1v1HideP2 = -1;
						g_cssLastRoomLockSig = 0u;
						g_lastRoomLocalSlot = -1;
						g_roomSlotTransitionFrame = 0;
						g_panelP1McForced = false;
						g_rulesSigInitialized = false;
						g_lastSyncedRulesSig.clear();
						g_lastCommittedPanel.fill({});
						g_cssBoundLumenTexts.clear();
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						g_roomLocalReady = false;
						g_inRoomSessionMode = true;
						g_codePrompt = CodePromptKind::None;
					}
					WriteBE32(kVaGlobalModeId, 0x01u);
					ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
				}
				else if (room.launcherDirectSeq != g_lastLauncherDirectSeq)
				{
					g_lastLauncherDirectSeq = room.launcherDirectSeq;
#if defined(ENABLE_4GLORY_PLUGIN)
					const auto handoff = ForGloryOnline::ResolveLauncherQueueHandoff(room.launcherDirectQueue);
					const uint8_t q = handoff.queueCode;
					const bool autoQueueOptIn = handoff.autoQueue;
#else
					const uint8_t q = static_cast<uint8_t>(room.launcherDirectQueue & 0x7Fu);
					const bool autoQueueOptIn = (q != 0u) && ((room.launcherDirectQueue & 0x80u) != 0u);
#endif
					BrawlOnlineCore::SearchMode lmode = BrawlOnlineCore::SearchMode::Direct;
					std::string lcode = room.launcherDirectCode;
					if (q == 1u) { lmode = BrawlOnlineCore::SearchMode::Unranked; lcode.clear(); }
					else if (q == 2u) { lmode = BrawlOnlineCore::SearchMode::Ranked; lcode.clear(); }
					else if (q == 3u) { lmode = BrawlOnlineCore::SearchMode::Twos; lcode.clear(); }

					if (!autoQueueOptIn || lmode == BrawlOnlineCore::SearchMode::Direct)
					{
						// Normal launcher handoffs (Unranked / Ranked / 2v2 / Direct 1v1 invite) ALWAYS
						// land IDLE on the target mode's Online CSS so the player picks their fighter
						// first and presses START to search (zero auto-queue before character selection!).
						if (room.inRoom || room.joining)
							RoomLeave();
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode())
							ForGloryOnline::Extensions::SetModRulesetSuspendedForOnlineRoom(false);
#endif
						if (curState == State::Searching)
							CancelMatchmaking();
						EnsureBrawlOnlineCoreInit();
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
						if (lmode == BrawlOnlineCore::SearchMode::Direct)
						{
							BrawlOnlineCore::SetDirectSearchOptions(
								room.launcherDirectMaxPlayers,
								room.launcherDirectTeams,
								room.launcherDirectTeamId);
						}
						bool needCssRebuild = false;
						bool hadActiveSession = false;
						{
							std::lock_guard lk(g_mtx);
							needCssRebuild = ShouldRebuildCssForLauncherQueueHandoff(
								onCss, g_inRoomSessionMode, g_cssBuiltForRoom);
							hadActiveSession = g_hasActiveHandover || g_hasPendingNetHandover ||
								g_pairedRematchState != PairedRematchState::Idle ||
								g_charPickActive || g_directPeerConnected;
							ClearMatchSessionHandoverStateLocked();
							g_onlineCssSession = true;
							g_roomBarFocused = false;
							g_roomLocalReady = false;
							g_lastReportedRoomReady = false;
							g_lastReportedRoomCoinPlaced = false;
							g_lastReportedRoomCoinFid = 0xFFu;
							g_lastReportedRoomCoinCid = 0u;
							g_inRoomSessionMode = false;
							g_inTwosPartyMode = false;
							g_directRandomStagePoolKey.clear();
							g_activeSearchMode = lmode;
							g_activeConnectCode = (lmode == BrawlOnlineCore::SearchMode::Direct) ? lcode : std::string{};
							g_codePrompt = CodePromptKind::None;
							g_codePromptError.clear();
							g_cssBoundLumenTexts.clear();
							g_cssReadyBannerShown = false;
							g_cssMsbtRefreshPending = true;
							g_cssLastSearchSecRendered = UINT32_MAX;
							g_cssLastTeamModeApplied = -1;
							g_cssLastRulesSyncSig = 0u;
							g_cssLast1v1HideP2 = -1;
							g_cssLastPanelOccMask = 0xFFu;
							g_cssLastPanelHidePromptMask = 0xFFu;
							if (needCssRebuild)
							{
								g_inPlaceLauncherHandoff.Reset();
								g_btn08Widget.store(0u, std::memory_order_release);
								g_onCssLive = false;
								g_cssAutoJoinedThisEntry = false;
								g_cssUpdateFrame = 0;
								g_cssSceneThis = 0u;
								g_btn08LastRepurposedWidget = 0u;
								g_btn08LastRepurposedLine2.clear();
								g_panelNothingCtrWidgets.fill(0u);
								g_panelNothingCtrCount = 0u;
								g_panelWinWidgets.fill(0u);
								g_panelWinCount = 0u;
								g_panelLastWins.fill(0xFFFFu);
								g_panelNametagObj.fill(0u);
								g_panelLumenDoc = 0u;
								g_panelTexts.fill({});
								g_cssLastPanelClosedMask = 0xFFu;
								g_cssLastPanelWinVisMask = 0xFFu;
								g_lastCommittedPanel.fill({});
								g_rulesSigInitialized = false;
								g_lastSyncedRulesSig.clear();
							}
							else
							{
								g_inPlaceLauncherHandoff.Arm(
									lmode,
									(lmode == BrawlOnlineCore::SearchMode::Direct) ? lcode : std::string{},
									room.launcherDirectMaxPlayers,
									room.launcherDirectTeams,
									room.launcherDirectTeamId,
									Rollback::GetBootSwapCount());
							}
						}
						if (hadActiveSession)
						{
							CloseS4cpSocket();
							CloseS4ssSocket();
							g_inOnlineStageStrike.store(false, std::memory_order_release);
							g_pendingEnterStageSelect.store(false, std::memory_order_release);
							g_sssAnyonePicksActive.store(false, std::memory_order_release);
							g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
							if (IsForGloryMode())
							{
								ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
								ForGloryOnline::Extensions::ClearRankedSssSet();
							}
#endif
							if (BrawlOnlineCore::IsAvailable() && g_coreInited)
							{
								BrawlOnlineCore::StageSetupEnd();
								BrawlOnlineCore::NotifyMatchSessionEnded();
							}
						}
						BumpFilterSnapEpoch();
						UpdateOnlineCssMsbtOverrides();
						WriteBE32(kVaGlobalModeId, 0x01u);
						if (needCssRebuild)
						{
							const char* lbl = "Entering Online CSS...";
							if (lmode == BrawlOnlineCore::SearchMode::Unranked) lbl = "Entering Unranked CSS...";
							else if (lmode == BrawlOnlineCore::SearchMode::Ranked) lbl = "Entering Ranked CSS...";
							else if (lmode == BrawlOnlineCore::SearchMode::Twos) lbl = "Entering 2v2 CSS...";
							else if (lmode == BrawlOnlineCore::SearchMode::Direct) lbl = "Entering Direct CSS...";
							ArmBootJoinCurtain(lbl);
							ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
						}
						else if (ShouldApplyCssRulesImmediatelyOnInPlaceSwitch(needCssRebuild))
						{
							ApplyOnlineCssRulesAndAutoJoin(false);
							g_cssNativeRulesDirty.store(true, std::memory_order_release);
						}
						if (lmode == BrawlOnlineCore::SearchMode::Direct)
						{
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] Launcher Direct 1v1 invite '{}' -> landing IDLE on Direct CSS (pre-filled; press START to connect, rebuild={})",
								lcode, needCssRebuild ? 1 : 0);
						}
						else
						{
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] Launcher queue handoff (mode={}) -> landing IDLE on Online CSS (pick character and press START to search, rebuild={})",
								static_cast<int>(lmode), needCssRebuild ? 1 : 0);
						}
					}
					else if (StartMatchmaking(lmode, lcode))
					{
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
						{
							std::lock_guard lk(g_mtx);
							g_onlineCssSession = true;
							g_cssAutoJoinedThisEntry = false;
							g_inRoomSessionMode = false;
							g_inTwosPartyMode = false;
							g_codePrompt = CodePromptKind::None;
						}
						WriteBE32(kVaGlobalModeId, 0x01u);
						if (!onCss)
						{
							ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
						}
						else
						{
							ApplyOnlineCssRulesAndAutoJoin(false);
							g_cssNativeRulesDirty.store(true, std::memory_order_release);
						}
						cemuLog_log(LogType::Force, "[Smash4OnlineUI] Explicit harness autoQueue opt-in (mode={}) -> starting matchmaking",
							static_cast<int>(lmode));
					}
				}
			}

			// Poll Online::Chat / QuickChat wire messages for toast banner.
			{
				uint64_t pollSerial = g_lastChatSerial;
				bool needInitialCache = false;
				{
					std::lock_guard clk(g_chatViewCache.mtx);
					needInitialCache = !g_chatViewCache.valid;
				}
				if (needInitialCache)
					pollSerial = UINT64_MAX;
				bool chatChanged = false;
				auto chatSnap = BrawlOnlineCore::ChatGetView(pollSerial, chatChanged);
				const uint64_t frameNow = Rollback::GetBootSwapCount();
				const uint64_t nowMs = NowMonotonicMs();
				if (chatChanged)
				{
					g_lastChatSerial = chatSnap.serial;
					for (auto it = chatSnap.recentLines.rbegin(); it != chatSnap.recentLines.rend(); ++it)
					{
						if (it->kind == 0u || it->kind == 1u)
						{
							if (it->id != g_lastSeenChatLineId)
							{
								g_lastSeenChatLineId = it->id;
								std::lock_guard lk(g_mtx);
								g_quickChatBanner = it->sender.empty() ? it->text : (it->sender + ": " + it->text);
								g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
							}
							break;
						}
					}
					g_chatHasLinesOrActive.store(chatSnap.active || !chatSnap.recentLines.empty(), std::memory_order_release);
					std::lock_guard clk(g_chatViewCache.mtx);
					g_chatViewCache.snap = std::move(chatSnap);
					g_chatViewCache.serial = g_chatViewCache.snap.serial;
					g_chatViewCache.valid = true;
					g_chatViewCache.refreshedFrame = frameNow;
					g_chatViewCache.refreshedMs = nowMs;
				}
				else
				{
					std::lock_guard clk(g_chatViewCache.mtx);
					if (g_chatViewCache.valid && g_chatViewCache.serial == g_lastChatSerial)
					{
						g_chatViewCache.refreshedFrame = frameNow;
						g_chatViewCache.refreshedMs = nowMs;
					}
				}
			}

			BrawlOnlineCore::QuickChatSetOnCss(onCss);
			if (onCss)
			{
				std::string sentQc;
				const auto qcView = BrawlOnlineCore::QuickChatTick(sentQc);
				g_quickChatOpen.store(qcView.open, std::memory_order_release);
				if (!sentQc.empty())
				{
					std::lock_guard lk(g_mtx);
					g_quickChatBanner = sentQc;
					g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				}
				// Poll preserved between-game peer transport on Online CSS so a remote Hold-Z / exit
				// disconnect is detected on the very next frame (zero 7-second timeout stall!).
				bool pairedCssNow = false;
				{
					std::lock_guard lk(g_mtx);
					pairedCssNow = g_pairedCssPeerActive;
				}
				if (pairedCssNow)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
					{
						if (auto* transport = ForGloryOnline::CoreBackend::GetTransportAdapter())
						{
							if (transport->IsConnected())
								transport->PollNetwork();
							if (transport->HasPeerDisconnected())
								DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/true);
						}
					}
#endif
					if (Rollback::HasPeerDisconnected())
						DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/true);
				}
				if (room.inRoom && !g_mockRoomActive && room.localSlot >= 0 && room.localSlot < 4)
				{
					// Report placed coin (ready=false -> "Choosing...") and locked-in ready (ready=true -> "Ready"),
					// strictly change-driven to avoid 60 Hz mutex/lock spam on Room CSS.
					bool coinPlacedSnap = false;
					bool localReadySnap = false;
					uint8_t remFidSnap = 0xFFu;
					uint8_t remCidSnap = 0u;
					uint8_t stocksSnap = 2u;
					{
						std::lock_guard lk(g_mtx);
						coinPlacedSnap = g_localCoinPlaced;
						localReadySnap = g_roomLocalReady;
						remFidSnap = g_rememberedFighterId;
						remCidSnap = g_rememberedCostumeId;
						stocksSnap = g_roomRules.stocks;
					}
					uint8_t coinFid = 0xFF, coinCid = 0;
					const bool hasCoin = ReadLocalCssPick(coinFid, coinCid);
					const uint8_t reportFid = (coinPlacedSnap && hasCoin) ? coinFid : 0xFFu;
					const uint8_t reportCid = (coinPlacedSnap && hasCoin) ? coinCid : 0u;
					const uint32_t lockSig =
						(localReadySnap ? 0x80000000u : 0u) ^
						((room.gameNumber & 0xFFu) << 20) ^
						(static_cast<uint32_t>(reportFid) << 12) ^
						(static_cast<uint32_t>(reportCid) << 4) ^
						static_cast<uint32_t>(stocksSnap & 0x0Fu);
					if (lockSig != g_cssLastRoomLockSig)
					{
						g_cssLastRoomLockSig = lockSig;
						BrawlOnlineCore::RoomSetLocalLock(localReadySnap, room.gameNumber, reportFid, reportCid, stocksSnap);
					}
				}
			}

			// StageSelectScene "S4SS" fallback pump if update hook hasn't ticked yet (no blind hover-submitting!)
			if (g_inOnlineStageStrike.load(std::memory_order_acquire) && g_sssSceneThis == 0)
			{
				if (PumpS4ssSocket())
				{
					g_sssLocksDirty.store(true, std::memory_order_release);
				}
				if (g_sssAnyonePicksActive.load(std::memory_order_acquire))
				{
					std::lock_guard lk(g_mtx);
					if (g_sssAnyonePicksCoord.active && g_sssAnyonePicksCoord.isHost &&
					    g_sssAnyonePicksCoord.decided && !g_sssAnyonePicksCoord.readyToFinish)
					{
						(void)g_sssAnyonePicksCoord.TickHostAckWait();
					}
				}
				uint16_t readyStage = 0xFFFFu;
				int8_t readyForm = -1;
				if (ShouldFinishOnlineStageStrikeNow(readyStage, readyForm))
					FinishOnlineStageStrike(readyStage, readyForm);
			}
		}

		// 1b. Poll BrawlOnlineCore (or harness test injection) for a completed matchmaking OR 2-4P room match.
		const bool canTakeHandover = (curState == State::Searching || curState == State::LocalCssIdle) && !g_pingCheckActive;
		if (canTakeHandover && Rollback::HasBaseSnapshot())
		{
			BrawlOnlineCore::MatchHandover ho{};
			bool gotHandover = false;
			bool wasInjectedTest = false;
			bool skipStageStrike = false;
			bool enableCharPick = false;
			bool skipPingCheck = false;
			bool canStartLiveRoomMatch = true;
			{
				std::lock_guard lk(g_mtx);
				canStartLiveRoomMatch = CanStartRoomMatchOnCss(
					g_inRoomSessionMode, g_onCssLive, g_cssSceneThis,
					g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u);
				if (g_hasInjectedTestHandover)
				{
					ho = std::move(g_injectedTestHandover);
					g_hasInjectedTestHandover = false;
					wasInjectedTest = true;
					skipStageStrike = g_injectedSkipStageStrike;
					g_injectedSkipStageStrike = false;
					enableCharPick = g_injectedEnableCharPick;
					g_injectedEnableCharPick = false;
					skipPingCheck = g_injectedSkipPingCheck;
					g_injectedSkipPingCheck = false;
					gotHandover = true;
				}
			}
			if (!gotHandover && canStartLiveRoomMatch && BrawlOnlineCore::IsAvailable())
				gotHandover = BrawlOnlineCore::TakeCompletedMatch(ho);

			if (gotHandover)
			{
				// Prevent MainLoopSeam from staging PracticeScene once a match has already been found.
				g_pendingEnterPractice.store(false, std::memory_order_release);
				bool wasRoomMode = false;
				bool wasRoomReady = false;
				bool hadLocalCoin = false;
				{
					std::lock_guard lk(g_mtx);
					wasRoomMode = g_inRoomSessionMode;
					wasRoomReady = g_roomLocalReady;
					hadLocalCoin = g_localCoinPlaced;
					g_activeMatchId = ho.matchId;
					g_activeGameNumber = 0;
					g_recordedResultForGame = 0;
					g_setWins = {};
					g_lastMatchResult = {};
					g_activeHandover = ho;
					g_hasActiveHandover = true;
					g_pendingBo3NextGame = false;
					g_pairedRematchState = PairedRematchState::Idle;
					g_pairedRematchCount = 0u;
					g_pairedLastStageId = 0xFFu;
					g_holdZTracker.Reset();
					g_pairedOpponentName.clear();
					for (const auto& p : ho.players)
					{
						if (!p.isLocal && !p.displayName.empty())
						{
							g_pairedOpponentName = p.displayName;
							break;
						}
					}
					g_pendingClearHandoverOnReturn = false;
					g_pendingReenterStageSelectAfterCss = false;
					g_peerDisconnectedLatched = false;
					g_disconnectCountdownFrames = 0;
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_desyncRecoveryCount = 0;
					g_lrasHoldFrames = 0;
					g_lrasLastSimFrame = UINT64_MAX;
					g_roomLocalReady = false;
					g_onlineCssLock = false;
					g_onlineCssTransientError.clear();
					g_charPickActive = false;
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_charPickPeerHasKeyConfig = false;
					g_charPickPeerKeyConfig.fill(0);
					g_charPickPeerNametag.clear();
					ClearPlayerMiiState(g_charPickPeerMii);
					g_charPickPeerName.clear();
				}
				if (ho.mode == BrawlOnlineCore::SearchMode::Ranked && BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::RankedOnSessionStart(ho);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingLrasAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_matchCtrlThis.store(0u, std::memory_order_release);

				MatchSetup setup = BuildSetupFromHandover(ho);
				bool enforceTeamColors = setup.teamBattle;
				if (!enforceTeamColors)
				{
					bool isRoomModeNow = false;
					bool mockActiveNow = false;
					BrawlOnlineCore::RoomSnapshot mockSnap{};
					{
						std::lock_guard lk(g_mtx);
						isRoomModeNow = g_inRoomSessionMode;
						mockActiveNow = g_mockRoomActive;
						if (mockActiveNow)
							mockSnap = g_mockRoomSnapshot;
					}
					if (isRoomModeNow)
					{
						const auto rmNow = mockActiveNow ? mockSnap
							: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
						enforceTeamColors = (rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
						                     rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					}
				}
				uint8_t liveCheckFid = 0xFFu, liveCheckCid = 0u;
				const bool hasLivePickNow = ReadLocalCssPick(liveCheckFid, liveCheckCid);
				const bool localNeedsRoomCharPick =
					wasRoomMode && !wasInjectedTest && !wasRoomReady && (!hadLocalCoin || !hasLivePickNow);
				bool needRoomCharPick = false;
				uint8_t gcMask = 0u;
				const PreMatchOutcome pm = ExchangePreMatchPicks(ho, setup, gcMask, enforceTeamColors,
					enableCharPick, skipPingCheck, skipStageStrike,
					localNeedsRoomCharPick, &needRoomCharPick);
				const bool preLockLocalCharPick = ShouldPreLockRoomCharPick(needRoomCharPick, localNeedsRoomCharPick);
				if (needRoomCharPick)
				{
					enableCharPick = true;
					cemuLog_log(LogType::Force, "[Smash4Online] Room Guest had no locked pick - routing to S4CP character pick instead of default Mario (preLockLocal={})",
						preLockLocalCharPick ? 1 : 0);
				}
				const bool practiceActiveOrStaged = NeedsPracticeExitToCss(
					g_inPracticeQueue.load(std::memory_order_acquire),
					g_awaitingPracticeLaunch.load(std::memory_order_acquire));
				if (pm == PreMatchOutcome::Mismatch)
				{
					if (practiceActiveOrStaged)
						exitPracticeToCss(coreIndex);
					{
						std::lock_guard lk(g_mtx);
						ClearMatchSessionHandoverStateLocked();
						SetTransientCssErrorLocked("Opponent timed out or setup mismatch", 5);
					}
					CloseS4cpSocket();
					CloseS4ssSocket();
					g_inOnlineStageStrike.store(false, std::memory_order_release);
					g_pendingEnterStageSelect.store(false, std::memory_order_release);
					g_sssAnyonePicksActive.store(false, std::memory_order_release);
					g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
						ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
					BrawlOnlineCore::StageSetupEnd();
					BrawlOnlineCore::NotifyMatchSessionEnded();
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					UpdateOnlineCssMsbtOverrides();
					return;
				}
				if (pm == PreMatchOutcome::PendingPingCheck)
				{
					if (practiceActiveOrStaged)
						exitPracticeToCss(coreIndex);
					return;
				}
				if (practiceActiveOrStaged)
				{
					uint8_t roomStageChoiceNow = 0u;
					{
						std::lock_guard lk(g_mtx);
						roomStageChoiceNow = g_roomRules.stageChoice;
					}
					const bool needsCharPick = ((ho.mode == BrawlOnlineCore::SearchMode::Ranked || wasRoomMode) && enableCharPick);
					const bool needsStrike = ShouldEnterStageSelectForMode(ho.mode, wasRoomMode, roomStageChoiceNow, skipStageStrike);
					if (needsCharPick)
					{
						exitPracticeToCss(coreIndex);
						StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
					}
					else if (needsStrike && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
					{
						if (exitPracticeToCss(coreIndex))
						{
							std::lock_guard lk(g_mtx);
							g_activeSetup = setup;
							g_pendingReenterStageSelectAfterCss = true;
							TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive);
						}
						else
						{
							StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
						}
					}
					else
					{
						// Clear PracticeScene waiting-room state without restoring BaseSnapshot here:
						// StartAfterPreMatch arms g_pendingLaunch and step 3 executes the single
						// RestoreBaseSnapshot in this same OnFrameBoundary() tick.
						clearPracticeStateForDirectLaunch();
						StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
						bool launchQueued = false;
						{
							std::lock_guard lk(g_mtx);
							launchQueued = g_pendingLaunch;
						}
						if (!launchQueued)
							exitPracticeToCss(coreIndex);
					}
				}
				else
				{
					StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
				}
			}
		}

		// 1c. Bo3 Game 2/3 counterpick OR Unranked/Direct 1v1 stay-paired rematch on CSS settle!
		{
			bool doReenterStrike = false;
			bool doEnterPairedRematch = false;
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingReenterStageSelectAfterCss && g_hasActiveHandover &&
				    curState == State::LocalCssIdle && g_onCssLive &&
				    g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
				{
					g_pendingReenterStageSelectAfterCss = false;
					ho = g_activeHandover;
					setup = g_activeSetup;
					g_hasPendingNetHandover = true;
					g_pendingNetHandover = ho;
					doReenterStrike = true;
				}
				else if (g_pairedRematchState == PairedRematchState::PendingCssEntry && g_hasActiveHandover &&
				         curState == State::LocalCssIdle && g_onCssLive &&
				         g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
				{
					g_pairedRematchState = PairedRematchState::Idle;
					ho = g_activeHandover;
					setup = g_activeSetup;
					doEnterPairedRematch = true;
				}
			}
			if (doEnterPairedRematch)
			{
				StartPairedRematchCss(ho, setup);
			}
			else if (doReenterStrike)
			{
				// Re-snapshot live local Nametag/KeyConfig across Bo3 Game 2/3 & StageSetup
				// so any control/tag edit created or updated after Game 1 carries cleanly forward.
				if (ho.localSlot >= 0 && ho.localSlot < 8)
				{
					bool freshHasKc = false;
					std::array<uint8_t, 60> freshKc{};
					std::string freshTag;
					SnapshotLocalKeyConfigAndNameTagForMatch(
						ho.localSlot, /*projectForNetplay=*/true, freshHasKc, freshKc, freshTag);
					std::lock_guard lk(g_mtx);
					auto& lp = g_activeSetup.players[ho.localSlot];
					if (freshHasKc)
					{
						lp.hasKeyConfig = true;
						lp.keyConfig = freshKc;
					}
					if (!freshTag.empty())
						lp.nametag = freshTag;
					setup = g_activeSetup;
				}
				const auto ss = (BrawlOnlineCore::IsAvailable() && g_coreInited)
					? BrawlOnlineCore::StageSetupCurrent()
					: BrawlOnlineCore::StageSetupView{};
				if (ss.active && ss.decidedStage != 0xFFFFu)
				{
					{
						std::lock_guard lk(g_mtx);
						g_hasPendingNetHandover = false;
						g_activeSetup.stageId = static_cast<uint8_t>(ss.decidedStage & 0xFFu);
						setup = g_activeSetup;
					}
					const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
					if (auto err = ConfigureGameplayNetForActiveEngine(ho, gcMask))
					{
						cemuLog_log(LogType::Force, "[Smash4Online] Desync replay netplay configure failed: {}", *err);
						{
							std::lock_guard lk(g_mtx);
							ClearMatchSessionHandoverStateLocked();
							SetTransientCssErrorLocked("Match ended due to desync", 5);
						}
						CloseS4cpSocket();
						CloseS4ssSocket();
						g_inOnlineStageStrike.store(false, std::memory_order_release);
						g_pendingEnterStageSelect.store(false, std::memory_order_release);
						g_sssAnyonePicksActive.store(false, std::memory_order_release);
						g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode())
						{
							ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
							ForGloryOnline::Extensions::ClearRankedSssSet();
						}
#endif
						BrawlOnlineCore::StageSetupEnd();
						BrawlOnlineCore::NotifyMatchSessionEnded();
						TransitionPhase(MatchLifecyclePhase::CssInteractive);
						UpdateOnlineCssMsbtOverrides();
					}
					else
					{
						cemuLog_log(LogType::Force, "[Smash4Online] Desync replay stage={} decided - relaunching directly (matchId={})",
							static_cast<unsigned>(setup.stageId), ho.matchId);
						RequestMatchLaunch(setup);
					}
				}
				else
				{
					bool inRoomNow = false;
					{
						std::lock_guard lk(g_mtx);
						inRoomNow = g_inRoomSessionMode;
					}
					const bool directAnyone = IsDirectAnyonePicksMode(ho.mode, inRoomNow);
					const bool needBeginSetup = directAnyone || !BrawlOnlineCore::StageSetupIsActive();
					const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
					StartS4ssSocket(ho, matchHash);
					cemuLog_log(LogType::Force, "[Smash4Online] Advancing -> re-entering native StageSelectScene for next game (matchId={}, directAnyone={}, beginSetup={})",
						ho.matchId, directAnyone ? 1 : 0, needBeginSetup ? 1 : 0);
					EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, needBeginSetup, directAnyone);
				}
			}
		}

		// 1c-bis. Phase (f): Detach network rollback cleanly once "GAME!" finishes and Results screen is shown (or auto-skipped).
		// Host-side non-stalling fallback: once MatchResult is irreversibly latched, never allow a stalled
		// Rollback::HandleBoundary() or unilaterally-detached peer (2P/3P/4P/2v2 or mixed 0.3.10) to hang
		// MeleeScene waiting for PPC guest HookUpdateResult() ticks (#173).
		MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		if ((curPhase == MatchLifecyclePhase::InMatchActive || curPhase == MatchLifecyclePhase::MatchEndedPendingExit) &&
		    !g_abortingToCss.load(std::memory_order_acquire) &&
		    Rollback::IsActive())
		{
			const auto netHudPost = Rollback::GetNetHudMetrics();
			const uint64_t nowMsPost = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			bool hostDetachArmed = false;
			bool hostPeerDisc = false;
			uint64_t hostStallMs = 0u;
			uint64_t hostElapsedMs = 0u;
			{
				std::lock_guard lk(g_mtx);
				const bool matchResultLatched =
					(curPhase == MatchLifecyclePhase::MatchEndedPendingExit) ||
					IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame);
				hostPeerDisc = g_peerDisconnectedLatched || netHudPost.peerDisconnected;
				hostStallMs = netHudPost.stallMs;
				hostElapsedMs = (g_matchResultWallMs != 0u && nowMsPost >= g_matchResultWallMs)
					? (nowMsPost - g_matchResultWallMs)
					: 0u;
				if (matchResultLatched &&
				    EvaluateHostPostMatchDetachLocked(
				        /*rollbackActive=*/true,
				        g_activeSetup.startNetSession,
				        /*aborting=*/false,
				        g_activeSetup.saltyRunback,
				        /*matchResultLatched=*/true,
				        hostPeerDisc,
				        hostStallMs,
				        hostElapsedMs))
				{
					hostDetachArmed = true;
				}
			}
			if (hostDetachArmed)
			{
				if (!g_pendingResultsNetDetach.exchange(true, std::memory_order_acq_rel))
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] MatchEnd host-side non-stalling detach armed (peerDisc={}, stallMs={}, elapsedMs={})",
						hostPeerDisc ? 1 : 0,
						static_cast<unsigned long long>(hostStallMs),
						static_cast<unsigned long long>(hostElapsedMs));
				}
			}
		}

		if ((curPhase == MatchLifecyclePhase::InMatchActive || curPhase == MatchLifecyclePhase::MatchEndedPendingExit) &&
		    !g_abortingToCss.load(std::memory_order_acquire) &&
		    g_pendingResultsNetDetach.exchange(false, std::memory_order_acq_rel))
		{
			bool bo3Next = false;
			bool stayPaired = false;
			{
				std::lock_guard lk(g_mtx);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/true);
				bo3Next = g_pendingBo3NextGame;
				stayPaired = !bo3Next && (g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
				g_pendingBo3NextGame = false;
				g_pendingClearHandoverOnReturn = false;
				g_roomLocalReady = false;
				if (bo3Next)
				{
					g_pendingReenterStageSelectAfterCss = true;
					g_pairedRematchState = PairedRematchState::Idle;
				}
				else if (stayPaired)
				{
					g_pairedRematchState = PairedRematchState::PendingCssEntry;
					g_pendingReenterStageSelectAfterCss = false;
				}
				else
				{
					g_pairedCssPeerActive = false;
					g_pairedCssOpponentName.clear();
					g_pairedCssLocalReady = false;
					g_pairedCssRemoteReady = false;
					g_hasActiveHandover = false;
					g_activeHandover = {};
					g_pendingReenterStageSelectAfterCss = false;
					g_pairedRematchState = PairedRematchState::Idle;
				}
			}
			if (!bo3Next && !stayPaired)
				CloseS4cpSocket();
			// Disengage gameplay rollback BEFORE NotifyMatchSessionEnded() so LogSummary() reads
			// the live route and non-zero peer RTT before the transport adapter shuts down!
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				Rollback::FlushReplayRecording();
				const uint32_t lastF = static_cast<uint32_t>(Rollback::GetSimFrame());
				picojson::object endObj;
				endObj["aborted"] = picojson::value(false);
				endObj["lastFrame"] = picojson::value(static_cast<double>(lastF));
				BrawlOnlineCore::ReplayEndGame(picojson::value(endObj).serialize(), lastF);
				BrawlOnlineCore::SpectateEndGame();
			}
			// Flush a symmetric match-end input tail to all 2P/3P/4P remote peers BEFORE
			// sending kDisconnect and closing the socket so peers 1-6 frames behind still
			// confirm anchor + buffer cleanly without stalling (#173).
			(void)Rollback::FlushMatchEndInputTail(kMatchEndTailFlushFrames);
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			StopMatchDriveKeepAwake();
			if (BrawlOnlineCore::IsAvailable() && g_coreInited && !bo3Next && !stayPaired)
			{
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
			}
			const ExitDisposition detDisp = bo3Next
				? ExitDisposition::ReturnToCssBo3Next
				: (stayPaired ? ExitDisposition::ReturnToCssStayPaired : ExitDisposition::ReturnToCssClear);
			TransitionPhase(MatchLifecyclePhase::ReturningToCss, detDisp);
			BumpFilterSnapEpoch();
			cemuLog_log(LogType::Force, "[Smash4Online] Results screen active - detached network rollback cleanly (bo3Next={}, stayPaired={})",
				bo3Next ? 1 : 0, stayPaired ? 1 : 0);
			{
				const std::string fields =
					std::string("{\"bo3_next\":") + (bo3Next ? "true" : "false") +
					",\"stay_paired\":" + (stayPaired ? "true" : "false") + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"results_detach",
					bootFrame,
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(State::ReturningToCss),
					fields);
			}
			curState = State::ReturningToCss;
			curPhase = MatchLifecyclePhase::ReturningToCss;
		}

		// 1d. In-Match LRAS (L+R+A+START held 15f) & Peer Disconnect 90f Banner -> clean abort to CSS
		bool allowWatchdog = false;
		{
			std::lock_guard lk(g_mtx);
			allowWatchdog = CanDetectDisconnectOrLras(curPhase, g_activeGameNumber, g_recordedResultForGame);
		}
		if (allowWatchdog && !g_abortingToCss.load(std::memory_order_acquire))
		{
			bool startNet = false;
			std::array<bool, 8> activeHuman{};
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
				for (int s = 0; s < 8; ++s)
					activeHuman[s] = g_activeSetup.players[s].active && !g_activeSetup.players[s].isCpu;
			}

			bool fireAbort = g_pendingLrasAbort.exchange(false, std::memory_order_acq_rel);
			bool isLocalLrasAbort = fireAbort;
			bool isPeerDiscAbort = false;
			const char* abortReason = fireAbort ? "harness LRAS" : nullptr;

			if (!fireAbort && !Rollback::IsResimulating())
			{
				const uint64_t simF = Rollback::GetSimFrame();
				bool lrasHeldNow = false;
				if (startNet)
				{
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					for (int s = 0; s < 8; ++s)
					{
						if (!activeHuman[s])
							continue;
						if ((gcMaskNow & (1u << s)) != 0u)
						{
							GameCube::PadStatus gc{};
							if (Rollback::TryGetRollbackGCInput(s, gc) &&
							    IsGcLrasHeld(gc.buttons, gc.triggerL, gc.triggerR))
							{
								lrasHeldNow = true;
								break;
							}
						}
						else
						{
							Rollback::PadInput p{};
							if (Rollback::TryGetRollbackInput(s, p) && IsVpadLrasHeld(p.buttons))
							{
								lrasHeldNow = true;
								break;
							}
						}
					}
				}
				else
				{
					lrasHeldNow = IsVpadLrasHeld(g_lastPrimaryHoldCanonical.load(std::memory_order_relaxed)) ||
					              IsVpadLrasHeld(g_lastInMatchVpadHold.load(std::memory_order_relaxed));
				}
				std::lock_guard lk(g_mtx);
				if (startNet && !g_activeSetup.pauseEnabled && !lrasHeldNow)
				{
					const int ls = std::clamp(g_activeHandover.localSlot, 0, 7);
					bool plusNow = false;
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					if ((gcMaskNow & (1u << ls)) != 0u)
					{
						GameCube::PadStatus gc{};
						plusNow = Rollback::TryGetRollbackGCInput(ls, gc) && (gc.buttons & GameCube::BTN_START) != 0u;
					}
					else
					{
						Rollback::PadInput p{};
						plusNow = Rollback::TryGetRollbackInput(ls, p) && (p.buttons & 0x0008u) != 0u;
					}
					if (plusNow && !g_prevLocalNetPlus)
						g_pauseQuitHintFrames.store(180, std::memory_order_release);
					g_prevLocalNetPlus = plusNow;
				}
				else if (lrasHeldNow)
				{
					g_prevLocalNetPlus = true;
				}
				if (!startNet || simF != g_lrasLastSimFrame)
				{
					g_lrasLastSimFrame = simF;
					if (lrasHeldNow)
						++g_lrasHoldFrames;
					else
						g_lrasHoldFrames = 0;
					if (g_lrasHoldFrames >= 15)
					{
						fireAbort = true;
						isLocalLrasAbort = true;
						abortReason = "L+R+A+START held 15 frames";
					}
				}
			}

			bool isDesyncAbort = false;
			if (!fireAbort && startNet)
			{
				const auto netHud = Rollback::GetNetHudMetrics();
				const bool testDesync = g_testDesyncTrigger.exchange(false, std::memory_order_acq_rel);
				const bool desyncNow = (netHud.desyncs > 0) || testDesync;
				{
					std::lock_guard lk(g_mtx);
					if (desyncNow && !g_desyncDetectedInGame)
					{
						g_desyncDetectedInGame = true;
						g_desyncCountdownFrames = 90;
						++g_desyncRecoveryCount;
						cemuLog_log(LogType::Force, "[Smash4Online] In-game desync detected (netDesyncs={}, test={}, recoveryCount={}) - displaying banner for 90 frames",
							static_cast<unsigned long long>(netHud.desyncs), testDesync ? 1 : 0, g_desyncRecoveryCount);
					}
					if (g_desyncDetectedInGame)
					{
						if (g_desyncCountdownFrames > 0)
							--g_desyncCountdownFrames;
						if (g_desyncCountdownFrames <= 0)
						{
							fireAbort = true;
							isDesyncAbort = true;
							abortReason = "in-game desync detected (90f banner elapsed)";
						}
					}
				}
				if (!fireAbort)
				{
					const bool disc = netHud.peerDisconnected || (netHud.stallMs > 5000);
					std::lock_guard lk(g_mtx);
					if (disc && !g_peerDisconnectedLatched)
					{
						g_peerDisconnectedLatched = true;
						g_disconnectCountdownFrames = 90;
						cemuLog_log(LogType::Force, "[Smash4Online] Opponent disconnected (peerDisc={}, stallMs={}) - displaying banner for 90 frames",
							netHud.peerDisconnected ? 1 : 0, netHud.stallMs);
					}
					if (g_peerDisconnectedLatched)
					{
						if (g_disconnectCountdownFrames > 0)
							--g_disconnectCountdownFrames;
						if (g_disconnectCountdownFrames <= 0)
						{
							fireAbort = true;
							isPeerDiscAbort = true;
							abortReason = "opponent disconnect timeout (90f banner elapsed)";
						}
					}
				}
			}

			if (fireAbort)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Clean match abort triggered ({}) - setting MeleePause abort flags & returning to CSS",
					abortReason ? abortReason : "abort");
				{
					const char* reasonTag = isDesyncAbort ? "desync" : (isPeerDiscAbort ? "peer_disconnect" : (isLocalLrasAbort ? "lras" : "abort"));
					const std::string fields =
						std::string("{\"reason\":") + ForGloryOnline::Hygiene::JsonEscapeString(reasonTag) +
						",\"detail\":" + ForGloryOnline::Hygiene::JsonEscapeString(abortReason ? abortReason : "abort") + "}";
					ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
						"quit_reason",
						bootFrame,
						GetCurrentSceneName(),
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
						StateToString(curState),
						fields);
				}
				g_abortingToCss.store(true, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_loggedLrasFadeAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
				const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
				if (bc >= 0x10000000u)
					ApplyMeleeAbortFlags(bc);
				bool replayStage = false;
				uint16_t curStageId = 1u;
				bool rankedNow = false;
				uint32_t gameNumNow = 1u;
				uint32_t recCount = 0u;
				uint8_t localSlotNow = 0u;
				{
					std::lock_guard lk(g_mtx);
					if (!isDesyncAbort && g_peerDisconnectedLatched)
					{
						isPeerDiscAbort = true;
						isLocalLrasAbort = false;
					}
					g_activeSetup.saltyRunback = false;
					g_pendingSaltyRunback = false;
					curStageId = g_activeSetup.stageId;
					rankedNow = g_activeSetup.rankedMode;
					gameNumNow = std::max<uint32_t>(1u, g_activeGameNumber);
					recCount = g_desyncRecoveryCount;
					localSlotNow = static_cast<uint8_t>(std::clamp(g_activeHandover.localSlot, 0, 7));
					const bool stageSetupActiveNow =
						(BrawlOnlineCore::IsAvailable() && g_coreInited) && BrawlOnlineCore::StageSetupIsActive();
					replayStage = ShouldReplayStageOnDesync(
						isDesyncAbort, rankedNow, g_inRoomSessionMode,
						g_roomRules.bestOf, stageSetupActiveNow, recCount);
					if (replayStage)
					{
						g_pendingBo3NextGame = true;
						g_pendingClearHandoverOnReturn = false;
					}
					else
					{
						g_pendingBo3NextGame = false;
						g_pendingClearHandoverOnReturn = true;
					}
					g_pendingReturnToCss = true;
					g_abortReturnDeadlineFrame = bootFrame + kAbortReturnFallbackDeadlineFrames;
				}
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					if (isDesyncAbort && replayStage)
					{
						BrawlOnlineCore::StageSetupOnGameDesyncRestart(curStageId);
					}
					else if (rankedNow && (isDesyncAbort || isPeerDiscAbort || isLocalLrasAbort))
					{
						const uint32_t simFramesNow = static_cast<uint32_t>(Rollback::GetSimFrame());
						cemuLog_log(LogType::Force, "[Smash4Online] Dispatching RankedOnMatchAbort (desync={} peerDisc={} lras={} simFrames={} localSlot={})",
							isDesyncAbort ? 1 : 0, isPeerDiscAbort ? 1 : 0, isLocalLrasAbort ? 1 : 0,
							simFramesNow, static_cast<unsigned>(localSlotNow));
						BrawlOnlineCore::RankedOnMatchAbort(
							isDesyncAbort, isPeerDiscAbort, isLocalLrasAbort,
							false, gameNumNow, curStageId,
							simFramesNow, recCount, localSlotNow);
					}
				}
			}
		}

		// Safety fallback: if LRAS/disconnect abort hasn't reached CSS within 180 frames, force scene replace!
		// Stays armed whenever (ReturningToCss || g_inMeleeScene) && g_abortingToCss so no transition can disarm it.
		if (ShouldArmAbortReturnFallback(GetMatchLifecyclePhase(),
		                                 g_inMeleeScene.load(std::memory_order_acquire),
		                                 g_abortingToCss.load(std::memory_order_acquire)))
		{
			bool deferringIntro = false;
			if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire))
			{
				bool firstLog = false;
				deferringIntro = g_meleeIntroAbortGate.StepPendingAbortHostTick(firstLog);
				if (firstLog)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] Deferring MeleePause abort flags while MeleeScene::State_IntroWait completes");
				}
			}
			bool forceReplace = false;
			{
				std::lock_guard lk(g_mtx);
				if (deferringIntro && g_abortReturnDeadlineFrame > 0)
				{
					// INVARIANT-TIMING(keep full 180f native teardown budget after State_IntroWait exits into State_Battle)
					const uint64_t extended = bootFrame + kAbortReturnFallbackDeadlineFrames;
					if (extended > g_abortReturnDeadlineFrame)
						g_abortReturnDeadlineFrame = extended;
				}
				else if (g_abortReturnDeadlineFrame > 0 && bootFrame >= g_abortReturnDeadlineFrame)
				{
					g_abortReturnDeadlineFrame = 0;
					forceReplace = true;
				}
			}
			if (forceReplace)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Abort return fallback: forcing scene replace to MeleeLocalSequenceScene");
				ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			}
		}

		// 2. Automated self-test driver (CEMU_SMASH4_GP_TEST=1):
		//    Game 1 -> BaseSnapshot restore -> LaunchMelee -> OnSimStart -> 60f hash ->
		//    Game 2 (Salty Runback) -> BaseSnapshot restore -> identical MatchSetup -> 60f hash == Game 1 hash!
		if (g_selfTest.enabled)
		{
			if (g_selfTest.stage == 0 && g_state.load(std::memory_order_relaxed) == State::LocalCssIdle && Rollback::HasBaseSnapshot())
			{
				g_selfTest.stage = 1;
				cemuLog_log(LogType::Force, "[Smash4OnlineTest] Stage 1: Launching Game 1 via BaseSnapshot restore + LaunchMelee");
				RequestMatchLaunch(BuildSelfTestSetup());
			}
			else if (g_selfTest.stage == 2 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game1HashAt60 = Rollback::GetCurrentMatchRamHash();
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 reached simFrame={} (liveFrame={}) RAM hash=0x{:016x} - triggering Salty Runback (Game 2)",
						simF, liveFrame, g_selfTest.game1HashAt60);
					g_selfTest.stage = 3;
					RequestMatchLaunch(BuildSelfTestSetup());
				}
			}
			else if (g_selfTest.stage == 4 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game2HashAt60 = Rollback::GetCurrentMatchRamHash();
					const bool exactMatch = (g_selfTest.game1HashAt60 == g_selfTest.game2HashAt60);
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] COMPLETE: Game 1 hash=0x{:016x} vs Game 2 hash=0x{:016x} -> {}!",
						g_selfTest.game1HashAt60, g_selfTest.game2HashAt60,
						exactMatch ? "BIT-EXACT MATCH (0 DRIFT ACROSS SALTY RUNBACK)" : "MISMATCH");
					g_selfTest.stage = 5;
					Rollback::DisengageGameplayMatchRollback();
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
					{
						cemuLog_waitForFlush();
						std::_Exit(exactMatch ? 0 : 1);
					}
				}
			}
		}

		// 3. Process pending Match Launch (or Salty Runback) via atomic BaseSnapshot restore!
		bool doLaunch = false;
		bool isSaltyRunbackLaunch = false;
		uint32_t nextGameNum = 1u;
		MatchSetup nextSetup{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingLaunch)
			{
				g_pendingLaunch = false;
				nextSetup = g_queuedSetup;
				doLaunch = true;
			}
			else if (g_pendingSaltyRunback)
			{
				g_pendingSaltyRunback = false;
				g_activeSetup.matchSeed += 0x9E3779B97F4A7C15ULL;
				nextSetup = g_activeSetup;
				nextGameNum = g_activeGameNumber + 1u;
				doLaunch = true;
				isSaltyRunbackLaunch = true;
			}
			if (doLaunch)
			{
				// Disarm live CSS polling BEFORE RestoreBaseSnapshot rewinds guest RAM
				// appState+0xB58+1 back to 120 ("No Name") so no concurrent thread can
				// observe BaseSnapshot RAM while g_onCssLive / restored latches are true.
				g_onCssLive = false;
				g_cssUpdateFrame = 0u;
				g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
				g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			}
		}
		if (doLaunch)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (isSaltyRunbackLaunch && IsForGloryMode() && nextSetup.startNetSession)
			{
				EmitPostMatchTelemetryOnce(/*preMatchTimedOut=*/false);
				(void)ForGloryOnline::CoreBackend::ResetWiiuNetForNextMatch(
					nextGameNum, nextSetup.matchSeed, true);
			}
#endif
			if (RestoreBaseSnapshotPreservingSaveData(coreIndex))
			{
				{
					std::lock_guard lk(g_mtx);
					if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
						g_seqSceneThis = g_baseSnapshotSeqSceneThis;
					if (g_baseSnapshotSceneMgrThis >= 0x01000000u)
						g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
					g_cssSceneThis = g_baseSnapshotCssSceneThis;
					g_cssBuiltForRoom = g_baseSnapshotCssBuiltForRoom;
					g_onCssLive = false;
					g_cssUpdateFrame = 0u;
					g_panelNothingCtrWidgets.fill(0u);
					g_panelNothingCtrCount = 0u;
					g_panelWinWidgets.fill(0u);
					g_panelWinCount = 0u;
					g_panelNametagObj.fill(0u);
					g_panelLumenDoc = 0u;
					g_panelTexts.fill({});
					g_cssLastPanelClosedMask = 0xFFu;
					g_activeSetup = nextSetup;
					g_activeMatchSeedAtomic.store(nextSetup.matchSeed, std::memory_order_release);
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_pendingOnSimStartEngage = false;
					g_unpausedTickCount = 0;
					g_pendingReturnToCss = false;
				}
				g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
				g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
				g_btn08Widget.store(0u, std::memory_order_release);
				g_inNativeRuleFlow.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_pendingResultsNetDetach.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_pendingForceLaunchGuest.store(true, std::memory_order_release);
				TransitionPhase(MatchLifecyclePhase::LaunchingMatch);
				if (g_selfTest.enabled)
				{
					const uint64_t prThr = coreinit::Rollback_HashThreads();
					if (g_selfTest.stage == 1)
						g_selfTest.game1ThrPostRestore = prThr;
					else if (g_selfTest.stage == 3)
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Post-RestoreBaseSnapshot: thr=0x{:016x} (g1=0x{:016x}) {}",
							prThr, g_selfTest.game1ThrPostRestore, prThr == g_selfTest.game1ThrPostRestore ? "EXACT" : "DIFF!");
				}
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot restored - armed guest LaunchMelee transition (stage={}, seed=0x{:016x})",
					nextSetup.stageId, nextSetup.matchSeed);
			}
			return;
		}

		// 4. Process BattleScene::OnSimStart -> Engage Frame-0 Gameplay Rollback!
		bool doEngage = false;
		bool startNet = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingOnSimStartEngage)
			{
				g_pendingOnSimStartEngage = false;
				doEngage = true;
				startNet = g_activeSetup.startNetSession;
			}
		}
		if (doEngage)
		{
			// Non-blocking async pre-match handshake drain:
			// HookOnSimStart already launched StartPreMatchAsync(30000) during the 2-3s BattleScene
			// load. If the peer is still compiling shaders or connecting, wait in responsive 16ms
			// slices with live "Waiting for opponent... (Ns)" HUD state + instant LRAS/close abort
			// instead of blocking synchronously for 30,000ms inside EngageGameplayMatchRollback().
			bool preMatchReady = true;
			if (startNet && !Rollback::IsNetConnected())
			{
				uint64_t waitMs = 0u;
				auto st = Rollback::PollPreMatchAsync(&waitMs);
				if (st == Rollback::PreMatchConnectState::Idle)
				{
					if (Rollback::StartPreMatchAsync(30000))
						st = Rollback::PollPreMatchAsync(&waitMs);
				}
				if (st == Rollback::PreMatchConnectState::Connecting)
				{
					g_preMatchWaitingPeer.store(true, std::memory_order_release);
					int abortHoldTicks = 0;
					while (st == Rollback::PreMatchConnectState::Connecting)
					{
						g_preMatchWaitElapsedMs.store(waitMs, std::memory_order_release);
						if (g_abortingToCss.load(std::memory_order_acquire) || g_pendingLrasAbort.load(std::memory_order_acquire))
						{
							Rollback::CancelPreMatchAsync();
							st = Rollback::PreMatchConnectState::Failed;
							break;
						}
						const uint32_t held = g_lastPrimaryHoldCanonical.load(std::memory_order_relaxed);
						if (IsVpadLrasHeld(held))
						{
							if (++abortHoldTicks >= 15)
							{
								Rollback::CancelPreMatchAsync();
								st = Rollback::PreMatchConnectState::Failed;
								break;
							}
						}
						else
						{
							abortHoldTicks = 0;
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(16));
						st = Rollback::PollPreMatchAsync(&waitMs);
					}
					g_preMatchWaitingPeer.store(false, std::memory_order_release);
					g_preMatchWaitElapsedMs.store(0u, std::memory_order_release);
				}
				if (st == Rollback::PreMatchConnectState::Failed)
				{
					preMatchReady = false;
					if (!g_abortingToCss.load(std::memory_order_acquire) &&
					    !g_pendingLrasAbort.load(std::memory_order_acquire))
					{
						g_matchTelemetryPending.store(true, std::memory_order_release);
						EmitPostMatchTelemetryOnce(/*preMatchTimedOut=*/true);
					}
				}
			}
			if (preMatchReady && Rollback::EngageGameplayMatchRollback(coreIndex, startNet))
			{
				if (startNet)
					g_matchTelemetryPending.store(true, std::memory_order_release);
				TransitionPhase(MatchLifecyclePhase::InMatchActive);
				if (g_selfTest.enabled)
				{
					const uint64_t h0 = Rollback::GetCurrentMatchRamHash();
					const uint64_t th0 = coreinit::Rollback_HashThreads();
					const uint64_t vc0 = Rollback::GetVirtualCycles();
					if (g_selfTest.stage == 1)
					{
						g_selfTest.stage = 2;
						g_selfTest.game1HashAt0 = h0;
						g_selfTest.game1ThrAt0 = th0;
						g_selfTest.game1VcycAt0 = vc0;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 OnSimStart: ram=0x{:016x} thr=0x{:016x} vcyc={}",
							h0, th0, vc0);
					}
					else if (g_selfTest.stage == 3)
					{
						g_selfTest.stage = 4;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 OnSimStart: ram=0x{:016x} (g1=0x{:016x}) thr=0x{:016x} (g1=0x{:016x}) vcyc={} (g1={}) {}",
							h0, g_selfTest.game1HashAt0, th0, g_selfTest.game1ThrAt0, vc0, g_selfTest.game1VcycAt0,
							(h0 == g_selfTest.game1HashAt0 && th0 == g_selfTest.game1ThrAt0 && vc0 == g_selfTest.game1VcycAt0) ? "EXACT" : "DIFF!");
					}
				}
				cemuLog_log(LogType::Force, "[Smash4Online] Frame-0 Gameplay Rollback ENGAGED (net={}, liveFrame={})",
					startNet ? 1 : 0, ReadBE32(kVaLiveMatchFrame));
				if (startNet && ActiveSettings::GetTimerShiftFactor() != 3)
					ActiveSettings::SetTimerShiftFactor(3);
				StartMatchDriveKeepAwake();
				if (startNet && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					std::string mid;
					uint32_t gnum = 1;
					MatchSetup curSetup{};
					{
						std::lock_guard lk(g_mtx);
						mid = g_activeMatchId.empty() ? "smash4-match" : g_activeMatchId;
						gnum = ++g_activeGameNumber;
						curSetup = g_activeSetup;
					}
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					picojson::object info;
					info["matchId"] = picojson::value(mid);
					info["game"] = picojson::value(static_cast<double>(gnum));
					info["stageId"] = picojson::value(static_cast<double>(curSetup.stageId));
					info["stockCount"] = picojson::value(static_cast<double>(curSetup.stockCount));
					info["timeMinutes"] = picojson::value(static_cast<double>(curSetup.timeMinutes));
					BrawlOnlineCore::ReplaySessionMeta rmeta{};
					rmeta.matchId = mid;
					rmeta.gameNumber = gnum;
					rmeta.infoJson = picojson::value(info).serialize();
					rmeta.setupJson = SerializeMatchSetupJson(curSetup, gcMaskNow);
					rmeta.listed = true;
					if (!BrawlOnlineCore::ReplayBeginGame(rmeta))
						BrawlOnlineCore::SpectateBeginGame(mid, gnum, true);
				}
			}
			else
			{
				// Phase (c) match-load disconnect recovery: NEVER leave State::LaunchingMatch armed
				// (otherwise HookMeleePauseUnpaused would re-arm g_pendingOnSimStartEngage every frame!).
				bool rankedNow = false;
				{
					std::lock_guard lk(g_mtx);
					rankedNow = g_activeSetup.rankedMode;
					g_unpausedTickCount = 0;
					g_pendingOnSimStartEngage = false;
					g_activeSetup.saltyRunback = false;
					g_pendingSaltyRunback = false;
					ClearMatchSessionHandoverStateLocked();
					g_pendingClearHandoverOnReturn = true;
					g_pendingReturnToCss = true;
					g_abortReturnDeadlineFrame = bootFrame + kAbortReturnFallbackDeadlineFrames;
					SetTransientCssErrorLocked("Opponent disconnected during match load", 5);
				}
				CloseS4cpSocket();
				CloseS4ssSocket();
				g_inOnlineStageStrike.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_sssAnyonePicksActive.store(false, std::memory_order_release);
				g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					if (rankedNow)
						BrawlOnlineCore::RankedOnPeerGone(false);
					BrawlOnlineCore::StageSetupEnd();
					BrawlOnlineCore::NotifyMatchSessionEnded();
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
				g_abortingToCss.store(true, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
				const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
				if (bc >= 0x10000000u)
					ApplyMeleeAbortFlags(bc);
				TransitionPhase(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssClear);
				cemuLog_log(LogType::Force, "[Smash4Online] Frame-0 Gameplay Rollback engage failed (peer disconnected during match load) - aborting back to CSS");
			}
			return;
		}

		// 5. Process clean Return-to-CSS disengage!
		bool doReturn = false;
		bool bo3NextGame = false;
		bool stayPairedNext = false;
		bool clearHandover = false;
		bool wasDesyncAbort = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingReturnToCss)
			{
				g_pendingReturnToCss = false;
				doReturn = true;
				wasDesyncAbort = g_desyncDetectedInGame;
				const bool abortingNow = g_abortingToCss.load(std::memory_order_relaxed);
				const bool stayOnAbort = abortingNow && ShouldStayPairedAfterMatch(
					g_activeSetup.rankedMode, g_inRoomSessionMode,
					g_activeHandover.mode, g_hasActiveHandover,
					g_peerDisconnectedLatched, g_desyncDetectedInGame);
				ResolveReturnToCssPreservation(
					g_pendingBo3NextGame,
					g_pendingReenterStageSelectAfterCss,
					abortingNow,
					g_desyncDetectedInGame,
					g_pairedRematchState == PairedRematchState::StayAfterGameEnd,
					g_pairedRematchState == PairedRematchState::PendingCssEntry,
					stayOnAbort,
					bo3NextGame,
					stayPairedNext);
				clearHandover = !bo3NextGame && !stayPairedNext;
				g_pendingBo3NextGame = false;
				g_pairedRematchState = PairedRematchState::Idle;
				g_pendingClearHandoverOnReturn = false;
			}
		}
		if (doReturn)
		{
			const auto netMetricsRet = Rollback::GetNetHudMetrics();
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				Rollback::FlushReplayRecording();
				const uint32_t lastF = static_cast<uint32_t>(Rollback::GetSimFrame());
				picojson::object endObj;
				endObj["aborted"] = picojson::value(g_abortingToCss.load(std::memory_order_relaxed));
				endObj["lastFrame"] = picojson::value(static_cast<double>(lastF));
				BrawlOnlineCore::ReplayEndGame(picojson::value(endObj).serialize(), lastF);
				BrawlOnlineCore::SpectateEndGame();
			}
			// Always disengage rollback BEFORE NotifyMatchSessionEnded() so LogSummary() captures
			// live RTT & route cleanly before transport shutdown.
			if (!g_abortingToCss.load(std::memory_order_relaxed))
				(void)Rollback::FlushMatchEndInputTail(kMatchEndTailFlushFrames);
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			StopMatchDriveKeepAwake();
			{
				std::lock_guard lk(g_mtx);
				g_roomLocalReady = false;
				if (g_peerDisconnectedLatched && !g_inRoomSessionMode &&
				    !IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame))
				{
					const std::string oppName = !g_directOpponentName.empty() ? g_directOpponentName
						: (!g_rankedOpponentName.empty() ? g_rankedOpponentName
						: (!g_pairedOpponentName.empty() ? g_pairedOpponentName
						: (!netMetricsRet.remoteName.empty() ? netMetricsRet.remoteName : "Opponent")));
					SetTransientCssErrorLocked(oppName + " quit", 5);
				}
				if (bo3NextGame)
				{
					g_pendingReenterStageSelectAfterCss = true;
					g_pairedRematchState = PairedRematchState::Idle;
				}
				else if (stayPairedNext)
				{
					g_pairedRematchState = PairedRematchState::PendingCssEntry;
					g_pendingReenterStageSelectAfterCss = false;
				}
				else if (clearHandover)
				{
					const bool showDesyncNotice = wasDesyncAbort && !g_peerDisconnectedLatched;
					ClearMatchSessionHandoverStateLocked();
					if (showDesyncNotice)
						SetTransientCssErrorLocked("Match ended due to desync", 5);
				}
			}
			if (!bo3NextGame && !stayPairedNext && clearHandover)
			{
				CloseS4cpSocket();
				CloseS4ssSocket();
				g_inOnlineStageStrike.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_sssAnyonePicksActive.store(false, std::memory_order_release);
				g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
			}
			if (!bo3NextGame && !stayPairedNext && clearHandover && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (!bo3NextGame && !stayPairedNext && clearHandover && IsForGloryMode())
				ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
			const ExitDisposition retDisp = bo3NextGame
				? ExitDisposition::ReturnToCssBo3Next
				: (stayPairedNext ? ExitDisposition::ReturnToCssStayPaired : ExitDisposition::ReturnToCssClear);
			TransitionPhase(MatchLifecyclePhase::ReturningToCss, retDisp);
			BumpFilterSnapEpoch();
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay Rollback DISENGAGED - returning to CSS (bo3Next={}, stayPaired={}, clearHo={})",
				bo3NextGame ? 1 : 0, stayPairedNext ? 1 : 0, clearHandover ? 1 : 0);
		}
	}

	void PrepareShutdownBeforeTitleStop()
	{
		StopMatchDriveKeepAwake();
		FlushPendingSavedPick();
		RestoreOfflineRulesIfSaved();
		{
			std::lock_guard lk(g_mtx);
			g_pendingLaunch = false;
			g_pendingSaltyRunback = false;
			g_pendingOnSimStartEngage = false;
		}
	}

	void Shutdown()
	{
		Smash4AudioRollback::Shutdown();
		StopMatchDriveKeepAwake();
		FlushPendingSavedPick();
		CloseS4ssSocket();
		CloseS4pgSocket();
		CloseS4cpSocket();
		RestoreOfflineRulesIfSaved();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		g_inNativeRuleFlow.store(false, std::memory_order_release);
		g_pendingEnterPractice.store(false, std::memory_order_release);
		g_awaitingPracticeLaunch.store(false, std::memory_order_release);
		g_inPracticeQueue.store(false, std::memory_order_release);
		g_practiceFighterActivated.store(false, std::memory_order_release);
		g_pendingExitPracticeToCss.store(false, std::memory_order_release);
		g_pendingOpenNativeRules.store(false, std::memory_order_release);
		g_pendingResultsNetDetach.store(false, std::memory_order_release);
		g_nativePopupOpen.store(false, std::memory_order_release);
		g_pendingCloseNativePopup.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		{
			std::lock_guard lk(g_msbtMtx);
			g_msbtOverrides.clear();
			g_msbtNextSlot = 0u;
		}
		{
			std::lock_guard lk(g_mtx);
			g_deferredQueue.Clear();
			g_cssExitingToMenu = false;
			g_wasOnCss = false;
			g_inPlaceLauncherHandoff.Reset();
			g_cssEntryLifecycle.Reset();
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_sssPageSyncCrdt.Clear();
			ResetMatchEndGateLocked();
		}
		g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
		g_quickChatOpen.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		for (auto& s : g_srcInput)
		{
			s.holdZ.Reset(false);
			s.dirLastTickUs = -1;
		}
		{
			std::lock_guard lk(g_mtx);
			g_modalCrossSourceDeduper.Reset();
		}
		{
			std::lock_guard clk(g_chatViewCache.mtx);
			g_chatViewCache.valid = false;
			g_chatViewCache.serial = UINT64_MAX;
			g_chatViewCache.contextSig = 0u;
			g_chatViewCache.refreshedFrame = UINT64_MAX;
			g_chatViewCache.refreshedMs = 0u;
			g_chatViewCache.snap = {};
		}
		g_chatCacheDirty.store(false, std::memory_order_release);
		g_chatHasLinesOrActive.store(false, std::memory_order_release);
		g_quickChatOpenCached.store(false, std::memory_order_release);
		g_launcherSeqInitialized = false;
		g_lastLauncherJoinSeq = 0u;
		g_lastLauncherCreateSeq = 0u;
		g_lastLauncherDirectSeq = 0u;
		ClearBootJoinCurtain();
		if (g_coreInited.exchange(false, std::memory_order_acq_rel))
		{
			BrawlOnlineCore::Shutdown();
		}
		ForGloryOnline::OnlineChatUi::Reset();
		Smash4Theme::ClearAtlasRefs();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			Rollback::SetTransportAdapter(nullptr);
			ForGloryOnline::CoreBackend::SetGuestMemReader(nullptr);
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::Extensions::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
		}
#endif
		ReleaseScratchArena();
		g_meleeIntroAbortGate.Reset();
		g_inMeleeScene.store(false, std::memory_order_release);
		g_activeMatchPauseEnabled.store(false, std::memory_order_release);
		g_localSourceExplicitlyChosen.store(false, std::memory_order_release);
		g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::Vpad), std::memory_order_release);
		g_activeLocalGcPort.store(0u, std::memory_order_release);
		g_enabled.store(false, std::memory_order_release);
		g_eligible.store(false, std::memory_order_release);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().Reset();
		ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Shutdown();
		TransitionPhase(MatchLifecyclePhase::Disabled, ExitDisposition::None);
	}

} // namespace Smash4Online
