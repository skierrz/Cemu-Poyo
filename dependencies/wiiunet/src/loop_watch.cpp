#include "wiiunet/loop_watch.h"

#include <algorithm>
#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <pthread.h>
#elif defined(__linux__)
#include <ctime>
#include <pthread.h>
#endif

namespace wiiunet {

namespace {

std::atomic<unsigned> g_mark_generation{0u};
thread_local unsigned t_marked_generation = 0u;

#if defined(_WIN32)
// Handle for the marked game thread. Earlier handles stay open because a watchdog
// thread may concurrently read one, and a process marks a game thread only once
// per match/session.
std::atomic<HANDLE> g_game_thread_handle{nullptr};

int64_t filetime_to_ns(const FILETIME& ft) noexcept {
    const uint64_t ticks_100ns =
        (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
    return static_cast<int64_t>(ticks_100ns * 100ull);
}
#elif defined(__APPLE__)
std::atomic<mach_port_t> g_game_thread_port{MACH_PORT_NULL};
#elif defined(__linux__)
std::atomic<bool> g_have_thread_clock{false};
std::atomic<clockid_t> g_game_thread_clock{};
#endif

} // namespace

void mark_game_thread() noexcept {
    const unsigned cur_gen = g_mark_generation.load(std::memory_order_relaxed);
    if (t_marked_generation != 0u && t_marked_generation == cur_gen) {
        return;
    }
#if defined(_WIN32)
    HANDLE dup = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                        THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
        g_game_thread_handle.store(dup, std::memory_order_release);
    }
#elif defined(__APPLE__)
    g_game_thread_port.store(pthread_mach_thread_np(pthread_self()), std::memory_order_release);
#elif defined(__linux__)
    clockid_t clk{};
    if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
        g_game_thread_clock.store(clk, std::memory_order_release);
        g_have_thread_clock.store(true, std::memory_order_release);
    }
#endif
    t_marked_generation = g_mark_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
}

int64_t game_thread_cpu_ns() noexcept {
#if defined(_WIN32)
    const HANDLE h = g_game_thread_handle.load(std::memory_order_acquire);
    if (!h) return -1;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(h, &created, &exited, &kernel, &user)) {
        return -1;
    }
    return filetime_to_ns(kernel) + filetime_to_ns(user);
#elif defined(__APPLE__)
    const mach_port_t port = g_game_thread_port.load(std::memory_order_acquire);
    if (port == MACH_PORT_NULL) return -1;
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
        return -1;
    }
    return (static_cast<int64_t>(info.user_time.seconds) + static_cast<int64_t>(info.system_time.seconds)) *
               1'000'000'000ll +
           (static_cast<int64_t>(info.user_time.microseconds) +
            static_cast<int64_t>(info.system_time.microseconds)) *
               1'000ll;
#elif defined(__linux__)
    if (!g_have_thread_clock.load(std::memory_order_acquire)) return -1;
    timespec ts{};
    if (clock_gettime(g_game_thread_clock.load(std::memory_order_acquire), &ts) != 0) {
        return -1;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000ll + static_cast<int64_t>(ts.tv_nsec);
#else
    return -1;
#endif
}

SystemCpuTimes system_cpu_ns() noexcept {
#if defined(_WIN32)
    // On Windows, GetSystemTimes kernel time includes idle time.
    FILETIME idle{}, kernel{}, user{};
    if (!GetSystemTimes(&idle, &kernel, &user)) {
        return {};
    }
    const int64_t total = filetime_to_ns(kernel) + filetime_to_ns(user);
    const int64_t idle_ns = filetime_to_ns(idle);
    const int64_t busy = (total >= idle_ns) ? (total - idle_ns) : 0;
    return SystemCpuTimes{busy, total};
#elif defined(__APPLE__)
    host_cpu_load_info_data_t info{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&info), &count) !=
        KERN_SUCCESS) {
        return {};
    }
    const int64_t idle = static_cast<int64_t>(info.cpu_ticks[CPU_STATE_IDLE]);
    const int64_t total = idle + static_cast<int64_t>(info.cpu_ticks[CPU_STATE_USER]) +
                          static_cast<int64_t>(info.cpu_ticks[CPU_STATE_SYSTEM]) +
                          static_cast<int64_t>(info.cpu_ticks[CPU_STATE_NICE]);
    return SystemCpuTimes{(total - idle) * 10'000'000ll, total * 10'000'000ll};
#elif defined(__linux__)
    FILE* f = std::fopen("/proc/stat", "r");
    if (!f) return {};
    unsigned long long v[8]{};
    const int n = std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                              &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    std::fclose(f);
    if (n < 4) return {};
    int64_t total = 0;
    for (int i = 0; i < n; ++i) {
        total += static_cast<int64_t>(v[i]);
    }
    const int64_t idle = static_cast<int64_t>(v[3] + (n >= 5 ? v[4] : 0ull));
    const int64_t busy = (total >= idle) ? (total - idle) : 0;
    return SystemCpuTimes{busy * 10'000'000ll, total * 10'000'000ll};
#else
    return {};
#endif
}

const char* stall_cause_name(StallCause cause) noexcept {
    switch (cause) {
    case StallCause::kNone:
        return "none";
    case StallCause::kGameThreadSpin:
        return "game_thread_spin";
    case StallCause::kOsCpuStarvation:
        return "os_cpu_starvation";
    case StallCause::kNetworkStall:
        return "network_stall";
    case StallCause::kWaitOrLockStall:
        return "wait_or_lock_stall";
    }
    return "unknown";
}

StallCause classify_loop_stall(double thread_cpu_pct,
                               double system_cpu_pct,
                               bool net_quiet) noexcept {
    if (thread_cpu_pct >= 50.0) {
        return StallCause::kGameThreadSpin;
    }
    if (thread_cpu_pct >= 0.0 && thread_cpu_pct < 20.0 && system_cpu_pct >= 70.0) {
        return StallCause::kOsCpuStarvation;
    }
    if (net_quiet) {
        return StallCause::kNetworkStall;
    }
    return StallCause::kWaitOrLockStall;
}

LoopWatch::LoopWatch(const LoopWatchConfig& cfg) noexcept : cfg_(cfg) {
    if (cfg_.stall_threshold_us < 10'000ull) {
        cfg_.stall_threshold_us = 10'000ull;
    }
    if (cfg_.repeat_max_us < cfg_.stall_threshold_us) {
        cfg_.repeat_max_us = cfg_.stall_threshold_us;
    }
}

void LoopWatch::arm(uint64_t now_us) noexcept {
    last_beat_us_.store(now_us, std::memory_order_relaxed);
    base_beat_us_ = now_us;
    base_cpu_at_us_ = now_us;
    base_thread_cpu_ns_ = game_thread_cpu_ns();
    base_sys_cpu_ = system_cpu_ns();
    next_report_delay_us_ = cfg_.stall_threshold_us;
    active_stall_reports_ = 0u;
    last_cause_.store(static_cast<uint8_t>(StallCause::kNone), std::memory_order_relaxed);
    armed_.store(true, std::memory_order_release);
}

void LoopWatch::disarm() noexcept {
    armed_.store(false, std::memory_order_release);
    active_stall_reports_ = 0u;
    next_report_delay_us_ = 0u;
    last_cause_.store(static_cast<uint8_t>(StallCause::kNone), std::memory_order_relaxed);
}

void LoopWatch::beat(uint64_t now_us,
                     uint32_t frame,
                     uint32_t resim_count,
                     const char* phase_literal) noexcept {
    current_frame_.store(frame, std::memory_order_relaxed);
    resim_count_.store(resim_count, std::memory_order_relaxed);
    if (phase_literal != nullptr) {
        phase_.store(phase_literal, std::memory_order_relaxed);
    }
    beat_count_.fetch_add(1ull, std::memory_order_relaxed);
    last_beat_us_.store(now_us, std::memory_order_release);
}

void LoopWatch::set_phase(const char* phase_literal) noexcept {
    if (phase_literal != nullptr) {
        phase_.store(phase_literal, std::memory_order_relaxed);
    }
}

void LoopWatch::record_net_rx(uint64_t now_us) noexcept {
    last_net_rx_us_.store(now_us, std::memory_order_relaxed);
}

bool LoopWatch::poll_watchdog(uint64_t now_us, LoopStallReport* out_report) noexcept {
    if (!armed_.load(std::memory_order_acquire)) {
        return false;
    }

    const uint64_t moved_us = last_beat_us_.load(std::memory_order_acquire);
    if (moved_us != base_beat_us_) {
        const bool was_stalled = (active_stall_reports_ > 0u);
        const uint64_t stalled_us =
            (was_stalled && moved_us >= base_beat_us_) ? (moved_us - base_beat_us_) : 0ull;

        base_beat_us_ = moved_us;
        active_stall_reports_ = 0u;
        next_report_delay_us_ = cfg_.stall_threshold_us;

        if (base_thread_cpu_ns_ < 0 || now_us < base_cpu_at_us_ ||
            (now_us - base_cpu_at_us_) >= cfg_.baseline_sample_us) {
            base_cpu_at_us_ = now_us;
            base_thread_cpu_ns_ = game_thread_cpu_ns();
            base_sys_cpu_ = system_cpu_ns();
        }

        if (was_stalled) {
            last_cause_.store(static_cast<uint8_t>(StallCause::kNone), std::memory_order_relaxed);
            if (out_report != nullptr) {
                LoopStallReport r{};
                r.stall_duration_us = stalled_us;
                r.frame = current_frame_.load(std::memory_order_relaxed);
                r.resim_count = resim_count_.load(std::memory_order_relaxed);
                r.beat_count = beat_count_.load(std::memory_order_relaxed);
                r.phase = phase_.load(std::memory_order_relaxed);
                r.recovered = true;
                r.cause = StallCause::kNone;
                *out_report = r;
            }
            return true;
        }
        return false;
    }

    if (now_us < base_beat_us_) {
        return false;
    }
    const uint64_t elapsed_us = now_us - base_beat_us_;
    if (elapsed_us < next_report_delay_us_) {
        return false;
    }

    const int64_t cur_thread_ns = game_thread_cpu_ns();
    const SystemCpuTimes cur_sys = system_cpu_ns();

    double thread_pct = -1.0;
    if (cur_thread_ns >= 0 && base_thread_cpu_ns_ >= 0 && cur_thread_ns >= base_thread_cpu_ns_ &&
        now_us > base_cpu_at_us_) {
        const double span_ns = static_cast<double>(now_us - base_cpu_at_us_) * 1000.0;
        const double used_ns = static_cast<double>(cur_thread_ns - base_thread_cpu_ns_);
        thread_pct = (used_ns / span_ns) * 100.0;
    }

    double sys_pct = -1.0;
    if (cur_sys.valid() && base_sys_cpu_.valid() && cur_sys.total_ns > base_sys_cpu_.total_ns &&
        cur_sys.busy_ns >= base_sys_cpu_.busy_ns) {
        const double dt_total = static_cast<double>(cur_sys.total_ns - base_sys_cpu_.total_ns);
        const double dt_busy = static_cast<double>(cur_sys.busy_ns - base_sys_cpu_.busy_ns);
        sys_pct = (dt_busy / dt_total) * 100.0;
    }

    const uint64_t net_rx_us = last_net_rx_us_.load(std::memory_order_relaxed);
    const bool net_quiet = (net_rx_us != 0u) && (now_us >= net_rx_us) &&
                           ((now_us - net_rx_us) >= cfg_.net_quiet_threshold_us);

    const StallCause cause = classify_loop_stall(thread_pct, sys_pct, net_quiet);

    // Refresh CPU baseline for the next incremental report window (e.g. 1s -> 2s -> 4s -> 5s).
    base_cpu_at_us_ = now_us;
    if (cur_thread_ns >= 0) base_thread_cpu_ns_ = cur_thread_ns;
    if (cur_sys.valid()) base_sys_cpu_ = cur_sys;

    ++active_stall_reports_;
    total_reports_.fetch_add(1ull, std::memory_order_relaxed);
    last_cause_.store(static_cast<uint8_t>(cause), std::memory_order_relaxed);

    // Exponential report spacing: 1s, 2s, 4s, then every repeat_max_us (5s).
    const uint64_t next_step = (next_report_delay_us_ < cfg_.repeat_max_us)
                                   ? std::min<uint64_t>(next_report_delay_us_ * 2ull, cfg_.repeat_max_us)
                                   : cfg_.repeat_max_us;
    if (active_stall_reports_ <= 3u && next_report_delay_us_ < cfg_.repeat_max_us) {
        next_report_delay_us_ = next_step;
    } else {
        next_report_delay_us_ = elapsed_us + cfg_.repeat_max_us;
    }

    if (out_report != nullptr) {
        LoopStallReport r{};
        r.stall_duration_us = elapsed_us;
        r.frame = current_frame_.load(std::memory_order_relaxed);
        r.resim_count = resim_count_.load(std::memory_order_relaxed);
        r.beat_count = beat_count_.load(std::memory_order_relaxed);
        r.thread_cpu_pct = thread_pct;
        r.system_cpu_pct = sys_pct;
        r.net_quiet = net_quiet;
        r.recovered = false;
        r.phase = phase_.load(std::memory_order_relaxed);
        r.cause = cause;
        *out_report = r;
    }
    return true;
}

size_t LoopWatch::format_report(const LoopStallReport& report, char* buf, size_t buf_size) noexcept {
    if (!buf || buf_size == 0u) return 0u;
    const char* phase_str = (report.phase != nullptr) ? report.phase : "unknown";
    const double sec = static_cast<double>(report.stall_duration_us) / 1e6;
    int n = 0;
    if (report.recovered) {
        n = std::snprintf(buf, buf_size,
                          "[loop_watch] recovered frame=%u phase=%s stalled=%.2fs",
                          report.frame, phase_str, sec);
    } else {
        n = std::snprintf(buf, buf_size,
                          "[loop_watch] stall cause=%s frame=%u dur=%.2fs phase=%s resim=%u "
                          "thread_cpu=%.0f%% sys_cpu=%.0f%% net_quiet=%d",
                          stall_cause_name(report.cause), report.frame, sec, phase_str, report.resim_count,
                          report.thread_cpu_pct, report.system_cpu_pct, report.net_quiet ? 1 : 0);
    }
    if (n <= 0) {
        buf[0] = '\0';
        return 0u;
    }
    const size_t written = static_cast<size_t>(n);
    return (written < buf_size) ? written : (buf_size - 1u);
}

} // namespace wiiunet
