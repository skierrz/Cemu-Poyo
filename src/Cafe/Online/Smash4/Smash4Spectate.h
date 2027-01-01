// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Live .sm4live Spectate player controller for Cemu-Poyo Engine #1.
//
// Activated when `--spectate <comm.json>` or `FORGLORY_SPECTATE` is set:
//   - Boots straight to BaseSnapshot (bypassing Online menu & matchmaking)
//   - Watches comm.json atomic updates (both BrawlOnline mirror queue[] and flat file/game schemas)
//   - Tails growing .sm4live files (S4SH -> S4SF -> S4SE/S4SW) via smash4_online::SpectateClient
//   - Drives live-edge pacing (2-4s normal 60 fps, >6s fast-forward catch-up with 15x present
//     stride & muted audio, clean pause + BUFFERING on underrun)
//   - Performs seamless set transitions (Game 1 -> Game 2 or same-mod stream switch) by resetting
//     to BaseSnapshot without restarting Cemu-Poyo
//   - Writes atomic <comm>.status.json and handles spectator chat IPC (<comm>.chat.json /
//     <comm>.spectators.json + outbound chat outbox)

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "input/api/GameCube/GCPadStatus.h"
#include "smash4_online/spectate_stream.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Smash4Spectate
{
	struct CommQueueEntry
	{
		std::string path;
		bool cut = false;
	};

	struct CommConfig
	{
		std::string mode;
		std::string commandId;
		std::vector<CommQueueEntry> queue;
		uint32_t explicitGame = 0u;
		bool streamOver = false;
		bool closeOnEnd = false;
		bool autoPlay = false;
		std::string banner;
		std::string chatPath;
		std::string spectatorsPath;
		std::string statusPath;
	};

	struct MultiviewWindowPlacement
	{
		int32_t x = 0;
		int32_t y = 0;
		int32_t width = 0;
		int32_t height = 0;
		uint64_t raise = 0u;
		bool multiview = false;
		bool zoomed = false;
	};

	enum class UiPillPhase : uint8_t
	{
		kHidden = 0,
		kLoading = 1,
		kBuffering = 2,
		kLive = 3,
		kBehindLive = 4,
		kBetweenGames = 5,
		kEnded = 6,
		kError = 7,
		kDlcStageStandby = 8,
	};

	inline constexpr uint64_t kEndCountdownDurationMs = 5000u;
	inline constexpr uint64_t kBusyWaitExplainThresholdMs = 15000u;
	inline constexpr float kSlowCatchupSpeedThreshold = 1.5f;

	struct EndCountdownState
	{
		bool active = false;
		bool autoPlay = false;
		bool cancelled = false;
		bool expired = false;
		uint64_t startedAtMs = 0u;
		uint32_t secondsLeft = 0u;
		float progress = 0.0f;
	};

	struct WaitingExplainerState
	{
		bool waiting = false;
		uint64_t waitingSinceMs = 0u;
		uint64_t lastProgressBytes = 0u;
		uint32_t lastProgressFrames = 0u;
		uint32_t waitingSeconds = 0u;
		bool showBusyExplainer = false;
	};

	struct CatchupProgressState
	{
		bool active = false;
		uint32_t startFrame = 0u;
		uint64_t startedAtMs = 0u;
		uint32_t lastSampleFrame = 0u;
		uint64_t lastSampleMs = 0u;
		float measuredSpeedX = 0.0f;
		uint32_t percent = 0u;
		uint32_t etaSeconds = 0u;
		bool slow = false;
	};

	enum class SpectateMode : uint8_t
	{
		kNone = 0,
		kStandaloneCli = 1,
		kInProcessRoomWatch = 2,
	};

	struct OverlaySnapshot
	{
		bool active = false;
		bool isRoomWatch = false;
		std::string roomCode;
		UiPillPhase phase = UiPillPhase::kHidden;
		uint32_t currentFrame = 0u;
		uint32_t liveEdgeFrame = 0u;
		uint32_t gameNumber = 1u;
		uint32_t viewers = 0u;
		float liveLagSeconds = 0.0f;
		bool catchingUp = false;
		bool muteAudio = false;
		uint32_t presentStride = 1u;
		bool closeOnEnd = false;
		bool endCountdownActive = false;
		bool endCountdownAutoPlay = false;
		uint32_t endCountdownSecondsLeft = 0u;
		float endCountdownProgress = 0.0f;
		bool showBusyConnectionExplainer = false;
		uint32_t waitingSeconds = 0u;
		uint32_t catchupPercent = 0u;
		uint32_t catchupEtaSeconds = 0u;
		bool catchupSlow = false;
		bool userDroppedCatchUp = false;
		bool dlcStageStandby = false;
		uint16_t dlcStandbyStageId = 0u;
		bool multiview = false;
		bool multiviewZoomed = false;
		std::string banner;
		std::string errorMessage;
	};

	struct ChatSnapshot
	{
		bool active = false;
		bool over = false;
		std::string streamId;
		std::string localUid;
		uint32_t viewers = 0u;
		uint64_t serial = 0u;
		uint64_t lastMessageMs = 0u;
		std::vector<BrawlOnlineCore::ChatMemberView> members;
		std::vector<BrawlOnlineCore::ChatMessageView> lines;
		std::vector<std::string> hiddenUids;
		// Paginated Spectators window (<comm>.spectators.json)
		uint32_t spectatorsListCount = 0u;
		bool spectatorsListMore = false;
		std::vector<BrawlOnlineCore::ChatMemberView> spectatorsList;
	};

	struct SpectateStatusInputs
	{
		bool exitRequested = false;
		bool matchLaunchedForCurrentFile = false;
		bool baseSnapshotReady = false;
		bool headerArmed = false;
		bool curCut = false;
		bool hasNextQueued = false;
		bool streamOver = false;
		bool autoPlay = false;
		bool closeOnEnd = false;
		bool forceCatchUp = false;
		bool userDroppedCatchUp = false;
		bool holdEndedFrame = false;
		bool dlcStageStandby = false;
		bool dlcStageColdBlocked = false;
		smash4_online::SpectatePlaybackPhase clientPhase = smash4_online::SpectatePlaybackPhase::kIdle;
		uint32_t bufferedAheadFrames = 0u;
	};

	// Pure parsers, state machines & converters exposed for headless CTest coverage.
	bool AdvanceEndCountdown(EndCountdownState& st,
	                         bool eligible,
	                         bool autoPlay,
	                         uint64_t nowMs) noexcept;
	void CancelEndCountdownState(EndCountdownState& st) noexcept;
	bool ShouldCountWaitingForBusyExplainer(bool gameFinished,
	                                        bool curCut,
	                                        bool streamOver,
	                                        bool baseSnapshotReady,
	                                        bool matchLaunchedForCurrentFile,
	                                        bool headerArmed,
	                                        UiPillPhase phase) noexcept;
	void UpdateWaitingExplainer(WaitingExplainerState& st,
	                            bool isWaitingForData,
	                            uint64_t nowMs,
	                            uint64_t observedBytes = 0u,
	                            uint32_t observedFrames = 0u) noexcept;
	bool ShouldFreezeGuestSimAtGameEnd(bool gameFinished,
	                                   bool hasNextQueued,
	                                   bool exitRequested,
	                                   bool closeTriggered,
	                                   bool shutdownRequested,
	                                   bool streamOver,
	                                   bool closeOnEnd,
	                                   bool autoPlay,
	                                   bool endCountdownExpired) noexcept;
	void UpdateCatchupProgress(CatchupProgressState& st,
	                           bool catchingUp,
	                           uint32_t currentFrame,
	                           uint32_t liveEdgeFrame,
	                           uint32_t targetBufferFrames,
	                           bool gameEnded,
	                           uint64_t nowMs) noexcept;
	uint64_t ComputeSpectatePaceDeadlineNs(uint64_t lastPacedNs,
	                                       uint64_t nowNs,
	                                       float targetSpeed) noexcept;
	bool IsCurrentSpectateGameFinished(bool matchLaunchedForCurrentFile,
	                                   smash4_online::SpectatePlaybackPhase clientPhase,
	                                   bool curCut,
	                                   uint32_t bufferedAheadFrames,
	                                   bool baseSnapshotReady = false,
	                                   bool headerArmed = false,
	                                   bool streamOver = false,
	                                   bool hasNextQueued = false) noexcept;
	const char* ComputeSpectateStatusState(const SpectateStatusInputs& in) noexcept;
	bool ValidateSpectateContainedPath(std::string_view rawPath,
	                                   const std::filesystem::path& commDir,
	                                   std::filesystem::path& outPath);
	bool ParseCommJson(std::string_view jsonText,
	                   const std::filesystem::path& commFilePath,
	                   CommConfig& out);
	bool ParseMultiviewWindowJson(std::string_view jsonText, MultiviewWindowPlacement& out);
	bool ParseSpectatorChatJson(std::string_view jsonText, ChatSnapshot& inOut, std::string* doneRunOut = nullptr, uint64_t* doneSeqOut = nullptr);
	bool ParseSpectatorListJson(std::string_view jsonText, ChatSnapshot& inOut);
	struct SpectateHeaderRuleInputs
	{
		std::string baseInfoJson;
		std::string matchId;
		uint32_t gameNumber = 1u;
		std::string modKey;
		std::string modLabel;
		uint8_t style = 1u;          // 0=Time, 1=Stock, 2=Coin
		uint8_t damageRatio = 10u;   // 5..20 (10 = 1.0x)
		uint8_t itemFrequency = 0u;  // 0=Off, 1=Low, 2=Medium, 3=High
		std::array<uint32_t, 3> itemSwitchMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		bool scoreDisplay = false;
		bool damageGauge = true;
		bool pauseEnabled = false;
		uint8_t handicapMode = 0u;    // 0=Off, 2=On/Custom
		uint16_t maxHandicapPct = 0u; // 0..300
	};

	void PopulateSpectateHeaderMetaAndS4msRules(const Smash4Online::MatchSetup& setup,
	                                            const SpectateHeaderRuleInputs& rules,
	                                            smash4_online::MatchSetupPacket& inOutS4ms,
	                                            std::string& outMetaJson);

	bool BuildMatchSetupFromSpectateHeader(const smash4_online::SpectateStreamHeader& hdr,
	                                       const smash4_online::MatchSetupPacket& s4ms,
	                                       Smash4Online::MatchSetup& outSetup,
	                                       uint8_t& outGcMask,
	                                       Smash4Online::ReplayRuleOverrides* outRuleOverrides = nullptr);
	GameCube::PadStatus Smash4PadToGcStatus(const wiiunet::smash4::Smash4Pad& pad) noexcept;

	// Engine lifecycle hooks (called by Smash4Session / Smash4MatchHooks / Smash4InputRouter).
	void InitFromLaunchSettings();
	void InitWithCommPathForTest(const std::filesystem::path& commPath);
	void CancelWaitsForShutdown() noexcept;
	void Shutdown();

	// Optional UI repaint hook invoked during BUFFERING waits so overlay & Exit stay responsive.
	using BufferingRepaintCallback = void (*)() noexcept;
	void RegisterBufferingRepaintCallback(BufferingRepaintCallback cb) noexcept;

	// Optional RoomWatch room-state pump hook invoked outside g_sp.mtx on each 16ms buffering or
	// between-games hold slice so mm UDP heartbeats and kick/lobby transitions stay live!
	using RoomWatchPumpCallback = void (*)();
	void RegisterRoomWatchPumpCallback(RoomWatchPumpCallback cb) noexcept;

	bool IsEnabled() noexcept;
	bool IsStandaloneCliMode() noexcept;
	bool IsRoomWatchMode() noexcept;
	bool IsMultiviewMode() noexcept;
	bool IsMultiviewZoomed() noexcept;
	bool IsActiveMatchPlayback() noexcept;
	bool PollAndConsumeMultiviewWindowPlacement(MultiviewWindowPlacement& out, bool& outShouldRaise);
	void RequestMultiviewAction(const char* action);
	bool ShouldMuteAudioForCatchup() noexcept;
	bool ShouldSkipPresentForCatchup() noexcept;

	// In-process RoomWatch lifecycle (Phase A2: live room spectating inside existing Cemu-Poyo).
	bool StartRoomWatch(const std::string& roomCode, const std::string& streamId);
	void StopRoomWatch();
	bool ConsumePendingRoomWatchExit(std::string* outNotice = nullptr) noexcept;
	bool HasRoomWatchLeftCss() noexcept;
	void NotifyRoomWatchRoomState(bool inRoom,
	                              bool localSittingOut,
	                              bool localWatching,
	                              bool localInGame,
	                              bool anyPeerInGame);
	void OnRoomWatchGuestMatchExit(bool reachedCss) noexcept;
	void OnRoomWatchSseEvent(const smash4_online::SpectateSseEvent& ev);
	void OnRoomWatchStreamError(uint32_t httpStatus, const std::string& errorMsg, bool fatal);

	// Pure host-audio mute policy for in-process RoomWatch:
	// Keeps host audio unmuted while still on Room CSS prior to match launch (connecting or cold
	// DLC-stage standby on CSS), mutes cleanly during match load, mid-set between-games or
	// DLC-stage standby, buffering pauses, and fast-forward catch-up, and unmutes during active
	// live 1x gameplay or immediately upon exiting RoomWatch.
	inline constexpr bool ShouldMuteHostAudioForRoomWatchState(
		bool roomWatchEnabled,
		bool hasLaunchedAnyMatch,
		bool matchLaunchedForCurrentGame,
		bool matchSimStarted,
		bool gameFinished,
		bool dlcStageStandby,
		bool isBuffering,
		bool fastForwardCatchup) noexcept
	{
		if (!roomWatchEnabled)
			return false;
		if (!hasLaunchedAnyMatch && !matchLaunchedForCurrentGame)
			return false;
		if (!matchLaunchedForCurrentGame || !matchSimStarted || gameFinished || dlcStageStandby)
			return true;
		return isBuffering || fastForwardCatchup;
	}

	// Pure host-audio mute policy for live spectate: keeps host TV/Pad audio muted throughout
	// cold boot (Title/Menu/CSS/BaseSnapshot), stage load before Frame 0, between-game resets,
	// stream-end hold, buffering pauses, and fast-forward catch-up, unmuting strictly during
	// active live 1x gameplay without touching guest SoundSettingsPlugin / Mute Music state.
	inline constexpr bool ShouldMuteHostAudioForSpectateState(
		bool enabled,
		bool baseSnapshotReady,
		bool matchLaunchedForCurrentFile,
		bool matchSimStarted,
		bool gameFinished,
		bool isBuffering,
		bool fastForwardCatchup) noexcept
	{
		if (!enabled)
			return false;
		if (!baseSnapshotReady || !matchLaunchedForCurrentFile || !matchSimStarted || gameFinished)
			return true;
		return isBuffering || fastForwardCatchup;
	}

	// Schmitt-trigger hysteresis thresholds for transitioning between UiPillPhase::kLive and
	// UiPillPhase::kBehindLive ("GO LIVE -Xs" / "CATCHING UP"):
	//   - Normal live watching stays solidly LIVE across the [120f..240f] steering band and
	//     typical 30f-60f chunk bursts; enters kBehindLive only at >= 330f (5.5s) and exits back
	//     to kLive at <= 240f (4.0s), giving a 90-frame (1.5s) deadband that eliminates flashing.
	//   - After user explicitly drops catch-up ("watch here"), holds kBehindLive smoothly down to
	//     the 180f (3.0s) live cushion (60f hysteresis below the 240f re-entry threshold).
	//   - Guarantees bufferedAheadFrames > kSpectateDefaultLiveBufferFrames (180f) whenever
	//     clickable "GO LIVE -Xs" is shown so clicking GO LIVE is always interactive, never a no-op.
	inline constexpr uint32_t kBehindLiveEnterFrames = 330u; // 5.5s
	inline constexpr uint32_t kBehindLiveExitFrames = smash4_online::kSpectateDefaultMaxLiveFrames; // 240f (4.0s)
	inline constexpr uint32_t kDroppedBehindEnterFrames = smash4_online::kSpectateDefaultMaxLiveFrames; // 240f (4.0s)
	inline constexpr uint32_t kDroppedBehindExitFrames = smash4_online::kSpectateDefaultLiveBufferFrames; // 180f (3.0s)

	inline constexpr bool ShouldShowBehindLivePill(
		bool effectiveCatchingUp,
		bool userDroppedCatchUp,
		uint32_t bufferedAheadFrames,
		bool currentlyBehindLive = false) noexcept
	{
		if (effectiveCatchingUp)
			return true;
		if (userDroppedCatchUp)
		{
			return currentlyBehindLive
				? (bufferedAheadFrames > kDroppedBehindExitFrames)
				: (bufferedAheadFrames >= kDroppedBehindEnterFrames);
		}
		return currentlyBehindLive
			? (bufferedAheadFrames > kBehindLiveExitFrames)
			: (bufferedAheadFrames >= kBehindLiveEnterFrames);
	}

	// Pure Latte swap-present predicate for live spectate catch-up: when Rollback spectate
	// playback is active, g_resimulating == true frames never submit GX2SwapScanBuffers /
	// itHLESwapScanBuffer, so every swap reaching LatteRenderTarget is an intentional stride
	// frame that MUST present instead of being dropped by the next CPU frame's skipPresent flag.
	inline constexpr bool ShouldPresentSpectateSwapInLatte(
		bool spectateRollbackActive,
		bool skipPresentAtomicFlag) noexcept
	{
		return spectateRollbackActive ? true : !skipPresentAtomicFlag;
	}

	// Drives comm.json watching, .sm4live tailing, jitter pacing, set transitions, and status.json writes.
	// Invoked on g_idleLoopFiber[0] inside Smash4Online::OnFrameBoundary().
	void OnFrameBoundary(int32_t& coreIndex);

	// Called when Smash4Online::OnFrameBoundary transitions into BattleScene::OnSimStart.
	void OnMatchSimStarted() noexcept;

	// Returns the active latched frame index (0, 1, 2, ...), or -1 if no frame step is active yet.
	int32_t GetActiveStepFrameIndex() noexcept;

	// Deterministic pad injection for Smash4InputRouter (GC, VPAD, and KPAD Pro/Wiimote slots).
	bool TryGetActiveGcInput(uint32_t globalPort, GameCube::PadStatus& outPad) noexcept;
	bool TryGetActiveVpadInput(int channel,
	                           uint32_t& hold, uint32_t& trig, uint32_t& release,
	                           float& lx, float& ly, float& rx, float& ry) noexcept;
	bool TryGetActiveKpadCanonicalInput(int channel,
	                                    uint32_t& hold, uint32_t& trig, uint32_t& release,
	                                    float& lx, float& ly, float& rx, float& ry) noexcept;

	// Overlay & Chat UI queries/actions (thread-safe for render thread).
	OverlaySnapshot GetOverlaySnapshot();
	ChatSnapshot GetChatSnapshot();
	void RequestCatchUpToLive() noexcept;
	void CancelCatchUpAndWatchHere() noexcept;
	void CancelEndCountdown() noexcept;
	void RequestExitSpectate();

	// Spectator chat outbound IPC actions (serialized into <comm>.status.json `chat` outbox).
	bool QueueChatSend(const std::string& text);
	void QueueChatSetHidden(const std::string& uid, bool hidden);
	bool IsChatUserHidden(const std::string& uid);
	bool QueueChatReportLine(uint64_t lineId);
	bool QueueChatReportUser(const std::string& uid);
	void QueueSpectatorsListRequest(bool nextPage);

	// Headless test helpers (poll comm/stream/status + verify buffering/end-hold shutdown wakeup).
	struct PacingStateForTest
	{
		float targetSpeed = 1.0f;
		bool fastForward = false;
		bool skipPresent = false;
		bool resetPacer = false;
		uint64_t updateCount = 0u;
	};
	PacingStateForTest GetLastPacingStateForTest() noexcept;
	void SetTestClockMsForTest(std::optional<uint64_t> nowMs) noexcept;
	void SetLocalUnownedDlcStageMaskForTest(std::optional<uint8_t> unownedMask) noexcept;
	bool IsHostAudioMutedForTest() noexcept;
	bool StartRoomWatchForTest(const std::string& roomCode, const std::string& streamId);
	bool PollOnceForTest(bool launchReady, bool inMatch, bool* outRequestedLaunch = nullptr, Smash4Online::MatchSetup* outSetup = nullptr, bool allowBufferWait = false);
	bool VerifyCompletedFrameCrcForTest(uint32_t localGameplayCrc, bool* outMatched = nullptr, bool* outLoggedDesync = nullptr);
	smash4_online::SpectateClientStatus GetClientStatusForTest();
	bool WaitWhileBufferingForTest(uint32_t maxWaitMs);
	bool RunEndCountdownHoldStepForTest(uint32_t maxWaitMs, bool* outNeedDisengage = nullptr);
} // namespace Smash4Spectate
