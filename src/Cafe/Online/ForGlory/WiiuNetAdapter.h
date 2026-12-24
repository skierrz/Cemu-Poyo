#pragma once

// Layer 1 libwiiunet adapter for Cemu-Poyo rollback netplay.
//
// Bridges wiiunet::RollbackSession + wiiunet::RollbackTransport + wiiunet::early_input_core
// onto Cemu-Poyo's 4-operation rollback seam (connected/mode, PaceAndSampleSubframe, StepSession,
// confirmed checksums) in two first-class wire modes:
//   1. WholeCatalogueVpad (input_size=14, wiiunet::smash4::generic_vpad_classifier):
//      All Wii U titles (MK8, Splatoon, BotW, Pokken, Smash 4) with InputSuggest v2,
//      EMA drift pacing, jitter-adaptive delay, UPnP/PCP/NAT-PMP/STUN/IPv6 + SM4R relay.
//   2. Smash4CrossplayHpad (input_size=8, wiiunet::smash4::smash4_hpad_classifier,
//      kChecksumModeCrossplayV2=2):
//      Wire-identical to sm4shnet-jit (9B S4NT stride, InputSuggest v2, CrossplayDigestV2,
//      canonical session_seed, 32B content_manifest_hash, opaque peer_app_blobs).

#include "Cafe/Rollback/Rollback.h"
#include "wiiunet/early_input_core.h"
#include "wiiunet/relay_client.h"
#include "wiiunet/rollback_core.h"
#include "wiiunet/smash4/hpad_policy.h"
#include "wiiunet/transport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Rollback
{
	enum class WiiuNetWireMode : uint8_t
	{
		WholeCatalogueVpad = 0, // 14-byte GenericVpadWireInput (15B wire stride)
		Smash4CrossplayHpad = 1, // 8-byte retail Smash4Pad (9B wire stride, CrossplayV2)
	};

	struct WiiuNetConfig
	{
		WiiuNetWireMode mode = WiiuNetWireMode::WholeCatalogueVpad;
		uint32_t sessionId = 1u;
		int localSlot = 0;
		int numPlayers = 2;
		int localDelay = 1;
		int maxRollback = 8;
		bool enableEarlyInputs = true;
		bool enableCompression = true;
		bool enableBundling = true;
		bool enableEarlyPiggyback = true;
		bool gcMode = false;
		uint32_t nominalFramePeriodUs = 16667u;
		uint32_t handshakeTimeoutMs = 10000u;
		uint64_t disconnectTimeoutUs = 8'000'000ull;
		uint64_t localSessionSeed = 0u;
		bool explicitSessionSeed = false;
		uint32_t localSimVersion = 0u;
		uint8_t localRenderSkipMode = 0u;
		std::array<uint8_t, 32> contentManifestHash{};
		wiiunet::AppBlob localAppBlob{};
		std::string bindHost = "0.0.0.0";
		uint16_t listenPort = 0u;
		std::string bindHost6;
		uint16_t externalPort6 = 0u;
		std::vector<wiiunet::PeerEndpoint> peers;
		std::vector<wiiunet::RelayPeerTarget> relayPeerTargets;
		std::string relayHost;
		uint16_t relayPort = 0u;
		uint64_t relayToken = 0u;
		uint64_t connectToken = 0u;
		uint32_t relayRoomId = 0u;
		uint32_t relayExpiryS = 0u;
		uint32_t mmObservedIpv4Be = 0u;
		uint16_t mmObservedPort = 0u;
		std::array<uint64_t, wiiunet::kMaxPlayers> peerConnectTokens{};
		bool relayOnly = false;
		bool carrierChangedPortDslite = false;
		bool peerFirstHoldback = false; // ConnectOrder (#990) failed-connect P2P order reversal holdback
		uint32_t peerFirstWaitMs = 1000u;
		std::string matchIdStr;
		std::string localPeerKey;
		bool enableUpnpNatpmp = true;
		bool enableLowTtlOpener = true;
		bool enableLowPortPunch = true;
		bool enablePortStridePrediction = true;
		wiiunet::NetImpairmentConfig impairment{};
	};

	struct WiiuNetAdvanceOp
	{
		int32_t frame = 0;
		bool rollingBack = false;
		bool saveAfter = false;
		int32_t saveFrame = 0;
		uint8_t numPlayers = 2;
		uint8_t activeSlotMask = 0x3u;
		std::array<PadInput, wiiunet::kMaxPlayers> inputs{};
		std::array<GameCube::PadStatus, wiiunet::kMaxPlayers> gcInputs{};
		std::array<wiiunet::InputBlob, wiiunet::kMaxPlayers> rawBlobs{};
	};

	struct WiiuNetAdapterStats
	{
		uint64_t framesSimulated = 0;
		uint64_t rollbacksTriggered = 0;
		uint64_t rollbackFramesTotal = 0;
		uint64_t maxRollbackDepth = 0;
		uint64_t stallWaits = 0;
		uint64_t packetsSent = 0;
		uint64_t packetsReceived = 0;
		uint64_t suggestionsSent = 0;
		uint64_t suggestionsReceived = 0;
		uint64_t desyncsDetected = 0;
	};

	struct ReceivedSetupAction
	{
		uint8_t fromSlot = 0u;
		uint8_t actionKind = 0u;
		uint8_t targetSlot = 0u;
		uint32_t setupSeq = 0u;
		uint32_t matchIndex = 0u;
		uint16_t payloadLen = 0u;
		std::array<uint8_t, wiiunet::kMaxGameSetupActionPayloadBytes> payload{};
	};

	// Canonical PadInput <-> libwiiunet InputBlob converters (zero heap allocations).
	wiiunet::InputBlob PackPadInputToWiiuNetBlob(const PadInput& in, WiiuNetWireMode mode, bool gcMode) noexcept;
	void UnpackWiiuNetBlobToPadInput(const wiiunet::InputBlob& blob,
	                                 WiiuNetWireMode mode,
	                                 bool gcMode,
	                                 PadInput& outPad,
	                                 GameCube::PadStatus& outGc) noexcept;

	// Runtime backend selection helper (CEMU_ROLLBACK_BACKEND=wiiunet|legacy; default wiiunet in crossplay mode).
	bool UseWiiuNetBackend() noexcept;

	// Resolves effective IPv4 bind host for WiiuNetAdapter sockets.
	// Returns "127.0.0.1" when cfg.bindHost is wildcard (""/"0.0.0.0"/"*") and either
	// FORGLORY_LOOPBACK_BIND is enabled or every configured relay/peer endpoint is loopback.
	std::string ResolveEffectiveBindHost(const WiiuNetConfig& cfg);

	// Local pre-wire GC Trigger Fix policy (hard-locked OFF on Vanilla outside Rooms; updated by ForGlorySmash4Extensions).
	void SetLocalGcTriggerFixPolicy(bool effectiveEnabled, uint8_t threshold) noexcept;
	bool IsLocalGcTriggerFixEffective() noexcept;
	uint8_t GetLocalGcTriggerFixThreshold() noexcept;

	// Guest cross_f.rpx trigger-patch detection (auto-yields BOTH full gcTriggerFix AND
	// digital-click-only pass-through whenever Project 4 / 4xM dev / Sm4shGccTriggers_v304
	// patches retail PadGc/BattleMapper trigger hooks).
	void SetGuestTriggerPatchDetected(bool detected) noexcept;
	bool IsGuestTriggerPatchDetected() noexcept;
	bool IsLocalGcDigitalClickPassthroughEffective() noexcept;

	// Hostile-float-safe pacing adjustment helper (shared with RollbackNet::PaceAndSampleSubframe).
	inline int64_t ComputeRollbackPacingAdjustmentNs(float rawAhead) noexcept
	{
		if (!std::isfinite(rawAhead))
			return 0;
		const float ahead = std::clamp(rawAhead, -4.0f, 4.0f);
		if (ahead > 0.5f)
			return std::min<int64_t>(2'000'000LL, static_cast<int64_t>(ahead * 750'000.0f));
		if (ahead < -0.5f)
			return std::max<int64_t>(-1'500'000LL, static_cast<int64_t>(ahead * 750'000.0f));
		return 0;
	}

	// Unified frame pacing period calculator for WiiuNetAdapter::PaceAndSampleSubframe:
	// handles startup HardTimeSync stalls (frames 1..120), discrete catch-up frames,
	// peer_follow speed scaling (1.0 / speedScale), and steady-state EMA drift delta.
	inline uint64_t ComputePacedFramePeriodUs(uint64_t baseUs,
	                                          bool followingPeer,
	                                          double speedScale,
	                                          int32_t paceDeltaUs,
	                                          int hardSyncStallFrames,
	                                          bool discreteCatchupFrame) noexcept
	{
		const uint64_t clampedBase = (baseUs > 0u) ? baseUs : 16667ull;
		if (hardSyncStallFrames > 0)
		{
			const uint64_t extraFrames = static_cast<uint64_t>(std::clamp(hardSyncStallFrames, 1, 5));
			return clampedBase * (1ull + extraFrames);
		}
		if (discreteCatchupFrame)
		{
			return 0ull;
		}
		if (followingPeer)
		{
			const double safeScale = (std::isfinite(speedScale) && speedScale > 0.0)
				? std::clamp(speedScale, 0.50, 1.0)
				: 1.0;
			const double scaled = static_cast<double>(clampedBase) / safeScale;
			return std::clamp<uint64_t>(static_cast<uint64_t>(std::llround(scaled)),
			                            clampedBase,
			                            clampedBase * 2ull);
		}
		const int64_t adjUs = std::clamp<int64_t>(static_cast<int64_t>(paceDeltaUs), -1500ll, 1500ll);
		return static_cast<uint64_t>(std::max<int64_t>(1000ll, static_cast<int64_t>(clampedBase) + adjUs));
	}

	// Local pre-wire B0XX / pico-rectangle profile (default Off; env FORGLORY_RECTANGLE_MODE=off|pplus|ultimate,
	// optional FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD=1 in pplus mode).
	void SetLocalRectangleProfile(wiiunet::smash4::RectangleProfile profile) noexcept;
	wiiunet::smash4::RectangleProfile GetLocalRectangleProfile() noexcept;
	void SetLocalRectanglePplusTauntShield(bool enabled) noexcept;
	bool GetLocalRectanglePplusTauntShield() noexcept;

	class WiiuNetAdapter
	{
	public:
		WiiuNetAdapter();
		~WiiuNetAdapter();

		WiiuNetAdapter(const WiiuNetAdapter&) = delete;
		WiiuNetAdapter& operator=(const WiiuNetAdapter&) = delete;

		// Opens UDP socket, resolves peers, and performs symmetric libwiiunet handshake.
		// For tests that need ephemeral ports before peers know each other, call OpenSocket()
		// + SetPeer() + CompleteHandshake() separately.
		bool OpenSocket(const WiiuNetConfig& cfg, std::string& outErr);
		bool SetPeer(const wiiunet::PeerEndpoint& ep, std::string& outErr);
		bool CompleteHandshake(std::string& outErr);
		bool Start(const WiiuNetConfig& cfg, std::string& outErr);

		static constexpr uint32_t kDisconnectBurstCount = 3u;

		void RequestStop() noexcept { m_stopRequested.store(true, std::memory_order_release); }
		size_t SendDisconnectBurst(uint32_t burstCount = kDisconnectBurstCount) noexcept;
		void Shutdown(bool sendDisconnectBurst = true);

		bool IsConnected() const noexcept { return m_connected.load(std::memory_order_acquire); }
		bool IsDisconnected() const noexcept { return m_disconnected.load(std::memory_order_acquire); }
		uint64_t CurrentStallMs() const noexcept;
		uint16_t BoundPort() const noexcept { return m_transport.bound_port(); }
		bool RelayActive() const noexcept { return m_relayActive.load(std::memory_order_acquire); }
		bool EffectivePeerFirstHoldback() const noexcept { return !m_cfg.relayOnly && (m_cfg.carrierChangedPortDslite || m_cfg.peerFirstHoldback); }
		uint16_t ExternalBoundPort() const noexcept;
		uint16_t ExternalBoundPort6() const noexcept;
		bool RelayRegistered() const noexcept;
		wiiunet::RelayRouteKind PeerRoute(int remoteSlot) const noexcept;
		bool PeerUsingIpv6(int remoteSlot) const noexcept;
		uint16_t PeerDirectRttMs(int remoteSlot) const noexcept;
		uint16_t PeerRelayedRttMs(int remoteSlot) const noexcept;
		uint16_t ActiveRelayRttMs() const noexcept;
		wiiunet::NatMappingStatus RelayNatMappingStatus() const noexcept;
		wiiunet::RelayStats RelayStats() const noexcept;
		const std::string& EffectiveBindHost() const noexcept { return m_effectiveBindHost; }
		WiiuNetWireMode Mode() const noexcept { return m_cfg.mode; }
		const WiiuNetConfig& Config() const noexcept { return m_cfg; }
		const wiiunet::HandshakeResult& Handshake() const noexcept { return m_handshake; }
		int32_t CurrentFrame() const noexcept { return m_session.current_frame(); }
		int32_t ConfirmedFrame() const noexcept { return m_session.confirmed_frame(); }
		uint32_t MatchIndex() const noexcept { return m_matchIndex; }
		const wiiunet::DesyncInfo& Desync() const noexcept { return m_session.desync_info(); }
		wiiunet::SessionStats SessionStats() const noexcept { return m_session.stats(); }
		wiiunet::TransportStats TransportStats() const noexcept { return m_transport.stats(); }
		WiiuNetAdapterStats AdapterStats() const noexcept;
		std::string LastError() const { return m_lastError; }

		// Zero-allocation non-blocking UDP receive drain + tick_network + outbox flush.
		size_t PollNetwork(uint64_t nowUs) noexcept;

		// Zero-allocation sub-frame early input submission (InputSuggest v2) with throttle/damper.
		bool MaybeSendEarlyInput(int32_t targetFrame, const PadInput& sampled, uint64_t nowUs) noexcept;

		// 60 Hz / 59.94 Hz EMA drift-paced wait with ~1000 Hz subframe input polling.
		void PaceAndSampleSubframe(int32_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal);

		// Arms a one-shot Frame-0 Ready Barrier before stepping Frame 0 (matches 4glory-jit live_rollback).
		void ArmFrame0ReadyBarrier() noexcept { m_frame0BarrierPending = true; }

		// Submits local input, steps wiiunet::RollbackSession (with bounded disconnect/stall watchdog),
		// invokes onLoad on rollback target, and populates ordered advance ops in outOps (zero-alloc if pre-reserved).
		bool StepSession(const PadInput& localInput,
		                 uint64_t nowUs,
		                 const std::function<bool(int32_t frame)>& onLoad,
		                 std::vector<WiiuNetAdvanceOp>& outOps,
		                 bool blockingWait = true);

		// Drains any pending rollback without advancing past the current frame (useful at match tail).
		bool FlushPendingRollback(uint64_t nowUs,
		                          const std::function<bool(int32_t frame)>& onLoad,
		                          std::vector<WiiuNetAdvanceOp>& outOps);

		// Submits confirmed-frame checksum to wiiunet::RollbackSession and flushes outbox.
		void SubmitFrameChecksum(int32_t frame, uint64_t stateHash, uint32_t gameplayCrc, uint64_t nowUs) noexcept;

		// Multi-game set reset preserving open UDP socket & peer endpoints (zero reconnect stall).
		bool ResetForNextMatchPreserveTransport(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool isSaltyRunback) noexcept;

		// Updates local input delay safely before Frame 0 steps (or queues it for the next match in a set).
		// Returns true if the active session config was updated immediately (or not yet started).
		bool UpdateLocalDelayBeforeStart(int delay) noexcept;

		// Samples verified 2-leg peer RTT in ms (from RollbackSession kPing/kPong or verified
		// RelayClient direct/relayed e2e RTT; never 1-leg relay RTT and never 0ms).
		float SampleVerifiedPeerRttMs() const noexcept;

		// Samples worst peer RTT jitter in ms from active RollbackSession telemetry.
		float SampleVerifiedPeerJitterMs() const noexcept;

		// Actively pumps kPing/kPong up to maxWaitMs right after handshake so Auto Input Delay
		// resolves real peer RTT AND jitter before Frame 0.
		float MeasurePreMatchRttAndJitterMs(uint32_t maxWaitMs, float& outJitterMs) noexcept;

		// Actively pumps kPing/kPong up to maxWaitMs right after handshake so Auto Input Delay
		// resolves real peer RTT before Frame 0.
		float MeasurePreMatchRttMs(uint32_t maxWaitMs = 250u) noexcept;

		// Sends an authenticated kGameSetupAction packet (LRAS 0x13, Salty Runback 0x14, MatchResult 0x15, S4RR/S4RQ).
		bool SendGameSetupAction(uint8_t actionKind,
		                         uint8_t targetSlot,
		                         std::span<const uint8_t> payload,
		                         uint32_t matchIndex,
		                         uint64_t nowUs,
		                         uint32_t setupSeq = 0u) noexcept;

		// Pre-match raw S4NT wire packet helpers for blind character sync + SetupBarrier.
		bool SendRawWirePacketToSlot(int targetSlot, const wiiunet::WirePacket& wp, uint64_t nowUs) noexcept;
		bool SendRawWirePacketBroadcast(const wiiunet::WirePacket& wp, uint64_t nowUs) noexcept;
		bool RecvRawWirePacket(wiiunet::WirePacket& outPkt, int& outFromSlot, uint64_t nowUs) noexcept;
		bool WaitReadable(int timeoutMs) noexcept;
		void SetCachedBarrierAck(uint32_t setupSeq,
		                         uint32_t matchIndex,
		                         const std::array<uint8_t, 32>& setupKey,
		                         uint32_t simVersion) noexcept;
		void ClearCachedBarrierAck() noexcept;
		void PreparePreservedTransportForFrame0() noexcept;

		// Drains received peer kGameSetupAction packets accumulated during PollNetwork().
		size_t DrainReceivedSetupActions(std::vector<ReceivedSetupAction>& out);

		// Returns opaque peer handshake app_blob (S4CP / S4M2 / S4AB / S4RR) received from `slot`.
		const wiiunet::AppBlob& PeerAppBlob(int slot) const noexcept;

		// Unpacks confirmed HPAD button masks for all active slots at `frame` (for confirmed-input LRAS).
		bool GetConfirmedFrameButtons(int32_t frame, std::array<uint16_t, 8>& outButtons) const noexcept;

		// Unpacks confirmed Smash4Pad inputs, flags, and CRC32 for the 180-frame desync sidecar window.
		bool GetConfirmedFramePads(int32_t frame,
		                           std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers>& outPads,
		                           std::array<uint8_t, wiiunet::kMaxPlayers>& outFlags,
		                           uint32_t& outInputCrc) const noexcept;

		static uint64_t NowUs() noexcept;

	private:
		void FlushOutbox(uint64_t nowUs) noexcept;
		void UpdateDisconnectedFlag() noexcept;
		uint8_t InputSizeBytes() const noexcept;
		const wiiunet::InputClassifierVTable* ActiveClassifier() const noexcept;

		WiiuNetConfig m_cfg{};
		wiiunet::RollbackSession m_session;
		wiiunet::RollbackTransport m_transport;
		wiiunet::RelayClient m_relay;
		std::atomic<bool> m_relayActive{false};
		wiiunet::HandshakeResult m_handshake{};
		wiiunet::GenericFollowUpThrottle m_earlyThrottle{};
		wiiunet::GenericEarlySendDamper m_earlyDamper{};

		std::atomic<bool> m_connected{false};
		std::atomic<bool> m_disconnected{false};
		std::atomic<bool> m_stopRequested{false};

		uint64_t m_nextFrameWallUs = 0u;
		uint64_t m_framesSimulated = 0u;
		bool m_frame0BarrierPending = false;
		std::atomic<uint64_t> m_stallStartUs{0u};
		uint64_t m_stallWaits = 0u;
		uint64_t m_suggestionsSent = 0u;
		uint16_t m_earlySeq = 0u;
		uint32_t m_setupActionSeq = 0u;
		uint32_t m_matchIndex = 0u;
		bool m_hasLastEarly = false;
		wiiunet::InputBlob m_lastSentLocal{};
		wiiunet::InputBlob m_lastEarlyPayload{};
		std::vector<ReceivedSetupAction> m_rxSetupActions;
		bool m_hasCachedBarrierAck = false;
		uint32_t m_cachedBarrierSetupSeq = 0u;
		uint32_t m_cachedBarrierMatchIndex = 0u;
		std::array<uint8_t, 32> m_cachedBarrierSetupKey{};
		std::array<uint8_t, wiiunet::kMaxDatagramBytes> m_cachedBarrierAckBuf{};
		size_t m_cachedBarrierAckLen = 0u;
		std::string m_effectiveBindHost;
		std::string m_lastError;
	};
}
