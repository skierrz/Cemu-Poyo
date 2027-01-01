#pragma once

#include "input/api/GameCube/GCPadStatus.h"
#include "Cafe/Rollback/ReplayRenderPolicy.h"
#include "Cafe/Rollback/ReplaySeekPolicy.h"
#include "Cafe/Rollback/RollbackPerfTelemetry.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace picojson
{
	class value;
	using object = std::map<std::string, value>;
}

struct PPCInterpreter_t;

namespace Rollback
{
	// True when CEMU_ROLLBACK=1 (or CEMU_ROLLBACK_TEST=1 or CEMU_NET_PEER is set).
	bool IsEnabled();

	// True when networked rollback (CEMU_NET_PEER) is configured.
	bool IsNetEnabled();
	// Live rollback session & controller slot accessors (used by vpad/padscore/nsyshid/nn_hpad/Smash4Online).
	bool IsNetConnected();
	bool IsSessionRunning();
	int GetLocalPlayerSlot();
	int GetNetNumPlayers();
	uint8_t GetNetActiveSlotMask();
	bool IsGCMode();
	bool IsSlotGC(int slot);
	uint8_t GetGCModeSlotMask();
	uint32_t GetLocalGCPhysicalPort();
	int GetEffectiveInputDelay();
	void SetUserInputDelay(int delay);
	bool ShouldDeliverHostRumbleForSlot(int guestRollbackSlot);

	// Initialize deterministic virtual clock from boot (frame 0) when networked rollback is active.
	void InitDeterministicBootClock();

	// True once the deterministic rollback session is actively running (virtual clock + snapshots active).
	bool IsActive();

	// True while re-simulating rolled-back frames (enables GPU-skip and audio output mute).
	bool IsResimulating();

	// Opt-in via CEMU_ROLLBACK_SKIP_DSP=1: skip AX audio/DSP frame ticks during silent resimulation.
	// Cuts ~0.8-1.0 ms/frame on software-DSP games (e.g. Smash 4 Core 2), at the cost of diverging
	// guest audio RAM/timebase between peers (incompatible with full-RAM GekkoNet desync hashing).
	bool IsSkipDspOnResimEnabled();

	// Ensure a guest RAM buffer is writable before host OS syscalls (e.g. fread/read) write into it.
	void EnsureWritable(void* ptr, size_t size);

	// Deterministic virtual cycle counter (replaces RDTSC when IsActive()).
	uint64_t GetVirtualCycles();

	// Advance virtual clock by executed guest cycles after a timeslice on coreIndex.
	void AdvanceExecutedCycles(uint64_t coreCycles);

	// Rollback-free / host-wall-clock audio thread cycle-accounting guards:
	// prevent wall-clock-paced audio threads from drifting g_virtualCycles or deterministic core LCGs.
	bool IsExcludedAudioThread(uint32_t threadGuestVa) noexcept;
	bool ShouldAdvanceVirtualCyclesForThread(uint32_t threadGuestVa, bool parallelCore2, uint32_t assignedCoreIndex) noexcept;
	bool ShouldUseAudioTimesliceLcg(uint32_t threadGuestVa, bool parallelCore2, uint32_t assignedCoreIndex) noexcept;

	// Called from __OSThreadCoreIdle on the single scheduler thread when all 3 cores are idle.
	// Advances virtual clock directly to the next scheduled event (VSync / AX / Alarm).
	void AdvanceIdleToNextEvent(uint64_t soonestAlarmTimerTick);

	// Called from __OSThreadCoreIdle on every scheduler loop iteration to fire deterministic
	// VSync, AX audio frame, and Alarm updates strictly from virtual time.
	void TickDeterministicEvents();

	// Called from gx2Export_GX2SwapScanBuffers on the GX2 main core after GPU drain (normal frame)
	// or synthetic swap (resim frame). Marks a pending frame boundary; caller then yields to the
	// scheduler idle fiber where HandleBoundary() executes off all guest fiber stacks.
	void MarkFrameBoundary();

	// True when a frame swap boundary is pending handling on the scheduler idle fiber.
	bool HasPendingBoundary();

	// Executes on g_idleLoopFiber[0] (off all guest stacks!): captures frame delta snapshot,
	// drives self-test or netplay rollback/restore, and updates coreIndex if restored.
	void HandleBoundary(int32_t& coreIndex);

	// Current rollback frame index (0 before active, monotonic per simulation frame, rewinds on rollback).
	uint64_t GetSimFrame();
	// Monotonic boot swap counter (increments on every rendered frame boundary from boot).
	uint64_t GetBootSwapCount();
	// Deterministic console RTC (seconds since 2000-01-01 UTC; default 2026-01-01 00:00:00 UTC).
	uint64_t GetDeterministicRtcSecondsSince2000();

	// Wait until GetBootSwapCount() >= targetFrame (returns true if reached, false on timeout).
	bool WaitForBootFrame(uint64_t targetFrame, uint64_t timeoutMs);
	// Pause/resume/step at clean frame boundaries (for BrawlOnline --harness-port).
	void SetHarnessPaused(bool paused);
	bool IsHarnessPaused();
	void RequestHarnessFrameAdvance(uint64_t frames);
	// Wake any threads blocked in WaitForBootFrame() or harness pause waits on shutdown.
	void CancelBoundaryWaits() noexcept;

	// Harness runtime netplay & timing diagnostics
	std::optional<std::string> HarnessNetplayHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int delay, bool gcMode, uint64_t startBootFrame);
	std::optional<std::string> HarnessNetplayJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int slot, int delay, bool gcMode, uint64_t startBootFrame);
	std::optional<std::string> HarnessNetplayStart();
	void HarnessNetplayLeave();
	void FillHarnessNetplayStatus(picojson::object& out);
	void FillHarnessRollbackTimings(picojson::object& out);
	bool IsTestWaitingStart();
	// Strictly atomic stop signal safe to call from the Win32 GUI thread while CafeSystem
	// guest threads and Latte/Vulkan are still running (zero non-atomic transport access).
	void RequestNetStop() noexcept;
	void PrepareShutdownBeforeTitleStop();
	// Lifecycle hooks called by CafeSystem when launching/stopping a title (strictly AFTER
	// OSSchedulerEnd() + Latte_Stop() and BEFORE DestroyMemorySpace()). OnTitleStopped()
	// sends the gameplay kDisconnect burst and disarms CoW with zero live guest threads.
	void OnTitleStarted() noexcept;
	void OnTitleStopped() noexcept;
	void ShutdownAll();
	void NotifyHostAudioTransitionFade();

	// Monotonic steady-clock anchor for subframe input sampling.
	inline std::atomic<int64_t>& CurrentFrameDueNsStorage() noexcept
	{
		static std::atomic<int64_t> s_currentFrameDueNs{0};
		return s_currentFrameDueNs;
	}

	inline int64_t SteadyClockNs() noexcept
	{
		return static_cast<int64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	inline void SetCurrentFrameDueNs(int64_t dueNs) noexcept
	{
		CurrentFrameDueNsStorage().store(dueNs, std::memory_order_release);
	}

	inline int64_t GetCurrentFrameDueNs() noexcept
	{
		return CurrentFrameDueNsStorage().load(std::memory_order_acquire);
	}

	// Per-presented-frame timing entry passed in strict FIFO order from PPCThread (when a live
	// non-resim frame flushes GX2SwapScanBuffers) to LatteThread (VulkanRenderer::PublishOffscreenSlot).
	// Eliminates the cross-thread CurrentFrameDueNs overwrite race where Frame N+1's early prepaid
	// wake previously corrupted Frame N's PresentHold anchor with a future timestamp, and carries
	// real CPU throttle sleep slack matching BrawlOnline PresentStats::CopyDecision.
	struct PresentedFrameTiming
	{
		int64_t frameDueNs = 0;
		int64_t cpuThrottleSlackNs = 0;
	};

	class PresentedFrameTimingQueue
	{
	public:
		static constexpr size_t kCapacity = 16u;

		void Push(int64_t frameDueNs, int64_t cpuThrottleSlackNs) noexcept
		{
			std::lock_guard<std::mutex> lk(m_mtx);
			if (m_count >= kCapacity)
			{
				m_head = (m_head + 1u) % kCapacity;
				--m_count;
			}
			const size_t tail = (m_head + m_count) % kCapacity;
			m_ring[tail] = PresentedFrameTiming{ frameDueNs, std::max<int64_t>(0LL, cpuThrottleSlackNs) };
			++m_count;
		}

		bool Pop(PresentedFrameTiming& out) noexcept
		{
			std::lock_guard<std::mutex> lk(m_mtx);
			if (m_count == 0u)
			{
				out = PresentedFrameTiming{};
				return false;
			}
			out = m_ring[m_head];
			m_head = (m_head + 1u) % kCapacity;
			--m_count;
			return true;
		}

		void Reset() noexcept
		{
			std::lock_guard<std::mutex> lk(m_mtx);
			m_head = 0u;
			m_count = 0u;
		}

		size_t Size() const noexcept
		{
			std::lock_guard<std::mutex> lk(m_mtx);
			return m_count;
		}

	private:
		mutable std::mutex m_mtx;
		std::array<PresentedFrameTiming, kCapacity> m_ring{};
		size_t m_head = 0u;
		size_t m_count = 0u;
	};

	inline PresentedFrameTimingQueue& PresentedFrameTimingQueueInstance() noexcept
	{
		static PresentedFrameTimingQueue s_queue;
		return s_queue;
	}

	inline void PushPresentedFrameTiming(int64_t frameDueNs, int64_t cpuThrottleSlackNs) noexcept
	{
		PresentedFrameTimingQueueInstance().Push(frameDueNs, cpuThrottleSlackNs);
	}

	inline bool PopPresentedFrameTiming(PresentedFrameTiming& out) noexcept
	{
		return PresentedFrameTimingQueueInstance().Pop(out);
	}

	inline void ResetPresentedFrameTimings() noexcept
	{
		PresentedFrameTimingQueueInstance().Reset();
	}

	// Lock-free tracking of whether LatteThread has finished publishing the most recently
	// submitted live (non-resim) frame's swap. Allows PacedSleepLead to avoid triggering a
	// prepaid rollback while LatteThread is still actively drawing Frame N-1.
	struct LiveGpuSwapTracking
	{
		std::atomic<uint64_t> submittedSeq{ 0u };
		std::atomic<uint64_t> publishedSeq{ 0u };
	};

	inline LiveGpuSwapTracking& LiveGpuSwapTrackingInstance() noexcept
	{
		static LiveGpuSwapTracking s_tracking;
		return s_tracking;
	}

	inline void MarkLiveFrameGpuSwapped() noexcept
	{
		LiveGpuSwapTrackingInstance().submittedSeq.fetch_add(1u, std::memory_order_release);
	}

	inline void NotifyLattePublishedLiveFrame() noexcept
	{
		auto& tr = LiveGpuSwapTrackingInstance();
		const uint64_t target = tr.submittedSeq.load(std::memory_order_acquire);
		uint64_t cur = tr.publishedSeq.load(std::memory_order_relaxed);
		while (cur < target &&
		       !tr.publishedSeq.compare_exchange_weak(cur, target, std::memory_order_release, std::memory_order_relaxed))
		{
		}
	}

	inline bool HasPendingLiveFrameGpuSwap() noexcept
	{
		const auto& tr = LiveGpuSwapTrackingInstance();
		return tr.publishedSeq.load(std::memory_order_acquire) <
		       tr.submittedSeq.load(std::memory_order_acquire);
	}

	inline void ResetLiveFrameGpuSwapTracking() noexcept
	{
		auto& tr = LiveGpuSwapTrackingInstance();
		const uint64_t target = tr.submittedSeq.load(std::memory_order_acquire);
		tr.publishedSeq.store(target, std::memory_order_release);
	}

	inline LivePresentTelemetryTracker& LivePresentTelemetryInstance() noexcept
	{
		static LivePresentTelemetryTracker s_tracker;
		return s_tracker;
	}

	inline void ResetLivePresentTelemetry() noexcept
	{
		LivePresentTelemetryInstance().Reset();
	}

	inline void RecordLiveSimFrame() noexcept
	{
		LivePresentTelemetryInstance().RecordLiveSimFrame();
	}

	inline void RecordLiveSwapPublished() noexcept
	{
		LivePresentTelemetryInstance().RecordLiveSwapPublished();
	}

	inline void RecordLiveSwapAborted() noexcept
	{
		LivePresentTelemetryInstance().RecordLiveSwapAborted();
	}

	inline void RecordPresentHoldNegElapsed() noexcept
	{
		LivePresentTelemetryInstance().RecordPresentHoldNegElapsed();
	}

	inline void RecordLiveSwapPresented(int64_t presentWallNs) noexcept
	{
		LivePresentTelemetryInstance().RecordLiveSwapPresented(presentWallNs);
	}

	inline LivePresentTelemetrySnapshot SnapshotLivePresentTelemetry() noexcept
	{
		return LivePresentTelemetryInstance().Snapshot();
	}

	// Must be called on PPCThread at live (non-resim) frame BEGIN, strictly BEFORE guest
	// executes GX2SwapScanBuffers() for that frame. Guarantees that even on fast GPUs where
	// LatteThread finishes SwapBuffers() before PPCThread reaches saveFrameSlotImpl(),
	// PopPresentedFrameTiming() pops the exact current frame entry (zero +1 FIFO shift) and
	// NotifyLattePublishedLiveFrame() advances publishedSeq == submittedSeq (zero false pending).
	inline void BeginLiveNetPresentedFrame(int64_t frameDueNs, int64_t cpuThrottleSlackNs) noexcept
	{
		PushPresentedFrameTiming(frameDueNs, cpuThrottleSlackNs);
		MarkLiveFrameGpuSwapped();
		RecordLiveSimFrame();
	}

	// Policy predicate: during a live paced online netplay match, RestoreToFrame() MUST NOT
	// abort in-flight GPU draws/swaps of the already-committed live frame N-1 (aborting
	// IT_HLE_TRIGGER_SCANBUFFER_SWAP drops 1-in-3 frames during prepaid rollbacks -> 30fps chop).
	// Unpaced offline fuzz/test/seek paths may still abort abandoned draws immediately.
	inline constexpr bool ShouldAbortPendingGpuDrawsOnRestore(bool isLiveNetSession) noexcept
	{
		return !isLiveNetSession;
	}

	// ---- Gameplay-Only Rollback (Layer A: BaseSnapshot + per-match engage/disengage) ----
	// All four lifecycle calls execute on g_idleLoopFiber[0] inside HandleBoundary().
	class ITransportAdapter;
	void SetTransportAdapter(ITransportAdapter* adapter) noexcept;
	enum class PreMatchConnectState : uint8_t
	{
		Idle = 0,
		Connecting = 1,
		Succeeded = 2,
		Failed = 3,
		Canceled = 4,
	};

	// Fail-closed gate for engaging gameplay rollback after the async pre-match wait (#278/#280):
	// when a net session is required and not yet connected, ONLY PreMatchConnectState::Succeeded
	// authorizes EngageGameplayMatchRollback() - Idle, Canceled, Connecting, and Failed MUST NOT.
	inline constexpr bool ShouldEngageGameplayAfterPreMatchWait(
		PreMatchConnectState st, bool startNet, bool alreadyNetConnected) noexcept
	{
		if (!startNet || alreadyNetConnected)
			return true;
		return st == PreMatchConnectState::Succeeded;
	}

	// Bypass AudioLatencyRing automatic starvation pitch-drop (UpdateAutoSlowPaceLocked)
	// during networked rollback matches, Replay playback, and Live Spectate playback (#421, #430).
	// Unrelated local offline play keeps automatic starvation pacing enabled.
	inline constexpr bool ShouldBypassHostAudioAutoSlowPace(
		bool startNetSession, bool isReplayPlayback, bool isSpectatePlayback) noexcept
	{
		return startNetSession || isReplayPlayback || isSpectatePlayback;
	}

	bool IsHostAudioAutoSlowPaceBypassed() noexcept;

	bool StartPreMatchAsync(uint64_t timeoutMs = 30000);
	PreMatchConnectState PollPreMatchAsync(uint64_t* elapsedMsOut = nullptr);
	void CancelPreMatchAsync(bool sendDisconnectBurst = true);

	bool CaptureBaseSnapshot(int32_t coreIndex);
	bool HasBaseSnapshot();
	bool RestoreBaseSnapshot(int32_t& coreIndex);
	bool EngageGameplayMatchRollback(int32_t coreIndex, bool startNetSession);
	void DisengageGameplayMatchRollback(bool preserveTransport = false, bool sendDisconnectBurst = true);
	uint64_t GetCurrentMatchRamHash();
	uint64_t GetCachedMatchRamHash();
	struct NetHudMetrics
	{
		bool connected = false;
		bool peerDisconnected = false;
		bool postMatchFastDetach = false;
		int localSlot = 0;
		std::string remoteName;
		std::string remoteCode;
		int avgPingMs = -1;
		int32_t relayLegMs = -1;
		float jitterMs = 0.0f;
		std::string route;
		bool switchedToDirect = false;
		uint64_t framesPlayed = 0;
		uint64_t maxRollbackDepth = 0;
		uint64_t rollbacksTriggered = 0;
		uint64_t rollbackFramesTotal = 0;
		uint64_t stallWaits = 0;
		int inputDelay = 0;
		uint64_t desyncs = 0;
		uint64_t simFrame = 0;
		uint64_t stallMs = 0;
	};
	NetHudMetrics GetNetHudMetrics();
	bool HasPeerDisconnected();
	void ResetMatchPerfTelemetry() noexcept;
	void SetMatchPerfSpeculativePaused(bool paused) noexcept;
	bool IsMatchPerfArmed() noexcept;
	bool IsMatchPerfSpeculativePaused() noexcept;
	MatchPerfTelemetry SnapshotAndResetMatchPerfTelemetry() noexcept;
	bool GetLastMatchPerfTelemetry(MatchPerfTelemetry& out) noexcept;
	bool IsParallelCore2AudioActive() noexcept;
	void SetParallelCore2AudioActive(bool active) noexcept;
	void SetPostMatchStallTimeoutMs(uint32_t timeoutMs) noexcept;
	size_t FlushMatchEndInputTail(uint32_t tailFrames = 8u) noexcept;
	struct GameplayNetPeer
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
	std::optional<std::string> ConfigureGameplayNetHandover(int localSlot, uint16_t localPort,
	                                                        const std::vector<GameplayNetPeer>& peers,
	                                                        int delay, bool gcMode, uint8_t gcSlotMask = 0);

	// Returns true and writes deterministic input for (simFrame, channel) when rollback input override is active.
	// Buttons use VPAD bitmask (0x8000=A, 0x4000=B, 0x2000=X, 0x1000=Y, etc.); stick in [-1, 1].
	struct PadInput
	{
		uint32_t buttons = 0;
		float lx = 0.0f;
		float ly = 0.0f;
		float rx = 0.0f;
		float ry = 0.0f;
		float triggerL = 0.0f;
		float triggerR = 0.0f;
		bool hasRawGC = false;
		GameCube::PadStatus rawGC{};
		uint32_t rawMappedVpadButtons = 0u;
		// Native Wii Remote (kWAPDevCore=0) & Wiimote + Nunchuk (kWAPDevFreestyle=1) rollback payload.
		bool hasRawKpad = false;
		uint8_t kpadDevType = 0u;
		uint16_t kpadHold = 0u;
		float kpadFsStickX = 0.0f;
		float kpadFsStickY = 0.0f;
		float kpadAccSpeed = 0.0f;
		float kpadAccX = 0.0f;
		float kpadAccY = 0.0f;
		float kpadAccVertX = 0.0f;
	};
	bool TryGetRollbackInput(int32_t channel, PadInput& out);
	bool TryGetRollbackGCInput(int32_t port, GameCube::PadStatus& out);
	// Queries the 1000 Hz online mapped-controller sampler's MappedHistory<512> at scheduled `due`.
	bool TryGetMappedHostGcPadAt(GameCube::Clock::time_point due, GameCube::PadStatus& outPad,
	                             uint32_t* rawMappedVpadOut = nullptr) noexcept;

	inline constexpr size_t kMaxReplaySlots = 8u;

	struct ReplayPlaybackFrame
	{
		uint32_t frame = 0;
		uint8_t portsMask = 0;
		uint32_t checksum = 0;
		std::array<PadInput, kMaxReplaySlots> inputs{};
		std::array<GameCube::PadStatus, kMaxReplaySlots> gcInputs{};
	};

	struct ReplaySyncDigestPoint
	{
		int32_t frame = 0;
		uint32_t gameplayCrc32 = 0;
		uint64_t stateXxh64 = 0;
	};

	struct ReplayPlaybackOptions
	{
		std::string replayPath;
		std::string modLabel;
		uint8_t netplayMode = 0;
		int32_t startFrame = 0;
		int32_t endFrame = -1; // -1 = play to end of file
		int32_t playbackStopFrame = -1; // -1 = no interactive clip-mode stop boundary
		bool exitOnEnd = false;
		bool isCliReplay = false;
		bool renderMode = false;
		std::vector<ReplaySyncDigestPoint> syncDigests;
	};

	struct ReplayPlaybackHudState
	{
		bool active = false;
		bool isCliReplay = false;
		bool renderMode = false;
		bool renderSegmentDone = false;
		bool paused = false;
		bool seeking = false;
		bool reachedEnd = false;
		bool audioMuted = false;
		bool exitRequested = false;
		int32_t currentFrame = 0;
		uint32_t totalFrames = 0;
		int32_t startFrame = 0;
		int32_t endFrame = -1;
		int32_t seekFromFrame = -1;
		int32_t playbackStopFrame = -1;
		float speed = 1.0f;
		uint32_t driftCount = 0;
		size_t keyframeCount = 0;
		uint64_t keyframeBytes = 0;
		std::string replayPath;
		std::string modLabel;
	};

	inline constexpr uint64_t kClipRenderTicksPerSecond = 60'000'000ULL;
	inline constexpr uint64_t kClipRenderFrameTicks = 1'000'000ULL;

	struct ReplaySeekPresentDecision
	{
		bool stillSeeking = false;
		bool nextResimulating = false;
		bool nextPaused = false;
		bool enterPausedWait = false;
	};

	// Render the final 3 frames (targetFrame - 2 .. targetFrame) with nextResimulating == false
	// so double/triple-buffered GX2/Vulkan swapchain pipelines flush fresh frames on paused/seek targets.
	inline constexpr int32_t kReplaySeekPresentTailFrames = 2;

	// Pure replay seek/present transition evaluated before simulating `simFrame`.
	// Guarantees the final 2-3 frames (`simFrame + 2 >= targetFrame`) simulate and present
	// with `nextResimulating == false` BEFORE seeking completes or paused wait parks,
	// preventing black/stale triple-buffered frames on paused/seek targets.
	inline constexpr ReplaySeekPresentDecision DecideReplaySeekPresentStep(
		int32_t simFrame,
		int32_t targetFrame,
		bool seeking,
		bool pausedBeforeSeek) noexcept
	{
		ReplaySeekPresentDecision d{};
		if (!seeking)
		{
			d.stillSeeking = false;
			d.nextResimulating = false;
			d.nextPaused = pausedBeforeSeek;
			d.enterPausedWait = pausedBeforeSeek;
			return d;
		}
		if (static_cast<int64_t>(simFrame) + static_cast<int64_t>(kReplaySeekPresentTailFrames) <
		    static_cast<int64_t>(targetFrame))
		{
			d.stillSeeking = true;
			d.nextResimulating = true;
			d.nextPaused = false;
			d.enterPausedWait = false;
			return d;
		}
		if (simFrame <= targetFrame)
		{
			d.stillSeeking = true;
			d.nextResimulating = false;
			d.nextPaused = false;
			d.enterPausedWait = false;
			return d;
		}
		d.stillSeeking = false;
		d.nextResimulating = false;
		d.nextPaused = pausedBeforeSeek;
		d.enterPausedWait = pausedBeforeSeek;
		return d;
	}

	void SetReplayPlayback(bool active, uint8_t portsMask, uint8_t gcSlotMask,
	                       std::vector<ReplayPlaybackFrame> frames,
	                       ReplayPlaybackOptions opts = {});
	bool IsReplayPlaybackActive() noexcept;

	inline constexpr double kSpectateNominalFps = 59.94005994;
	inline constexpr double kSpectateNominalFrameNs = 1e9 / kSpectateNominalFps;
	inline constexpr float kSpectateMinPaceSpeed = 0.90f;
	inline constexpr float kSpectateMaxPaceSpeed = 1.10f;
	inline constexpr uint64_t kSpectateReanchorDriftNs = 250'000'000ULL;

	struct SpectateFramePaceStep
	{
		uint64_t nextLastPacedNs = 0;
		uint64_t paceSleepUntilNs = 0;
		uint64_t framePeriodNs = 0;
		bool nextResimulating = false;
	};

	// Pure live-spectate wall-clock pacing step evaluated once per completed frame
	// in HandleBoundary(). Honors Smash4Spectate's 0.98x / 1.00x / 1.02x live-edge
	// speed nudges at 59.94 fps, runs unthrottled during fast-forward catch-up with
	// skipPresent -> nextResimulating (matching --replay fast-forward / --resim-opt 1),
	// and cleanly re-anchors after buffering waits, catch-up exits, or >250ms stalls
	// so playback never bursts frames at hyper-speed.
	inline SpectateFramePaceStep ComputeSpectateFramePaceStep(
		uint64_t lastPacedNs,
		uint64_t nowNs,
		float targetSpeed,
		bool fastForward,
		bool skipPresent,
		bool resetPacer) noexcept
	{
		SpectateFramePaceStep out{};
		if (fastForward)
		{
			out.nextLastPacedNs = 0;
			out.paceSleepUntilNs = 0;
			out.framePeriodNs = 0;
			out.nextResimulating = skipPresent;
			return out;
		}

		const float safeSpeed = (std::isfinite(targetSpeed) && targetSpeed > 0.0f)
			? std::clamp(targetSpeed, kSpectateMinPaceSpeed, kSpectateMaxPaceSpeed)
			: 1.0f;
		const uint64_t periodNs = static_cast<uint64_t>(
			kSpectateNominalFrameNs / static_cast<double>(safeSpeed));
		out.framePeriodNs = periodNs;
		out.nextResimulating = false;

		const bool drifted = (lastPacedNs != 0) &&
			((nowNs > lastPacedNs)
				? ((nowNs - lastPacedNs) > kSpectateReanchorDriftNs)
				: ((lastPacedNs - nowNs) > kSpectateReanchorDriftNs));
		if (resetPacer || lastPacedNs == 0 || drifted)
		{
			out.nextLastPacedNs = nowNs;
			out.paceSleepUntilNs = 0;
			return out;
		}

		const uint64_t nextTargetNs = lastPacedNs + periodNs;
		out.nextLastPacedNs = nextTargetNs;
		out.paceSleepUntilNs = (nextTargetNs > nowNs) ? nextTargetNs : 0;
		return out;
	}

	// Pure predicate governing GPU idle drain before transitioning into a g_resimulating == true
	// fast-forward burst (live spectate catch-up or replay seek/fast-forward). Because resim
	// frames skip host GPU waits while guest NU::CommandManager continues writing MEM2 Display
	// Lists, draining the previously submitted rendered frame before entering resim prevents
	// Latte_ThreadEntry from parsing overwritten Display Lists (GPU command buffer error) and
	// guarantees the rendered stride frame finishes presenting before fast-forward resumes.
	inline constexpr bool ShouldDrainGpuBeforeEnteringResim(
		bool prevFrameWasResim,
		bool nextFrameIsResim,
		uint64_t prevRenderedHostMarker) noexcept
	{
		return nextFrameIsResim && (!prevFrameWasResim || prevRenderedHostMarker != 0u);
	}

	struct SpectatePlaybackSource
	{
		bool (*tryGetGcInput)(int32_t port, GameCube::PadStatus& out) noexcept = nullptr;
		bool (*tryGetPadInput)(int32_t slot, PadInput& out) noexcept = nullptr;
	};
	void SetSpectatePlayback(bool active, uint8_t portsMask, uint8_t gcSlotMask,
	                         SpectatePlaybackSource source = {}) noexcept;
	void SetSpectatePlaybackPacing(float targetSpeed,
	                               bool fastForward,
	                               bool skipPresent,
	                               bool resetPacer) noexcept;
	bool IsSpectatePlaybackActive() noexcept;
	void GetReplayPlaybackStats(bool& active, uint32_t& totalFrames, uint32_t& mismatches);
	ReplayPlaybackHudState GetReplayPlaybackHudState();
	void ReplayControlTogglePause();
	void ReplayControlSetPaused(bool paused);
	void ReplayControlStepForward(int32_t frames = 1);
	void ReplayControlStepBackward(int32_t frames = 1);
	void ReplayControlSetSpeed(float speed);
	void ReplayControlSeekToFrame(int32_t targetFrame);
	void ReplayControlSeekRelative(int32_t deltaFrames);
	void ReplayControlSetPlaybackStop(int32_t stopFrame);
	void ReplayControlStartRenderSegment(int32_t startFrame, int32_t endFrame);
	void ReplayControlRequestExit();
	void RequestReplayMatchSwitch() noexcept;
	bool IsReplayMatchSwitchPending() noexcept;
	void RegisterReplayHostTickCallback(void (*fn)()) noexcept;
	uint64_t ConsumeReplayRenderVideoTick() noexcept;
	uint64_t GetCurrentReplayRenderAudioTick() noexcept;
	bool IsReplayRenderSegmentDone() noexcept;
	void ResetReplayPlaybackAudioMute() noexcept;
	void FlushReplayRecording();
	void ClearReplayRecording();

	// ---- Subsystem snapshot hooks (implemented by each subsystem, invoked by Rollback) ----
	struct ThreadSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct AlarmSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct Gx2SubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct AudioSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct VpadSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};

	// Returns true when a retired host thread/alarm graveyard entry cannot be
	// referenced by either live rollback history (>= oldestRetainedEpoch) or
	// an active immutable BaseSnapshot (captured at pinnedBaseEpoch after ++epoch).
	inline bool CanPruneGraveyardEntry(uint64_t createEpoch,
	                                   uint64_t destroyEpoch,
	                                   uint64_t oldestRetainedEpoch,
	                                   uint64_t pinnedBaseEpoch = 0) noexcept
	{
		if (oldestRetainedEpoch == 0 || destroyEpoch >= oldestRetainedEpoch)
			return false;
		if (pinnedBaseEpoch == 0)
			return true;
		return (createEpoch >= pinnedBaseEpoch) || (destroyEpoch < pinnedBaseEpoch);
	}
}

// Subsystem snapshot/restore functions declared in their respective namespaces:
namespace coreinit
{
	struct RollbackThreadsSnapshot;
	uint64_t Rollback_CaptureThreads(std::shared_ptr<RollbackThreadsSnapshot>& out);
	void Rollback_RestoreThreads(const std::shared_ptr<RollbackThreadsSnapshot>& in);
	void Rollback_RestoreThreadsHostState(const std::shared_ptr<RollbackThreadsSnapshot>& in,
	                                      std::span<const uint32_t> excludedThreadVas = {});
	void Rollback_UnlinkExcludedThreadsFromRunQueues(std::span<const uint32_t> excludedThreadVas);
	void Rollback_RelinkExcludedThreadsToRunQueues(std::span<const uint32_t> excludedThreadVas,
	                                               std::span<const uint8_t> liveCoreMasks);
	void Rollback_RebuildCoreRunQueueCounts();
	void Rollback_PruneThreads(uint64_t oldestRetainedEpoch, uint64_t pinnedBaseEpoch = 0);
	size_t Rollback_GetThreadsSnapshotBytes(const std::shared_ptr<RollbackThreadsSnapshot>& in);
	uint64_t Rollback_HashThreads();
	uint64_t Rollback_CaptureAlarms(std::vector<uint8_t>& out);
	void Rollback_RestoreAlarms(const std::vector<uint8_t>& in,
	                            std::span<const std::pair<uint32_t, uint32_t>> excludedRamRanges = {});
	void Rollback_PruneAlarms(uint64_t oldestRetainedEpoch, uint64_t pinnedBaseEpoch = 0);
	uint64_t Rollback_GetSoonestAlarmTick();
}

namespace GX2
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace TCL
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
	void Rollback_AdvanceRetireMarkerFake(void* timestampOutBe64);
	void Rollback_WaitGpuIdle(bool abortPendingDraws = false);
	bool Rollback_ShouldAbortDraws();
	void Rollback_WaitGpuMarker(uint64_t targetHostSeq);
	uint64_t Rollback_GetHostSubmittedMarker();
	void Rollback_MarkFrameHasGpuGuestWrite();
	bool Rollback_ConsumeFrameHasGpuGuestWrite();
}

namespace snd_core
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
	void AXOut_updateDeterministic();
}

namespace vpad
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace padscore
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
	void OnVirtualRollbackKpadEnded() noexcept;
}

namespace nsyshid
{
	uint64_t Rollback_GetSoonestEventCycle();
	void Rollback_TickDeterministic(uint64_t virtualCycles);
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace H264
{
	struct RollbackSnapshot;
	std::shared_ptr<RollbackSnapshot> Rollback_CaptureState();
	void Rollback_RestoreState(const std::shared_ptr<RollbackSnapshot>& snap);
}

void LatteTiming_CaptureRollbackState(std::vector<uint8_t>& out);
void LatteTiming_RestoreRollbackState(const std::vector<uint8_t>& in);
