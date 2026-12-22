#pragma once

// Zero-allocation OS stall attribution watchdog for libwiiunet rollback netplay.
//
// Mirrors BrawlOnline's Gprb::LoopWatch + WatchLoop design:
// - The game/emulation thread calls beat() once per frame (relaxed atomic stores
//   only: 0 locks, 0 syscalls, 0 heap allocations).
// - A background I/O thread (e.g. RelayClient) calls poll_watchdog() every ~100 ms.
//   While frames advance normally, zero stall reports are emitted and OS CPU
//   counters are sampled only at a low cadence (every 500 ms) to establish a
//   baseline.
// - When the frame has not moved for >= stall_threshold_us (default 1.0 s), the
//   watchdog queries OS thread CPU time and system-wide CPU time to classify the
//   stall cleanly:
//     * kGameThreadSpin  : game thread consumed high CPU (>= 50% of 1 core)
//     * kOsCpuStarvation : game thread got low CPU (< 20%) while system >= 70% busy
//     * kNetworkStall    : game thread idle (< 20%) on non-saturated PC + net quiet
//     * kWaitOrLockStall : game thread idle on non-saturated PC while net active
//
// Suitable for structured log lines and desync/telemetry sidecars.

#include <atomic>
#include <cstdint>

namespace wiiunet {

struct SystemCpuTimes {
    int64_t busy_ns = -1;
    int64_t total_ns = -1;

    bool valid() const noexcept { return busy_ns >= 0 && total_ns > 0; }
};

// Marks the calling thread as the game/simulation thread so its OS CPU time can
// be queried from any watchdog thread. Hot-path cost when already marked is a
// single relaxed thread_local + atomic comparison (0 syscalls, 0 locks).
void mark_game_thread() noexcept;

// Returns total user + kernel CPU time consumed by the marked game thread in
// nanoseconds, or -1 if no thread is marked or the OS query fails.
int64_t game_thread_cpu_ns() noexcept;

// Returns cumulative (busy_ns, total_ns) across all logical CPU cores, or
// {-1, -1} if unavailable on the current platform.
SystemCpuTimes system_cpu_ns() noexcept;

enum class StallCause : uint8_t {
    kNone = 0,
    kGameThreadSpin = 1,
    kOsCpuStarvation = 2,
    kNetworkStall = 3,
    kWaitOrLockStall = 4,
};

const char* stall_cause_name(StallCause cause) noexcept;

// Pure deterministic classifier used by LoopWatch::poll_watchdog() and unit tests.
StallCause classify_loop_stall(double thread_cpu_pct,
                               double system_cpu_pct,
                               bool net_quiet) noexcept;

struct LoopWatchConfig {
    uint64_t stall_threshold_us = 1'000'000ull;   // First report at >= 1.0 s stall
    uint64_t repeat_max_us = 5'000'000ull;        // Backoff cap for ongoing stall reports (1s -> 2s -> 4s -> 5s)
    uint64_t baseline_sample_us = 500'000ull;     // Background CPU baseline refresh cadence while healthy
    uint64_t net_quiet_threshold_us = 900'000ull; // Treat remote net as quiet if silent >= 900 ms
};

struct LoopStallReport {
    uint64_t stall_duration_us = 0;
    uint32_t frame = 0;
    uint32_t resim_count = 0;
    uint64_t beat_count = 0;
    double thread_cpu_pct = -1.0; // % of one logical core during the stall window
    double system_cpu_pct = -1.0; // % of all logical cores during the stall window
    bool net_quiet = false;
    bool recovered = false;       // True when reporting recovery after an active stall
    const char* phase = "unknown";
    StallCause cause = StallCause::kNone;
};

class LoopWatch {
public:
    explicit LoopWatch(const LoopWatchConfig& cfg = {}) noexcept;

    LoopWatch(const LoopWatch&) = delete;
    LoopWatch& operator=(const LoopWatch&) = delete;

    // Arms or disarms stall monitoring. Arming records the initial clock baseline.
    void arm(uint64_t now_us) noexcept;
    void disarm() noexcept;
    bool is_armed() const noexcept { return armed_.load(std::memory_order_acquire); }

    // Hot-path game-thread heartbeat: relaxed atomic stores only (0 allocs, 0 locks).
    // `phase_literal` must point to static-lifetime storage (e.g. string literal).
    void beat(uint64_t now_us,
              uint32_t frame,
              uint32_t resim_count = 0u,
              const char* phase_literal = nullptr) noexcept;

    // Hot-path phase tag update (static-lifetime literal only; 0 allocs).
    void set_phase(const char* phase_literal) noexcept;

    // Lock-free remote network RX timestamp (called from I/O thread on valid peer data).
    void record_net_rx(uint64_t now_us) noexcept;

    // Polls stall state from a watchdog / I/O thread.
    // Returns true and fills `out_report` whenever a new stall report fires
    // (1s, 2s, 4s, then every 5s) OR when a previously stalled loop recovers.
    bool poll_watchdog(uint64_t now_us, LoopStallReport* out_report = nullptr) noexcept;

    // Formats a single-line human/log diagnostic string into a caller buffer
    // (0 heap allocations). Returns number of bytes written (excluding NUL).
    static size_t format_report(const LoopStallReport& report, char* buf, size_t buf_size) noexcept;

    uint64_t stall_report_count() const noexcept { return total_reports_.load(std::memory_order_relaxed); }
    StallCause last_cause() const noexcept {
        return static_cast<StallCause>(last_cause_.load(std::memory_order_relaxed));
    }

private:
    LoopWatchConfig cfg_{};

    // Game-thread / I/O-thread lock-free hot-path atomics.
    std::atomic<bool> armed_{false};
    std::atomic<uint64_t> last_beat_us_{0};
    std::atomic<uint64_t> beat_count_{0};
    std::atomic<uint32_t> current_frame_{0};
    std::atomic<uint32_t> resim_count_{0};
    std::atomic<const char*> phase_{"init"};
    std::atomic<uint64_t> last_net_rx_us_{0};

    // Diagnostic telemetry readable from any thread.
    std::atomic<uint64_t> total_reports_{0};
    std::atomic<uint8_t> last_cause_{static_cast<uint8_t>(StallCause::kNone)};

    // Watchdog-thread-owned baseline state (only mutated inside poll_watchdog()).
    uint64_t base_beat_us_ = 0;
    uint64_t base_cpu_at_us_ = 0;
    int64_t base_thread_cpu_ns_ = -1;
    SystemCpuTimes base_sys_cpu_{};
    uint64_t next_report_delay_us_ = 0;
    uint32_t active_stall_reports_ = 0;
};

} // namespace wiiunet
