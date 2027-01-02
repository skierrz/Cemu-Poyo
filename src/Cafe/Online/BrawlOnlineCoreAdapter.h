#pragma once

// Isolated C++ bridge to brawl_online_core_standalone (Online::User, Online::Matchmaking,
// Online::Rooms, Online::Ranked, Online::GameSetup).
// This header intentionally uses ONLY standard C++ types so Dolphin/Common headers and macros
// never leak into CemuCafe translation units.

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace BrawlOnlineCore
{
	enum class SearchMode : uint8_t
	{
		Ranked = 0,
		Unranked = 1,
		Direct = 2,
		Teams = 3,
		Party = 4,
		Twos = 5,
	};

	enum class SearchState : uint8_t
	{
		Idle = 0,
		Initializing = 1,
		Matchmaking = 2,
		OpponentConnecting = 3,
		ConnectionSuccess = 4,
		ErrorEncountered = 5,
		PlayInSwitching = 6,
	};

	struct AccountInfo
	{
		bool loggedIn = false;
		bool updateRequired = false;
		std::string uid;
		std::string displayName;
		std::string connectCode;
		std::string latestVersion;
		float rankedRating = 0.0f;
		int rankedUpdateCount = 0;
		bool showRank = true;
	};

	struct MatchedPlayer
	{
		int slot = 0; // 0-based (0..3)
		bool isLocal = false;
		bool isBot = false;
		std::string uid;
		std::string displayName;
		std::string connectCode;
		std::string endpointIp;
		uint16_t endpointPort = 0;
		std::string lanIp;
		uint16_t lanPort = 0;
		std::string endpointIp6;
		uint16_t endpointPort6 = 0;
		uint8_t team = 0xFF; // 0=Red, 1=Blue, 2=Green, 0xFF=unspecified
	};

	struct BackupRelayTarget
	{
		std::string host;
		uint16_t port = 0;
	};

	struct MatchHandover
	{
		std::string matchId;
		SearchMode mode = SearchMode::Direct;
		bool isHost = false;
		int localSlot = 0;
		uint16_t localPort = 0;
		std::string localIp6;
		uint64_t connectMs = 0;
		std::string relayHost;
		uint16_t relayPort = 0;
		std::vector<BackupRelayTarget> backupRelays;
		uint32_t relayRoomId = 0;
		uint32_t relayExpiryS = 0;
		uint64_t relayToken = 0;
		uint64_t connectToken = 0;
		bool relayOnly = false;
		bool directOnly = false;
		bool teamBattle = false;
		bool teamAttack = true;
		std::vector<MatchedPlayer> players;
		std::vector<uint16_t> starters;
		std::vector<uint16_t> stages;
		std::vector<uint8_t> omegaStages;
		std::vector<std::vector<uint8_t>> linkedStages;
		bool hasOfficialOmegaStages = false;
		std::string region;
		uint32_t officialRulesetRev = 0u;
	};

	struct PlayInSwitchInfo
	{
		std::string id;
		std::string targetManifestSha256;
		std::string modId;
		std::string modKey;
		std::string modName;
		std::string themeColor;
		std::string mode; // "ranked" | "unranked"
		std::string opponentTag;
		uint16_t holdSecs = 120u;
		std::string at;
	};

	struct MultiModSearchSummary
	{
		bool hasAltProfiles = false;
		bool onlyThis = false;
		bool pairedRequeue = false;
		uint32_t activeAltCount = 0u;
		std::string summaryLabel;
		std::string pairedOpponentTag;
	};

	struct SearchStatus
	{
		SearchState state = SearchState::Idle;
		SearchMode mode = SearchMode::Direct;
		std::string errorMessage;
		int ticketCount = 0;
		int connectAttempts = 0;
		uint16_t localPort = 0;
		std::optional<MatchHandover> match;
		std::optional<PlayInSwitchInfo> playIn;
	};

	struct HostCallbacks
	{
		std::function<void(const std::string& text, uint32_t ms, uint32_t argb)> onScreenMessage;
		std::function<void()> onStopGame;
		std::function<void(const MatchHandover& match)> onMatchConnected;
	};

	// True when Cemu-Poyo was built with brawl_online_core_standalone.
	bool IsAvailable() noexcept;

	// Initialize brawl_online_core host/engine adapters, Online::User watcher, and config paths.
	// Safe to call once at startup.
	void Init(const std::string& onlineDir, const std::string& mmHost, uint16_t mmPort,
	          const std::string& accountsUrl, HostCallbacks callbacks = {});
	void Shutdown();

	// Account state backed by Online::User (<OnlineDir>/user.json + accounts lookup).
	AccountInfo GetAccountInfo();

	// Matchmaking controls backed by Online::Matchmaking (create-ticket / get-ticket-resp / NAT punch).
	void SetDirectSearchOptions(uint8_t maxPlayers, bool teams, uint8_t teamId = 0xFFu);
	bool StartSearch(SearchMode mode, const std::string& connectCode = {});
	void CancelSearch();
	SearchStatus GetSearchStatus();

	// Consume the completed match handover (releasing the ENet punch socket so GekkoNet can bind
	// the exact same punched UDP port). Returns false if no completed match is waiting.
	bool TakeCompletedMatch(MatchHandover& out);

	// ---- Multi-Mod Queueing (search-games.json + PlayIn 0x23) ----
	MultiModSearchSummary GetMultiModSearchSummary(SearchMode mode);
	bool SetMultiModSearchOnlyThis(bool onlyThis);
	void ClearPairedRequeueState();

	// ---- Milestone 3: 2-4P Rooms (Online::Rooms - matches docs/design/rooms.md) ----
	enum class RoomVisibility : uint8_t
	{
		Public = 0,
		Friends = 1,
		Invite = 2,
		Private = 3,
	};

	enum class RoomTeamsMode : uint8_t
	{
		Ffa = 0,
		Teams = 1,
		RainbowTeams = 2,
		RandomTeams = 3,
		RainbowRandom = 4,
	};

	struct RoomSlotInfo
	{
		bool open = false;
		bool host = false;
		bool occupied = false;
		bool ready = false;
		bool sittingOut = false;
		bool watching = false;
		bool inGame = false;
		uint8_t team = 0; // 0=Red, 1=Blue, 2=Green
		uint8_t fighterId = 0xFF;
		uint8_t costumeId = 0;
		uint16_t wins = 0;
		std::string name;
		std::string code;
	};

	struct RoomRulesSnapshot
	{
		bool valid = false;
		uint8_t style = 1; // 0=Time, 1=Stock, 2=Coin
		uint8_t stocks = 2;
		uint8_t timeMinutes = 6;
		uint8_t damageRatio = 10; // x10 (5..20)
		bool teamAttack = true;
		bool pauseNormal = false;
		uint8_t itemFrequency = 0;
		bool hazards = false;
		bool scoreDisplay = false;
		bool damageGauge = true;
		bool stockControl = false;
		bool customFighters = false;
		bool handicap = false;
		uint16_t handicapMaxPercent = 0u;
		bool hasExplicitHandicap = false;
		bool hasCustomMiiSizeOverride = false;
		bool customMiiSize = false;
		std::array<uint32_t, 3> itemSwitchMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		// Opt-In Room Results Screen & Casual Room Suite (synced via S4RC trailer on S4RL/S4RX).
		bool showResults = false;
		bool sdPenalty2 = false;
		uint8_t suddenDeathMode = 0u;  // 0=CompetitiveTiebreak, 1=Classic300, 2=Off
		uint8_t equipmentMode = 0u;    // 0=Off, 1=PlayerCustom, 2=HostGlobal
		bool allowEquipStats = false;  // Explicit opt-in toggle unlocking stat edits (default OFF)
		uint8_t equipStatCap = 0u;     // 0..200 (0 = Bonuses Only default)
		int16_t globalEquipAttack = 0;
		int16_t globalEquipDefense = 0;
		int16_t globalEquipSpeed = 0;
		std::array<uint8_t, 3> globalEquipBonuses{ 0xFFu, 0xFFu, 0xFFu };
		bool specialSmashEnabled = false;
		uint8_t specialVital = 0u;     // 0=Normal, 1=300%, 2=Stamina
		uint8_t specialSize = 0u;      // 0=Normal, 1=Mega, 2=Mini
		uint8_t specialHead = 0u;      // 0=Normal, 1=Flower, 2=Bunny
		uint8_t specialBody = 0u;      // 0=Normal, 1=Metal, 2=Clear, 3=Tail, 4=Rocket, 5=Screw, 6=BackShield
		uint8_t specialStatus = 0u;    // 0=Normal, 1=Curry, 2=Reflect
		uint8_t specialWeight = 0u;    // 0=Normal, 1=Light, 2=Heavy
		uint8_t specialSpeed = 0u;     // 0=Normal, 1=Slow, 2=Fast
		uint8_t specialCamera = 0u;    // 0=Normal, 1=Fixed, 2=Angled
		uint16_t specialStaminaHp = 150u;
	};

	struct RoomRulesetSnapshot
	{
		std::string code;
		std::string name;
		uint32_t version = 0;
		std::string basedOn;
		uint8_t bestOf = 0; // 0=FreePlay, 3=Bo3, 5=Bo5, 7=Bo7
		std::string stageChoice = "loser-picks";
		std::vector<uint16_t> starters;
		std::vector<uint16_t> counterpicks;
		std::vector<uint8_t> strikes;
		uint8_t bans = 0;
		bool dsr = false;
		bool alternateStages = false;
		std::vector<uint16_t> omegaStages;
		std::vector<std::vector<uint8_t>> linkedStages;
		bool hasExplicitStageExtras = false;
	};

	struct RoomRulesetEntry
	{
		std::string code;
		std::string name;
		uint32_t version = 0;
		std::string by;
		uint8_t bestOf = 0;
	};

	struct RoomSetSnapshot
	{
		bool active = false;
		uint8_t bestOf = 0;
		uint32_t game = 1;
		uint8_t score[2]{};
		int sides[2]{};
		uint8_t sideSlots[2]{};
		bool paused = false;
		bool canResume = false;
		bool finished = false;
		uint8_t winner = 0xFF;
		std::string waitingFor;
	};

	struct RoomSnapshot
	{
		bool inRoom = false;
		bool joining = false;
		bool isHost = false;
		bool isTwosParty = false;
		RoomVisibility visibility = RoomVisibility::Public;
		RoomTeamsMode teamsMode = RoomTeamsMode::Ffa;
		bool isPublic = true;
		bool friendsOnly = false;
		bool inviteOnly = false; // when true, code is hidden in UI (rooms.md §1.5 #44)
		bool teams = false;
		bool teamColors = false;
		bool randomTeams = false;
		bool gameActive = false;
		bool error = false;
		int localSlot = -1; // 0-based (0..7)
		int hostSlot = -1;  // 0-based (0..7)
		uint8_t maxPlayers = 4; // Active room capacity / open slot cap (2..8)
		uint8_t rotationPolicy = 0; // 0=Manual, 1=WinnerStays, 2=LoserStays, 3=RoundRobin
		uint8_t activeSeatCap = 4;  // Effective active fighter seats (2..4)
		uint8_t maxWinStreak = 0;   // 0=Unlimited, 1..9 (WinnerStays only)
		uint8_t winStreakSlot = 0xFF; // Room slot holding active win streak, or 0xFF
		uint8_t winStreakCount = 0;
		std::vector<uint8_t> benchQueueSlots; // Ordered bench queue slots (index 0 = Up Next)
		uint32_t gameNumber = 1;
		uint32_t rulesServerSeq = 0u; // 0 = pre-sync local baseline; >= 1 = authoritative Host rules via SM4M RoomRules (0x28)
		uint8_t stagePickersMask = 0;
		uint8_t roomStatus = 0; // 0=Waiting, 1=Starting, 2=InGame, 3=Searching
		uint8_t launcherJoinSeq = 0;
		uint8_t launcherCreateSeq = 0;
		uint8_t launcherDirectSeq = 0;
		uint8_t launcherDirectQueue = 0; // 1=Unranked, 2=Ranked, 3=Twos, 0=Direct invite
		uint8_t launcherDirectMaxPlayers = 2;
		bool launcherDirectTeams = false;
		uint8_t launcherDirectTeamId = 0xFF;
		bool launcherDirectPaired = false;
		std::string launcherDirectOpponentTag;
		std::string launcherDirectCode;
		std::string code;
		std::string statusText;
		std::string rulesError;
		RoomRulesSnapshot rules;
		RoomRulesetSnapshot ruleset;
		RoomSetSnapshot set;
		std::vector<RoomSlotInfo> slots;
	};

	// Validate/normalize a 4-letter room code (BCDFGHJKLMNPQRSTVWXZ only, no vowels/Y).
	std::optional<std::string> NormalizeRoomCode(const std::string& raw);
	// Validate/normalize a connect code (2-4 letters + '#' + 1-4 digits, e.g. ABCD#123).
	std::optional<std::string> NormalizeConnectCode(const std::string& raw);

	bool RoomCreate(bool isPublic = true, bool teams = false);
	bool RoomCreateTwosParty();
	bool RoomJoin(const std::string& roomCode, std::string* errorOut = nullptr);
	bool RoomLeave();
	// Host: open/close empty slot (0..3), or close occupied slot to kick (rooms.md §1 #10).
	bool RoomSetSlot(int slot0to3, bool open);
	// Host: cycle/set FFA -> Teams -> Rainbow Teams -> Random -> Rainbow Random.
	bool RoomSetTeamsMode(RoomTeamsMode mode);
	bool RoomSetTeams(bool teams);
	// Host: cycle/set Public -> Friends -> Invite -> Private.
	bool RoomSetVisibility(RoomVisibility vis);
	bool RoomSetPublic(bool isPublic);
	// Player: set own team color (0=Red, 1=Blue, 2=Green).
	bool RoomSetTeamColor(uint8_t team0to2);
	// Toggle SIT OUT / PLAY (player self, or host for any slot 0..7).
	bool RoomSetSitOut(int slot0to7, bool sitOut);
	// Local player: set RoomWatch in-room spectating flag (clears ready/startRequested).
	bool RoomSetWatching(bool watching);
	// Host: set room rotation mode (0=Manual, 1=WinnerStays, 2=LoserStays, 3=RoundRobin),
	// active seat cap (0=auto, 2..4), and WinnerStays win streak cap (0=unlimited, 1..9).
	bool RoomSetRotation(uint8_t rotationPolicy, uint8_t activeSeatCap = 0u, uint8_t maxWinStreak = 0u);
	// Active match participant: report room match outcome for server-authoritative rotation.
	void RoomReportMatchOutcome(uint8_t outcomeKind,
	                            uint8_t winnerMask,
	                            uint8_t forfeiterMask,
	                            uint8_t winnerTeam,
	                            const std::array<uint8_t, 4>& placements);
	// Host: kick an occupied non-host slot (0..7).
	bool RoomKick(int slot0to7);
	void RoomSetLocalLock(bool ready, uint32_t game, uint8_t fighterId, uint8_t costumeId, uint8_t stocks = 2);
	void RoomSetScreen(uint8_t screen);
	void RoomSetScene(const std::string& scene);
	// Host: wire-synced room rules, best-of, match format, stages, published ruleset & set actions.
	bool RoomSetRules(const RoomRulesSnapshot& rules);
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
	std::vector<RoomRulesetEntry> RoomGetRulesetList();
	void RoomReportSetGame(uint32_t setGame, uint8_t winnerSide, uint16_t stageId);
	// Game-alive heartbeat (must be called periodically so mm never treats Cemu as stalled after 30s).
	void GameAliveBeat();
	// Notify the session backend that a match ended so Online::Rooms emits room-back.
	void NotifyMatchSessionEnded();
	RoomSnapshot GetRoomSnapshot();

	// ---- Milestone 3: Stage Striking & Counterpicking (Online::GameSetup) ----
	enum class StageStepType : uint8_t
	{
		None = 0,
		Character = 1,
		Strike = 2,
		Ban = 3,
		Pick = 4,
		PingCheck = 5,
		Resume = 6,
	};

	struct StageSetupView
	{
		bool active = false;
		StageStepType type = StageStepType::None;
		bool myTurn = false;
		bool isStriking = false;
		int actorSlot = -1;
		uint8_t count = 0;
		bool toStageSelect = false;
		bool mayLock = true;
		bool timeUp = false;
		uint8_t seconds = 0;
		std::vector<uint8_t> selectable;
		std::vector<uint8_t> struck;
		std::vector<uint8_t> dsrLocked;
		std::vector<uint8_t> page;
		bool anyonePicks = false;
		bool alternateStages = false;
		bool freePickAllStages = false;
		bool isDoubles = false;
		bool bayoClauseActive = false;
		std::vector<uint8_t> omegaStages;
		std::vector<std::vector<uint8_t>> linkedStages;
		uint8_t dsrMode = 1u; // 0=None, 1=Modified(mDSR), 2=Full
		uint16_t decidedStage = 0xFFFF;
		std::string text;
		uint32_t game = 0;
	};

	struct StageSetupAction
	{
		uint8_t actorSlot = 0;
		uint8_t stageId = 0;
	};

	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters = {},
	                     const std::vector<uint16_t>& counterpicks = {});
	void StageSetupBeginCustom(int localPort, uint8_t bestOf,
	                           const std::vector<uint16_t>& starters,
	                           const std::vector<uint16_t>& counterpicks,
	                           const std::vector<uint8_t>& strikes,
	                           uint8_t bans, bool dsr, bool anyonePicks, bool alternateStages,
	                           bool freePickAllStages = false,
	                           bool isDoubles = false);
	void StageSetupEnd();
	bool StageSetupIsActive();
	bool StageSetupSetDone();
	bool StageSetupAct(uint8_t stageId);
	bool StageSetupSyncRemoteAction(int actorSlot, uint8_t stageId);
	bool StageSetupForceDecided(uint8_t actorSlot, uint8_t stageId);
	std::vector<uint8_t> StageSetupGetStruckStages();
	std::vector<StageSetupAction> StageSetupGetActions();
	void StageSetupOnGameResult(uint8_t winnerPort, uint16_t stageId);
	void StageSetupOnGameNotCounted();
	void StageSetupOnGameDesyncRestart(uint16_t stageId, uint8_t stageForm = 0u);
	void StageSetupSetBayoClause(int pickerSide);
	void StageSetupRefreshStepTimer();
	StageSetupView StageSetupCurrent();

	// ---- Wave 2: Ranked Reporting & Elo (Online::Ranked) ----
	struct RankedRankInfo
	{
		uint8_t state = 0; // 0=Unknown, 1=Fetching, 2=Ready
		float rating = 0.0f;
		uint32_t setsPlayed = 0;
		bool hasChange = false;
		float change = 0.0f;
	};

	struct ReportedGameResult
	{
		uint8_t end = 0; // 0=GameSet, 1=Quit, 2=Runback, 3=Desync
		uint8_t quitter = 0xFF;
		uint32_t game = 1;
		uint8_t winner = 0xFF; // port or 0xFE draw
		uint8_t pickers = 0;
		int numPlayers = 2;
		uint8_t presentMask = 0;
		std::array<int32_t, 4> stocks{};
		std::array<float, 4> damage{};
		std::array<uint8_t, 4> fighterId{};
		std::array<uint8_t, 4> team{};
		std::array<uint8_t, 4> place{};
		uint8_t leftWithStocks = 0;
		uint16_t stageId = 1;
		uint32_t frames = 0;
		bool cancelled = false;
	};

	void RankedOnSessionStart(const MatchHandover& handover);
	void RankedOnStageSelect();
	void RankedOnLiveSimFrame(uint64_t simFrame);
	void RankedOnGameResult(const ReportedGameResult& res);
	void PublicCasualOnGameResult(const MatchHandover& handover, const ReportedGameResult& res);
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
	RankedRankInfo GetRankedRankInfo();

	// ---- Wave 2: Chat & QuickChat Wire Transport (Online::Chat) ----
	struct ChatMemberView
	{
		std::string uid;
		std::string name;
		std::string code;
		bool isMe = false;
		bool hasKey = true;
		bool hidden = false;
		bool typing = false;
		int color = 0;
		std::string staffBadge;
	};

	struct ChatMessageView
	{
		uint64_t id = 0;
		uint8_t kind = 0; // 0=Message, 1=Own, 2=System
		std::string uid;
		std::string sender;
		std::string text;
		int color = 0;
		std::string staffBadge;
	};

	struct ChatViewSnapshot
	{
		bool active = false;
		bool isRoom = false;
		uint64_t groupNumber = 0;
		uint64_t serial = 0;
		uint64_t lastMessageMs = 0;
		std::string code;
		std::string title;
		std::vector<ChatMemberView> members;
		std::vector<ChatMessageView> recentLines;
	};

	bool ChatSend(const std::string& text);
	void ChatSetLocalTyping(bool active);
	bool ChatInjectPeerMessage(const std::string& sender, const std::string& code, const std::string& text, int color);
	ChatViewSnapshot ChatGetView(uint64_t knownSerial, bool& changedOut);
	void ChatAddNotice(const std::string& text);
	void ChatLeaveMatchGroup();
	bool ChatBeginPostSetGrace(const std::string& matchId, uint32_t graceSec = 60u);
	bool ChatIsMatchGroupActive(const std::string& matchId);
	bool ChatReport(const std::string& uid, const std::string& reason = {});
	void ChatSetHidden(const std::string& uid, bool hidden);
	bool ChatIsHidden(const std::string& uid);

	// ---- Milestone 3: QuickChat (Online::QuickChat) ----
	struct QuickChatView
	{
		bool open = false;
		int group = 0;
		uint64_t sinceMs = 0;
		uint64_t lastPressMs = 0;
		uint64_t nowMs = 0;
		uint64_t openMs = 3000;
		std::string errorNotice;
		std::vector<std::string> messages; // 16 phrases
	};

	void QuickChatSetOnCss(bool onCss);
	void QuickChatSetDefaultPhrasesIfEmpty();
	void QuickChatFilterPad(int chan, uint16_t* gcButtons);
	QuickChatView QuickChatTick(std::string& sentTextOut);
	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut);

	// ---- Persistent Recent Connect Codes (Online::RecentCodes) ----
	struct RecentCodeSuggestion
	{
		bool found = false;
		uint32_t index = 0;
		std::string code;
	};
	void RecentCodesAdd(const std::string& uid, const std::string& code);
	std::vector<std::string> RecentCodesList(const std::string& uid);
	RecentCodeSuggestion RecentCodesSuggest(const std::string& uid, const std::string& prefix,
	                                        uint32_t index, uint8_t scroll); // 0=None,1=Older,2=Newer,3=Reset

	// ---- Milestone 3: Live Spectate & RoomWatch (Online::Spectate / Online::RoomWatch) ----
	struct SpectateStatus
	{
		bool watching = false;
		bool uploading = false;
		std::string summary;
	};

	void SpectateBeginGame(const std::string& matchId, uint32_t game, bool listed = true);
	void SpectateEndGame();
	void SpectateAbortWatch();
	SpectateStatus GetSpectateStatus();

	// ---- Wave 3: .brep Replay Recording, Deterministic Playback & Live Spectate Chunk Streaming ----
	struct ReplayFrameRecord
	{
		uint32_t frame = 0;
		uint8_t portsMask = 0;
		std::array<std::array<uint8_t, 64>, 8> padSlots{};
		uint32_t checksum = 0;
	};

	struct ReplaySessionMeta
	{
		std::string matchId;
		uint32_t gameNumber = 1;
		std::string infoJson;
		std::string setupJson;
		bool listed = true;
	};

	struct LoadedReplay
	{
		std::string path;
		std::string infoJson;
		std::string setupJson;
		uint8_t portsMask = 0;
		std::vector<ReplayFrameRecord> frames;
	};

	bool ReplayBeginGame(const ReplaySessionMeta& meta);
	void ReplayRecordFrame(const ReplayFrameRecord& rec);
	void ReplayEndGame(const std::string& endgJson, uint32_t lastFrame);
	bool ReplayLoadForPlayback(const std::string& path, LoadedReplay& out, std::string& errOut);
	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks);
} // namespace BrawlOnlineCore
