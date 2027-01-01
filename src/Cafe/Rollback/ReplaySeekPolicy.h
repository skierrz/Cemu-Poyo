#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>

namespace Rollback
{
	inline constexpr uint64_t kReplaySeekOverlayRepaintIntervalNs = 33'333'333ULL; // ~30 Hz during seek fast-forward

	// Enforces the global lock-ordering invariant against IOSU-FSA:
	//   FSAIoThread (src/Cafe/IOSU/fsa/iosu_fsa.cpp) holds s_fsaRollbackMutex across
	//   FSA disk I/O AND IOS_ResourceReply() -> IPCDriver_NotifyResponses() ->
	//   IPCQuiesceCoordinator::PrepareReplyDeliveryWithTokens(), which blocks indefinitely
	//   while m_ramSnapshotBarrierDepth > 0.
	// Therefore, capturing FSA rollback state (which acquires s_fsaRollbackMutex) MUST
	// ALWAYS execute strictly BEFORE arming IPC_ScopedRamSnapshotBarrier!
	template <typename CaptureFsaFn, typename RunUnderRamBarrierFn>
	inline void ExecuteDeadlockFreeSnapshotCapture(CaptureFsaFn&& captureFsa,
	                                               RunUnderRamBarrierFn&& runUnderRamBarrier)
	{
		captureFsa();
		runUnderRamBarrier();
	}

	// Pure predicate governing periodic overlay repaint requests during interactive
	// replay seek fast-forward bursts (g_replaySeeking && nextResimulating == true).
	// Keeps video + ImGui seek bar + Pause/Cancel/Exit input alive at ~30 Hz across
	// multi-hundred-frame seeks without interfering with headless --render captures.
	inline constexpr bool ShouldRequestReplaySeekOverlayRepaint(
		bool isRenderMode,
		bool seeking,
		bool nextResimulating,
		uint64_t nowNs,
		uint64_t lastRepaintNs,
		uint64_t intervalNs = kReplaySeekOverlayRepaintIntervalNs) noexcept
	{
		if (isRenderMode || !seeking || !nextResimulating)
			return false;
		if (lastRepaintNs == 0u || nowNs < lastRepaintNs)
			return true;
		return (nowNs - lastRepaintNs) >= intervalNs;
	}

	// Pure fallback keyframe selector when restoring `failedKf` fails (e.g., background
	// ZSTD worker OOM evicted that keyframe between lookup and restore). Strictly
	// decreases toward base keyframe 0 and terminates with -1 when no earlier keyframe exists.
	template <typename NearestAtOrBeforeFn>
	inline int32_t ResolveReplayKeyframeRestoreFallback(int32_t failedKf,
	                                                    NearestAtOrBeforeFn&& nearestAtOrBeforeFn)
	{
		if (failedKf <= 0)
			return -1;
		const int32_t candidate = nearestAtOrBeforeFn(failedKf - 1);
		if (candidate >= 0 && candidate < failedKf)
			return candidate;
		return -1;
	}

	enum class ReplaySeekCtrlAction : uint8_t
	{
		TogglePause = 0,
		SetPaused,
		StepForward,
		StepBackward,
		SeekToFrame,
		SeekRelative,
		StartRenderSegment,
	};

	struct ReplaySeekState
	{
		bool paused = false;
		bool pausedBeforeSeek = false;
		bool seeking = false;
		bool reachedEnd = false;
		int32_t seekTargetFrame = 0;
		int32_t seekFromFrame = -1;
		int32_t pendingSteps = 0;
	};

	struct ReplaySeekCtrlEffects
	{
		bool needRestore = false;
		int32_t restoreTargetKf = 0;
		bool resetPacerNow = false;
		bool syncCursorToBestKf = false;
		int32_t syncedKf = 0;
		bool restartFromStartFrame = false;
	};

	// Pure replay playback control transition applied while draining queued seek/pause/step
	// commands in HandleBoundary(). Preserves pending `effects.needRestore` across trailing
	// SetPaused/TogglePause commands, keeps `pausedBeforeSeek` synchronized when Play/Pause
	// is issued mid-seek, accumulates consecutive SeekRelative taps from the active seek
	// target, and avoids redundant keyframe restores when already displaying the target frame.
	template <typename NearestAtOrBeforeFn>
	inline void ApplyReplaySeekControl(ReplaySeekState& state,
	                                   ReplaySeekCtrlEffects& effects,
	                                   ReplaySeekCtrlAction action,
	                                   int32_t intArg,
	                                   bool boolArg,
	                                   int32_t curFrame,
	                                   int32_t maxValidFrame,
	                                   NearestAtOrBeforeFn&& nearestAtOrBeforeFn)
	{
		const int32_t safeMax = std::max<int32_t>(0, maxValidFrame);
		const int32_t displayedF = (curFrame > 0) ? (curFrame - 1) : 0;

		switch (action)
		{
		case ReplaySeekCtrlAction::TogglePause:
			if (state.reachedEnd && state.paused)
			{
				state.paused = false;
				state.pausedBeforeSeek = false;
				state.reachedEnd = false;
				effects.restartFromStartFrame = true;
			}
			else if (state.seeking)
			{
				state.pausedBeforeSeek = !state.pausedBeforeSeek;
				state.paused = state.pausedBeforeSeek;
				state.pendingSteps = 0;
				effects.resetPacerNow = true;
			}
			else
			{
				state.paused = !state.paused;
				state.pendingSteps = 0;
				effects.resetPacerNow = true;
			}
			break;

		case ReplaySeekCtrlAction::SetPaused:
			state.paused = boolArg;
			state.pendingSteps = 0;
			if (state.seeking)
				state.pausedBeforeSeek = boolArg;
			if (!state.paused)
				effects.resetPacerNow = true;
			break;

		case ReplaySeekCtrlAction::StepForward:
			if (!state.reachedEnd)
			{
				state.paused = true;
				state.seeking = false;
				effects.needRestore = false;
				const int64_t nextSteps = static_cast<int64_t>(state.pendingSteps) + static_cast<int64_t>(std::max<int32_t>(0, intArg));
				state.pendingSteps = static_cast<int32_t>(std::min<int64_t>(600, nextSteps));
			}
			break;

		case ReplaySeekCtrlAction::StepBackward:
		{
			const int64_t rawTarget = static_cast<int64_t>(displayedF) - static_cast<int64_t>(std::max<int32_t>(0, intArg));
			const int32_t target = static_cast<int32_t>(std::clamp<int64_t>(rawTarget, 0, safeMax));
			state.paused = true;
			state.pausedBeforeSeek = true;
			state.pendingSteps = 0;
			state.reachedEnd = false;
			const int32_t bestKf = nearestAtOrBeforeFn(target);
			effects.needRestore = true;
			effects.restoreTargetKf = bestKf;
			effects.syncCursorToBestKf = true;
			effects.syncedKf = bestKf;
			state.seekTargetFrame = target;
			// Keep seeking armed even when target == bestKf so target executes 1 non-resim present frame.
			state.seeking = true;
			break;
		}

		case ReplaySeekCtrlAction::StartRenderSegment:
		{
			const int32_t targetStart = std::clamp<int32_t>(intArg, 0, safeMax);
			state.reachedEnd = false;
			state.paused = false;
			state.pausedBeforeSeek = false;
			state.seekFromFrame = curFrame;
			const int32_t bestKf = nearestAtOrBeforeFn(targetStart);
			if (targetStart < curFrame || (bestKf > curFrame && bestKf <= targetStart))
			{
				effects.needRestore = true;
				effects.restoreTargetKf = bestKf;
				state.seekTargetFrame = targetStart;
				state.seeking = true;
			}
			else if (targetStart > curFrame)
			{
				effects.needRestore = false;
				state.seekTargetFrame = targetStart;
				state.seeking = true;
			}
			else
			{
				effects.needRestore = false;
				state.seeking = false;
			}
			break;
		}

		case ReplaySeekCtrlAction::SeekToFrame:
		case ReplaySeekCtrlAction::SeekRelative:
		{
			const int32_t relBase = state.seeking ? state.seekTargetFrame : displayedF;
			const int64_t rawTarget64 = (action == ReplaySeekCtrlAction::SeekRelative)
				? (static_cast<int64_t>(relBase) + static_cast<int64_t>(intArg))
				: static_cast<int64_t>(intArg);
			const int32_t target = static_cast<int32_t>(std::clamp<int64_t>(rawTarget64, 0, safeMax));

			if (!state.seeking && curFrame > 0 && target == displayedF && !state.reachedEnd)
			{
				effects.needRestore = false;
				state.seeking = false;
				break;
			}

			if (!state.seeking)
				state.pausedBeforeSeek = state.paused;
			state.seekFromFrame = curFrame;
			state.pendingSteps = 0;
			state.reachedEnd = false;
			const int32_t bestKf = nearestAtOrBeforeFn(target);
			if (target < curFrame || (bestKf > curFrame && bestKf <= target))
			{
				effects.needRestore = true;
				effects.restoreTargetKf = bestKf;
				state.seekTargetFrame = target;
				state.seeking = true;
			}
			else if (target > displayedF || curFrame == 0)
			{
				effects.needRestore = false;
				state.seekTargetFrame = target;
				state.seeking = true;
			}
			else
			{
				effects.needRestore = false;
				state.seeking = false;
			}
			break;
		}
		}
	}
} // namespace Rollback
