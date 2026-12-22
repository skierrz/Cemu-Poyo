#pragma once

// Layer 1 generic subframe early-input & InputSuggest v2 core for libwiiunet:
// - Strictly 0 heap allocations, 0 OS headers, 0 Smash 4 / Cafe OS dependencies
// - Parameterized input payload size (1..32 bytes) via InputClassifierVTable
// - 2 ms FollowUpThrottle
// - Parameterized big-endian wire codec (8 + input_size bytes; exact 16B for input_size == 8)
// - 16-entry PredictionBuffer matching rollback ring depth
// - 24-sample >50% PeerTrustGate
// - WorseCostJudge (receiver-side leaky bucket) + EarlySendDamper (sender-side auto-pause/resume)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wiiunet {

inline constexpr size_t kMaxInputBytes = 32u;
inline constexpr uint8_t kDefaultInputBytes = 8u; // 8B pad + 1B flags = 9B canonical Smash 4 S4NT stride

inline constexpr size_t kEarlyHeaderPrefixBytes = 6u; // frame(4) + port(1) + flags(1)
inline constexpr size_t kEarlyTrailerSeqBytes = 2u;   // seq(2)
inline constexpr size_t kLegacyEarlyPacketBytes = 16u; // 6 + 8 + 2 for 8-byte pad
inline constexpr size_t kMaxEarlyEntries = 16u;
inline constexpr int64_t kFollowUpThrottleNs = 2000000LL; // 2 ms

inline constexpr uint8_t kEarlyFlagFollowUp = 0x01u;
inline constexpr uint8_t kEarlyFlagTestLie = 0x02u;
inline constexpr uint8_t kEarlyFlagHasPiggyback = 0x04u;

// InputSuggest v2 piggyback trailer header (appended after early body when kEarlyFlagHasPiggyback is set):
//   [0..3]  piggy_latest_frame (int32_t, big-endian)
//   [4..7]  piggy_ack_frame    (int32_t, big-endian)
//   [8]     piggy_count        (uint8_t)
//   [9]     piggy_flags        (uint8_t: bit 0 = XOR-delta+RLE compressed with stride input_size+1)
inline constexpr size_t kPiggybackHeaderBytes = 10u;
inline constexpr uint8_t kPiggyFlagCompressed = 0x01u;

inline constexpr size_t early_packet_wire_bytes(uint8_t input_size) noexcept {
    const uint8_t clamped = (input_size == 0u) ? 1u : (input_size > kMaxInputBytes ? static_cast<uint8_t>(kMaxInputBytes) : input_size);
    return kEarlyHeaderPrefixBytes + static_cast<size_t>(clamped) + kEarlyTrailerSeqBytes;
}

enum class EarlyRules : uint8_t {
    kAllEdges = 0, // Crossing any action boundary in either direction or any action button edge
    kPresses = 1,  // Outward line crossings, press buttons on press, held buttons both ways
};

// Pluggable game/controller policy vtable separating Layer 1 rollback/prediction
// plumbing from game-specific analog thresholds (e.g. Smash 4 nn_hpad vs VPAD).
struct InputClassifierVTable {
    uint8_t input_size = kDefaultInputBytes;
    bool (*meaningful_change)(const uint8_t* now, const uint8_t* before, uint8_t rules) noexcept = nullptr;
    uint32_t (*worse_cost)(const uint8_t* previous, const uint8_t* suggested, const uint8_t* real) noexcept = nullptr;
    bool (*same_action_zone)(const uint8_t* a, const uint8_t* b) noexcept = nullptr;
    void (*sanitize)(uint8_t* data) noexcept = nullptr;
    // Optional game-specific spring-return / pulse-clear prediction refinement:
    // `io_predicted` is initialized to `prev1`; `prev2` may be nullptr on frame 0.
    void (*predict_next)(const uint8_t* prev2, const uint8_t* prev1, uint8_t* io_predicted) noexcept = nullptr;
};

// Default byte-exact classifier for arbitrary input_size when no game-specific policy is bound.
inline bool byte_exact_meaningful_change(const uint8_t* now, const uint8_t* before, uint8_t input_size) noexcept {
    if (!now || !before) return false;
    const size_t n = std::min<size_t>(input_size, kMaxInputBytes);
    return std::memcmp(now, before, n) != 0;
}

inline uint32_t byte_exact_worse_cost(const uint8_t* previous,
                                      const uint8_t* suggested,
                                      const uint8_t* real,
                                      uint8_t input_size) noexcept {
    if (!previous || !suggested || !real) return 0u;
    const size_t n = std::min<size_t>(input_size, kMaxInputBytes);
    if (std::memcmp(suggested, real, n) == 0) return 0u;
    if (std::memcmp(previous, real, n) == 0) return 3u;
    return 1u;
}

inline bool byte_exact_same_zone(const uint8_t* a, const uint8_t* b, uint8_t input_size) noexcept {
    if (!a || !b) return false;
    const size_t n = std::min<size_t>(input_size, kMaxInputBytes);
    return std::memcmp(a, b, n) == 0;
}

inline bool eval_meaningful_change(const InputClassifierVTable* vt,
                                   uint8_t input_size,
                                   const uint8_t* now,
                                   const uint8_t* before,
                                   EarlyRules rules) noexcept {
    if (vt && vt->meaningful_change) {
        return vt->meaningful_change(now, before, static_cast<uint8_t>(rules));
    }
    return byte_exact_meaningful_change(now, before, input_size);
}

inline uint32_t eval_worse_cost(const InputClassifierVTable* vt,
                                uint8_t input_size,
                                const uint8_t* previous,
                                const uint8_t* suggested,
                                const uint8_t* real) noexcept {
    if (vt && vt->worse_cost) {
        return vt->worse_cost(previous, suggested, real);
    }
    return byte_exact_worse_cost(previous, suggested, real, input_size);
}

inline bool eval_same_action_zone(const InputClassifierVTable* vt,
                                  uint8_t input_size,
                                  const uint8_t* a,
                                  const uint8_t* b) noexcept {
    if (vt && vt->same_action_zone) {
        return vt->same_action_zone(a, b);
    }
    return byte_exact_same_zone(a, b, input_size);
}

inline void eval_sanitize(const InputClassifierVTable* vt, uint8_t* data) noexcept {
    if (vt && vt->sanitize && data) {
        vt->sanitize(data);
    }
}

// ----------------------------------------------------- Parameterized wire codec
// Layout (8 + input_size bytes; exact 16 bytes for input_size == 8):
//   [0..3]                 frame  (int32_t, big-endian)
//   [4]                    port   (uint8_t)
//   [5]                    flags  (uint8_t)
//   [6 .. 6+input_size-1]  data   (opaque payload bytes)
//   [6+input_size .. +1]   seq    (uint16_t, big-endian)

struct EarlyInputPacket {
    int32_t frame = 0;
    uint8_t port = 0;
    uint8_t flags = 0;
    alignas(4) std::array<uint8_t, kMaxInputBytes> data{};
    uint16_t seq = 0;
};

inline bool encode_early_packet(const EarlyInputPacket& pkt,
                                uint8_t input_size,
                                uint8_t* out,
                                size_t cap,
                                size_t& out_len) noexcept {
    out_len = 0u;
    if (!out || input_size == 0u || input_size > kMaxInputBytes) return false;
    const size_t need = early_packet_wire_bytes(input_size);
    if (cap < need) return false;
    const uint32_t f = static_cast<uint32_t>(pkt.frame);
    out[0] = static_cast<uint8_t>(f >> 24);
    out[1] = static_cast<uint8_t>(f >> 16);
    out[2] = static_cast<uint8_t>(f >> 8);
    out[3] = static_cast<uint8_t>(f);
    out[4] = pkt.port;
    out[5] = pkt.flags;
    std::memcpy(out + 6u, pkt.data.data(), input_size);
    const size_t seq_off = 6u + static_cast<size_t>(input_size);
    out[seq_off] = static_cast<uint8_t>(pkt.seq >> 8);
    out[seq_off + 1u] = static_cast<uint8_t>(pkt.seq);
    out_len = need;
    return true;
}

inline bool decode_early_packet(const uint8_t* in,
                                size_t len,
                                uint8_t input_size,
                                EarlyInputPacket& out,
                                const InputClassifierVTable* vtable = nullptr) noexcept {
    if (!in || input_size == 0u || input_size > kMaxInputBytes) return false;
    const size_t need = early_packet_wire_bytes(input_size);
    if (len < need) return false;
    const uint32_t f = (static_cast<uint32_t>(in[0]) << 24) | (static_cast<uint32_t>(in[1]) << 16) |
                       (static_cast<uint32_t>(in[2]) << 8) | static_cast<uint32_t>(in[3]);
    out.frame = static_cast<int32_t>(f);
    out.port = in[4];
    out.flags = in[5];
    out.data.fill(0u);
    std::memcpy(out.data.data(), in + 6u, input_size);
    eval_sanitize(vtable, out.data.data());
    const size_t seq_off = 6u + static_cast<size_t>(input_size);
    out.seq = static_cast<uint16_t>((static_cast<uint16_t>(in[seq_off]) << 8) | in[seq_off + 1u]);
    return true;
}

// ----------------------------------------------------- 2 ms follow-up throttle

class GenericFollowUpThrottle {
public:
    void configure(uint8_t input_size, const InputClassifierVTable* vtable = nullptr) noexcept {
        input_size_ = (input_size == 0u || input_size > kMaxInputBytes) ? kDefaultInputBytes : input_size;
        vtable_ = vtable;
    }

    void reset_frame(int32_t target_frame, const uint8_t* baseline) noexcept {
        target_frame_ = target_frame;
        baseline_.fill(0u);
        if (baseline) std::memcpy(baseline_.data(), baseline, input_size_);
        last_sent_ = baseline_;
        has_sent_ = false;
        last_send_ns_ = 0;
    }

    bool should_send(int64_t now_ns, const uint8_t* now, EarlyRules rules, bool& out_is_follow_up) noexcept {
        out_is_follow_up = false;
        if (!now) return false;
        if (!has_sent_) {
            if (!eval_meaningful_change(vtable_, input_size_, now, baseline_.data(), rules)) return false;
            has_sent_ = true;
            std::memcpy(last_sent_.data(), now, input_size_);
            last_send_ns_ = now_ns;
            return true;
        }
        if (std::memcmp(now, last_sent_.data(), input_size_) == 0) return false;
        if (eval_meaningful_change(vtable_, input_size_, now, last_sent_.data(), rules)) {
            std::memcpy(last_sent_.data(), now, input_size_);
            last_send_ns_ = now_ns;
            out_is_follow_up = true;
            return true;
        }
        if (now_ns - last_send_ns_ < kFollowUpThrottleNs) return false;
        std::memcpy(last_sent_.data(), now, input_size_);
        last_send_ns_ = now_ns;
        out_is_follow_up = true;
        return true;
    }

    int32_t target_frame() const noexcept { return target_frame_; }
    bool has_sent() const noexcept { return has_sent_; }

private:
    uint8_t input_size_ = kDefaultInputBytes;
    const InputClassifierVTable* vtable_ = nullptr;
    int32_t target_frame_ = 0;
    std::array<uint8_t, kMaxInputBytes> baseline_{};
    std::array<uint8_t, kMaxInputBytes> last_sent_{};
    bool has_sent_ = false;
    int64_t last_send_ns_ = 0;
};

// ------------------------------------------------- 16-entry PredictionBuffer

struct GenericPredictionEntry {
    int32_t target_frame = 0;
    uint16_t seq = 0;
    alignas(4) std::array<uint8_t, kMaxInputBytes> data{};
};

class GenericPredictionBuffer {
public:
    void clear() noexcept { count_ = 0; }
    size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    const GenericPredictionEntry& at(size_t i) const noexcept { return entries_[i]; }

    void add(int32_t target_frame, uint16_t seq, const uint8_t* payload, uint8_t input_size) noexcept {
        if (!payload || input_size == 0u || input_size > kMaxInputBytes) return;
        for (size_t i = 0; i < count_; ++i) {
            if (entries_[i].target_frame == target_frame) {
                const uint16_t diff = static_cast<uint16_t>(seq - entries_[i].seq);
                if (static_cast<int16_t>(diff) >= 0) {
                    entries_[i].seq = seq;
                    entries_[i].data.fill(0u);
                    std::memcpy(entries_[i].data.data(), payload, input_size);
                }
                return;
            }
        }
        if (count_ >= kMaxEarlyEntries) {
            if (target_frame < entries_[0].target_frame) return;
            for (size_t i = 1; i < count_; ++i) entries_[i - 1] = entries_[i];
            --count_;
        }
        size_t pos = count_;
        while (pos > 0 && entries_[pos - 1].target_frame > target_frame) {
            entries_[pos] = entries_[pos - 1];
            --pos;
        }
        entries_[pos].target_frame = target_frame;
        entries_[pos].seq = seq;
        entries_[pos].data.fill(0u);
        std::memcpy(entries_[pos].data.data(), payload, input_size);
        ++count_;
    }

    void drop_through(int32_t latest_confirmed) noexcept {
        size_t drop = 0;
        while (drop < count_ && entries_[drop].target_frame <= latest_confirmed) ++drop;
        if (drop == 0) return;
        for (size_t i = drop; i < count_; ++i) entries_[i - drop] = entries_[i];
        count_ -= drop;
    }

    const GenericPredictionEntry* best(int32_t frame, int32_t latest_confirmed) const noexcept {
        const GenericPredictionEntry* found = nullptr;
        for (size_t i = 0; i < count_; ++i) {
            if (entries_[i].target_frame > latest_confirmed && entries_[i].target_frame <= frame) {
                found = &entries_[i];
            }
            if (entries_[i].target_frame > frame) break;
        }
        return found;
    }

    const GenericPredictionEntry* exact(int32_t frame) const noexcept {
        for (size_t i = 0; i < count_; ++i) {
            if (entries_[i].target_frame == frame) return &entries_[i];
            if (entries_[i].target_frame > frame) break;
        }
        return nullptr;
    }

private:
    std::array<GenericPredictionEntry, kMaxEarlyEntries> entries_{};
    size_t count_ = 0;
};

// ----------------------------------------- 24-sample >50% PeerTrustGate

class GenericPeerTrustGate {
public:
    static constexpr size_t kMinSamples = 24;
    static constexpr size_t kWindowSize = 24;

    void configure(uint8_t input_size, const InputClassifierVTable* vtable = nullptr) noexcept {
        input_size_ = (input_size == 0u || input_size > kMaxInputBytes) ? kDefaultInputBytes : input_size;
        vtable_ = vtable;
    }

    void reset() noexcept {
        hits_.fill(0);
        count_ = 0;
        cursor_ = 0;
        total_samples_ = 0;
        muted_ = false;
    }

    bool record_outcome(const uint8_t* predicted, const uint8_t* confirmed) noexcept {
        const uint8_t match = eval_same_action_zone(vtable_, input_size_, predicted, confirmed) ? 1u : 0u;
        hits_[cursor_ % kWindowSize] = match;
        ++cursor_;
        if (count_ < kWindowSize) ++count_;
        ++total_samples_;

        if (!muted_ && count_ >= kMinSamples) {
            const size_t hit_count = window_hits();
            if (hit_count * 2 <= count_) {
                muted_ = true;
            }
        }
        return !muted_;
    }

    bool trusted() const noexcept { return !muted_; }
    size_t sample_count() const noexcept { return count_; }
    uint64_t total_samples() const noexcept { return total_samples_; }

    size_t window_hits() const noexcept {
        size_t sum = 0;
        for (size_t i = 0; i < count_; ++i) sum += hits_[i];
        return sum;
    }

    double accuracy() const noexcept {
        if (count_ == 0) return 1.0;
        return static_cast<double>(window_hits()) / static_cast<double>(count_);
    }

private:
    uint8_t input_size_ = kDefaultInputBytes;
    const InputClassifierVTable* vtable_ = nullptr;
    std::array<uint8_t, kWindowSize> hits_{};
    size_t count_ = 0;
    size_t cursor_ = 0;
    uint64_t total_samples_ = 0;
    bool muted_ = false;
};

// ----------------------------------------- WorseCost leaky-bucket judges

class GenericWorseCostJudge {
public:
    static constexpr uint32_t kDrainScale = 200u;
    static constexpr uint32_t kIgnoreAfter = 15u;
    static constexpr uint32_t kIgnoreThreshold = kIgnoreAfter * kDrainScale; // 3000

    void configure(uint8_t input_size, const InputClassifierVTable* vtable = nullptr) noexcept {
        input_size_ = (input_size == 0u || input_size > kMaxInputBytes) ? kDefaultInputBytes : input_size;
        vtable_ = vtable;
    }

    void reset() noexcept {
        bucket_ = 0u;
        muted_ = false;
        total_checked_ = 0u;
        worse_count_ = 0u;
        clean_count_ = 0u;
    }

    bool on_confirmed_frame(const uint8_t* previous, const uint8_t* suggested, const uint8_t* real) noexcept {
        if (muted_) return false;
        if (bucket_ > 0u) --bucket_;
        if (suggested != nullptr) {
            const uint32_t cost = eval_worse_cost(vtable_, input_size_, previous, suggested, real);
            ++total_checked_;
            if (cost > 0u) {
                bucket_ += cost * kDrainScale;
                ++worse_count_;
                if (bucket_ > kIgnoreThreshold) {
                    muted_ = true;
                }
            } else {
                ++clean_count_;
            }
        }
        return !muted_;
    }

    bool trusted() const noexcept { return !muted_; }
    uint32_t bucket() const noexcept { return bucket_; }
    uint64_t total_checked() const noexcept { return total_checked_; }
    uint64_t worse_count() const noexcept { return worse_count_; }
    uint64_t clean_count() const noexcept { return clean_count_; }

private:
    uint8_t input_size_ = kDefaultInputBytes;
    const InputClassifierVTable* vtable_ = nullptr;
    uint32_t bucket_ = 0u;
    bool muted_ = false;
    uint64_t total_checked_ = 0u;
    uint64_t worse_count_ = 0u;
    uint64_t clean_count_ = 0u;
};

class GenericEarlySendDamper {
public:
    static constexpr uint32_t kDrainScale = 200u;
    static constexpr uint32_t kBaseDrainPerFrame = 4u;
    static constexpr uint32_t kCleanRewardDrain = 40u;
    static constexpr uint32_t kRollbackExtraPenalty = 200u;
    static constexpr uint32_t kPauseThreshold = 6u * kDrainScale;  // 1200
    static constexpr uint32_t kResumeThreshold = 2u * kDrainScale; // 400
    static constexpr uint32_t kMaxBucket = 12u * kDrainScale;      // 2400

    void configure(uint8_t input_size, const InputClassifierVTable* vtable = nullptr) noexcept {
        input_size_ = (input_size == 0u || input_size > kMaxInputBytes) ? kDefaultInputBytes : input_size;
        vtable_ = vtable;
    }

    void reset() noexcept {
        bucket_ = 0u;
        paused_ = false;
        clean_predictions_ = 0u;
        penalized_predictions_ = 0u;
        sends_suppressed_ = 0u;
        auto_pauses_ = 0u;
        auto_resumes_ = 0u;
    }

    bool allow_send() const noexcept { return !paused_; }
    bool paused() const noexcept { return paused_; }
    void note_suppressed() noexcept { ++sends_suppressed_; }

    void on_frame_confirmed(const uint8_t* previous,
                            const uint8_t* sent_early,
                            const uint8_t* actual,
                            bool caused_rollback) noexcept {
        bucket_ = (bucket_ > kBaseDrainPerFrame) ? (bucket_ - kBaseDrainPerFrame) : 0u;
        if (sent_early != nullptr) {
            uint32_t cost = eval_worse_cost(vtable_, input_size_, previous, sent_early, actual);
            if (cost == 0u && caused_rollback &&
                !eval_same_action_zone(vtable_, input_size_, sent_early, actual)) {
                cost = 1u;
            }
            if (cost > 0u) {
                const uint32_t add = cost * kDrainScale + (caused_rollback ? kRollbackExtraPenalty : 0u);
                bucket_ = std::min<uint32_t>(kMaxBucket, bucket_ + add);
                ++penalized_predictions_;
            } else {
                bucket_ = (bucket_ > kCleanRewardDrain) ? (bucket_ - kCleanRewardDrain) : 0u;
                ++clean_predictions_;
            }
        }
        update_state();
    }

    void add_penalty(uint32_t tokens) noexcept {
        bucket_ = std::min<uint32_t>(kMaxBucket, bucket_ + tokens);
        update_state();
    }

    uint32_t bucket() const noexcept { return bucket_; }
    uint64_t clean_predictions() const noexcept { return clean_predictions_; }
    uint64_t penalized_predictions() const noexcept { return penalized_predictions_; }
    uint64_t sends_suppressed() const noexcept { return sends_suppressed_; }
    uint64_t auto_pauses() const noexcept { return auto_pauses_; }
    uint64_t auto_resumes() const noexcept { return auto_resumes_; }

private:
    void update_state() noexcept {
        if (!paused_ && bucket_ >= kPauseThreshold) {
            paused_ = true;
            ++auto_pauses_;
        } else if (paused_ && bucket_ <= kResumeThreshold) {
            paused_ = false;
            ++auto_resumes_;
        }
    }

    uint8_t input_size_ = kDefaultInputBytes;
    const InputClassifierVTable* vtable_ = nullptr;
    uint32_t bucket_ = 0u;
    bool paused_ = false;
    uint64_t clean_predictions_ = 0u;
    uint64_t penalized_predictions_ = 0u;
    uint64_t sends_suppressed_ = 0u;
    uint64_t auto_pauses_ = 0u;
    uint64_t auto_resumes_ = 0u;
};

} // namespace wiiunet
