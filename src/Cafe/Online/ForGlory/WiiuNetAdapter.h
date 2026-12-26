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
#include "wiiunet/loop_watch.h"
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
#include <mutex>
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
		uint32_t nominalFramePeriodUs = 16683u; // NTSC 59.94006 Hz (1,000,000 / 59.94006)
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
		uint64_t stallPolls = 0;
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

	// Local pre-wire GC Trigger Fix policy (hard-locked OFF on Vanilla; updated by ForGlorySmash4Extensions).
	void SetLocalGcTriggerFixPolicy(bool effectiveEnabled, uint8_t threshold) noexcept;
	bool IsLocalGcTriggerFixEffective() noexcept;
	uint8_t GetLocalGcTriggerFixThreshold() noexcept;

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
		const uint64_t clampedBase = (baseUs > 0u) ? baseUs : 16683ull;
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

	// Resolves which executed simulation frame should be recorded to the replay/spectate ring
	// when saving snapshot slot `saveSlotFrame`.
	// - WiiuNet sets saveFrame = op.frame + 1 (post-frame snapshot slot for executed op.frame).
	// - Legacy GekkoNet uses saveFrame == op.frame (both deferred saveAfter and direct onSave).
	inline int32_t ResolveReplayRecordFrame(int32_t saveSlotFrame,
	                                        bool hasActiveOp,
	                                        int32_t activeOpFrame,
	                                        bool activeSaveAfter,
	                                        int32_t activeSaveFrame,
	                                        bool fromPostAdvanceSave) noexcept
	{
		if (!hasActiveOp || activeOpFrame < 0 || saveSlotFrame < 0)
			return -1;
		if (fromPostAdvanceSave)
		{
			return (activeSaveAfter && saveSlotFrame == activeSaveFrame) ? activeOpFrame : -1;
		}
		return (!activeSaveAfter && saveSlotFrame == activeOpFrame) ? activeOpFrame : -1;
	}

	// Determines whether op at `cursor` in a batch of `totalOps` is a resimulated frame.
	// Respects `opRollingBack` so stalled or pre-paid resim-only bursts never clear g_resimulating.
	inline bool ComputeOpIsResimulating(bool opRollingBack, size_t cursor, size_t totalOps) noexcept
	{
		return opRollingBack || (cursor + 1u < totalOps);
	}

	// BrawlOnline / Engine #2 parity hold_rx tail guard + PacedSleepLead pure calculators.
	struct LateRxDeferralInput
	{
		int64_t remNs = 0;
		double emaBurstMs = 5.5;
		double overrideDeferMs = -1.0; // <0: auto from emaBurstMs; 0: off; >0: explicit ms
		int32_t currentFrame = 0;
		int32_t confirmedFrame = -1;
		int32_t maxRollback = 8;
		int32_t pendingRollbackFrames = 0;
		bool soakMode = false;
		bool anyPeerDisconnected = false;
	};

	inline int64_t ComputeLateRxDeferWindowNs(double emaBurstMs, double overrideDeferMs = -1.0) noexcept
	{
		if (overrideDeferMs == 0.0)
			return 0LL;
		double ms = 0.0;
		if (overrideDeferMs > 0.0 && std::isfinite(overrideDeferMs))
		{
			ms = std::clamp(overrideDeferMs, 0.0, 14.0);
		}
		else
		{
			const double burst = std::isfinite(emaBurstMs) ? emaBurstMs : 5.5;
			ms = std::clamp(burst + 0.5, 5.5, 8.0);
		}
		return static_cast<int64_t>(std::llround(ms * 1'000'000.0));
	}

	inline bool ShouldHoldLateRx(const LateRxDeferralInput& in) noexcept
	{
		if (in.soakMode || in.currentFrame <= 0 || in.anyPeerDisconnected)
			return false;
		if (in.pendingRollbackFrames > 0)
			return false;
		// Stall wall-guard failsafe: release hold_rx immediately once within 1 frame of rollback wall.
		const int32_t wallGuard = std::max<int32_t>(1, in.maxRollback - 1);
		if ((in.currentFrame - in.confirmedFrame) >= wallGuard)
			return false;
		const int64_t deferNs = ComputeLateRxDeferWindowNs(in.emaBurstMs, in.overrideDeferMs);
		return deferNs > 0LL && in.remNs > 0LL && in.remNs <= deferNs;
	}

	inline bool UpdateHoldRxLatch(bool currentlyHolding, const LateRxDeferralInput& in) noexcept
	{
		if (in.soakMode || in.currentFrame <= 0 || in.anyPeerDisconnected)
			return false;
		if (in.pendingRollbackFrames > 0)
			return false;
		const int32_t wallGuard = std::max<int32_t>(1, in.maxRollback - 1);
		if ((in.currentFrame - in.confirmedFrame) >= wallGuard)
			return false;
		if (currentlyHolding)
			return true;
		return ShouldHoldLateRx(in);
	}

	inline bool PacketDeferrableUnderHoldRx(const uint8_t* data, size_t len) noexcept
	{
		if (!data || len < wiiunet::kWireHeaderBytes)
			return false;
		const auto type = static_cast<wiiunet::PacketType>(data[5]);
		return type == wiiunet::PacketType::kInput || type == wiiunet::PacketType::kBundle;
	}

	inline uint64_t ComputePacedSleepLeadUs(int32_t pendingRollbackFrames, double emaResimUs) noexcept
	{
		if (pendingRollbackFrames <= 0)
			return 0ull;
		const double safeEma = (std::isfinite(emaResimUs) && emaResimUs > 0.0)
			? std::clamp(emaResimUs, 100.0, 8000.0)
			: 1500.0;
		const double raw = static_cast<double>(pendingRollbackFrames) * safeEma + 1000.0;
		if (!std::isfinite(raw) || raw <= 0.0)
			return 1500ull;
		return std::clamp<uint64_t>(static_cast<uint64_t>(std::llround(raw)), 1500ull, 12000ull);
	}

	inline uint64_t ClampDeferredLiveDueUs(uint64_t nowUs, uint64_t pendingLiveDueUs) noexcept
	{
		if (pendingLiveDueUs <= nowUs)
			return nowUs;
		if ((pendingLiveDueUs - nowUs) > 17000ull)
			return nowUs + 17000ull;
		return pendingLiveDueUs;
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

		// Starts a new monotonic connection attempt generation and clears m_stopRequested
		// synchronously on the initiating thread before launching async connect work so an
		// early CancelPreMatchAsync() can never be overwritten by OpenSocket().
		uint64_t BeginConnectAttempt() noexcept;
		uint64_t ActiveAttemptGen() const noexcept { return m_attemptGen.load(std::memory_order_acquire); }
		bool IsStopRequested() const noexcept { return m_stopRequested.load(std::memory_order_acquire); }
		bool IsAttemptCanceled(uint64_t attemptGen) const noexcept;

		// Opens UDP socket, resolves peers, and performs symmetric libwiiunet handshake.
		// For tests that need ephemeral ports before peers know each other, call OpenSocket()
		// + SetPeer() + CompleteHandshake() separately.
		// Pass publishReady=false when the caller performs pre-match RTT/jitter probing before
		// exposing the session to emulation/overlay threads, then call PublishSessionReady().
		bool OpenSocket(const WiiuNetConfig& cfg, std::string& outErr, uint64_t attemptGen = 0u);
		bool SetPeer(const wiiunet::PeerEndpoint& ep, std::string& outErr);
		bool CompleteHandshake(std::string& outErr, bool publishReady = true);
		bool Start(const WiiuNetConfig& cfg, std::string& outErr, bool publishReady = true, uint64_t attemptGen = 0u);
		void PublishSessionReady() noexcept;

		static constexpr uint32_t kDisconnectBurstCount = 3u;

		void RequestStop() noexcept;
		void SetPostMatchStallTimeoutUs(uint64_t timeoutUs) noexcept
		{
			m_postMatchStallTimeoutUs.store(timeoutUs, std::memory_order_release);
		}
		size_t FlushMatchEndInputTail(uint32_t tailFrames = 8u) noexcept;
		size_t SendDisconnectBurst(uint32_t burstCount = kDisconnectBurstCount) noexcept;
		void Shutdown(bool sendDisconnectBurst = true);

		bool IsHandshakeComplete() const noexcept { return m_connected.load(std::memory_order_acquire); }
		bool IsSessionReady() const noexcept { return m_sessionReady.load(std::memory_order_acquire); }
		bool IsConnected() const noexcept
		{
			return m_connected.load(std::memory_order_acquire) &&
			       m_sessionReady.load(std::memory_order_acquire);
		}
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
		// When holdRx is true during the tail guard, kInput/kBundle datagrams are deferred
		// in a fixed zero-alloc ring until holdRx releases or a stall occurs.
		size_t PollNetwork(uint64_t nowUs, bool holdRx = false) noexcept;

		// Zero-allocation sub-frame early input submission (InputSuggest v2) with throttle/damper.
		bool MaybeSendEarlyInput(int32_t targetFrame, const PadInput& sampled, uint64_t nowUs) noexcept;

		// 59.94 Hz NTSC EMA drift-paced wait with ~1000 Hz subframe input polling,
		// BrawlOnline hold_rx tail guard, and PacedSleepLead early rollback wake.
		void PaceAndSampleSubframe(int32_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal);

		// LoopWatch stall attribution diagnostics (attached automatically to RelayClient;
		// PollLoopWatchdog / ConsumeLoopWatchStallLog also service direct-UDP mode).
		const wiiunet::LoopWatch& LoopWatch() const noexcept { return m_loopWatch; }
		wiiunet::LoopWatch& LoopWatch() noexcept { return m_loopWatch; }
		bool PollLoopWatchdog(uint64_t nowUs, wiiunet::LoopStallReport* outReport = nullptr) noexcept;
		bool ConsumeLoopWatchStallLog(uint64_t nowUs, std::string& outLine) noexcept;

		// Inspection & test hooks for hold_rx / PacedSleepLead.
		size_t DeferredRxCount() const noexcept { return m_deferredRxCount; }
		bool HoldRxActive() const noexcept { return m_holdRxActive; }
		void SetDeferLateRxMsOverride(double ms) noexcept { m_deferLateRxMsOverride = ms; }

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
		struct DeferredRxEntry
		{
			uint64_t arrivalUs = 0u;
			int fromSlot = -1;
			size_t len = 0u;
			std::array<uint8_t, wiiunet::kMaxDatagramBytes> data{};
		};
		static constexpr size_t kMaxDeferredRxPackets = 16u;

		void CloseSocketsForReopen(bool sendDisconnectBurst) noexcept;
		size_t DrainDeferredRx() noexcept;
		void EnqueueDeferredRx(uint64_t arrivalUs, int fromSlot, const uint8_t* data, size_t len) noexcept;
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
		std::atomic<bool> m_sessionReady{false};
		std::atomic<bool> m_disconnected{false};
		std::atomic<bool> m_stopRequested{false};
		std::atomic<uint64_t> m_attemptGen{0u};
		std::atomic<uint64_t> m_canceledGen{0u};

		wiiunet::LoopWatch m_loopWatch{};
		mutable std::mutex m_loopWatchPollMtx;
		std::atomic<uint64_t> m_lastLoggedStallReports{0u};

		std::array<DeferredRxEntry, kMaxDeferredRxPackets> m_deferredRx{};
		size_t m_deferredRxHead = 0u;
		size_t m_deferredRxCount = 0u;
		bool m_holdRxActive = false;
		bool m_prepaidRollbackPending = false;
		bool m_prepaidResimActive = false;
		uint64_t m_pendingLiveDueUs = 0u;
		uint64_t m_prepaidResimStartUs = 0u;
		uint32_t m_prepaidResimFrames = 0u;
		double m_emaResimUs = 1500.0;
		double m_emaBurstMs = 5.5;
		double m_deferLateRxMsOverride = -1.0;

		uint64_t m_nextFrameWallUs = 0u;
		uint64_t m_framesSimulated = 0u;
		bool m_frame0BarrierPending = false;
		std::atomic<uint64_t> m_stallStartUs{0u};
		std::atomic<uint64_t> m_postMatchStallTimeoutUs{0u};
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
