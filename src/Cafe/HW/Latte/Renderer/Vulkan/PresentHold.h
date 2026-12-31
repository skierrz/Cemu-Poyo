#pragma once

// Opt-in adaptive online presentation hold controller for smooth frame cadence (BrawlOnline parity).
//
// Cemu-Poyo policy (Safe opt-in default OFF = 0 ms; clean opt-in via config 1..8 ms or env):
// - Default OFF (0 ms) on VSync=0 monitors so raw lowest-latency presentation has zero extra
//   vkQueueSubmit / m_queueSubmitMutex overhead or display latency by default.
// - Explicit opt-in via config OnlinePresentHoldMs=1..8 (4 = Balanced, 8 = Smooth) or env
//   CEMU_PRESENT_HOLD_MS=auto|on|4|8. Explicit opt-out via OnlinePresentHoldMs=0 or env=0|off|false.
// - Legacy PresentHoldMs=0 and v0.3.32 auto-written OnlinePresentHoldMs=-1 both resolve to
//   safe Off (0 ms) while preserving any explicit user-chosen positive cap (1..8).
// - Auto-bypasses in menus, offline play, unpaced benchmarks, nullPresent mode, and
//   whenever the active Vulkan swapchain uses VK_PRESENT_MODE_FIFO_KHR.
// - Runs exclusively on vkPresentThread after waiting for the current frame's GPU
//   completion fence, with per-frame due-time + CPU throttle slack attribution (BrawlOnline
//   PresentStats::PresentHoldUntil parity) and strict negative-elapsed rejection.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace cafe::host {

struct PresentHoldPolicy {
    bool enabled = false;
    int64_t cap_ns = 0;
};

class PresentHold {
public:
    static constexpr int kConfigAutoPreset = -1;                // Default Auto: online adaptive <= 8 ms (BrawlOnline parity)
    static constexpr size_t kWindowSize = 120;
    static constexpr size_t kMinSamples = 20;                   // BrawlOnline HOLD_MIN_SAMPLES (no warmup over-hold)
    static constexpr int64_t kStallRejectNs = 16683333LL;       // 16.683 ms (1001/60000 s = 1 NTSC field)
    static constexpr int64_t kMaxRecordedArrivalNs = 250000000LL; // 250 ms upper sanity bound for stall ring entries
    static constexpr int64_t kMaxHoldNs = 8000000LL;            // 8.0 ms hard added hold cap (BrawlOnline HOLD_MAX_MS)
    static constexpr int64_t kBalancedHoldNs = 4000000LL;       // 4.0 ms balanced preset
    static constexpr int64_t kOnlineMaxHoldNs = kMaxHoldNs;
    static constexpr int64_t kOfflineVrrMaxHoldNs = 2500000LL;  // 2.5 ms offline VRR cap
    static constexpr int64_t kSlackReserveNs = 1000000LL;       // 1.0 ms safety reserve before 60 Hz vblank budget
    static constexpr int64_t kMaxAdaptiveDeadlineNs = kStallRejectNs - kSlackReserveNs; // 15.683 ms
    static constexpr uint32_t kMinBacklogPauseFrames = 30u;     // anti-thrash pause after backlogged present
    static constexpr uint32_t kMaxBacklogPauseFrames = 120u;
    static constexpr int64_t kMaxSlewUpPerFrameNs = 250000LL;   // +0.25 ms/frame upward slew cap
    static constexpr int64_t kMaxSlewDownPerFrameNs = 150000LL; // -0.15 ms/frame downward slew cap

    static int64_t slew_smoothed_hold_ns(int64_t prev_smoothed_ns, int64_t raw_target_ns,
                                         int64_t cap_ns, bool allow_instant_lock = true) noexcept {
        const int64_t clamped_target = std::clamp<int64_t>(raw_target_ns, 0, std::max<int64_t>(0, cap_ns));
        if (clamped_target <= 0) return 0;
        if (prev_smoothed_ns <= 0) {
            return allow_instant_lock ? clamped_target : std::min(clamped_target, kMaxSlewUpPerFrameNs);
        }
        if (clamped_target > prev_smoothed_ns) {
            return std::min(clamped_target, prev_smoothed_ns + kMaxSlewUpPerFrameNs);
        }
        return std::max(clamped_target, prev_smoothed_ns - kMaxSlewDownPerFrameNs);
    }

    static int64_t decay_smoothed_hold_on_pause_ns(int64_t prev_smoothed_ns) noexcept {
        if (prev_smoothed_ns <= kMaxSlewDownPerFrameNs) return 0;
        return prev_smoothed_ns - kMaxSlewDownPerFrameNs;
    }

    static bool is_auto_string(const char* v) noexcept {
        if (v == nullptr || *v == '\0') return false;
        return std::strcmp(v, "auto") == 0 || std::strcmp(v, "AUTO") == 0 ||
               std::strcmp(v, "on") == 0 || std::strcmp(v, "ON") == 0 ||
               std::strcmp(v, "true") == 0 || std::strcmp(v, "TRUE") == 0 ||
               std::strcmp(v, "-1") == 0;
    }

    static bool is_disable_string(const char* v) noexcept {
        if (v == nullptr || *v == '\0') return false;
        if (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0 || std::strcmp(v, "off") == 0 ||
            std::strcmp(v, "OFF") == 0) {
            return true;
        }
        char* end = nullptr;
        const double ms = std::strtod(v, &end);
        return end != v && *end == '\0' && std::isfinite(ms) && ms <= 0.0;
    }

    static int64_t parse_cap_ms_to_ns(const char* text, int64_t hard_cap_ns = kMaxHoldNs) noexcept {
        if (text == nullptr || *text == '\0' || hard_cap_ns <= 0) return 0;
        if (is_auto_string(text)) return std::min<int64_t>(kMaxHoldNs, hard_cap_ns);
        if (is_disable_string(text)) return 0;
        char* end = nullptr;
        const double ms = std::strtod(text, &end);
        if (end == text || !std::isfinite(ms) || ms <= 0.0) return 0;
        const double clamped_ns = std::clamp(ms * 1000000.0, 0.0, static_cast<double>(hard_cap_ns));
        return static_cast<int64_t>(std::llround(clamped_ns));
    }

    // Migrates legacy <PresentHoldMs> and v0.3.32 auto-written <OnlinePresentHoldMs>-1</OnlinePresentHoldMs>
    // cleanly to safe opt-in Off (0 ms) while preserving any explicit positive user cap (1..8):
    //   - has_v2 == true && v2_value > 0: clamp v2_value to [1, 8].
    //   - has_v2 == true && v2_value <= 0 (0 or v0.3.32 auto -1): return 0 (Off).
    //   - has_v2 == false && legacy_value > 0: clamp legacy_value to [1, 8].
    //   - has_v2 == false && legacy_value <= 0: return 0 (Off).
    static constexpr int resolve_config_preset_with_legacy_migration(
        bool has_v2, int v2_value, int legacy_value) noexcept {
        if (has_v2) {
            return (v2_value > 0) ? std::clamp(v2_value, 1, 8) : 0;
        }
        return (legacy_value > 0) ? std::clamp(legacy_value, 1, 8) : 0;
    }

    // Resolves Cemu-Poyo opt-in online presentation hold policy (safe OFF by default):
    //   - config_preset_ms <= 0 (0 = Off, or v0.3.32 auto -1): OFF unless env explicitly opts in.
    //   - config_preset_ms in 1..8: explicit opt-in cap ms (e.g. 4 = Balanced, 8 = Smooth).
    //   - Env override: CEMU_PRESENT_HOLD_MS=0|off|false|auto|on|4|8.
    static PresentHoldPolicy resolve_cemu_opt_in_policy(
        bool rollback_active,
        bool null_present,
        bool is_fifo_present_mode,
        int config_preset_ms,
        const char* env_override = nullptr) noexcept {
        if (!rollback_active || null_present || is_fifo_present_mode) {
            return {false, 0};
        }
        int64_t cap_ns = 0;
        if (env_override != nullptr && env_override[0] != '\0') {
            cap_ns = parse_cap_ms_to_ns(env_override, kMaxHoldNs);
        } else if (config_preset_ms > 0) {
            const int clamped_ms = std::clamp(config_preset_ms, 0, 8);
            cap_ns = static_cast<int64_t>(clamped_ms) * 1000000LL;
        }
        return cap_ns > 0 ? PresentHoldPolicy{true, cap_ns} : PresentHoldPolicy{false, 0};
    }

    static PresentHoldPolicy resolve_live_cemu_policy(
        bool rollback_active,
        bool null_present,
        bool is_fifo_present_mode,
        int config_preset_ms) noexcept {
        return resolve_cemu_opt_in_policy(
            rollback_active,
            null_present,
            is_fifo_present_mode,
            config_preset_ms,
            std::getenv("CEMU_PRESENT_HOLD_MS"));
    }

    void set_online(bool online) noexcept {
        if (online_ == online) return;
        online_ = online;
        if (!online_) {
            target_hold_ns_ = 0;
            adaptive_deadline_offset_ns_ = 0;
        } else {
            recompute_target();
        }
    }

    void set_max_hold_ns(int64_t cap_ns) noexcept {
        const int64_t clamped = std::clamp<int64_t>(cap_ns, 0, kMaxHoldNs);
        if (max_hold_ns_ == clamped) return;
        max_hold_ns_ = clamped;
        if (online_) recompute_target();
    }

    int64_t max_hold_ns() const noexcept { return max_hold_ns_; }
    bool online() const noexcept { return online_; }

    void reset() noexcept {
        count_ = 0;
        cursor_ = 0;
        kept_count_ = 0;
        target_hold_ns_ = 0;
        adaptive_deadline_offset_ns_ = 0;
        median_render_ns_ = 0;
        p95_render_ns_ = 0;
        backlog_pause_remaining_ = 0u;
        backlog_pause_window_ = kMinBacklogPauseFrames;
        clean_frames_after_pause_ = 0u;
    }

    // Records a paced frame's arrival after its scheduled due time into the 120-frame rolling ring.
    // Stall frames (>= median + 16.683 ms) are filtered out in recompute_target() (BrawlOnline #314)
    // so a transient hitch never pins the adaptive hold to 8 ms.
    bool record_render_duration(int64_t duration_ns, bool is_hidden_resim = false) noexcept {
        if (is_hidden_resim || duration_ns < 0 || duration_ns > kMaxRecordedArrivalNs) return false;
        window_[cursor_ % kWindowSize] = duration_ns;
        ++cursor_;
        if (count_ < kWindowSize) ++count_;
        recompute_target();
        return true;
    }

    int64_t target_hold_ns() const noexcept { return online_ ? target_hold_ns_ : 0; }
    int64_t adaptive_deadline_offset_ns() const noexcept { return online_ ? adaptive_deadline_offset_ns_ : 0; }
    int64_t median_render_ns() const noexcept { return median_render_ns_; }
    int64_t p95_render_ns() const noexcept { return p95_render_ns_; }
    size_t sample_count() const noexcept { return count_; }
    size_t kept_sample_count() const noexcept { return kept_count_; }
    bool is_warmed_up() const noexcept { return kept_count_ >= kMinSamples; }

    int64_t hold_deadline(int64_t frame_start_ns) const noexcept {
        if (!online_) return frame_start_ns;
        return frame_start_ns + target_hold_ns_;
    }

    int64_t available_cpu_slack_ns(int64_t current_elapsed_ns,
                                   int64_t frame_budget_ns = kStallRejectNs) const noexcept {
        const int64_t safe_elapsed = std::max<int64_t>(0, current_elapsed_ns);
        const int64_t frame_slack = std::max<int64_t>(0, frame_budget_ns - kSlackReserveNs - safe_elapsed);
        if (count_ == 0) return frame_slack;
        const int64_t steady_slack = std::max<int64_t>(0, frame_budget_ns - kSlackReserveNs - median_render_ns_);
        return std::min(frame_slack, steady_slack);
    }

    static int64_t clamp_hold_to_slack_ns(int64_t desired_sleep_ns, int64_t max_hold_ns,
                                          int64_t cpu_slack_ns) noexcept {
        if (desired_sleep_ns <= 0 || max_hold_ns <= 0 || cpu_slack_ns <= 0) return 0;
        const int64_t hard_cap = std::min<int64_t>(max_hold_ns, kMaxHoldNs);
        return std::min({desired_sleep_ns, hard_cap, cpu_slack_ns});
    }

    // BrawlOnline PresentStats::PresentHoldUntil equivalent:
    // Computes the safe additional sleep duration (in ns) for a frame arriving at `now_ns`
    // after `frame_due_ns`, strictly rejecting negative elapsed_ns (future due anchor), and
    // clamping to <= min(cap_ns, 8 ms, budget_slack, cpu_throttle_slack_ns) so low-spec GPUs
    // and frames without CPU throttle slack automatically back off to 0 ms.
    int64_t compute_present_hold_sleep_ns(int64_t frame_due_ns,
                                          int64_t now_ns,
                                          int64_t smoothed_deadline_offset_ns,
                                          int64_t cap_ns,
                                          int64_t frame_budget_ns = kStallRejectNs,
                                          int64_t cpu_throttle_slack_ns = kMaxHoldNs) const noexcept {
        if (!online_ || cap_ns <= 0 || !is_warmed_up() || frame_due_ns <= 0) return 0;
        const int64_t elapsed_ns = now_ns - frame_due_ns;
        if (elapsed_ns < 0) return 0;
        const int64_t desired_sleep_ns = (frame_due_ns + smoothed_deadline_offset_ns) - now_ns;
        const int64_t budget_slack_ns = available_cpu_slack_ns(elapsed_ns, frame_budget_ns);
        const int64_t effective_slack_ns = std::min(budget_slack_ns, std::max<int64_t>(0LL, cpu_throttle_slack_ns));
        return clamp_hold_to_slack_ns(desired_sleep_ns, cap_ns, effective_slack_ns);
    }

    // BrawlOnline PresentStats.cpp:708-717 exact sample order:
    // Computes the hold sleep for the arriving frame strictly against the PRIOR rolling window
    // (preventing a frame from self-biasing its own hold target), then records `now_ns - frame_due_ns`.
    // Rejects negative elapsed_ns cleanly without sleeping or poisoning the rolling window.
    int64_t compute_and_record_present_hold_sleep_ns(int64_t frame_due_ns,
                                                     int64_t now_ns,
                                                     int64_t& io_smoothed_deadline_offset_ns,
                                                     bool& io_hold_primed,
                                                     size_t queue_depth,
                                                     int64_t cap_ns,
                                                     int64_t frame_budget_ns = kStallRejectNs,
                                                     int64_t cpu_throttle_slack_ns = kMaxHoldNs) noexcept {
        if (!online_ || cap_ns <= 0 || frame_due_ns <= 0) {
            return 0;
        }
        const int64_t elapsed_ns = now_ns - frame_due_ns;
        if (elapsed_ns < 0) {
            io_smoothed_deadline_offset_ns = decay_smoothed_hold_on_pause_ns(io_smoothed_deadline_offset_ns);
            return 0;
        }
        int64_t sleep_ns = 0;
        if (!consume_backlog_pause(queue_depth) && is_warmed_up()) {
            io_smoothed_deadline_offset_ns = slew_smoothed_hold_ns(
                io_smoothed_deadline_offset_ns,
                adaptive_deadline_offset_ns(),
                kMaxAdaptiveDeadlineNs,
                !io_hold_primed);
            io_hold_primed = true;
            sleep_ns = compute_present_hold_sleep_ns(
                frame_due_ns, now_ns, io_smoothed_deadline_offset_ns, cap_ns, frame_budget_ns, cpu_throttle_slack_ns);
        } else {
            io_smoothed_deadline_offset_ns = decay_smoothed_hold_on_pause_ns(io_smoothed_deadline_offset_ns);
        }
        (void)record_render_duration(elapsed_ns, /*is_hidden_resim=*/false);
        return sleep_ns;
    }

    static bool should_skip_backlogged(size_t queue_depth) noexcept { return queue_depth > 1; }

    bool consume_backlog_pause(size_t queue_depth) noexcept {
        if (should_skip_backlogged(queue_depth)) {
            backlog_pause_remaining_ = backlog_pause_window_;
            backlog_pause_window_ = std::min(backlog_pause_window_ * 2u, kMaxBacklogPauseFrames);
            clean_frames_after_pause_ = 0u;
            return true;
        }
        if (backlog_pause_remaining_ > 0u) {
            --backlog_pause_remaining_;
            return true;
        }
        if (backlog_pause_window_ > kMinBacklogPauseFrames) {
            ++clean_frames_after_pause_;
            if (clean_frames_after_pause_ >= kWindowSize) {
                backlog_pause_window_ = kMinBacklogPauseFrames;
                clean_frames_after_pause_ = 0u;
            }
        }
        return false;
    }

    uint32_t backlog_pause_remaining() const noexcept { return backlog_pause_remaining_; }

private:
    void recompute_target() noexcept {
        if (count_ == 0) {
            kept_count_ = 0;
            target_hold_ns_ = 0;
            adaptive_deadline_offset_ns_ = 0;
            median_render_ns_ = 0;
            p95_render_ns_ = 0;
            return;
        }
        std::array<int64_t, kWindowSize> sorted{};
        std::copy_n(window_.data(), count_, sorted.data());
        std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(count_));
        median_render_ns_ = sorted[count_ / 2u];

        // BrawlOnline #314 stall exclusion: discard arrivals >= median + 1 field (16.683 ms)
        // before computing the 95th percentile so transient hitches never pin holds to 8 ms.
        const int64_t stall_line_ns = median_render_ns_ + kStallRejectNs;
        std::array<int64_t, kWindowSize> kept{};
        size_t m = 0;
        for (size_t i = 0; i < count_; ++i) {
            if (window_[i] < stall_line_ns) {
                kept[m++] = window_[i];
            }
        }
        kept_count_ = m;
        if (m < kMinSamples) {
            p95_render_ns_ = 0;
            target_hold_ns_ = 0;
            adaptive_deadline_offset_ns_ = 0;
            return;
        }
        std::sort(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(m));
        const size_t p95_idx = static_cast<size_t>(0.95 * static_cast<double>(m - 1u));
        p95_render_ns_ = kept[std::min(p95_idx, m - 1u)];

        if (!online_ || max_hold_ns_ <= 0) {
            target_hold_ns_ = 0;
            adaptive_deadline_offset_ns_ = 0;
            return;
        }
        const int64_t eff_cap_ns = std::min<int64_t>(max_hold_ns_, kMaxHoldNs);
        target_hold_ns_ = std::clamp<int64_t>(p95_render_ns_, 0, eff_cap_ns);
        const int64_t max_from_median =
            std::min<int64_t>(kMaxAdaptiveDeadlineNs, median_render_ns_ + eff_cap_ns);
        adaptive_deadline_offset_ns_ = std::clamp<int64_t>(p95_render_ns_, 0, max_from_median);
    }

    bool online_ = false;
    int64_t max_hold_ns_ = kMaxHoldNs;
    std::array<int64_t, kWindowSize> window_{};
    size_t count_ = 0;
    size_t cursor_ = 0;
    size_t kept_count_ = 0;
    int64_t target_hold_ns_ = 0;
    int64_t adaptive_deadline_offset_ns_ = 0;
    int64_t median_render_ns_ = 0;
    int64_t p95_render_ns_ = 0;
    uint32_t backlog_pause_remaining_ = 0u;
    uint32_t backlog_pause_window_ = kMinBacklogPauseFrames;
    uint32_t clean_frames_after_pause_ = 0u;
};

} // namespace cafe::host
