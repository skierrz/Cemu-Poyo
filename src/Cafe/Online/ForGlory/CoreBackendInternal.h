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
#include "smash4_online/room_rotation.h"
#include "smash4_online/search_games.h"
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
	inline constexpr const char* kDefaultRegion = "auto";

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
	                             uint16_t packedClientVersion,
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
	inline constexpr uint8_t kMmMsgRoomRules = smash4_online::kMmMsgRoomRules; // 0x28u
	inline constexpr uint8_t kMmFighterNone = 0xFFu;
	inline constexpr size_t kMmConnectCodeWireMax = 12u;
	inline constexpr size_t kMmRoomRosterFixedBodyBytes = smash4_online::kMmRoomCodeMax + 1u + 1u + 4u; // 14B
	inline constexpr size_t kMmRoomRosterEntryBytes = 5u + kMmConnectCodeWireMax + smash4_online::kMmPlayerTagMax; // 41B
	inline constexpr size_t kMmRoomRosterMaxWireBytes =
		smash4_online::kMmHeaderBytes + kMmRoomRosterFixedBodyBytes +
		static_cast<size_t>(wiiunet::kMaxPlayers) * kMmRoomRosterEntryBytes; // 354B
	inline constexpr size_t kMmRoomRosterExtMaxWireBytes =
		kMmRoomRosterMaxWireBytes + smash4_online::kRoomRosterRotationExtBytes; // 370B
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
	inline constexpr uint8_t kMmRosterFlagWatching = smash4_online::kMmRosterFlagWatching;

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
		bool hasRotationExt = false;
		smash4_online::RoomRosterRotationExt rotationExt{};
	};

	struct RoomMemberStatePacket
	{
		uint64_t clientId = 0ull;
		std::string roomCode;
		uint8_t flags = 0u;
		uint8_t fighterId = kMmFighterNone;
		uint8_t costumeId = 0u;
		uint8_t teamId = smash4_online::kMatchNoTeam;
		bool hasAccount = false;
		std::array<uint8_t, smash4_online::kAccountUidBytes> uid{};
		std::string playKey;
		bool hasExt = false;
		smash4_online::RoomMemberStateExt ext{};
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
	                           std::vector<uint8_t>& out,
	                           const smash4_online::RoomMemberStateExt* ext = nullptr) noexcept;

	bool DecodeRoomMemberState(const uint8_t* data, size_t len, RoomMemberStatePacket& out) noexcept;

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
		void SetPreferredManualPort(uint16_t port) noexcept { m_preferredManualPort = port; }
		uint16_t PreferredManualPort() const noexcept { return m_preferredManualPort; }
		bool LastBindFellBackFromManualPort() const noexcept { return m_lastBindFellBack; }
		int LastManualBindError() const noexcept { return m_lastManualBindError; }
		bool EnsureOpen();
		bool EnsureOpenWithLocalPort(uint16_t preferredLocalPort);
		void Close() noexcept;
		bool SendDatagram(const uint8_t* data, size_t len) noexcept;
		// Fire-and-forget UDP send to the configured MM endpoint that reuses m_sock when open
		// and otherwise uses an ephemeral socket so gameplay's shared UDP port is never disturbed.
		bool SendFireAndForgetToConfiguredPeer(const uint8_t* data, size_t len) noexcept;
		// Pre-close IP_TTL=2 router pinhole opener (BrawlOnline #325/#739): fires from m_sock
		// before TakeCompletedMatch() closes it so local NAT opens toward WAN peers first.
		bool SendTtlRouterOpener(uint32_t dstIpv4Be, uint16_t dstPort, int ttl = wiiunet::kRouterOpenerTtl) noexcept;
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
		uint16_t m_preferredManualPort = 0u;
		bool m_lastBindFellBack = false;
		int m_lastManualBindError = 0;
		uint32_t m_localIpv4Be = 0u;
		std::atomic<uint64_t> m_txCount{ 0u };
		std::atomic<uint64_t> m_rxCount{ 0u };
	};

	class GameplayPortReservation
	{
	public:
		GameplayPortReservation() = default;
		~GameplayPortReservation();

		uint16_t EnsureReserved(uint16_t preferredPort = 0u) noexcept;
		uint16_t ReleaseForBind() noexcept;
		void Release() noexcept;
		uint16_t Port() const noexcept { return m_port; }
		bool LastBindFellBackFromManualPort() const noexcept { return m_fellBackToEphemeral; }

	private:
		wiiunet::udp::UdpSock m_sock = wiiunet::udp::kBadSock;
		uint16_t m_port = 0u;
		bool m_fellBackToEphemeral = false;
	};

	// Resolves the active local physical WUP-028 GameCube port (0..7 across Adapter #0/#1).
	// Must be lock-free and safe to invoke from USB/rollback threads.
	using LocalGcPortResolverFn = uint32_t (*)() noexcept;

	inline constexpr uint32_t kMaxLocalGcPortIndex = 7u;

	// Deterministic resolution for the local physical WUP-028 GameCube port (0..7):
	// 1. Explicit env override (CEMU_NET_GC_PORT=0..7) wins when >= 0.
	// 2. When local source is GameCube: prefer activeLocalGcPort (0..7) if it is physically
	//    connected or no physical ports are reported (virtual/headless tests); if that port
	//    disconnected while another physical port 0..7 is connected, fall back to the lowest
	//    connected physical port.
	// 3. When local source is non-GC (VPAD/KPAD): prefer lowest connected physical port
	//    if any, otherwise fallbackCachedPort (0..7).
	inline constexpr uint32_t ResolveEffectiveLocalGcPort(
		int envOverridePort,
		bool activeSourceIsGc,
		uint32_t activeLocalGcPort,
		uint8_t connectedPhysicalPortMask,
		uint32_t fallbackCachedPort = 0u) noexcept
	{
		if (envOverridePort >= 0)
			return static_cast<uint32_t>(envOverridePort <= static_cast<int>(kMaxLocalGcPortIndex)
				? envOverridePort
				: static_cast<int>(kMaxLocalGcPortIndex));
		const auto firstConnected = [](uint8_t mask) noexcept -> uint32_t {
			for (uint32_t p = 0u; p <= kMaxLocalGcPortIndex; ++p)
			{
				if ((mask & static_cast<uint8_t>(1u << p)) != 0u)
					return p;
			}
			return 0u;
		};
		if (activeSourceIsGc)
		{
			const uint32_t want = activeLocalGcPort & kMaxLocalGcPortIndex;
			if (connectedPhysicalPortMask == 0u ||
			    (connectedPhysicalPortMask & static_cast<uint8_t>(1u << want)) != 0u)
			{
				return want;
			}
			return firstConnected(connectedPhysicalPortMask);
		}
		if (connectedPhysicalPortMask != 0u)
			return firstConnected(connectedPhysicalPortMask);
		return fallbackCachedPort & kMaxLocalGcPortIndex;
	}

	// Resolves local ctrl/GC slot membership across 4Glory vs non-4Glory sessions:
	// - In 4Glory crossplay mode (Smash4CrossplayHpad), every human slot uses canonical HPAD
	//   (padSlot = 9 + slot, gcSlotMask bit set) so S4SK and 8-byte wire format match 0.3.19
	//   and 4glory-jit while mapped VPAD/KPAD/Delfinovin inputs project cleanly to HPAD.
	// - In non-4Glory mode, only set ctrl=1 when local source is GameCube (2) AND a physical
	//   WUP-028 or virtual GC device is actually connected (never for VPAD/KPAD/dead WUP-028).
	inline constexpr bool ResolveNonForGloryLocalIsGc(
		bool isForGloryMode,
		uint8_t activeLocalSource,
		bool hasPhysicalGcPort,
		bool hasVirtualGcDevice) noexcept
	{
		if (isForGloryMode)
			return true;
		return (activeLocalSource == 2u) && (hasPhysicalGcPort || hasVirtualGcDevice);
	}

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
		                       std::string* errOut,
		                       const std::array<uint8_t, 8>* slotPadTypes = nullptr);

		bool ConfigureFromHandover(const BrawlOnlineCore::MatchHandover& ho,
		                           const std::array<uint8_t, 32>& manifestSha256,
		                           uint8_t gcSlotMask,
		                           GameplayPortReservation* portRes,
		                           std::string* errOut,
		                           const std::array<uint8_t, 8>* slotPadTypes = nullptr);

		bool ConnectPreMatch(uint64_t timeoutMs);
		void DisconnectHandover(bool sendDisconnectBurst = true) noexcept;
		void NoteMeasuredPeerRttMs(const std::string& peerKey, float rttMs) noexcept;
		void SetLocalAppBlob(const uint8_t* data, size_t len) noexcept;
		bool GetPeerAppBlob(int slot, std::vector<uint8_t>& out) const noexcept;
		void SetGuestMemReader(GuestMemReadFn reader) noexcept;
		void SetLocalGcPortResolver(LocalGcPortResolverFn resolver) noexcept;
		void SetLocalGcPort(uint32_t port) noexcept;
		bool ResetForNextMatch(uint32_t nextMatchIndex,
		                       uint64_t nextMatchSeed,
		                       bool isSaltyRunback,
		                       const std::array<uint8_t, 8>* nextSlotPadTypes = nullptr,
		                       std::optional<uint8_t> nextGcSlotMask = std::nullopt);
		std::array<uint8_t, 8> ConfiguredSlotPadTypes() const noexcept;
		uint8_t ConfiguredGcSlotMask() const noexcept;
		bool SendSetupAction(uint8_t actionKind, uint8_t targetSlot, std::span<const uint8_t> payload, uint32_t matchIndex);
		size_t DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out);
		// Precondition: caller already holds Detail::g_mtx (never re-acquires Detail::g_mtx).
		size_t DrainSetupActionsLocked(std::vector<smash4_online::ReceivedSetupAction>& out);
		uint16_t BoundPort() const noexcept;
		bool LastMatchSucceededOnDirect() const noexcept;
		Rollback::WiiuNetConfig LastConfiguredConfigForTest() const noexcept;
		Rollback::CachedSessionFrames SessionFrameSnapshot() const noexcept { return m_adapter.SessionFrameSnapshot(); }
		int32_t PendingRollbackTargetFrame() const noexcept { return m_adapter.PendingRollbackTargetFrame(); }
		int32_t LastSubmittedChecksumFrameForTest() const noexcept { return m_lastSubmittedChecksumFrame; }
		void FlushConfirmedChecksumsForTest(int32_t maxSafeFrame, uint64_t nowUs) noexcept { FlushConfirmedChecksums(maxSafeFrame, nowUs); }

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
		void SetGcLocalPort(uint32_t port) noexcept override;
		int InputDelay() const override;
		void SetInputDelay(int delay) override;
		int32_t CurrentFrame() const override;
		int32_t ConfirmedFrame() const override;
		uint64_t SessionRtc() const override;
		bool StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs) override;
		bool StartPreMatchAsync(uint64_t timeoutMs) override;
		Rollback::PreMatchConnectState PollPreMatchAsync(uint64_t* elapsedMsOut = nullptr) const override;
		void CancelPreMatchAsync(bool sendDisconnectBurst = true) noexcept override;
		void StopSession(bool preserveTransport, bool sendDisconnectBurst = true) override;
		void PollNetwork() override;
		bool StepSession(
			const Rollback::PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<Rollback::GekkoAdvanceOp>& outOps) override;
		bool TryFlushPrepaidRollback(
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<Rollback::GekkoAdvanceOp>& outOps) override;
		void PaceAndSampleSubframe(uint64_t nextInputFrame,
		                           const std::function<Rollback::PadInput(double phase)>& sampleLocal) override;
		bool OnHardwareGcReport(uint32_t adapterIndex, uint32_t port,
		                        const GameCube::PadStatus& status,
		                        GameCube::Clock::time_point timestamp) noexcept override;
		bool OnMappedSubframeReport(const Rollback::PadInput& sampled,
		                            GameCube::Clock::time_point timestamp) noexcept override;
		bool IsPrepaidRollbackPending() const noexcept override;
		bool HasPendingPrepaidLiveWait() const noexcept override;
		int64_t LastPaceThrottleSlackNs() const noexcept override;
		void NoteNonPrepaidRollbackLiveStart() noexcept override;
		bool ShouldCaptureDeferredLocalInputNow(uint64_t* outTargetFrame = nullptr) const noexcept override;
		bool CaptureDeferredLocalInput(const Rollback::PadInput& input) noexcept override;
		bool TakeDeferredLocalInput(uint64_t expectedFrame, Rollback::PadInput& outInput, uint64_t* outCapturedDueUs = nullptr) noexcept override;
		void OnFrameChecksum(int32_t frame, uint64_t ramHash, uint32_t gameplayCrc) override;
		Rollback::NetHudMetrics BuildNetHudMetrics() const override;
		Rollback::NetStats Stats() const override;
		void LogSummary() const override;
		void RequestStop() noexcept override;
		size_t SendDisconnectBurstOnly(uint32_t burstCount = 3u) noexcept override;
		void SetPostMatchStallTimeoutUs(uint64_t timeoutUs) noexcept override;
		size_t FlushMatchEndInputTail(uint32_t tailFrames = 8u) noexcept override;
		bool CaptureDesyncSnapshot(int32_t targetFrame, TransportDesyncSnapshot& out) const noexcept;
		bool CaptureSlowPeerTelemetry(Rollback::WiiuNetSlowPeerTelemetry& out) const noexcept;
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
		void StopAsyncConnectForReconfigure() noexcept;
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
		float m_matchSteadyJitterMs = 0.0f;
		uint32_t m_healthyMatchSamples = 0u;
		bool m_matchQualityRecordedForMatch = false;
		float m_lastLiveRttForSummaryMs = 0.0f;
		std::string m_lastLiveRouteForSummary;
		uint64_t m_matchBaselineRelayRxPackets = 0u;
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
		mutable std::atomic<uint32_t> m_gcLocalPort{ 0u };
		std::atomic<LocalGcPortResolverFn> m_localGcPortResolver{ nullptr };
		std::atomic<int> m_envGcPortOverride{ -1 };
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
		bool hasExplicitHandicap = false;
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
		int bayoClausePickerSide = -1; // Supernova Bayo Clause: 0 or 1 when active, -1 otherwise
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
		// Matches smash4_online::stage_strike::kDefaultTurnTimerMs (30s SSOT).
		uint8_t stepTimeoutSeconds = 30u;
		Teams2v2StageStrikePlan teamsPlan{};
		uint16_t syncSeq = 0u;
	};

	// ---- Shared global state (defined in CoreBackendMatchmaking.cpp / MmSocket / Transport / Features) ----
	extern std::atomic<bool> g_active;
	extern std::mutex g_mtx;
	extern std::mutex g_cbMtx;
	extern bool g_initialized;
	extern bool g_offlineOnlyLaunch;
	extern bool g_trainingModpackLaunch;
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
	extern bool g_directOnly;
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
		bool serverConfirmedReady = false;
		bool ipv6RefreshQueued = false;
		bool lastSentWatching = false;
		uint8_t lastSentMaxPlayers = 0u;
		uint64_t unconfirmedTxMs = 0u;
		uint64_t unconfirmedSinceMs = 0u;
		uint64_t readyReconcileTxMs = 0u;

		void Reset() noexcept
		{
			pendingOp = PendingOp::None;
			localIntendedReady = false;
			serverConfirmedReady = false;
			ipv6RefreshQueued = false;
			lastSentWatching = false;
			lastSentMaxPlayers = 0u;
			unconfirmedTxMs = 0u;
			unconfirmedSinceMs = 0u;
			readyReconcileTxMs = 0u;
		}

		void BeginPending(PendingOp op, uint64_t nowMs) noexcept
		{
			pendingOp = op;
			unconfirmedTxMs = nowMs;
			unconfirmedSinceMs = nowMs;
		}

		void OnConfirmed() noexcept
		{
			pendingOp = PendingOp::None;
			unconfirmedTxMs = 0u;
			unconfirmedSinceMs = 0u;
		}

		// Explicit retry-op resolution so PendingOp::None NEVER silently falls through to RoomJoin
		// when a host's initial RoomCreate UDP datagram is dropped (#554).
		static constexpr PendingOp ResolveRetryOp(PendingOp op, bool isHost) noexcept
		{
			switch (op)
			{
			case PendingOp::Create:
				return PendingOp::Create;
			case PendingOp::Join:
				return PendingOp::Join;
			case PendingOp::None:
			default:
				return isHost ? PendingOp::Create : PendingOp::Join;
			}
		}
	};

	// BrawlOnline-parity client room auto-rejoin state machine:
	// Persists `rejoinRoomCode` while confirmed in a room (cleared on explicit RoomLeave,
	// Kick, RoomClosed, CancelSearch, Shutdown, or account change). On transient mm heartbeat
	// silence (e.g. 4glory-mm deploy/restart or brief WiFi drop) or failed post-match room-back,
	// retries RoomJoin with 1s -> BACKOFF_ROOM (2s) capped backoff within the server's 60s grace window.
	struct RoomRejoinState
	{
		static constexpr uint64_t kDefaultLivenessProbeAfterMs = 8'000ull;
		static constexpr uint64_t kDefaultLivenessProbeRetryMs = 3'000ull;
		static constexpr uint64_t kDefaultHeartbeatTimeoutMs = 15'000ull;
		static constexpr uint64_t kDefaultPendingJoinTimeoutMs = 5'000ull;
		static constexpr uint64_t kDefaultGraceWindowMs = 60'000ull;
		static constexpr uint64_t kDefaultBackoffBaseMs = 1'000ull;
		static constexpr uint64_t kDefaultBackoffRoomMaxMs = 2'000ull;
		static constexpr uint64_t kDefaultBackoffMaxMs = kDefaultBackoffRoomMaxMs;

		enum class LivenessAction : uint8_t
		{
			None = 0,
			SendProbe = 1,
			BeginRejoin = 2,
		};

		enum class RejoinAction : uint8_t
		{
			None = 0,
			Join = 1,
			RebindAndJoin = 2,
			GraceExpired = 3,
		};

		std::string rejoinRoomCode;
		uint64_t lastServerRxMs = 0u;
		uint64_t lastProbeTxMs = 0u;
		bool rejoining = false;
		uint32_t attempts = 0u;
		uint64_t nextAttemptMs = 0u;
		uint64_t graceDeadlineMs = 0u;

		uint64_t probeAfterMs = kDefaultLivenessProbeAfterMs;
		uint64_t probeRetryMs = kDefaultLivenessProbeRetryMs;
		uint64_t heartbeatTimeoutMs = kDefaultHeartbeatTimeoutMs;
		uint64_t pendingJoinTimeoutMs = kDefaultPendingJoinTimeoutMs;
		uint64_t graceWindowMs = kDefaultGraceWindowMs;
		uint64_t backoffBaseMs = kDefaultBackoffBaseMs;
		uint64_t backoffMaxMs = kDefaultBackoffMaxMs;

		static constexpr uint64_t ComputeBackoffDelayMs(
			uint32_t attempt,
			uint64_t baseMs = kDefaultBackoffBaseMs,
			uint64_t maxMs = kDefaultBackoffMaxMs) noexcept
		{
			const uint32_t shift = (attempt > 5u) ? 5u : attempt;
			const uint64_t scaled = baseMs << shift;
			return (scaled > maxMs) ? maxMs : scaled;
		}

		bool IsArmed() const noexcept { return !rejoinRoomCode.empty(); }

		bool IsArmedFor(std::string_view code) const noexcept
		{
			return !rejoinRoomCode.empty() && rejoinRoomCode == code;
		}

		void OnConfirmedRoomActivity(std::string_view code, uint64_t nowMs)
		{
			if (!code.empty())
				rejoinRoomCode.assign(code.data(), code.size());
			lastServerRxMs = nowMs;
			lastProbeTxMs = 0u;
			rejoining = false;
			attempts = 0u;
			nextAttemptMs = 0u;
			graceDeadlineMs = 0u;
		}

		void OnMatchEntered() noexcept
		{
			// Keep rejoinRoomCode armed across gameplay while suspending lobby liveness probes.
			lastServerRxMs = 0u;
			lastProbeTxMs = 0u;
			rejoining = false;
			attempts = 0u;
			nextAttemptMs = 0u;
			graceDeadlineMs = 0u;
		}

		void Clear() noexcept
		{
			rejoinRoomCode.clear();
			lastServerRxMs = 0u;
			lastProbeTxMs = 0u;
			rejoining = false;
			attempts = 0u;
			nextAttemptMs = 0u;
			graceDeadlineMs = 0u;
		}

		bool BeginRejoin(uint64_t nowMs) noexcept
		{
			if (rejoinRoomCode.empty())
				return false;
			if (rejoining)
				return true;
			rejoining = true;
			attempts = 0u;
			nextAttemptMs = nowMs;
			graceDeadlineMs = nowMs + graceWindowMs;
			lastProbeTxMs = 0u;
			return true;
		}

		// Re-arms and begins bounded BACKOFF_ROOM (2s) retry after a match returns to the room
		// CSS ("room-back") if the initial RoomJoin packet could not be sent or went unconfirmed.
		bool BeginRoomBackRetry(std::string_view code, uint64_t nowMs)
		{
			if (code.empty())
				return false;
			if (!IsArmedFor(code))
				rejoinRoomCode.assign(code.data(), code.size());
			return BeginRejoin(nowMs);
		}

		LivenessAction TickLobbyLiveness(uint64_t nowMs) noexcept
		{
			if (rejoinRoomCode.empty() || rejoining || lastServerRxMs == 0u || nowMs < lastServerRxMs)
				return LivenessAction::None;
			const uint64_t silentMs = nowMs - lastServerRxMs;
			if (silentMs >= heartbeatTimeoutMs)
			{
				(void)BeginRejoin(nowMs);
				return LivenessAction::BeginRejoin;
			}
			if (silentMs >= probeAfterMs)
			{
				if (lastProbeTxMs == 0u || (nowMs >= lastProbeTxMs && (nowMs - lastProbeTxMs) >= probeRetryMs))
				{
					lastProbeTxMs = nowMs;
					return LivenessAction::SendProbe;
				}
			}
			return LivenessAction::None;
		}

		RejoinAction TickRejoinAttempt(uint64_t nowMs) noexcept
		{
			if (!rejoining || rejoinRoomCode.empty())
				return RejoinAction::None;
			if (nowMs >= graceDeadlineMs)
			{
				Clear();
				return RejoinAction::GraceExpired;
			}
			if (nowMs < nextAttemptMs)
				return RejoinAction::None;
			const bool rebind = (attempts >= 1u);
			const uint64_t delayMs = ComputeBackoffDelayMs(attempts, backoffBaseMs, backoffMaxMs);
			++attempts;
			const uint64_t nextCandidate = nowMs + delayMs;
			nextAttemptMs = (nextCandidate > graceDeadlineMs) ? graceDeadlineMs : nextCandidate;
			return rebind ? RejoinAction::RebindAndJoin : RejoinAction::Join;
		}
	};

	struct MatchmakingTimingState
	{
		uint64_t lastRouterOpenerUs = 0u;
		uint64_t lastRelaysFetchMs = 0u;
		std::atomic<uint64_t> lastRouterOpenerUsAtomic{ 0u };

		void SetLastRouterOpenerUsLocked(uint64_t us) noexcept
		{
			lastRouterOpenerUs = us;
			lastRouterOpenerUsAtomic.store(us, std::memory_order_release);
		}

		void ClearLastRouterOpenerUsLocked() noexcept
		{
			SetLastRouterOpenerUsLocked(0u);
		}

		uint64_t SnapshotLastRouterOpenerUs() const noexcept
		{
			return lastRouterOpenerUsAtomic.load(std::memory_order_acquire);
		}

		void ResetLocked() noexcept
		{
			ClearLastRouterOpenerUsLocked();
			lastRelaysFetchMs = 0u;
		}
	};

	extern MatchmakingTimingState g_mmTimingState;
	extern std::vector<wiiunet::RelayRegionEndpoint> g_knownRelays;
	extern bool g_relaysFetchInFlight;
	extern std::string g_netplayNetworkCidr;
	extern uint16_t g_manualPort;

	extern bool g_roomMatchStartRequested;
	extern RoomLobbySyncState g_roomLobbySync;
	extern RoomRejoinState g_roomRejoin;
	extern bool g_chatConfigDirty;
	extern uint8_t g_lastRoomPlayerCount;
	extern bool g_ipcAutoStartRoomHost;
	extern uint8_t g_ipcExpectedMinPlayers;
	extern uint64_t g_roomCreatedAtMs;
	extern uint64_t g_lastRoomStartTryMs;
	extern bool g_hasRoomRosterSnapshot;
	extern uint32_t g_lastRoomRosterSeq;
	extern std::string g_lastRoomRosterCode;
	extern int g_roomRosterMatchedLocalSlot;
	extern bool g_roomOptimisticSlotMutationPending;
	extern bool g_roomReplyCountNewerThanRoster;
	extern uint64_t g_lastRoomRosterCatchupReqMs;
	extern uint8_t g_hostDesiredRoomMaxPlayers;
	extern uint8_t g_hostDesiredRoomMaxRetries;
	extern uint8_t g_hostPreTeamsRoomMaxPlayers;
	extern uint64_t g_lastNotEnoughPlayersLogMs;
	extern uint64_t g_ipcPollCounter;
	extern uint64_t g_lastIpcPollMs;
	extern uint64_t g_lastStatusWriteMs;
	extern std::string g_lastIpcReqId;
	extern std::string g_lastIpcStatus;
	extern std::string g_lastIpcMsg;
	extern std::string g_lastDelayIpcReqId;
	extern std::string g_lastMusicOffIpcReqId;
	extern std::string g_lastChatAutoCloseIpcReqId;
	extern std::string g_lastClipHotkeyIpcReqId;
	extern smash4_online::ClipHotkeyConfig g_clipHotkeyConfig;
	extern ClipSavedToastFn g_clipSavedToastCb;
	extern bool g_requestUpdateLatched;
	extern std::string g_requestUpdateVersion;
	extern bool g_seenLauncherIpcThisRun;
	extern std::optional<bool> g_launcherModeTestOverride;
	extern std::string g_serverMinOnlineVersion;
	extern std::string g_serverLatestVersion;
	extern std::string g_mmRequiredUpdateVersion;
	extern bool g_serverMaintenanceActive;
	extern std::string g_serverMaintenanceMessage;
	extern std::string g_serverMaintenanceEta;
	extern bool g_mmMaintenanceActive;
	extern std::string g_mmMaintenanceEta;
	struct ServerStatusPollClock
	{
		uint64_t fetchedMs = 0u;
	};
	extern bool g_serverStatusFetchInFlight;
	extern ServerStatusPollClock g_serverStatusPollClock;
	extern std::function<void()> g_cleanCloseCallback;
	extern std::function<GcAdapterPollStatsSnapshot()> g_gcAdapterPollStatsProvider;
	struct WindowFocusIpcState
	{
		std::function<bool()> provider;
		std::atomic<bool> reportedFocused{ false };
		std::atomic<bool> hasReported{ false };
		std::atomic<bool> flushPending{ false };
		bool hasWritten = false;
		bool writtenFocused = false;
	};
	extern WindowFocusIpcState g_windowFocusIpc;
	extern OfflineDelayPolicyConfig g_offlineDelayPolicy;
	extern std::optional<int> g_lastOnlineDelayFrames;
	extern OfflineDelayChangedFn g_offlineDelayChangedCb;
	extern MuteMusicChangedFn g_muteMusicChangedCb;
	extern ChatAutoCloseChangedFn g_chatAutoCloseChangedCb;
	extern InputDisplayChangedFn g_inputDisplayChangedCb;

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
	extern std::string g_lastPendingRankedMatchId;
	extern uint64_t g_rankedResultPollGen;
	extern uint64_t g_rankedResultPollToken;
	extern bool g_rankedResultSettledThisGen;
	extern bool g_rankedResultPollActive;
	extern std::string g_rankedResultPollMatchId;
	extern uint64_t g_rankedResultPollActiveGen;
	extern uint64_t g_rankedResultLastFetchMs;
	extern uint64_t g_rankedProfileRefreshInFlightGen;
	extern uint64_t g_rankedProfileLastFetchMs;
	extern int g_rankedLocalSlot;
	extern bool g_rankedEnteredStageSelect;
	extern bool g_rankedGame1Live;
	extern std::atomic<bool> g_rankedGame1LiveAtomic;
	extern uint32_t g_rankedGamesCompleted;
	extern uint64_t g_rankedStartedAtMs;
	extern bool g_rankedAbortReported;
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
	bool EnqueueRankedWindowCloseLeaveIfActiveLocked();

	inline bool HasActiveUnfinishedRankedSetLocked() noexcept
	{
		return !g_rankedMatchId.empty() && !g_rankedSetOver && !g_rankedAbortReported;
	}

	// Matches every terminal Ranked match status returned by accounts/common ranked.rs
	// ("COMPLETE", "TERMINATED", "ABANDONED", "ORPHANED", "ERROR") plus legacy aliases.
	inline constexpr bool IsTerminalRankedReportStatus(std::string_view status) noexcept
	{
		return status == "COMPLETE" ||
		       status == "TERMINATED" ||
		       status == "ABANDONED" ||
		       status == "ORPHANED" ||
		       status == "ERROR" ||
		       status == "SETTLED" ||
		       status == "EXPIRED" ||
		       status == "DISPUTED";
	}

	void HandleRankedReportResponse(const std::string& baseUrl,
	                                const std::string& matchId,
	                                const std::string& uid,
	                                const std::string& playKey,
	                                const std::vector<std::pair<std::string, std::string>>& getHeaders,
	                                const smash4_online::HttpPostResponse& resp,
	                                uint64_t expectedPollGen = 0u,
	                                bool isLeaveReport = false,
	                                bool isPingDeclined = false);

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
	void PrepareNatAndIpv6ForMmLocked(uint32_t headstartMs);
	void ConfigureMmClientLocked();
	void FlushAndPumpMmLocked();
	bool SendIdempotentQueueIpv6RefreshLocked();
	// Unlocked async GET /v1/relays refresher (called outside g_mtx to satisfy G8.9 lock discipline).
	void RefreshKnownRelaysAsync();
	// Pure helper building ordered backup relays excluding the active primary relay.
	// Prioritizes MatchFound warm-standby endpoints, then same-region standby entries,
	// then same-region alternates, then other-region fallbacks.
	bool ParseRelaysJsonString(
		std::string_view jsonText,
		std::vector<wiiunet::RelayRegionEndpoint>& out);
	std::vector<wiiunet::RelayRegionEndpoint> BuildBackupRelaysList(
		const std::vector<wiiunet::RelayRegionEndpoint>& known,
		std::string_view primaryHost,
		uint16_t primaryPort,
		size_t maxBackups = 2u,
		std::string_view primaryRegion = {},
		const std::vector<wiiunet::RelayRegionEndpoint>& matchBackups = {});
	// Deterministically populates per-slot direct P2P ConnectTokens from MatchFound/Handover
	// fields (BrawlOnline #109 multi-IP CGNAT & 3P/4P same-NAT isolation).
	void PopulatePeerConnectTokens(uint32_t matchId,
	                               uint64_t matchConnectToken,
	                               int localSlot,
	                               int numPlayers,
	                               uint32_t selfExtIpv4Be,
	                               uint16_t selfExtPort,
	                               const std::vector<wiiunet::RelayPeerTarget>& peers,
	                               std::array<uint64_t, wiiunet::kMaxPlayers>& outTokens) noexcept;
	// Thread-safe snapshot of known relays / netplayNetwork / pre-opened router timestamp
	// (safe to call from Smash4PeerTransport or WiiuNetCoreTransport without inverting locks).
	std::vector<wiiunet::RelayRegionEndpoint> SnapshotKnownRelays();
	std::string SnapshotNetplayNetworkCidr();
	uint32_t SnapshotInternetLocalIpv4Be() noexcept;
	uint64_t SnapshotLastRouterOpenerUs() noexcept;

	struct ParsedRelayPolicySetting
	{
		bool relayOnly = false;
		bool directOnly = false;
	};
	ParsedRelayPolicySetting ParseRelayPolicySetting(const char* rawPolicyEnv, bool relayOnlyEnv) noexcept;

	// Pure pre-match RelayClient configuration builder shared by Smash4PeerTransport and unit tests.
	wiiunet::RelayConfig BuildPreMatchRelayConfig(const BrawlOnlineCore::MatchHandover& ho,
	                                              uint16_t externalPort6 = 0u,
	                                              std::string_view bindHost6 = {}) noexcept;

	// Single persistent RelayClient handover across S4PG/S4CP/S4SS/S4MS -> BattleScene WiiuNetAdapter
	// (eliminates 4-5x socket churn and BattleScene unbound-port ICMP Port Unreachable blackouts).
	std::shared_ptr<wiiunet::RelayClient> AcquireOrReusePreMatchRelay(
		const BrawlOnlineCore::MatchHandover& ho,
		uint16_t localTransportPort,
		std::string* outErr = nullptr);
	void DetachPreMatchRelayPhase(const std::shared_ptr<wiiunet::RelayClient>& relay) noexcept;
	bool HasPersistentPreMatchRelayForSession(uint32_t matchId,
	                                          int localSlot,
	                                          int numPlayers,
	                                          wiiunet::RelayPolicy policy) noexcept;
	std::shared_ptr<wiiunet::RelayClient> TakePersistentPreMatchRelay(
		uint32_t matchId,
		int localSlot,
		int numPlayers,
		wiiunet::RelayPolicy policy) noexcept;
	// Pre-opened TTL=2 router timestamp freshness window (1.5s): if S4MS/S4CP/S4SS elapsed
	// longer than 1.5s since MatchFound's opener, clear stale preOpenedRouterUs so WiiuNet
	// fires a fresh TTL=2 router opener right before the rollback handshake (#278/#280).
	inline constexpr uint64_t kPreOpenedRouterFreshMaxUs = 1'500'000ull;
	inline constexpr bool ShouldRefreshPreOpenedRouterUs(uint64_t preOpenedUs, uint64_t nowUs) noexcept
	{
		if (preOpenedUs == 0u)
			return true;
		if (nowUs < preOpenedUs)
			return true;
		return (nowUs - preOpenedUs) >= kPreOpenedRouterFreshMaxUs;
	}

	void ClosePersistentPreMatchRelay(bool sendDisconnectBurst = false,
	                                  uint32_t matchId = 0u,
	                                  int localSlot = 0) noexcept;

	// ---- Persistent on-disk DNS fallback (<onlineDir>/server-address.json, BrawlOnline #1047) ----
	// Always asks DNS first; caches last resolved IPv4/IPv6 atomically per host and falls back
	// cleanly whenever local DNS resolution fails (with sensible staleness logging).
	void SetServerAddressCacheDir(const std::filesystem::path& onlineDir);
	void RecordResolvedServerAddress(std::string_view host, int family, const sockaddr_storage& addr);
	bool LookupCachedServerAddress(std::string_view host,
	                               int preferredFamily,
	                               sockaddr_storage& outAddr,
	                               wiiunet::udp::SockLen& outAddrLen,
	                               int& outFamily,
	                               uint64_t* outAgeSecs = nullptr);
	bool LookupCachedServerIpv6(std::string_view host,
	                            uint16_t port,
	                            wiiunet::Ipv6Endpoint& outEp,
	                            uint64_t* outAgeSecs = nullptr);

	using MmDnsResolverFn = std::function<bool(
		const std::string& host,
		sockaddr_storage& outAddr,
		wiiunet::udp::SockLen& outLen,
		int& outFamily)>;
	void SetMmDnsResolverForTesting(MmDnsResolverFn fn);
	void SetServerAddressCachePathForTesting(const std::filesystem::path& path);
	void ResetMmDnsAndServerAddressCacheForTesting();
	void SetLocalGcPortResolver(LocalGcPortResolverFn resolver) noexcept;
	void SetLocalGcPort(uint32_t port) noexcept;
	// Direct 1v1 rematches enter Stage Select cleanly; only Unranked skips Stage Strike on paired rematch.
	inline constexpr bool ShouldSkipPairedRematchStageStrike(BrawlOnlineCore::SearchMode mode) noexcept
	{
		return mode == BrawlOnlineCore::SearchMode::Unranked;
	}
	BrawlOnlineCore::MatchHandover BuildBrawlHandoverFromAssignmentLocked(const smash4_online::MatchAssignment& ma);
	void InitRoomSlotsLocked(uint8_t maxPlayers, bool isHost, const std::string& code);
	std::string ActiveModRulesetKeyLocked();
	std::string ActiveRankedLadderSlugLocked();
	void ResetRankedEloStateLocked();
	void FlushPendingRankedPollCancelUnlocked() noexcept;
	void RefreshRoomRulesetCatalogLocked();
	bool ApplyRoomRulesetCodeLocked(const std::string& code);
	bool ApplyRulesetJsonLocked(const std::string& jsonText);
	void BroadcastRoomRulesS4rrLocked();
	void StagePendingRoomRotationConfigLocked(uint8_t rotationPolicy, uint8_t activeSeatCap, uint8_t maxWinStreak) noexcept;

	extern smash4_online::SearchGames g_searchGames;
	extern bool g_pairedRequeueActive;
	extern std::string g_pairedOpponentTag;
	extern std::optional<smash4_online::PlayInSwitchRequest> g_activePlayInSwitch;
	extern uint64_t g_playInSwitchSeq;
	void ClearPlayInSwitchLocked() noexcept;

	bool IsActiveMatchForNonBlockingIpcLocked() noexcept;
	void StartIpcDiskWorker(const std::filesystem::path& onlineDir);
	void StopIpcDiskWorker() noexcept;
	void SetIpcDiskWorkerActiveMatch(bool activeMatch) noexcept;
	bool IsIpcDiskWorkerRunning() noexcept;
	void FlushIpcDiskWorkerForTest() noexcept;
	using AtomicWriteHookFn = std::function<bool(const std::filesystem::path&, std::string_view)>;
	void SetAtomicWriteHookForTest(AtomicWriteHookFn hook);
	void WriteGameStatusLocked(bool force, bool forceSync = false);
	void WriteActiveRankedSidecarLocked();
	void UnlinkActiveRankedSidecarLocked();
	bool IsLaunchedViaLauncherLocked() noexcept;
	void PushPendingIpcPopupNoticeLocked(std::string notice);
	void PollJoinRoomIpcLocked(bool force);
	void PollInputDelayIpcLocked(bool force);
	void PollMusicOffIpcLocked(bool force);
	void PollChatAutoCloseIpcLocked(bool force);
	void PollClipHotkeyIpcLocked(bool force);
	OfflineDelayRuntimeState CurrentOfflineDelayRuntimeLocked() noexcept;
	void NotifyOfflineDelayPolicyChangedLocked(OfflineDelayChangedFn& cbOut,
	                                           OfflineDelayPolicyConfig& offlineOut,
	                                           DelayPolicyConfig& onlineOut,
	                                           std::optional<int>& lastOnlineOut) noexcept;

	void RebuildStageStepLocked();
	BrawlOnlineCore::StageSetupView BuildStageViewLocked();
	void StageSetupOnGameResultLocked(uint8_t winnerPort, uint16_t stageId);
	void SpectatePumpOnceLocked(uint64_t nowUs);
	std::string SpectateUrlEncodeQuery(std::string_view raw);
	std::string ResolveSpectateApiBaseUrlLocked();
	std::vector<std::pair<std::string, std::string>> BuildSpectateAuthHeadersLocked(bool isPost);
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
	void CancelDelayedRankedResultPolls(uint64_t onlyGen = 0u) noexcept;
	void SetRankedResultBackoffScheduleForTest(std::vector<uint32_t> delaysMs);
	void ResetRankedResultBackoffScheduleForTest();
	void SetRankedReportPostRetryDelayForTest(uint32_t delayMs) noexcept;
	void ResetRankedReportPostRetryDelayForTest() noexcept;
	bool IsHttpWorkerJoinableForTest() noexcept;
	size_t GetHttpQueueSizeForTest() noexcept;
	size_t GetDelayedHttpQueueSizeForTest() noexcept;
	uint64_t GetHttpQueueEvictedCountForTest() noexcept;
	void ResetHttpQueueEvictedCountForTest() noexcept;
} // namespace ForGloryOnline::CoreBackend::Detail
