#pragma once

#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/SubframeInputHistory.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <picojson.h>

struct GekkoSession;
struct GekkoNetAddress;
struct GekkoNetResult;

namespace Rollback
{
	constexpr int kMaxNetPlayers = 8;
	constexpr int kMaxTrackedRollbackDepth = 16;

	struct GekkoAdvanceOp
	{
		int32_t frame = 0;
		bool rollingBack = false;
		bool saveAfter = false;
		int32_t saveFrame = 0;
		uint32_t* checksumOut = nullptr;
		uint8_t numPlayers = 2;
		uint8_t activeSlotMask = 0x3;
		PadInput inputs[kMaxNetPlayers]{};
		GameCube::PadStatus gcInputs[kMaxNetPlayers]{};
	};

	struct NetStats
	{
		uint64_t framesSimulated = 0;
		uint64_t rollbacksTriggered = 0;
		uint64_t rollbackFramesTotal = 0;
		uint64_t maxRollbackDepth = 0;
		std::array<uint64_t, kMaxTrackedRollbackDepth + 1> byDepth{};
		uint64_t stallWaits = 0;
		uint64_t packetsSent = 0;
		uint64_t packetsReceived = 0;
		uint64_t suggestionsSent = 0;
		uint64_t suggestionsReceived = 0;
		uint64_t desyncsDetected = 0;
	};

	// Optional pluggable transport adapter (e.g. libwiiunet SM4R relay + 4glory-jit crossplay).
	// When null (default), RollbackNet runs upstream BrawlOnline GekkoNet untouched.
	class ITransportAdapter
	{
	public:
		virtual ~ITransportAdapter() = default;
		virtual bool IsConfigured() const = 0;
		virtual bool IsConnected() const = 0;
		virtual bool HasPeerDisconnected() const = 0;
		virtual int LocalPlayer() const = 0;
		virtual int NumPlayers() const = 0;
		virtual uint8_t ActiveSlotMask() const = 0;
		virtual bool IsGCMode() const = 0;
		virtual uint8_t GcSlotMask() const = 0;
		virtual uint32_t GcLocalPort() const = 0;
		virtual void SetGcLocalPort(uint32_t /*port*/) noexcept {}
		virtual int InputDelay() const = 0;
		virtual void SetInputDelay(int delay) = 0;
		virtual int32_t CurrentFrame() const = 0;
		virtual int32_t ConfirmedFrame() const = 0;
		virtual uint64_t SessionRtc() const = 0;
		virtual bool StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs) = 0;
		virtual bool StartPreMatchAsync(uint64_t /*timeoutMs*/) { return false; }
		virtual PreMatchConnectState PollPreMatchAsync(uint64_t* elapsedMsOut = nullptr) const
		{
			if (elapsedMsOut) *elapsedMsOut = 0u;
			return IsConnected() ? PreMatchConnectState::Succeeded : PreMatchConnectState::Idle;
		}
		virtual void CancelPreMatchAsync(bool /*sendDisconnectBurst*/ = true) noexcept {}
		virtual void StopSession(bool preserveTransport, bool sendDisconnectBurst = true) = 0;
		virtual void PollNetwork() = 0;
		virtual bool StepSession(
			const PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<GekkoAdvanceOp>& outOps) = 0;
		virtual bool TryFlushPrepaidRollback(
			const std::function<bool(int32_t frame)>& /*onLoad*/,
			std::vector<GekkoAdvanceOp>& /*outOps*/) { return false; }
		virtual void PaceAndSampleSubframe(uint64_t nextInputFrame,
		                                   const std::function<PadInput(double phase)>& sampleLocal) = 0;
		virtual bool OnHardwareGcReport(uint32_t /*adapterIndex*/, uint32_t /*port*/,
		                                const GameCube::PadStatus& /*status*/,
		                                GameCube::Clock::time_point /*timestamp*/) noexcept { return false; }
		virtual bool OnMappedSubframeReport(const PadInput& /*sampled*/,
		                                    GameCube::Clock::time_point /*timestamp*/) noexcept { return false; }
		virtual bool IsPrepaidRollbackPending() const noexcept { return false; }
		virtual bool HasPendingPrepaidLiveWait() const noexcept { return false; }
		virtual int64_t LastPaceThrottleSlackNs() const noexcept { return 8'000'000LL; }
		virtual void NoteNonPrepaidRollbackLiveStart() noexcept {}
		virtual bool ShouldCaptureDeferredLocalInputNow(uint64_t* /*outTargetFrame*/ = nullptr) const noexcept { return false; }
		virtual bool CaptureDeferredLocalInput(const PadInput& /*input*/) noexcept { return false; }
		virtual bool TakeDeferredLocalInput(uint64_t /*expectedFrame*/, PadInput& /*outInput*/, uint64_t* outCapturedDueUs = nullptr) noexcept
		{
			if (outCapturedDueUs)
				*outCapturedDueUs = 0ull;
			return false;
		}
		virtual void OnFrameChecksum(int32_t /*frame*/, uint64_t /*ramHash*/, uint32_t /*gameplayCrc*/) {}
		virtual NetHudMetrics BuildNetHudMetrics() const = 0;
		virtual NetStats Stats() const = 0;
		virtual void LogSummary() const {}
		virtual void RequestStop() noexcept {}
		virtual size_t SendDisconnectBurstOnly(uint32_t /*burstCount*/ = 3u) noexcept { return 0u; }
		virtual void SetPostMatchStallTimeoutUs(uint64_t /*timeoutUs*/) noexcept {}
		virtual size_t FlushMatchEndInputTail(uint32_t /*tailFrames*/ = 8u) noexcept { return 0u; }
		virtual void Shutdown() = 0;
	};

	// Built directly on BrawlOnline.net's GekkoNet + Subframe Rollback ('S' v1 input suggestions +
	// WorseCost suggestion judge + gekko_frames_ahead pacing), supporting 2-8 players via:
	//   - BrawlOnline --mods-room / PPR_MODS_ROOM (ENet mm rooms + mods-endpoint NAT probe)
	//   - BrawlOnline --machine-session / PPR_MACHINE_SESSION (direct 2-8P JSON)
	//   - Harness netplay_host / netplay_join / netplay_start
	//   - Legacy CEMU_NET_PEER env vars
	class RollbackNet
	{
	public:
		RollbackNet() = default;
		~RollbackNet();
		void SetTransportAdapter(ITransportAdapter* adapter) noexcept;
		ITransportAdapter* GetTransportAdapter() const noexcept
		{
			return m_transport.load(std::memory_order_acquire);
		}
		void SetMappedSamplerFn(std::function<bool(PadInput&)> fn) { m_mappedSamplerFn = std::move(fn); }
		bool TryGetMappedPadAt(GameCube::Clock::time_point due, PadInput& out) const noexcept;
		bool IsPrepaidRollbackPending() const noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->IsPrepaidRollbackPending() : false;
		}
		bool HasPendingPrepaidLiveWait() const noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->HasPendingPrepaidLiveWait() : false;
		}
		int64_t LastPaceThrottleSlackNs() const noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->LastPaceThrottleSlackNs() : 8'000'000LL;
		}
		void NoteNonPrepaidRollbackLiveStart() noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			if (tr)
				tr->NoteNonPrepaidRollbackLiveStart();
		}
		bool ShouldCaptureDeferredLocalInputNow(uint64_t* outTargetFrame = nullptr) const noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->ShouldCaptureDeferredLocalInputNow(outTargetFrame) : false;
		}
		bool CaptureDeferredLocalInput(const PadInput& input) noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->CaptureDeferredLocalInput(input) : false;
		}
		bool TakeDeferredLocalInput(uint64_t expectedFrame, PadInput& outInput, uint64_t* outCapturedDueUs = nullptr) noexcept
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			if (tr)
				return tr->TakeDeferredLocalInput(expectedFrame, outInput, outCapturedDueUs);
			if (outCapturedDueUs)
				*outCapturedDueUs = 0ull;
			return false;
		}
		bool TryFlushPrepaidRollback(
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<GekkoAdvanceOp>& outOps)
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->TryFlushPrepaidRollback(onLoad, outOps) : false;
		}
		void NotifyFrameChecksum(int32_t frame, uint64_t ramHash, uint32_t gameplayCrc)
		{
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				tr->OnFrameChecksum(frame, ramHash, gameplayCrc);
		}
		void RequestStop() noexcept
		{
			m_stopRequested.store(true, std::memory_order_release);
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				tr->RequestStop();
		}
		size_t SendDisconnectBurstOnly(uint32_t burstCount = 3u) noexcept
		{
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				return tr->SendDisconnectBurstOnly(burstCount);
			return 0u;
		}
		void SetPostMatchStallTimeoutMs(uint32_t timeoutMs) noexcept
		{
			const uint64_t ns = static_cast<uint64_t>(timeoutMs) * 1'000'000ULL;
			m_postMatchStallTimeoutNs.store(ns, std::memory_order_release);
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				tr->SetPostMatchStallTimeoutUs(static_cast<uint64_t>(timeoutMs) * 1000ULL);
		}
		size_t FlushMatchEndInputTail(uint32_t tailFrames = 8u) noexcept;
		bool InitFromEnv();
		bool IsConfigured() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->IsConfigured() : m_configured.load(std::memory_order_acquire);
		}
		bool IsConnected() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->IsConnected() : m_connected.load(std::memory_order_acquire);
		}
		bool HasPeerDisconnected() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->HasPeerDisconnected() : m_peerDisconnected.load(std::memory_order_acquire);
		}
		uint64_t GetLiveStallMs() const;
		NetHudMetrics BuildNetHudMetrics() const;
		bool IsRoomMode() const { return m_roomMode; }
		bool SubframeEnabled() const { return m_subframeEnabled; }
		bool IsGCMode() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->IsGCMode() : m_gcMode;
		}
		uint8_t GcSlotMask() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->GcSlotMask() : m_gcSlotMask;
		}
		bool IsSlotGC(int slot) const { return slot >= 0 && slot < kMaxNetPlayers && ((GcSlotMask() & (1u << slot)) != 0); }
		uint32_t GcLocalPort() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->GcLocalPort() : m_gcLocalPort.load(std::memory_order_acquire);
		}
		void SetGcLocalPort(uint32_t port) noexcept
		{
			const uint32_t clamped = port & 7u;
			m_gcLocalPort.store(clamped, std::memory_order_release);
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				tr->SetGcLocalPort(clamped);
		}
		uint8_t ActiveSlotMask() const;
		int LocalPlayer() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->LocalPlayer() : m_localPlayer;
		}
		int NumPlayers() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->NumPlayers() : m_numPlayers;
		}
		int InputDelay() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->InputDelay() : m_inputDelay;
		}
		int MaxRollback() const { return m_maxRollback; }
		uint64_t StartBootFrame() const { return m_startBootFrame; }
		uint64_t SessionFrames() const { return m_sessionFrames; }
		uint64_t SessionRtc() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->SessionRtc() : m_rtc;
		}
		int32_t CurrentGekkoFrame() const;
		int32_t ConfirmedGekkoFrame() const;
		std::string LastError() const;
		std::string ProbeState() const;

		// Live updates from BrawlOnlineBridge (any thread)
		void UpdateRoomMembers(int localSlot, const std::vector<BrawlOnline::RoomMember>& members,
		                       const std::string& mmHost, uint16_t mmPort, const std::string& token, bool probed);
		void SetInputDelay(int delay);
		void SetControllerMode(const std::string& controller);

		// Harness runtime direct-netplay controls (127.0.0.1 / LAN 2-4P without mm)
		std::optional<std::string> ConfigureDirectHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
		                                               int delay, bool gcMode, uint64_t startBootFrame = 0);
		std::optional<std::string> ConfigureDirectJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
		                                               int slot, int delay, bool gcMode, uint64_t startBootFrame = 0);
		struct HandoverPeer
		{
			int slot = 0;
			bool isLocal = false;
			std::string host;
			uint16_t port = 0;
			std::string host6;
			uint16_t port6 = 0;
			std::string name;
			std::string code;
		};
		std::optional<std::string> ConfigureMatchHandover(int localSlot, uint16_t localPort,
		                                                  const std::vector<HandoverPeer>& peers,
		                                                  int delay, bool gcMode, uint8_t gcSlotMask = 0);
		std::optional<std::string> RequestDirectStart();
		bool ShouldAutoStartAtBoundary(uint64_t bootSwapCount) const;
		void StopSession(bool preserveTransport = false, bool sendDisconnectBurst = true);

		// Starts the GekkoNet session and runs S0 + content-hash handshake across all peers.
		bool StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs = 30000);
		bool StartPreMatchAsync(uint64_t timeoutMs = 30000)
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->StartPreMatchAsync(timeoutMs) : false;
		}
		PreMatchConnectState PollPreMatchAsync(uint64_t* elapsedMsOut = nullptr) const
		{
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				return tr->PollPreMatchAsync(elapsedMsOut);
			if (elapsedMsOut) *elapsedMsOut = 0u;
			return IsConnected() ? PreMatchConnectState::Succeeded : PreMatchConnectState::Idle;
		}
		void CancelPreMatchAsync(bool sendDisconnectBurst = true) noexcept
		{
			if (ITransportAdapter* tr = m_transport.load(std::memory_order_acquire))
				tr->CancelPreMatchAsync(sendDisconnectBurst);
		}

		// Pump UDP socket (including optional simulated latency queue) and demux BrawlOnline 'S' subframe suggestions.
		void PollNetwork();

		// Submit local input for the next frame and ask GekkoNet for the next batch of Save/Load/Advance ops.
		bool StepSession(
			const PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<GekkoAdvanceOp>& outOps);

		// Read local input from optional CEMU_NET_SCRIPT (supports subframe fractional timestamps).
		bool HasLocalScript() const noexcept { return !m_script.empty(); }
		bool TryReadLocalScriptInput(uint64_t frameIndex, double subframePhase, PadInput& out) const;

		// Pace 60 Hz frame with BrawlOnline's gekko_frames_ahead() speed adjustment,
		// polling PollNetwork() + sending BrawlOnline 'S' subframe input suggestions at ~1000 Hz during the wait.
		void PaceAndSampleSubframe(uint64_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal);

		// Telemetry snapshots for BrawlOnline mods-room.json, --harness-port, and ImGui HUD.
		picojson::object BuildSessionJson() const;
		picojson::object BuildNetplayStatusJson() const;
		BrawlOnline::HudSnapshot BuildHudSnapshot() const;
		void PushTelemetryToBridge() const;

		NetStats Stats() const
		{
			ITransportAdapter* tr = m_transport.load(std::memory_order_acquire);
			return tr ? tr->Stats() : m_stats;
		}
		void LogSummary() const;
		void Shutdown();

	private:
#pragma pack(push, 1)
		struct WireInput
		{
			uint32_t buttons = 0;
			int16_t lx = 0;
			int16_t ly = 0;
			int16_t rx = 0;
			int16_t ry = 0;
			uint8_t tl = 0;
			uint8_t tr = 0;
			bool operator==(const WireInput& o) const
			{
				return buttons == o.buttons && lx == o.lx && ly == o.ly &&
				       rx == o.rx && ry == o.ry && tl == o.tl && tr == o.tr;
			}
			bool operator!=(const WireInput& o) const { return !(*this == o); }
		};
#pragma pack(pop)
		static_assert(sizeof(WireInput) == 14);

		struct PeerSlot
		{
			bool active = false;
			bool isLocal = false;
			int slot = -1;
			std::string host;
			uint16_t port = 0;
			std::string host6;
			uint16_t port6 = 0;
			uint8_t primaryAddr[128]{};
			uint32_t primaryLen = 0;
			bool hasPrimary = false;
			uint8_t altAddr[128]{};
			uint32_t altLen = 0;
			bool hasAlt = false;
			bool useAlt = false;
			int gekkoHandle = -1;
			bool connected = false;
			bool helloReceived = false;
			bool helloAcked = false;
			std::string name;
			std::string code;
		};

		struct PendingPacket
		{
			int fromSlot = -1;
			std::vector<uint8_t> bytes;
		};

		bool EnsureSocketBound();
		void RunMmEndpointProbe(const std::string& mmHost, uint16_t mmPort, const std::string& token);
		int MatchPeerSlotByAddr(const void* sockaddrPtr) const;
		int FindPeerSlotByGekkoHandle(int handle) const;
		void SendRawPacketToSlot(int slot, const void* data, size_t len);
		void SendRawPacketBroadcast(const void* data, size_t len);

		WireInput PackInput(const PadInput& p) const;
		PadInput UnpackInput(const WireInput& w) const;
		WireInput PackInputForSlot(const PadInput& p, int slot) const;
		PadInput UnpackInputForSlot(const WireInput& w, int slot) const;
		static GameCube::PadStatus WireToGCPad(const WireInput& w);
		static WireInput GCPadToWire(const GameCube::PadStatus& gc);
		// Hostile-float-safe frame pacing adjustment in nanoseconds (guards NaN/Inf before int64_t cast).
		static int64_t ComputePacingAdjustmentNs(float rawAhead) noexcept;
		static bool MeaningfulChange(const WireInput& prev, const WireInput& next, bool gcMode);
		static unsigned int SuggestionWorseCost(const unsigned char* prevBytes,
		                                        const unsigned char* suggBytes,
		                                        const unsigned char* realBytes);
		static void OnHardwareGCReport(uint32_t adapterIdx, uint32_t port,
		                               const GameCube::PadStatus& status, GameCube::Clock::time_point t);

		void SendSubframeSuggestion(int32_t frame, const WireInput& input);
		void ProcessGekkoSessionEvents();
		void DrainSocketIntoQueues();
		void IoThreadMain();
		void StartIoThread();
		void StopIoThread();

		// GekkoNetAdapter static trampoline hooks
		static void AdapterSend(::GekkoNetAddress* addr, const char* data, int length);
		static ::GekkoNetResult** AdapterReceive(int* length);
		static void AdapterFree(void* dataPtr);

		std::atomic<bool> m_configured{ false };
		std::atomic<bool> m_connected{ false };
		std::atomic<bool> m_peerDisconnected{ false };
		std::atomic<uint64_t> m_stallStartNs{ 0 };
		std::atomic<uint64_t> m_lastSimFrame{ 0 };
		std::atomic<bool> m_directStartRequested{ true };
		std::atomic<bool> m_stopRequested{ false };
		mutable std::atomic<bool> m_gekkoSummaryLogged{ false };
		bool m_roomMode = false;
		bool m_subframeEnabled = true;
		bool m_gcMode = false;
		uint8_t m_gcSlotMask = 0; // bit s = slot s uses native GameCube PadStatus wire encoding
		std::atomic<uint32_t> m_gcLocalPort{ 0u };
		uint64_t m_lastHwSuggestNs = 0;
		int32_t m_hwCrossFrame = -1;
		intptr_t m_sock = -1;
		bool m_socketIsV6 = false;
		bool m_wsaStarted = false;
		int m_localPlayer = 0;
		int m_numPlayers = 2;
		int m_localPort = 0;
		std::string m_peerHost;
		int m_peerPort = 0;
		int m_inputDelay = 2;
		int m_maxRollback = 8;
		uint64_t m_startBootFrame = 1;
		uint64_t m_sessionFrames = 0;
		uint64_t m_rtc = 1767225600ULL;
		uint64_t m_simLatencyNs = 0;
		uint64_t m_nextFrameWallNs = 0;

		mutable std::mutex m_metaMtx;
		std::array<PeerSlot, kMaxNetPlayers> m_peers{};
		std::string m_lastError;
		std::string m_phase = "idle";
		std::string m_probeState;
		std::string m_lastProbeToken;
		std::string m_localPublicHost;
		std::string m_localLanHost;
		bool m_roomReadyForStart = false;

		GekkoSession* m_gekko = nullptr;
		int m_localHandle = -1;
		bool m_sessionStarted = false;

		// Subframe suggestion sender state (mirrors BrawlOnline InputSuggest.cpp)
		WireInput m_lastSentLocal{};
		WireInput m_lastKnownByPeer{};
		uint32_t m_suggestSeq = 0;
		int32_t m_lastSuggestFrame = -1;

		// Queued packets (demuxed from 'S' suggestions & 'H' hello)
		struct QueuedPkt
		{
			PendingPacket pkt;
			uint64_t deliverNs = 0;
		};
		std::vector<QueuedPkt> m_delayQueue;
		std::vector<PendingPacket> m_readyPackets;
		std::vector<PendingPacket> m_gekkoInbox;
		std::vector<::GekkoNetResult*> m_adapterResults;

		// 1000 Hz background UDP receive + BrawlOnline 'S' subframe suggestion thread
		std::thread m_ioThread;
		std::atomic<bool> m_ioStop{ false };
		std::mutex m_ioMtx;
		bool m_subframeActive = false;
		uint64_t m_curFrameStartNs = 0;
		uint64_t m_curFramePeriodNs = 16'666'667ULL;
		int32_t m_subframeTargetGekkoFrame = 0;
		uint64_t m_subframeScriptIdx = 0;
		std::atomic<uint64_t> m_ioPacketsSent{ 0 };
		std::atomic<uint64_t> m_ioPacketsReceived{ 0 };
		std::atomic<uint64_t> m_ioSuggestionsSent{ 0 };

		// Optional scripted inputs (supports fractional startF/endF for subframe suggestion tests)
		struct ScriptEntry { double startF, endF; uint32_t buttons; float lx, ly; };
		std::vector<ScriptEntry> m_script;

		NetStats m_stats{};
		std::atomic<uint64_t> m_postMatchStallTimeoutNs{ 0u };
		std::atomic<ITransportAdapter*> m_transport{ nullptr };
		std::function<bool(PadInput&)> m_mappedSamplerFn;
		MappedInputSamplerT<PadInput> m_mappedSampler;
	};
}
