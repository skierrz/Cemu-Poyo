#pragma once

// Fixed-capacity rollback telemetry primitives for libwiiunet (zero Smash/Cafe deps).

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace wiiunet {

// Fixed-capacity O(1) incremental FNV-1a input-hash tracker for long rollback
// matches and soak runs. Replaces unbounded hash maps and eliminates O(N^2)
// cumulative hash scans across 72,000+ frame endurance runs.
class ExecutedInputHashRing {
public:
    static constexpr size_t kRingSize = 4096u;
    static constexpr size_t kRingMask = kRingSize - 1u;
    static constexpr uint64_t kFnvInit = 0x534D3453ull;
    static constexpr uint64_t kFnvPrime = 1099511628211ull;

    void clear() noexcept {
        for (auto& s : ring_) {
            s.frame = -1;
            s.hash = 0ull;
        }
        confirmed_hash_ = kFnvInit;
        confirmed_through_frame_ = -1;
        highest_recorded_frame_ = -1;
        wrap_overflows_ = 0u;
    }

    void record(int32_t frame, uint64_t hash) noexcept {
        if (frame < 0) return;
        auto& slot = ring_[static_cast<size_t>(frame) & kRingMask];
        slot.frame = frame;
        slot.hash = hash;
        if (frame > highest_recorded_frame_) {
            highest_recorded_frame_ = frame;
        }
    }

    uint64_t advance_and_hash(int32_t through_frame, int32_t max_confirmed_frame = 0x7FFFFFFF) noexcept {
        const int32_t target = (through_frame < max_confirmed_frame) ? through_frame : max_confirmed_frame;
        if (target < 0) return confirmed_hash_;
        if (target > confirmed_through_frame_) {
            for (int32_t f = confirmed_through_frame_ + 1; f <= target; ++f) {
                const auto& slot = ring_[static_cast<size_t>(f) & kRingMask];
                const bool wrapped = (highest_recorded_frame_ >= 0) &&
                                     (highest_recorded_frame_ - f >= static_cast<int32_t>(kRingSize));
                if (wrapped || (slot.frame != f && f <= highest_recorded_frame_)) {
                    ++wrap_overflows_;
                }
                const uint64_t val = (slot.frame == f) ? slot.hash : 0ull;
                confirmed_hash_ ^= val;
                confirmed_hash_ *= kFnvPrime;
            }
            confirmed_through_frame_ = target;
        }
        return confirmed_hash_;
    }

    int32_t confirmed_through_frame() const noexcept { return confirmed_through_frame_; }
    int32_t highest_recorded_frame() const noexcept { return highest_recorded_frame_; }
    uint64_t current_confirmed_hash() const noexcept { return confirmed_hash_; }
    uint64_t wrap_overflows() const noexcept { return wrap_overflows_; }
    bool has_ring_wrap_risk() const noexcept {
        return (highest_recorded_frame_ >= 0) &&
               ((highest_recorded_frame_ - confirmed_through_frame_) >= static_cast<int32_t>(kRingSize));
    }

private:
    struct Slot {
        int32_t frame = -1;
        uint64_t hash = 0ull;
    };

    std::array<Slot, kRingSize> ring_{};
    uint64_t confirmed_hash_ = kFnvInit;
    int32_t confirmed_through_frame_ = -1;
    int32_t highest_recorded_frame_ = -1;
    uint64_t wrap_overflows_ = 0u;
};

// Fixed-capacity rolling latency sample buffer bounded to kMaxSamples (32 KiB max).
class BoundedLatencySamples {
public:
    static constexpr size_t kMaxSamples = 4096u;

    void clear() noexcept {
        samples_.clear();
        write_idx_ = 0u;
        total_recorded_ = 0u;
    }

    void reserve_full() {
        if (samples_.capacity() < kMaxSamples) {
            samples_.reserve(kMaxSamples);
        }
    }

    void push(uint64_t ns) {
        if (samples_.size() < kMaxSamples) {
            samples_.push_back(ns);
        } else {
            samples_[write_idx_] = ns;
            write_idx_ = (write_idx_ + 1u) & (kMaxSamples - 1u);
        }
        ++total_recorded_;
    }

    const std::vector<uint64_t>& samples() const noexcept { return samples_; }
    size_t size() const noexcept { return samples_.size(); }
    size_t capacity() const noexcept { return samples_.capacity(); }
    uint64_t total_recorded() const noexcept { return total_recorded_; }

private:
    static_assert((kMaxSamples & (kMaxSamples - 1u)) == 0u, "kMaxSamples must be power of 2");
    std::vector<uint64_t> samples_{};
    size_t write_idx_ = 0u;
    uint64_t total_recorded_ = 0u;
};

} // namespace wiiunet
