#pragma once

// Clean, modular 4Glory backend bridge behind BrawlOnlineCoreAdapter.
// When --4glory is active, BrawlOnlineCoreAdapter delegates to
// ForGloryOnline::CoreBackend instead of brawl_online_core_standalone:
//   - user.json identity & endpoint loading (default mm.4glory.gg:43113, https://4glory.gg)
//   - libs/smash4_online::MatchmakingClient over non-blocking UDP SM4M
//   - Rollback::WiiuNetAdapter (SM4R stateless-HMAC relay + NAT punch + auto/fixed ping delay + 8B crossplay wire)
//   - Launcher join-room.json / room-request.json -> game-status.json atomic IPC
//   - Persistent direct-codes.json RecentCodes
//   - Canonical .sm4rep v2 replay recording & playback
//   - Stage striking / counterpicking, QuickChat, Chat notices, and Wave 1 queue policy

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "smash4_online/input_display.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "smash4_online/clip_hotkey_watcher.h"
#include "smash4_online/ruleset_json.h"
#include "smash4_online/spectate_stream.h"
#include "smash4_online/wave1_policy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace Rollback
{
	class ITransportAdapter;
	struct WiiuNetSlowPeerTelemetry;
}

namespace smash4_online
{
	struct ReceivedSetupAction;
}

namespace ForGloryOnline::CoreBackend
{
	// True when --4glory (non-legacy) is enabled or explicitly activated for tests.
	bool IsActive() noexcept;
	void SetActive(bool active) noexcept;

	// Manifest SHA-256 forwarding for Wave 1 policy & SM4M matchmaking.
	void SetActiveManifestSha256(const std::array<uint8_t, 32>& sha256) noexcept;
	std::array<uint8_t, 32> GetActiveManifestSha256() noexcept;
	// Safe sanitized active mod profile/name for diagnostics ("vanilla", "4xm", custom slug; zero local paths).
	std::string GetActiveModName() noexcept;

	// Delay policy configuration (auto/fixed 0..6f) & offline input delay ("Match Online Delay", 0..6f).
	void ConfigureDelayPolicy(const DelayPolicyConfig& policy) noexcept;
	DelayPolicyConfig GetDelayPolicy() noexcept;
	void ConfigureOfflineDelayPolicy(const OfflineDelayPolicyConfig& policy) noexcept;
	OfflineDelayPolicyConfig GetOfflineDelayPolicy() noexcept;
	void SetOfflineInputDelayFrames(int frames) noexcept;
	void NotifyLastOnlineInputDelay(int frames) noexcept;
	int GetEffectiveOfflineDelayFrames() noexcept;
	using OfflineDelayChangedFn = void (*)(const OfflineDelayPolicyConfig& offlinePolicy,
	                                       const DelayPolicyConfig& onlinePolicy,
	                                       std::optional<int> lastOnlineDelay) noexcept;
	void SetOfflineDelayChangedCallback(OfflineDelayChangedFn cb) noexcept;
	using MuteMusicChangedFn = void (*)(bool muted) noexcept;
	void SetMuteMusicChangedCallback(MuteMusicChangedFn cb) noexcept;
	using ChatAutoCloseChangedFn = void (*)(bool autoClose) noexcept;
	void SetChatAutoCloseChangedCallback(ChatAutoCloseChangedFn cb) noexcept;
	bool ParseChatAutoCloseIpcJson(std::string_view raw, std::string& outId, bool& outAutoClose) noexcept;
	using ClipSavedToastFn = void (*)() noexcept;
	void SetClipSavedToastCallback(ClipSavedToastFn cb) noexcept;
	smash4_online::ClipHotkeyConfig GetClipHotkeyConfig() noexcept;
	void SetClipHotkeyConfigForTest(const smash4_online::ClipHotkeyConfig& cfg) noexcept;
	using InputDisplayChangedFn = void (*)(const smash4_online::input_display::InputDisplayConfig& cfg) noexcept;
	void SetInputDisplayChangedCallback(InputDisplayChangedFn cb) noexcept;

	// Returns the active Rollback::ITransportAdapter backed by Rollback::WiiuNetAdapter
	// (nullptr when compiled in standalone test mode without RollbackNet).
	Rollback::ITransportAdapter* GetTransportAdapter() noexcept;

	// Configures WiiuNetAdapter for an active MatchHandover (using stored SM4M relay/token/seed
	// metadata when available, plus peer endpoints & auto/fixed ping delay).
	bool ConfigureWiiuNetHandover(const BrawlOnlineCore::MatchHandover& handover,
	                              uint8_t gcSlotMask,
	                              std::string* errOut = nullptr,
	                              const std::array<uint8_t, 8>* slotPadTypes = nullptr);
	void SetLocalHandshakeAppBlob(const uint8_t* data, size_t len) noexcept;
	bool GetPeerHandshakeAppBlob(int slot, std::vector<uint8_t>& out) noexcept;
	using GuestMemReadFn = bool (*)(uint32_t va, size_t len, uint8_t* dst) noexcept;
	void SetGuestMemReader(GuestMemReadFn reader) noexcept;
	bool ConnectHandoverPreMatch(uint64_t timeoutMs);
	bool SendSetupAction(uint8_t actionKind, uint8_t targetSlot,
	                     const uint8_t* payload, size_t payloadLen, uint32_t matchIndex);
	size_t DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out);
	bool ResetWiiuNetForNextMatch(uint32_t nextMatchIndex,
	                              uint64_t nextMatchSeed,
	                              bool isSaltyRunback,
	                              const std::array<uint8_t, 8>* nextSlotPadTypes = nullptr,
	                              std::optional<uint8_t> nextGcSlotMask = std::nullopt);
	void DisconnectWiiuNetHandover() noexcept;
	void NoteMeasuredPeerRttMs(const std::string& peerKey, float rttMs) noexcept;
	void ShutdownPreservedTransportSilently() noexcept;

	// Diagnostics & explicit IPC helpers (also driven automatically by GetRoomSnapshot/GetSearchStatus).
	void PollLauncherIpcNow();
	void WriteGameStatusNow();
	void SetCurrentSceneName(const std::string& sceneName);
	uint64_t GetMmPacketsSent() noexcept;
	uint64_t GetMmPacketsReceived() noexcept;
	std::string GetLastIpcStatus();
	void GetActiveMmEndpoint(std::string& hostOut, uint16_t& portOut);
	// Local AOC DLC stage entitlement mask (bit k = stage 48+k unowned; 0 = full DLC) and
	// native Smash 4 PopupManager notice handoff for refused IPC requests (e.g. non-DLC Ranked).
	void SetLocalUnownedDlcStageMask(uint8_t unownedMask) noexcept;
	uint8_t GetLocalUnownedDlcStageMask() noexcept;
	bool ConsumePendingIpcPopupNotice(std::string& outNotice);

	// ---- Full BrawlOnlineCore backend surface ----
	void Init(const std::string& onlineDir, const std::string& mmHost, uint16_t mmPort,
	          const std::string& accountsUrl, BrawlOnlineCore::HostCallbacks callbacks = {});
	void Shutdown();
	bool IsOfflineOnlyLaunch() noexcept;
	bool IsTrainingModpackLaunch() noexcept;

	BrawlOnlineCore::AccountInfo GetAccountInfo();

	enum class SearchAckAction : uint8_t
	{
		None = 0,
		Resend = 1,
		RebindAndResend = 2,
		AbortTimeout = 3,
	};

	// Deterministic ack-watchdog FSM for SM4M QueueJoin / Direct search:
	// - Retransmits unacked QueueJoin every resendIntervalMs (default 1000 ms) while queue_ticket == 0.
	// - On the 3rd unacked retry (default 3000 ms), closes & rebinds a fresh ephemeral UDP socket and resends.
	// - If still 0 QueueAck after abortAfterMs (default 10000 ms), aborts cleanly so CSS unlocks with a clear toast.
	struct SearchAckWatchdog
	{
		static constexpr uint64_t kDefaultResendIntervalMs = 1000u;
		static constexpr uint32_t kDefaultRebindOnRetry = 3u;
		static constexpr uint64_t kDefaultAbortAfterMs = 10000u;

		bool active = false;
		bool ackReceived = false;
		bool rebindAttempted = false;
		bool timedOut = false;
		uint32_t retryCount = 0u;
		uint64_t startedAtMs = 0u;
		uint64_t lastSendAtMs = 0u;
		uint64_t resendIntervalMs = kDefaultResendIntervalMs;
		uint32_t rebindOnRetry = kDefaultRebindOnRetry;
		uint64_t abortAfterMs = kDefaultAbortAfterMs;

		void Start(uint64_t nowMs,
		           uint64_t resendMs = kDefaultResendIntervalMs,
		           uint64_t abortMs = kDefaultAbortAfterMs,
		           uint32_t rebindRetry = kDefaultRebindOnRetry) noexcept
		{
			active = true;
			ackReceived = false;
			rebindAttempted = false;
			timedOut = false;
			retryCount = 0u;
			startedAtMs = nowMs;
			lastSendAtMs = nowMs;
			resendIntervalMs = (resendMs > 0u) ? resendMs : kDefaultResendIntervalMs;
			rebindOnRetry = (rebindRetry > 0u) ? rebindRetry : kDefaultRebindOnRetry;
			const uint64_t effAbort = (abortMs > 0u) ? abortMs : kDefaultAbortAfterMs;
			abortAfterMs = (effAbort > resendIntervalMs) ? effAbort : (resendIntervalMs * 4u);
		}

		void OnAckReceived() noexcept
		{
			ackReceived = true;
		}

		void Reset() noexcept
		{
			active = false;
			ackReceived = false;
			rebindAttempted = false;
			timedOut = false;
			retryCount = 0u;
			startedAtMs = 0u;
			lastSendAtMs = 0u;
		}

		SearchAckAction Tick(uint64_t nowMs) noexcept
		{
			if (!active || ackReceived || timedOut)
				return SearchAckAction::None;
			const uint64_t elapsed = (nowMs >= startedAtMs) ? (nowMs - startedAtMs) : 0u;
			if (elapsed >= abortAfterMs)
			{
				timedOut = true;
				active = false;
				return SearchAckAction::AbortTimeout;
			}
			const uint64_t sinceLast = (nowMs >= lastSendAtMs) ? (nowMs - lastSendAtMs) : 0u;
			if (sinceLast >= resendIntervalMs)
			{
				lastSendAtMs = nowMs;
				++retryCount;
				if (!rebindAttempted && retryCount >= rebindOnRetry)
				{
					rebindAttempted = true;
					return SearchAckAction::RebindAndResend;
				}
				return SearchAckAction::Resend;
			}
			return SearchAckAction::None;
		}
	};

	void SetSearchAckWatchdogTimeoutsForTest(uint64_t resendIntervalMs, uint64_t abortAfterMs) noexcept;
	uint32_t GetSearchAckRebindCountForTest() noexcept;
	uint32_t GetSearchAckRetryCountForTest() noexcept;

	void SetDirectSearchOptions(uint8_t maxPlayers, bool teams, uint8_t teamId = 0xFFu);
	bool StartSearch(BrawlOnlineCore::SearchMode mode, const std::string& connectCode = {});
	void CancelSearch();
	BrawlOnlineCore::SearchStatus GetSearchStatus();
	bool TakeCompletedMatch(BrawlOnlineCore::MatchHandover& out);

	// ---- Multi-Mod Queueing (search-games.json + PlayIn 0x23) ----
	BrawlOnlineCore::MultiModSearchSummary GetMultiModSearchSummary(BrawlOnlineCore::SearchMode mode);
	bool SetMultiModSearchOnlyThis(bool onlyThis);
	void ClearPairedRequeueState();
	void ReloadSearchGamesNow();

	std::optional<std::string> NormalizeRoomCode(const std::string& raw);
	std::optional<std::string> NormalizeConnectCode(const std::string& raw);

	bool RoomCreate(bool isPublic = true, bool teams = false);
	bool RoomCreateTwosParty();
	bool RoomJoin(const std::string& roomCode, std::string* errorOut = nullptr);
	bool RoomLeave();
	bool RoomSetSlot(int slot0to3, bool open);
	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode);
	bool RoomSetTeams(bool teams);
	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis);
	bool RoomSetPublic(bool isPublic);
	bool RoomSetTeamColor(uint8_t team0to2);
	bool RoomSetSitOut(int slot0to7, bool sitOut);
	bool RoomSetWatching(bool watching);
	bool RoomSetRotation(uint8_t rotationPolicy, uint8_t activeSeatCap = 0u, uint8_t maxWinStreak = 0u);
	void RoomReportMatchOutcome(uint8_t outcomeKind,
	                            uint8_t winnerMask,
	                            uint8_t forfeiterMask,
	                            uint8_t winnerTeam,
	                            const std::array<uint8_t, 4>& placements);
	bool RoomKick(int slot0to7);
	void RoomSetLocalLock(bool ready, uint32_t game, uint8_t fighterId, uint8_t costumeId, uint8_t stocks = 2);
	void RoomSetScreen(uint8_t screen);
	void RoomSetScene(const std::string& scene);
	bool RoomSetRules(const BrawlOnlineCore::RoomRulesSnapshot& rules);
	bool RoomSetBestOf(uint8_t bestOf);
	bool RoomSetFormat(const std::string& stageChoice, const std::vector<uint8_t>& strikes,
	                   uint8_t bans, bool dsr, bool alternateStages);
	bool RoomSetStages(const std::vector<uint16_t>& starters, const std::vector<uint16_t>& counterpicks,
	                   const std::string& stageChoice = {});
	bool RoomSetStageExtras(const std::vector<uint16_t>& omegaStages,
	                        const std::vector<std::vector<uint8_t>>& linkedStages,
	                        bool hasExplicitStageExtras = true);
	bool RoomSetRuleset(const std::string& code);
	bool RoomSetAction(bool resume);
	void RoomRequestRulesetList();
	std::vector<BrawlOnlineCore::RoomRulesetEntry> RoomGetRulesetList();
	void RoomReportSetGame(uint32_t setGame, uint8_t winnerSide, uint16_t stageId);
	void RoomSetPausedStateForTest(bool active, bool paused, bool canResume, uint8_t bestOf, uint32_t game);
	bool IsMmSocketOpenForTest();
	void GameAliveBeat();
	void NotifyMatchSessionEnded();
	void RoomNotifyReturnedToLobby();
	BrawlOnlineCore::RoomSnapshot GetRoomSnapshot();

	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters = {},
	                     const std::vector<uint16_t>& counterpicks = {});
	void StageSetupBeginCustom(int localPort, uint8_t bestOf,
	                           const std::vector<uint16_t>& starters,
	                           const std::vector<uint16_t>& counterpicks,
	                           const std::vector<uint8_t>& strikes,
	                           uint8_t bans, bool dsr, bool anyonePicks, bool alternateStages,
	                           bool freePickAllStages = false,
	                           bool isDoubles = false);
	void StageSetupConfigureTeams2v2(const Teams2v2StageStrikePlan& plan);
	Teams2v2StageStrikePlan StageSetupGetTeams2v2Plan();
	bool StageSetupApplySyncPacket(const Teams2v2StageSyncPacket& pkt);
	void StageSetupEnd();
	bool StageSetupIsActive();
	bool StageSetupSetDone();
	bool StageSetupAct(uint8_t stageId);
	bool StageSetupSyncRemoteAction(int actorSlot, uint8_t stageId);
	bool StageSetupForceDecided(uint8_t actorSlot, uint8_t stageId);
	std::vector<uint8_t> StageSetupGetStruckStages();
	std::vector<BrawlOnlineCore::StageSetupAction> StageSetupGetActions();
	void StageSetupOnGameResult(uint8_t winnerPort, uint16_t stageId);
	void StageSetupOnGameNotCounted();
	void StageSetupOnGameDesyncRestart(uint16_t stageId, uint8_t stageForm = 0u);
	void StageSetupSetBayoClause(int pickerSide);
	void StageSetupRefreshStepTimer();
	BrawlOnlineCore::StageSetupView StageSetupCurrent();

	inline constexpr uint64_t kRankedGame1LiveSimFrames = 600u;

	void RankedOnSessionStart(const BrawlOnlineCore::MatchHandover& handover);
	void RankedOnStageSelect();
	void RankedOnLiveSimFrame(uint64_t simFrame);
	void RankedOnGameResult(const BrawlOnlineCore::ReportedGameResult& res);
	inline constexpr uint32_t kMaxCasualReportGameIndex = 256u;
	std::string BuildPublicCasualReportGameJson(
		const BrawlOnlineCore::MatchHandover& handover,
		const BrawlOnlineCore::ReportedGameResult& res,
		std::string_view canonicalMatchId,
		std::string_view localUid,
		std::string_view playKey);
	void PublicCasualOnGameResult(const BrawlOnlineCore::MatchHandover& handover,
	                              const BrawlOnlineCore::ReportedGameResult& res);
	using PublicCasualReportTestSinkFn = std::function<void(
		const std::string& url,
		const std::string& bodyJson,
		const std::vector<std::pair<std::string, std::string>>& headers)>;
	void SetPublicCasualReportSinkForTest(PublicCasualReportTestSinkFn sink);
	void RankedOnPeerGone(bool early);
	void RankedOnMatchAbort(bool isDesyncAbort, bool isPeerDiscAbort, bool isLocalLrasAbort,
	                        bool replayStage, uint32_t gameNumber, uint16_t stageId,
	                        uint32_t simFrames, uint32_t desyncRecoveryCount, uint8_t localSlot);
	void RankedOnPingDeclined();
	void RankedOnSearch();
	void RankedOnCleanup();
	bool RankedIsSetOver();
	bool RankedHasUnfinishedSet();
	std::string RankedTakeEndNotice();
	BrawlOnlineCore::RankedRankInfo GetRankedRankInfo();

	bool ChatSend(const std::string& text);
	void ChatSetLocalTyping(bool active);
	bool ChatInjectPeerMessage(const std::string& sender, const std::string& code, const std::string& text, int color);
	BrawlOnlineCore::ChatViewSnapshot ChatGetView(uint64_t knownSerial, bool& changedOut);
	void ChatAddNotice(const std::string& text);
	void ChatLeaveMatchGroup();
	bool ChatBeginPostSetGrace(const std::string& matchId, uint32_t graceSec = 60u);
	bool ChatIsMatchGroupActive(const std::string& matchId);
	bool ChatReport(const std::string& uid, const std::string& reason = {});
	void ChatSetHidden(const std::string& uid, bool hidden);
	bool ChatIsHidden(const std::string& uid);
	std::string ChatIdentityPublicKeyHex();

	// Disable-chat peer signaling & grey system-message feedback ("<OpponentName> has chat disabled").
	inline constexpr uint8_t kSetupActionChatDisabled = 0x52u;
	void SetLocalChatDisabled(bool disabled) noexcept;
	bool IsLocalChatDisabled() noexcept;
	void OnPeerChatDisabledSignal(int slot, const std::string& peerName, bool disabled);
	void ResetPeerChatDisabledState() noexcept;
	bool IsPeerChatDisabled(int slot) noexcept;
	std::string FormatPeerChatDisabledNotice(std::string_view opponentName, bool rankedBlindActive = false);

	void QuickChatSetOnCss(bool onCss);
	void QuickChatSetDefaultPhrasesIfEmpty();
	void QuickChatFilterPad(int chan, uint16_t* gcButtons);
	BrawlOnlineCore::QuickChatView QuickChatTick(std::string& sentTextOut);
	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut);

	void RecentCodesAdd(const std::string& uid, const std::string& code);
	std::vector<std::string> RecentCodesList(const std::string& uid);
	BrawlOnlineCore::RecentCodeSuggestion RecentCodesSuggest(const std::string& uid, const std::string& prefix,
	                                                         uint32_t index, uint8_t scroll);

	void SpectateBeginGame(const std::string& matchId, uint32_t game, bool listed = true);
	void SpectateEndGame();
	void SpectateAbortWatch();
	BrawlOnlineCore::SpectateStatus GetSpectateStatus();

	// Bounded live spectate uploader controls (zero impact when disabled/idle).
	using SpectateChunkSinkFn = std::function<bool(smash4_online::SpectateChunkKind kind,
	                                               uint32_t chunkSeq,
	                                               const std::vector<uint8_t>& chunkBytes)>;
	void SetSpectateChunkSink(SpectateChunkSinkFn sink);
	void SetSpectateUploadEnabled(bool enabled);
	void SpectatePumpOnce(uint64_t nowUs = 0ull);
	smash4_online::SpectateUploaderStats GetSpectateUploaderStats();

	void SetReplayDirOverride(const std::filesystem::path& dir);
	void SetReplayRecordingEnabledOverride(std::optional<bool> enabled);
	bool ReplayBeginGame(const BrawlOnlineCore::ReplaySessionMeta& meta);
	void ReplayRecordFrame(const BrawlOnlineCore::ReplayFrameRecord& rec);
	void ReplayRecordFighterTelemetry(const smash4_online::ReplayFighterTelemetryFrame& physTelemetry);
	void ReplayRecordAfterEndLocalButtons(uint32_t finalMatchFrame,
	                                      uint16_t canonicalButtons,
	                                      bool keyboardEdge = false);
	void ReplayEndGame(const std::string& endgJson, uint32_t lastFrame);
	bool ReplayLoadForPlayback(const std::string& path, BrawlOnlineCore::LoadedReplay& out, std::string& errOut);
	bool ReplayLoadParsed(const std::string& path, smash4_online::ParsedSm4Rep& out, std::string& errOut);
	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks);

	// ---- Zero-in-match-cost 1-shot post-match telemetry (POST /v1/matches/telemetry) ----
	using ForGloryOnline::kDefaultClientVersion;
	inline constexpr size_t kMatchTelemetryMaxJsonBytes = 8192u;
	inline constexpr size_t kMatchTelemetryMaxFighters = 8u;
	inline constexpr uint16_t kMatchTelemetryMaxFighterId = 254u;

	struct MatchTelemetryPayload
	{
		std::string matchId;
		std::string mode;
		std::string modHash;
		std::string region;
		std::string clientVersion;

		std::string route;
		bool switchedToDirect = false;
		int32_t rttMs = 0;
		std::optional<int32_t> relayLegMs;
		int32_t jitterMs = 0;
		int32_t delayFrames = 0;

		uint64_t framesPlayed = 0u;
		uint64_t rollbacks = 0u;
		uint64_t avgDepthX100 = 0u;
		uint64_t maxDepth = 0u;
		uint64_t stalls = 0u;
		std::string endReason;

		std::optional<uint64_t> audioPlays;
		std::optional<uint64_t> audioBgmDefers;
		std::optional<uint64_t> audioRingUnderruns;
		std::optional<uint64_t> audioLeakedPins;

		std::optional<uint64_t> shaderRuntimeCompiled;
		std::optional<uint64_t> shaderSyncStalls;
		std::optional<uint64_t> shaderSyncStallsInMatch;
		std::optional<uint64_t> shaderAsyncSkips;
		std::optional<uint64_t> shaderMaxCompileUs;

		// Optional desync diagnostics (Locked Contract A; omitted/null when unavailable)
		std::optional<uint32_t> desyncFrame;
		std::optional<uint16_t> stageId;
		std::optional<uint8_t> stageForm;
		std::optional<uint32_t> digestMismatchMask;
		std::vector<uint16_t> fighterIds;

		// Optional CPU-vs-Wall-vs-Shader-In-Match performance and anonymized hardware context
		std::optional<uint32_t> simP50Us;
		std::optional<uint32_t> simP95Us;
		std::optional<uint32_t> simP99Us;
		std::optional<uint32_t> resimMaxUs;
		std::optional<double> frameP50Ms;
		std::optional<double> frameP95Ms;
		std::optional<double> frameP99Ms;
		std::optional<double> frameMaxMs;
		std::optional<uint32_t> hitches20ms;
		std::optional<uint32_t> hitches33ms;
		std::optional<uint64_t> liveSimFrames;
		std::optional<uint64_t> liveSwapsPresented;
		std::optional<uint64_t> liveSwapsAborted;
		std::optional<uint64_t> presentHoldNegElapsed;
		std::optional<double> presentP50Ms;
		std::optional<double> presentP95Ms;
		std::optional<double> presentP99Ms;
		std::optional<std::string> cpuModel;
		std::optional<uint32_t> cpuCores;
		std::optional<std::string> gpuName;
		std::optional<std::string> gpuDriver;
		std::optional<std::string> shaderPipelineMode;
		std::optional<std::string> shaderProbeResult;
		std::optional<uint64_t> shaderProbeTimeUs;
		std::optional<std::string> shaderProbeFallbackReason;
		std::optional<uint32_t> shaderProbeSchemaVer;
		std::optional<uint32_t> ramGb;
		std::optional<std::string> perfMode;
		std::optional<bool> core2Enabled;
	};

	std::string GetConfiguredRegion();
	std::string FormatMatchTelemetryModHash(const std::array<uint8_t, 32>& sha256);
	std::string SanitizeMatchTelemetryRegion(std::string_view raw);
	std::string NormalizeMatchTelemetryMode(std::string_view raw);
	std::string NormalizeMatchTelemetryRoute(std::string_view raw);
	std::string NormalizeMatchTelemetryEndReason(std::string_view raw);
	std::string ResolveMatchTelemetryClientVersion(const char* envOverride = nullptr);
	std::string BuildHttpUserAgent(const char* envOverride = nullptr);
	std::wstring BuildHttpUserAgentWide(const char* envOverride = nullptr);
	std::string BuildMatchTelemetryMatchId(std::string_view baseMatchId, uint32_t gameNumber, uint64_t matchSeed);
	std::string SanitizeMatchTelemetryHardwareLabel(std::string_view raw, size_t maxLen = 96u);
	std::string SanitizeMatchTelemetryGpuDriver(std::string_view raw, size_t maxLen = 48u);
	std::string NormalizeMatchTelemetryShaderPipelineMode(std::string_view raw);
	std::string NormalizeMatchTelemetryShaderProbeResult(std::string_view raw);
	std::string NormalizeMatchTelemetryShaderProbeFallbackReason(std::string_view raw);
	std::string SanitizeMatchTelemetryPerfMode(std::string_view raw, size_t maxLen = 24u);
	std::string ResolveMatchTelemetryPerfMode(
		const char* envOverride,
		const std::vector<std::pair<std::string, std::string>>& activePackNameAndPreset);

	// ---- Backend-driven Official Rulesets (GET /v1/rulesets/official + ETag + rev refresh) ----
	void RefreshOfficialRulesetsAsync(bool force = false);
	uint64_t GetOfficialRulesetsRevision();
	std::string ResolveActiveOfficialGameSlug();
	smash4_online::OfficialModeRulesetEntry GetOfficialModeRuleset(
		std::string_view gameSlug,
		smash4_online::OfficialPlayMode mode);
	bool ApplyOfficialRulesetsJsonForTest(std::string_view json, std::string_view etag = {});
	void ResetOfficialRulesetsToDefaultForTest();
	std::string GetResolvedRankedApiBaseUrlForTest();
	bool IsOfficialRulesetsFetchInFlightForTest();
	void SetOfficialRulesetsFetchInFlightForTest(bool inFlight);
	std::string BuildMatchTelemetryJson(const MatchTelemetryPayload& payload);

	using MatchTelemetryTestSinkFn = std::function<void(
		const std::string& url,
		const std::string& bodyJson,
		const std::vector<std::pair<std::string, std::string>>& headers)>;
	void SetMatchTelemetrySinkForTest(MatchTelemetryTestSinkFn sink);
	bool SubmitMatchTelemetryAsync(const MatchTelemetryPayload& payload);

	// Read-only transport desync snapshot for `<onlineDir>/desync-reports/desync-*.json`.
	struct TransportDesyncSnapshot
	{
		struct RecentInputFrame
		{
			int32_t frame = -1;
			bool hasInputCrc = false;
			uint32_t inputCrc = 0u;
			uint8_t numSlots = 0u;
			std::array<uint16_t, 8> buttons{};
		};

		bool valid = false;
		bool hasDesyncInfo = false;
		int32_t desyncFrame = -1;
		int32_t confirmedFrame = -1;
		int32_t peerSlot = -1;
		int32_t localSlot = 0;
		int32_t numPlayers = 2;
		uint64_t localStateHash = 0u;
		uint64_t remoteStateHash = 0u;
		uint32_t localGameplayCrc = 0u;
		uint32_t remoteGameplayCrc = 0u;

		bool hasLocalDigest = false;
		int32_t localDigestFrame = -1;
		uint64_t localCombinedXxh64 = 0u;
		uint32_t localDigestGameplayCrc = 0u;
		uint32_t localRngCrc = 0u;
		uint32_t localGlobalCrc = 0u;
		std::array<uint32_t, 8> localFighterCrcs{};
		std::array<std::array<uint16_t, 8>, 8> localFighterSubCrc16{};
		bool hasLocalFighterSubFields = false;
		uint8_t localSlotCount = 0u;
		uint8_t localActiveFighterMask = 0u;

		std::vector<RecentInputFrame> recentInputs;
	};
	bool CaptureTransportDesyncSnapshot(int32_t targetFrame, TransportDesyncSnapshot& out) noexcept;
	bool CaptureSlowPeerTelemetry(Rollback::WiiuNetSlowPeerTelemetry& out) noexcept;

	// Resolve live numeric in-match ping (ms) for HUD display:
	// - Any finite measured RTT > 0 ms rounds to >= 1 ms (so sub-ms loopback renders "1 ms", never "-- ms").
	// - Once connected with confirmed remote peer traffic (even on zero-tick loopback where RTT == 0.0f),
	//   returns 0 ms instead of staying stuck on -1 ("-- ms").
	// - Returns -1 only while unconnected or before any peer traffic has arrived.
	inline int ResolveLiveDisplayPingMs(float measuredRttMs, bool connected, bool hasRemoteTraffic) noexcept
	{
		if (std::isfinite(measuredRttMs) && measuredRttMs > 0.0f)
			return std::max(1, static_cast<int>(std::lround(measuredRttMs)));
		if (connected && hasRemoteTraffic)
			return 0;
		return -1;
	}

	// Deterministic 500ms RoomRoster (0x26) catch-up predicate:
	// Request an authoritative roster whenever we are in a room with a known localSlot AND either
	// we have not yet received an authoritative 0x26 RoomRoster snapshot (e.g. initial Guest join
	// where Host already locked a fighter!) OR RoomReply reported a newer player count than our roster.
	inline constexpr uint64_t kRoomRosterCatchupIntervalMs = 500u;

	inline constexpr bool ShouldRequestRoomRosterCatchup(
		bool inRoom,
		int localSlot,
		bool hasAuthoritativeRoster,
		bool replyCountMismatch,
		uint64_t nowMs,
		uint64_t lastReqMs) noexcept
	{
		if (!inRoom || localSlot < 0)
			return false;
		if (hasAuthoritativeRoster && !replyCountMismatch)
			return false;
		return lastReqMs == 0u || (nowMs >= lastReqMs && (nowMs - lastReqMs) >= kRoomRosterCatchupIntervalMs);
	}

	// While an active match owns the NAT-punched local UDP port (TakeCompletedMatch closed
	// g_mmSock and consumed handover), keep g_mmSock closed and send periodic SM4M room
	// keepalives via an ephemeral fire-and-forget socket so mm never expires the room mid-match
	// and gameplay's UDP socket is never disturbed.
	inline constexpr bool ShouldUseEphemeralMmSendForActiveMatch(
		bool mmSockOpen,
		bool handoverConsumed,
		bool mmStateIsMatchFound) noexcept
	{
		return !mmSockOpen && handoverConsumed && mmStateIsMatchFound;
	}

	// Resolves Wave 1/2 queue gate policy for cemu-poyo: curated listed mods
	// (4xM 1.8.2 + 4xM 1.8.2 Trigger Fix af58749f...) are enabled for both Ranked and
	// Unranked public queues unless explicitly disabled via FORGLORY_RANKED_ENABLED=0
	// or FORGLORY_MODS_ROOMS_ONLY=1, while unlisted custom mods stay Rooms + Direct only.
	// Missing Smash 4 USA DLC (FORGLORY_HAS_DLC=0 or localUnownedDlcStageMask != 0) ALWAYS
	// blocks Ranked queues (1v1 & 2v2 across Vanilla, 4xM, and any Ranked-enabled mod).
	inline smash4_online::Wave1QueueGatePolicy ResolveEffectiveQueueGatePolicy(
		const std::array<uint8_t, 32>& manifestSha256,
		const smash4_online::ISmash4Host* host = nullptr,
		uint8_t localUnownedDlcStageMask = 0u) noexcept
	{
		auto pol = smash4_online::resolve_wave1_queue_gate_policy(manifestSha256, host);
		if (localUnownedDlcStageMask != 0u)
			pol.has_full_ranked_dlc = false;
		if (pol.listed_mod_profile_active)
		{
			bool explicitRanked = false;
			bool hasExplicitRanked = false;
			if (host != nullptr)
			{
				hasExplicitRanked = smash4_online::parse_bool_flag(host->get_env_4glory("RANKED_ENABLED"), explicitRanked);
			}
			else
			{
				auto checkEnv = [&](const char* key) noexcept -> bool {
#if defined(_WIN32)
					char* buf = nullptr;
					size_t len = 0u;
					if (_dupenv_s(&buf, &len, key) == 0 && buf)
					{
						const bool parsed = smash4_online::parse_bool_flag(buf, explicitRanked);
						std::free(buf);
						return parsed;
					}
					return false;
#else
					return smash4_online::parse_bool_flag(std::getenv(key), explicitRanked);
#endif
				};
				hasExplicitRanked = checkEnv("FORGLORY_RANKED_ENABLED") || checkEnv("SM4SHNET_RANKED_ENABLED");
			}
			if (!hasExplicitRanked)
				pol.ranked_enabled = true;
		}
		return pol;
	}

	// ---- Update-Before-Online Status & Clean Launcher Update Trigger ----
	struct UpdateRequiredInfo
	{
		bool required = false;
		bool launchedViaLauncher = false;
		std::string requiredVersion;
		std::string latestVersion;
		std::string currentVersion;
	};

	struct ServiceMaintenanceInfo
	{
		bool active = false;
		std::string message;
		std::string eta;
	};

	void RefreshServerStatusAsync(bool force = false);
	UpdateRequiredInfo GetUpdateRequiredInfo(bool inActiveMatch = false);
	ServiceMaintenanceInfo GetServiceMaintenanceInfo(bool inActiveMatch = false);
	// Launcher-mode only: latches requestUpdate + updateRequestedVersion in game-status.json
	// (preserved across Shutdown()) and triggers clean Cemu close via registered callback.
	// Standalone mode returns false and never writes requestUpdate or closes Cemu.
	struct GcAdapterPollStatsSnapshot
	{
		bool available = false;
		bool connected = false;
		double pollRateHz = 0.0;
		bool reducedRate = false;
		std::string errorCode;
	};

	// Quantizes raw measured WUP-028 USB interrupt poll rate (Hz) for game-status.json so
	// minor OS timer jitter (e.g. 997..1003 Hz or 124..126 Hz) stays stable without hiding
	// real non-standard polling rates.
	inline int QuantizePollRateHzForStatus(double rawHz) noexcept
	{
		if (!std::isfinite(rawHz) || rawHz <= 0.0)
			return 0;
		constexpr int kStandardRates[] = { 125, 250, 500, 1000 };
		for (int stdHz : kStandardRates)
		{
			const double tol = static_cast<double>(stdHz) * 0.04; // +/- 4% snap window
			if (std::fabs(rawHz - static_cast<double>(stdHz)) <= tol)
				return stdHz;
		}
		const long long rounded = std::llround(rawHz);
		return static_cast<int>(std::clamp<long long>(rounded, 1LL, 10000LL));
	}

	bool TriggerUpdateAndRequestClose(std::string_view requiredVersion);
	void RegisterCleanCloseCallback(std::function<void()> cb);
	void RegisterGcAdapterPollStatsProvider(std::function<GcAdapterPollStatsSnapshot()> cb);
	void RegisterWindowFocusProvider(std::function<bool()> cb);
	void NotifyWindowFocusChanged(bool focused);
	void ResetWindowFocusStateForTest() noexcept;

	// Atomic temp-file + OS replace write (MoveFileExW on Windows, rename on POSIX).
	// Never removes the destination prior to rename so concurrent readers never observe
	// missing or half-written JSON (e.g. game-status.json).
	bool AtomicWriteFileBytes(const std::filesystem::path& finalPath, std::string_view content);

	// Headless test helpers for /v1/status + mm ProtocolError update/maintenance coverage.
	bool ApplyServerStatusJsonForTest(std::string_view json);
	void NoteMmUpdateRequiredForTest(std::string_view detail);
	void NoteMmMaintenanceForTest(std::string_view detail);
	void SetLauncherModeForTest(std::optional<bool> overrideLauncherMode);
	void ResetUpdateRequiredStateForTest();
} // namespace ForGloryOnline::CoreBackend
