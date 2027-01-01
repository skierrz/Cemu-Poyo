#pragma once

#include <cstdint>

namespace Rollback
{
	inline constexpr int32_t kReplayRenderWarmupFrames = 4;

	enum class ReplayRenderBoundaryAction : uint8_t
	{
		BreakForMatchSwitch = 0,
		WaitPausedDone,
		SeekBeforeStart,
		EndSegmentNow,
		RecordFrameNow,
	};

	struct ReplayRenderBoundaryDecision
	{
		ReplayRenderBoundaryAction action = ReplayRenderBoundaryAction::WaitPausedDone;
		bool nextResimulating = false;
	};

	// Pure replay --render boundary transition evaluated on `simFrame` inside HandleBoundary().
	// When `pendingMatchSwitch` is true (cross-file combo clip or sequential reused-process
	// RenderQueue job armed `g_pendingLaunch` while still inside Replay 1's MeleeScene),
	// HandleBoundary() MUST break immediately back to Smash4Session::OnFrame without touching
	// ClipRecorder or comparing Replay 1's stale `simFrame` against Replay 2's `clipEnd`.
	inline constexpr ReplayRenderBoundaryDecision DecideReplayRenderBoundaryStep(
		bool pendingMatchSwitch,
		bool renderSegmentDone,
		int32_t simFrame,
		int32_t clipStart,
		uint32_t clipEnd) noexcept
	{
		ReplayRenderBoundaryDecision d{};
		if (pendingMatchSwitch)
		{
			d.action = ReplayRenderBoundaryAction::BreakForMatchSwitch;
			d.nextResimulating = false;
			return d;
		}
		if (renderSegmentDone)
		{
			d.action = ReplayRenderBoundaryAction::WaitPausedDone;
			d.nextResimulating = false;
			return d;
		}
		if (simFrame < clipStart)
		{
			d.action = ReplayRenderBoundaryAction::SeekBeforeStart;
			d.nextResimulating = (static_cast<int64_t>(simFrame) + static_cast<int64_t>(kReplayRenderWarmupFrames) <
			                      static_cast<int64_t>(clipStart));
			return d;
		}
		if (simFrame >= 0 && static_cast<uint32_t>(simFrame) >= clipEnd)
		{
			d.action = ReplayRenderBoundaryAction::EndSegmentNow;
			d.nextResimulating = false;
			return d;
		}
		d.action = ReplayRenderBoundaryAction::RecordFrameNow;
		d.nextResimulating = false;
		return d;
	}
} // namespace Rollback
