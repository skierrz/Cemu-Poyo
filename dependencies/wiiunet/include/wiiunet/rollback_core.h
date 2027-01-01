#pragma once

// Layer 1 standalone C++20 rollback netcode core for libwiiunet:
// - Strictly C++20 STL headers only: ZERO OS headers, ZERO Smash 4 / Cafe OS symbols,
//   ZERO std::vector / std::string / heap allocations on the hot path
// - Supports 2 to 8 players with configurable 1..12 frame rollback windows
// - Input-size parameterized: SessionConfig::input_size in [1..32] bytes
//   (8B pad + 1B flags = 9B canonical S4NT Smash 4 stride; 14B Cemu-Poyo WireInput = 15B stride)
// - Redundant UDP S4NT v1 wire codec with IEEE CRC-32, stride-(input_size+1) XOR-delta + RLE,
//   kBundle multi-message coalescing, and InputSuggest v2 piggybacking
// - Per-peer frame-advantage EMA + BrawlOnline-style multi-peer drift pacing + UpdatePeerFollow
// - Confirmed-frame determinism checksum exchange (FullRam / GameplayOnly / CrossplayV2)

#include "wiiunet/crc32.h"
#include "wiiunet/early_input_core.h"
#include "wiiunet/wire_io.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>

namespace wiiunet {

inline constexpr uint32_t kPacketMagic = 0x53344E54u; // "S4NT"
inline constexpr uint8_t kProtocolVersion = 1u;

inline constexpr int kMaxPlayers = 8;
inline constexpr int kMaxRollbackFrames = 12;
inline constexpr int kMaxLocalDelay = 8;
inline constexpr size_t kInputHistoryCapacity = 128; // power of two
inline constexpr size_t kInputHistoryMask = kInputHistoryCapacity - 1;
inline constexpr int kRedundantInputCount = 24;
inline constexpr int kMaxCompressedInputCount = 64;
inline constexpr int kMaxEarlyPiggybackRawCount = 8;
inline constexpr int kMaxEarlyPiggybackCompressedCount = 16;
inline constexpr size_t kMaxEarlyPiggybackDatagramBytes = 256u;
inline constexpr size_t kMaxBundledMessages = 8;
inline constexpr size_t kMaxDatagramBytes = 512;
static_assert(kMaxEarlyPiggybackDatagramBytes <= kMaxDatagramBytes,
              "Piggybacked kEarlyInput datagrams must stay well under kMaxDatagramBytes");
static_assert(kMaxDatagramBytes + 28u <= 548u,
              "SM4R-wrapped S4NT datagrams must stay within 548B IPv4 minimum path MTU");
inline constexpr size_t kChecksumHistorySize = 256;

// Backward-compatible flags carried in S4NT header byte [7] (legacy peers send 0):
//   bit 0: sender reports local behind/schedule status
//   bit 1: sender is currently falling behind real time (sustained own_late + sub-nominal FPS)
//   bit 2: kInput payload is XOR-delta (stride input_size+1) + bounded RLE compressed
//   bit 3: handshake capability - peer supports XOR-delta + RLE compressed kInput
//   bit 4: handshake capability - peer supports kBundle multi-message datagrams
//   bit 5: handshake capability - peer supports InputSuggest v2 piggybacking on kEarlyInput
//          (on non-handshake packets, bits 5..7 carry the 3-bit quantized frame-rate hint)
//   bits 5..7: 3-bit quantized frame-rate hint (0 = >=58 FPS / unspecified, 1..7 = slow tiers)
inline constexpr uint8_t kWireFlagPeerBehindKnown   = 0x01u;
inline constexpr uint8_t kWireFlagPeerBehind        = 0x02u;
inline constexpr uint8_t kWireFlagCompressed        = 0x04u;
inline constexpr uint8_t kWireFlagCapXorRle         = 0x08u;
inline constexpr uint8_t kWireFlagCapBundle         = 0x10u;
inline constexpr uint8_t kWireFlagCapEarlyPiggyback = 0x20u;
inline constexpr uint8_t kWireCapAll                = static_cast<uint8_t>(
    kWireFlagCapXorRle | kWireFlagCapBundle | kWireFlagCapEarlyPiggyback);
inline constexpr uint8_t kWireFpsHintShift          = 5u;
inline constexpr uint8_t kWireFpsHintMask           = 0xE0u;

enum class PacketType : uint8_t {
    kInput = 1,
    kInputAck = 2,
    kEarlyInput = 3,
    kChecksum = 4,
    kPing = 5,
    kPong = 6,
    kDisconnect = 7,
    kHandshake = 8,
    kHandshakeAck = 9,
    kDisconnectClaim = 10,
    kBundle = 11,
    kGameSetupAction = 12,
    kMatchSetupChunk = 13,
    kSetupBarrier = 14,
    kSetupBarrierAck = 15,
    kRecoveryDigest = 16,
    kSetupHeartbeat = 17,
};

inline constexpr size_t kMaxGameSetupActionPayloadBytes = 256u;
inline constexpr size_t kMaxMatchSetupChunkPayloadBytes = 384u;
inline constexpr size_t kMaxRecoveryDigestChunkEntries = 80u;
inline constexpr uint16_t kMaxRecoveryDigestTotalEntries = 2048u;
inline constexpr size_t kMaxHandshakeAppBlobBytes = 256u;

inline constexpr uint8_t kChecksumModeFullRam = 0u;
inline constexpr uint8_t kChecksumModeGameplayOnly = 1u;
inline constexpr uint8_t kChecksumModeCrossplayV2 = 2u;

inline constexpr uint8_t kHandshakeStatusOk = 0u;
inline constexpr uint8_t kHandshakeStatusManifestMismatch = 1u;
inline constexpr uint8_t kHandshakeStatusConfigMismatch = 2u;

inline constexpr uint8_t kInputFlagConnected = 0x01u;
inline constexpr uint8_t kInputFlagDisconnected = 0x02u;

enum class QualityCause : uint8_t {
    kLink = 0,
    kOwnPc = 1,
    kPeerPc = 2,
};

enum class DelayProfile : uint8_t {
    kFixed = 0,
    kAggressive = 1,
    kNormal = 2,
    kSmooth = 3,
};

int compute_delay_for_profile(DelayProfile profile,
                              float rtt_ms,
                              float jitter_ms = 0.0f,
                              int fixed_delay = 1) noexcept;
bool parse_delay_profile(std::string_view raw, DelayProfile& out) noexcept;
const char* delay_profile_name(DelayProfile profile) noexcept;

uint8_t encode_fps_hint(double fps) noexcept;
double decode_fps_hint(uint8_t hint) noexcept;

int compute_quality_debt(double speed_ratio, double avg_ping_ms, bool lenient = false) noexcept;
QualityCause classify_interval_cause(double speed_ratio, double avg_ping_ms, bool lenient,
                                     bool own_behind, bool peer_behind) noexcept;
QualityCause dominant_quality_cause(const std::array<int, 3>& cause_debt) noexcept;

uint32_t compute_crc32(const uint8_t* data, size_t len) noexcept;

inline constexpr size_t kWireHeaderBytes = 16u;
inline constexpr size_t kWireCrcBytes = 4u;

inline constexpr uint8_t sanitize_input_size(uint8_t sz) noexcept {
    if (sz == 0u) return 1u;
    if (sz > kMaxInputBytes) return static_cast<uint8_t>(kMaxInputBytes);
    return sz;
}

inline constexpr size_t input_wire_stride(uint8_t input_size) noexcept {
    return static_cast<size_t>(sanitize_input_size(input_size)) + 1u;
}

inline constexpr int32_t max_raw_inputs_for_mtu(uint8_t input_size) noexcept {
    const size_t stride = input_wire_stride(input_size);
    const size_t max_fit = (kMaxDatagramBytes - kWireHeaderBytes - 11u - kWireCrcBytes) / stride;
    return (static_cast<int32_t>(max_fit) < kRedundantInputCount)
               ? static_cast<int32_t>(max_fit)
               : kRedundantInputCount;
}

inline constexpr int32_t max_raw_piggy_for_mtu(uint8_t input_size) noexcept {
    const size_t early_b = early_packet_wire_bytes(input_size);
    const size_t fixed = kWireHeaderBytes + early_b + kPiggybackHeaderBytes + kWireCrcBytes;
    if (fixed >= kMaxEarlyPiggybackDatagramBytes) return 0;
    const size_t max_fit = (kMaxEarlyPiggybackDatagramBytes - fixed) / input_wire_stride(input_size);
    return (static_cast<int32_t>(max_fit) < kMaxEarlyPiggybackRawCount)
               ? static_cast<int32_t>(max_fit)
               : kMaxEarlyPiggybackRawCount;
}

// Fixed-cap opaque per-player input frame (zero Smash/Cafe coupling).
struct InputBlob {
    alignas(4) std::array<uint8_t, kMaxInputBytes> data{};
    uint8_t flags = kInputFlagConnected;

    bool equals(const InputBlob& other, uint8_t input_size) const noexcept {
        if (flags != other.flags) return false;
        const size_t n = (input_size <= kMaxInputBytes) ? static_cast<size_t>(input_size) : kMaxInputBytes;
        return std::memcmp(data.data(), other.data.data(), n) == 0;
    }

    bool operator==(const InputBlob&) const = default;
};

struct FrameInputBlobs {
    int32_t frame = -1;
    bool is_resim = false;
    bool is_confirmed = false;
    bool render_skip = false;
    bool render_no_present = false;
    std::array<InputBlob, kMaxPlayers> slots{};
};

// Fixed-capacity inline UDP datagram (0 heap allocations).
struct FixedDatagram {
    int target_slot = -1;
    uint16_t len = 0;
    std::array<uint8_t, kMaxDatagramBytes> bytes{};

    std::span<const uint8_t> span() const noexcept { return {bytes.data(), len}; }
};

// Fixed-capacity inline circular ring buffer (0 heap allocations).
template <typename T, size_t Capacity>
class FixedRing {
public:
    static_assert(Capacity > 0u && (Capacity & (Capacity - 1u)) == 0u,
                  "FixedRing Capacity must be a non-zero power of two");
    static constexpr size_t kMask = Capacity - 1u;

    void clear() noexcept {
        head_ = 0u;
        count_ = 0u;
    }

    size_t size() const noexcept { return count_; }
    static constexpr size_t capacity() noexcept { return Capacity; }
    bool empty() const noexcept { return count_ == 0u; }
    bool full() const noexcept { return count_ == Capacity; }

    T& push_overwrite() noexcept {
        if (count_ == Capacity) {
            head_ = (head_ + 1u) & kMask;
            --count_;
        }
        const size_t pos = (head_ + count_) & kMask;
        ++count_;
        return buf_[pos];
    }

    const T& at_logical(size_t i) const noexcept { return buf_[(head_ + i) & kMask]; }
    T& at_logical(size_t i) noexcept { return buf_[(head_ + i) & kMask]; }

    const T& at_raw(size_t raw_idx) const noexcept { return buf_[raw_idx & kMask]; }
    size_t head_raw() const noexcept { return head_; }

    void consume(size_t n) noexcept {
        if (n >= count_) {
            clear();
        } else {
            head_ = (head_ + n) & kMask;
            count_ -= n;
        }
    }

private:
    std::array<T, Capacity> buf_{};
    size_t head_ = 0u;
    size_t count_ = 0u;
};

struct SessionConfig {
    uint32_t session_id = 1u;
    int num_players = 2;
    int local_slot = 0;
    int local_delay = 1;
    DelayProfile delay_profile = DelayProfile::kNormal;
    int max_rollback = 8;
    int desync_check_interval = 30;
    uint8_t input_size = kDefaultInputBytes; // Payload bytes per input in [1..32]; wire stride = input_size + 1
    const InputClassifierVTable* classifier = nullptr; // Optional game-specific early/sanitize/predict policy
    bool enable_early_inputs = true;
    uint32_t nominal_frame_period_us = 16683u;
    bool enable_time_sync = true;
    bool enable_peer_follow = true;
    bool enable_input_compression = false;
    bool enable_packet_bundling = false;
    bool enable_early_piggyback = false;
    bool skip_final_resim_draw = true;
    uint64_t disconnect_timeout_us = 5'000'000ull;
};

struct DesyncInfo {
    bool detected = false;
    int32_t frame = -1;
    int peer_slot = -1;
    uint64_t local_hash = 0;
    uint64_t remote_hash = 0;
    uint32_t local_gameplay_crc = 0;
    uint32_t remote_gameplay_crc = 0;
};

struct StepPlan {
    bool need_rollback = false;
    int32_t rollback_target_frame = -1;
    int32_t resim_count = 0;
    bool advance_new_frame = false;
    int32_t new_frame = -1;
    bool stalled = false;
    int32_t step_count = 0;
    std::array<FrameInputBlobs, kMaxRollbackFrames + 2> steps{};
    DesyncInfo desync{};
};

struct PeerStats {
    bool connected = false;
    bool disconnected = false;
    int32_t last_confirmed_frame = -1;
    int32_t last_acked_by_peer = -1;
    float advantage_frames = 0.0f;
    float rtt_ms = 0.0f;
    float jitter_ms = 0.0f;
    uint64_t packets_rx = 0;
    uint64_t packets_tx = 0;
    uint64_t rollbacks_caused = 0;
    uint64_t early_predictions_used = 0;
    bool early_trusted = true;
    uint32_t early_judge_bucket = 0;
    uint64_t early_worse_count = 0;
    bool behind_known = false;
    bool behind = false;
    bool inferred_behind = false;
    uint8_t fps_hint = 0;
    double observed_fps = 0.0;
    uint8_t capabilities = 0;
    float packet_loss_pct = 0.0f;
    uint8_t adaptive_redundancy = 4;
    uint32_t pong_samples = 0;
};

struct SessionStats {
    int32_t current_frame = 0;
    int32_t confirmed_frame = -1;
    uint64_t total_rollbacks = 0;
    uint64_t max_rollback_depth = 0;
    uint64_t total_resim_frames = 0;
    uint64_t total_stalls = 0;
    uint64_t dropped_malformed_packets = 0;
    uint64_t late_inputs_accepted = 0;
    uint64_t final_resim_draws_skipped = 0;
    uint64_t compressed_input_packets_tx = 0;
    uint64_t compressed_input_bytes_saved = 0;
    uint64_t bundled_datagrams_tx = 0;
    uint64_t bundled_messages_tx = 0;
    uint64_t broadcast_packets_tx = 0;
    uint64_t early_piggyback_packets_tx = 0;
    uint64_t early_piggyback_packets_rx = 0;
    uint64_t early_piggyback_frames_confirmed = 0;
    uint64_t early_piggyback_acks_advanced = 0;
    uint64_t early_piggyback_bytes_tx = 0;
    float frames_ahead = 0.0f;
    int32_t recommended_pace_delta_us = 0;
    int recommended_local_delay = 1;
    bool following_peer = false;
    double follow_speed = 1.0;
    double estimated_peer_fps = 0.0;
    bool local_behind = false;
    bool any_peer_behind = false;
    uint8_t remote_behind_mask = 0;
    int slowest_peer_slot = -1;
    double slowest_peer_fps = 0.0;
    uint64_t followed_frames = 0;
    uint64_t own_late_frames = 0;
    QualityCause quality_cause = QualityCause::kLink;
    std::array<PeerStats, kMaxPlayers> peers{};
};

// Decoded wire packet representation (0 heap allocations, parameterized input size).
struct WirePacket {
    PacketType type = PacketType::kInput;
    uint32_t session_id = 0;
    uint8_t sender_slot = 0;
    uint8_t header_flags = 0;
    uint32_t seq = 0;

    bool compress_inputs = false;
    bool peer_behind_known = false;
    bool peer_behind = false;
    uint8_t fps_hint = 0;

    // kInput / kInputAck / kDisconnect
    int32_t latest_frame = -1;
    int32_t ack_frame = -1;
    int16_t remote_adv_q8 = 0;
    uint8_t input_count = 0;
    std::array<InputBlob, kMaxCompressedInputCount> inputs{};

    // kEarlyInput (8 + input_size byte body + optional InputSuggest v2 piggyback trailer)
    EarlyInputPacket early{};
    bool has_early_piggyback = false;
    int32_t piggy_latest_frame = -1;
    int32_t piggy_ack_frame = -1;
    uint8_t piggy_count = 0;
    uint8_t piggy_flags = 0;
    bool compress_piggyback = false;
    std::array<InputBlob, kMaxEarlyPiggybackCompressedCount> piggy_inputs{};

    // kChecksum
    int32_t checksum_frame = -1;
    uint64_t state_hash = 0;
    uint32_t gameplay_crc = 0;

    // kPing / kPong
    uint64_t timestamp_us = 0;

    // kHandshake / kHandshakeAck (opaque app_blob replaces Smash-specific s4cp_wire)
    uint8_t num_players = 0;
    uint8_t local_delay = 0;
    uint8_t max_rollback = 0;
    uint8_t handshake_status = 0;
    std::array<uint8_t, 32> manifest_sha256{};
    bool has_session_seed = false;
    uint64_t session_seed = 0;
    bool has_ext_handshake = false;
    uint32_t sim_version = 0;
    uint8_t render_skip_mode = 0;
    uint8_t checksum_mode = kChecksumModeFullRam;
    uint16_t app_blob_len = 0;
    std::array<uint8_t, kMaxHandshakeAppBlobBytes> app_blob{};

    // kDisconnectClaim
    uint8_t dropped_slot = 0;
    int32_t claim_frame = -1;

    // Setup / Barrier / Recovery control packets (PacketType 12..17)
    uint32_t setup_seq = 0;
    uint32_t setup_match_index = 0;

    // kGameSetupAction (12)
    uint8_t setup_action_kind = 0;
    uint8_t setup_target_slot = 0;
    uint16_t setup_payload_len = 0;
    std::array<uint8_t, kMaxGameSetupActionPayloadBytes> setup_payload{};

    // kMatchSetupChunk (13)
    uint16_t chunk_total_bytes = 0;
    uint8_t chunk_index = 0;
    uint8_t chunk_count = 0;
    uint16_t chunk_data_len = 0;
    std::array<uint8_t, kMaxMatchSetupChunkPayloadBytes> chunk_data{};

    // kSetupBarrier (14) / kSetupBarrierAck (15)
    std::array<uint8_t, 32> barrier_setup_key{};
    uint8_t barrier_gameplay_only_mode = 0;
    uint8_t barrier_status = 0;
    std::array<uint8_t, 8> barrier_base_snapshot_prefix{};
    std::array<uint8_t, 8> barrier_match_setup_prefix{};
    std::array<uint8_t, 4> barrier_manifest_prefix{};

    // kRecoveryDigest (16)
    uint16_t recovery_total_entries = 0;
    uint16_t recovery_start_offset = 0;
    int32_t recovery_first_frame = 0;
    uint8_t recovery_count = 0;
    std::array<uint32_t, kMaxRecoveryDigestChunkEntries> recovery_crcs{};

    // kSetupHeartbeat (17)
    uint8_t heartbeat_step = 0;
    uint8_t heartbeat_ready_mask = 0;
    uint32_t heartbeat_timer_ms = 0;
};

// Zero-allocation span-based S4NT v1 wire codecs (parameterized by input_size in [1..32]).
bool encode_wire_packet(const WirePacket& pkt,
                        std::span<uint8_t> dst,
                        size_t& out_len,
                        uint8_t input_size = kDefaultInputBytes) noexcept;

bool decode_wire_packet(std::span<const uint8_t> data,
                        WirePacket& out,
                        uint8_t input_size = kDefaultInputBytes,
                        const InputClassifierVTable* classifier = nullptr) noexcept;

// Stride-(input_size+1) XOR-delta + bounded RLE input blob compression (0 heap allocs).
bool compress_input_blobs(std::span<const InputBlob> frames,
                          uint8_t input_size,
                          std::span<uint8_t> dst,
                          size_t& out_len) noexcept;

bool decompress_input_blobs(std::span<const uint8_t> data,
                            size_t expected_count,
                            uint8_t input_size,
                            std::span<InputBlob> out,
                            const InputClassifierVTable* classifier = nullptr) noexcept;

// Zero-allocation multi-message PacketType::kBundle codec (<= kMaxDatagramBytes).
bool encode_wire_bundle(uint32_t session_id,
                        uint8_t sender_slot,
                        uint32_t seq,
                        std::span<const WirePacket> pkts,
                        std::span<uint8_t> dst,
                        size_t& out_len,
                        uint8_t input_size = kDefaultInputBytes) noexcept;

bool decode_wire_bundle(std::span<const uint8_t> data,
                        std::span<WirePacket> out,
                        size_t& out_count,
                        uint8_t input_size = kDefaultInputBytes,
                        const InputClassifierVTable* classifier = nullptr) noexcept;

class RollbackSession {
public:
    explicit RollbackSession(const SessionConfig& cfg = {});
    ~RollbackSession() = default;
    RollbackSession(const RollbackSession&) = delete;
    RollbackSession& operator=(const RollbackSession&) = delete;
    RollbackSession(RollbackSession&&) noexcept = default;
    RollbackSession& operator=(RollbackSession&&) noexcept = default;

    void reset(const SessionConfig& cfg) noexcept;
    const SessionConfig& config() const noexcept { return cfg_; }
    void set_skip_final_resim_draw(bool skip) noexcept { cfg_.skip_final_resim_draw = skip; }
    bool set_local_delay_before_start(int delay) noexcept;
    bool set_local_delay(int delay) noexcept;
    int32_t last_local_submitted_frame() const noexcept { return last_local_submitted_frame_; }

    void set_peer_capabilities(int slot, uint8_t caps) noexcept;
    void set_all_peer_capabilities(uint8_t caps) noexcept;
    uint8_t negotiated_capabilities() const noexcept;

    void note_local_frame_timing(bool own_late_without_rollback, uint64_t now_us) noexcept;
    void set_local_behind_override(bool behind, double local_fps = 0.0) noexcept;

    double recommended_speed_scale() const noexcept;
    bool following_peer() const noexcept { return following_peer_; }
    bool local_behind() const noexcept { return local_behind_; }
    double local_estimated_fps() const noexcept { return local_estimated_fps_; }
    bool any_peer_behind() const noexcept;
    double estimated_peer_fps() const noexcept { return peer_fps_; }
    QualityCause quality_cause() const noexcept;
    bool any_peer_disconnected() const noexcept;

    bool submit_local_input(const InputBlob& blob, uint64_t now_us) noexcept;

    bool submit_local_early_input(int32_t target_frame,
                                  uint16_t seq,
                                  std::span<const uint8_t> payload,
                                  uint8_t flags = 0u) noexcept;

    bool on_packet_received(std::span<const uint8_t> data, uint64_t now_us, int from_slot = -1) noexcept;

    void peek_deferred_early_suggestion(std::span<const uint8_t> data, int from_slot = -1) noexcept;

    bool accept_late_input(int slot, int32_t frame, InputBlob* out_confirmed = nullptr) noexcept;

    void record_confirmed_checksum(int32_t frame, uint64_t state_hash, uint32_t gameplay_crc) noexcept;

    void tick_network(uint64_t now_us) noexcept;

    // Refreshes an active non-disconnected peer's last_rx_us during pre-match barriers
    // when underlying transport keepalives prove the peer is still alive (e.g. compiling shaders).
    void refresh_peer_liveness(int slot, uint64_t now_us) noexcept;

    StepPlan plan_step(uint64_t now_us, bool allow_advance = true) noexcept;

    bool has_peer_checksum(int slot, int32_t frame) const noexcept;
    void resend_confirmed_checksum(int32_t frame, bool only_missing = false) noexcept;

    // Zero-allocation outgoing packet drainer into caller-supplied span.
    size_t poll_outgoing(std::span<FixedDatagram> out) noexcept;

    using OutgoingPacketCallback = void (*)(void* ctx, int target_slot, const uint8_t* data, size_t len);
    size_t drain_outgoing_cb(void* ctx, OutgoingPacketCallback cb) noexcept;

    template <typename Fn>
    size_t drain_outgoing(Fn&& fn) {
        struct Trampoline {
            Fn* f;
            static void invoke(void* ctx, int slot, const uint8_t* data, size_t len) {
                (*static_cast<Trampoline*>(ctx)->f)(slot, data, len);
            }
        };
        Trampoline t{&fn};
        return drain_outgoing_cb(&t, &Trampoline::invoke);
    }

    float frames_ahead() const noexcept;
    int32_t recommended_pace_delta_us() const noexcept;
    int recommended_hard_sync_stall_frames() noexcept;
    bool consume_discrete_catchup_frame() noexcept;

    int32_t pending_rollback_target_frame() const noexcept;
    int32_t pending_rollback_frames() const noexcept;
    bool has_unconfirmed_remote_for_frame(int32_t frame) const noexcept;

    int active_remote_peer_count() const noexcept;
    bool all_remote_peers_confirmed_frame(int32_t frame) const noexcept;

    int recommended_local_delay() const noexcept;
    int recommended_local_delay(DelayProfile profile) const noexcept;

    int32_t current_frame() const noexcept { return current_frame_; }
    int32_t confirmed_frame() const noexcept;
    bool get_confirmed_frame_inputs(int32_t frame, FrameInputBlobs& out) const noexcept;
    const DesyncInfo& desync_info() const noexcept { return desync_; }
    SessionStats stats() const noexcept;

private:
    struct InputSlot {
        int32_t frame = -1;
        InputBlob input{};
    };

    struct AppliedEarlySlot {
        int32_t frame = -1;
        std::array<uint8_t, kMaxInputBytes> data{};
    };

    struct AdvantageWindow {
        static constexpr size_t kSize = 30;
        static constexpr size_t kMedianTap = 5;
        std::array<float, kSize> samples{};
        std::array<float, kMedianTap> recent{};
        size_t count = 0;
        size_t cursor = 0;
        float ema = 0.0f;
        float mad_ema = 0.0f;

        void reset() noexcept {
            samples.fill(0.0f);
            recent.fill(0.0f);
            count = 0;
            cursor = 0;
            ema = 0.0f;
            mad_ema = 0.0f;
        }

        void push(float v) noexcept {
            const float clamped = (v < -4.0f) ? -4.0f : ((v > 4.0f) ? 4.0f : v);
            recent[cursor % kMedianTap] = clamped;
            samples[cursor % kSize] = clamped;
            ++cursor;
            if (count < kSize) ++count;
            if (count == 1) {
                ema = clamped;
                mad_ema = 0.0f;
            } else {
                const bool high_jitter_steady =
                    (count >= kSize && ema > -0.75f && ema < 0.75f && mad_ema > 0.35f);
                float filtered = clamped;
                if (high_jitter_steady && count >= kMedianTap) {
                    std::array<float, kMedianTap> tmp = recent;
                    for (size_t i = 1; i < kMedianTap; ++i) {
                        const float key = tmp[i];
                        size_t j = i;
                        while (j > 0 && tmp[j - 1] > key) {
                            tmp[j] = tmp[j - 1];
                            --j;
                        }
                        tmp[j] = key;
                    }
                    filtered = tmp[kMedianTap / 2u];
                } else if (count >= 3) {
                    const size_t i0 = (cursor - 1) % kMedianTap;
                    const size_t i1 = (cursor - 2) % kMedianTap;
                    const size_t i2 = (cursor - 3) % kMedianTap;
                    float a = recent[i0], b = recent[i1], c = recent[i2];
                    if (a > b) { const float t = a; a = b; b = t; }
                    if (b > c) { const float t = b; b = c; c = t; }
                    if (a > b) { const float t = a; a = b; b = t; }
                    filtered = b;
                }
                const float raw_dev = (filtered >= ema) ? (filtered - ema) : (ema - filtered);
                mad_ema = mad_ema * 0.92f + raw_dev * 0.08f;
                float target = filtered;
                if (high_jitter_steady) {
                    const float max_step = 1.25f;
                    const float lo = ema - max_step;
                    const float hi = ema + max_step;
                    target = (filtered < lo) ? lo : ((filtered > hi) ? hi : filtered);
                }
                const float alpha = high_jitter_steady ? 0.08f : 0.10f;
                ema = ema * (1.0f - alpha) + target * alpha;
            }
        }

        void shift(float delta) noexcept {
            if (count == 0 || !std::isfinite(delta) || delta == 0.0f) return;
            auto clamp4 = [](float v) noexcept -> float {
                return (v < -4.0f) ? -4.0f : ((v > 4.0f) ? 4.0f : v);
            };
            ema = clamp4(ema + delta);
            const size_t n_samp = (count < kSize) ? count : kSize;
            for (size_t i = 0; i < n_samp; ++i) {
                samples[i] = clamp4(samples[i] + delta);
            }
            const size_t n_rec = (count < kMedianTap) ? count : kMedianTap;
            for (size_t i = 0; i < n_rec; ++i) {
                recent[i] = clamp4(recent[i] + delta);
            }
        }

        float average() const noexcept { return (count == 0) ? 0.0f : ema; }
        float spread() const noexcept { return mad_ema; }
    };

    struct ChecksumEntry {
        int32_t frame = -1;
        uint64_t state_hash = 0;
        uint32_t gameplay_crc = 0;
    };

    struct PeerState {
        bool active = false;
        bool is_local = false;
        bool disconnected = false;
        bool sent_disconnect_claim = false;
        int32_t disconnect_frame = -1;
        uint64_t last_disconnect_claim_tx_us = 0;
        uint8_t disconnect_claim_voters_mask = 0;

        int32_t last_confirmed_frame = -1;
        int32_t last_acked_by_peer = -1;
        int32_t first_mispredicted_frame = -1;
        int16_t last_remote_adv_q8 = 0;
        bool has_remote_adv = false;
        uint64_t last_remote_adv_us = 0;
        bool has_local_adv = false;
        float last_local_adv = 0.0f;
        uint64_t last_local_adv_us = 0;

        std::array<InputSlot, kInputHistoryCapacity> confirmed{};
        std::array<InputSlot, kInputHistoryCapacity> simulated{};
        std::array<InputSlot, kInputHistoryCapacity> pending_claim_inputs{};
        std::array<AppliedEarlySlot, kInputHistoryCapacity> applied_early{};

        GenericPredictionBuffer early_buf{};
        GenericWorseCostJudge early_judge{};

        bool behind_known = false;
        bool behind = false;
        uint8_t fps_hint = 0;
        uint8_t capabilities = 0;
        int32_t follow_prev_confirmed = -1;
        uint8_t inferred_slow_intervals = 0;
        bool inferred_behind = false;
        double observed_fps_ema = 0.0;
        uint64_t inferred_anchor_us = 0;
        int32_t inferred_anchor_confirmed = -1;
        float inferred_anchor_rtt_ms = 0.0f;

        AdvantageWindow advantage{};
        float rtt_ms = 0.0f;
        float jitter_ms = 0.0f;
        float last_rtt_ms = 0.0f;
        uint32_t pong_samples = 0;
        std::array<float, 3> rtt_recent{};
        uint8_t rtt_recent_count = 0;
        uint8_t rtt_recent_cursor = 0;
        uint64_t last_rx_us = 0;
        uint64_t last_pong_rx_us = 0;
        uint64_t last_pong_tx_us = 0;
        uint64_t last_ping_tx_us = 0;
        uint64_t last_input_tx_us = 0;
        uint64_t last_adv_ack_tx_us = 0;
        uint16_t wall_pressure_frames = 0;
        int32_t wall_ref_frame = -1;
        int32_t wall_ref_gap = 0;
        float wall_ref_ahead = 0.0f;

        int32_t rx_loss_highest_frame = -1;
        int32_t rx_loss_scored_frame = -1;
        uint64_t rx_loss_seen_mask = 0;
        float rx_loss_ewma = 0.0f;
        float tx_loss_ewma = 0.0f;
        uint8_t adaptive_redundancy = 4;

        uint64_t packets_rx = 0;
        uint64_t packets_tx = 0;
        uint64_t rollbacks_caused = 0;
        uint64_t early_predictions_used = 0;

        std::array<ChecksumEntry, kChecksumHistorySize> remote_checksums{};
    };

    static constexpr size_t kOutboxCapacity = 64u;

    bool process_decoded_packet(const WirePacket& pkt, uint64_t now_us) noexcept;
    void store_confirmed_input(PeerState& peer, int32_t frame, const InputBlob& blob) noexcept;
    void on_remote_input(PeerState& peer, int slot, int32_t frame, const InputBlob& blob) noexcept;
    void update_peer_rx_loss(PeerState& peer, int32_t latest_frame, bool gap_detected) noexcept;
    int32_t compute_adaptive_redundancy(const PeerState& peer, bool compressed) const noexcept;
    void push_outbox_raw(int target_slot, const uint8_t* data, size_t len) noexcept;
    void drain_pending_claim_inputs(PeerState& peer, int slot) noexcept;
    void mark_disconnected_mispredictions(PeerState& peer) noexcept;
    InputBlob resolve_input_for_frame(PeerState& peer, int32_t frame, bool record_simulated) noexcept;
    float continuous_local_frame(uint64_t now_us) const noexcept;
    float effective_local_advantage(const PeerState& peer, uint64_t now_us) const noexcept;
    double follow_target_gap() const noexcept;
    void update_peer_follow(uint64_t now_us) noexcept;
    uint8_t local_status_flags() const noexcept;
    bool peer_supports_compression(int slot) const noexcept;
    bool peer_supports_bundling(int slot) const noexcept;
    bool peer_supports_early_piggyback(int slot) const noexcept;
    bool build_early_piggyback_packet(WirePacket& pkt,
                                      int32_t acked_by_peer,
                                      int32_t ack_frame,
                                      bool use_compress,
                                      float tx_loss_ewma) const noexcept;
    void check_checksum_match(int slot, int32_t frame) noexcept;
    void enqueue_packet(int target_slot, const WirePacket& pkt) noexcept;
    void enqueue_broadcast_packet(const WirePacket& pkt,
                                  const std::array<bool, kMaxPlayers>* target_mask = nullptr) noexcept;
    void broadcast_disconnect_claim(int dropped_slot, uint64_t now_us = 0) noexcept;
    void send_input_bundle_to_peer(int target_slot, uint64_t now_us) noexcept;
    bool send_broadcast_input_bundle(uint64_t now_us) noexcept;

    SessionConfig cfg_{};
    int32_t current_frame_ = 0;
    int32_t last_local_submitted_frame_ = -1;
    uint64_t last_frame_step_us_ = 0;
    uint64_t last_tick_network_us_ = 0;
    bool last_step_stalled_ = false;
    int32_t last_hard_sync_frame_ = -1;
    int32_t last_discrete_eval_frame_ = -1;
    int32_t last_discrete_catchup_frame_ = -100;
    int discrete_catchup_remaining_ = 0;
    uint32_t tx_seq_ = 0;

    bool following_peer_ = false;
    double follow_speed_ = 1.0;
    double follow_prev_gap_ = 0.0;
    int32_t follow_prev_frame_ = -1;
    int32_t last_follow_check_frame_ = -1;
    uint64_t follow_prev_own_late_ = 0;
    uint64_t follow_prev_stalls_ = 0;
    uint64_t follow_prev_us_ = 0;
    int follow_engage_count_ = 0;
    int follow_release_count_ = 0;
    double peer_fps_ = 0.0;
    double local_estimated_fps_ = 0.0;
    uint64_t own_late_frames_ = 0;
    uint64_t followed_frames_ = 0;
    bool local_behind_ = false;
    int local_behind_intervals_ = 0;
    bool local_behind_override_active_ = false;
    uint8_t local_fps_hint_ = 0;
    int quality_debt_ = 0;
    std::array<int, 3> quality_cause_debt_{};

    struct LocalTimingSample {
        double frames = 0.0;
        double own_late = 0.0;
        double dt_s = 0.0;
        bool had_stall = false;
        bool interval_slow = false;
    };
    static constexpr size_t kLocalTimingWindowSize = 4u;

    struct Storage {
        std::array<PeerState, kMaxPlayers> peers{};
        std::array<ChecksumEntry, kChecksumHistorySize> local_checksums{};
        FixedRing<FixedDatagram, kOutboxCapacity> outbox_ring{};
        std::array<LocalTimingSample, kLocalTimingWindowSize> local_timing_window{};
        size_t local_timing_window_count = 0u;
        size_t local_timing_window_cursor = 0u;
    };
    // Allocated once at construction so sizeof(RollbackSession) stays small (~240B,
    // safe for std::array<RollbackSession, 8> on 1 MB stacks) while reset() and all
    // hot-path frame/network/codec operations perform strictly 0 heap allocations.
    std::unique_ptr<Storage> storage_;
    DesyncInfo desync_{};

    uint64_t total_rollbacks_ = 0;
    uint64_t max_rollback_depth_ = 0;
    uint64_t total_resim_frames_ = 0;
    uint64_t total_stalls_ = 0;
    uint64_t dropped_malformed_packets_ = 0;
    uint64_t late_inputs_accepted_ = 0;
    uint64_t final_resim_draws_skipped_ = 0;
    uint64_t compressed_input_packets_tx_ = 0;
    uint64_t compressed_input_bytes_saved_ = 0;
    uint64_t bundled_datagrams_tx_ = 0;
    uint64_t bundled_messages_tx_ = 0;
    uint64_t broadcast_packets_tx_ = 0;
    uint64_t early_piggyback_packets_tx_ = 0;
    uint64_t early_piggyback_packets_rx_ = 0;
    uint64_t early_piggyback_frames_confirmed_ = 0;
    uint64_t early_piggyback_acks_advanced_ = 0;
    uint64_t early_piggyback_bytes_tx_ = 0;
};

} // namespace wiiunet
