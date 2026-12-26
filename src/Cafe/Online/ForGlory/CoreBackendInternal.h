#pragma once

// Internal shared state, lock discipline, and cross-TU declarations for
// ForGloryOnline::CoreBackend (split across CoreBackend{MmSocket,Transport,Matchmaking,Ipc,Features}.cpp).
//
// Lock ordering discipline (NEVER invert):
//   1. g_cbMtx (callbacks snapshot only; NEVER acquire g_mtx while holding g_cbMtx)
//   2. g_mtx   (backend state, MM client, room/stage/chat/replay/IPC state)
//   3. WiiuNetCoreTransport::m_mtx (transport config/adapter state; leaf lock)
//
// Standalone-safe: zero CemuCafe / wxWidgets / renderer headers so both CemuBrawlOnlineCore
// and CemuBellaForGloryIntegrationTest compile these TUs identically.

#include <filesystem>
namespace fs = std::filesystem;

#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/RollbackNet.h"

#include "smash4_online/game_setup_session.h"
#include "smash4_online/host.h"
#include "smash4_online/matchmaking_client.h"
#include "smash4_online/persistence.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/wave1_policy.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/udp_socket.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ForGloryOnline::CoreBackend::Detail
{
	inline constexpr const char* kDefaultMmHost = "mm.4glory.gg";
	inline constexpr uint16_t kDefaultMmPort = 43113u;
	inline constexpr const char* kDefaultAccountsUrl = "https://4glory.gg";
	inline constexpr const char* kDefaultRegion = "us-east";

	// SM4M v1 presence wire constants (matches server/crates/common/src/sm4m.rs bit-for-bit).
	inline constexpr uint8_t kMmMsgPresenceHeartbeat = 0x24u;
	inline constexpr uint8_t kMmMsgPresenceLeave = 0x25u;
	inline constexpr size_t kMmPresenceHeartbeatBodyBytes = 104u;
	inline constexpr size_t kMmPresenceHeartbeatWireBytes = smash4_online::kMmHeaderBytes + kMmPresenceHeartbeatBodyBytes; // 116B
	inline constexpr size_t kMmPresenceLeaveBodyBytes = 68u;
	inline constexpr size_t kMmPresenceLeaveWireBytes = smash4_online::kMmHeaderBytes + kMmPresenceLeaveBodyBytes; // 80B
	inline constexpr uint64_t kPresenceHeartbeatIntervalMs = 10000ull;

	enum class PresenceState : uint8_t
	{
		kMenuIdle = 0u,
		kInMatch = 1u,
		kWaitingRoom = 2u,
	};

	bool EncodePresenceHeartbeat(uint64_t clientId,
	                             PresenceState state,
	                             uint8_t flags,
	                             const std::array<uint8_t, 32>& manifestSha256,
	                             const std::array<uint8_t, smash4_online::kAccountUidBytes>& uid,
	                             std::string_view playKey,
	                             std::array<uint8_t, kMmPresenceHeartbeatWireBytes>& out) noexcept;

	bool EncodePresenceLeave(uint64_t clientId,
	                         const std::array<uint8_t, smash4_online::kAccountUidBytes>& uid,
	                         std::string_view playKey,
	                         std::array<uint8_t, kMmPresenceLeaveWireBytes>& out) noexcept;

	// SM4M v1 RoomRoster (0x26) & RoomMemberState (0x27) wire constants (matches server/crates/common/src/sm4m.rs bit-for-bit).
	inline constexpr uint16_t kMmFlagRoomRoster = static_cast<uint16_t>(1u << 15u); // 0x8000
	inline constexpr uint8_t kMmMsgRoomRoster = 0x26u;
	inline constexpr uint8_t kMmMsgRoomMemberState = 0x27u;
	inline constexpr uint8_t kMmFighterNone = 0xFFu;
	inline constexpr size_t kMmConnectCodeWireMax = 12u;
	inline constexpr size_t kMmRoomRosterFixedBodyBytes = smash4_online::kMmRoomCodeMax + 1u + 1u + 4u; // 14B
	inline constexpr size_t kMmRoomRosterEntryBytes = 5u + kMmConnectCodeWireMax + smash4_online::kMmPlayerTagMax; // 41B
	inline constexpr size_t kMmRoomRosterMaxWireBytes =
		smash4_online::kMmHeaderBytes + kMmRoomRosterFixedBodyBytes +
		static_cast<size_t>(wiiunet::kMaxPlayers) * kMmRoomRosterEntryBytes; // 354B
	inline constexpr size_t kMmRoomMemberStateFixedBodyBytes = 8u + smash4_online::kMmRoomCodeMax + 4u; // 20B
	inline constexpr size_t kMmRoomMemberStateMinWireBytes =
		smash4_online::kMmHeaderBytes + kMmRoomMemberStateFixedBodyBytes; // 32B
	inline constexpr size_t kMmRoomMemberStateAuthWireBytes =
		kMmRoomMemberStateMinWireBytes + smash4_online::kAccountUidBytes + smash4_online::kPlayKeyWireMax; // 92B

	inline constexpr uint8_t kMmRosterFlagOccupied = 1u << 0u;
	inline constexpr uint8_t kMmRosterFlagReady = 1u << 1u;
	inline constexpr uint8_t kMmRosterFlagSittingOut = 1u << 2u;
	inline constexpr uint8_t kMmRosterFlagInGame = 1u << 3u;
	inline constexpr uint8_t kMmRosterFlagIsHost = 1u << 4u;
	inline constexpr uint8_t kMmRosterFlagRoomPublic = 1u << 5u;
	inline constexpr uint8_t kMmRosterFlagRoomPrivate = 1u << 6u;

	inline constexpr uint8_t kMmMemberStateReady = 1u << 0u;
	inline constexpr uint8_t kMmMemberStateSittingOut = 1u << 1u;
	inline constexpr uint8_t kMmMemberStateWantsRoster = 1u << 2u;
	inline constexpr uint8_t kMmMemberStateRoomPublic = 1u << 3u;
	inline constexpr uint8_t kMmMemberStateRoomPrivate = 1u << 4u;
	inline constexpr uint8_t kMmMemberStateRoomCapShift = smash4_online::kMmMemberStateRoomCapShift;
	inline constexpr uint8_t kMmMemberStateRoomCapMask = smash4_online::kMmMemberStateRoomCapMask;
	inline constexpr uint8_t kMmMemberStateHasAccount = 1u << 7u;

	struct RoomRosterMemberWire
	{
		uint8_t slot = 0u;
		uint8_t flags = 0u;
		uint8_t teamId = smash4_online::kMatchNoTeam;
		uint8_t fighterId = kMmFighterNone;
		uint8_t costumeId = 0u;
		std::string connectCode;
		std::string displayName;
	};

	struct RoomRosterPacket
	{
		std::string roomCode;
		uint8_t hostSlot = 0u;
		uint32_t rosterSeq = 0u;
		std::vector<RoomRosterMemberWire> members;
	};

	bool StampRoomRosterFlagOnOutboundSm4m(std::vector<uint8_t>& dgram) noexcept;

	bool EncodeRoomMemberState(uint64_t clientId,
	                           std::string_view roomCode,
	                           uint8_t flags,
	                           uint8_t fighterId,
	                           uint8_t costumeId,
	                           uint8_t teamId,
	                           bool hasAccount,
	                           const std::array<uint8_t, smash4_online::kAccountUidBytes>& uid,
	                           std::string_view playKey,
	                           std::vector<uint8_t>& out) noexcept;

	bool EncodeRoomRoster(const RoomRosterPacket& pkt, std::vector<uint8_t>& out) noexcept;

	bool DecodeRoomRoster(const uint8_t* data, size_t len, RoomRosterPacket& out) noexcept;

	// ---- Pure helpers (CoreBackendMmSocket.cpp) ----
	const char* LookupEnvExact(const char* name) noexcept;
	const char* LookupEnv4Glory(const char* suffix) noexcept;
	bool ParseEnvBool4Glory(const char* suffix, bool defVal) noexcept;
	std::string TrimAscii(std::string_view raw);
	std::string ToLowerAscii(std::string_view raw);
	bool ParseHostPort(std::string_view raw, std::string& outHost, uint16_t& outPort, uint16_t defaultPort);
	bool ParseHexSha256(std::string_view hex, std::array<uint8_t, 32>& out) noexcept;
	uint64_t MonotonicNowMs() noexcept;
	uint64_t UnixNowMs() noexcept;
	std::string FormatUtcIso8601Now();
	uint16_t MapVpadButtonsToSmash4Hpad(uint32_t vpadBits) noexcept;
	std::string BytesToHexLower(const uint8_t* data, size_t n);
	void HexToBytesLoose(const std::string& hex, uint8_t* out, size_t maxBytes) noexcept;
	uint64_t GenerateClientId(std::string_view uid, std::string_view tag) noexcept;
	void EmitLog(const std::string& msg);
	bool ParseQueueModeFromName(std::string_view raw, smash4_online::MatchQueueMode& outMode, uint8_t& outMaxPlayers) noexcept;
	smash4_online::MatchQueueMode SearchModeToQueueMode(BrawlOnlineCore::SearchMode mode, uint8_t& outMaxPlayers) noexcept;
	BrawlOnlineCore::SearchMode QueueModeToSearchMode(smash4_online::MatchQueueMode mode) noexcept;

	// ---- Non-blocking UDP socket for SM4M matchmaking (CoreBackendMmSocket.cpp) ----
	class MmUdpSocket
	{
	public:
		MmUdpSocket() = default;
		~MmUdpSocket();

		bool ConfigureEndpoint(const std::string& host, uint16_t port);
		bool EnsureOpen();
		void Close() noexcept;
		bool SendDatagram(const uint8_t* data, size_t len) noexcept;
		// Fire-and-forget UDP send to the configured MM endpoint that reuses m_sock when open
		// and otherwise uses an ephemeral socket so gameplay's shared UDP port is never disturbed.
		bool SendFireAndForgetToConfiguredPeer(const uint8_t* data, size_t len) noexcept;
		bool RecvDatagram(uint8_t* buf, size_t cap, size_t& outLen) noexcept;

		uint32_t LocalIpv4Be() const noexcept { return m_localIpv4Be; }
		uint32_t PeerIpv4Be() const noexcept
		{
			if (!m_peerResolved || m_family != AF_INET)
				return 0u;
			return reinterpret_cast<const sockaddr_in*>(&m_peerAddr)->sin_addr.s_addr;
		}
		uint16_t LocalPort() const noexcept
		{
			if (m_sock == wiiunet::udp::kBadSock)
				return 0u;
			sockaddr_storage ss{};
			wiiunet::udp::SockLen slen = static_cast<wiiunet::udp::SockLen>(sizeof(ss));
			if (::getsockname(m_sock, reinterpret_cast<sockaddr*>(&ss), &slen) != 0)
				return 0u;
			if (ss.ss_family == AF_INET)
				return ntohs(reinterpret_cast<const sockaddr_in*>(&ss)->sin_port);
			if (ss.ss_family == AF_INET6)
				return ntohs(reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_port);
			return 0u;
		}
		uint64_t TxCount() const noexcept { return m_txCount.load(std::memory_order_relaxed); }
		uint64_t RxCount() const noexcept { return m_rxCount.load(std::memory_order_relaxed); }
		bool IsOpen() const noexcept { return m_sock != wiiunet::udp::kBadSock && m_peerResolved; }

	private:
		uint32_t DetectLocalIpv4ForTarget() const noexcept;

		wiiunet::udp::UdpSock m_sock = wiiunet::udp::kBadSock;
		int m_family = AF_INET;
		sockaddr_storage m_peerAddr{};
		wiiunet::udp::SockLen m_peerAddrLen = 0;
		bool m_peerResolved = false;
		int m_lastPeerFamily = AF_INET;
		sockaddr_storage m_lastPeerAddr{};
		wiiunet::udp::SockLen m_lastPeerAddrLen = 0;
		bool m_lastPeerValid = false;
		std::string m_host;
		uint16_t m_port = 0u;
		uint32_t m_localIpv4Be = 0u;
		std::atomic<uint64_t> m_txCount{ 0u };
		std::atomic<uint64_t> m_rxCount{ 0u };
	};

	class GameplayPortReservation
	{
	public:
		GameplayPortReservation() = default;
		~GameplayPortReservation();

		uint16_t EnsureReserved() noexcept;
		uint16_t ReleaseForBind() noexcept;
		void Release() noexcept;
		uint16_t Port() const noexcept { return m_port; }

	private:
		wiiunet::udp::UdpSock m_sock = wiiunet::udp::kBadSock;
		uint16_t m_port = 0u;
	};

	// ---- Thin Rollback::ITransportAdapter backed by libwiiunet (CoreBackendTransport.cpp) ----
	class WiiuNetCoreTransport final : public Rollback::ITransportAdapter
	{
	public:
		WiiuNetCoreTransport() = default;
		~WiiuNetCoreTransport() override;
		void ConfigureDelayPolicy(const DelayPolicyConfig& pol) noexcept;
		DelayPolicyConfig ActiveDelayPolicy() const noexcept;

		bool ConfigureFromPlan(const smash4_online::MatchHandoverPlan& plan,
		                       uint32_t relayExpiryS,
		                       uint64_t connectToken,
		                       uint8_t gcSlotMask,
		                       GameplayPortReservation* portRes,
		                       std::string* errOut);

		bool ConfigureFromHandover(const BrawlOnlineCore::MatchHandover& ho,
		                           const std::array<uint8_t, 32>& manifestSha256,
		                           uint8_t gcSlotMask,
		                           GameplayPortReservation* portRes,
		                           std::string* errOut);

		bool ConnectPreMatch(uint64_t timeoutMs);
		void DisconnectHandover(bool sendDisconnectBurst = true) noexcept;
		void NoteMeasuredPeerRttMs(const std::string& peerKey, float rttMs) noexcept;
		void SetLocalAppBlob(const uint8_t* data, size_t len) noexcept;
		bool GetPeerAppBlob(int slot, std::vector<uint8_t>& out) const noexcept;
		void SetGuestMemReader(GuestMemReadFn reader) noexcept;
		bool ResetForNextMatch(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool isSaltyRunback);
		bool SendSetupAction(uint8_t actionKind, uint8_t targetSlot, std::span<const uint8_t> payload, uint32_t matchIndex);
		size_t DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out);
		// Precondition: caller already holds Detail::g_mtx (never re-acquires Detail::g_mtx).
		size_t DrainSetupActionsLocked(std::vector<smash4_online::ReceivedSetupAction>& out);
		uint16_t BoundPort() const noexcept;

		// Rollback::ITransportAdapter
		bool IsConfigured() const override;
		bool IsConnected() const override;
		bool HasPeerDisconnected() const override;
		int LocalPlayer() const override;
		int NumPlayers() const override;
		uint8_t ActiveSlotMask() const override;
		bool IsGCMode() const override;
		uint8_t GcSlotMask() const override;
		uint32_t GcLocalPort() const override;
		int InputDelay() const override;
		void SetInputDelay(int delay) override;
		int32_t CurrentFrame() const override;
		int32_t ConfirmedFrame() const override;
		uint64_t SessionRtc() const override;
		bool StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs) override;
		bool StartPreMatchAsync(uint64_t timeoutMs) override;
		Rollback::PreMatchConnectState PollPreMatchAsync(uint64_t* elapsedMsOut = nullptr) const override;
		void CancelPreMatchAsync() noexcept override;
		void StopSession(bool preserveTransport) override;
		void PollNetwork() override;
		bool StepSession(
			const Rollback::PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<Rollback::GekkoAdvanceOp>& outOps) override;
		void PaceAndSampleSubframe(uint64_t nextInputFrame,
		                           const std::function<Rollback::PadInput(double phase)>& sampleLocal) override;
		void OnFrameChecksum(int32_t frame, uint64_t ramHash, uint32_t gameplayCrc) override;
		Rollback::NetHudMetrics BuildNetHudMetrics() const override;
		Rollback::NetStats Stats() const override;
		void LogSummary() const override;
		void RequestStop() noexcept override;
		void SetPostMatchStallTimeoutUs(uint64_t timeoutUs) noexcept override;
		size_t FlushMatchEndInputTail(uint32_t tailFrames = 8u) noexcept override;
		void Shutdown() override;

	private:
		struct PendingCrossplayChecksum
		{
			int32_t frame = -1;
			uint64_t stateHash = 0u;
			uint32_t gameplayCrc = 0u;
			wiiunet::smash4::CrossplayDigestV2 digest{};
			bool hasDigest = false;
			bool valid = false;
		};

		float PeerRttMsLocked() const noexcept;
		float PeerRttMs() const noexcept;
		float SampleLivePeerRttMsLocked() const noexcept;
		float SampleLivePeerJitterMsLocked() const noexcept;
		float LookupCachedPeerRttLocked() const noexcept;
		float LookupCachedPeerJitterLocked() const noexcept;
		PeerLinkQualityEstimate ObservePeerProbeLocked(float probeRttMs, float probeJitterMs) noexcept;
		PeerLinkQualityEstimate ResolvePeerQualityLocked(float liveRttMs, float liveJitterMs) const noexcept;
		void RecordPeerMatchQualityLocked(float rttMs, float endJitterMs, float peakJitterMs) noexcept;
		void ApplyAutoDelayIfReadyLocked(float rttMs, float jitterMs = 0.0f) noexcept;
		void JoinAsyncConnectThread() noexcept;
		void ResetChecksumRing() noexcept;
		void InvalidateChecksumsFrom(int32_t fromFrame) noexcept;
		void FlushConfirmedChecksums(int32_t maxSafeFrame, uint64_t nowUs) noexcept;
		void MaybeLogDesync() const noexcept;
		void RecordDirectConnectOutcomesLocked(bool allowFailureOnElapsed) noexcept;

		struct PeerChatDisabledSignal
		{
			int slot = -1;
			std::string peerName;
			bool disabled = false;
		};
		size_t DrainSetupActionsRaw(std::vector<smash4_online::ReceivedSetupAction>& out,
		                            std::vector<PeerChatDisabledSignal>& chatSignalsOut);

		mutable std::mutex m_mtx;
		std::atomic<bool> m_configured{ false };
		Rollback::WiiuNetConfig m_cfg{};
		std::array<std::string, wiiunet::kMaxPlayers> m_remotePeerKeys{};
		uint64_t m_connectAttemptStartMs = 0ull;
		uint8_t m_directConnectSucceededMask = 0u;
		bool m_connectOutcomeRecorded = false;
		DelayPolicyConfig m_delayPolicy{};
		int m_lastMmDefaultDelay = 1;
		float m_lastMeasuredPeerRttMs = 0.0f;
		float m_lastMeasuredPeerJitterMs = 0.0f;
		float m_matchPeakJitterMs = 0.0f;
		float m_lastLiveRttForSummaryMs = 0.0f;
		std::string m_lastLiveRouteForSummary;
		mutable std::atomic<bool> m_everSwitchedToDirect{ false };
		mutable std::atomic<bool> m_summaryLoggedForMatch{ false };
		std::unordered_map<std::string, PeerLinkQualityState> m_peerQualityCacheByKey;
		mutable std::mutex m_asyncMtx;
		std::thread m_asyncConnectThread;
		std::atomic<Rollback::PreMatchConnectState> m_asyncConnectState{ Rollback::PreMatchConnectState::Idle };
		std::atomic<uint64_t> m_asyncConnectStartMs{ 0ull };
		bool m_autoDelayAppliedForMatch = false;
		bool m_userDelayOverridden = false;
		int m_userOverrideDelayFrames = 2;
		Rollback::WiiuNetAdapter m_adapter;
		std::vector<Rollback::WiiuNetAdvanceOp> m_scratchOps;
		GameplayPortReservation* m_portReservation = nullptr;
		uint8_t m_activeSlotMask = 0x03u;
		uint8_t m_gcSlotMask = 0x03u;
		uint32_t m_gcLocalPort = 0u;
		std::string m_remoteName;
		std::string m_remoteCode;
		wiiunet::AppBlob m_pendingLocalAppBlob{};
		std::atomic<GuestMemReadFn> m_guestMemReader{ nullptr };
		std::array<PendingCrossplayChecksum, 256> m_pendingChecksums{};
		std::array<PendingCrossplayChecksum, 256> m_submittedDigests{};
		mutable std::atomic<bool> m_desyncLogged{ false };
		int32_t m_lastSubmittedChecksumFrame = -1;
		int32_t m_burstEndFrame = -1;
		uint32_t m_scratchChecksum = 0u;
		bool m_savedFrame0 = false;
	};

	// ---- Full INetHost adapter for smash4_online::MatchmakingClient (CoreBackendMatchmaking.cpp) ----
	class CoreNetHost final : public smash4_online::INetHost
	{
	public:
		uint64_t monotonic_now_ms() const noexcept override;
		std::array<uint8_t, 32> active_manifest_sha256() const noexcept override;
		bool is_non_vanilla_mod_active() const noexcept override;
		bool configure_handover(const smash4_online::MatchHandoverPlan& plan, std::string* err_out) override;
		bool connect_handover_pre_match(uint64_t timeout_ms) override;
		void disconnect_handover() override;
		bool has_active_handover() const noexcept override;
		bool is_transport_connected() const noexcept override;
		bool is_peer_disconnected() const noexcept override;
		void poll_transport_only() override;
		bool send_setup_action(uint8_t action_kind, uint8_t target_slot,
		                       std::span<const uint8_t> payload, uint32_t match_index) override;
		size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>& out) override;
		void post_json_https_async(smash4_online::HttpPostRequest req,
		                           std::function<void(smash4_online::HttpPostResponse)> cb) override;

		bool m_hasLastPlan = false;
		smash4_online::MatchHandoverPlan m_lastPlan{};
	};

	// ---- Ruleset catalog entry (with full apply metadata) ----
	struct RoomRulesetDefinition
	{
		BrawlOnlineCore::RoomRulesetEntry entry{};
		BrawlOnlineCore::RoomRulesSnapshot rules{};
		BrawlOnlineCore::RoomRulesetSnapshot ruleset{};
		std::string modKey; // "", "smash4", "4xm", or custom mod slug
		std::vector<uint16_t> omegaStages;
		std::vector<std::vector<uint8_t>> linkedStages;
		bool handicap = false;
		uint16_t handicapMaxPercent = 0u;
	};

	// ---- Stage setup state ----
	struct LocalStageSetupState
	{
		bool active = false;
		bool setDone = false;
		int localPort = 0;
		uint8_t bestOf = 3u;
		uint32_t game = 1u;
		uint8_t winnerPrev = 0xFFu;
		uint8_t bans = 1u;
		bool dsr = true;
		smash4_online::stage_strike::StrikeDsrMode dsrMode = smash4_online::stage_strike::StrikeDsrMode::kModified;
		bool anyonePicks = false;
		bool alternateStages = false;
		bool freePickAllStages = false;
		bool isDoubles = false;
		std::vector<uint8_t> omegaStages{ 43u, 31u, 49u };
		std::vector<std::vector<uint8_t>> linkedStages{ { 1u, 48u }, { 2u, 43u, 31u, 49u } };
		std::vector<uint8_t> starters{ 1u, 2u, 30u, 29u, 20u };
		std::vector<uint8_t> counterpicks{ 1u, 2u, 30u, 29u, 20u, 48u, 43u, 31u, 49u };
		std::vector<uint8_t> strikePattern{ 1u, 2u, 1u };
		size_t stepIdx = 0u;
		uint8_t stepRemaining = 0u;
		int currentActor = 0;
		std::vector<uint8_t> struck;
		std::array<std::vector<uint8_t>, 2> wonStages{};
		std::array<uint8_t, 2> lastWonStage{ 0xFFu, 0xFFu };
		std::vector<BrawlOnlineCore::StageSetupAction> actions;
		uint16_t decidedStage = 0xFFFFu;
		std::chrono::steady_clock::time_point stepStartSteady{};
		uint8_t stepTimeoutSeconds = 25u;
		Teams2v2StageStrikePlan teamsPlan{};
		uint16_t syncSeq = 0u;
	};

	// ---- Shared global state (defined in CoreBackendMatchmaking.cpp / MmSocket / Transport / Features) ----
	extern std::atomic<bool> g_active;
	extern std::mutex g_mtx;
	extern std::mutex g_cbMtx;
	extern bool g_initialized;
	extern BrawlOnlineCore::HostCallbacks g_callbacks;

	extern std::filesystem::path g_onlineDir;
	extern std::string g_mmHost;
	extern uint16_t g_mmPort;
	extern bool g_mmHostExplicit;
	extern bool g_mmPortExplicit;
	extern std::string g_accountsUrl;
	extern bool g_accountsUrlExplicit;
	extern std::string g_region;
	extern std::string g_relayHostOverride;
	extern uint16_t g_relayPortOverride;
	extern uint16_t g_maxPingMs;
	extern bool g_relayOnly;
	extern std::array<uint8_t, 32> g_activeManifestSha256;
	extern bool g_activeManifestExplicitlySet;
	extern std::string g_currentScene;
	extern uint8_t g_roomScreen;

	extern CoreNetHost g_netHost;
	extern smash4_online::MatchmakingClient g_mmClient;
	extern MmUdpSocket g_mmSock;
	extern uint16_t g_sharedMmGameplayPort;
	extern GameplayPortReservation g_portRes;
	extern WiiuNetCoreTransport g_transport;

	extern smash4_online::UserIdentity g_userIdentity;
	extern std::filesystem::file_time_type g_userJsonMtime;
	extern bool g_userJsonLoaded;
	extern uint64_t g_lastUserCheckMs;
	extern uint64_t g_clientId;

	extern BrawlOnlineCore::SearchMode g_searchMode;
	extern std::string g_searchConnectCode;
	extern uint8_t g_directMaxPlayers;
	extern bool g_directTeams;
	extern uint8_t g_directTeamId;
	extern std::string g_lastSearchError;
	extern SearchAckWatchdog g_searchAckWatchdog;
	extern uint64_t g_searchAckRebindMsOverride;
	extern uint64_t g_searchAckAbortMsOverride;
	extern uint32_t g_searchAckRebindCount;
	extern bool g_searchAckTimedOut;
	extern smash4_online::MatchQueueMode g_activeSearchQueueMode;
	extern uint8_t g_activeSearchMaxPlayers;
	extern bool g_activeSearchIsDirectRoomJoin;
	extern bool g_directAutoCreatePending;
	extern std::string g_activeDirectCode;
	extern bool g_handoverConsumed;
	extern bool g_hasStoredAssignment;
	extern smash4_online::MatchAssignment g_storedAssignment;
	extern smash4_online::MatchHandoverPlan g_storedHandoverPlan;
	extern bool g_hasStoredHandoverPlan;

	extern BrawlOnlineCore::RoomSnapshot g_room;
	extern std::vector<RoomRulesetDefinition> g_roomRulesetCatalog;
	extern uint32_t g_lastReportedSetGame;
	struct RoomLobbySyncState
	{
		enum class PendingOp : uint8_t
		{
			None = 0,
			Create = 1,
			Join = 2,
		};

		PendingOp pendingOp = PendingOp::None;
		bool localIntendedReady = false;
		uint64_t unconfirmedTxMs = 0u;
		uint64_t readyReconcileTxMs = 0u;

		void Reset() noexcept
		{
			pendingOp = PendingOp::None;
			localIntendedReady = false;
			unconfirmedTxMs = 0u;
			readyReconcileTxMs = 0u;
		}

		void BeginPending(PendingOp op, uint64_t nowMs) noexcept
		{
			pendingOp = op;
			unconfirmedTxMs = nowMs;
		}

		void OnConfirmed() noexcept
		{
			pendingOp = PendingOp::None;
			unconfirmedTxMs = 0u;
		}
	};

	extern bool g_roomMatchStartRequested;
	extern RoomLobbySyncState g_roomLobbySync;
	extern bool g_chatConfigDirty;
	extern uint8_t g_lastRoomPlayerCount;
	extern bool g_ipcAutoStartRoomHost;
	extern uint8_t g_ipcExpectedMinPlayers;
	extern uint64_t g_roomCreatedAtMs;
	extern uint64_t g_lastRoomStartTryMs;
	extern bool g_hasRoomRosterSnapshot;
	extern std::string g_lastRoomRosterCode;
	extern bool g_roomReplyCountNewerThanRoster;
	extern uint64_t g_lastRoomRosterCatchupReqMs;
	extern uint8_t g_hostDesiredRoomMaxPlayers;
	extern uint8_t g_hostDesiredRoomMaxRetries;
	extern uint64_t g_lastNotEnoughPlayersLogMs;
	extern uint64_t g_ipcPollCounter;
	extern uint64_t g_lastIpcPollMs;
	extern uint64_t g_lastStatusWriteMs;
	extern std::string g_lastIpcReqId;
	extern std::string g_lastIpcStatus;
	extern std::string g_lastIpcMsg;
	extern std::string g_lastDelayIpcReqId;
	extern OfflineDelayPolicyConfig g_offlineDelayPolicy;
	extern std::optional<int> g_lastOnlineDelayFrames;
	extern OfflineDelayChangedFn g_offlineDelayChangedCb;

	extern LocalStageSetupState g_stage;
	extern uint64_t g_chatSerial;
	extern uint64_t g_nextChatMsgId;
	extern uint64_t g_chatLastMessageMs;
	extern std::vector<BrawlOnlineCore::ChatMessageView> g_chatLines;
	extern bool g_qcOnCss;
	extern std::vector<std::string> g_qcPhrases;
	extern bool g_rankedSetOver;
	extern std::string g_rankedEndNotice;
	extern std::string g_rankedMatchId;
	extern int g_rankedLocalSlot;
	extern bool g_rankedEnteredStageSelect;
	extern BrawlOnlineCore::RankedRankInfo g_rankedRankInfo;

	extern smash4_online::ReplayRecorder g_replayRecorder;
	extern bool g_replayRecording;
	extern std::string g_lastReplayPath;
	extern uint32_t g_replayFramesRecorded;
	extern std::string g_replayMatchId;
	extern uint32_t g_replayGameNum;

	// ---- Cross-TU internal helpers (all require g_mtx held) ----
	std::string ToUpperAscii(std::string_view raw);
	void ParseUserJsonFileLocked(bool force);

	// Resolve game-status.json room.players count cleanly without upward-only max clamping:
	// - When an authoritative RoomRoster snapshot is active, trust occupiedSlots directly
	//   (unless a strictly newer RoomReply already reported a lower count before delayed RoomRoster arrives).
	// - Without an authoritative RoomRoster snapshot, trust mmCurrentPlayers (>0) when in room.
	inline constexpr uint8_t ResolveRoomStatusPlayerCount(
		bool hasAuthoritativeRoster,
		uint8_t occupiedSlots,
		bool mmInRoom,
		uint8_t mmCurrentPlayers,
		bool replyCountNewerThanRoster,
		uint8_t maxPlayers) noexcept
	{
		uint8_t curPlayers = occupiedSlots;
		if (hasAuthoritativeRoster)
		{
			if (replyCountNewerThanRoster && mmInRoom && mmCurrentPlayers > 0u && mmCurrentPlayers < curPlayers)
				curPlayers = mmCurrentPlayers;
		}
		else if (mmInRoom && mmCurrentPlayers > 0u)
		{
			curPlayers = mmCurrentPlayers;
		}
		const uint8_t clampedMax = (maxPlayers < 2u) ? 2u : maxPlayers;
		if (curPlayers == 0u)
			curPlayers = 1u;
		if (curPlayers > clampedMax)
			curPlayers = clampedMax;
		return curPlayers;
	}
	void ConfigureMmClientLocked();
	void FlushAndPumpMmLocked();
	BrawlOnlineCore::MatchHandover BuildBrawlHandoverFromAssignmentLocked(const smash4_online::MatchAssignment& ma);
	void InitRoomSlotsLocked(uint8_t maxPlayers, bool isHost, const std::string& code);
	std::string ActiveModRulesetKeyLocked();
	void RefreshRoomRulesetCatalogLocked();
	bool ApplyRoomRulesetCodeLocked(const std::string& code);
	bool ApplyRulesetJsonLocked(const std::string& jsonText);
	void BroadcastRoomRulesS4rrLocked();

	void WriteGameStatusLocked(bool force);
	void PollJoinRoomIpcLocked(bool force);
	void PollInputDelayIpcLocked(bool force);
	OfflineDelayRuntimeState CurrentOfflineDelayRuntimeLocked() noexcept;
	void NotifyOfflineDelayPolicyChangedLocked(OfflineDelayChangedFn& cbOut,
	                                           OfflineDelayPolicyConfig& offlineOut,
	                                           DelayPolicyConfig& onlineOut,
	                                           std::optional<int>& lastOnlineOut) noexcept;

	void RebuildStageStepLocked();
	BrawlOnlineCore::StageSetupView BuildStageViewLocked();
	void StageSetupOnGameResultLocked(uint8_t winnerPort, uint16_t stageId);
	void SpectatePumpOnceLocked(uint64_t nowUs);
	// Precondition: caller holds Detail::g_mtx.
	void OnPeerChatDisabledSignalLocked(int slot, const std::string& peerName, bool disabled);
	void ResetFeatureStateLocked();
	smash4_online::OfficialModeRulesetEntry GetOfficialModeRulesetLocked(
		std::string_view gameSlug,
		smash4_online::OfficialPlayMode mode);
	void MaybeRefreshOfficialRulesetsForRevLocked(uint32_t serverRev);
	void EnqueueHttpRequestAsync(std::string method,
	                             std::string url,
	                             std::string bodyJson,
	                             std::vector<std::pair<std::string, std::string>> headers,
	                             std::function<void(smash4_online::HttpPostResponse)> cb,
	                             uint32_t timeoutMs = 5000u);
	void StopHttpWorker() noexcept;
} // namespace ForGloryOnline::CoreBackend::Detail
