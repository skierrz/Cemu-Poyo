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

#include "Cafe/Online/ForGlory/EarlySuggestRules.h"
#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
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
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Rollback
{
	// Latches the last non-recovery LoopWatch stall report (cause + durationMs + frame)
	// before RelayClient's background watchdog clears LoopWatch::last_cause_ back to kNone
	// on recovery or StepSession clears m_stallStartUs back to 0 (#297).
	struct LoopWatchStallLatch
	{
		uint64_t latchedReportCount = 0u;
		uint64_t lastLoggedReportCount = 0u;
		wiiunet::StallCause latchedCause = wiiunet::StallCause::kNone;
		uint64_t latchedDurationMs = 0u;
		int32_t latchedFrame = 0;

		void Reset(uint64_t baselineReportCount = 0u) noexcept
		{
			latchedReportCount = baselineReportCount;
			lastLoggedReportCount = baselineReportCount;
			latchedCause = wiiunet::StallCause::kNone;
			latchedDurationMs = 0u;
			latchedFrame = 0;
		}

		void ObserveLive(uint64_t reportCount,
		                 wiiunet::StallCause liveCause,
		                 uint64_t liveDurationMs,
		                 int32_t liveFrame) noexcept
		{
			if (liveCause == wiiunet::StallCause::kNone)
				return;
			if (reportCount > latchedReportCount)
			{
				latchedReportCount = reportCount;
				latchedCause = liveCause;
				latchedDurationMs = liveDurationMs;
				latchedFrame = liveFrame;
			}
			else if (reportCount == latchedReportCount)
			{
				latchedCause = liveCause;
				if (liveDurationMs > latchedDurationMs)
					latchedDurationMs = liveDurationMs;
				if (latchedFrame == 0 && liveFrame != 0)
					latchedFrame = liveFrame;
			}
		}

		void ObserveReport(uint64_t reportCount, const wiiunet::LoopStallReport& rep) noexcept
		{
			if (rep.recovered || rep.cause == wiiunet::StallCause::kNone)
				return;
			latchedReportCount = reportCount;
			latchedCause = rep.cause;
			latchedDurationMs = rep.stall_duration_us / 1000ull;
			latchedFrame = static_cast<int32_t>(rep.frame);
		}

		void MarkLogged(uint64_t reportCount) noexcept
		{
			if (reportCount > lastLoggedReportCount)
				lastLoggedReportCount = reportCount;
		}

		bool ConsumeRelayStallLog(uint64_t reportCount,
		                          wiiunet::StallCause liveCause,
		                          uint64_t liveDurationMs,
		                          int32_t liveFrame,
		                          uint64_t fallbackDurationMs,
		                          std::string& outLine) noexcept
		{
			outLine.clear();
			ObserveLive(reportCount, liveCause, liveDurationMs, liveFrame);
			if (reportCount <= lastLoggedReportCount)
				return false;
			lastLoggedReportCount = reportCount;

			const bool hasMatchedLatch =
				(latchedReportCount == reportCount && latchedCause != wiiunet::StallCause::kNone);
			const wiiunet::StallCause effectiveCause =
				(liveCause != wiiunet::StallCause::kNone)
					? liveCause
					: (hasMatchedLatch ? latchedCause : wiiunet::StallCause::kNone);
			uint64_t effectiveStallMs = liveDurationMs;
			if (hasMatchedLatch && latchedDurationMs > effectiveStallMs)
				effectiveStallMs = latchedDurationMs;
			if (effectiveStallMs == 0u)
				effectiveStallMs = fallbackDurationMs;
			const int32_t effectiveFrame =
				(liveCause == wiiunet::StallCause::kNone && hasMatchedLatch)
					? latchedFrame
					: liveFrame;

			char line[256]{};
			std::snprintf(line, sizeof(line),
				"[LoopWatch] stall_report=%llu cause=%s frame=%d stallMs=%llu",
				static_cast<unsigned long long>(reportCount),
				wiiunet::stall_cause_name(effectiveCause),
				effectiveFrame,
				static_cast<unsigned long long>(effectiveStallMs));
			outLine = line;
			return true;
		}
	};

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
		std::optional<EarlySuggestRuleMode> earlyRuleMode;
		bool enableCompression = true;
		bool enableBundling = true;
		bool enableEarlyPiggyback = true;
		bool gcMode = false;
		// Per-slot PadType (0=kGcc [GC/Pro/GamePad/Classic], 3=kWiimote, 4=kNunchuk).
		std::array<uint8_t, wiiunet::kMaxPlayers> slotPadTypes{};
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
		std::string relayRegion;
		std::vector<wiiunet::RelayRegionEndpoint> backupRelays;
		uint64_t relayToken = 0u;
		uint64_t connectToken = 0u;
		uint32_t relayRoomId = 0u;
		uint32_t relayExpiryS = 0u;
		uint32_t mmObservedIpv4Be = 0u;
		uint16_t mmObservedPort = 0u;
		std::array<uint64_t, wiiunet::kMaxPlayers> peerConnectTokens{};
		bool relayOnly = false;
		bool directOnly = false;
		bool carrierChangedPortDslite = false;
		bool peerFirstHoldback = false; // ConnectOrder (#990) failed-connect P2P order reversal holdback
		uint32_t peerFirstWaitMs = 1000u;
		uint64_t preOpenedRouterUs = 0u; // Pre-close TTL=2 opener timestamp from TakeCompletedMatch (#325/#739)
		std::string matchIdStr;
		std::string localPeerKey;
		bool enableUpnpNatpmp = true;
		bool enableLowTtlOpener = true;
		bool enableLowPortPunch = true;
		bool enablePortStridePrediction = true;
		// Optional verified non-default network adapter (#1096) for IP_UNICAST_IF / IPV6_UNICAST_IF.
		std::optional<wiiunet::NetworkAdapterInfo> chosenAdapter;
		// Optional live persistent pre-match RelayClient adopted with zero unbind window.
		std::shared_ptr<wiiunet::RelayClient> adoptedRelay;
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

	struct WiiuNetPeerSlowState
	{
		bool connected = false;
		bool behindKnown = false;
		bool behind = false;
		bool inferredBehind = false;
		uint8_t fpsHint = 0u;
		double observedFps = 0.0;
	};

	struct WiiuNetSlowPeerTelemetry
	{
		bool connected = false;
		bool localBehind = false;
		bool followingPeer = false;
		uint8_t remoteBehindMask = 0u;
		int localSlot = 0;
		int numPlayers = 2;
		int slowestPeerSlot = -1;
		double slowestPeerFps = 0.0;
		double followSpeed = 1.0;
		uint64_t ownLateFrames = 0u;
		uint64_t followedFrames = 0u;
		wiiunet::QualityCause qualityCause = wiiunet::QualityCause::kLink;
		std::array<WiiuNetPeerSlowState, wiiunet::kMaxPlayers> peers{};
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
	wiiunet::InputBlob PackPadInputToWiiuNetBlobForPadType(const PadInput& in,
	                                                       WiiuNetWireMode mode,
	                                                       bool gcMode,
	                                                       uint8_t slotPadType) noexcept;
	void UnpackWiiuNetBlobToPadInputForPadType(const wiiunet::InputBlob& blob,
	                                           WiiuNetWireMode mode,
	                                           bool gcMode,
	                                           uint8_t slotPadType,
	                                           PadInput& outPad,
	                                           GameCube::PadStatus& outGc) noexcept;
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

	// -------------------------------------------------------------------------
	// P0-3: Post-S4CP / Post-S4SS / DesyncReplay Handshake Setup-Key Envelope
	// Carried inside wiiunet::HandshakeConfig::local_app_blob (<= 256 B) so
	// mismatched stageId, stageForm, seed, rules, or character picks abort
	// cleanly during perform_handshake BEFORE Frame 0.
	// Layout (24-byte header + optional inner S4M2/S4AB payload):
	//   [0..3]   "S4SK"
	//   [4]      version = 1
	//   [5]      flags (bit 0 = hasInnerBlob)
	//   [6]      stageId
	//   [7]      stageForm (0=Normal, 1=Omega)
	//   [8..15]  setupKey (BE64 from ComputeMatchSetupKey)
	//   [16..23] matchSeed (BE64)
	//   [24..]   optional inner appBlob bytes (e.g. S4M2 / S4AB)
	// -------------------------------------------------------------------------
	inline constexpr std::array<uint8_t, 4> kHandshakeSetupKeyMagic = { 'S', '4', 'S', 'K' };
	inline constexpr uint8_t kHandshakeSetupKeyVersion = 1u;
	inline constexpr uint8_t kHandshakeSetupKeyFlagHasInner = 0x01u;
	inline constexpr size_t kHandshakeSetupKeyHeaderBytes = 24u;

	struct HandshakeSetupKeyEnvelope
	{
		uint64_t setupKey = 0u;
		uint64_t matchSeed = 0u;
		uint8_t stageId = 0u;
		uint8_t stageForm = 0u;
		uint8_t flags = 0u;
		const uint8_t* innerData = nullptr;
		size_t innerLen = 0u;
	};

	inline bool EncodeHandshakeSetupKeyBlob(
		uint64_t setupKey,
		uint8_t stageId,
		uint8_t stageForm,
		uint64_t matchSeed,
		const uint8_t* innerData,
		size_t innerLen,
		std::vector<uint8_t>& out) noexcept
	{
		out.clear();
		if (innerData == nullptr)
			innerLen = 0u;
		const size_t total = kHandshakeSetupKeyHeaderBytes + innerLen;
		if (total > wiiunet::kMaxHandshakeAppBlobBytes)
			return false;
		out.resize(total, 0u);
		out[0] = kHandshakeSetupKeyMagic[0];
		out[1] = kHandshakeSetupKeyMagic[1];
		out[2] = kHandshakeSetupKeyMagic[2];
		out[3] = kHandshakeSetupKeyMagic[3];
		out[4] = kHandshakeSetupKeyVersion;
		out[5] = (innerLen > 0u) ? kHandshakeSetupKeyFlagHasInner : 0u;
		out[6] = stageId;
		out[7] = (stageForm != 0u) ? 1u : 0u;
		auto putBe64 = [&](size_t off, uint64_t v) noexcept {
			for (size_t i = 0u; i < 8u; ++i)
				out[off + i] = static_cast<uint8_t>((v >> (56u - i * 8u)) & 0xFFu);
		};
		putBe64(8u, setupKey);
		putBe64(16u, matchSeed);
		if (innerLen > 0u)
			std::memcpy(out.data() + kHandshakeSetupKeyHeaderBytes, innerData, innerLen);
		return true;
	}

	inline bool TryDecodeHandshakeSetupKeyBlob(
		const uint8_t* data,
		size_t len,
		HandshakeSetupKeyEnvelope& out) noexcept
	{
		out = HandshakeSetupKeyEnvelope{};
		if (data == nullptr || len < kHandshakeSetupKeyHeaderBytes || len > wiiunet::kMaxHandshakeAppBlobBytes)
			return false;
		if (data[0] != kHandshakeSetupKeyMagic[0] ||
		    data[1] != kHandshakeSetupKeyMagic[1] ||
		    data[2] != kHandshakeSetupKeyMagic[2] ||
		    data[3] != kHandshakeSetupKeyMagic[3] ||
		    data[4] != kHandshakeSetupKeyVersion)
			return false;
		auto getBe64 = [&](size_t off) noexcept -> uint64_t {
			uint64_t v = 0u;
			for (size_t i = 0u; i < 8u; ++i)
				v = (v << 8u) | static_cast<uint64_t>(data[off + i]);
			return v;
		};
		out.flags = data[5];
		out.stageId = data[6];
		out.stageForm = data[7];
		out.setupKey = getBe64(8u);
		out.matchSeed = getBe64(16u);
		if (len > kHandshakeSetupKeyHeaderBytes)
		{
			out.innerData = data + kHandshakeSetupKeyHeaderBytes;
			out.innerLen = len - kHandshakeSetupKeyHeaderBytes;
		}
		return true;
	}

	inline void UnwrapHandshakeSetupKeyBlob(
		const uint8_t* data,
		size_t len,
		const uint8_t*& innerDataOut,
		size_t& innerLenOut) noexcept
	{
		HandshakeSetupKeyEnvelope env{};
		if (TryDecodeHandshakeSetupKeyBlob(data, len, env))
		{
			innerDataOut = env.innerData;
			innerLenOut = env.innerLen;
			return;
		}
		innerDataOut = data;
		innerLenOut = (data != nullptr) ? len : 0u;
	}

	// Post-handshake setup-key verifier: returns error string on mismatch when BOTH
	// local and peer emitted an S4SK envelope; returns std::nullopt on exact match
	// or backward-compatible legacy peer without S4SK.
	inline std::optional<std::string> VerifyHandshakeSetupKeyBlobs(
		int localSlot,
		int numPlayers,
		const wiiunet::AppBlob& localBlob,
		const std::array<wiiunet::AppBlob, wiiunet::kMaxPlayers>& peerBlobs,
		int* mismatchSlotOut = nullptr)
	{
		if (mismatchSlotOut)
			*mismatchSlotOut = -1;
		HandshakeSetupKeyEnvelope localEnv{};
		if (!TryDecodeHandshakeSetupKeyBlob(localBlob.data.data(), localBlob.size(), localEnv))
			return std::nullopt;
		const int n = std::clamp(numPlayers, 1, wiiunet::kMaxPlayers);
		for (int s = 0; s < n; ++s)
		{
			if (s == localSlot)
				continue;
			const auto& pb = peerBlobs[static_cast<size_t>(s)];
			HandshakeSetupKeyEnvelope peerEnv{};
			if (!TryDecodeHandshakeSetupKeyBlob(pb.data.data(), pb.size(), peerEnv))
				continue; // Backward-compatible with older clients / 4glory-jit without S4SK
			if (peerEnv.setupKey != localEnv.setupKey ||
			    peerEnv.stageId != localEnv.stageId ||
			    peerEnv.stageForm != localEnv.stageForm)
			{
				if (mismatchSlotOut)
					*mismatchSlotOut = s;
				char msg[256]{};
				std::snprintf(
					msg, sizeof(msg),
					"Match setup mismatch with P%d (local stage=%u form=%u key=0x%016llx != peer stage=%u form=%u key=0x%016llx)",
					s + 1,
					static_cast<unsigned>(localEnv.stageId),
					static_cast<unsigned>(localEnv.stageForm),
					static_cast<unsigned long long>(localEnv.setupKey),
					static_cast<unsigned>(peerEnv.stageId),
					static_cast<unsigned>(peerEnv.stageForm),
					static_cast<unsigned long long>(peerEnv.setupKey));
				return std::string(msg);
			}
		}
		return std::nullopt;
	}

	// -------------------------------------------------------------------------
	// P0-5: CrossplayDigestV2 sub-digest exchange & mismatch attribution mask
	// (bit0=rng, bit1=glob, bits 2..9 = f0..f7)
	// -------------------------------------------------------------------------
	inline constexpr uint8_t kSetupActionDesyncDigestV2 = 0x54u;
	inline constexpr uint8_t kSetupActionDesyncAbort = 0x55u;
	inline constexpr uint8_t kSetupActionLrasAbort = 0x56u;
	inline constexpr size_t kDesyncDigestV2WireBytes = 22u;
	inline constexpr size_t kDesyncDigestV3WireBytes = 175u;
	inline constexpr size_t kDesyncAbortWireBytes = 12u;
	inline constexpr size_t kLrasAbortWireBytes = 8u;

	struct LrasAbortNotice
	{
		int32_t frame = -1;
		int32_t peerSlot = -1; // Authenticated sender slot (0..7) on receive
		uint8_t flags = 0u;
		bool valid = false;
	};

	inline bool EncodeLrasAbortWire(int32_t frame,
	                                uint8_t flags,
	                                std::array<uint8_t, kLrasAbortWireBytes>& out) noexcept
	{
		if (frame < 0)
			return false;
		out[0] = 'L';
		out[1] = 'A';
		out[2] = 1u;
		out[3] = flags;
		const uint32_t f = static_cast<uint32_t>(frame);
		out[4] = static_cast<uint8_t>((f >> 24u) & 0xFFu);
		out[5] = static_cast<uint8_t>((f >> 16u) & 0xFFu);
		out[6] = static_cast<uint8_t>((f >> 8u) & 0xFFu);
		out[7] = static_cast<uint8_t>(f & 0xFFu);
		return true;
	}

	inline bool DecodeLrasAbortWire(const uint8_t* data, size_t len, LrasAbortNotice& out) noexcept
	{
		out = LrasAbortNotice{};
		if (data == nullptr || len < kLrasAbortWireBytes ||
		    data[0] != 'L' || data[1] != 'A' || data[2] != 1u)
		{
			return false;
		}
		const uint32_t f =
			(static_cast<uint32_t>(data[4]) << 24u) |
			(static_cast<uint32_t>(data[5]) << 16u) |
			(static_cast<uint32_t>(data[6]) << 8u) |
			static_cast<uint32_t>(data[7]);
		if (f > 10000000u)
			return false;
		out.flags = data[3];
		out.frame = static_cast<int32_t>(f);
		out.valid = true;
		return true;
	}

	struct DesyncAbortNotice
	{
		int32_t frame = -1;
		int32_t peerSlot = -1; // Authenticated sender slot (0..7) on receive
		uint32_t recoveryCount = 0u;
		uint8_t flags = 0u;
		bool valid = false;
	};

	inline bool EncodeDesyncAbortWire(int32_t frame,
	                                  uint32_t recoveryCount,
	                                  uint8_t flags,
	                                  std::array<uint8_t, kDesyncAbortWireBytes>& out) noexcept
	{
		if (frame < 0)
			return false;
		out[0] = 'D';
		out[1] = 'A';
		out[2] = 1u;
		out[3] = flags;
		const uint32_t f = static_cast<uint32_t>(frame);
		out[4] = static_cast<uint8_t>((f >> 24u) & 0xFFu);
		out[5] = static_cast<uint8_t>((f >> 16u) & 0xFFu);
		out[6] = static_cast<uint8_t>((f >> 8u) & 0xFFu);
		out[7] = static_cast<uint8_t>(f & 0xFFu);
		out[8] = static_cast<uint8_t>((recoveryCount >> 24u) & 0xFFu);
		out[9] = static_cast<uint8_t>((recoveryCount >> 16u) & 0xFFu);
		out[10] = static_cast<uint8_t>((recoveryCount >> 8u) & 0xFFu);
		out[11] = static_cast<uint8_t>(recoveryCount & 0xFFu);
		return true;
	}

	inline bool DecodeDesyncAbortWire(const uint8_t* data, size_t len, DesyncAbortNotice& out) noexcept
	{
		out = DesyncAbortNotice{};
		if (data == nullptr || len < kDesyncAbortWireBytes ||
		    data[0] != 'D' || data[1] != 'A' || data[2] != 1u)
		{
			return false;
		}
		const uint32_t f =
			(static_cast<uint32_t>(data[4]) << 24u) |
			(static_cast<uint32_t>(data[5]) << 16u) |
			(static_cast<uint32_t>(data[6]) << 8u) |
			static_cast<uint32_t>(data[7]);
		if (f > 10000000u)
			return false;
		out.flags = data[3];
		out.frame = static_cast<int32_t>(f);
		out.recoveryCount =
			(static_cast<uint32_t>(data[8]) << 24u) |
			(static_cast<uint32_t>(data[9]) << 16u) |
			(static_cast<uint32_t>(data[10]) << 8u) |
			static_cast<uint32_t>(data[11]);
		out.valid = true;
		return true;
	}

	inline constexpr bool ShouldAcceptRemoteDesyncActionForMatch(
		uint32_t pktMatchIndex, uint32_t activeMatchIndex) noexcept
	{
		return pktMatchIndex == activeMatchIndex;
	}

	inline constexpr uint32_t ResolveDesyncActionOutboundMatchIndex(
		uint8_t actionKind, uint32_t requestedMatchIndex, uint32_t activeMatchIndex) noexcept
	{
		if ((actionKind == kSetupActionDesyncAbort ||
		     actionKind == kSetupActionDesyncDigestV2 ||
		     actionKind == kSetupActionLrasAbort) &&
		    requestedMatchIndex == 0u)
		{
			return activeMatchIndex;
		}
		return requestedMatchIndex;
	}

	// BrawlOnline / Slippi online timeout parity (refs/brawlonline.net Timeouts.h):
	// - In-match silence: the session halts `input_delay + 7 + 1` frames after the last remote
	//   input and disconnects on the 421st consecutive halted frame ((delay + 429) * 16683us,
	//   7191ms at default delay 2).
	// - Pre-Frame-0 never-heard grace: 20s before dropping a peer that never reached Frame 0
	//   (explicit peer kDisconnect still aborts in < 1 ms).
	inline constexpr int kPeerSilenceRollbackMaxFrames = 7;
	inline constexpr int kPeerSilenceStallDisconnectFrames = 60 * 7 + 1;
	inline constexpr uint32_t kPeerSilenceFrameUs = 16683u;
	inline constexpr uint32_t kPeerNeverHeardTimeoutMs = 20'000u;
	inline constexpr uint64_t kPeerNeverHeardTimeoutUs =
		static_cast<uint64_t>(kPeerNeverHeardTimeoutMs) * 1000ull;

	inline constexpr uint32_t PeerSilenceTimeoutMs(int inputDelay) noexcept
	{
		const int clampedDelay = (inputDelay < 0) ? 0 : inputDelay;
		const int frames = clampedDelay + kPeerSilenceRollbackMaxFrames + 1 +
		                   kPeerSilenceStallDisconnectFrames;
		return static_cast<uint32_t>((static_cast<uint64_t>(frames) * kPeerSilenceFrameUs + 999ull) / 1000ull);
	}
	static_assert(PeerSilenceTimeoutMs(2) == 7191u);

	inline constexpr uint64_t PeerSilenceTimeoutUs(int inputDelay) noexcept
	{
		return static_cast<uint64_t>(PeerSilenceTimeoutMs(inputDelay)) * 1000ull;
	}

	// Computes the Frame-0 ready barrier timeout in microseconds: preserves short custom
	// test timeouts (< 5s), while widening production timeouts to >= PEER_NEVER_HEARD_TIMEOUT_MS
	// (20s) so asymmetric cold-shader / slow-HDD BattleScene loads do not time out prematurely
	// at Frame 0. Explicit peer kDisconnect still aborts the barrier immediately in < 1 ms.
	inline constexpr uint64_t ComputeFrame0BarrierTimeoutUs(uint64_t disconnectTimeoutUs) noexcept
	{
		if (disconnectTimeoutUs == 0u)
			return kPeerNeverHeardTimeoutUs;
		if (disconnectTimeoutUs < 5'000'000ull)
			return disconnectTimeoutUs;
		return (disconnectTimeoutUs > kPeerNeverHeardTimeoutUs) ? disconnectTimeoutUs : kPeerNeverHeardTimeoutUs;
	}

	// Maximum Frame-0 barrier ceiling when every missing peer's transport (RelayClient keepalive
	// or authenticated S4NT setup/heartbeat RX) is actively alive (e.g. cold shader compile or
	// slow HDD Game 2 load), and freshness window for considering a peer's transport alive.
	inline constexpr uint64_t kFrame0BarrierLiveTransportMaxTimeoutUs = 40'000'000ull;
	inline constexpr uint64_t kFrame0BarrierLivenessFreshUs = 5'000'000ull;

	// Pure transport-liveness-aware Frame-0 barrier timeout check:
	// - Keeps fast abort at `baseTimeoutUs` whenever any missing peer's transport goes dark.
	// - Widens ceiling to `liveTransportMaxTimeoutUs` (default 40s) ONLY while all missing
	//   peers remain actively alive on transport (preserving short <5s custom unit-test timeouts
	//   unless an explicit custom live ceiling is supplied).
	inline constexpr bool ShouldTimeoutFrame0Barrier(
		uint64_t elapsedUs,
		uint64_t baseTimeoutUs,
		bool allMissingPeersTransportAlive,
		uint64_t liveTransportMaxTimeoutUs = kFrame0BarrierLiveTransportMaxTimeoutUs) noexcept
	{
		if (elapsedUs < baseTimeoutUs)
			return false;
		if (!allMissingPeersTransportAlive)
			return true;
		if (baseTimeoutUs < 5'000'000ull &&
		    liveTransportMaxTimeoutUs == kFrame0BarrierLiveTransportMaxTimeoutUs)
		{
			return true;
		}
		const uint64_t ceilingUs = (liveTransportMaxTimeoutUs > baseTimeoutUs)
			? liveTransportMaxTimeoutUs
			: baseTimeoutUs;
		return elapsedUs >= ceilingUs;
	}

	struct DesyncDigestV2Summary
	{
		int32_t frame = -1;
		int32_t peerSlot = -1; // Authenticated sender slot (0..7) on receive
		uint32_t rngCrc = 0u;
		uint32_t globalCrc = 0u;
		uint32_t f0Crc = 0u;
		uint32_t f1Crc = 0u;
		std::array<uint32_t, 8> fighterCrcs{};
		std::array<std::array<uint16_t, 8>, 8> fighterSubCrc16{};
		uint8_t slotCount = 2u;
		bool hasExtendedSlots = false;
		bool hasSubFields = false;
		bool valid = false;
	};

	inline bool EncodeDesyncDigestV2Wire(const DesyncDigestV2Summary& d,
	                                     std::array<uint8_t, kDesyncDigestV2WireBytes>& out) noexcept
	{
		if (!d.valid || d.frame < 0)
			return false;
		out[0] = 'D';
		out[1] = '2';
		auto putBe32 = [&](size_t off, uint32_t v) noexcept {
			out[off + 0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			out[off + 1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			out[off + 2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			out[off + 3] = static_cast<uint8_t>(v & 0xFFu);
		};
		const uint32_t f0 = (d.hasExtendedSlots && d.f0Crc == 0u) ? d.fighterCrcs[0] : d.f0Crc;
		const uint32_t f1 = (d.hasExtendedSlots && d.f1Crc == 0u) ? d.fighterCrcs[1] : d.f1Crc;
		putBe32(2u, static_cast<uint32_t>(d.frame));
		putBe32(6u, d.rngCrc);
		putBe32(10u, d.globalCrc);
		putBe32(14u, f0);
		putBe32(18u, f1);
		return true;
	}

	inline bool EncodeDesyncDigestV3Wire(const DesyncDigestV2Summary& d,
	                                     std::array<uint8_t, kDesyncDigestV3WireBytes>& out) noexcept
	{
		if (!d.valid || d.frame < 0)
			return false;
		out.fill(0u);
		out[0] = 'D';
		out[1] = '3';
		auto putBe32 = [&](size_t off, uint32_t v) noexcept {
			out[off + 0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
			out[off + 1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
			out[off + 2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			out[off + 3] = static_cast<uint8_t>(v & 0xFFu);
		};
		auto putBe16 = [&](size_t off, uint16_t v) noexcept {
			out[off + 0] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
			out[off + 1] = static_cast<uint8_t>(v & 0xFFu);
		};
		putBe32(2u, static_cast<uint32_t>(d.frame));
		putBe32(6u, d.rngCrc);
		putBe32(10u, d.globalCrc);
		const uint8_t slots = std::min<uint8_t>(d.slotCount, 8u);
		out[14] = static_cast<uint8_t>((slots & 0x0Fu) | (d.hasSubFields ? 0x10u : 0x00u));
		std::array<uint32_t, 8> fc = d.fighterCrcs;
		if (!d.hasExtendedSlots)
		{
			fc[0] = d.f0Crc;
			fc[1] = d.f1Crc;
		}
		else
		{
			if (d.f0Crc != 0u && fc[0] == 0u) fc[0] = d.f0Crc;
			if (d.f1Crc != 0u && fc[1] == 0u) fc[1] = d.f1Crc;
		}
		for (size_t s = 0u; s < 8u; ++s)
			putBe32(15u + s * 4u, fc[s]);
		for (size_t s = 0u; s < 8u; ++s)
		{
			for (size_t k = 0u; k < 8u; ++k)
				putBe16(47u + (s * 8u + k) * 2u, d.fighterSubCrc16[s][k]);
		}
		return true;
	}

	inline bool DecodeDesyncDigestV2Wire(const uint8_t* data, size_t len, DesyncDigestV2Summary& out) noexcept
	{
		out = DesyncDigestV2Summary{};
		if (data == nullptr || len < kDesyncDigestV2WireBytes || data[0] != 'D')
			return false;
		auto getBe32 = [&](size_t off) noexcept -> uint32_t {
			return (static_cast<uint32_t>(data[off + 0]) << 24u) |
			       (static_cast<uint32_t>(data[off + 1]) << 16u) |
			       (static_cast<uint32_t>(data[off + 2]) << 8u) |
			       static_cast<uint32_t>(data[off + 3]);
		};
		auto getBe16 = [&](size_t off) noexcept -> uint16_t {
			return static_cast<uint16_t>((static_cast<uint16_t>(data[off + 0]) << 8u) |
			                             static_cast<uint16_t>(data[off + 1]));
		};
		if (data[1] == '3' && len >= kDesyncDigestV3WireBytes)
		{
			const uint32_t rawFrame = getBe32(2u);
			if (rawFrame > 10000000u)
				return false;
			out.frame = static_cast<int32_t>(rawFrame);
			out.rngCrc = getBe32(6u);
			out.globalCrc = getBe32(10u);
			const uint8_t flags = data[14];
			out.slotCount = std::min<uint8_t>(static_cast<uint8_t>(flags & 0x0Fu), 8u);
			out.hasSubFields = ((flags & 0x10u) != 0u);
			for (size_t s = 0u; s < 8u; ++s)
				out.fighterCrcs[s] = getBe32(15u + s * 4u);
			out.f0Crc = out.fighterCrcs[0];
			out.f1Crc = out.fighterCrcs[1];
			if (out.hasSubFields)
			{
				for (size_t s = 0u; s < 8u; ++s)
				{
					for (size_t k = 0u; k < 8u; ++k)
						out.fighterSubCrc16[s][k] = getBe16(47u + (s * 8u + k) * 2u);
				}
			}
			out.hasExtendedSlots = true;
			out.valid = true;
			return true;
		}
		if (data[1] != '2')
			return false;
		const uint32_t rawFrame = getBe32(2u);
		if (rawFrame > 10000000u)
			return false;
		out.frame = static_cast<int32_t>(rawFrame);
		out.rngCrc = getBe32(6u);
		out.globalCrc = getBe32(10u);
		out.f0Crc = getBe32(14u);
		out.f1Crc = getBe32(18u);
		out.fighterCrcs[0] = out.f0Crc;
		out.fighterCrcs[1] = out.f1Crc;
		out.slotCount = 2u;
		out.hasExtendedSlots = false;
		out.hasSubFields = false;
		out.valid = true;
		return true;
	}

	inline constexpr uint32_t ComputeCrossplayDigestMismatchMask(
		const DesyncDigestV2Summary& localDigest,
		const DesyncDigestV2Summary& remoteDigest) noexcept
	{
		uint32_t mask = 0u;
		if (localDigest.rngCrc != remoteDigest.rngCrc)
			mask |= (1u << 0u);
		if (localDigest.globalCrc != remoteDigest.globalCrc)
			mask |= (1u << 1u);
		const bool extBoth = localDigest.hasExtendedSlots && remoteDigest.hasExtendedSlots;
		if (localDigest.f0Crc != remoteDigest.f0Crc ||
		    (extBoth && localDigest.fighterCrcs[0] != remoteDigest.fighterCrcs[0]))
			mask |= (1u << 2u);
		if (localDigest.f1Crc != remoteDigest.f1Crc ||
		    (extBoth && localDigest.fighterCrcs[1] != remoteDigest.fighterCrcs[1]))
			mask |= (1u << 3u);
		if (extBoth)
		{
			for (uint32_t s = 2u; s < 8u; ++s)
			{
				if (localDigest.fighterCrcs[s] != remoteDigest.fighterCrcs[s])
					mask |= (1u << (s + 2u));
			}
		}
		return mask;
	}

	inline constexpr uint8_t ComputeFighterSubFieldMismatchMask(
		const DesyncDigestV2Summary& localDigest,
		const DesyncDigestV2Summary& remoteDigest,
		uint8_t slot) noexcept
	{
		if (!localDigest.hasSubFields || !remoteDigest.hasSubFields || slot >= 8u)
			return 0u;
		uint8_t mask = 0u;
		for (uint8_t k = 0u; k < 8u; ++k)
		{
			if (localDigest.fighterSubCrc16[slot][k] != remoteDigest.fighterSubCrc16[slot][k])
				mask |= static_cast<uint8_t>(1u << k);
		}
		return mask;
	}

	inline std::string FormatFighterSubFieldMismatchFlags(uint8_t subMask)
	{
		static constexpr const char* kNames[8] = {
			"dmg", "ctrl", "pos", "stat", "kin", "gnd", "mot", "can"
		};
		std::string out;
		for (uint8_t k = 0u; k < 8u; ++k)
		{
			if ((subMask & static_cast<uint8_t>(1u << k)) == 0u)
				continue;
			if (!out.empty())
				out.push_back(',');
			out.append(kNames[k]);
		}
		return out;
	}

	void ResetLastWiiuNetDesyncDiagnostics() noexcept;
	bool GetLastWiiuNetDesyncFrame(int32_t& frameOut) noexcept;
	bool GetLastWiiuNetDesyncPeerSlot(int32_t& peerSlotOut) noexcept;
	bool GetLastWiiuNetRemoteDesyncAbort(int32_t& frameOut, int32_t& peerSlotOut) noexcept;
	void RecordWiiuNetRemoteDesyncAbortForTest(int32_t fromSlot, int32_t frame) noexcept;
	bool GetLastWiiuNetRemoteLrasAbort(int32_t& frameOut, int32_t& peerSlotOut) noexcept;
	void RecordWiiuNetRemoteLrasAbortForTest(int32_t fromSlot, int32_t frame) noexcept;
	bool GetLastWiiuNetRemoteDesyncDigest(DesyncDigestV2Summary& out) noexcept;
	bool GetLastWiiuNetRemoteDesyncDigestForPeer(int32_t peerSlot, DesyncDigestV2Summary& out) noexcept;

	// Local pre-wire GC Trigger Fix policy (hard-locked OFF on Vanilla; updated by ForGlorySmash4Extensions).
	void SetLocalGcTriggerFixPolicy(bool effectiveEnabled, uint8_t threshold) noexcept;
	bool IsLocalGcTriggerFixEffective() noexcept;
	uint8_t GetLocalGcTriggerFixThreshold() noexcept;

	// Computes the exact target future frame for InputSuggest / kEarlyInput packets,
	// matching RollbackSession::submit_local_input() (`current_frame_ + local_delay`).
	inline constexpr int32_t ComputeEarlyInputTargetFrame(int32_t currentFrame, int32_t localDelay) noexcept
	{
		const int64_t f = (currentFrame > 0) ? static_cast<int64_t>(currentFrame) : 0ll;
		const int64_t d = static_cast<int64_t>(std::clamp<int32_t>(localDelay, 0, wiiunet::kMaxLocalDelay));
		const int64_t sum = f + d;
		return (sum > static_cast<int64_t>(std::numeric_limits<int32_t>::max()))
			? std::numeric_limits<int32_t>::max()
			: static_cast<int32_t>(sum);
	}

	// Encodes kEarlyInput packet flags cleanly from GenericFollowUpThrottle's `isFollowUp`
	// bit (never leaking InputBlob's `kInputFlagConnected` bit into kEarlyFlagFollowUp).
	inline constexpr uint8_t ComputeEarlyInputFlags(bool isFollowUp) noexcept
	{
		return isFollowUp ? wiiunet::kEarlyFlagFollowUp : 0u;
	}

	// Computes the target frame for an event-driven 1000 Hz hardware/mapped report
	// (BrawlOnline InputSuggest.cpp: k = max(1, ceil((now - lastSubmit) / period)), capped at k <= 2).
	// Since RollbackSession::current_frame() already points to the upcoming live frame after the
	// previous StepSession completed, k=1 maps to baseTarget, k=2 (single-frame hitch past 1 period)
	// maps to baseTarget + 1, and k > 2 (stall/pause) returns false to avoid stale predictions.
	inline bool ComputeAsyncEarlyTargetFrame(int32_t currentFrame,
	                                         int32_t localDelay,
	                                         uint64_t nowUs,
	                                         uint64_t lastLiveSubmitUs,
	                                         uint64_t periodUs,
	                                         int32_t& outTargetFrame) noexcept
	{
		const int32_t baseTarget = ComputeEarlyInputTargetFrame(currentFrame, localDelay);
		if (lastLiveSubmitUs == 0ull || nowUs <= lastLiveSubmitUs || periodUs == 0ull)
		{
			outTargetFrame = baseTarget;
			return true;
		}
		const uint64_t elapsedUs = nowUs - lastLiveSubmitUs;
		const uint64_t k = (elapsedUs + periodUs - 1ull) / periodUs;
		if (k > 2ull)
			return false;
		const int64_t target64 = static_cast<int64_t>(baseTarget) + static_cast<int64_t>(k - 1ull);
		outTargetFrame = (target64 > static_cast<int64_t>(std::numeric_limits<int32_t>::max()))
			? std::numeric_limits<int32_t>::max()
			: static_cast<int32_t>(target64);
		return true;
	}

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

	// Pure BrawlOnline-parity own-late detector (LATE_MS = 2.0 ms) excluding frames preceded
	// by rollbacks, network stalls, or discrete catchup. Compares frame completion against
	// max(prevPeriodUs, baseUs) so catchup speedup never falsely penalizes a healthy 60 FPS PC.
	inline bool IsLocalFrameOwnLateUs(uint64_t nowEntryUs,
	                                  uint64_t prevDueUs,
	                                  uint64_t prevPeriodUs,
	                                  uint64_t baseUs,
	                                  bool prevHadRollbackOrStall,
	                                  uint64_t lateMarginUs = 2000ull) noexcept
	{
		if (prevHadRollbackOrStall || prevDueUs == 0u)
			return false;
		const uint64_t clampedBase = (baseUs > 0u) ? baseUs : 16683ull;
		const uint64_t refPeriod = std::max(prevPeriodUs, clampedBase);
		const uint64_t targetDue = prevDueUs + refPeriod;
		return (nowEntryUs > targetDue) && ((nowEntryUs - targetDue) > lateMarginUs);
	}

	// Anchors own_late evaluation to the actual wall start of the live frame ONLY when the
	// frame started late because of prior-frame rollback/stall overrun debt (so a healthy
	// 6 ms follow-up frame on a fast PC is never marked own_late, while a genuine 55-57 FPS
	// slow PC still accumulates against its anchored scheduledDueUs and triggers own_late).
	inline constexpr uint64_t ComputeEffectiveOwnLateDueUs(uint64_t scheduledDueUs,
	                                                       uint64_t actualFrameStartUs,
	                                                       bool inheritedRollbackDebt) noexcept
	{
		return (inheritedRollbackDebt && actualFrameStartUs > scheduledDueUs)
			? actualFrameStartUs
			: scheduledDueUs;
	}

	// Any frame preceded by an actual prepaid rollback (or an overrun) is excluded from own_late
	// (matching BrawlOnline GameplaySession.cpp late_after_rollback), while a false-alarm early
	// wake with zero executed resim frames preserves normal own_late detection.
	inline constexpr bool ShouldExcludePrepaidFromOwnLate(bool overran,
	                                                      uint32_t prepaidResimFrames) noexcept
	{
		return overran || (prepaidResimFrames > 0u);
	}

	// Host audio slow-pace rate gating (Bug #465):
	// Keep online rollback BGM strictly pitch-locked (+/-0.5%) across brief or mild
	// peer_follow dips (55-58 FPS VFX / hitstun / red-spark frames). Only leave unity
	// 1.0x audio pacing when sustained slowdown drops below 0.88x (~52.7 FPS) for at
	// least 1.5 s consecutive playback, with clean 0.93x / 0.5 s hysteresis on release.
	inline constexpr double kHostAudioSlowPaceEngageThreshold = 0.88;
	inline constexpr double kHostAudioSlowPaceReleaseThreshold = 0.93;
	inline constexpr uint64_t kHostAudioSlowPaceEngagePersistUs = 1'500'000ull;
	inline constexpr uint64_t kHostAudioSlowPaceReleasePersistUs = 500'000ull;
	inline constexpr uint64_t kHostAudioSlowPaceMaxStepDtUs = 100'000ull;

	inline double ComputeRawHostAudioSlowPaceScale(bool followingPeer,
	                                               double followSpeedScale,
	                                               bool localBehind,
	                                               double localEstimatedFps,
	                                               uint64_t baseUs = 16683ull) noexcept
	{
		if (followingPeer && std::isfinite(followSpeedScale) && followSpeedScale > 0.0 &&
		    followSpeedScale < 1.0)
		{
			return std::clamp(followSpeedScale, 0.50, 1.0);
		}
		if (localBehind && std::isfinite(localEstimatedFps) && localEstimatedFps > 0.0)
		{
			const double periodS = static_cast<double>((baseUs > 0ull) ? baseUs : 16683ull) / 1e6;
			const double localScale = localEstimatedFps * periodS;
			if (std::isfinite(localScale) && localScale > 0.0 && localScale < 1.0)
			{
				return std::clamp(localScale, 0.50, 1.0);
			}
		}
		return 1.0;
	}

	inline double ResolveHostAudioSlowPaceRate(bool followingPeer,
	                                           double followSpeedScale,
	                                           bool localBehind,
	                                           double localEstimatedFps,
	                                           uint64_t baseUs = 16683ull) noexcept
	{
		const double rawScale = ComputeRawHostAudioSlowPaceScale(
			followingPeer, followSpeedScale, localBehind, localEstimatedFps, baseUs);
		return (rawScale < kHostAudioSlowPaceEngageThreshold) ? rawScale : 1.0;
	}

	// Stateful persistence + hysteresis gate for online host audio slow-pace engagement.
	// Clamps per-step dt accumulation to kHostAudioSlowPaceMaxStepDtUs (100 ms) so a single
	// long shader/OS freeze stall cannot spoof 1.5 s of sustained slow-PC playback, and
	// sub-ms prepaid resim re-entries never double-count elapsed time.
	class HostAudioSlowPaceGate
	{
	public:
		void Reset() noexcept
		{
			m_engaged = false;
			m_hasLastUpdate = false;
			m_lastUpdateUs = 0ull;
			m_slowAccumUs = 0ull;
			m_recoverAccumUs = 0ull;
		}

		bool IsEngaged() const noexcept { return m_engaged; }
		uint64_t SlowAccumUs() const noexcept { return m_slowAccumUs; }

		double Update(uint64_t nowUs,
		              bool followingPeer,
		              double followSpeedScale,
		              bool localBehind,
		              double localEstimatedFps,
		              uint64_t baseUs = 16683ull) noexcept
		{
			const double rawScale = ComputeRawHostAudioSlowPaceScale(
				followingPeer, followSpeedScale, localBehind, localEstimatedFps, baseUs);

			uint64_t clampedDt = 0ull;
			if (m_hasLastUpdate && nowUs > m_lastUpdateUs)
				clampedDt = std::min<uint64_t>(nowUs - m_lastUpdateUs, kHostAudioSlowPaceMaxStepDtUs);
			m_lastUpdateUs = nowUs;
			m_hasLastUpdate = true;

			if (!m_engaged)
			{
				if (rawScale < kHostAudioSlowPaceEngageThreshold)
				{
					m_slowAccumUs += clampedDt;
					if (m_slowAccumUs >= kHostAudioSlowPaceEngagePersistUs)
					{
						m_engaged = true;
						m_recoverAccumUs = 0ull;
					}
				}
				else
				{
					m_slowAccumUs = 0ull;
				}
			}
			else
			{
				if (rawScale >= kHostAudioSlowPaceReleaseThreshold)
				{
					m_recoverAccumUs += clampedDt;
					if (m_recoverAccumUs >= kHostAudioSlowPaceReleasePersistUs)
					{
						m_engaged = false;
						m_slowAccumUs = 0ull;
						m_recoverAccumUs = 0ull;
					}
				}
				else
				{
					m_recoverAccumUs = 0ull;
				}
			}

			return m_engaged ? std::clamp(rawScale, 0.50, 1.0) : 1.0;
		}

	private:
		bool m_engaged = false;
		bool m_hasLastUpdate = false;
		uint64_t m_lastUpdateUs = 0ull;
		uint64_t m_slowAccumUs = 0ull;
		uint64_t m_recoverAccumUs = 0ull;
	};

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
			// Cap single-frame startup HardTimeSync hold to at most 1 extra frame (<= 33.4 ms)
			// so multi-frame catch-up spreads cleanly across ticks without 67-84 ms wall freezes
			// or AudioLatencyRing underruns.
			constexpr uint64_t kMaxSingleHardSyncExtraFrames = 1ull;
			const uint64_t extraFrames = std::min<uint64_t>(
				static_cast<uint64_t>(hardSyncStallFrames), kMaxSingleHardSyncExtraFrames);
			return clampedBase * (1ull + extraFrames);
		}
		if (discreteCatchupFrame)
		{
			return 0ull;
		}
		if (followingPeer && std::isfinite(speedScale) && speedScale > 0.0 && speedScale < 0.999)
		{
			const double safeScale = std::clamp(speedScale, 0.50, 1.0);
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

	// Returns true iff raw S4NT datagram is a PacketType::kEarlyInput carrying an InputSuggest v2
	// confirmed-frame piggyback trailer (kEarlyFlagHasPiggyback at payload byte +5).
	inline bool IsPiggybackedEarlyInputDatagram(const uint8_t* data, size_t len) noexcept
	{
		if (!data || len < wiiunet::kWireHeaderBytes + wiiunet::kEarlyHeaderPrefixBytes)
			return false;
		if (static_cast<wiiunet::PacketType>(data[5]) != wiiunet::PacketType::kEarlyInput)
			return false;
		return (data[wiiunet::kWireHeaderBytes + 5u] & wiiunet::kEarlyFlagHasPiggyback) != 0u;
	}

	inline bool PacketDeferrableUnderHoldRx(const uint8_t* data, size_t len) noexcept
	{
		if (!data || len < wiiunet::kWireHeaderBytes)
			return false;
		const auto type = static_cast<wiiunet::PacketType>(data[5]);
		return type == wiiunet::PacketType::kInput ||
		       type == wiiunet::PacketType::kBundle ||
		       IsPiggybackedEarlyInputDatagram(data, len);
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

	// Decides whether PaceAndSampleSubframe should pre-pay a pending rollback immediately.
	// - In 2P matches (numPlayers <= 2), there is only one remote peer and wiiunet applies
	//   redundant frame bundles atomically per packet. Once LatteThread has finished publishing
	//   live Frame N-1 (!prevLiveGpuSwapPending), start immediately whenever remUs > 500 us to
	//   use 100% of remaining sleep slack. While LatteThread is STILL drawing live Frame N-1
	//   (prevLiveGpuSwapPending == true), wait until remUs <= leadUs so Frame N-1 finishes and
	//   presents cleanly with zero GPU drain spin and extra packet coalescing.
	// - In 3P-8P matches, account for both fixed restore + per-frame resim cost and measured
	//   emaBurstMs (up to 15.5 ms) so multi-frame resims finish before the live frame deadline
	//   while keeping brief coalescing slack on small 1-frame rollbacks.
	inline bool ResolvePrepaidRollbackWakeUs(int numPlayers,
	                                         int32_t pendingRollbackFrames,
	                                         uint64_t remUs,
	                                         double emaResimUs,
	                                         double emaBurstMs,
	                                         uint64_t& outWakeLeadUs,
	                                         bool prevLiveGpuSwapPending = false) noexcept
	{
		outWakeLeadUs = 0ull;
		if (pendingRollbackFrames <= 0 || remUs <= 500ull)
			return false;
		if (numPlayers <= 2 && !prevLiveGpuSwapPending)
		{
			outWakeLeadUs = remUs;
			return true;
		}
		const double safeEma = (std::isfinite(emaResimUs) && emaResimUs > 0.0)
			? std::clamp(emaResimUs, 100.0, 8000.0)
			: 1500.0;
		const double modelUs = static_cast<double>(pendingRollbackFrames) * safeEma + 2500.0;
		const double burstUs = (std::isfinite(emaBurstMs) && emaBurstMs > 0.0)
			? (std::clamp(emaBurstMs, 2.0, 15.5) * 1000.0 + 1500.0)
			: 0.0;
		const double raw = std::max(modelUs, burstUs);
		const uint64_t leadUs = (!std::isfinite(raw) || raw <= 0.0)
			? 2500ull
			: std::clamp<uint64_t>(static_cast<uint64_t>(std::llround(raw)), 2500ull, 15500ull);
		outWakeLeadUs = leadUs;
		return remUs <= leadUs;
	}

	inline uint64_t ClampDeferredLiveDueUs(uint64_t nowUs, uint64_t pendingLiveDueUs) noexcept
	{
		if (pendingLiveDueUs <= nowUs)
			return nowUs;
		if ((pendingLiveDueUs - nowUs) > 17000ull)
			return nowUs + 17000ull;
		return pendingLiveDueUs;
	}

	// Soft-slew rollback-overrun phase recovery constants:
	// - Bleed off minor (< 1 frame) overrun phase shifts smoothly across subsequent frames at
	//   <= kMaxOverrunSlewPerFrameUs (500 us/f = -3.0%, 16.183 ms/f) instead of snapping back
	//   all 3-5 ms in a single 12-13 ms crunch frame on Frame N+1 (0 ms added latency on clean
	//   frames, 0 extra rollback depth, exact long-term 59.941 FPS cadence).
	// - Cap cumulative deferred overrun debt strictly below 0.5 frame (8000 us) so sustained
	//   overrun bursts can never slip long-term pacing or drift out of sync with peers.
	inline constexpr uint64_t kMaxOverrunSlewPerFrameUs = 500ull;
	inline constexpr uint64_t kMaxOverrunRecoveryDebtUs = 8000ull;

	// Absorbs a minor (< baseUs) rollback overrun into bounded soft-slew recovery debt.
	// Returns the absorbed phase shift (<= min(overrunUs, remainingDebtHeadroom)).
	inline uint64_t AbsorbOverrunRecoveryDebtUs(uint64_t& ioOverrunDebtUs,
	                                            uint64_t overrunUs,
	                                            uint64_t baseUs = 16683ull,
	                                            uint64_t maxDebtUs = kMaxOverrunRecoveryDebtUs) noexcept
	{
		const uint64_t clampedBase = (baseUs > 0ull) ? baseUs : 16683ull;
		if (overrunUs == 0ull || overrunUs > clampedBase)
			return 0ull;
		const uint64_t capUs = std::min<uint64_t>(maxDebtUs, clampedBase);
		const uint64_t headroomUs = (ioOverrunDebtUs < capUs) ? (capUs - ioOverrunDebtUs) : 0ull;
		const uint64_t absorbedUs = std::min<uint64_t>(overrunUs, headroomUs);
		ioOverrunDebtUs += absorbedUs;
		return absorbedUs;
	}

	// Smoothly bleeds off deferred overrun recovery debt across normal paced frames without
	// stacking on top of negative wiiunet drift speed-up (paceDeltaUs < 0) or fighting positive
	// slowdown requests (paceDeltaUs > 0).
	inline uint64_t ApplyOverrunRecoverySlewUs(uint64_t periodUs,
	                                           uint64_t baseUs,
	                                           int32_t paceDeltaUs,
	                                           uint64_t& ioOverrunDebtUs,
	                                           uint64_t maxSlewPerFrameUs = kMaxOverrunSlewPerFrameUs) noexcept
	{
		if (ioOverrunDebtUs == 0ull || maxSlewPerFrameUs == 0ull || periodUs <= 1000ull)
			return periodUs;
		const uint64_t clampedBase = (baseUs > 0ull) ? baseUs : 16683ull;
		if (paceDeltaUs > 0)
		{
			// Local is already ahead of the peer and wiiunet wants to slow down: the overrun
			// phase shift already moved us closer to the peer, so forgive the debt instead of
			// speeding back up against wiiunet time sync.
			const uint64_t slowUs = static_cast<uint64_t>(paceDeltaUs);
			ioOverrunDebtUs = (ioOverrunDebtUs > slowUs) ? (ioOverrunDebtUs - slowUs) : 0ull;
			return periodUs;
		}
		const uint64_t alreadySpeedingUs =
			(paceDeltaUs < 0) ? static_cast<uint64_t>(-static_cast<int64_t>(paceDeltaUs)) : 0ull;
		if (alreadySpeedingUs >= ioOverrunDebtUs)
		{
			ioOverrunDebtUs = 0ull;
			return periodUs;
		}
		const uint64_t remainingAfterTs = ioOverrunDebtUs - alreadySpeedingUs;
		const uint64_t extraCap = (maxSlewPerFrameUs > alreadySpeedingUs)
			? (maxSlewPerFrameUs - alreadySpeedingUs)
			: 0ull;
		const uint64_t extraRepay = std::min<uint64_t>(remainingAfterTs, extraCap);
		ioOverrunDebtUs = remainingAfterTs - extraRepay;
		const uint64_t minPeriod = std::max<uint64_t>(
			1000ull, clampedBase - std::min<uint64_t>(maxSlewPerFrameUs, clampedBase / 2ull));
		const uint64_t target = (periodUs > extraRepay) ? (periodUs - extraRepay) : minPeriod;
		return std::max<uint64_t>(minPeriod, target);
	}

	// Selects the CPU-idle wait slice for PaceAndSampleSubframe so packets arriving in the
	// critical pre-overrun window (<= emaBurstMs + 2.5 ms before due) are picked up within
	// <= 500 us on high-resolution waitable timers instead of waiting up to 1000 us.
	// Returns 0 when the caller should enter the final sub-millisecond spin-tail approach.
	inline uint64_t ResolvePacingPollSliceUs(uint64_t remToWakeUs,
	                                         bool allowPrepaidRollback,
	                                         double emaBurstMs,
	                                         bool highResTimer) noexcept
	{
		const uint64_t finalApproachThresholdUs = (highResTimer && allowPrepaidRollback) ? 550ull : 1000ull;
		if (remToWakeUs <= finalApproachThresholdUs)
			return 0ull;
		uint64_t maxSliceUs = 1000ull;
		if (highResTimer && allowPrepaidRollback)
		{
			const double safeBurstMs = (std::isfinite(emaBurstMs) && emaBurstMs > 0.0)
				? std::clamp(emaBurstMs, 2.0, 12.0)
				: 5.5;
			const uint64_t critWindowUs = static_cast<uint64_t>(std::llround(safeBurstMs * 1000.0)) + 2500ull;
			if (remToWakeUs <= critWindowUs)
				maxSliceUs = 500ull;
		}
		const uint64_t headMarginUs = (highResTimer && allowPrepaidRollback) ? 500ull : 500ull;
		const uint64_t usableUs = (remToWakeUs > headMarginUs) ? (remToWakeUs - headMarginUs) : 0ull;
		return std::min<uint64_t>(usableUs, maxSliceUs);
	}

	// #324 + soft-slew recovery: Prepaid-rollback recovery calculator.
	// - On time (nowUs <= pendingLiveDueUs): folds only the incremental drift delta that arrived
	//   during the prepaid rollback burst (never double-applying priorPaceDeltaUs) and caps forward.
	// - Minor overrun (0 < nowUs - pendingLiveDueUs <= baseUs): absorbs up to the bounded debt
	//   headroom (<= kMaxOverrunRecoveryDebtUs) into `nextFrameWallUs` and returns it in
	//   `addedOverrunDebtUs` so subsequent frames smoothly bleed off the phase shift at
	//   <= 500 us/f instead of snapping back 3-5 ms in one 12-13 ms crunch frame on Frame N+1.
	//   Preserves `scheduledDueUs = pendingLiveDueUs` so opt-in PresentHold and subframe audits
	//   continue to see the true unshifted scheduled frame deadline (strictly monotonic, >= 0 elapsed).
	// - Severe overrun (nowUs - pendingLiveDueUs > baseUs): snaps anchor to `nowUs` cleanly.
	struct PrepaidDeferredRecovery
	{
		uint64_t nextFrameWallUs = 0ull;
		uint64_t scheduledDueUs = 0ull;
		uint64_t addedOverrunDebtUs = 0ull;
		bool overran = false;
		bool severeClamp = false;
	};

	inline PrepaidDeferredRecovery ResolvePrepaidDeferredDueUs(uint64_t nowUs,
	                                                           uint64_t pendingLiveDueUs,
	                                                           uint64_t baseUs,
	                                                           int32_t priorPaceDeltaUs = 0,
	                                                           int32_t livePaceDeltaUs = 0,
	                                                           uint64_t currentOverrunDebtUs = 0ull) noexcept
	{
		const uint64_t clampedBase = (baseUs > 0ull) ? baseUs : 16683ull;
		const uint64_t maxForwardUs = std::max<uint64_t>(clampedBase, 17000ull);
		PrepaidDeferredRecovery out{};
		if (pendingLiveDueUs == 0ull)
		{
			out.nextFrameWallUs = nowUs;
			out.scheduledDueUs = nowUs;
			return out;
		}
		if (nowUs > pendingLiveDueUs)
		{
			out.overran = true;
			const uint64_t overrunUs = nowUs - pendingLiveDueUs;
			if (overrunUs > clampedBase)
			{
				out.severeClamp = true;
				out.nextFrameWallUs = nowUs;
				out.scheduledDueUs = nowUs;
			}
			else
			{
				uint64_t debtCopy = currentOverrunDebtUs;
				const uint64_t absorbedUs = AbsorbOverrunRecoveryDebtUs(debtCopy, overrunUs, clampedBase);
				out.addedOverrunDebtUs = absorbedUs;
				out.nextFrameWallUs = pendingLiveDueUs + absorbedUs;
				out.scheduledDueUs = pendingLiveDueUs;
			}
			return out;
		}
		int64_t target = static_cast<int64_t>(pendingLiveDueUs);
		const int64_t deltaDiff = std::clamp<int64_t>(
			static_cast<int64_t>(livePaceDeltaUs) - static_cast<int64_t>(priorPaceDeltaUs),
			-500ll, 500ll);
		target += deltaDiff;
		if (target < static_cast<int64_t>(nowUs))
			target = static_cast<int64_t>(nowUs);
		const uint64_t cap = nowUs + maxForwardUs;
		out.nextFrameWallUs = std::min<uint64_t>(static_cast<uint64_t>(target), cap);
		out.scheduledDueUs = out.nextFrameWallUs;
		return out;
	}

	// #397: When PacedSleepLead wakes early and TryFlushPrepaidRollback() returns false
	// (misprediction resolved before flush), finish waiting the remaining sleep slack to
	// pendingLiveDueUs instead of sampling live input 1-12 ms early.
	inline constexpr bool ShouldFinishPendingPrepaidLiveWait(bool flushed,
	                                                         bool disconnected,
	                                                         bool stopRequested,
	                                                         uint64_t pendingLiveDueUs,
	                                                         uint64_t nowUs) noexcept
	{
		return !flushed && !disconnected && !stopRequested && pendingLiveDueUs > nowUs;
	}

	// Wave 2 (BrawlOnline ArmDeferredLocalInput / DeferredReadDueInRerun / TakeDeferredLocalInput):
	// When PacedSleepLead wakes early for a rollback burst, local input capture is deferred until
	// the frame's scheduled due instant. If a multi-frame prepaid rollback overruns dueUs mid-burst,
	// ShouldCaptureInRerun(nowUs) fires at the very first resim boundary >= dueUs so local input is
	// captured immediately at due time (preserving short taps & avoiding full-burst late-read error)
	// and committed unchanged before StepSession / CommitInput.
	struct DeferredLocalInputState
	{
		bool armed = false;
		bool captured = false;
		uint64_t targetFrame = 0ull;
		uint64_t dueUs = 0ull;
		PadInput capturedInput{};
		uint64_t capturedAtUs = 0ull;

		void Arm(uint64_t frame, uint64_t scheduledDueUs) noexcept
		{
			if (scheduledDueUs == 0ull)
			{
				Clear();
				return;
			}
			armed = true;
			captured = false;
			targetFrame = frame;
			dueUs = scheduledDueUs;
			capturedInput = PadInput{};
			capturedAtUs = 0ull;
		}

		bool ShouldCaptureInRerun(uint64_t nowUs) const noexcept
		{
			return armed && !captured && dueUs > 0ull && nowUs >= dueUs;
		}

		bool Capture(const PadInput& input, uint64_t nowUs) noexcept
		{
			if (!armed || captured)
				return false;
			capturedInput = input;
			capturedAtUs = nowUs;
			captured = true;
			return true;
		}

		bool TakeCaptured(uint64_t expectedFrame, PadInput& outInput, uint64_t* outCapturedDueUs = nullptr) noexcept
		{
			if (outCapturedDueUs)
				*outCapturedDueUs = 0ull;
			if (!armed || !captured)
			{
				Clear();
				return false;
			}
			const bool match = (targetFrame == expectedFrame);
			if (match)
			{
				outInput = capturedInput;
				if (outCapturedDueUs)
					*outCapturedDueUs = dueUs;
			}
			Clear();
			return match;
		}

		void Clear() noexcept
		{
			armed = false;
			captured = false;
			targetFrame = 0ull;
			dueUs = 0ull;
			capturedInput = PadInput{};
			capturedAtUs = 0ull;
		}
	};

	// #324: Zero-allocation fixed-bucket rollback pacing & spike telemetry snapshot.
	struct RollbackPerfSnapshot
	{
		uint64_t frameSamples = 0ull;
		double frameWallP50Ms = 0.0;
		double frameWallP95Ms = 0.0;
		double frameWallP99Ms = 0.0;
		double frameWallMaxMs = 0.0;
		uint64_t resimSamples = 0ull;
		double resimP95Ms = 0.0;
		double resimMaxMs = 0.0;
		uint64_t prepaidBursts = 0ull;
		uint64_t prepaidOverruns = 0ull;
		uint64_t prepaidSevereClamps = 0ull;
		uint64_t deferredMidRerunCaptures = 0ull;
		uint64_t holdRxDefers = 0ull;
		uint64_t discreteCatchups = 0ull;
		uint64_t slowPaceFrames = 0ull;
		double maxAbsFramesAhead = 0.0;
		uint64_t stallMaxMs = 0ull;
		uint64_t trigChatterL = 0ull;
		uint64_t trigChatterR = 0ull;
		uint64_t liveSimFrames = 0ull;
		uint64_t liveSwapsPublished = 0ull;
		uint64_t liveSwapsPresented = 0ull;
		uint64_t liveSwapsAborted = 0ull;
		uint64_t presentHoldNegElapsed = 0ull;
		uint32_t presentIntervalSamples = 0u;
		double presentIntervalP50Ms = 0.0;
		double presentIntervalP95Ms = 0.0;
		double presentIntervalP99Ms = 0.0;
		double presentIntervalMaxMs = 0.0;
	};

	class RollbackPerfTracker
	{
	public:
		// Frame wall bins: [0..39] = 0.5 ms (0..20 ms), [40..59] = 1.0 ms (20..40 ms),
		// [60..71] = 5.0 ms (40..100 ms), [72] = >100 ms.
		static constexpr size_t kFrameBuckets = 73u;
		// Resim burst bins: [0..39] = 0.25 ms (0..10 ms), [40..59] = 1.0 ms (10..30 ms),
		// [60..62] = 10.0 ms (30..60 ms), [63] = >60 ms.
		static constexpr size_t kResimBuckets = 64u;

		// Maximum low-gap frames for a rapid analog 1->0->1 trigger chatter cycle (<= 6f without digital click).
		static constexpr uint32_t kTriggerChatterMaxGapFrames = 6u;

		void Reset() noexcept
		{
			m_frameHist.fill(0u);
			m_resimHist.fill(0u);
			m_frameSamples = 0ull;
			m_maxFrameWallUs = 0ull;
			m_resimSamples = 0ull;
			m_maxResimUs = 0ull;
			m_prepaidBursts = 0ull;
			m_prepaidOverruns = 0ull;
			m_prepaidSevereClamps = 0ull;
			m_deferredMidRerunCaptures = 0ull;
			m_holdRxDefers = 0ull;
			m_discreteCatchups = 0ull;
			m_slowPaceFrames = 0ull;
			m_maxAbsFramesAhead = 0.0;
			m_stallMaxMs = 0ull;
			m_trigChatterL = {};
			m_trigChatterR = {};
		}

		void RecordFrameWallUs(uint64_t us) noexcept
		{
			++m_frameSamples;
			if (us > m_maxFrameWallUs)
				m_maxFrameWallUs = us;
			++m_frameHist[FrameBucket(us)];
		}

		void RecordResimUs(uint64_t us) noexcept
		{
			++m_resimSamples;
			if (us > m_maxResimUs)
				m_maxResimUs = us;
			++m_resimHist[ResimBucket(us)];
		}

		void NotePrepaidBurst(bool overran, bool severeClamp) noexcept
		{
			++m_prepaidBursts;
			if (overran)
				++m_prepaidOverruns;
			if (severeClamp)
				++m_prepaidSevereClamps;
		}

		void NoteDeferredMidRerunCapture() noexcept { ++m_deferredMidRerunCaptures; }

		void NoteHoldRxDefer() noexcept { ++m_holdRxDefers; }
		void NoteDiscreteCatchup() noexcept { ++m_discreteCatchups; }
		void NoteSlowPaceFrame() noexcept { ++m_slowPaceFrames; }

		void ObserveFramesAhead(float framesAhead) noexcept
		{
			if (!std::isfinite(framesAhead))
				return;
			const double absAhead = std::fabs(static_cast<double>(framesAhead));
			if (absAhead > m_maxAbsFramesAhead)
				m_maxAbsFramesAhead = absAhead;
		}

		void NoteStallMs(uint64_t stallMs) noexcept
		{
			if (stallMs > m_stallMaxMs)
				m_stallMaxMs = stallMs;
		}

		// Strictly read-only diagnostic counter for rapid analog trigger 1->0->1 bounce
		// (<= 6 frames gap without digital click) on L/R triggers. Never modifies inputs.
		void ObserveTriggerChatter(bool lAnalogActive, bool lDigitalClick,
		                           bool rAnalogActive, bool rDigitalClick) noexcept
		{
			m_trigChatterL.Observe(lAnalogActive, lDigitalClick);
			m_trigChatterR.Observe(rAnalogActive, rDigitalClick);
		}

		RollbackPerfSnapshot Snapshot() const noexcept
		{
			RollbackPerfSnapshot out{};
			out.frameSamples = m_frameSamples;
			out.frameWallMaxMs = static_cast<double>(m_maxFrameWallUs) / 1000.0;
			if (m_frameSamples > 0ull)
			{
				out.frameWallP50Ms = std::min(out.frameWallMaxMs, FramePercentileMs(0.50));
				out.frameWallP95Ms = std::min(out.frameWallMaxMs, FramePercentileMs(0.95));
				out.frameWallP99Ms = std::min(out.frameWallMaxMs, FramePercentileMs(0.99));
			}
			out.resimSamples = m_resimSamples;
			out.resimMaxMs = static_cast<double>(m_maxResimUs) / 1000.0;
			if (m_resimSamples > 0ull)
			{
				out.resimP95Ms = std::min(out.resimMaxMs, ResimPercentileMs(0.95));
			}
			out.prepaidBursts = m_prepaidBursts;
			out.prepaidOverruns = m_prepaidOverruns;
			out.prepaidSevereClamps = m_prepaidSevereClamps;
			out.deferredMidRerunCaptures = m_deferredMidRerunCaptures;
			out.holdRxDefers = m_holdRxDefers;
			out.discreteCatchups = m_discreteCatchups;
			out.slowPaceFrames = m_slowPaceFrames;
			out.maxAbsFramesAhead = m_maxAbsFramesAhead;
			out.stallMaxMs = m_stallMaxMs;
			out.trigChatterL = m_trigChatterL.count;
			out.trigChatterR = m_trigChatterR.count;
			return out;
		}

	private:
		static size_t FrameBucket(uint64_t us) noexcept
		{
			if (us < 20'000ull)
				return static_cast<size_t>(us / 500ull);
			if (us < 40'000ull)
				return 40u + static_cast<size_t>((us - 20'000ull) / 1000ull);
			if (us < 100'000ull)
				return 60u + static_cast<size_t>((us - 40'000ull) / 5000ull);
			return kFrameBuckets - 1u;
		}

		static double FrameBucketUpperMs(size_t idx, uint64_t maxUs) noexcept
		{
			if (idx < 40u)
				return static_cast<double>(idx + 1u) * 0.5;
			if (idx < 60u)
				return 20.0 + static_cast<double>(idx - 40u + 1u);
			if (idx < 72u)
				return 40.0 + static_cast<double>(idx - 60u + 1u) * 5.0;
			return static_cast<double>(maxUs) / 1000.0;
		}

		static size_t ResimBucket(uint64_t us) noexcept
		{
			if (us < 10'000ull)
				return static_cast<size_t>(us / 250ull);
			if (us < 30'000ull)
				return 40u + static_cast<size_t>((us - 10'000ull) / 1000ull);
			if (us < 60'000ull)
				return 60u + static_cast<size_t>((us - 30'000ull) / 10'000ull);
			return kResimBuckets - 1u;
		}

		static double ResimBucketUpperMs(size_t idx, uint64_t maxUs) noexcept
		{
			if (idx < 40u)
				return static_cast<double>(idx + 1u) * 0.25;
			if (idx < 60u)
				return 10.0 + static_cast<double>(idx - 40u + 1u);
			if (idx < 63u)
				return 30.0 + static_cast<double>(idx - 60u + 1u) * 10.0;
			return static_cast<double>(maxUs) / 1000.0;
		}

		double FramePercentileMs(double q) const noexcept
		{
			const uint64_t target = std::max<uint64_t>(
				1ull, static_cast<uint64_t>(std::ceil(q * static_cast<double>(m_frameSamples))));
			uint64_t acc = 0ull;
			for (size_t i = 0u; i < kFrameBuckets; ++i)
			{
				acc += m_frameHist[i];
				if (acc >= target)
					return FrameBucketUpperMs(i, m_maxFrameWallUs);
			}
			return static_cast<double>(m_maxFrameWallUs) / 1000.0;
		}

		double ResimPercentileMs(double q) const noexcept
		{
			const uint64_t target = std::max<uint64_t>(
				1ull, static_cast<uint64_t>(std::ceil(q * static_cast<double>(m_resimSamples))));
			uint64_t acc = 0ull;
			for (size_t i = 0u; i < kResimBuckets; ++i)
			{
				acc += m_resimHist[i];
				if (acc >= target)
					return ResimBucketUpperMs(i, m_maxResimUs);
			}
			return static_cast<double>(m_maxResimUs) / 1000.0;
		}

		struct TriggerChatterChannel
		{
			bool armedAfterHigh = false;
			uint32_t lowStreak = 0u;
			uint64_t count = 0ull;

			void Observe(bool analogActive, bool digitalClick) noexcept
			{
				if (digitalClick)
				{
					armedAfterHigh = false;
					lowStreak = 0u;
					return;
				}
				if (analogActive)
				{
					if (armedAfterHigh && lowStreak >= 1u && lowStreak <= kTriggerChatterMaxGapFrames)
						++count;
					armedAfterHigh = true;
					lowStreak = 0u;
				}
				else if (armedAfterHigh)
				{
					if (lowStreak < kTriggerChatterMaxGapFrames + 1u)
						++lowStreak;
					if (lowStreak > kTriggerChatterMaxGapFrames)
					{
						armedAfterHigh = false;
						lowStreak = 0u;
					}
				}
			}
		};

		std::array<uint32_t, kFrameBuckets> m_frameHist{};
		std::array<uint32_t, kResimBuckets> m_resimHist{};
		uint64_t m_frameSamples = 0ull;
		uint64_t m_maxFrameWallUs = 0ull;
		uint64_t m_resimSamples = 0ull;
		uint64_t m_maxResimUs = 0ull;
		uint64_t m_prepaidBursts = 0ull;
		uint64_t m_prepaidOverruns = 0ull;
		uint64_t m_prepaidSevereClamps = 0ull;
		uint64_t m_deferredMidRerunCaptures = 0ull;
		uint64_t m_holdRxDefers = 0ull;
		uint64_t m_discreteCatchups = 0ull;
		uint64_t m_slowPaceFrames = 0ull;
		double m_maxAbsFramesAhead = 0.0;
		uint64_t m_stallMaxMs = 0ull;
		TriggerChatterChannel m_trigChatterL{};
		TriggerChatterChannel m_trigChatterR{};
	};

	inline std::string FormatRollbackPerfLine(int localSlot, const RollbackPerfSnapshot& s)
	{
		const double slowPct = (s.frameSamples > 0ull)
			? (100.0 * static_cast<double>(s.slowPaceFrames) / static_cast<double>(s.frameSamples))
			: 0.0;
		char buf[768]{};
		std::snprintf(buf, sizeof(buf),
			"[RollbackPerf] P%d frameWallMs(p50=%.1f p95=%.1f p99=%.1f max=%.1f n=%llu) resimMs(p95=%.1f max=%.1f n=%llu) prepaidBursts=%llu prepaidOverruns=%llu holdRxDefers=%llu discreteCatchups=%llu maxAhead=%.2f stallMaxMs=%llu slowPacePct=%.1f%% trigChatter=%llu/%llu liveSimFrames=%llu liveSwapsPublished=%llu liveSwapsPresented=%llu liveSwapsAborted=%llu presentHoldNegElapsed=%llu presentIntervalMs(p50=%.1f p95=%.1f p99=%.1f max=%.1f n=%u)",
			localSlot,
			s.frameWallP50Ms,
			s.frameWallP95Ms,
			s.frameWallP99Ms,
			s.frameWallMaxMs,
			static_cast<unsigned long long>(s.frameSamples),
			s.resimP95Ms,
			s.resimMaxMs,
			static_cast<unsigned long long>(s.resimSamples),
			static_cast<unsigned long long>(s.prepaidBursts),
			static_cast<unsigned long long>(s.prepaidOverruns),
			static_cast<unsigned long long>(s.holdRxDefers),
			static_cast<unsigned long long>(s.discreteCatchups),
			s.maxAbsFramesAhead,
			static_cast<unsigned long long>(s.stallMaxMs),
			slowPct,
			static_cast<unsigned long long>(s.trigChatterL),
			static_cast<unsigned long long>(s.trigChatterR),
			static_cast<unsigned long long>(s.liveSimFrames),
			static_cast<unsigned long long>(s.liveSwapsPublished),
			static_cast<unsigned long long>(s.liveSwapsPresented),
			static_cast<unsigned long long>(s.liveSwapsAborted),
			static_cast<unsigned long long>(s.presentHoldNegElapsed),
			s.presentIntervalP50Ms,
			s.presentIntervalP95Ms,
			s.presentIntervalP99Ms,
			s.presentIntervalMaxMs,
			static_cast<unsigned int>(s.presentIntervalSamples));
		return std::string(buf);
	}

	struct InputSuggestSummarySnapshot
	{
		const char* ruleMode = "cross";
		uint64_t earlyInputsSent = 0ull;
		uint64_t asyncEarlyInputsSent = 0ull;
		uint64_t earlyInputHits = 0ull;
		uint64_t earlyPiggybackTx = 0ull;
		uint64_t earlyPiggybackRx = 0ull;
		uint64_t earlyPiggybackConfirmed = 0ull;
		uint64_t earlyWorseCount = 0ull;
	};

	inline std::string FormatInputSuggestSummaryLine(int localSlot, const InputSuggestSummarySnapshot& s)
	{
		char buf[384]{};
		std::snprintf(buf, sizeof(buf),
			"[InputSuggest] P%d rule=%s earlyInputsSent=%llu asyncEarlySent=%llu earlyInputHits=%llu piggyTx=%llu piggyRx=%llu piggyConfirmed=%llu earlyWorse=%llu",
			localSlot,
			s.ruleMode ? s.ruleMode : "cross",
			static_cast<unsigned long long>(s.earlyInputsSent),
			static_cast<unsigned long long>(s.asyncEarlyInputsSent),
			static_cast<unsigned long long>(s.earlyInputHits),
			static_cast<unsigned long long>(s.earlyPiggybackTx),
			static_cast<unsigned long long>(s.earlyPiggybackRx),
			static_cast<unsigned long long>(s.earlyPiggybackConfirmed),
			static_cast<unsigned long long>(s.earlyWorseCount));
		return std::string(buf);
	}

	// Local pre-wire B0XX / pico-rectangle profile (default Off; env FORGLORY_RECTANGLE_MODE=off|pplus|ultimate,
	// optional FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD=1 in pplus mode).
	void SetLocalRectangleProfile(wiiunet::smash4::RectangleProfile profile) noexcept;
	wiiunet::smash4::RectangleProfile GetLocalRectangleProfile() noexcept;
	void SetLocalRectanglePplusTauntShield(bool enabled) noexcept;
	bool GetLocalRectanglePplusTauntShield() noexcept;

	struct CachedSessionFrames
	{
		int32_t confirmedFrame = -1;
		int32_t pendingRollbackTargetFrame = -1;
	};

	[[nodiscard]] inline constexpr uint64_t PackSessionFramePair(
		int32_t confirmedFrame,
		int32_t pendingRollbackTargetFrame) noexcept
	{
		const uint64_t lo = static_cast<uint32_t>(confirmedFrame);
		const uint64_t hi = static_cast<uint32_t>(pendingRollbackTargetFrame);
		return (hi << 32u) | lo;
	}

	[[nodiscard]] inline constexpr CachedSessionFrames UnpackSessionFramePair(uint64_t packed) noexcept
	{
		CachedSessionFrames out{};
		out.confirmedFrame = static_cast<int32_t>(static_cast<uint32_t>(packed & 0xFFFFFFFFull));
		out.pendingRollbackTargetFrame = static_cast<int32_t>(static_cast<uint32_t>(packed >> 32u));
		return out;
	}

	[[nodiscard]] inline constexpr int32_t ComputeSafeChecksumFlushCeiling(
		int32_t maxSafeFrame,
		CachedSessionFrames snap) noexcept
	{
		if (maxSafeFrame < 0)
			return -1;
		int32_t safeCeiling = maxSafeFrame;
		if (snap.pendingRollbackTargetFrame >= 0)
			safeCeiling = std::min(safeCeiling, snap.pendingRollbackTargetFrame - 1);
		if (safeCeiling < 0)
			return -1;
		return std::min(snap.confirmedFrame, safeCeiling);
	}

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
		bool IsPostMatchFastDetachTimedOut() const noexcept { return m_postMatchFastDetachTimedOut.load(std::memory_order_acquire); }
		uint64_t CurrentStallMs() const noexcept;
		uint16_t BoundPort() const noexcept { return m_transport.bound_port(); }
		uint16_t RequestedListenPort() const noexcept { return m_requestedListenPort; }
		bool ListenPortFellBackToEphemeral() const noexcept { return m_listenPortFellBackToEphemeral; }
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
		void DowngradeQos() noexcept;
		bool QosIsActive() const noexcept;
		uint32_t QosTrackedDestCount() const noexcept;
		const std::string& EffectiveBindHost() const noexcept { return m_effectiveBindHost; }
		WiiuNetWireMode Mode() const noexcept { return m_cfg.mode; }
		const WiiuNetConfig& Config() const noexcept { return m_cfg; }
		const wiiunet::HandshakeResult& Handshake() const noexcept { return m_handshake; }
		int32_t CurrentFrame() const noexcept { return m_cachedCurrentFrame.load(std::memory_order_acquire); }
		CachedSessionFrames SessionFrameSnapshot() const noexcept
		{
			return UnpackSessionFramePair(m_cachedSessionFramePair.load(std::memory_order_acquire));
		}
		int32_t ConfirmedFrame() const noexcept { return SessionFrameSnapshot().confirmedFrame; }
		int32_t PendingRollbackTargetFrame() const noexcept { return SessionFrameSnapshot().pendingRollbackTargetFrame; }
		uint32_t MatchIndex() const noexcept { return m_matchIndex; }
		const wiiunet::DesyncInfo& Desync() const noexcept { return m_session.desync_info(); }
		wiiunet::SessionStats SessionStats() const noexcept;
		wiiunet::TransportStats TransportStats() const noexcept;
		WiiuNetAdapterStats AdapterStats() const noexcept;
		RollbackPerfSnapshot PerfSnapshot() const noexcept;
		WiiuNetSlowPeerTelemetry SlowPeerTelemetry() const noexcept;
		// Lock-free active follow speed scale in [0.50, 1.0] (1.0 when idle/disconnected/not following)
		// for zero-stutter host audio rate-matching in Rollback.cpp without header coupling.
		static double ActiveSlowPaceRate() noexcept;
		std::string LastError() const { return m_lastError; }

		// Zero-allocation non-blocking UDP receive drain + tick_network + outbox flush.
		// When holdRx is true during the tail guard, kInput/kBundle datagrams are deferred
		// in a fixed zero-alloc ring until holdRx releases or a stall occurs.
		size_t PollNetwork(uint64_t nowUs, bool holdRx = false) noexcept;

		// Zero-allocation sub-frame early input submission (InputSuggest v2) with throttle/damper.
		bool MaybeSendEarlyInput(int32_t targetFrame, const PadInput& sampled, uint64_t nowUs) noexcept;

		// Thread-safe event-driven 1000 Hz early input submission from WUP-028 USB reader or
		// 1000 Hz mapped-controller sampler thread (covers CPU sim/render window with zero blind spot).
		bool SubmitAsyncEarlyInput(const PadInput& sampled, uint64_t nowUs) noexcept;
		bool IsEarlyHookArmed() const noexcept { return m_earlyHookArmed.load(std::memory_order_acquire); }
		bool IsPrepaidRollbackPending() const noexcept { return m_prepaidRollbackPending.load(std::memory_order_acquire); }
		bool HasPendingPrepaidLiveWait() const noexcept { return m_prepaidResimActive && m_pendingLiveDueUs > 0u; }
		int64_t LastPaceThrottleSlackNs() const noexcept { return static_cast<int64_t>(m_lastPaceThrottleSlackUs) * 1000LL; }
		void NoteNonPrepaidRollbackLiveStart() noexcept
		{
			if (m_expectingNonPrepaidLiveStart)
			{
				m_expectingNonPrepaidLiveStart = false;
				m_nonPrepaidLiveStartUs = NowUs();
			}
		}
		void ArmDeferredLocalInput(uint64_t targetFrame, uint64_t dueUs) noexcept;
		bool IsDeferredLocalInputArmed() const noexcept { return m_deferredLocal.armed; }
		bool HasCapturedDeferredLocalInput() const noexcept { return m_deferredLocal.armed && m_deferredLocal.captured; }
		bool ShouldCaptureDeferredLocalInputNow(uint64_t nowUs, uint64_t* outTargetFrame = nullptr) const noexcept;
		bool CaptureDeferredLocalInput(const PadInput& input, uint64_t nowUs) noexcept;
		bool TakeDeferredLocalInput(uint64_t expectedFrame, PadInput& outInput, uint64_t* outCapturedDueUs = nullptr) noexcept;
		void ClearDeferredLocalInput() noexcept { m_deferredLocal.Clear(); }
		uint64_t AsyncEarlyInputsSent() const noexcept { return m_asyncEarlyInputsSent.load(std::memory_order_acquire); }
		void SetPacingTimerModeForTest(PacingTimerMode mode) noexcept { m_pacingTimer.Reconfigure(mode); }
		bool IsPacingTimerHighResolution() const noexcept { return m_pacingTimer.IsHighResolution(); }

		// 59.94 Hz NTSC EMA drift-paced wait with high-resolution Windows waitable timer,
		// ~1000 Hz subframe input polling, BrawlOnline hold_rx tail guard, and PacedSleepLead wake.
		void PaceAndSampleSubframe(int32_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal);

		// LoopWatch stall attribution diagnostics (attached automatically to RelayClient;
		// PollLoopWatchdog / ConsumeLoopWatchStallLog also service direct-UDP mode).
		const wiiunet::LoopWatch& LoopWatch() const noexcept { return m_loopWatch; }
		wiiunet::LoopWatch& LoopWatch() noexcept { return m_loopWatch; }
		bool PollLoopWatchdog(uint64_t nowUs, wiiunet::LoopStallReport* outReport = nullptr) noexcept;
		bool ConsumeLoopWatchStallLog(uint64_t nowUs, std::string& outLine) noexcept;
		void LatchLoopWatchStallState(uint64_t nowUs) noexcept;
		void DisarmLoopWatch() noexcept;

		// Inspection & test hooks for hold_rx / PacedSleepLead / Frame-0 barrier / ping-spike hygiene.
		size_t DeferredRxCount() const noexcept { return m_deferredRxCount; }
		uint64_t DeferredEarlyPeeks() const noexcept { return m_deferredEarlyPeeks; }
		bool HoldRxActive() const noexcept { return m_holdRxActive; }
		void SetDeferLateRxMsOverride(double ms) noexcept { m_deferLateRxMsOverride = ms; }
		bool Frame0BarrierCompleted() const noexcept { return m_frame0BarrierCompleted; }
		uint64_t Frame0BarrierWaitUs() const noexcept { return m_lastFrame0BarrierWaitUs; }
		uint64_t StalePingPongDroppedCount() const noexcept { return m_stalePingPongDropped; }
		uint64_t PreFrame0InputSuppressedCount() const noexcept { return m_preFrame0InputSuppressed; }
		EarlySuggestRuleMode ActiveEarlyRuleMode() const noexcept { return m_earlyFilter.Mode(); }
		const wiiunet::GenericEarlySendDamper& EarlySendDamper() const noexcept { return m_earlyDamper; }
		int32_t LastEarlyTargetFrame() const noexcept { return m_lastEarlyTargetFrame; }

		// Explicit authenticated kGameSetupAction kind confirming a peer actually reached
		// StepSession(frame 0) (not merely pre-seeded neutral delay frames [0..localDelay-1]).
		static constexpr uint8_t kSetupActionFrame0Ready = 0xFCu;
		// Local thread stall threshold (>= 120 ms between PollNetwork calls: BattleScene load,
		// BaseSnapshot restore, RollbackCow::Init, shader sync stall) above which queued kernel
		// kPing/kPong packets carry artificial local queue age and must be drained without
		// echoing or poisoning RTT/jitter.
		static constexpr uint64_t kLocalStallPingDrainThresholdUs = 120'000ull;

		// Arms a one-shot Frame-0 Ready Barrier before stepping Frame 0 (matches 4glory-jit live_rollback).
		void ArmFrame0ReadyBarrier() noexcept
		{
			m_frame0BarrierPending = true;
			m_frame0BarrierCompleted = false;
			m_frame0BarrierDoneUs = 0u;
			m_lastFrame0BarrierWaitUs = 0u;
		}

		// Submits local input, steps wiiunet::RollbackSession (with bounded disconnect/stall watchdog),
		// invokes onLoad on rollback target, and populates ordered advance ops in outOps (zero-alloc if pre-reserved).
		bool StepSession(const PadInput& localInput,
		                 uint64_t nowUs,
		                 const std::function<bool(int32_t frame)>& onLoad,
		                 std::vector<WiiuNetAdvanceOp>& outOps,
		                 bool blockingWait = true);

		// Attempts to execute an armed PacedSleepLead pre-paid rollback without submitting live input.
		// Returns true iff pre-paid rollback resim ops were produced in outOps.
		// Returns false if no prepaid rollback was pending, if pending rollbacks resolved before
		// flush (caller must then sample real live input and call StepSession), or if onLoad failed
		// (sets m_disconnected=true so caller fails closed without submitting dummy input).
		bool TryFlushPrepaidRollback(uint64_t nowUs,
		                             const std::function<bool(int32_t frame)>& onLoad,
		                             std::vector<WiiuNetAdvanceOp>& outOps);

		// Drains any pending rollback without advancing past the current frame (useful at match tail).
		bool FlushPendingRollback(uint64_t nowUs,
		                          const std::function<bool(int32_t frame)>& onLoad,
		                          std::vector<WiiuNetAdvanceOp>& outOps);

		// Submits confirmed-frame checksum to wiiunet::RollbackSession and flushes outbox.
		void SubmitFrameChecksum(int32_t frame, uint64_t stateHash, uint32_t gameplayCrc, uint64_t nowUs) noexcept;

		// Multi-game set reset preserving open UDP socket & peer endpoints (zero reconnect stall).
		// Refreshes slotPadTypes, gcMode, and the active wiiunet classifier when controller
		// topologies change between games in a set.
		bool ResetForNextMatchPreserveTransport(
			uint32_t nextMatchIndex,
			uint64_t nextMatchSeed,
			bool isSaltyRunback,
			const std::array<uint8_t, wiiunet::kMaxPlayers>* nextSlotPadTypes = nullptr,
			std::optional<uint8_t> nextGcSlotMask = std::nullopt) noexcept;

		// Widens RelayClient direct failover quiet window (1500ms -> 4000ms) across Game 1 -> Game 2
		// victory/SSS/loading transitions so brief load pauses never trigger spurious relay failover.
		void SetMenuLoadGrace(bool enabled) noexcept;
		bool MenuLoadGrace() const noexcept;

		// Read-only accessors for configured slot pad types and active classifier (diagnostics/tests).
		std::array<uint8_t, wiiunet::kMaxPlayers> ConfiguredSlotPadTypes() const noexcept
		{
			std::lock_guard ioLk(m_ioMtx);
			return m_cfg.slotPadTypes;
		}
		bool ConfiguredGcMode() const noexcept
		{
			std::lock_guard ioLk(m_ioMtx);
			return m_cfg.gcMode;
		}
		const wiiunet::InputClassifierVTable* ActiveSessionClassifier() const noexcept
		{
			std::lock_guard ioLk(m_ioMtx);
			return m_session.config().classifier;
		}

		// Updates local input delay safely before Frame 0 steps (or queues it for the next match in a set).
		// Returns true if the active session config was updated immediately (or not yet started).
		bool UpdateLocalDelayBeforeStart(int delay) noexcept;

		// Applies a local input delay change cleanly before OR during a live online match
		// (BrawlOnline Gekko::InputBuffer::SetDelay / ApplyRequestedDelay parity: deterministic
		// repeat-on-increase, drain-on-decrease, zero desyncs, replay-exact, zero wire change).
		bool ApplyLiveDelay(int delay) noexcept;

		// Lock-free snapshot of the currently active session local input delay (0..6).
		int EffectiveLocalDelay() const noexcept
		{
			return m_effectiveLocalDelay.load(std::memory_order_acquire);
		}

		// Samples verified 2-leg peer RTT and jitter in ms for a specific remote peer slot
		// (from RollbackSession kPing/kPong, falling back to verified 2-leg RelayClient RTT).
		bool SampleVerifiedPeerRttAndJitterForSlot(int remoteSlot, float& outRttMs, float& outJitterMs) const noexcept;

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
		void SyncCachedSessionFramesLocked() noexcept;
		size_t DrainDeferredRxLocked() noexcept;
		void EnqueueDeferredRxLocked(uint64_t arrivalUs, int fromSlot, const uint8_t* data, size_t len) noexcept;
		void FlushOutboxLocked(uint64_t nowUs) noexcept;
		size_t SendDisconnectBurstLocked(uint32_t burstCount) noexcept;
		void SendFrame0ReadySignalLocked(uint64_t nowUs) noexcept;
		bool AllRemotePeersFrame0ReadyLocked() const noexcept;
		bool AllMissingPeersTransportAliveLocked(uint64_t nowUs,
		                                         const std::shared_ptr<wiiunet::RelayClient>& relay) const noexcept;
		void RefreshLiveMissingPeersLocked(uint64_t nowUs,
		                                   const std::shared_ptr<wiiunet::RelayClient>& relay) noexcept;
		bool SendGameSetupActionLocked(uint8_t actionKind,
		                               uint8_t targetSlot,
		                               std::span<const uint8_t> payload,
		                               uint32_t matchIndex,
		                               uint64_t nowUs,
		                               uint32_t setupSeq = 0u) noexcept;
		size_t PollNetworkLocked(uint64_t nowUs, bool holdRx, bool& outNeedLatchStall) noexcept;
		bool MaybeSendEarlyInputLocked(int32_t targetFrame, const wiiunet::InputBlob& cur, uint64_t nowUs) noexcept;
		bool ShouldDropInboundPingPong(const wiiunet::WirePacket& wp, uint64_t nowUs, bool postLocalStallDrain) const noexcept;
		void DeliverFilteredInboundDatagramLocked(const uint8_t* data, size_t len, uint64_t nowUs, int fromSlot, bool postLocalStallDrain) noexcept;
		void UpdateDisconnectedFlagLocked() noexcept;
		uint64_t CurrentStallMsAt(uint64_t nowUs) const noexcept;
		void ResetLoopWatchLatch(uint64_t nowUs, uint64_t baselineCount) noexcept;
		void ClearStallStart(uint64_t nowUs) noexcept;
		void RecordLoopWatchBeat(uint64_t nowUs, uint32_t frame, uint32_t resimCount, const char* phaseLiteral) noexcept;
		uint8_t InputSizeBytes() const noexcept;
		uint8_t SlotPadType(int slot) const noexcept;
		const wiiunet::InputClassifierVTable* ActiveClassifier() const noexcept;
		const wiiunet::InputClassifierVTable* LocalEarlyClassifier() const noexcept;

		std::shared_ptr<wiiunet::RelayClient> SnapshotRelay() const noexcept;

		WiiuNetConfig m_cfg{};
		// Pure leaf lock protecting m_session, m_transport, and early-input state across the
		// game thread and 1000 Hz hardware/mapped early-input hooks. NEVER nest m_relayPtrMtx,
		// m_loopWatchPollMtx, onLoad, sampleLocal, or blocking waits while holding m_ioMtx.
		mutable std::mutex m_ioMtx;
		wiiunet::RollbackSession m_session;
		wiiunet::RollbackTransport m_transport;
		HighResPacingTimer m_pacingTimer{};
		mutable std::mutex m_relayPtrMtx;
		std::shared_ptr<wiiunet::RelayClient> m_relay;
		std::atomic<bool> m_relayActive{false};
		bool m_qosDowngradedForStall = false;
		wiiunet::HandshakeResult m_handshake{};
		EarlySuggestFilter m_earlyFilter{};
		wiiunet::GenericEarlySendDamper m_earlyDamper{};

		std::atomic<bool> m_connected{false};
		std::atomic<bool> m_sessionReady{false};
		std::atomic<bool> m_disconnected{false};
		std::atomic<bool> m_postMatchFastDetachTimedOut{false};
		std::atomic<bool> m_stopRequested{false};
		std::atomic<bool> m_earlyHookArmed{false};
		std::atomic<int32_t> m_cachedCurrentFrame{0};
		std::atomic<uint64_t> m_cachedSessionFramePair{PackSessionFramePair(-1, -1)};
		std::atomic<int> m_effectiveLocalDelay{0};
		std::atomic<uint8_t> m_cachedWireMode{0u};
		std::atomic<bool> m_cachedGcMode{false};
		std::atomic<uint8_t> m_cachedLocalPadType{0u};
		std::atomic<uint32_t> m_cachedPeriodUs{16683u};
		std::atomic<uint64_t> m_asyncEarlyInputsSent{0u};
		std::atomic<uint64_t> m_attemptGen{0u};
		std::atomic<uint64_t> m_canceledGen{0u};

		wiiunet::LoopWatch m_loopWatch{};
		mutable std::mutex m_loopWatchPollMtx;
		LoopWatchStallLatch m_loopWatchLatch{};
		std::atomic<uint64_t> m_lastLoggedStallReports{0u};
		std::atomic<uint64_t> m_lastLoopWatchBeatUs{0u};
		std::atomic<uint64_t> m_lastCompletedStallMs{0u};

		std::array<DeferredRxEntry, kMaxDeferredRxPackets> m_deferredRx{};
		size_t m_deferredRxHead = 0u;
		size_t m_deferredRxCount = 0u;
		uint64_t m_deferredEarlyPeeks = 0u;
		bool m_holdRxActive = false;
		std::atomic<bool> m_prepaidRollbackPending{false};
		bool m_prepaidResimActive = false;
		uint64_t m_pendingLiveDueUs = 0u;
		uint64_t m_pendingLivePeriodUs = 16683u;
		int32_t m_pendingLivePaceDeltaUs = 0;
		uint64_t m_prepaidResimStartUs = 0u;
		uint32_t m_prepaidResimFrames = 0u;
		uint8_t m_prepaidFlushesThisFrame = 0u;
		DeferredLocalInputState m_deferredLocal{};
		uint64_t m_lastLiveSubmitUs = 0u;
		uint64_t m_lastLiveFrameBoundaryUs = 0u;
		RollbackPerfTracker m_perf{};
		HostAudioSlowPaceGate m_audioSlowPaceGate{};
		double m_emaResimUs = 1500.0;
		double m_emaBurstMs = 5.5;
		// Match BrawlOnline: process incoming confirmed inputs immediately and let PacedSleepLead
		// pre-pay rollbacks across the full sleep window instead of blindly deferring 50-60% of
		// packets by a full frame. Opt-in override via SetDeferLateRxMsOverride() remains for tests.
		double m_deferLateRxMsOverride = 0.0;

		uint64_t m_nextFrameWallUs = 0u;
		uint64_t m_lastLiveFrameStartUs = 0u;
		uint64_t m_lastPaceThrottleSlackUs = 0u;
		uint64_t m_overrunRecoveryDebtUs = 0u;
		uint64_t m_nonPrepaidLiveStartUs = 0u;
		bool m_expectingNonPrepaidLiveStart = false;
		uint64_t m_prevFrameNominalPeriodUs = 16683ull;
		bool m_prevFrameHadSchedule = false;
		bool m_prevFrameRollbackOrStall = false;
		bool m_liveFrameInheritedOverrun = false;
		bool m_prevFrameRolledBack = false;
		uint64_t m_framesSimulated = 0u;
		bool m_frame0BarrierPending = false;
		bool m_inFrame0Barrier = false;
		bool m_frame0BarrierCompleted = false;
		bool m_frame0LiveInputSubmitted = false;
		uint64_t m_frame0BarrierDoneUs = 0u;
		uint64_t m_lastFrame0BarrierWaitUs = 0u;
		uint64_t m_lastPollNetworkUs = 0u;
		uint64_t m_stalePingPongDropped = 0u;
		uint64_t m_preFrame0InputSuppressed = 0u;
		std::array<bool, wiiunet::kMaxPlayers> m_peerFrame0Ready{};
		std::array<int32_t, wiiunet::kMaxPlayers> m_preMatchSeededMaxFrame{};
		std::array<uint64_t, wiiunet::kMaxPlayers> m_peerLastTransportRxUs{};
		std::atomic<uint64_t> m_stallStartUs{0u};
		std::atomic<uint64_t> m_postMatchStallTimeoutUs{0u};
		uint64_t m_stallWaits = 0u;
		uint64_t m_suggestionsSent = 0u;
		uint16_t m_earlySeq = 0u;
		uint32_t m_setupActionSeq = 0u;
		uint32_t m_matchIndex = 0u;
		bool m_hasLastEarly = false;
		int32_t m_lastEarlyTargetFrame = -1;
		int32_t m_lastConfirmedDamperFrame = -1;
		uint32_t m_lastLocalRawMappedVpad = 0u;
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
		uint16_t m_requestedListenPort = 0u;
		bool m_listenPortFellBackToEphemeral = false;
	};
}
