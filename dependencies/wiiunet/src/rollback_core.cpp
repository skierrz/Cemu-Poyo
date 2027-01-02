#include "wiiunet/rollback_core.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>

namespace wiiunet {
namespace {

// Exact wire header (16 bytes, big-endian):
//   [0..3]   magic (0x53344E54)
//   [4]      version (1)
//   [5]      type (PacketType)
//   [6]      sender_slot (0..7)
//   [7]      header_flags (0 for legacy peers; behind/fps-hint/compressed/capabilities)
//   [8..11]  session_id (uint32_t)
//   [12..15] seq (uint32_t)
constexpr size_t kBundleSubHeaderBytes = 4; // sub_type(1) + sub_flags(1) + sub_len(2)
constexpr size_t kMaxInputWireStride = kMaxInputBytes + 1u; // payload(1..32) + flags(1)

constexpr int16_t kRemoteAdvOmitted = std::numeric_limits<int16_t>::min();
constexpr double kNtscFramePeriodUs = 1001000.0 / 60.0; // Exact 59.94005994 Hz = 16683.333333 us

constexpr int32_t kPeerFollowIntervalFrames = 15;
constexpr uint64_t kPeerFollowIntervalUs = 250'000ull; // 250 ms cadence for smooth slow-PC ramp & recovery
constexpr int32_t kPeerFollowStartAfterFrame = 120;
constexpr double kFollowEngage = 1.0;
constexpr double kFollowClosing = 0.25;
constexpr double kFollowCloseRate = 0.02;
constexpr double kFollowMaxStep = 0.05;       // Smooth ramp: 5%/250ms from 1.0 (first step 0.95 >= 0.94, non-jarring)
constexpr double kFollowWallDownStep = 0.08;  // Protective ramp-down while stalled or under wall pressure
constexpr double kFollowRecoverUpStep = 0.05; // Smooth recovery ramp-up (prevents 250 ms lull snap-release to 1.000)
constexpr double kFollowMinSpeed = 0.50;
constexpr double kFollowTargetMin = 0.5;
constexpr double kFollowTargetMax = 2.5;
constexpr int kLocalBehindEngageIntervals = 2; // 2 * 250 ms = 500 ms persistence debounce against single heavy VFX / hitstun frames
constexpr int kLocalBehindMaxIntervals = 3;    // +1 interval hysteresis headroom so a single 250 ms lull does not flicker behind=0
constexpr int kFollowEngageIntervals = 2;      // 2 * 250 ms = 500 ms persistence debounce before engaging peer_follow
constexpr int kFollowReleaseIntervals = 6;     // 6 * 250 ms = 1.5 s max recovery damping before releasing follow

constexpr double kQualityPingMildMs = 180.0;
constexpr double kQualityPingBadMs = 220.0;
constexpr double kQualityPingSevereMs = 300.0;
constexpr int32_t kQualityLenientAfterFrames = 3600;

inline uint16_t get_u16(const uint8_t* p) { return wire::rd_u16_be(p); }
inline uint32_t get_u32(const uint8_t* p) { return wire::rd_u32_be(p); }
inline uint64_t get_u64(const uint8_t* p) { return wire::rd_u64_be(p); }

void put_input_blob_buf(uint8_t* dst, const InputBlob& f, uint8_t input_size) noexcept {
    const uint8_t sz = sanitize_input_size(input_size);
    std::memcpy(dst, f.data.data(), sz);
    dst[sz] = f.flags;
}

InputBlob get_input_blob(const uint8_t* p, uint8_t input_size, const InputClassifierVTable* classifier) noexcept {
    const uint8_t sz = sanitize_input_size(input_size);
    InputBlob f{};
    std::memcpy(f.data.data(), p, sz);
    eval_sanitize(classifier, f.data.data());
    f.flags = p[sz];
    return f;
}

InputBlob neutral_input() noexcept {
    InputBlob f{};
    f.flags = kInputFlagConnected;
    return f;
}

int16_t clamp_adv_q8(float frames) {
    const float clamped = std::clamp(frames, -120.0f, 120.0f);
    return static_cast<int16_t>(std::lround(clamped * 256.0f));
}

uint8_t pack_header_flags(const WirePacket& pkt) {
    uint8_t flags = pkt.header_flags;
    if (pkt.type == PacketType::kHandshake || pkt.type == PacketType::kHandshakeAck) {
        return flags;
    }
    if (pkt.peer_behind_known) flags |= kWireFlagPeerBehindKnown;
    if (pkt.peer_behind) flags |= static_cast<uint8_t>(kWireFlagPeerBehindKnown | kWireFlagPeerBehind);
    if (pkt.fps_hint > 0u) {
        flags = static_cast<uint8_t>((flags & ~kWireFpsHintMask) |
                                     ((pkt.fps_hint & 0x07u) << kWireFpsHintShift));
    }
    return flags;
}

void unpack_header_flags(uint8_t flags, WirePacket& out) {
    out.header_flags = flags;
    const bool is_handshake =
        (out.type == PacketType::kHandshake || out.type == PacketType::kHandshakeAck);
    out.peer_behind_known = !is_handshake && ((flags & kWireFlagPeerBehindKnown) != 0u);
    out.peer_behind = !is_handshake && ((flags & kWireFlagPeerBehind) != 0u);
    out.fps_hint = is_handshake ? 0u : static_cast<uint8_t>((flags & kWireFpsHintMask) >> kWireFpsHintShift);
    out.compress_inputs = !is_handshake && ((flags & kWireFlagCompressed) != 0u);
}

bool encode_packet_body_buf(const WirePacket& pkt,
                            uint8_t* dst,
                            size_t cap,
                            size_t& out_len,
                            uint8_t& io_flags,
                            uint8_t input_size) noexcept {
    out_len = 0u;
    io_flags &= static_cast<uint8_t>(~kWireFlagCompressed);
    wire::WireWriter w(dst, cap);

    switch (pkt.type) {
    case PacketType::kInput: {
        if (pkt.input_count == 0 || pkt.input_count > kMaxCompressedInputCount) return false;
        if (pkt.latest_frame < 0) return false;
        if (static_cast<int64_t>(pkt.latest_frame) + 1ll < static_cast<int64_t>(pkt.input_count)) return false;

        const size_t stride = input_wire_stride(input_size);
        const int32_t raw_cap = max_raw_inputs_for_mtu(input_size);
        const size_t raw_size = static_cast<size_t>(pkt.input_count) * stride;
        bool use_compressed = false;
        std::array<uint8_t, kMaxDatagramBytes> compressed{};
        size_t comp_len = 0u;
        if (pkt.compress_inputs) {
            if (compress_input_blobs(std::span<const InputBlob>(pkt.inputs.data(), pkt.input_count),
                                     input_size, compressed, comp_len)) {
                const bool fits_mtu = (kWireHeaderBytes + 11u + comp_len + kWireCrcBytes) <= kMaxDatagramBytes;
                if (fits_mtu && (comp_len < raw_size || static_cast<int32_t>(pkt.input_count) > raw_cap)) {
                    use_compressed = true;
                }
            }
        }
        if (!use_compressed && static_cast<int32_t>(pkt.input_count) > raw_cap) return false;

        if (!w.write_u32_be(static_cast<uint32_t>(pkt.latest_frame)) ||
            !w.write_u32_be(static_cast<uint32_t>(pkt.ack_frame)) ||
            !w.write_u16_be(static_cast<uint16_t>(pkt.remote_adv_q8)) ||
            !w.write_u8(pkt.input_count)) {
            return false;
        }
        if (use_compressed) {
            io_flags |= kWireFlagCompressed;
            if (!w.write_bytes(compressed.data(), comp_len)) return false;
        } else {
            if (!w.has(raw_size)) return false;
            for (uint8_t i = 0; i < pkt.input_count; ++i) {
                uint8_t fbuf[kMaxInputWireStride]{};
                put_input_blob_buf(fbuf, pkt.inputs[i], input_size);
                if (!w.write_bytes(fbuf, stride)) return false;
            }
        }
        out_len = w.pos();
        return true;
    }
    case PacketType::kInputAck:
        if (!w.write_u32_be(static_cast<uint32_t>(pkt.ack_frame)) ||
            !w.write_u16_be(static_cast<uint16_t>(pkt.remote_adv_q8)) ||
            !w.write_u64_be(pkt.timestamp_us)) {
            return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kEarlyInput: {
        const uint8_t sz = sanitize_input_size(input_size);
        const size_t early_bytes = early_packet_wire_bytes(sz);
        const size_t stride = input_wire_stride(sz);
        EarlyInputPacket early_copy = pkt.early;
        const bool has_piggy =
            pkt.has_early_piggyback || ((early_copy.flags & kEarlyFlagHasPiggyback) != 0u);
        uint8_t ebuf[kEarlyHeaderPrefixBytes + kMaxInputBytes + kEarlyTrailerSeqBytes]{};
        size_t ebuf_len = 0u;
        if (!has_piggy) {
            if (!encode_early_packet(early_copy, sz, ebuf, sizeof(ebuf), ebuf_len)) return false;
            if (!w.write_bytes(ebuf, ebuf_len)) return false;
            out_len = w.pos();
            return true;
        }

        early_copy.flags |= kEarlyFlagHasPiggyback;
        if (pkt.piggy_ack_frame < -1) return false;
        if ((pkt.piggy_flags & ~kPiggyFlagCompressed) != 0u) return false;

        constexpr size_t kMaxPiggyBody =
            kMaxEarlyPiggybackDatagramBytes - kWireHeaderBytes - kWireCrcBytes;

        if (pkt.piggy_count == 0u) {
            if (pkt.piggy_latest_frame < -1) return false;
            if ((pkt.piggy_flags & kPiggyFlagCompressed) != 0u) return false;
            if (!encode_early_packet(early_copy, sz, ebuf, sizeof(ebuf), ebuf_len)) return false;
            if (!w.write_bytes(ebuf, ebuf_len) ||
                !w.write_u32_be(static_cast<uint32_t>(pkt.piggy_latest_frame)) ||
                !w.write_u32_be(static_cast<uint32_t>(pkt.piggy_ack_frame)) ||
                !w.write_u8(0u) ||
                !w.write_u8(0u)) {
                return false;
            }
            if (w.pos() > kMaxPiggyBody) return false;
            out_len = w.pos();
            return true;
        }

        if (pkt.piggy_count > kMaxEarlyPiggybackCompressedCount) return false;
        if (pkt.piggy_latest_frame < 0) return false;
        if (static_cast<int64_t>(pkt.piggy_latest_frame) + 1ll < static_cast<int64_t>(pkt.piggy_count)) {
            return false;
        }

        const int32_t raw_piggy_cap = max_raw_piggy_for_mtu(sz);
        const size_t raw_size = static_cast<size_t>(pkt.piggy_count) * stride;
        const bool want_compress =
            pkt.compress_piggyback || ((pkt.piggy_flags & kPiggyFlagCompressed) != 0u);
        bool use_compressed = false;
        std::array<uint8_t, kMaxEarlyPiggybackDatagramBytes> compressed{};
        size_t comp_len = 0u;
        if (want_compress) {
            if (compress_input_blobs(std::span<const InputBlob>(pkt.piggy_inputs.data(), pkt.piggy_count),
                                     sz, compressed, comp_len)) {
                const size_t total_comp_body = early_bytes + kPiggybackHeaderBytes + comp_len;
                const bool fits_piggy_mtu = total_comp_body <= kMaxPiggyBody;
                if (fits_piggy_mtu &&
                    (comp_len < raw_size || static_cast<int32_t>(pkt.piggy_count) > raw_piggy_cap)) {
                    use_compressed = true;
                }
            }
        }
        if (!use_compressed) {
            if (static_cast<int32_t>(pkt.piggy_count) > raw_piggy_cap) return false;
            const size_t total_raw_body = early_bytes + kPiggybackHeaderBytes + raw_size;
            if (total_raw_body > kMaxPiggyBody) return false;
        }

        const uint8_t wire_piggy_flags = use_compressed ? kPiggyFlagCompressed : 0u;
        if (!encode_early_packet(early_copy, sz, ebuf, sizeof(ebuf), ebuf_len)) return false;
        if (!w.write_bytes(ebuf, ebuf_len) ||
            !w.write_u32_be(static_cast<uint32_t>(pkt.piggy_latest_frame)) ||
            !w.write_u32_be(static_cast<uint32_t>(pkt.piggy_ack_frame)) ||
            !w.write_u8(pkt.piggy_count) ||
            !w.write_u8(wire_piggy_flags)) {
            return false;
        }
        if (use_compressed) {
            if (!w.write_bytes(compressed.data(), comp_len)) return false;
        } else {
            if (!w.has(raw_size)) return false;
            for (uint8_t i = 0; i < pkt.piggy_count; ++i) {
                uint8_t fbuf[kMaxInputWireStride]{};
                put_input_blob_buf(fbuf, pkt.piggy_inputs[i], sz);
                if (!w.write_bytes(fbuf, stride)) return false;
            }
        }
        if (w.pos() > kMaxPiggyBody) return false;
        out_len = w.pos();
        return true;
    }
    case PacketType::kChecksum:
        if (pkt.checksum_frame < 0) return false;
        if (!w.write_u32_be(static_cast<uint32_t>(pkt.checksum_frame)) ||
            !w.write_u64_be(pkt.state_hash) ||
            !w.write_u32_be(pkt.gameplay_crc)) {
            return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kPing:
    case PacketType::kPong:
        if (!w.write_u64_be(pkt.timestamp_us)) return false;
        out_len = w.pos();
        return true;
    case PacketType::kDisconnect:
        if (!w.write_u32_be(static_cast<uint32_t>(pkt.latest_frame))) return false;
        out_len = w.pos();
        return true;
    case PacketType::kHandshake:
    case PacketType::kHandshakeAck:
        if (!w.write_u8(pkt.num_players) || !w.write_u8(pkt.local_delay) ||
            !w.write_u8(pkt.max_rollback) || !w.write_u8(pkt.handshake_status) ||
            !w.write_bytes(pkt.manifest_sha256.data(), 32u)) {
            return false;
        }
        if (pkt.has_ext_handshake) {
            if (pkt.app_blob_len > kMaxHandshakeAppBlobBytes) return false;
            if (!w.write_u64_be(pkt.session_seed) ||
                !w.write_u32_be(pkt.sim_version) ||
                !w.write_u8(pkt.render_skip_mode) ||
                !w.write_u8(pkt.checksum_mode) ||
                !w.write_u16_be(pkt.app_blob_len)) {
                return false;
            }
            if (pkt.app_blob_len > 0u && !w.write_bytes(pkt.app_blob.data(), pkt.app_blob_len)) {
                return false;
            }
        } else if (pkt.has_session_seed) {
            if (!w.write_u64_be(pkt.session_seed)) return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kDisconnectClaim: {
        const size_t stride = input_wire_stride(input_size);
        const int32_t raw_cap = max_raw_inputs_for_mtu(input_size);
        if (pkt.dropped_slot >= kMaxPlayers || static_cast<int32_t>(pkt.input_count) > raw_cap) return false;
        if (pkt.input_count > 0 && pkt.latest_frame < 0) return false;
        if (!w.write_u8(pkt.dropped_slot) || !w.write_u8(pkt.input_count) ||
            !w.write_u16_be(0u) || !w.write_u32_be(static_cast<uint32_t>(pkt.claim_frame)) ||
            !w.write_u32_be(static_cast<uint32_t>(pkt.latest_frame))) {
            return false;
        }
        for (uint8_t i = 0; i < pkt.input_count; ++i) {
            uint8_t fbuf[kMaxInputWireStride]{};
            put_input_blob_buf(fbuf, pkt.inputs[i], input_size);
            if (!w.write_bytes(fbuf, stride)) return false;
        }
        out_len = w.pos();
        return true;
    }
    case PacketType::kGameSetupAction:
        if (pkt.setup_payload_len > kMaxGameSetupActionPayloadBytes) return false;
        if (!w.write_u32_be(pkt.setup_seq) ||
            !w.write_u8(pkt.setup_action_kind) ||
            !w.write_u8(pkt.setup_target_slot) ||
            !w.write_u16_be(pkt.setup_payload_len)) {
            return false;
        }
        if (pkt.setup_payload_len > 0u &&
            !w.write_bytes(pkt.setup_payload.data(), pkt.setup_payload_len)) {
            return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kMatchSetupChunk:
        if (pkt.chunk_total_bytes < 276u || pkt.chunk_total_bytes > 928u) return false;
        if (pkt.chunk_count == 0u || pkt.chunk_count > 4u || pkt.chunk_index >= pkt.chunk_count) return false;
        if (pkt.chunk_data_len == 0u || pkt.chunk_data_len > kMaxMatchSetupChunkPayloadBytes) return false;
        if (!w.write_u32_be(pkt.setup_seq) ||
            !w.write_u16_be(pkt.chunk_total_bytes) ||
            !w.write_u8(pkt.chunk_index) ||
            !w.write_u8(pkt.chunk_count) ||
            !w.write_bytes(pkt.chunk_data.data(), pkt.chunk_data_len)) {
            return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kSetupBarrier:
        if (!w.write_u32_be(pkt.setup_seq) ||
            !w.write_u32_be(pkt.setup_match_index) ||
            !w.write_bytes(pkt.barrier_setup_key.data(), 32u) ||
            !w.write_u32_be(pkt.sim_version) ||
            !w.write_u8(pkt.render_skip_mode) ||
            !w.write_u8(pkt.checksum_mode) ||
            !w.write_u8(pkt.barrier_gameplay_only_mode) ||
            !w.write_u8(pkt.max_rollback) ||
            !w.write_bytes(pkt.barrier_base_snapshot_prefix.data(), 8u) ||
            !w.write_bytes(pkt.barrier_match_setup_prefix.data(), 8u) ||
            !w.write_bytes(pkt.barrier_manifest_prefix.data(), 4u)) {
            return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kSetupBarrierAck:
        if (!w.write_u32_be(pkt.setup_seq) ||
            !w.write_u32_be(pkt.setup_match_index) ||
            !w.write_u8(pkt.barrier_status) ||
            !w.write_u8(0u) || !w.write_u8(0u) || !w.write_u8(0u) ||
            !w.write_u32_be(pkt.sim_version)) {
            return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kRecoveryDigest:
        if (pkt.recovery_count > kMaxRecoveryDigestChunkEntries) return false;
        if (!w.write_u32_be(pkt.setup_seq) ||
            !w.write_u16_be(pkt.recovery_total_entries) ||
            !w.write_u16_be(pkt.recovery_start_offset) ||
            !w.write_u32_be(static_cast<uint32_t>(pkt.recovery_first_frame)) ||
            !w.write_u8(pkt.recovery_count)) {
            return false;
        }
        for (uint8_t i = 0; i < pkt.recovery_count; ++i) {
            if (!w.write_u32_be(pkt.recovery_crcs[i])) return false;
        }
        out_len = w.pos();
        return true;
    case PacketType::kSetupHeartbeat:
        if (!w.write_u32_be(pkt.setup_seq) ||
            !w.write_u8(pkt.heartbeat_step) ||
            !w.write_u8(pkt.heartbeat_ready_mask) ||
            !w.write_u16_be(0u) ||
            !w.write_u32_be(pkt.heartbeat_timer_ms) ||
            !w.write_u64_be(pkt.timestamp_us)) {
            return false;
        }
        out_len = w.pos();
        return true;
    default:
        return false;
    }
}

bool decode_packet_body(PacketType type, uint8_t flags, const uint8_t* p, size_t body,
                        WirePacket& out, uint8_t input_size,
                        const InputClassifierVTable* classifier) noexcept {
    out.type = type;
    unpack_header_flags(flags, out);

    switch (type) {
    case PacketType::kInput: {
        if (body < 11) return false;
        out.latest_frame = static_cast<int32_t>(get_u32(p));
        out.ack_frame = static_cast<int32_t>(get_u32(p + 4));
        out.remote_adv_q8 = static_cast<int16_t>(get_u16(p + 8));
        out.input_count = p[10];
        if (out.latest_frame < 0 || out.input_count == 0) return false;
        if (static_cast<int64_t>(out.latest_frame) + 1ll < static_cast<int64_t>(out.input_count)) return false;

        const size_t stride = input_wire_stride(input_size);
        if ((flags & kWireFlagCompressed) != 0u) {
            if (out.input_count > kMaxCompressedInputCount) return false;
            return decompress_input_blobs(std::span<const uint8_t>(p + 11, body - 11u),
                                          out.input_count, input_size,
                                          std::span<InputBlob>(out.inputs.data(), out.input_count),
                                          classifier);
        }
        if (static_cast<int32_t>(out.input_count) > max_raw_inputs_for_mtu(input_size)) return false;
        const size_t expected_body = 11u + static_cast<size_t>(out.input_count) * stride;
        if (body != expected_body) return false;
        const uint8_t* cur = p + 11;
        for (uint8_t i = 0; i < out.input_count; ++i) {
            out.inputs[i] = get_input_blob(cur, input_size, classifier);
            cur += stride;
        }
        return true;
    }
    case PacketType::kInputAck:
        if (body != 14) return false;
        out.ack_frame = static_cast<int32_t>(get_u32(p));
        out.remote_adv_q8 = static_cast<int16_t>(get_u16(p + 4));
        out.timestamp_us = get_u64(p + 6);
        return true;
    case PacketType::kEarlyInput: {
        const uint8_t sz = sanitize_input_size(input_size);
        const size_t early_bytes = early_packet_wire_bytes(sz);
        const size_t stride = input_wire_stride(sz);
        if (body < early_bytes) return false;
        if (!decode_early_packet(p, body, sz, out.early, classifier)) return false;
        const bool has_piggy = (out.early.flags & kEarlyFlagHasPiggyback) != 0u;
        if (!has_piggy) {
            if (body != early_bytes) return false;
            out.has_early_piggyback = false;
            out.piggy_latest_frame = -1;
            out.piggy_ack_frame = -1;
            out.piggy_count = 0u;
            out.piggy_flags = 0u;
            out.compress_piggyback = false;
            return true;
        }
        const size_t min_piggy_body = early_bytes + kPiggybackHeaderBytes;
        constexpr size_t kMaxPiggyBody =
            kMaxEarlyPiggybackDatagramBytes - kWireHeaderBytes - kWireCrcBytes;
        if (body < min_piggy_body || body > kMaxPiggyBody) return false;

        const uint8_t* t = p + early_bytes;
        out.has_early_piggyback = true;
        out.piggy_latest_frame = static_cast<int32_t>(get_u32(t));
        out.piggy_ack_frame = static_cast<int32_t>(get_u32(t + 4));
        out.piggy_count = t[8];
        out.piggy_flags = t[9];
        if ((out.piggy_flags & ~kPiggyFlagCompressed) != 0u) return false;
        if (out.piggy_ack_frame < -1) return false;

        const bool compressed = (out.piggy_flags & kPiggyFlagCompressed) != 0u;
        out.compress_piggyback = compressed;
        const size_t payload_bytes = body - min_piggy_body;
        if (out.piggy_count == 0u) {
            if (compressed || out.piggy_latest_frame < -1 || payload_bytes != 0u) return false;
            return true;
        }
        if (out.piggy_latest_frame < 0) return false;
        if (static_cast<int64_t>(out.piggy_latest_frame) + 1ll < static_cast<int64_t>(out.piggy_count)) {
            return false;
        }
        const uint8_t* payload = t + kPiggybackHeaderBytes;
        if (compressed) {
            if (out.piggy_count > kMaxEarlyPiggybackCompressedCount) return false;
            return decompress_input_blobs(std::span<const uint8_t>(payload, payload_bytes),
                                          out.piggy_count, sz,
                                          std::span<InputBlob>(out.piggy_inputs.data(), out.piggy_count),
                                          classifier);
        }
        if (static_cast<int32_t>(out.piggy_count) > max_raw_piggy_for_mtu(sz)) return false;
        if (payload_bytes != static_cast<size_t>(out.piggy_count) * stride) return false;
        for (uint8_t i = 0; i < out.piggy_count; ++i) {
            out.piggy_inputs[i] = get_input_blob(payload + static_cast<size_t>(i) * stride, sz, classifier);
        }
        return true;
    }
    case PacketType::kChecksum:
        if (body != 16) return false;
        out.checksum_frame = static_cast<int32_t>(get_u32(p));
        if (out.checksum_frame < 0) return false;
        out.state_hash = get_u64(p + 4);
        out.gameplay_crc = get_u32(p + 12);
        return true;
    case PacketType::kPing:
    case PacketType::kPong:
        if (body != 8) return false;
        out.timestamp_us = get_u64(p);
        return true;
    case PacketType::kDisconnect:
        if (body != 4) return false;
        out.latest_frame = static_cast<int32_t>(get_u32(p));
        return true;
    case PacketType::kHandshake:
    case PacketType::kHandshakeAck:
        if (body != 36u && body != 44u && body < 52u) return false;
        out.num_players = p[0];
        out.local_delay = p[1];
        out.max_rollback = p[2];
        out.handshake_status = p[3];
        std::memcpy(out.manifest_sha256.data(), p + 4, 32);
        out.has_ext_handshake = false;
        out.sim_version = 0;
        out.render_skip_mode = 0;
        out.checksum_mode = kChecksumModeFullRam;
        out.app_blob_len = 0;
        if (body >= 52u) {
            out.has_session_seed = true;
            out.session_seed = get_u64(p + 36);
            out.has_ext_handshake = true;
            out.sim_version = get_u32(p + 44);
            out.render_skip_mode = p[48];
            out.checksum_mode = p[49];
            out.app_blob_len = get_u16(p + 50);
            if (out.app_blob_len > kMaxHandshakeAppBlobBytes || body != 52u + static_cast<size_t>(out.app_blob_len)) {
                return false;
            }
            if (out.app_blob_len > 0u) {
                std::memcpy(out.app_blob.data(), p + 52, out.app_blob_len);
            }
        } else if (body == 44u) {
            out.has_session_seed = true;
            out.session_seed = get_u64(p + 36);
        } else {
            out.has_session_seed = false;
            out.session_seed = 0;
        }
        return true;
    case PacketType::kDisconnectClaim: {
        if (body < 12) return false;
        out.dropped_slot = p[0];
        out.input_count = p[1];
        const size_t stride = input_wire_stride(input_size);
        if (out.dropped_slot >= kMaxPlayers ||
            static_cast<int32_t>(out.input_count) > max_raw_inputs_for_mtu(input_size)) {
            return false;
        }
        out.claim_frame = static_cast<int32_t>(get_u32(p + 4));
        out.latest_frame = static_cast<int32_t>(get_u32(p + 8));
        if (out.claim_frame < -1) return false;
        if (out.input_count > 0) {
            if (out.latest_frame < 0) return false;
            if (static_cast<int64_t>(out.latest_frame) + 1ll < static_cast<int64_t>(out.input_count)) return false;
        }
        const size_t expected_body = 12u + static_cast<size_t>(out.input_count) * stride;
        if (body != expected_body) return false;
        const uint8_t* cur = p + 12;
        for (uint8_t i = 0; i < out.input_count; ++i) {
            out.inputs[i] = get_input_blob(cur, input_size, classifier);
            cur += stride;
        }
        return true;
    }
    case PacketType::kGameSetupAction: {
        if (body < 8u) return false;
        out.setup_seq = get_u32(p);
        out.setup_action_kind = p[4];
        out.setup_target_slot = p[5];
        out.setup_payload_len = get_u16(p + 6);
        if (out.setup_payload_len > kMaxGameSetupActionPayloadBytes) return false;
        if (body != 8u + static_cast<size_t>(out.setup_payload_len)) return false;
        if (out.setup_payload_len > 0u) {
            std::memcpy(out.setup_payload.data(), p + 8, out.setup_payload_len);
        }
        return true;
    }
    case PacketType::kMatchSetupChunk: {
        if (body <= 8u) return false;
        out.setup_seq = get_u32(p);
        out.chunk_total_bytes = get_u16(p + 4);
        out.chunk_index = p[6];
        out.chunk_count = p[7];
        const size_t data_len = body - 8u;
        if (out.chunk_total_bytes < 276u || out.chunk_total_bytes > 928u) return false;
        if (out.chunk_count == 0u || out.chunk_count > 4u || out.chunk_index >= out.chunk_count) return false;
        const size_t expected_chunks =
            (static_cast<size_t>(out.chunk_total_bytes) + kMaxMatchSetupChunkPayloadBytes - 1u) /
            kMaxMatchSetupChunkPayloadBytes;
        if (static_cast<size_t>(out.chunk_count) != expected_chunks) return false;
        const size_t offset = static_cast<size_t>(out.chunk_index) * kMaxMatchSetupChunkPayloadBytes;
        if (offset >= static_cast<size_t>(out.chunk_total_bytes)) return false;
        const size_t expected_len =
            std::min(kMaxMatchSetupChunkPayloadBytes, static_cast<size_t>(out.chunk_total_bytes) - offset);
        if (data_len == 0u || data_len > kMaxMatchSetupChunkPayloadBytes || data_len != expected_len) return false;
        out.chunk_data_len = static_cast<uint16_t>(data_len);
        std::memcpy(out.chunk_data.data(), p + 8, data_len);
        return true;
    }
    case PacketType::kSetupBarrier: {
        if (body != 68u) return false;
        out.setup_seq = get_u32(p);
        out.setup_match_index = get_u32(p + 4);
        std::memcpy(out.barrier_setup_key.data(), p + 8, 32u);
        out.sim_version = get_u32(p + 40);
        out.render_skip_mode = p[44];
        out.checksum_mode = p[45];
        out.barrier_gameplay_only_mode = p[46];
        out.max_rollback = p[47];
        std::memcpy(out.barrier_base_snapshot_prefix.data(), p + 48, 8u);
        std::memcpy(out.barrier_match_setup_prefix.data(), p + 56, 8u);
        std::memcpy(out.barrier_manifest_prefix.data(), p + 64, 4u);
        return true;
    }
    case PacketType::kSetupBarrierAck: {
        if (body != 16u) return false;
        out.setup_seq = get_u32(p);
        out.setup_match_index = get_u32(p + 4);
        out.barrier_status = p[8];
        if (p[9] != 0u || p[10] != 0u || p[11] != 0u) return false;
        out.sim_version = get_u32(p + 12);
        return true;
    }
    case PacketType::kRecoveryDigest: {
        if (body < 13u) return false;
        out.setup_seq = get_u32(p);
        out.recovery_total_entries = get_u16(p + 4);
        out.recovery_start_offset = get_u16(p + 6);
        out.recovery_first_frame = static_cast<int32_t>(get_u32(p + 8));
        out.recovery_count = p[12];
        if (out.recovery_count > kMaxRecoveryDigestChunkEntries) return false;
        if (out.recovery_total_entries > kMaxRecoveryDigestTotalEntries) return false;
        if (static_cast<uint32_t>(out.recovery_start_offset) + static_cast<uint32_t>(out.recovery_count) >
            static_cast<uint32_t>(out.recovery_total_entries)) {
            return false;
        }
        if (out.recovery_first_frame < 0 ||
            static_cast<int64_t>(out.recovery_first_frame) + static_cast<int64_t>(out.recovery_count) >
                static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
            return false;
        }
        if (body != 13u + static_cast<size_t>(out.recovery_count) * 4u) return false;
        const uint8_t* cur = p + 13;
        for (uint8_t i = 0; i < out.recovery_count; ++i) {
            out.recovery_crcs[i] = get_u32(cur);
            cur += 4u;
        }
        return true;
    }
    case PacketType::kSetupHeartbeat: {
        if (body != 20u) return false;
        out.setup_seq = get_u32(p);
        out.heartbeat_step = p[4];
        out.heartbeat_ready_mask = p[5];
        out.heartbeat_timer_ms = get_u32(p + 8);
        out.timestamp_us = get_u64(p + 12);
        return true;
    }
    default:
        return false;
    }
}

bool decode_bundle_entries_buf(uint32_t session_id, uint8_t sender_slot, uint32_t seq,
                               const uint8_t* p, size_t body,
                               WirePacket* out, size_t max_out, size_t& out_count,
                               uint8_t input_size, const InputClassifierVTable* classifier) noexcept {
    out_count = 0u;
    if (body == 0u) return false;
    size_t pos = 0u;
    size_t count = 0u;
    std::array<WirePacket, kMaxBundledMessages> decoded{};
    while (pos < body) {
        if (count >= kMaxBundledMessages) return false;
        if (body - pos < kBundleSubHeaderBytes) return false;
        const PacketType sub_type = static_cast<PacketType>(p[pos]);
        const uint8_t sub_flags = p[pos + 1u];
        const size_t sub_len = get_u16(p + pos + 2u);
        pos += kBundleSubHeaderBytes;
        if (sub_type == PacketType::kBundle) return false; // Never allow recursive bundles
        if (sub_len == 0u || sub_len > body - pos) return false;

        WirePacket sub{};
        sub.session_id = session_id;
        sub.sender_slot = sender_slot;
        sub.seq = seq;
        if (!decode_packet_body(sub_type, sub_flags, p + pos, sub_len, sub, input_size, classifier)) {
            return false;
        }
        decoded[count++] = sub;
        pos += sub_len;
    }
    if (count == 0u || pos != body) return false;
    if (out != nullptr) {
        if (count > max_out) return false;
        for (size_t i = 0; i < count; ++i) {
            out[i] = decoded[i];
        }
    }
    out_count = count;
    return true;
}

} // namespace

uint8_t encode_fps_hint(double fps) noexcept {
    if (!std::isfinite(fps) || fps <= 0.0 || fps >= 58.0) return 0u;
    if (fps >= 55.0) return 1u;
    if (fps >= 51.0) return 2u;
    if (fps >= 47.0) return 3u;
    if (fps >= 43.0) return 4u;
    if (fps >= 39.0) return 5u;
    if (fps >= 35.0) return 6u;
    return 7u;
}

double decode_fps_hint(uint8_t hint) noexcept {
    static constexpr double kTable[8] = {0.0, 56.5, 53.0, 49.0, 45.0, 41.0, 37.0, 30.0};
    return kTable[hint & 0x07u];
}

int compute_quality_debt(double speed_ratio, double avg_ping_ms, bool lenient) noexcept {
    const double m = lenient ? 1.15 : 1.0;
    const int speed = speed_ratio >= 1.0 + 0.75 * m ? 15 :
                      speed_ratio >= 1.0 + 0.50 * m ? 8 :
                      speed_ratio >= 1.0 + 0.10 * m ? 4 : -1;
    const int ping = avg_ping_ms >= kQualityPingSevereMs * m ? 15 :
                     avg_ping_ms >= kQualityPingBadMs * m    ? 8 :
                     avg_ping_ms >= kQualityPingMildMs * m   ? 4 : -1;
    return std::max(speed, ping);
}

QualityCause classify_interval_cause(double speed_ratio, double avg_ping_ms, bool lenient,
                                     bool own_behind, bool peer_behind) noexcept {
    const int speed = compute_quality_debt(speed_ratio, 0.0, lenient);
    const int ping = compute_quality_debt(1.0, avg_ping_ms, lenient);
    if (ping >= speed) return QualityCause::kLink;
    if (own_behind) return QualityCause::kOwnPc;
    return peer_behind ? QualityCause::kPeerPc : QualityCause::kLink;
}

QualityCause dominant_quality_cause(const std::array<int, 3>& cause_debt) noexcept {
    const int link = cause_debt[static_cast<size_t>(QualityCause::kLink)];
    const int own = cause_debt[static_cast<size_t>(QualityCause::kOwnPc)];
    const int peer = cause_debt[static_cast<size_t>(QualityCause::kPeerPc)];
    if (own > link && own > peer) return QualityCause::kOwnPc;
    if (peer > link && peer > own) return QualityCause::kPeerPc;
    return QualityCause::kLink;
}

int compute_delay_for_profile(DelayProfile profile, float rtt_ms, float jitter_ms, int fixed_delay) noexcept {
    if (profile == DelayProfile::kFixed) {
        return std::clamp(fixed_delay, 0, kMaxLocalDelay);
    }
    const float rtt = (std::isfinite(rtt_ms) && rtt_ms > 0.0f) ? rtt_ms : 0.0f;
    const float jit = (std::isfinite(jitter_ms) && jitter_ms > 0.0f) ? jitter_ms : 0.0f;
    // Effective in-game round-trip includes 1 nominal NTSC frame of game-loop ping overhead
    // plus 3x jitter margin (matching BrawlOnline GameRoundTrip thresholds).
    const float eff_rtt = rtt + 3.0f * jit + 16.683333f;

    int normal = 4;
    if (rtt <= 30.0f && jit <= 3.0f) {
        normal = 0;
    } else if (eff_rtt < 90.0f) {
        normal = 1;
    } else if (eff_rtt < 140.0f) {
        normal = 2;
    } else if (eff_rtt < 190.0f) {
        normal = 3;
    } else {
        normal = 4;
    }

    switch (profile) {
    case DelayProfile::kAggressive:
        return std::max(0, normal - 1);
    case DelayProfile::kNormal:
        return normal;
    case DelayProfile::kSmooth:
        return std::min(6, normal + 1);
    case DelayProfile::kFixed:
    default:
        return std::clamp(fixed_delay, 0, kMaxLocalDelay);
    }
}

bool parse_delay_profile(std::string_view raw, DelayProfile& out) noexcept {
    size_t start = 0u;
    size_t end = raw.size();
    while (start < end && std::isspace(static_cast<unsigned char>(raw[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1u]))) --end;
    if (start >= end) return false;
    const size_t len = end - start;
    if (len > 32u) return false;
    char buf[33]{};
    for (size_t i = 0u; i < len; ++i) {
        buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(raw[start + i])));
    }
    const std::string_view token(buf, len);
    if (token == "fixed" || token == "manual") {
        out = DelayProfile::kFixed;
        return true;
    }
    if (token == "aggressive" || token == "fast" || token == "low") {
        out = DelayProfile::kAggressive;
        return true;
    }
    if (token == "normal" || token == "auto" || token == "default" || token == "balanced") {
        out = DelayProfile::kNormal;
        return true;
    }
    if (token == "smooth" || token == "safe" || token == "stable") {
        out = DelayProfile::kSmooth;
        return true;
    }
    return false;
}

const char* delay_profile_name(DelayProfile profile) noexcept {
    switch (profile) {
    case DelayProfile::kFixed: return "fixed";
    case DelayProfile::kAggressive: return "aggressive";
    case DelayProfile::kNormal: return "normal";
    case DelayProfile::kSmooth: return "smooth";
    }
    return "normal";
}

uint32_t compute_crc32(const uint8_t* data, size_t len) noexcept {
    return wiiunet::crc32(data, len);
}

bool compress_input_blobs(std::span<const InputBlob> frames,
                          uint8_t input_size,
                          std::span<uint8_t> dst,
                          size_t& out_len) noexcept {
    out_len = 0u;
    const size_t count = frames.size();
    if (frames.data() == nullptr || dst.data() == nullptr || count == 0u || count > kMaxCompressedInputCount) {
        return false;
    }
    const size_t stride = input_wire_stride(input_size);
    const size_t raw_len = count * stride;
    uint8_t raw[kMaxCompressedInputCount * kMaxInputWireStride]{};
    for (size_t i = 0; i < count; ++i) {
        put_input_blob_buf(raw + i * stride, frames[i], input_size);
    }

    uint8_t delta[kMaxCompressedInputCount * kMaxInputWireStride]{};
    for (size_t i = 0; i < raw_len; ++i) {
        delta[i] = (i < stride) ? raw[i] : static_cast<uint8_t>(raw[i] ^ raw[i - stride]);
    }

    size_t written = 0u;
    size_t idx = 0u;
    while (idx < raw_len) {
        uint8_t run = 1u;
        const uint8_t val = delta[idx];
        while (run < 255u && idx + 1u < raw_len && delta[idx + 1u] == val) {
            ++run;
            ++idx;
        }
        if (written + 2u > dst.size()) return false;
        dst[written++] = run;
        dst[written++] = val;
        ++idx;
    }
    out_len = written;
    return true;
}

bool decompress_input_blobs(std::span<const uint8_t> data,
                            size_t expected_count,
                            uint8_t input_size,
                            std::span<InputBlob> out,
                            const InputClassifierVTable* classifier) noexcept {
    if (data.data() == nullptr || out.data() == nullptr || expected_count == 0u ||
        expected_count > kMaxCompressedInputCount || out.size() < expected_count) {
        return false;
    }
    const size_t stride = input_wire_stride(input_size);
    const size_t expected_raw = expected_count * stride;
    if (data.size() < 2u || (data.size() & 1u) != 0u || data.size() > expected_raw * 2u) return false;

    uint8_t raw[kMaxCompressedInputCount * kMaxInputWireStride]{};
    size_t written = 0u;
    for (size_t i = 0; i < data.size(); i += 2u) {
        const uint8_t run = data[i];
        const uint8_t val = data[i + 1u];
        if (run == 0u || static_cast<size_t>(run) > expected_raw - written) {
            return false;
        }
        std::memset(raw + written, val, run);
        written += run;
    }
    if (written != expected_raw) return false;

    for (size_t i = stride; i < expected_raw; ++i) {
        raw[i] = static_cast<uint8_t>(raw[i] ^ raw[i - stride]);
    }
    for (size_t i = 0; i < expected_count; ++i) {
        out[i] = get_input_blob(raw + i * stride, input_size, classifier);
    }
    return true;
}

bool encode_wire_packet(const WirePacket& pkt,
                        std::span<uint8_t> dst,
                        size_t& out_len,
                        uint8_t input_size) noexcept {
    out_len = 0u;
    if (dst.data() == nullptr || dst.size() < kWireHeaderBytes + kWireCrcBytes) return false;
    if (pkt.sender_slot >= kMaxPlayers) return false;
    if (pkt.type == PacketType::kBundle) return false;

    const size_t eff_cap = std::min(dst.size(), kMaxDatagramBytes);
    const size_t max_body = eff_cap - kWireHeaderBytes - kWireCrcBytes;
    uint8_t flags = pack_header_flags(pkt);
    size_t body_len = 0u;
    if (!encode_packet_body_buf(pkt, dst.data() + kWireHeaderBytes, max_body, body_len, flags, input_size)) {
        return false;
    }

    const size_t payload_end = kWireHeaderBytes + body_len;
    if (payload_end + kWireCrcBytes > eff_cap) return false;

    wire::write_u32_be(dst.data() + 0u, kPacketMagic);
    dst[4] = kProtocolVersion;
    dst[5] = static_cast<uint8_t>(pkt.type);
    dst[6] = pkt.sender_slot;
    dst[7] = flags;
    wire::write_u32_be(dst.data() + 8u, pkt.session_id);
    wire::write_u32_be(dst.data() + 12u, pkt.seq);

    const uint32_t crc = compute_crc32(dst.data(), payload_end);
    wire::write_u32_be(dst.data() + payload_end, crc);
    out_len = payload_end + kWireCrcBytes;
    return true;
}

bool decode_wire_packet(std::span<const uint8_t> data,
                        WirePacket& out,
                        uint8_t input_size,
                        const InputClassifierVTable* classifier) noexcept {
    if (data.data() == nullptr || data.size() < kWireHeaderBytes + kWireCrcBytes ||
        data.size() > kMaxDatagramBytes) {
        return false;
    }
    const size_t payload_end = data.size() - kWireCrcBytes;
    const uint32_t expected_crc = get_u32(data.data() + payload_end);
    if (compute_crc32(data.data(), payload_end) != expected_crc) return false;

    if (get_u32(data.data()) != kPacketMagic) return false;
    if (data[4] != kProtocolVersion) return false;

    out = WirePacket{};
    const PacketType type = static_cast<PacketType>(data[5]);
    out.sender_slot = data[6];
    if (out.sender_slot >= kMaxPlayers) return false;
    const uint8_t flags = data[7];
    out.session_id = get_u32(data.data() + 8);
    out.seq = get_u32(data.data() + 12);

    const uint8_t* p = data.data() + kWireHeaderBytes;
    const size_t body = payload_end - kWireHeaderBytes;
    if (type == PacketType::kBundle) {
        out.type = type;
        unpack_header_flags(flags, out);
        size_t unused_cnt = 0u;
        return decode_bundle_entries_buf(out.session_id, out.sender_slot, out.seq, p, body,
                                         nullptr, 0u, unused_cnt, input_size, classifier);
    }
    return decode_packet_body(type, flags, p, body, out, input_size, classifier);
}

bool encode_wire_bundle(uint32_t session_id,
                        uint8_t sender_slot,
                        uint32_t seq,
                        std::span<const WirePacket> pkts,
                        std::span<uint8_t> dst,
                        size_t& out_len,
                        uint8_t input_size) noexcept {
    out_len = 0u;
    if (pkts.data() == nullptr || dst.data() == nullptr || sender_slot >= kMaxPlayers ||
        pkts.empty() || pkts.size() > kMaxBundledMessages) {
        return false;
    }
    const size_t eff_cap = std::min(dst.size(), kMaxDatagramBytes);
    if (eff_cap < kWireHeaderBytes + kWireCrcBytes) return false;

    wire::WireWriter w(dst.data(), eff_cap - kWireCrcBytes);
    if (!w.write_u32_be(kPacketMagic) || !w.write_u8(kProtocolVersion) ||
        !w.write_u8(static_cast<uint8_t>(PacketType::kBundle)) || !w.write_u8(sender_slot) ||
        !w.write_u8(0u) || !w.write_u32_be(session_id) || !w.write_u32_be(seq)) {
        return false;
    }

    std::array<uint8_t, kMaxDatagramBytes> sub_body{};
    for (size_t i = 0; i < pkts.size(); ++i) {
        if (pkts[i].type == PacketType::kBundle) return false;
        uint8_t sub_flags = pack_header_flags(pkts[i]);
        size_t sub_len = 0u;
        if (!encode_packet_body_buf(pkts[i], sub_body.data(), sub_body.size(), sub_len, sub_flags, input_size)) {
            return false;
        }
        if (sub_len == 0u || sub_len > 0xFFFFu) return false;
        if (!w.has(kBundleSubHeaderBytes + sub_len)) return false;
        w.write_u8(static_cast<uint8_t>(pkts[i].type));
        w.write_u8(sub_flags);
        w.write_u16_be(static_cast<uint16_t>(sub_len));
        w.write_bytes(sub_body.data(), sub_len);
    }

    const size_t payload_end = w.pos();
    const uint32_t crc = compute_crc32(dst.data(), payload_end);
    wire::write_u32_be(dst.data() + payload_end, crc);
    out_len = payload_end + kWireCrcBytes;
    return true;
}

bool decode_wire_bundle(std::span<const uint8_t> data,
                        std::span<WirePacket> out,
                        size_t& out_count,
                        uint8_t input_size,
                        const InputClassifierVTable* classifier) noexcept {
    out_count = 0u;
    if (data.data() == nullptr || data.size() < kWireHeaderBytes + kWireCrcBytes ||
        data.size() > kMaxDatagramBytes) {
        return false;
    }
    const size_t payload_end = data.size() - kWireCrcBytes;
    const uint32_t expected_crc = get_u32(data.data() + payload_end);
    if (compute_crc32(data.data(), payload_end) != expected_crc) return false;
    if (get_u32(data.data()) != kPacketMagic || data[4] != kProtocolVersion) return false;
    if (static_cast<PacketType>(data[5]) != PacketType::kBundle) return false;
    const uint8_t sender_slot = data[6];
    if (sender_slot >= kMaxPlayers) return false;
    const uint32_t session_id = get_u32(data.data() + 8);
    const uint32_t seq = get_u32(data.data() + 12);
    const uint8_t* p = data.data() + kWireHeaderBytes;
    const size_t body = payload_end - kWireHeaderBytes;
    return decode_bundle_entries_buf(session_id, sender_slot, seq, p, body,
                                     out.data(), out.size(), out_count, input_size, classifier);
}

RollbackSession::RollbackSession(const SessionConfig& cfg)
    : storage_(std::make_unique<Storage>()) {
    reset(cfg);
}

void RollbackSession::reset(const SessionConfig& cfg) noexcept {
    cfg_ = cfg;
    cfg_.num_players = std::clamp(cfg_.num_players, 2, kMaxPlayers);
    cfg_.local_slot = std::clamp(cfg_.local_slot, 0, cfg_.num_players - 1);
    cfg_.local_delay = std::clamp(cfg_.local_delay, 0, kMaxLocalDelay);
    cfg_.max_rollback = std::clamp(cfg_.max_rollback, 1, kMaxRollbackFrames);
    cfg_.desync_check_interval = std::max(1, cfg_.desync_check_interval);
    cfg_.input_size = sanitize_input_size(cfg_.input_size);
    if (cfg_.classifier && cfg_.classifier->input_size > 0u && cfg_.classifier->input_size <= kMaxInputBytes) {
        cfg_.input_size = cfg_.classifier->input_size;
    }

    current_frame_ = 0;
    last_local_submitted_frame_ = -1;
    last_frame_step_us_ = 0;
    last_tick_network_us_ = 0;
    last_step_stalled_ = false;
    last_hard_sync_frame_ = -1;
    last_discrete_eval_frame_ = 120;
    last_discrete_catchup_frame_ = -100;
    discrete_catchup_remaining_ = 0;
    tx_seq_ = 0;
    storage_->outbox_ring.clear();
    desync_ = {};

    following_peer_ = false;
    follow_speed_ = 1.0;
    follow_prev_gap_ = 0.0;
    follow_prev_frame_ = -1;
    last_follow_check_frame_ = -1;
    follow_prev_own_late_ = 0;
    follow_prev_stalls_ = 0;
    follow_prev_us_ = 0;
    follow_engage_count_ = 0;
    follow_release_count_ = 0;
    peer_fps_ = 0.0;
    local_estimated_fps_ = 0.0;
    own_late_frames_ = 0;
    followed_frames_ = 0;
    local_behind_ = false;
    local_behind_intervals_ = 0;
    local_behind_override_active_ = false;
    local_fps_hint_ = 0;
    storage_->local_timing_window = {};
    storage_->local_timing_window_count = 0u;
    storage_->local_timing_window_cursor = 0u;
    quality_debt_ = 0;
    quality_cause_debt_.fill(0);

    total_rollbacks_ = 0;
    max_rollback_depth_ = 0;
    total_resim_frames_ = 0;
    total_stalls_ = 0;
    dropped_malformed_packets_ = 0;
    late_inputs_accepted_ = 0;
    final_resim_draws_skipped_ = 0;
    compressed_input_packets_tx_ = 0;
    compressed_input_bytes_saved_ = 0;
    bundled_datagrams_tx_ = 0;
    bundled_messages_tx_ = 0;
    broadcast_packets_tx_ = 0;
    early_piggyback_packets_tx_ = 0;
    early_piggyback_packets_rx_ = 0;
    early_piggyback_frames_confirmed_ = 0;
    early_piggyback_acks_advanced_ = 0;
    early_piggyback_bytes_tx_ = 0;

    for (auto& c : storage_->local_checksums) c = {};

    uint8_t default_caps = 0u;
    if (cfg_.enable_input_compression) default_caps |= kWireFlagCapXorRle;
    if (cfg_.enable_packet_bundling) default_caps |= kWireFlagCapBundle;
    if (cfg_.enable_early_piggyback) default_caps |= kWireFlagCapEarlyPiggyback;

    for (int i = 0; i < kMaxPlayers; ++i) {
        PeerState& p = storage_->peers[static_cast<size_t>(i)];
        p = PeerState{};
        p.active = (i < cfg_.num_players);
        p.is_local = (i == cfg_.local_slot);
        p.early_judge.configure(cfg_.input_size, cfg_.classifier);
        if (p.active && !p.is_local) {
            p.capabilities = default_caps;
        }
    }

    // Seed initial delay frames [0 .. local_delay - 1] with neutral input for local player.
    PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    for (int f = 0; f < cfg_.local_delay; ++f) {
        store_confirmed_input(local, f, neutral_input());
        last_local_submitted_frame_ = f;
    }
}

bool RollbackSession::set_local_delay_before_start(int delay) noexcept {
    if (current_frame_ > 0 || last_local_submitted_frame_ >= cfg_.local_delay) {
        return false;
    }
    const int clamped = std::clamp(delay, 0, kMaxLocalDelay);
    if (clamped == cfg_.local_delay) {
        return true;
    }
    cfg_.local_delay = clamped;
    PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    for (auto& slot : local.confirmed) {
        slot = InputSlot{};
    }
    local.last_confirmed_frame = -1;
    last_local_submitted_frame_ = -1;
    for (int f = 0; f < cfg_.local_delay; ++f) {
        store_confirmed_input(local, f, neutral_input());
        last_local_submitted_frame_ = f;
    }
    return true;
}

bool RollbackSession::set_local_delay(int delay) noexcept {
    const int clamped = std::clamp(delay, 0, kMaxLocalDelay);
    if (clamped == cfg_.local_delay) {
        return true;
    }
    if (current_frame_ == 0 && last_local_submitted_frame_ < cfg_.local_delay) {
        return set_local_delay_before_start(clamped);
    }
    // Mid-match live local delay switching (BrawlOnline Gekko::InputBuffer::SetDelay parity):
    // Never overwrite committed local frames <= last_local_submitted_frame_ (peers may already
    // hold them). On delay increase, the next submit_local_input() deterministically repeats
    // local.confirmed[last_local_submitted_frame_] across intermediate gap frames and places
    // fresh live input at current_frame_ + new_delay; on delay decrease, committed future frames
    // drain cleanly until current_frame_ + new_delay > last_local_submitted_frame_.
    const int prev_delay = cfg_.local_delay;
    cfg_.local_delay = clamped;
    const float delta_f = static_cast<float>(clamped - prev_delay);
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        if (p.has_local_adv) {
            p.last_local_adv += delta_f;
        }
    }
    return true;
}

void RollbackSession::set_peer_capabilities(int slot, uint8_t caps) noexcept {
    if (slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot) return;
    storage_->peers[static_cast<size_t>(slot)].capabilities = static_cast<uint8_t>(caps & kWireCapAll);
}

void RollbackSession::set_all_peer_capabilities(uint8_t caps) noexcept {
    const uint8_t masked = static_cast<uint8_t>(caps & kWireCapAll);
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        storage_->peers[static_cast<size_t>(i)].capabilities = masked;
    }
}

uint8_t RollbackSession::negotiated_capabilities() const noexcept {
    uint8_t common = kWireCapAll;
    bool any = false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        common &= p.capabilities;
        any = true;
    }
    return any ? common : 0u;
}

void RollbackSession::note_local_frame_timing(bool own_late_without_rollback, uint64_t /*now_us*/) noexcept {
    if (own_late_without_rollback) {
        ++own_late_frames_;
    }
}

void RollbackSession::set_local_behind_override(bool behind, double local_fps) noexcept {
    local_behind_override_active_ = true;
    local_behind_ = behind;
    local_behind_intervals_ = behind ? kLocalBehindEngageIntervals : 0;
    local_fps_hint_ = behind ? encode_fps_hint(local_fps) : 0u;
}

uint8_t RollbackSession::local_status_flags() const noexcept {
    uint8_t flags = kWireFlagPeerBehindKnown;
    if (local_behind_) {
        flags |= kWireFlagPeerBehind;
        flags |= static_cast<uint8_t>((local_fps_hint_ & 0x07u) << kWireFpsHintShift);
    }
    return flags;
}

bool RollbackSession::peer_supports_compression(int slot) const noexcept {
    if (slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot) return false;
    return cfg_.enable_input_compression ||
           (storage_->peers[static_cast<size_t>(slot)].capabilities & kWireFlagCapXorRle) != 0u;
}

bool RollbackSession::peer_supports_bundling(int slot) const noexcept {
    if (slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot) return false;
    return cfg_.enable_packet_bundling ||
           (storage_->peers[static_cast<size_t>(slot)].capabilities & kWireFlagCapBundle) != 0u;
}

bool RollbackSession::peer_supports_early_piggyback(int slot) const noexcept {
    if (slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot) return false;
    return cfg_.enable_early_piggyback ||
           (storage_->peers[static_cast<size_t>(slot)].capabilities & kWireFlagCapEarlyPiggyback) != 0u;
}

bool RollbackSession::any_peer_behind() const noexcept {
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        if (p.behind_known && p.behind) return true;
    }
    return false;
}

bool RollbackSession::any_peer_disconnected() const noexcept {
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (p.active && p.disconnected) return true;
    }
    return false;
}

QualityCause RollbackSession::quality_cause() const noexcept {
    return dominant_quality_cause(quality_cause_debt_);
}

double RollbackSession::follow_target_gap() const noexcept {
    double worst_one_way_frames = -1.0;
    const double frame_ms =
        ((cfg_.nominal_frame_period_us == 16683u || cfg_.nominal_frame_period_us == 0u)
             ? kNtscFramePeriodUs
             : static_cast<double>(cfg_.nominal_frame_period_us)) /
        1000.0;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected || p.rtt_ms <= 0.0f) continue;
        const double owf = (static_cast<double>(p.rtt_ms) * 0.5 + static_cast<double>(p.jitter_ms)) / frame_ms;
        if (owf > worst_one_way_frames) worst_one_way_frames = owf;
    }
    if (worst_one_way_frames < 0.0) return 1.0;
    return std::clamp(worst_one_way_frames - static_cast<double>(cfg_.local_delay),
                      kFollowTargetMin, kFollowTargetMax);
}

void RollbackSession::update_peer_follow(uint64_t now_us) noexcept {
    if (current_frame_ <= 0) return;
    const bool frame_tick =
        (current_frame_ >= kPeerFollowIntervalFrames) &&
        ((last_follow_check_frame_ < 0 && (current_frame_ % kPeerFollowIntervalFrames) == 0) ||
         (last_follow_check_frame_ >= 0 && (current_frame_ - last_follow_check_frame_) >= kPeerFollowIntervalFrames));
    const bool wall_tick =
        (follow_prev_us_ > 0 && now_us >= follow_prev_us_ + kPeerFollowIntervalUs &&
         current_frame_ > kPeerFollowStartAfterFrame);
    if (!frame_tick && !wall_tick) {
        return;
    }
    last_follow_check_frame_ = current_frame_;

    const double nominal_period_us =
        (cfg_.nominal_frame_period_us == 16683u || cfg_.nominal_frame_period_us == 0u)
            ? kNtscFramePeriodUs
            : static_cast<double>(cfg_.nominal_frame_period_us);
    const double nominal_fps = 1e6 / nominal_period_us;

    const double gap = static_cast<double>(frames_ahead());
    const double change = gap - follow_prev_gap_;
    const bool had_prev_frame = (follow_prev_frame_ >= 0);
    const double frames = had_prev_frame ? static_cast<double>(current_frame_ - follow_prev_frame_) : 0.0;
    const double own_late = static_cast<double>(own_late_frames_ - follow_prev_own_late_);
    const uint64_t stalls_delta = total_stalls_ - follow_prev_stalls_;
    const double dt_s =
        (follow_prev_us_ > 0 && now_us > follow_prev_us_) ? static_cast<double>(now_us - follow_prev_us_) / 1e6 : 0.0;

    if (dt_s > 0.0 && !local_behind_override_active_ && frames > 0.0 && current_frame_ >= 60) {
        const double local_fps = frames / dt_s;
        local_estimated_fps_ = local_fps;

        // Record interval timing in a bounded 4-interval (~1.0 s) rolling window so
        // intermittent slow PCs (20-45% hitched frames, 50-58 FPS) are detected smoothly
        // without triggering on network stalls or isolated 1-interval (<=15f) VFX dips:
        // - Fast path (2 consecutive intervals = 500 ms): strict >50% own_late + < nominal - 1.5 FPS.
        //   By pigeonhole principle, a <=15-frame VFX dip splitting across a 250 ms boundary
        //   (e.g. 8+7 frames) cannot exceed 50% in both halves.
        // - Intermittent path (3 of 4 intervals = 750 ms): >= 2 own_late frames with either
        //   >= 20% own_late or < nominal - 2.5 FPS across >= 3 intervals in the 4-interval
        //   rolling window with win_fps < nominal - 1.75 and 0 stalls. A single 15-frame VFX
        //   dip can touch at most 2 intervals, never 3.
        const bool strict_local_behind =
            (own_late * 2.0 > frames) && (local_fps < (nominal_fps - 1.5));
        const bool intermittent_interval_slow =
            (stalls_delta == 0u) &&
            (local_fps < (nominal_fps - 1.5)) &&
            (own_late >= 2.0) &&
            ((own_late * 5.0 >= frames) || (local_fps < (nominal_fps - 2.5)));

        auto& wslot = storage_->local_timing_window[storage_->local_timing_window_cursor];
        wslot.frames = frames;
        wslot.own_late = own_late;
        wslot.dt_s = dt_s;
        wslot.had_stall = (stalls_delta > 0u);
        wslot.interval_slow = strict_local_behind || intermittent_interval_slow;
        storage_->local_timing_window_cursor =
            (storage_->local_timing_window_cursor + 1u) % kLocalTimingWindowSize;
        if (storage_->local_timing_window_count < kLocalTimingWindowSize) {
            ++storage_->local_timing_window_count;
        }

        double win_frames = 0.0;
        double win_own_late = 0.0;
        double win_dt_s = 0.0;
        int win_late_intervals = 0;
        bool win_any_stall = false;
        for (size_t wi = 0u; wi < storage_->local_timing_window_count; ++wi) {
            const auto& ws = storage_->local_timing_window[wi];
            win_frames += ws.frames;
            win_own_late += ws.own_late;
            win_dt_s += ws.dt_s;
            if (ws.had_stall) win_any_stall = true;
            if (ws.interval_slow) ++win_late_intervals;
        }
        const double win_fps = (win_dt_s > 0.0) ? (win_frames / win_dt_s) : local_fps;

        const bool rolling_intermittent_behind =
            !win_any_stall &&
            (storage_->local_timing_window_count >= 3u) &&
            (win_late_intervals >= 3) &&
            (win_own_late >= 6.0) &&
            (win_fps < (nominal_fps - 1.75));

        if (rolling_intermittent_behind) {
            local_behind_intervals_ = kLocalBehindMaxIntervals;
        } else if (strict_local_behind || (local_behind_ && intermittent_interval_slow)) {
            if (local_behind_intervals_ < kLocalBehindMaxIntervals) {
                ++local_behind_intervals_;
            }
        } else if (local_behind_intervals_ > 0) {
            // Symmetric -1 decay instead of instant zeroing: isolated 250 ms VFX dips
            // (0 -> 1 -> 0) never engage, while a latched slow PC (3 -> 2) rides out a
            // brief lull without flickering behind=0 and releases cleanly on recovery.
            --local_behind_intervals_;
        }
        local_behind_ = (local_behind_intervals_ >= kLocalBehindEngageIntervals);
        const double report_fps =
            (local_behind_ && storage_->local_timing_window_count >= 2u && win_dt_s > 0.0)
                ? std::min(win_fps, nominal_fps)
                : local_fps;
        if (local_behind_) {
            local_estimated_fps_ = report_fps;
        }
        local_fps_hint_ = local_behind_ ? encode_fps_hint(report_fps) : 0u;
    }

    const double target = follow_target_gap();

    // Measure actual confirmed-frame progress per remote peer over this interval (immune to AdvantageWindow clamp).
    double min_behind_peer_fps = std::numeric_limits<double>::infinity();
    double min_behind_peer_ema = std::numeric_limits<double>::infinity();
    double min_hint_fps = std::numeric_limits<double>::infinity();
    double worst_ping_ms = 0.0;
    bool any_inferred_behind = false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        if (p.rtt_ms > worst_ping_ms) worst_ping_ms = static_cast<double>(p.rtt_ms);
        const bool have_dt_progress =
            (dt_s > 0.05 && p.follow_prev_confirmed >= 0 && p.last_confirmed_frame >= p.follow_prev_confirmed);
        const double pfps = have_dt_progress
                                ? (static_cast<double>(p.last_confirmed_frame - p.follow_prev_confirmed) / dt_s)
                                : 0.0;
        if (have_dt_progress && pfps > 0.0) {
            p.observed_fps_ema = (p.observed_fps_ema > 0.0) ? (p.observed_fps_ema * 0.65 + pfps * 0.35) : pfps;
        }
        if (have_dt_progress && p.behind_known && p.behind && pfps > 0.0) {
            min_behind_peer_fps = std::min(min_behind_peer_fps, pfps);
        }
        if (p.behind_known && p.behind && p.observed_fps_ema > 0.0) {
            min_behind_peer_ema = std::min(min_behind_peer_ema, p.observed_fps_ema);
        }
        if (p.behind_known && p.behind && p.fps_hint > 0u) {
            const double hfps = decode_fps_hint(p.fps_hint);
            if (hfps > 0.0) min_hint_fps = std::min(min_hint_fps, hfps);
        }

        // Slow-peer fallback detector:
        // - Legacy peers (!p.behind_known): requires fresh non-blackout RX, steady confirmed
        //   delivery 15..nominal-2.5 FPS, healthy local PC, and persistent positive lead for
        //   >= 6 intervals (~1.5 s).
        // - Non-reporting modern peers (p.behind_known && !p.behind): additionally requires
        //   >= 8 intervals (~2.0 s), rollback-wall proximity/pressure, and conservation-of-frames
        //   verification (RTT growth + jitter adjusted cumulative FPS over >= 1.8 s still <=
        //   nominal - 2.5 FPS), preserving 100% immunity to WAN jitter, packet loss, lag spikes,
        //   and sustained bufferbloat ramps.
        if (local_behind_ || (p.behind_known && p.behind)) {
            p.inferred_slow_intervals = 0u;
            p.inferred_behind = false;
            p.inferred_anchor_us = 0u;
            p.inferred_anchor_confirmed = -1;
            p.inferred_anchor_rtt_ms = 0.0f;
        } else if (current_frame_ >= 60 && dt_s >= 0.15 && dt_s <= 1.0) {
            const bool rx_live =
                (p.last_rx_us != 0u && now_us >= p.last_rx_us && (now_us - p.last_rx_us) <= 100'000ull);
            const bool advancing =
                (p.follow_prev_confirmed >= 0 && p.last_confirmed_frame > p.follow_prev_confirmed);
            const int32_t wall_gap = current_frame_ - p.last_confirmed_frame;
            // When RTT-compensated advantage is available, use it strictly so a high-RTT fast peer
            // (wall_gap >= 5 from RTT/2 alone) never falsely trips inferred_behind; fall back to
            // wall_gap only when no remote advantage sample has arrived yet.
            const bool ahead_of_peer =
                (p.advantage.count > 0)
                    ? (p.advantage.average() > static_cast<float>(target + kFollowEngage))
                    : (wall_gap >= std::max<int32_t>(3, cfg_.max_rollback - 3));
            const bool ema_healthy = (p.observed_fps_ema <= 0.0) || (p.observed_fps_ema >= (nominal_fps - 2.0));
            const bool peer_caught_up_or_ahead =
                (p.advantage.count > 0) && (p.advantage.average() < -0.5f);
            const bool peer_far_ahead =
                (p.advantage.count > 0) && (p.advantage.average() < -2.0f);
            const bool peer_recovering =
                (pfps >= (nominal_fps - 2.0) && (ema_healthy || (p.inferred_behind && peer_caught_up_or_ahead))) ||
                (p.inferred_behind && peer_far_ahead) ||
                (!following_peer_ && p.advantage.count > 0 && p.advantage.average() < -0.5f);
            const bool steady_slow = rx_live && advancing && pfps >= 15.0 && pfps <= (nominal_fps - 2.5);
            const bool ema_still_slow =
                rx_live && advancing && p.observed_fps_ema >= 15.0 && p.observed_fps_ema <= (nominal_fps - 2.5);
            const uint8_t required_intervals = p.behind_known ? 8u : 6u;
            const uint8_t max_intervals = p.behind_known ? 10u : 8u;
            if (peer_recovering) {
                p.observed_fps_ema = (p.observed_fps_ema > 0.0) ? (p.observed_fps_ema * 0.5 + pfps * 0.5) : pfps;
                p.inferred_slow_intervals = 0u;
                p.inferred_behind = false;
                p.inferred_anchor_us = 0u;
                p.inferred_anchor_confirmed = -1;
                p.inferred_anchor_rtt_ms = 0.0f;
            } else if ((steady_slow || (p.inferred_slow_intervals > 0u && ema_still_slow)) &&
                       (ahead_of_peer || p.inferred_behind)) {
                if (steady_slow) {
                    p.observed_fps_ema = (p.observed_fps_ema > 0.0) ? (p.observed_fps_ema * 0.65 + pfps * 0.35) : pfps;
                }
                if (p.inferred_slow_intervals == 0u) {
                    p.inferred_anchor_us = follow_prev_us_;
                    p.inferred_anchor_confirmed = p.follow_prev_confirmed;
                    p.inferred_anchor_rtt_ms = (p.rtt_ms > 0.0f) ? p.rtt_ms : p.last_rtt_ms;
                }
                if (steady_slow && p.inferred_slow_intervals < max_intervals) {
                    ++p.inferred_slow_intervals;
                }
                if (!p.inferred_behind && p.inferred_slow_intervals >= required_intervals) {
                    if (!p.behind_known) {
                        p.inferred_behind = true;
                    } else {
                        const double span_s =
                            (p.inferred_anchor_us > 0u && now_us > p.inferred_anchor_us)
                                ? (static_cast<double>(now_us - p.inferred_anchor_us) / 1e6)
                                : 0.0;
                        const double span_frames =
                            (p.inferred_anchor_confirmed >= 0 &&
                             p.last_confirmed_frame >= p.inferred_anchor_confirmed)
                                ? static_cast<double>(p.last_confirmed_frame - p.inferred_anchor_confirmed)
                                : 0.0;
                        const double cur_rtt_ms = static_cast<double>(std::max(p.rtt_ms, p.last_rtt_ms));
                        const double rtt_growth_ms =
                            (p.inferred_anchor_rtt_ms > 0.0f &&
                             cur_rtt_ms > static_cast<double>(p.inferred_anchor_rtt_ms))
                                ? (cur_rtt_ms - static_cast<double>(p.inferred_anchor_rtt_ms))
                                : 0.0;
                        const double jitter_allowance_ms = static_cast<double>(std::max(0.0f, p.jitter_ms));
                        const double frame_ms = nominal_period_us / 1000.0;
                        const double network_buffered_frames = (rtt_growth_ms + jitter_allowance_ms) / frame_ms;
                        const double rtt_corrected_fps =
                            (span_s >= 1.8) ? ((span_frames + network_buffered_frames) / span_s) : nominal_fps;
                        const bool near_wall =
                            (p.wall_pressure_frames >= 30u) || last_step_stalled_ ||
                            (wall_gap >= std::max<int32_t>(3, cfg_.max_rollback - 3));
                        if (span_s >= 1.8 &&
                            rtt_corrected_fps <= (nominal_fps - 2.5) &&
                            p.observed_fps_ema > 0.0 &&
                            p.observed_fps_ema <= (nominal_fps - 2.5) &&
                            near_wall) {
                            p.inferred_behind = true;
                        }
                    }
                }
            } else if (!rx_live || !advancing) {
                if (!p.inferred_behind) {
                    p.inferred_slow_intervals = 0u;
                    p.inferred_anchor_us = 0u;
                    p.inferred_anchor_confirmed = -1;
                    p.inferred_anchor_rtt_ms = 0.0f;
                } else if (p.inferred_slow_intervals > 0u) {
                    --p.inferred_slow_intervals;
                    if (p.inferred_slow_intervals == 0u) {
                        p.inferred_behind = false;
                        p.inferred_anchor_us = 0u;
                        p.inferred_anchor_confirmed = -1;
                        p.inferred_anchor_rtt_ms = 0.0f;
                    }
                }
            } else if (!ahead_of_peer && !p.inferred_behind) {
                p.inferred_slow_intervals = 0u;
                p.inferred_anchor_us = 0u;
                p.inferred_anchor_confirmed = -1;
                p.inferred_anchor_rtt_ms = 0.0f;
            }
        }

        if (p.inferred_behind) {
            any_inferred_behind = true;
            if (have_dt_progress && pfps > 0.0) {
                min_behind_peer_fps = std::min(min_behind_peer_fps, pfps);
            } else if (p.observed_fps_ema > 0.0) {
                min_behind_peer_fps = std::min(min_behind_peer_fps, p.observed_fps_ema);
            }
            if (p.observed_fps_ema > 0.0) {
                min_behind_peer_ema = std::min(min_behind_peer_ema, p.observed_fps_ema);
            }
        }
        p.follow_prev_confirmed = p.last_confirmed_frame;
    }

    follow_prev_gap_ = gap;
    follow_prev_frame_ = current_frame_;
    follow_prev_own_late_ = own_late_frames_;
    follow_prev_stalls_ = total_stalls_;
    follow_prev_us_ = now_us;

    if (dt_s <= 0.0) {
        return;
    }

    if (current_frame_ < kPeerFollowStartAfterFrame) {
        return;
    }

    const bool peer_behind = any_peer_behind();
    const bool effective_peer_behind = peer_behind || any_inferred_behind;

    // Update OwnPc / PeerPc / Link quality attribution debt (including total stalls where frames == 0).
    if (had_prev_frame) {
        const bool lenient = (current_frame_ >= kQualityLenientAfterFrames);
        double speed_ratio = 1.0;
        if (frames > 0.0) {
            const double expected_dt_s = frames * (nominal_period_us / 1e6);
            speed_ratio = expected_dt_s > 0.0 ? (dt_s / expected_dt_s) : 1.0;
        } else {
            // Stalled at the rollback wall over dt_s: accrue severe stall debt instead of skipping.
            speed_ratio = std::max(2.5, dt_s / (nominal_period_us / 1e6));
        }
        const int delta_debt = compute_quality_debt(speed_ratio, worst_ping_ms, lenient);
        if (delta_debt > 0) {
            quality_debt_ += delta_debt;
            const QualityCause c = classify_interval_cause(speed_ratio, worst_ping_ms, lenient, local_behind_, effective_peer_behind);
            quality_cause_debt_[static_cast<size_t>(c)] += delta_debt;
        } else if (quality_debt_ > 0) {
            quality_debt_ = std::max(0, quality_debt_ + delta_debt);
            if (quality_debt_ == 0) {
                quality_cause_debt_.fill(0);
            }
        }
    }

    if (!cfg_.enable_time_sync || !cfg_.enable_peer_follow) {
        following_peer_ = false;
        follow_speed_ = 1.0;
        follow_engage_count_ = 0;
        follow_release_count_ = 0;
        return;
    }

    // Track actual slow-peer confirmed frame rate directly (without downward min-ratcheting)
    // and freeze during network blackouts (frames == 0 with no slow-peer progress).
    if (std::isfinite(min_behind_peer_fps) && min_behind_peer_fps > 0.0) {
        const double clamped_pfps = std::clamp(min_behind_peer_fps, nominal_fps * kFollowMinSpeed, nominal_fps);
        peer_fps_ = (peer_fps_ > 0.0) ? (peer_fps_ * 0.65 + clamped_pfps * 0.35) : clamped_pfps;
    } else if (frames > 0.0) {
        double est_fps = std::clamp((frames - change) / dt_s, nominal_fps * kFollowMinSpeed, nominal_fps);
        if (std::isfinite(min_hint_fps) && min_hint_fps > 0.0) {
            est_fps = std::min(est_fps, min_hint_fps);
        }
        peer_fps_ = (peer_fps_ > 0.0) ? (peer_fps_ * 0.65 + est_fps * 0.35) : est_fps;
    } else if (peer_fps_ <= 0.0 && std::isfinite(min_hint_fps) && min_hint_fps > 0.0) {
        peer_fps_ = min_hint_fps;
    }

    const double over = gap - target;
    const double effective_over =
        (last_step_stalled_ && effective_peer_behind) ? std::max(over, 2.0) : over;

    bool just_engaged = false;
    if (!following_peer_) {
        if (!effective_peer_behind || local_behind_) {
            follow_engage_count_ = 0;
            return;
        }
        if (effective_over <= kFollowEngage ||
            (!last_step_stalled_ && change < -kFollowClosing && effective_over <= kFollowEngage + 0.5)) {
            if (follow_engage_count_ > 0) --follow_engage_count_;
            return;
        }
        // Inferred peers already persisted for 6-8 intervals (~1.5-2.0 s);
        // explicit peer_behind requires kFollowEngageIntervals (~500 ms) persistence so
        // single-interval VFX/hitstun blips from a 60 FPS peer never trigger peer_follow.
        const int required_engage = any_inferred_behind ? 1 : kFollowEngageIntervals;
        if (follow_engage_count_ < required_engage) {
            ++follow_engage_count_;
        }
        if (follow_engage_count_ < required_engage) {
            return;
        }
        following_peer_ = true;
        follow_engage_count_ = 0;
        follow_release_count_ = 0;
        just_engaged = true;
        // Prefer smoothed EMA (and hint if lower) over noisy single-tick pfps on engage so
        // WAN jitter troughs do not undershoot peer_fps_ below the peer's true average rate.
        double init_fps = std::numeric_limits<double>::infinity();
        if (std::isfinite(min_behind_peer_ema) && min_behind_peer_ema > 0.0) {
            init_fps = min_behind_peer_ema;
        } else if (std::isfinite(min_behind_peer_fps) && min_behind_peer_fps > 0.0) {
            init_fps = min_behind_peer_fps;
        }
        if (std::isfinite(min_hint_fps) && min_hint_fps > 0.0) {
            init_fps = std::isfinite(init_fps) ? std::min(init_fps, min_hint_fps) : min_hint_fps;
        }
        if (std::isfinite(init_fps) && init_fps > 0.0) {
            peer_fps_ = std::clamp(init_fps, nominal_fps * kFollowMinSpeed, nominal_fps);
        }
        // Start smooth ramp from 1.0 (BrawlOnline GameplaySession.cpp:7616) rather than snapping
        // instantaneously to peer_fps / nominal_fps so engage is non-jarring and audio glides smoothly.
        follow_speed_ = 1.0;
        discrete_catchup_remaining_ = 0;
    }

    const double peer_speed =
        effective_peer_behind ? std::clamp(peer_fps_ / nominal_fps, kFollowMinSpeed, 1.0) : 1.0;

    if (frames <= 0.0 && last_step_stalled_ && effective_peer_behind && !just_engaged) {
        // Never freeze follow_speed_ ABOVE peer_speed during a rollback-wall stall against a
        // slow peer (that locks the fast peer into repeated wall slams), while clamping the
        // floor at peer_speed so a transient OS freeze / blackout never ratchets speed too low.
        if (follow_speed_ <= peer_speed + 0.01) {
            return;
        }
        follow_speed_ = std::clamp(
            std::max(peer_speed, follow_speed_ - kFollowWallDownStep),
            kFollowMinSpeed, 1.0);
        return;
    }

    // Critically damped BrawlOnline-parity proportional controller (FOLLOW_CLOSE_RATE=0.02):
    // stay centered on peer_speed while effective_peer_behind is true, smoothly bleed excess
    // lead when behind momentarily drops instead of snap-releasing to 1.000, and hand back
    // to normal drift/wall-guard immediately once follow_speed_ reaches unity (zero dead zone).
    double want = 1.0;
    if (effective_peer_behind) {
        want = peer_speed - std::clamp(effective_over, -1.0, 2.0) * kFollowCloseRate;
    } else if (over > 0.5 && follow_release_count_ < kFollowReleaseIntervals) {
        want = 1.0 - std::clamp(over - 0.25, 0.0, 2.0) * kFollowCloseRate;
    }
    const double up_step = effective_peer_behind ? kFollowMaxStep : kFollowRecoverUpStep;
    const double down_step =
        (!just_engaged && effective_peer_behind && (last_step_stalled_ || effective_over >= 2.5))
            ? kFollowWallDownStep
            : kFollowMaxStep;
    follow_speed_ = std::clamp(
        std::clamp(want, follow_speed_ - down_step, follow_speed_ + up_step),
        kFollowMinSpeed, 1.0);

    if (!effective_peer_behind) {
        ++follow_release_count_;
        if (follow_speed_ >= 0.999 || follow_release_count_ >= kFollowReleaseIntervals) {
            following_peer_ = false;
            follow_speed_ = 1.0;
            follow_release_count_ = 0;
        }
    } else {
        const bool recovered_in_place = (peer_speed >= 0.995 && follow_speed_ >= 0.999 && over <= 0.0);
        follow_release_count_ = recovered_in_place ? (follow_release_count_ + 1) : 0;
        if (follow_release_count_ >= kFollowReleaseIntervals) {
            following_peer_ = false;
            follow_speed_ = 1.0;
            follow_release_count_ = 0;
        }
    }
}

double RollbackSession::recommended_speed_scale() const noexcept {
    if (!cfg_.enable_time_sync || !cfg_.enable_peer_follow || !following_peer_) return 1.0;
    return std::clamp(follow_speed_, kFollowMinSpeed, 1.0);
}

void RollbackSession::store_confirmed_input(PeerState& peer, int32_t frame, const InputBlob& pad) noexcept {
    if (frame < 0) return;
    InputSlot& slot = peer.confirmed[static_cast<size_t>(frame) & kInputHistoryMask];
    slot.frame = frame;
    slot.input = pad;
    if (frame > peer.last_confirmed_frame) {
        peer.last_confirmed_frame = frame;
    }
}

float RollbackSession::continuous_local_frame(uint64_t now_us) const noexcept {
    if (current_frame_ <= 0 || last_frame_step_us_ == 0 || cfg_.nominal_frame_period_us == 0) {
        return static_cast<float>(current_frame_);
    }
    const float base = static_cast<float>(current_frame_ - 1);
    const double period_us = (cfg_.nominal_frame_period_us == 16683u)
                                 ? kNtscFramePeriodUs
                                 : static_cast<double>(cfg_.nominal_frame_period_us);
    if (now_us < last_frame_step_us_) {
        const float back = static_cast<float>(static_cast<double>(last_frame_step_us_ - now_us) / period_us);
        return std::max(0.0f, base - std::clamp(back, 0.0f, 2.0f));
    }
    const float frac = static_cast<float>(static_cast<double>(now_us - last_frame_step_us_) / period_us);
    return base + std::clamp(frac, 0.0f, 1.5f);
}

float RollbackSession::effective_local_advantage(const PeerState& peer, uint64_t now_us) const noexcept {
    const uint64_t fresh_window_us =
        static_cast<uint64_t>(std::max<uint32_t>(cfg_.nominal_frame_period_us, 8000u)) * 2ull;
    if (peer.has_local_adv && peer.last_local_adv_us != 0 && now_us >= peer.last_local_adv_us &&
        (now_us - peer.last_local_adv_us) <= fresh_window_us) {
        return peer.last_local_adv;
    }
    // Include local_delay so asymmetric delays (e.g., 0 vs 2) lock input-submission clocks
    // (F_a + D_a == F_b + D_b) instead of stealing the higher-delay player's rollback buffer.
    return (continuous_local_frame(now_us) + static_cast<float>(cfg_.local_delay)) -
           static_cast<float>(peer.last_confirmed_frame);
}

bool RollbackSession::submit_local_input(const InputBlob& pad, uint64_t now_us) noexcept {
    const int32_t target_frame = current_frame_ + cfg_.local_delay;
    PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];

    if (target_frame > last_local_submitted_frame_) {
        // Fill any intermediate gap (if caller jumped frames) with previous/neutral.
        for (int32_t f = last_local_submitted_frame_ + 1; f < target_frame; ++f) {
            const InputBlob fill = (local.last_confirmed_frame >= 0)
                                        ? local.confirmed[static_cast<size_t>(local.last_confirmed_frame) & kInputHistoryMask].input
                                        : neutral_input();
            store_confirmed_input(local, f, fill);
        }
        store_confirmed_input(local, target_frame, pad);
        last_local_submitted_frame_ = target_frame;
    }

    // Record continuous fractional advantage sample (only once peer feedback has arrived
    // and we are not stalled) before transmitting redundant input bundles.
    // Guard against burst-loss silence: if no packet arrived from a peer for > 3 nominal
    // frames (~50 ms, allowing up to +/-25 ms WiFi jitter without skipping real updates),
    // skip pushing artificially inflated loss-gap samples into the drift EMA.
    const uint64_t period_us = static_cast<uint64_t>(std::max<uint32_t>(cfg_.nominal_frame_period_us, 8000u));
    const uint64_t rx_loss_guard_us = period_us * 3ull;
    const uint64_t remote_adv_fresh_us = period_us * 4ull;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& remote = storage_->peers[static_cast<size_t>(i)];
        if (!remote.active || remote.disconnected) continue;

        const bool rx_recent =
            (remote.last_rx_us == 0u) || (now_us >= remote.last_rx_us && (now_us - remote.last_rx_us) <= rx_loss_guard_us);
        // In 3P-8P broadcast mode, avoid repeatedly feeding stale >4-frame remote_adv samples
        // into the drift EMA (which causes multi-peer overshoot between periodic kInputAck ticks).
        const bool remote_adv_fresh =
            (cfg_.num_players <= 2) || (remote.last_remote_adv_us == 0u) ||
            (now_us >= remote.last_remote_adv_us && (now_us - remote.last_remote_adv_us) <= remote_adv_fresh_us);
        // Allow advantage updates while stalled ONLY when packets from this peer are actively
        // arriving (slow-PC peer, NOT a network blackout) so frames_ahead() reflects true lead.
        const bool can_sample_adv = (!last_step_stalled_) || (remote.last_rx_us != 0u && rx_recent);
        if (remote.has_remote_adv && remote.last_confirmed_frame >= 0 && can_sample_adv &&
            rx_recent && remote_adv_fresh) {
            const float local_adv = effective_local_advantage(remote, now_us);
            const float remote_adv = static_cast<float>(remote.last_remote_adv_q8) / 256.0f;
            remote.advantage.push((local_adv - remote_adv) * 0.5f);
        }

        // Track sustained, NON-CLOSING live rollback-wall pressure (report #440/#441/#442):
        // - Requires active live RX packets (never triggers during network blackouts).
        // - Requires smoothed EMA lead > +2.25f AND unconfirmed_gap >= max_rollback/2 (4 of 8).
        // - Every 30 frames before engagement, checks whether the lagging peer is already closing
        //   the gap on its own (e.g. via discrete_catchup after a 250ms lag spike): if smoothed
        //   ahead shrank by >= 0.35f or unconfirmed_gap shrank by >= 1, reset pressure so transient
        //   spikes stay strictly inside <= +83 us/f (-0.5%). Only when a peer stays pinned &
        //   non-closing for >= 60 frames (1.0s, e.g. VSync-locked peer after an OS hitch) does the
        //   gentle wall-guard engage.
        const int32_t wall_gap_threshold = std::max<int32_t>(3, cfg_.max_rollback - 4);
        const int32_t unconfirmed_gap =
            (remote.last_confirmed_frame >= 0) ? (current_frame_ - remote.last_confirmed_frame) : 0;
        const float cur_ahead = remote.advantage.average();
        const bool live_wall_pressure =
            (current_frame_ > 120) &&
            !last_step_stalled_ &&
            (remote.last_rx_us != 0u) && rx_recent &&
            (remote.advantage.count >= 8u) &&
            (cur_ahead > 2.25f) &&
            (unconfirmed_gap >= wall_gap_threshold);
        if (live_wall_pressure) {
            if (remote.wall_ref_frame < 0) {
                remote.wall_ref_frame = current_frame_;
                remote.wall_ref_gap = unconfirmed_gap;
                remote.wall_ref_ahead = cur_ahead;
            }
            bool peer_closing = false;
            if ((current_frame_ - remote.wall_ref_frame) >= 30) {
                const bool gap_shrunk = (unconfirmed_gap <= remote.wall_ref_gap - 1);
                const bool ahead_shrunk = (cur_ahead <= remote.wall_ref_ahead - 0.35f);
                // Only treat as peer-closing BEFORE the wall-guard itself has engaged (< 60f);
                // once engaged, the wall-guard itself is what shrinks the gap until below threshold.
                if (remote.wall_pressure_frames < 60u && (gap_shrunk || ahead_shrunk)) {
                    peer_closing = true;
                }
                remote.wall_ref_frame = current_frame_;
                remote.wall_ref_gap = unconfirmed_gap;
                remote.wall_ref_ahead = cur_ahead;
            }
            if (peer_closing) {
                remote.wall_pressure_frames = 0u;
            } else if (remote.wall_pressure_frames < 600u) {
                ++remote.wall_pressure_frames;
            }
        } else {
            remote.wall_ref_frame = -1;
            if (remote.wall_pressure_frames >= 3u) {
                remote.wall_pressure_frames -= 3u;
            } else {
                remote.wall_pressure_frames = 0u;
            }
        }
    }

    // In 3P-8P matches, emit one byte-identical broadcast kInput across all active peers
    // whenever every peer's unacked window fits inside kRedundantInputCount so RelayClient
    // coalesces the fanout into a single dst_slot=0xFF relay datagram (up to 7x less 8P BW).
    if (cfg_.num_players >= 3 && send_broadcast_input_bundle(now_us)) {
        return true;
    }

    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& remote = storage_->peers[static_cast<size_t>(i)];
        if (!remote.active || remote.disconnected) continue;
        send_input_bundle_to_peer(i, now_us);
    }
    return true;
}

bool RollbackSession::build_early_piggyback_packet(WirePacket& pkt,
                                                   int32_t acked_by_peer,
                                                   int32_t ack_frame,
                                                   bool use_compress,
                                                   float tx_loss_ewma) const noexcept {
    const PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    if (local.last_confirmed_frame < 0) return false;

    const int32_t latest = local.last_confirmed_frame;
    const bool has_unacked = (latest > acked_by_peer);
    const bool loss_redundant = (tx_loss_ewma > 0.01f);
    if (!has_unacked && !loss_redundant) return false;

    const int32_t raw_piggy_cap = max_raw_piggy_for_mtu(cfg_.input_size);
    const int32_t max_cap = use_compress ? kMaxEarlyPiggybackCompressedCount : raw_piggy_cap;
    if (max_cap <= 0) return false;
    const int64_t oldest_retained64 =
        std::max<int64_t>(0ll, static_cast<int64_t>(latest) - static_cast<int64_t>(kInputHistoryCapacity) + 1ll);

    int32_t first = latest;
    int32_t count = 1;
    bool oldest_anchored = false;
    if (has_unacked) {
        const int64_t unacked_start64 = std::clamp<int64_t>(
            static_cast<int64_t>(acked_by_peer) + 1ll, oldest_retained64, static_cast<int64_t>(latest));
        const int64_t span64 = static_cast<int64_t>(latest) - unacked_start64 + 1ll;
        if (span64 > static_cast<int64_t>(max_cap)) {
            // Oldest-anchored recovery when gap exceeds piggyback cap so the receiver
            // advances contiguously without hitting a gap.
            first = static_cast<int32_t>(unacked_start64);
            count = max_cap;
            oldest_anchored = true;
        } else {
            count = static_cast<int32_t>(span64);
            if (loss_redundant) {
                const int32_t min_loss_frames = std::min<int32_t>(2, latest + 1);
                count = std::max(count, min_loss_frames);
                count = std::min(count, max_cap);
            }
            first = latest - count + 1;
        }
    } else {
        // Peer has acked through `latest`, but recent loss is elevated (> 1%):
        // attach the freshest 1-2 confirmed frames alongside `piggy_ack_frame`.
        count = std::min<int32_t>(2, latest + 1);
        first = latest - count + 1;
    }

    int32_t valid_count = 0;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t f = first + i;
        if (f < 0) return false;
        const InputSlot& sl = local.confirmed[static_cast<size_t>(f) & kInputHistoryMask];
        if (sl.frame != f) break;
        ++valid_count;
    }
    if (valid_count <= 0) return false;
    count = valid_count;

    pkt.has_early_piggyback = true;
    pkt.early.flags |= kEarlyFlagHasPiggyback;
    pkt.piggy_ack_frame = ack_frame;
    pkt.compress_piggyback = use_compress;
    pkt.piggy_flags = 0u;

    // If > raw cap (9..16 frames) and incompressible inputs exceed 256B datagram budget,
    // step down cleanly to raw cap while preserving oldest/newest anchoring.
    for (;;) {
        pkt.piggy_latest_frame = first + count - 1;
        pkt.piggy_count = static_cast<uint8_t>(count);
        for (int32_t i = 0; i < count; ++i) {
            const int32_t f = first + i;
            pkt.piggy_inputs[static_cast<size_t>(i)] =
                local.confirmed[static_cast<size_t>(f) & kInputHistoryMask].input;
        }
        if (count <= raw_piggy_cap) break;
        std::array<uint8_t, kMaxEarlyPiggybackDatagramBytes> probe{};
        size_t probe_len = 0u;
        if (encode_wire_packet(pkt, probe, probe_len, cfg_.input_size)) break;
        count = raw_piggy_cap;
        if (!oldest_anchored) {
            first = latest - count + 1;
        }
    }
    return true;
}

bool RollbackSession::submit_local_early_input(int32_t target_frame, uint16_t seq,
                                               std::span<const uint8_t> payload,
                                               uint8_t flags) noexcept {
    if (!cfg_.enable_early_inputs) return false;
    if (target_frame < current_frame_) return false;
    if (payload.size() < cfg_.input_size || payload.data() == nullptr) return false;

    WirePacket base{};
    base.type = PacketType::kEarlyInput;
    base.session_id = cfg_.session_id;
    base.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
    base.early.frame = target_frame;
    base.early.port = static_cast<uint8_t>(cfg_.local_slot);
    base.early.flags = static_cast<uint8_t>(flags & ~kEarlyFlagHasPiggyback);
    std::memcpy(base.early.data.data(), payload.data(), cfg_.input_size);
    eval_sanitize(cfg_.classifier, base.early.data.data());
    base.early.seq = seq;

    int active_remotes = 0;
    int piggy_remotes = 0;
    int single_piggy_slot = -1;
    std::array<bool, kMaxPlayers> piggy_mask{};
    std::array<bool, kMaxPlayers> legacy_mask{};
    bool any_legacy = false;

    const PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    const int32_t latest = local.last_confirmed_frame;
    int32_t min_acked = latest;
    int32_t min_confirmed = std::numeric_limits<int32_t>::max();
    float max_tx_loss = 0.0f;
    bool all_compress = true;

    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& r = storage_->peers[static_cast<size_t>(i)];
        if (!r.active || r.disconnected) continue;
        ++active_remotes;
        if (peer_supports_early_piggyback(i)) {
            piggy_mask[static_cast<size_t>(i)] = true;
            ++piggy_remotes;
            single_piggy_slot = i;
            min_acked = std::min(min_acked, r.last_acked_by_peer);
            min_confirmed = std::min(min_confirmed, r.last_confirmed_frame);
            max_tx_loss = std::max(max_tx_loss, r.tx_loss_ewma);
            if (!peer_supports_compression(i)) all_compress = false;
        } else {
            legacy_mask[static_cast<size_t>(i)] = true;
            any_legacy = true;
        }
    }

    if (active_remotes == 0) {
        return true;
    }

    if (piggy_remotes == 0 || latest < 0) {
        enqueue_broadcast_packet(base);
        return true;
    }

    if (any_legacy) {
        enqueue_broadcast_packet(base, &legacy_mask);
    }

    // 2P (or single piggyback-capable peer): exact per-peer ack-aware piggyback (0 extra packets).
    if (piggy_remotes == 1) {
        const PeerState& r = storage_->peers[static_cast<size_t>(single_piggy_slot)];
        WirePacket pkt = base;
        (void)build_early_piggyback_packet(pkt, r.last_acked_by_peer, r.last_confirmed_frame,
                                           peer_supports_compression(single_piggy_slot), r.tx_loss_ewma);
        enqueue_packet(single_piggy_slot, pkt);
        return true;
    }

    // 3P-8P broadcast path: emit one byte-identical piggybacked packet across all piggyback peers
    // when min_acked fits inside the piggyback cap (preserving 0xFF relay coalescing & 0 extra pkt/s).
    const int32_t max_cap = all_compress ? kMaxEarlyPiggybackCompressedCount : max_raw_piggy_for_mtu(cfg_.input_size);
    const int64_t oldest_retained64 =
        std::max<int64_t>(0ll, static_cast<int64_t>(latest) - static_cast<int64_t>(kInputHistoryCapacity) + 1ll);
    const int64_t unacked_start64 = std::clamp<int64_t>(
        static_cast<int64_t>(min_acked) + 1ll, oldest_retained64, static_cast<int64_t>(latest) + 1ll);
    const bool broadcast_fits =
        (latest <= min_acked) ||
        (static_cast<int64_t>(latest) - unacked_start64 + 1ll <= static_cast<int64_t>(max_cap));

    if (broadcast_fits) {
        WirePacket pkt = base;
        const int32_t ack_f = (min_confirmed == std::numeric_limits<int32_t>::max()) ? -1 : min_confirmed;
        (void)build_early_piggyback_packet(pkt, min_acked, ack_f, all_compress, max_tx_loss);
        enqueue_broadcast_packet(pkt, &piggy_mask);
        return true;
    }

    // Lagging peer exceeds broadcast cap: emit per-peer packets (still 1 packet/peer, 0 extra pkt/s).
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (!piggy_mask[static_cast<size_t>(i)]) continue;
        const PeerState& r = storage_->peers[static_cast<size_t>(i)];
        WirePacket pkt = base;
        (void)build_early_piggyback_packet(pkt, r.last_acked_by_peer, r.last_confirmed_frame,
                                           peer_supports_compression(i), r.tx_loss_ewma);
        enqueue_packet(i, pkt);
    }
    return true;
}

void RollbackSession::on_remote_input(PeerState& peer, int /*slot*/, int32_t frame, const InputBlob& pad) noexcept {
    if (frame != peer.last_confirmed_frame + 1) return;

    if (cfg_.enable_early_inputs) {
        std::array<uint8_t, kMaxInputBytes> prev_data{};
        if (frame > 0) {
            const InputSlot& prev_slot = peer.confirmed[static_cast<size_t>(frame - 1) & kInputHistoryMask];
            if (prev_slot.frame == frame - 1) {
                prev_data = prev_slot.input.data;
            }
        }
        AppliedEarlySlot& applied = peer.applied_early[static_cast<size_t>(frame) & kInputHistoryMask];
        const bool had_applied = (applied.frame == frame);
        const std::array<uint8_t, kMaxInputBytes> applied_data = applied.data;
        if (had_applied) {
            applied.frame = -1;
        }
        const uint8_t* judged_pred = nullptr;
        if (peer.early_judge.trusted()) {
            if (had_applied) {
                judged_pred = applied_data.data();
            } else if (const auto* pred = peer.early_buf.best(frame, peer.last_confirmed_frame)) {
                judged_pred = pred->data.data();
            }
        }
        peer.early_judge.on_confirmed_frame(prev_data.data(), judged_pred, pad.data.data());
        if (!peer.early_judge.trusted()) {
            peer.early_buf.clear();
        }
    }

    store_confirmed_input(peer, frame, pad);
    peer.early_buf.drop_through(peer.last_confirmed_frame);

    if (frame < current_frame_) {
        const InputSlot& sim = peer.simulated[static_cast<size_t>(frame) & kInputHistoryMask];
        if (sim.frame == frame && !sim.input.equals(pad, cfg_.input_size)) {
            if (peer.first_mispredicted_frame < 0 || frame < peer.first_mispredicted_frame) {
                peer.first_mispredicted_frame = frame;
            }
        }
    }
}

void RollbackSession::drain_pending_claim_inputs(PeerState& peer, int slot) noexcept {
    const int64_t retain_floor = std::max<int64_t>(
        0ll, std::min<int64_t>(static_cast<int64_t>(current_frame_) - static_cast<int64_t>(cfg_.max_rollback),
                               static_cast<int64_t>(std::max<int32_t>(0, confirmed_frame()))));
    const int64_t ring_limit = retain_floor + static_cast<int64_t>(kInputHistoryCapacity) - 1ll;
    while (peer.last_confirmed_frame < std::numeric_limits<int32_t>::max() - 1) {
        const int32_t next_f = peer.last_confirmed_frame + 1;
        if (static_cast<int64_t>(next_f) > ring_limit) break;
        InputSlot& pending = peer.pending_claim_inputs[static_cast<size_t>(next_f) & kInputHistoryMask];
        if (pending.frame != next_f) break;
        const InputBlob pad = pending.input;
        pending.frame = -1;
        on_remote_input(peer, slot, next_f, pad);
    }
}

void RollbackSession::mark_disconnected_mispredictions(PeerState& peer) noexcept {
    if (!peer.disconnected) return;
    InputBlob disc_neutral = neutral_input();
    disc_neutral.flags = kInputFlagDisconnected;
    const int32_t first_disc_frame = std::max<int32_t>(0, peer.last_confirmed_frame + 1);
    const int32_t start = std::max<int32_t>(first_disc_frame, current_frame_ - cfg_.max_rollback);
    for (int32_t f = start; f < current_frame_; ++f) {
        const InputSlot& sim = peer.simulated[static_cast<size_t>(f) & kInputHistoryMask];
        if (sim.frame == f && !sim.input.equals(disc_neutral, cfg_.input_size)) {
            if (peer.first_mispredicted_frame < 0 || f < peer.first_mispredicted_frame) {
                peer.first_mispredicted_frame = f;
            }
            break;
        }
    }
}

bool RollbackSession::on_packet_received(std::span<const uint8_t> data_span, uint64_t now_us, int from_slot) noexcept {
    const uint8_t* data = data_span.data();
    const size_t len = data_span.size();
    if (data && len >= kWireHeaderBytes + kWireCrcBytes &&
        static_cast<PacketType>(data[5]) == PacketType::kBundle) {
        std::array<WirePacket, kMaxBundledMessages> sub_pkts{};
        size_t sub_count = 0u;
        if (!decode_wire_bundle(data_span, sub_pkts, sub_count, cfg_.input_size, cfg_.classifier) || sub_count == 0u) {
            ++dropped_malformed_packets_;
            return false;
        }
        const WirePacket& first = sub_pkts[0];
        if (first.session_id != cfg_.session_id || first.sender_slot >= cfg_.num_players ||
            first.sender_slot == cfg_.local_slot) {
            ++dropped_malformed_packets_;
            return false;
        }
        if (from_slot >= 0 && (from_slot >= cfg_.num_players || first.sender_slot != static_cast<uint8_t>(from_slot))) {
            ++dropped_malformed_packets_;
            return false;
        }
        const int slot = static_cast<int>(first.sender_slot);
        PeerState& peer = storage_->peers[static_cast<size_t>(slot)];
        if (!peer.active) {
            ++dropped_malformed_packets_;
            return false;
        }
        for (size_t i = 1u; i < sub_count; ++i) {
            if (sub_pkts[i].session_id != cfg_.session_id || sub_pkts[i].sender_slot != first.sender_slot) {
                ++dropped_malformed_packets_;
                return false;
            }
        }
        ++peer.packets_rx;
        peer.last_rx_us = std::max(peer.last_rx_us, now_us);
        peer.disconnect_claim_voters_mask = 0u;
        bool all_ok = true;
        for (size_t i = 0u; i < sub_count; ++i) {
            if (!process_decoded_packet(sub_pkts[i], now_us)) {
                all_ok = false;
            }
        }
        return all_ok;
    }

    WirePacket pkt{};
    if (!decode_wire_packet(data_span, pkt, cfg_.input_size, cfg_.classifier)) {
        ++dropped_malformed_packets_;
        return false;
    }
    if (pkt.session_id != cfg_.session_id || pkt.sender_slot >= cfg_.num_players ||
        pkt.sender_slot == cfg_.local_slot) {
        ++dropped_malformed_packets_;
        return false;
    }
    if (from_slot >= 0 && (from_slot >= cfg_.num_players || pkt.sender_slot != static_cast<uint8_t>(from_slot))) {
        ++dropped_malformed_packets_;
        return false;
    }

    const int slot = static_cast<int>(pkt.sender_slot);
    PeerState& peer = storage_->peers[static_cast<size_t>(slot)];
    if (!peer.active) {
        ++dropped_malformed_packets_;
        return false;
    }

    ++peer.packets_rx;
    peer.last_rx_us = std::max(peer.last_rx_us, now_us);
    peer.disconnect_claim_voters_mask = 0u;
    return process_decoded_packet(pkt, now_us);
}

void RollbackSession::peek_deferred_early_suggestion(std::span<const uint8_t> data_span, int from_slot) noexcept {
    const uint8_t* data = data_span.data();
    const size_t len = data_span.size();
    const size_t min_len = kWireHeaderBytes + early_packet_wire_bytes(cfg_.input_size) +
                           kPiggybackHeaderBytes + kWireCrcBytes;
    if (!data || len < min_len) {
        return;
    }
    if (static_cast<PacketType>(data[5]) != PacketType::kEarlyInput) return;

    WirePacket pkt{};
    if (!decode_wire_packet(data_span, pkt, cfg_.input_size, cfg_.classifier)) return;
    if (pkt.type != PacketType::kEarlyInput || !pkt.has_early_piggyback) return;
    if (pkt.session_id != cfg_.session_id || pkt.sender_slot >= cfg_.num_players ||
        pkt.sender_slot == cfg_.local_slot) {
        return;
    }
    if (from_slot >= 0 && (from_slot >= cfg_.num_players || pkt.sender_slot != static_cast<uint8_t>(from_slot))) {
        return;
    }
    PeerState& peer = storage_->peers[static_cast<size_t>(pkt.sender_slot)];
    if (!peer.active) return;

    if (pkt.piggy_count > 0u) {
        constexpr int64_t kMaxFrameAhead = 120ll;
        const int64_t latest64 = static_cast<int64_t>(pkt.piggy_latest_frame);
        const int64_t retain_floor = std::max<int64_t>(
            0ll, std::min<int64_t>(static_cast<int64_t>(current_frame_) - static_cast<int64_t>(cfg_.max_rollback),
                                   static_cast<int64_t>(std::max<int32_t>(0, confirmed_frame()))));
        const int64_t ring_limit = retain_floor + static_cast<int64_t>(kInputHistoryCapacity) - 1ll;
        const int64_t ahead_limit = std::min<int64_t>(
            ring_limit,
            static_cast<int64_t>(current_frame_) + static_cast<int64_t>(cfg_.max_rollback) + kMaxFrameAhead);
        if (pkt.piggy_count > kMaxEarlyPiggybackCompressedCount || latest64 < 0ll ||
            latest64 + 1ll < static_cast<int64_t>(pkt.piggy_count) ||
            latest64 >= static_cast<int64_t>(std::numeric_limits<int32_t>::max()) ||
            latest64 > ahead_limit) {
            return;
        }
    }

    const int32_t local_max_frame =
        std::max<int32_t>(-1, storage_->peers[static_cast<size_t>(cfg_.local_slot)].last_confirmed_frame);
    const int32_t clamped_ack = std::clamp<int32_t>(pkt.piggy_ack_frame, -1, local_max_frame);
    if (clamped_ack > peer.last_acked_by_peer) {
        peer.last_acked_by_peer = clamped_ack;
        peer.tx_loss_ewma *= 0.97f;
        ++early_piggyback_acks_advanced_;
    }

    if (cfg_.enable_early_inputs && peer.early_judge.trusted() &&
        static_cast<int64_t>(pkt.early.frame) > static_cast<int64_t>(peer.last_confirmed_frame) &&
        static_cast<int64_t>(pkt.early.frame) <=
            static_cast<int64_t>(peer.last_confirmed_frame) + static_cast<int64_t>(cfg_.max_rollback) + 4ll) {
        peer.early_buf.add(pkt.early.frame, pkt.early.seq, pkt.early.data.data(), cfg_.input_size);
    }
}

void RollbackSession::update_peer_rx_loss(PeerState& peer, int32_t latest_frame, bool gap_detected) noexcept {
    constexpr int32_t kReorderWindowFrames = 12;
    if (peer.rx_loss_highest_frame < 0) {
        peer.rx_loss_highest_frame = latest_frame;
        peer.rx_loss_scored_frame = latest_frame - 1;
        peer.rx_loss_seen_mask = 1ull;
    } else if (latest_frame > peer.rx_loss_highest_frame) {
        const int64_t shift = static_cast<int64_t>(latest_frame) - static_cast<int64_t>(peer.rx_loss_highest_frame);
        if (shift >= 64ll) {
            peer.rx_loss_seen_mask = 1ull;
        } else {
            peer.rx_loss_seen_mask = (peer.rx_loss_seen_mask << static_cast<uint32_t>(shift)) | 1ull;
        }
        peer.rx_loss_highest_frame = latest_frame;
    } else {
        const int64_t diff = static_cast<int64_t>(peer.rx_loss_highest_frame) - static_cast<int64_t>(latest_frame);
        if (diff >= 0ll && diff < 64ll) {
            peer.rx_loss_seen_mask |= (1ull << static_cast<uint32_t>(diff));
        }
    }

    const int32_t score_limit = peer.rx_loss_highest_frame - kReorderWindowFrames;
    if (score_limit > peer.rx_loss_scored_frame) {
        // Bound scoring loop on pathological jumps to avoid excessive iterations.
        const int32_t start_f = std::max(peer.rx_loss_scored_frame + 1, score_limit - 63);
        for (int32_t sf = start_f; sf <= score_limit; ++sf) {
            const int32_t diff = peer.rx_loss_highest_frame - sf;
            const bool arrived = (diff >= 0 && diff < 64) && ((peer.rx_loss_seen_mask & (1ull << diff)) != 0ull);
            peer.rx_loss_ewma = peer.rx_loss_ewma * 0.96f + (arrived ? 0.0f : 1.0f) * 0.04f;
        }
        peer.rx_loss_scored_frame = score_limit;
    }

    if (gap_detected) {
        peer.rx_loss_ewma = std::clamp(std::max(peer.rx_loss_ewma, 0.12f), 0.0f, 1.0f);
        peer.tx_loss_ewma = std::clamp(std::max(peer.tx_loss_ewma, 0.10f), 0.0f, 1.0f);
    }
}

int32_t RollbackSession::compute_adaptive_redundancy(const PeerState& peer, bool compressed) const noexcept {
    const float loss = std::max(peer.rx_loss_ewma, peer.tx_loss_ewma);
    int32_t k = 4;
    if (loss >= 0.12f) {
        k = 16;
    } else if (loss >= 0.06f) {
        k = 13;
    } else if (loss >= 0.02f) {
        k = 10;
    } else if (loss >= 0.005f) {
        k = 6;
    }
    if (!compressed) {
        k = std::min<int32_t>(k, 8);
    }
    return k;
}

bool RollbackSession::process_decoded_packet(const WirePacket& pkt, uint64_t now_us) noexcept {
    const int slot = static_cast<int>(pkt.sender_slot);
    PeerState& peer = storage_->peers[static_cast<size_t>(slot)];

    if (pkt.peer_behind_known &&
        (pkt.type == PacketType::kInput || pkt.type == PacketType::kInputAck ||
         pkt.type == PacketType::kPing || pkt.type == PacketType::kPong)) {
        peer.behind_known = true;
        peer.behind = pkt.peer_behind;
        peer.fps_hint = pkt.fps_hint;
    }

    switch (pkt.type) {
    case PacketType::kInput: {
        constexpr int64_t kMaxFrameAhead = 120ll;
        const int64_t latest64 = static_cast<int64_t>(pkt.latest_frame);
        const int64_t retain_floor = std::max<int64_t>(
            0ll, std::min<int64_t>(static_cast<int64_t>(current_frame_) - static_cast<int64_t>(cfg_.max_rollback),
                                   static_cast<int64_t>(std::max<int32_t>(0, confirmed_frame()))));
        const int64_t ring_limit = retain_floor + static_cast<int64_t>(kInputHistoryCapacity) - 1ll;
        const int64_t ahead_limit = std::min<int64_t>(
            ring_limit,
            static_cast<int64_t>(current_frame_) + static_cast<int64_t>(cfg_.max_rollback) + kMaxFrameAhead);
        if (latest64 >= static_cast<int64_t>(std::numeric_limits<int32_t>::max()) || latest64 > ahead_limit) {
            ++dropped_malformed_packets_;
            return false;
        }

        const int32_t local_max_frame =
            std::max<int32_t>(-1, storage_->peers[static_cast<size_t>(cfg_.local_slot)].last_confirmed_frame);
        const int32_t clamped_ack = std::clamp<int32_t>(pkt.ack_frame, -1, local_max_frame);
        if (clamped_ack > peer.last_acked_by_peer) {
            peer.last_acked_by_peer = clamped_ack;
            peer.tx_loss_ewma *= 0.97f;
        } else if (local_max_frame >= 0 && clamped_ack >= 0) {
            const float rtt_frames = (peer.rtt_ms > 0.0f) ? (peer.rtt_ms / 16.683333f) : 2.0f;
            const int32_t ack_lag = local_max_frame - clamped_ack;
            if (static_cast<float>(ack_lag) > rtt_frames + 4.0f) {
                peer.tx_loss_ewma = std::min(1.0f, peer.tx_loss_ewma * 0.94f + 0.06f);
            }
        }
        if (pkt.remote_adv_q8 != kRemoteAdvOmitted) {
            peer.last_remote_adv_q8 = pkt.remote_adv_q8;
            peer.has_remote_adv = true;
            peer.last_remote_adv_us = now_us;
        }

        const int64_t first_frame = latest64 - static_cast<int64_t>(pkt.input_count) + 1ll;
        bool advanced = false;
        const int64_t next_expected = static_cast<int64_t>(peer.last_confirmed_frame) + 1ll;
        const bool gap_detected = (next_expected < first_frame);
        update_peer_rx_loss(peer, pkt.latest_frame, gap_detected);
        for (int64_t f = next_expected; f <= latest64; ++f) {
            if (f < first_frame) break;
            const size_t idx = static_cast<size_t>(f - first_frame);
            on_remote_input(peer, slot, static_cast<int32_t>(f), pkt.inputs[idx]);
            advanced = true;
        }
        if (advanced) {
            drain_pending_claim_inputs(peer, slot);
            if (peer.disconnected) {
                mark_disconnected_mispredictions(peer);
            }
        }

        if (advanced) {
            // Capture continuous fractional arrival phase (including local_delay for asymmetric
            // delay fairness) at the exact instant the peer's newest input lands.
            peer.last_local_adv = (continuous_local_frame(now_us) + static_cast<float>(cfg_.local_delay)) -
                                  static_cast<float>(peer.last_confirmed_frame);
            peer.has_local_adv = true;
            peer.last_local_adv_us = now_us;
        }

        if (advanced || gap_detected) {
            // Piggybacked ack_frame + remote_adv_q8 in 60 Hz outgoing kInput packets cover
            // steady-state acknowledgments; emit a standalone kInputAck only on a detected
            // frame gap or when we have not sent an input bundle to this peer in >= 25 ms
            // (> 1 full 59.94 Hz paced frame so boundary-ordered recv-then-submit never floods).
            constexpr uint64_t kStandaloneAckIdleUs = 25'000ull;
            const bool need_standalone_ack =
                gap_detected || peer.last_input_tx_us == 0 ||
                (now_us >= peer.last_input_tx_us && (now_us - peer.last_input_tx_us) >= kStandaloneAckIdleUs);
            if (need_standalone_ack) {
                WirePacket ack{};
                ack.type = PacketType::kInputAck;
                ack.session_id = cfg_.session_id;
                ack.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
                ack.header_flags = local_status_flags();
                ack.ack_frame = peer.last_confirmed_frame;
                ack.remote_adv_q8 = clamp_adv_q8(effective_local_advantage(peer, now_us));
                ack.timestamp_us = now_us;
                enqueue_packet(slot, ack);
            }
        }
        return true;
    }
    case PacketType::kInputAck: {
        const int32_t local_max_frame =
            std::max<int32_t>(-1, storage_->peers[static_cast<size_t>(cfg_.local_slot)].last_confirmed_frame);
        const int32_t clamped_ack = std::clamp<int32_t>(pkt.ack_frame, -1, local_max_frame);
        if (clamped_ack > peer.last_acked_by_peer) {
            peer.last_acked_by_peer = clamped_ack;
        }
        if (pkt.remote_adv_q8 != kRemoteAdvOmitted) {
            peer.last_remote_adv_q8 = pkt.remote_adv_q8;
            peer.has_remote_adv = true;
            peer.last_remote_adv_us = now_us;
            if (cfg_.num_players >= 3 && peer.last_confirmed_frame >= 0) {
                const float local_adv = effective_local_advantage(peer, now_us);
                const float remote_adv = static_cast<float>(peer.last_remote_adv_q8) / 256.0f;
                peer.advantage.push((local_adv - remote_adv) * 0.5f);
            }
        }
        return true;
    }
    case PacketType::kEarlyInput: {
        if (pkt.has_early_piggyback) {
            if (pkt.piggy_count > 0u) {
                constexpr int64_t kMaxFrameAhead = 120ll;
                const int64_t latest64 = static_cast<int64_t>(pkt.piggy_latest_frame);
                const int64_t retain_floor = std::max<int64_t>(
                    0ll, std::min<int64_t>(static_cast<int64_t>(current_frame_) - static_cast<int64_t>(cfg_.max_rollback),
                                           static_cast<int64_t>(std::max<int32_t>(0, confirmed_frame()))));
                const int64_t ring_limit = retain_floor + static_cast<int64_t>(kInputHistoryCapacity) - 1ll;
                const int64_t ahead_limit = std::min<int64_t>(
                    ring_limit,
                    static_cast<int64_t>(current_frame_) + static_cast<int64_t>(cfg_.max_rollback) + kMaxFrameAhead);
                if (pkt.piggy_count > kMaxEarlyPiggybackCompressedCount || latest64 < 0ll ||
                    latest64 + 1ll < static_cast<int64_t>(pkt.piggy_count) ||
                    latest64 >= static_cast<int64_t>(std::numeric_limits<int32_t>::max()) ||
                    latest64 > ahead_limit) {
                    ++dropped_malformed_packets_;
                    return false;
                }
            }

            ++early_piggyback_packets_rx_;

            const int32_t local_max_frame =
                std::max<int32_t>(-1, storage_->peers[static_cast<size_t>(cfg_.local_slot)].last_confirmed_frame);
            const int32_t clamped_ack = std::clamp<int32_t>(pkt.piggy_ack_frame, -1, local_max_frame);
            if (clamped_ack > peer.last_acked_by_peer) {
                peer.last_acked_by_peer = clamped_ack;
                peer.tx_loss_ewma *= 0.97f;
                ++early_piggyback_acks_advanced_;
            }

            if (pkt.piggy_count > 0u) {
                const int32_t prev_confirmed = peer.last_confirmed_frame;
                const int64_t latest64 = static_cast<int64_t>(pkt.piggy_latest_frame);
                const int64_t first_frame = latest64 - static_cast<int64_t>(pkt.piggy_count) + 1ll;
                const int64_t next_expected = static_cast<int64_t>(peer.last_confirmed_frame) + 1ll;
                bool advanced = false;
                for (int64_t f = next_expected; f <= latest64; ++f) {
                    if (f < first_frame) break;
                    const size_t idx = static_cast<size_t>(f - first_frame);
                    on_remote_input(peer, slot, static_cast<int32_t>(f), pkt.piggy_inputs[idx]);
                    advanced = true;
                }
                if (advanced) {
                    if (peer.last_confirmed_frame > prev_confirmed) {
                        early_piggyback_frames_confirmed_ +=
                            static_cast<uint64_t>(peer.last_confirmed_frame - prev_confirmed);
                    }
                    drain_pending_claim_inputs(peer, slot);
                    if (peer.disconnected) {
                        mark_disconnected_mispredictions(peer);
                    }
                    // Piggybacked frames are mid-frame retransmissions, not new 60 Hz ticks:
                    // never call update_peer_rx_loss() or push to remote.advantage here, and
                    // do not overwrite 60 Hz kInput arrival-phase `last_local_adv` with a
                    // mid-frame (+2..14 ms) retransmission timestamp (which would inject
                    // positive phase bias into clock-drift pacing). If kInput stays silent
                    // > 2 frames, effective_local_advantage() automatically falls back to
                    // continuous_local_frame - peer.last_confirmed_frame using the updated frame.
                }
            }
        }

        if (cfg_.enable_early_inputs && peer.early_judge.trusted() &&
            static_cast<int64_t>(pkt.early.frame) > static_cast<int64_t>(peer.last_confirmed_frame) &&
            static_cast<int64_t>(pkt.early.frame) <=
                static_cast<int64_t>(peer.last_confirmed_frame) + static_cast<int64_t>(cfg_.max_rollback) + 4ll) {
            peer.early_buf.add(pkt.early.frame, pkt.early.seq, pkt.early.data.data(), cfg_.input_size);
        }
        return true;
    }
    case PacketType::kChecksum: {
        const int64_t max_cs_frame =
            static_cast<int64_t>(current_frame_) + static_cast<int64_t>(cfg_.max_rollback) + 120ll;
        if (pkt.checksum_frame < 0 || static_cast<int64_t>(pkt.checksum_frame) > max_cs_frame) {
            ++dropped_malformed_packets_;
            return false;
        }
        ChecksumEntry& e = peer.remote_checksums[static_cast<size_t>(pkt.checksum_frame) % kChecksumHistorySize];
        e.frame = pkt.checksum_frame;
        e.state_hash = pkt.state_hash;
        e.gameplay_crc = pkt.gameplay_crc;
        check_checksum_match(slot, pkt.checksum_frame);
        return true;
    }
    case PacketType::kPing: {
        // Rate-limit kPong replies per peer (>= 20 ms spacing -> max 50 Hz) to block ping-flood amplification.
        constexpr uint64_t kMinPongTxSpacingUs = 20'000ull;
        if (peer.last_pong_tx_us != 0u && now_us >= peer.last_pong_tx_us &&
            (now_us - peer.last_pong_tx_us) < kMinPongTxSpacingUs) {
            return true;
        }
        peer.last_pong_tx_us = now_us;
        WirePacket pong{};
        pong.type = PacketType::kPong;
        pong.session_id = cfg_.session_id;
        pong.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
        pong.header_flags = local_status_flags();
        pong.timestamp_us = pkt.timestamp_us;
        enqueue_packet(slot, pong);
        return true;
    }
    case PacketType::kPong: {
        // PongFilter: reject bunched/queued Wi-Fi burst pongs spaced < 50ms from the
        // previous pong arrival so an entire burst is discarded without corrupting RTT/jitter.
        constexpr uint64_t kMinPongSpacingUs = 50'000ull;
        const uint64_t prev_pong_rx_us = peer.last_pong_rx_us;
        peer.last_pong_rx_us = std::max(peer.last_pong_rx_us, now_us);
        if (prev_pong_rx_us != 0 && now_us >= prev_pong_rx_us &&
            (now_us - prev_pong_rx_us) < kMinPongSpacingUs) {
            return true;
        }
        if (now_us >= pkt.timestamp_us) {
            const float sample_ms = static_cast<float>(now_us - pkt.timestamp_us) / 1000.0f;
            if (sample_ms >= 0.0f && sample_ms < 2000.0f) {
                ++peer.pong_samples;
                peer.rtt_recent[peer.rtt_recent_cursor % 3u] = sample_ms;
                ++peer.rtt_recent_cursor;
                if (peer.rtt_recent_count < 3u) ++peer.rtt_recent_count;

                if (peer.pong_samples <= 1u || peer.rtt_ms <= 0.0f) {
                    peer.rtt_ms = sample_ms;
                    peer.jitter_ms = 0.0f;
                } else {
                    const float diff = std::fabs(sample_ms - peer.last_rtt_ms);
                    // Unbiased cold-start mean over the first 5 inter-sample diffs (pongs 2..6),
                    // transitioning smoothly into alpha=0.15 steady-state EWMA so pre-Frame-0
                    // jitter measurement converges in 4-5 pongs instead of losing 85% to cold start.
                    const float jit_alpha = (peer.pong_samples <= 6u)
                                                ? (1.0f / static_cast<float>(peer.pong_samples - 1u))
                                                : 0.15f;
                    peer.jitter_ms = peer.jitter_ms * (1.0f - jit_alpha) + diff * jit_alpha;
                    // Median-of-3 pre-filter rejects single WiFi spike pongs from distorting smoothed RTT
                    // while preserving exact inter-sample jitter telemetry above.
                    float filtered_rtt = sample_ms;
                    if (peer.rtt_recent_count >= 3u) {
                        float a = peer.rtt_recent[0], b = peer.rtt_recent[1], c = peer.rtt_recent[2];
                        if (a > b) std::swap(a, b);
                        if (b > c) std::swap(b, c);
                        if (a > b) std::swap(a, b);
                        filtered_rtt = b;
                    }
                    const float rtt_alpha = (peer.pong_samples <= 5u)
                                                ? (1.0f / static_cast<float>(peer.pong_samples))
                                                : 0.15f;
                    peer.rtt_ms = peer.rtt_ms * (1.0f - rtt_alpha) + filtered_rtt * rtt_alpha;
                }
                peer.last_rtt_ms = sample_ms;
            }
        }
        return true;
    }
    case PacketType::kDisconnect: {
        const bool newly_disconnected = !peer.disconnected;
        peer.disconnected = true;
        peer.disconnect_frame = std::max(peer.disconnect_frame, peer.last_confirmed_frame);
        mark_disconnected_mispredictions(peer);
        if (cfg_.num_players > 2 && newly_disconnected) {
            broadcast_disconnect_claim(slot, now_us);
        }
        return true;
    }
    case PacketType::kDisconnectClaim: {
        if (cfg_.num_players <= 2 || pkt.dropped_slot >= cfg_.num_players ||
            pkt.dropped_slot == cfg_.local_slot || pkt.dropped_slot == pkt.sender_slot) {
            return true;
        }
        PeerState& dropped = storage_->peers[static_cast<size_t>(pkt.dropped_slot)];
        if (!dropped.active) return true;

        // Enforce ring-safe ahead_limit and signed-int32 bounds on claim_frame and latest_frame.
        constexpr int64_t kMaxFrameAhead = 120ll;
        const int64_t retain_floor = std::max<int64_t>(
            0ll, std::min<int64_t>(static_cast<int64_t>(current_frame_) - static_cast<int64_t>(cfg_.max_rollback),
                                   static_cast<int64_t>(std::max<int32_t>(0, confirmed_frame()))));
        const int64_t ring_limit = retain_floor + static_cast<int64_t>(kInputHistoryCapacity) - 1ll;
        const int64_t ahead_limit = std::min<int64_t>(
            ring_limit,
            static_cast<int64_t>(current_frame_) + static_cast<int64_t>(cfg_.max_rollback) + kMaxFrameAhead);
        const int64_t claim64 = static_cast<int64_t>(pkt.claim_frame);
        if (claim64 < -1ll || claim64 >= static_cast<int64_t>(std::numeric_limits<int32_t>::max()) ||
            claim64 > ahead_limit) {
            ++dropped_malformed_packets_;
            return false;
        }
        const int64_t latest64 = static_cast<int64_t>(pkt.latest_frame);
        if (pkt.input_count > 0) {
            if (latest64 < 0ll || latest64 >= static_cast<int64_t>(std::numeric_limits<int32_t>::max()) ||
                latest64 > ahead_limit) {
                ++dropped_malformed_packets_;
                return false;
            }
        } else if (latest64 < -1ll || latest64 >= static_cast<int64_t>(std::numeric_limits<int32_t>::max()) ||
                   latest64 > ahead_limit) {
            ++dropped_malformed_packets_;
            return false;
        }

        // Gate disconnect claims BEFORE ingesting tail inputs to prevent single-peer griefing
        // or input poisoning while the target slot is still locally reachable/within timeout.
        if (!dropped.disconnected) {
            const uint64_t timeout_us =
                (cfg_.disconnect_timeout_us > 0ull) ? cfg_.disconnect_timeout_us : 5'000'000ull;
            const uint64_t active_grace_us = std::min<uint64_t>(timeout_us / 4ull, 500'000ull);
            const bool dropped_recently_active =
                (dropped.last_rx_us > 0ull && now_us >= dropped.last_rx_us &&
                 (now_us - dropped.last_rx_us) < active_grace_us);
            if (dropped_recently_active) {
                return true;
            }
            const bool locally_timed_out =
                (dropped.last_rx_us > 0ull && now_us >= dropped.last_rx_us &&
                 (now_us - dropped.last_rx_us) >= timeout_us);
            if (!locally_timed_out) {
                dropped.disconnect_claim_voters_mask |= static_cast<uint8_t>(1u << pkt.sender_slot);
                int witnesses = 0;
                int votes = 0;
                for (int w = 0; w < cfg_.num_players; ++w) {
                    if (w == cfg_.local_slot || w == static_cast<int>(pkt.dropped_slot)) continue;
                    const PeerState& wp = storage_->peers[static_cast<size_t>(w)];
                    if (!wp.active || wp.disconnected) continue;
                    ++witnesses;
                    if ((dropped.disconnect_claim_voters_mask & static_cast<uint8_t>(1u << w)) != 0u) {
                        ++votes;
                    }
                }
                const bool quorum_reached = (witnesses >= 2 && votes >= (witnesses / 2 + 1));
                if (!quorum_reached) {
                    // Do not mark `dropped` disconnected or ingest unverified inputs yet,
                    // but if this witness already dropped `dropped` at an older frame than our
                    // locally confirmed tail, reply unicast with our confirmed tail so asymmetric
                    // 3P drops converge within max_rollback (rate-limited, no state mutation).
                    if (dropped.last_confirmed_frame > pkt.claim_frame && dropped.last_confirmed_frame >= 0) {
                        constexpr uint64_t kTailReplyCooldownUs = 250'000ull;
                        const bool cooled =
                            (now_us == 0ull || dropped.last_disconnect_claim_tx_us == 0ull ||
                             now_us < dropped.last_disconnect_claim_tx_us ||
                             (now_us - dropped.last_disconnect_claim_tx_us) >= kTailReplyCooldownUs);
                        if (cooled) {
                            if (now_us > 0ull) dropped.last_disconnect_claim_tx_us = now_us;
                            WirePacket reply{};
                            reply.type = PacketType::kDisconnectClaim;
                            reply.session_id = cfg_.session_id;
                            reply.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
                            reply.dropped_slot = pkt.dropped_slot;
                            reply.claim_frame = dropped.last_confirmed_frame;
                            reply.latest_frame = dropped.last_confirmed_frame;
                            const int32_t max_tail =
                                std::min<int32_t>(max_raw_inputs_for_mtu(cfg_.input_size), dropped.last_confirmed_frame + 1);
                            int32_t count = 0;
                            for (int32_t k = 0; k < max_tail; ++k) {
                                const int32_t f = dropped.last_confirmed_frame - k;
                                const InputSlot& sl = dropped.confirmed[static_cast<size_t>(f) & kInputHistoryMask];
                                if (sl.frame != f) break;
                                ++count;
                            }
                            reply.input_count = static_cast<uint8_t>(count);
                            const int32_t first = dropped.last_confirmed_frame - count + 1;
                            for (int32_t i = 0; i < count; ++i) {
                                const int32_t f = first + i;
                                reply.inputs[static_cast<size_t>(i)] =
                                    dropped.confirmed[static_cast<size_t>(f) & kInputHistoryMask].input;
                            }
                            enqueue_packet(slot, reply);
                        }
                    }
                    return true;
                }
            }
        }

        // Ingest newer tail confirmed inputs for `dropped_slot` strictly contiguously.
        // If first_frame > last_confirmed_frame + 1 (gap), buffer out-of-order tail inputs
        // without advancing last_confirmed_frame across unpopulated gap slots.
        if (pkt.input_count > 0 && pkt.latest_frame >= 0) {
            const int64_t first_frame = latest64 - static_cast<int64_t>(pkt.input_count) + int64_t{1};
            const int64_t next_expected = static_cast<int64_t>(dropped.last_confirmed_frame) + int64_t{1};
            const int64_t ingest_end = std::min(latest64, ring_limit);
            if (first_frame <= next_expected) {
                for (int64_t f = next_expected; f <= ingest_end; ++f) {
                    const size_t idx = static_cast<size_t>(f - first_frame);
                    on_remote_input(dropped, static_cast<int>(pkt.dropped_slot), static_cast<int32_t>(f),
                                    pkt.inputs[idx]);
                }
                drain_pending_claim_inputs(dropped, static_cast<int>(pkt.dropped_slot));
            } else {
                const int64_t max_buf_frame =
                    std::min(ring_limit, next_expected + static_cast<int64_t>(kInputHistoryCapacity) - int64_t{1});
                const int64_t end_f = std::min(latest64, max_buf_frame);
                for (int64_t f = first_frame; f <= end_f; ++f) {
                    const size_t idx = static_cast<size_t>(f - first_frame);
                    const int32_t f32 = static_cast<int32_t>(f);
                    InputSlot& dst = dropped.pending_claim_inputs[static_cast<size_t>(f32) & kInputHistoryMask];
                    dst.frame = f32;
                    dst.input = pkt.inputs[idx];
                }
            }
        }

        const bool had_newer_local = (dropped.last_confirmed_frame > pkt.claim_frame);
        dropped.disconnected = true;
        dropped.disconnect_frame = std::max(dropped.disconnect_frame, dropped.last_confirmed_frame);
        mark_disconnected_mispredictions(dropped);
        if (had_newer_local || !dropped.sent_disconnect_claim) {
            broadcast_disconnect_claim(static_cast<int>(pkt.dropped_slot), now_us);
        }
        return true;
    }
    case PacketType::kHandshake:
    case PacketType::kHandshakeAck:
    case PacketType::kGameSetupAction:
    case PacketType::kMatchSetupChunk:
    case PacketType::kSetupBarrier:
    case PacketType::kSetupBarrierAck:
    case PacketType::kRecoveryDigest:
    case PacketType::kSetupHeartbeat:
        // Handled by RollbackTransport / GameSetupSession; ignore cleanly if a late control packet arrives mid-match.
        return true;
    default:
        return false;
    }
}

bool RollbackSession::accept_late_input(int slot, int32_t frame, InputBlob* out_confirmed) noexcept {
    if (slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot) return false;
    if (frame != current_frame_ - 1) return false;
    PeerState& peer = storage_->peers[static_cast<size_t>(slot)];
    if (frame > peer.last_confirmed_frame) return false;
    const InputSlot& conf = peer.confirmed[static_cast<size_t>(frame) & kInputHistoryMask];
    if (conf.frame != frame) return false;
    if (out_confirmed) *out_confirmed = conf.input;
    if (peer.first_mispredicted_frame < 0) return true;
    if (peer.first_mispredicted_frame == frame) {
        // Update simulated slot to match confirmed so no rollback triggers for this frame.
        peer.simulated[static_cast<size_t>(frame) & kInputHistoryMask] = conf;
        peer.first_mispredicted_frame = -1;
        ++late_inputs_accepted_;
        return true;
    }
    return false;
}

void RollbackSession::record_confirmed_checksum(int32_t frame, uint64_t state_hash, uint32_t gameplay_crc) noexcept {
    if (frame < 0) return;
    ChecksumEntry& e = storage_->local_checksums[static_cast<size_t>(frame) % kChecksumHistorySize];
    e.frame = frame;
    e.state_hash = state_hash;
    e.gameplay_crc = gameplay_crc;

    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        if (!storage_->peers[static_cast<size_t>(i)].active) continue;
        check_checksum_match(i, frame);
    }

    if (frame % cfg_.desync_check_interval == 0) {
        WirePacket pkt{};
        pkt.type = PacketType::kChecksum;
        pkt.session_id = cfg_.session_id;
        pkt.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
        pkt.checksum_frame = frame;
        pkt.state_hash = state_hash;
        pkt.gameplay_crc = gameplay_crc;
        enqueue_broadcast_packet(pkt);
    }
}

void RollbackSession::check_checksum_match(int slot, int32_t frame) noexcept {
    if (desync_.detected || frame < 0) return;
    const ChecksumEntry& loc = storage_->local_checksums[static_cast<size_t>(frame) % kChecksumHistorySize];
    if (loc.frame != frame) return;
    const PeerState& peer = storage_->peers[static_cast<size_t>(slot)];
    const ChecksumEntry& rem = peer.remote_checksums[static_cast<size_t>(frame) % kChecksumHistorySize];
    if (rem.frame != frame) return;
    if (loc.state_hash != rem.state_hash || loc.gameplay_crc != rem.gameplay_crc) {
        desync_.detected = true;
        desync_.frame = frame;
        desync_.peer_slot = slot;
        desync_.local_hash = loc.state_hash;
        desync_.remote_hash = rem.state_hash;
        desync_.local_gameplay_crc = loc.gameplay_crc;
        desync_.remote_gameplay_crc = rem.gameplay_crc;
    }
}

void RollbackSession::refresh_peer_liveness(int slot, uint64_t now_us) noexcept {
    if (!storage_ || slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot) return;
    PeerState& peer = storage_->peers[static_cast<size_t>(slot)];
    if (peer.active && !peer.disconnected && peer.last_rx_us > 0u && now_us > peer.last_rx_us) {
        peer.last_rx_us = now_us;
    }
}

void RollbackSession::tick_network(uint64_t now_us) noexcept {
    constexpr uint64_t kPingIntervalUs = 250'000ull;       // 4 Hz ping cadence
    constexpr uint64_t kRetransmitIntervalUs = 22'000ull;  // > 1 full 59.94 Hz frame (prevents double-UDP rate)
    constexpr uint64_t kLocalStallGraceUs = 1'000'000ull;  // > 1s local freeze / Alt-Tab / shader hitch grace

    // LOCAL_STALL_GRACE: if our own process stalled > 1s between ticks, reset peer last_rx_us
    // so healthy remote peers are not falsely timed out upon wakeup.
    if (last_tick_network_us_ != 0 && now_us > last_tick_network_us_ &&
        (now_us - last_tick_network_us_) > kLocalStallGraceUs) {
        for (int i = 0; i < cfg_.num_players; ++i) {
            if (i == cfg_.local_slot) continue;
            PeerState& p = storage_->peers[static_cast<size_t>(i)];
            if (p.active && !p.disconnected && p.last_rx_us > 0) {
                p.last_rx_us = now_us;
            }
        }
    }
    last_tick_network_us_ = now_us;

    std::array<bool, kMaxPlayers> ping_mask{};
    bool any_ping = false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& peer = storage_->peers[static_cast<size_t>(i)];
        if (!peer.active || peer.disconnected) continue;

        if (peer.last_rx_us > 0 && cfg_.disconnect_timeout_us > 0 &&
            now_us > peer.last_rx_us && (now_us - peer.last_rx_us) >= cfg_.disconnect_timeout_us) {
            peer.disconnected = true;
            peer.disconnect_frame = peer.last_confirmed_frame;
            mark_disconnected_mispredictions(peer);
            if (cfg_.num_players > 2) {
                broadcast_disconnect_claim(i, now_us);
            }
            continue;
        }

        // In 3P-8P broadcast mode, emit a lightweight per-peer kInputAck at 20 Hz (50ms,
        // strictly below submit_local_input's 66.7ms remote_adv freshness window) during startup,
        // skew > 0.25f, slow-peer following, or stalls, and 4 Hz in calm steady state.
        if (cfg_.num_players >= 3 && peer.last_confirmed_frame >= 0) {
            const float adv_now = effective_local_advantage(peer, now_us);
            const bool active_skew =
                (current_frame_ <= 180 || std::fabs(adv_now) > 0.25f ||
                 any_peer_behind() || following_peer_ || last_step_stalled_);
            const uint64_t adv_cadence_us = active_skew ? 50'000ull : kPingIntervalUs;
            if (peer.last_adv_ack_tx_us == 0u ||
                (now_us >= peer.last_adv_ack_tx_us && (now_us - peer.last_adv_ack_tx_us) >= adv_cadence_us)) {
                WirePacket ack{};
                ack.type = PacketType::kInputAck;
                ack.session_id = cfg_.session_id;
                ack.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
                ack.header_flags = local_status_flags();
                ack.ack_frame = peer.last_confirmed_frame;
                ack.remote_adv_q8 = clamp_adv_q8(adv_now);
                ack.timestamp_us = now_us;
                enqueue_packet(i, ack);
                peer.last_adv_ack_tx_us = now_us;
            }
        }

        // Pre-Frame-0 fast ping cadence (85ms, comfortably > 50ms PongFilter even under -35ms jitter)
        // until 5 genuine kPong samples land per peer, then 4 Hz (250ms) steady state.
        constexpr uint64_t kPreMatchPingIntervalUs = 85'000ull;
        const uint64_t ping_interval_us =
            (current_frame_ == 0 && peer.pong_samples < 5u) ? kPreMatchPingIntervalUs : kPingIntervalUs;
        if (peer.last_ping_tx_us == 0 ||
            (now_us >= peer.last_ping_tx_us && now_us - peer.last_ping_tx_us >= ping_interval_us)) {
            ping_mask[static_cast<size_t>(i)] = true;
            any_ping = true;
            peer.last_ping_tx_us = now_us;
        }

        // Retransmit unacked local inputs only when stalled or idle >= 22 ms (> 1 frame),
        // preventing double-UDP transmission on top of 60 Hz submit_local_input().
        if (last_local_submitted_frame_ >= 0 && peer.last_acked_by_peer < last_local_submitted_frame_ &&
            (peer.last_input_tx_us == 0 ||
             (now_us >= peer.last_input_tx_us && (now_us - peer.last_input_tx_us) >= kRetransmitIntervalUs))) {
            send_input_bundle_to_peer(i, now_us);
        }
    }

    if (any_ping) {
        WirePacket ping{};
        ping.type = PacketType::kPing;
        ping.session_id = cfg_.session_id;
        ping.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
        ping.header_flags = local_status_flags();
        ping.timestamp_us = now_us;
        enqueue_broadcast_packet(ping, &ping_mask);
    }
}

InputBlob RollbackSession::resolve_input_for_frame(PeerState& peer, int32_t frame, bool record_simulated) noexcept {
    InputBlob chosen = neutral_input();
    bool used_early = false;
    if (frame <= peer.last_confirmed_frame) {
        const InputSlot& s = peer.confirmed[static_cast<size_t>(frame) & kInputHistoryMask];
        if (s.frame == frame) {
            chosen = s.input;
        }
    } else if (peer.disconnected) {
        chosen = neutral_input();
        chosen.flags = kInputFlagDisconnected;
    } else {
        if (cfg_.enable_early_inputs && peer.early_judge.trusted()) {
            if (const auto* pred = peer.early_buf.best(frame, peer.last_confirmed_frame)) {
                chosen.data = pred->data;
                chosen.flags = kInputFlagConnected;
                used_early = true;
                ++peer.early_predictions_used;
            }
        }
        if (!used_early && peer.last_confirmed_frame >= 0) {
            const InputSlot& prev = peer.confirmed[static_cast<size_t>(peer.last_confirmed_frame) & kInputHistoryMask];
            if (prev.frame == peer.last_confirmed_frame) {
                chosen = prev.input;
                if (cfg_.classifier && cfg_.classifier->predict_next) {
                    const uint8_t* prev2_ptr = nullptr;
                    if (peer.last_confirmed_frame >= 1) {
                        const int32_t prev2_f = peer.last_confirmed_frame - 1;
                        const InputSlot& prev2 = peer.confirmed[static_cast<size_t>(prev2_f) & kInputHistoryMask];
                        if (prev2.frame == prev2_f) {
                            prev2_ptr = prev2.input.data.data();
                        }
                    }
                    cfg_.classifier->predict_next(prev2_ptr, prev.input.data.data(), chosen.data.data());
                }
            }
        }
    }

    if (record_simulated) {
        const size_t idx = static_cast<size_t>(frame) & kInputHistoryMask;
        InputSlot& sim = peer.simulated[idx];
        sim.frame = frame;
        sim.input = chosen;
        if (used_early) {
            peer.applied_early[idx].frame = frame;
            peer.applied_early[idx].data = chosen.data;
        } else if (frame > peer.last_confirmed_frame && peer.applied_early[idx].frame == frame) {
            peer.applied_early[idx].frame = -1;
        }
    }
    return chosen;
}

bool RollbackSession::has_peer_checksum(int slot, int32_t frame) const noexcept {
    if (slot < 0 || slot >= cfg_.num_players || slot == cfg_.local_slot || frame < 0) return false;
    const PeerState& peer = storage_->peers[static_cast<size_t>(slot)];
    if (!peer.active) return false;
    const ChecksumEntry& rem = peer.remote_checksums[static_cast<size_t>(frame) % kChecksumHistorySize];
    return rem.frame == frame;
}

void RollbackSession::resend_confirmed_checksum(int32_t frame, bool only_missing) noexcept {
    if (frame < 0) return;
    const ChecksumEntry& loc = storage_->local_checksums[static_cast<size_t>(frame) % kChecksumHistorySize];
    if (loc.frame != frame) return;
    WirePacket pkt{};
    pkt.type = PacketType::kChecksum;
    pkt.session_id = cfg_.session_id;
    pkt.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
    pkt.checksum_frame = frame;
    pkt.state_hash = loc.state_hash;
    pkt.gameplay_crc = loc.gameplay_crc;
    std::array<bool, kMaxPlayers> mask{};
    bool any = false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        if (!storage_->peers[static_cast<size_t>(i)].active || storage_->peers[static_cast<size_t>(i)].disconnected) continue;
        if (only_missing && has_peer_checksum(i, frame)) continue;
        mask[static_cast<size_t>(i)] = true;
        any = true;
    }
    if (any) {
        enqueue_broadcast_packet(pkt, &mask);
    }
}

StepPlan RollbackSession::plan_step(uint64_t now_us, bool allow_advance) noexcept {
    StepPlan plan{};
    plan.desync = desync_;

    // 1. Find earliest mispredicted frame across all remote peers.
    int32_t min_mispred = -1;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& peer = storage_->peers[static_cast<size_t>(i)];
        if (!peer.active) continue;
        if (peer.first_mispredicted_frame >= 0 && peer.first_mispredicted_frame < current_frame_) {
            if (min_mispred < 0 || peer.first_mispredicted_frame < min_mispred) {
                min_mispred = peer.first_mispredicted_frame;
            }
        }
    }

    if (min_mispred >= 0) {
        const int32_t clamped_min = std::max(min_mispred, current_frame_ - cfg_.max_rollback);
        const int32_t resim_frames = current_frame_ - clamped_min;
        plan.need_rollback = true;
        plan.rollback_target_frame = clamped_min;
        plan.resim_count = resim_frames;

        ++total_rollbacks_;
        max_rollback_depth_ = std::max<uint64_t>(max_rollback_depth_, static_cast<uint64_t>(resim_frames));
        total_resim_frames_ += static_cast<uint64_t>(resim_frames);

        for (int i = 0; i < cfg_.num_players; ++i) {
            if (i == cfg_.local_slot) continue;
            PeerState& peer = storage_->peers[static_cast<size_t>(i)];
            if (peer.first_mispredicted_frame >= 0 && peer.first_mispredicted_frame < current_frame_) {
                ++peer.rollbacks_caused;
                peer.first_mispredicted_frame = -1;
            }
        }

        for (int32_t f = clamped_min; f < current_frame_; ++f) {
            FrameInputBlobs& step = plan.steps[static_cast<size_t>(plan.step_count++)];
            step.frame = f;
            step.is_resim = true;
            // All past resimulated frames can skip presentation/render; the new frame (if not stalled)
            // renders at full native fidelity. If stalled on this tick, render the last resim frame.
            step.render_skip = true;
            for (int p = 0; p < cfg_.num_players; ++p) {
                step.slots[static_cast<size_t>(p)] = resolve_input_for_frame(storage_->peers[static_cast<size_t>(p)], f, true);
            }
        }
    }

    // 2. If advancing is suppressed (draining final frame), finalize resim plan only.
    if (!allow_advance) {
        if (plan.step_count > 0) {
            plan.steps[static_cast<size_t>(plan.step_count - 1)].render_skip = false;
        }
        return plan;
    }

    // 3. Check rollback-window wall and local input readiness before advancing current_frame_.
    const int32_t conf = confirmed_frame();
    const bool hit_rollback_wall = (current_frame_ - conf) > cfg_.max_rollback;
    const PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    const bool have_local = (current_frame_ <= local.last_confirmed_frame);

    if (hit_rollback_wall || !have_local) {
        plan.stalled = true;
        plan.advance_new_frame = false;
        last_step_stalled_ = true;
        ++total_stalls_;
        if (hit_rollback_wall) {
            update_peer_follow(now_us);
        }
        if (plan.step_count > 0) {
            plan.steps[static_cast<size_t>(plan.step_count - 1)].render_skip = false;
        }
        return plan;
    }

    // 4. When a live frame follows rollback resimulations:
    //    - skip_final_resim_draw=true (60 FPS, interpolation OFF): keep the final re-run
    //      render-skipped too because the upcoming live frame immediately renders its own picture.
    //    - skip_final_resim_draw=false (high-FPS interpolation ON or SM4SHNET_RESIM_HIDE=0):
    //      draw the final re-run (f == current_frame_ - 1) so frame interpolation has an exact
    //      previous-frame baseline.
    if (plan.need_rollback && plan.resim_count > 0) {
        if (cfg_.skip_final_resim_draw) {
            ++final_resim_draws_skipped_;
        } else {
            plan.steps[static_cast<size_t>(plan.resim_count - 1)].render_skip = false;
            plan.steps[static_cast<size_t>(plan.resim_count - 1)].render_no_present = true;
        }
    }

    // 5. Plan the new live frame (always rendered natively, never render-skipped).
    FrameInputBlobs& live = plan.steps[static_cast<size_t>(plan.step_count++)];
    live.frame = current_frame_;
    live.is_resim = false;
    live.render_skip = false;
    for (int p = 0; p < cfg_.num_players; ++p) {
        live.slots[static_cast<size_t>(p)] =
            resolve_input_for_frame(storage_->peers[static_cast<size_t>(p)], current_frame_, true);
    }

    plan.advance_new_frame = true;
    plan.new_frame = current_frame_;
    ++current_frame_;
    if (following_peer_) ++followed_frames_;
    update_peer_follow(now_us);
    last_frame_step_us_ = now_us;
    last_step_stalled_ = false;
    return plan;
}

void RollbackSession::push_outbox_raw(int target_slot, const uint8_t* data, size_t len) noexcept {
    if (!data || len == 0u || len > kMaxDatagramBytes) return;
    FixedDatagram& slot = storage_->outbox_ring.push_overwrite();
    slot.target_slot = target_slot;
    slot.len = static_cast<uint16_t>(len);
    std::memcpy(slot.bytes.data(), data, len);
}

size_t RollbackSession::drain_outgoing_cb(void* ctx, OutgoingPacketCallback cb) noexcept {
    if (storage_->outbox_ring.empty() || !cb) return 0u;

    const size_t n = storage_->outbox_ring.size();
    const size_t head = storage_->outbox_ring.head_raw();
    storage_->outbox_ring.consume(n);

    bool any_bundle_peer = false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i != cfg_.local_slot && peer_supports_bundling(i)) {
            any_bundle_peer = true;
            break;
        }
    }

    size_t emitted = 0u;
    if (!any_bundle_peer) {
        for (size_t i = 0u; i < n; ++i) {
            const FixedDatagram& item = storage_->outbox_ring.at_raw(head + i);
            cb(ctx, item.target_slot, item.bytes.data(), item.len);
            ++emitted;
        }
        return emitted;
    }

    constexpr size_t kMaxSlotQueue = 64u;
    std::array<std::array<uint16_t, kMaxSlotQueue>, kMaxPlayers> slot_idx{};
    std::array<uint8_t, kMaxPlayers> slot_cnt{};
    for (size_t i = 0u; i < n; ++i) {
        const size_t ring_pos = (head + i) & FixedRing<FixedDatagram, kOutboxCapacity>::kMask;
        const FixedDatagram& item = storage_->outbox_ring.at_raw(ring_pos);
        if (item.target_slot < 0 || item.target_slot >= kMaxPlayers) continue;
        const size_t s = static_cast<size_t>(item.target_slot);
        if (slot_cnt[s] < kMaxSlotQueue) {
            slot_idx[s][slot_cnt[s]++] = static_cast<uint16_t>(ring_pos);
        } else {
            cb(ctx, item.target_slot, item.bytes.data(), item.len);
            ++emitted;
        }
    }

    std::array<uint8_t, kMaxDatagramBytes> bundled{};
    for (int slot = 0; slot < cfg_.num_players; ++slot) {
        const size_t cnt = slot_cnt[static_cast<size_t>(slot)];
        if (cnt == 0u) continue;
        const auto& idxs = slot_idx[static_cast<size_t>(slot)];
        if (cnt == 1u || !peer_supports_bundling(slot)) {
            for (size_t k = 0u; k < cnt; ++k) {
                const FixedDatagram& item = storage_->outbox_ring.at_raw(idxs[k]);
                cb(ctx, slot, item.bytes.data(), item.len);
                ++emitted;
            }
            continue;
        }

        size_t i = 0u;
        while (i < cnt) {
            const FixedDatagram& first = storage_->outbox_ring.at_raw(idxs[i]);
            if (first.len <= kWireHeaderBytes + kWireCrcBytes ||
                static_cast<PacketType>(first.bytes[5]) == PacketType::kBundle) {
                cb(ctx, slot, first.bytes.data(), first.len);
                ++emitted;
                ++i;
                continue;
            }

            size_t chunk_end = i;
            size_t payload_bytes = 0u;
            while (chunk_end < cnt && (chunk_end - i) < kMaxBundledMessages) {
                const FixedDatagram& cur = storage_->outbox_ring.at_raw(idxs[chunk_end]);
                if (cur.len <= kWireHeaderBytes + kWireCrcBytes ||
                    static_cast<PacketType>(cur.bytes[5]) == PacketType::kBundle) {
                    break;
                }
                const size_t body_len = static_cast<size_t>(cur.len) - kWireHeaderBytes - kWireCrcBytes;
                const size_t entry_len = kBundleSubHeaderBytes + body_len;
                if (kWireHeaderBytes + payload_bytes + entry_len + kWireCrcBytes > kMaxDatagramBytes) {
                    break;
                }
                payload_bytes += entry_len;
                ++chunk_end;
            }

            const size_t chunk_count = chunk_end - i;
            if (chunk_count <= 1u) {
                cb(ctx, slot, first.bytes.data(), first.len);
                ++emitted;
                ++i;
                continue;
            }

            wire::WireWriter bw(bundled.data(), bundled.size());
            bw.write_u32_be(kPacketMagic);
            bw.write_u8(kProtocolVersion);
            bw.write_u8(static_cast<uint8_t>(PacketType::kBundle));
            bw.write_u8(first.bytes[6]);
            bw.write_u8(0u);
            bw.write_bytes(first.bytes.data() + 8u, 8u);

            for (size_t k = i; k < chunk_end; ++k) {
                const FixedDatagram& cur = storage_->outbox_ring.at_raw(idxs[k]);
                const size_t body_len = static_cast<size_t>(cur.len) - kWireHeaderBytes - kWireCrcBytes;
                bw.write_u8(cur.bytes[5]);
                bw.write_u8(cur.bytes[7]);
                bw.write_u16_be(static_cast<uint16_t>(body_len));
                bw.write_bytes(cur.bytes.data() + kWireHeaderBytes, body_len);
            }
            const uint32_t crc = compute_crc32(bundled.data(), bw.pos());
            bw.write_u32_be(crc);

            cb(ctx, slot, bundled.data(), bw.pos());
            ++emitted;
            ++bundled_datagrams_tx_;
            bundled_messages_tx_ += static_cast<uint64_t>(chunk_count);
            i = chunk_end;
        }
    }
    return emitted;
}

size_t RollbackSession::poll_outgoing(std::span<FixedDatagram> out) noexcept {
    if (out.empty()) return 0u;
    struct State {
        FixedDatagram* dst;
        size_t cap;
        size_t written;
    } st{out.data(), out.size(), 0u};
    drain_outgoing_cb(&st, [](void* ctx, int slot, const uint8_t* data, size_t len) {
        auto* s = static_cast<State*>(ctx);
        if (s->written >= s->cap || len > kMaxDatagramBytes) return;
        FixedDatagram& p = s->dst[s->written++];
        p.target_slot = slot;
        p.len = static_cast<uint16_t>(len);
        std::memcpy(p.bytes.data(), data, len);
    });
    return st.written;
}

float RollbackSession::frames_ahead() const noexcept {
    constexpr float kAheadOfSomePeer = 0.5f;
    bool found = false;
    float most = 0.0f;
    float least = 0.0f;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected || p.advantage.count == 0) continue;
        const float adv = p.advantage.average();
        most = found ? std::max(most, adv) : adv;
        least = found ? std::min(least, adv) : adv;
        found = true;
    }
    if (!found) return 0.0f;
    return (most > kAheadOfSomePeer) ? most : least;
}

int32_t RollbackSession::recommended_pace_delta_us() const noexcept {
    if (!cfg_.enable_time_sync || (following_peer_ && follow_speed_ < 0.999)) return 0;
    const float ahead = frames_ahead();

    // Measure worst active peer jitter (from both pong jitter_ms and AdvantageWindow MAD spread)
    // to widen the steady-state deadband smoothly up to BrawlOnline's +8 ms (+0.48f) on jittery WAN links
    // while keeping clean LAN links tightly locked inside +/-0.15f.
    float worst_jitter_frames = 0.0f;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        const float pong_jf = p.jitter_ms / 16.683333f;
        worst_jitter_frames = std::max(worst_jitter_frames, std::max(pong_jf, p.advantage.spread()));
    }

    // BrawlOnline / Slippi battle-tested drift controller (GameplaySession.cpp:7504-7665):
    // - Startup window (frames 0..120): smooth proportional alignment up to +/-500 us/f
    //   (working alongside HardTimeSync for large startup skew without audio drag).
    // - Steady state (frame > 120): strictly hard-capped at -0.5% (+83 us/f = 59.64 FPS)
    //   and +1.0% (-167 us/f = 60.54 FPS). Transient network lag, jitter, packet loss, and
    //   ping spikes are absorbed cleanly by rollback at steady 59.94 FPS rather than braking
    //   to 55 FPS or yoyoing into 66 FPS catch-up bursts.
    constexpr float kSteadyMaxSlowUs = 83.0f;      // -0.5% of 16683 us (MAX_SLOW_DOWN = 0.005)
    constexpr float kSteadyMaxFastUs = 167.0f;     // +1.0% of 16683 us (MAX_SPEED_UP  = 0.010)
    constexpr float kStartupMaxDeltaUs = 500.0f;   // +/-3.0% during 3..2..1..GO! startup only

    if (current_frame_ <= 120) {
        constexpr float kStartupDeadband = 0.05f;
        constexpr float kStartupGainUs = 600.0f;
        if (ahead > kStartupDeadband) {
            const float us = std::clamp((ahead - kStartupDeadband) * kStartupGainUs, 0.0f, kStartupMaxDeltaUs);
            return static_cast<int32_t>(std::lround(us));
        }
        if (ahead < -kStartupDeadband && !last_step_stalled_) {
            const float us = std::clamp(((-ahead) - kStartupDeadband) * kStartupGainUs, 0.0f, kStartupMaxDeltaUs);
            return -static_cast<int32_t>(std::lround(us));
        }
        return 0;
    }

    const float excess_jitter = std::max(0.0f, worst_jitter_frames - 0.25f);
    const float neg_deadband = 0.015f + std::clamp(excess_jitter * 0.15f, 0.0f, 0.10f); // [0.015 .. 0.115]
    const float pos_deadband = 0.12f + std::clamp(excess_jitter * 0.60f, 0.0f, 0.36f);  // [0.120 .. 0.480]

    if (ahead > pos_deadband) {
        // Clean links converge crystal clock skew tightly (< 0.15f); jittery links use
        // BrawlOnline's gentle 3-frame window slope. Normal play stays strictly <= +83 us/f (-0.5%).
        const float gain = (worst_jitter_frames > 0.45f) ? (kSteadyMaxSlowUs / 3.0f) : 800.0f;
        float us = std::clamp((ahead - pos_deadband) * gain, 0.0f, kSteadyMaxSlowUs);

        // Sustained non-closing live rollback-wall escape valve (report #440/#441/#442):
        // When a peer is actively sending packets (NOT a blackout) and is NOT closing the gap on
        // its own (e.g. VSync-locked 60 Hz peer after an OS hitch), yet smoothed EMA lead stays
        // pinned > +2.25f AND unconfirmed_gap stays >= max_rollback/2 (4 of 8) for >= 60 frames
        // (1.0s), smoothly glide up to +250 us/f (-1.5%, 59.05 FPS = 0.985x, strictly above the
        // 0.970x audio slow-pace threshold and keeping net audio ring drain <= 10 ms/s vs
        // AudioLatencyRing's -0.5% clamp -> zero audio pitch drop and zero reprime clicks),
        // shedding dangerous +4.0f wall lead 3x faster so jitter spikes stop causing hard stalls.
        constexpr uint16_t kWallPressureMinFrames = 60u;
        constexpr float kWallGuardAheadFloor = 2.25f;
        constexpr float kWallGuardMaxSlowUs = 250.0f; // -1.5% (59.05 FPS, zero pitch drop & zero audio reprime clicks)
        if (ahead > kWallGuardAheadFloor) {
            const int32_t wall_gap_threshold = std::max<int32_t>(3, cfg_.max_rollback - 4);
            int32_t worst_pressured_gap = 0;
            for (int i = 0; i < cfg_.num_players; ++i) {
                if (i == cfg_.local_slot) continue;
                const PeerState& p = storage_->peers[static_cast<size_t>(i)];
                if (!p.active || p.disconnected || p.wall_pressure_frames < kWallPressureMinFrames) continue;
                if (p.last_confirmed_frame < 0) continue;
                const int32_t gap = current_frame_ - p.last_confirmed_frame;
                if (gap >= wall_gap_threshold) {
                    worst_pressured_gap = std::max(worst_pressured_gap, gap);
                }
            }
            if (worst_pressured_gap >= wall_gap_threshold) {
                const float frac = std::clamp((ahead - kWallGuardAheadFloor) / 1.0f, 0.0f, 1.0f);
                const float wall_us = kSteadyMaxSlowUs + frac * (kWallGuardMaxSlowUs - kSteadyMaxSlowUs);
                us = std::max(us, wall_us);
            }
        }
        return static_cast<int32_t>(std::lround(us));
    }
    if (ahead < -neg_deadband && !last_step_stalled_) {
        const float behind = -ahead;
        const float gain = (worst_jitter_frames > 0.45f) ? (kSteadyMaxFastUs / 3.0f) : 1000.0f;
        const float us = std::clamp((behind - neg_deadband) * gain, 0.0f, kSteadyMaxFastUs);
        return -static_cast<int32_t>(std::lround(us));
    }
    return 0;
}

int RollbackSession::recommended_hard_sync_stall_frames() noexcept {
    constexpr int32_t kHardSyncInterval = 15;
    constexpr int32_t kHardSyncUntilFrame = 120;
    constexpr int kMaxSingleHardSyncStallFrames = 1;
    if (!cfg_.enable_time_sync || current_frame_ <= 0 || current_frame_ > kHardSyncUntilFrame)
        return 0;
    if ((current_frame_ % kHardSyncInterval) != 0)
        return 0;
    if (current_frame_ <= last_hard_sync_frame_)
        return 0;
    last_hard_sync_frame_ = current_frame_;
    const float ahead = frames_ahead();
    if (ahead <= 1.25f)
        return 0;
    // Cap each startup HardTimeSync tick to at most 1 extra frame (<= 33.4 ms) and spread
    // multi-frame catch-up across 15-frame ticks (frames 15..120, alongside +500 us/f startup
    // drift) so large initial skew or early peer hitches never trigger 67-84 ms wall freezes
    // or AudioLatencyRing underruns.
    const int stall_frames = std::clamp(
        static_cast<int>(std::floor(ahead)), 1, kMaxSingleHardSyncStallFrames);
    // Flush stale pre-stall advantage samples so 1-RTT delayed remote_adv feedback
    // cannot trigger back-to-back startup freeze storms or overshoot drift slowdown.
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (p.active && !p.disconnected) {
            p.advantage.reset();
        }
    }
    return stall_frames;
}

bool RollbackSession::consume_discrete_catchup_frame() noexcept {
    if (!cfg_.enable_time_sync || current_frame_ <= 120 || last_step_stalled_ ||
        local_behind_ || following_peer_ || any_peer_behind()) {
        discrete_catchup_remaining_ = 0;
        return false;
    }
    const float ahead = frames_ahead();
    if (ahead >= -0.6f) {
        discrete_catchup_remaining_ = 0;
        return false;
    }

    // BrawlOnline UpdateTimeSync parity (GameplaySession.cpp:7649-7682):
    // Arm a bounded catch-up batch (1..3 frames) on the TIME_SYNC_INTERVAL (30f = 500 ms)
    // cadence using elapsed-frame spacing rather than exact modulo so a stall or prepaid
    // re-entry on a multiple of 30 never skips a 500 ms catch-up window.
    constexpr int32_t kTimeSyncInterval = 30;
    constexpr int32_t kAdvanceEvery = 5;
    if (discrete_catchup_remaining_ <= 0 &&
        (last_discrete_eval_frame_ < 0 || (current_frame_ - last_discrete_eval_frame_) >= kTimeSyncInterval)) {
        last_discrete_eval_frame_ = current_frame_;
        float worst_jitter_frames = 0.0f;
        for (int i = 0; i < cfg_.num_players; ++i) {
            if (i == cfg_.local_slot) continue;
            const PeerState& p = storage_->peers[static_cast<size_t>(i)];
            if (!p.active || p.disconnected) continue;
            const float pong_jf = p.jitter_ms / 16.683333f;
            worst_jitter_frames = std::max(worst_jitter_frames, std::max(pong_jf, p.advantage.spread()));
        }
        const float trigger_ahead = -1.6f - std::clamp(worst_jitter_frames * 0.25f, 0.0f, 0.4f);
        if (ahead < trigger_ahead) {
            const int batch = static_cast<int>(std::floor((-ahead) - 0.6f)) + 1;
            discrete_catchup_remaining_ = std::clamp(batch, 1, 3);
        }
    }

    if (discrete_catchup_remaining_ > 0 && (current_frame_ - last_discrete_catchup_frame_) >= kAdvanceEvery) {
        last_discrete_catchup_frame_ = current_frame_;
        --discrete_catchup_remaining_;
        // Credit the immediate ~0.75-frame wall-clock jump (skipping sleep slack on a ~4 ms
        // live frame) into last_local_adv and AdvantageWindow so 1-RTT delayed remote_adv
        // feedback and slow alpha=0.10 EMA lag do not arm redundant catch-up batches.
        constexpr float kCatchupAdvCredit = 0.75f;
        for (int i = 0; i < cfg_.num_players; ++i) {
            if (i == cfg_.local_slot) continue;
            PeerState& p = storage_->peers[static_cast<size_t>(i)];
            if (!p.active || p.disconnected) continue;
            if (p.has_local_adv) {
                p.last_local_adv += kCatchupAdvCredit;
            }
            p.advantage.shift(kCatchupAdvCredit);
        }
        return true;
    }
    return false;
}

int32_t RollbackSession::pending_rollback_target_frame() const noexcept {
    int32_t min_mispred = -1;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& peer = storage_->peers[static_cast<size_t>(i)];
        if (!peer.active) continue;
        if (peer.first_mispredicted_frame >= 0 && peer.first_mispredicted_frame < current_frame_) {
            if (min_mispred < 0 || peer.first_mispredicted_frame < min_mispred) {
                min_mispred = peer.first_mispredicted_frame;
            }
        }
    }
    if (min_mispred < 0) return -1;
    return std::max(min_mispred, current_frame_ - cfg_.max_rollback);
}

int32_t RollbackSession::pending_rollback_frames() const noexcept {
    const int32_t target = pending_rollback_target_frame();
    if (target < 0 || target >= current_frame_) return 0;
    return current_frame_ - target;
}

bool RollbackSession::has_unconfirmed_remote_for_frame(int32_t frame) const noexcept {
    if (frame < 0) return false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        if (frame > p.last_confirmed_frame) return true;
    }
    return false;
}

int RollbackSession::active_remote_peer_count() const noexcept {
    int count = 0;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (p.active && !p.disconnected) ++count;
    }
    return count;
}

bool RollbackSession::all_remote_peers_confirmed_frame(int32_t frame) const noexcept {
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active) continue;
        if (p.last_confirmed_frame < frame) return false;
    }
    return true;
}

int RollbackSession::recommended_local_delay(DelayProfile profile) const noexcept {
    if (profile == DelayProfile::kFixed) {
        return std::clamp(cfg_.local_delay, 0, kMaxLocalDelay);
    }
    float worst_score = -1.0f;
    float worst_rtt_ms = 0.0f;
    float worst_jitter_ms = 0.0f;
    bool have_rtt = false;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected || p.rtt_ms <= 0.0f) continue;
        const float score = p.rtt_ms + 3.0f * p.jitter_ms;
        if (!have_rtt || score > worst_score) {
            worst_score = score;
            worst_rtt_ms = p.rtt_ms;
            worst_jitter_ms = p.jitter_ms;
            have_rtt = true;
        }
    }
    if (!have_rtt) return cfg_.local_delay;
    return compute_delay_for_profile(profile, worst_rtt_ms, worst_jitter_ms, cfg_.local_delay);
}

int RollbackSession::recommended_local_delay() const noexcept {
    return recommended_local_delay(cfg_.delay_profile);
}

int32_t RollbackSession::confirmed_frame() const noexcept {
    int32_t min_f = storage_->peers[static_cast<size_t>(cfg_.local_slot)].last_confirmed_frame;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        min_f = std::min(min_f, p.last_confirmed_frame);
    }
    return min_f;
}

bool RollbackSession::get_confirmed_frame_inputs(int32_t frame, FrameInputBlobs& out) const noexcept {
    if (frame < 0 || frame > confirmed_frame()) return false;
    out = FrameInputBlobs{};
    out.frame = frame;
    for (int i = 0; i < cfg_.num_players; ++i) {
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active) continue;
        if (p.disconnected && frame > p.last_confirmed_frame) {
            InputBlob disc = neutral_input();
            disc.flags = kInputFlagDisconnected;
            out.slots[static_cast<size_t>(i)] = disc;
            continue;
        }
        const InputSlot& sl = p.confirmed[static_cast<size_t>(frame) & kInputHistoryMask];
        if (sl.frame != frame) return false;
        out.slots[static_cast<size_t>(i)] = sl.input;
    }
    out.is_confirmed = true;
    return true;
}

SessionStats RollbackSession::stats() const noexcept {
    SessionStats s{};
    s.current_frame = current_frame_;
    s.confirmed_frame = confirmed_frame();
    s.total_rollbacks = total_rollbacks_;
    s.max_rollback_depth = max_rollback_depth_;
    s.total_resim_frames = total_resim_frames_;
    s.total_stalls = total_stalls_;
    s.dropped_malformed_packets = dropped_malformed_packets_;
    s.late_inputs_accepted = late_inputs_accepted_;
    s.final_resim_draws_skipped = final_resim_draws_skipped_;
    s.compressed_input_packets_tx = compressed_input_packets_tx_;
    s.compressed_input_bytes_saved = compressed_input_bytes_saved_;
    s.bundled_datagrams_tx = bundled_datagrams_tx_;
    s.bundled_messages_tx = bundled_messages_tx_;
    s.broadcast_packets_tx = broadcast_packets_tx_;
    s.early_piggyback_packets_tx = early_piggyback_packets_tx_;
    s.early_piggyback_packets_rx = early_piggyback_packets_rx_;
    s.early_piggyback_frames_confirmed = early_piggyback_frames_confirmed_;
    s.early_piggyback_acks_advanced = early_piggyback_acks_advanced_;
    s.early_piggyback_bytes_tx = early_piggyback_bytes_tx_;
    s.frames_ahead = frames_ahead();
    s.recommended_pace_delta_us = recommended_pace_delta_us();
    s.recommended_local_delay = recommended_local_delay();
    s.following_peer = following_peer_;
    s.follow_speed = recommended_speed_scale();
    s.estimated_peer_fps = peer_fps_;
    s.local_behind = local_behind_;
    s.any_peer_behind = any_peer_behind();
    s.remote_behind_mask = 0u;
    s.slowest_peer_slot = -1;
    s.slowest_peer_fps = 0.0;
    s.followed_frames = followed_frames_;
    s.own_late_frames = own_late_frames_;
    s.quality_cause = quality_cause();
    double best_slow_fps = std::numeric_limits<double>::infinity();
    for (int i = 0; i < cfg_.num_players; ++i) {
        const PeerState& p = storage_->peers[static_cast<size_t>(i)];
        PeerStats& ps = s.peers[static_cast<size_t>(i)];
        ps.connected = p.active && !p.disconnected;
        ps.disconnected = p.disconnected;
        ps.last_confirmed_frame = p.last_confirmed_frame;
        ps.last_acked_by_peer = p.last_acked_by_peer;
        ps.advantage_frames = p.advantage.average();
        ps.rtt_ms = p.rtt_ms;
        ps.jitter_ms = p.jitter_ms;
        ps.packets_rx = p.packets_rx;
        ps.packets_tx = p.packets_tx;
        ps.rollbacks_caused = p.rollbacks_caused;
        ps.early_predictions_used = p.early_predictions_used;
        ps.early_trusted = p.early_judge.trusted();
        ps.early_judge_bucket = p.early_judge.bucket();
        ps.early_worse_count = p.early_judge.worse_count();
        ps.behind_known = p.behind_known;
        ps.behind = p.behind;
        ps.inferred_behind = p.inferred_behind;
        ps.fps_hint = p.fps_hint;
        ps.observed_fps = p.observed_fps_ema;
        ps.capabilities = p.capabilities;
        ps.packet_loss_pct = std::max(p.rx_loss_ewma, p.tx_loss_ewma) * 100.0f;
        ps.adaptive_redundancy = p.adaptive_redundancy;
        ps.pong_samples = p.pong_samples;

        if (i != cfg_.local_slot && p.active && !p.disconnected &&
            ((p.behind_known && p.behind) || p.inferred_behind)) {
            s.remote_behind_mask |= static_cast<uint8_t>(1u << static_cast<unsigned>(i));
            const double hfps = (p.fps_hint > 0u) ? decode_fps_hint(p.fps_hint) : 0.0;
            const double pfps_est =
                (p.observed_fps_ema > 0.0) ? p.observed_fps_ema : ((hfps > 0.0) ? hfps : peer_fps_);
            if (pfps_est > 0.0 && pfps_est < best_slow_fps) {
                best_slow_fps = pfps_est;
                s.slowest_peer_slot = i;
                s.slowest_peer_fps = pfps_est;
            } else if (s.slowest_peer_slot < 0) {
                s.slowest_peer_slot = i;
                s.slowest_peer_fps = (pfps_est > 0.0) ? pfps_est : peer_fps_;
            }
        }
    }
    return s;
}

void RollbackSession::enqueue_packet(int target_slot, const WirePacket& pkt) noexcept {
    WirePacket copy = pkt;
    copy.seq = ++tx_seq_;
    std::array<uint8_t, kMaxDatagramBytes> wire{};
    size_t wire_len = 0u;
    if (encode_wire_packet(copy, wire, wire_len, cfg_.input_size)) {
        const size_t stride = input_wire_stride(cfg_.input_size);
        if (copy.type == PacketType::kInput && wire_len > 7u &&
            (wire[7] & kWireFlagCompressed) != 0u) {
            ++compressed_input_packets_tx_;
            const size_t raw_wire =
                kWireHeaderBytes + 11u + static_cast<size_t>(copy.input_count) * stride + kWireCrcBytes;
            if (raw_wire > wire_len) {
                compressed_input_bytes_saved_ += static_cast<uint64_t>(raw_wire - wire_len);
            }
        } else if (copy.type == PacketType::kEarlyInput && copy.has_early_piggyback) {
            ++early_piggyback_packets_tx_;
            const size_t legacy_early_wire =
                kWireHeaderBytes + early_packet_wire_bytes(cfg_.input_size) + kWireCrcBytes;
            if (wire_len > legacy_early_wire) {
                early_piggyback_bytes_tx_ += static_cast<uint64_t>(wire_len - legacy_early_wire);
            }
        }
        ++storage_->peers[static_cast<size_t>(target_slot)].packets_tx;
        push_outbox_raw(target_slot, wire.data(), wire_len);
    }
}

void RollbackSession::enqueue_broadcast_packet(const WirePacket& pkt,
                                               const std::array<bool, kMaxPlayers>* target_mask) noexcept {
    WirePacket copy = pkt;
    copy.seq = ++tx_seq_;
    std::array<uint8_t, kMaxDatagramBytes> encoded{};
    size_t encoded_len = 0u;
    if (!encode_wire_packet(copy, encoded, encoded_len, cfg_.input_size)) return;
    const size_t stride = input_wire_stride(cfg_.input_size);
    const bool is_compressed_input =
        (copy.type == PacketType::kInput && encoded_len > 7u && (encoded[7] & kWireFlagCompressed) != 0u);
    const size_t raw_wire =
        is_compressed_input
            ? (kWireHeaderBytes + 11u + static_cast<size_t>(copy.input_count) * stride + kWireCrcBytes)
            : 0u;
    const bool is_early_piggyback = (copy.type == PacketType::kEarlyInput && copy.has_early_piggyback);
    const size_t legacy_early_wire =
        kWireHeaderBytes + early_packet_wire_bytes(cfg_.input_size) + kWireCrcBytes;
    const uint64_t piggy_extra_bytes =
        (is_early_piggyback && encoded_len > legacy_early_wire)
            ? static_cast<uint64_t>(encoded_len - legacy_early_wire)
            : 0ull;
    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        if (target_mask && !(*target_mask)[static_cast<size_t>(i)]) continue;
        PeerState& p = storage_->peers[static_cast<size_t>(i)];
        if (!p.active || p.disconnected) continue;
        if (is_compressed_input) {
            ++compressed_input_packets_tx_;
            if (raw_wire > encoded_len) {
                compressed_input_bytes_saved_ += static_cast<uint64_t>(raw_wire - encoded_len);
            }
        } else if (is_early_piggyback) {
            ++early_piggyback_packets_tx_;
            early_piggyback_bytes_tx_ += piggy_extra_bytes;
        }
        ++p.packets_tx;
        push_outbox_raw(i, encoded.data(), encoded_len);
    }
}

void RollbackSession::broadcast_disconnect_claim(int dropped_slot, uint64_t now_us) noexcept {
    if (cfg_.num_players <= 2 || dropped_slot < 0 || dropped_slot >= cfg_.num_players ||
        dropped_slot == cfg_.local_slot) {
        return;
    }
    PeerState& dropped = storage_->peers[static_cast<size_t>(dropped_slot)];
    if (!dropped.active) return;
    constexpr uint64_t kDisconnectClaimCooldownUs = 250'000ull;
    if (now_us > 0ull && dropped.last_disconnect_claim_tx_us > 0ull &&
        now_us >= dropped.last_disconnect_claim_tx_us &&
        (now_us - dropped.last_disconnect_claim_tx_us) < kDisconnectClaimCooldownUs) {
        return;
    }
    if (now_us > 0ull) {
        dropped.last_disconnect_claim_tx_us = now_us;
    }
    dropped.sent_disconnect_claim = true;

    WirePacket claim{};
    claim.type = PacketType::kDisconnectClaim;
    claim.session_id = cfg_.session_id;
    claim.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
    claim.dropped_slot = static_cast<uint8_t>(dropped_slot);
    claim.claim_frame = std::max(dropped.last_confirmed_frame, dropped.disconnect_frame);
    claim.latest_frame = dropped.last_confirmed_frame;
    if (dropped.last_confirmed_frame >= 0) {
        const int32_t max_tail = std::min<int32_t>(max_raw_inputs_for_mtu(cfg_.input_size), dropped.last_confirmed_frame + 1);
        int32_t count = 0;
        for (int32_t k = 0; k < max_tail; ++k) {
            const int32_t f = dropped.last_confirmed_frame - k;
            const InputSlot& sl = dropped.confirmed[static_cast<size_t>(f) & kInputHistoryMask];
            if (sl.frame != f) break;
            ++count;
        }
        claim.input_count = static_cast<uint8_t>(count);
        const int32_t first = dropped.last_confirmed_frame - count + 1;
        for (int32_t i = 0; i < count; ++i) {
            const int32_t f = first + i;
            claim.inputs[static_cast<size_t>(i)] =
                dropped.confirmed[static_cast<size_t>(f) & kInputHistoryMask].input;
        }
    }
    enqueue_broadcast_packet(claim);
}

bool RollbackSession::send_broadcast_input_bundle(uint64_t now_us) noexcept {
    const PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    if (local.last_confirmed_frame < 0) return false;

    const int32_t latest = local.last_confirmed_frame;
    int32_t min_acked = latest;
    int32_t min_confirmed = std::numeric_limits<int32_t>::max();
    float min_adv = 0.0f;
    float max_adv = 0.0f;
    float sum_adv = 0.0f;
    int active_remotes = 0;
    bool all_compress = true;
    int32_t max_adaptive_k = 4;

    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        const PeerState& r = storage_->peers[static_cast<size_t>(i)];
        if (!r.active || r.disconnected) continue;
        min_acked = std::min(min_acked, r.last_acked_by_peer);
        min_confirmed = std::min(min_confirmed, r.last_confirmed_frame);
        if (!peer_supports_compression(i)) all_compress = false;
        const float adv = effective_local_advantage(r, now_us);
        if (active_remotes == 0) {
            min_adv = max_adv = adv;
        } else {
            min_adv = std::min(min_adv, adv);
            max_adv = std::max(max_adv, adv);
        }
        sum_adv += adv;
        ++active_remotes;
    }
    if (active_remotes < 2) return false;

    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& r = storage_->peers[static_cast<size_t>(i)];
        if (!r.active || r.disconnected) continue;
        const int32_t rk = compute_adaptive_redundancy(r, all_compress);
        r.adaptive_redundancy = static_cast<uint8_t>(rk);
        max_adaptive_k = std::max(max_adaptive_k, rk);
    }

    const int32_t raw_cap = max_raw_inputs_for_mtu(cfg_.input_size);
    const int32_t max_window = all_compress ? kMaxCompressedInputCount : raw_cap;
    const int64_t oldest_retained64 =
        std::max<int64_t>(0ll, static_cast<int64_t>(latest) - static_cast<int64_t>(kInputHistoryCapacity) + 1ll);
    const int64_t unacked_start64 = std::clamp<int64_t>(
        static_cast<int64_t>(min_acked) + 1ll, oldest_retained64, static_cast<int64_t>(latest) + 1ll);
    const int32_t unacked_start = static_cast<int32_t>(unacked_start64);
    if (static_cast<int64_t>(latest) - unacked_start64 + 1ll > static_cast<int64_t>(max_window)) {
        // One lagging peer exceeds the redundant window: fall back to per-peer bundles
        // so healthy peers keep receiving the newest frame without being held back.
        return false;
    }

    int32_t count = std::max(latest - unacked_start + 1, std::min<int32_t>(max_adaptive_k, latest + 1));
    count = std::clamp<int32_t>(count, 1, std::min<int32_t>(max_window, latest + 1));
    const int32_t first = latest - count + 1;

    WirePacket pkt{};
    pkt.type = PacketType::kInput;
    pkt.session_id = cfg_.session_id;
    pkt.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
    pkt.header_flags = local_status_flags();
    pkt.compress_inputs = all_compress;
    pkt.latest_frame = latest;
    pkt.ack_frame = (min_confirmed == std::numeric_limits<int32_t>::max()) ? -1 : min_confirmed;
    pkt.remote_adv_q8 =
        ((max_adv - min_adv) <= 0.25f) ? clamp_adv_q8(sum_adv / static_cast<float>(active_remotes))
                                       : kRemoteAdvOmitted;
    pkt.input_count = static_cast<uint8_t>(count);
    for (int32_t i = 0; i < count; ++i) {
        const int32_t f = first + i;
        pkt.inputs[static_cast<size_t>(i)] = local.confirmed[static_cast<size_t>(f) & kInputHistoryMask].input;
    }

    // Verify compressed broadcast >24 frames fits MTU; fall back to per-peer if incompressible.
    if (count > raw_cap) {
        std::array<uint8_t, kMaxDatagramBytes> probe{};
        size_t probe_len = 0u;
        if (!encode_wire_packet(pkt, probe, probe_len, cfg_.input_size)) {
            return false;
        }
    }

    for (int i = 0; i < cfg_.num_players; ++i) {
        if (i == cfg_.local_slot) continue;
        PeerState& r = storage_->peers[static_cast<size_t>(i)];
        if (!r.active || r.disconnected) continue;
        r.last_input_tx_us = now_us;
    }
    enqueue_broadcast_packet(pkt);
    ++broadcast_packets_tx_;
    return true;
}

void RollbackSession::send_input_bundle_to_peer(int target_slot, uint64_t now_us) noexcept {
    const PeerState& local = storage_->peers[static_cast<size_t>(cfg_.local_slot)];
    PeerState& remote = storage_->peers[static_cast<size_t>(target_slot)];
    if (local.last_confirmed_frame < 0) return;

    const bool use_compress = peer_supports_compression(target_slot);
    const int32_t adaptive_k = compute_adaptive_redundancy(remote, use_compress);
    remote.adaptive_redundancy = static_cast<uint8_t>(adaptive_k);
    const int32_t raw_cap = max_raw_inputs_for_mtu(cfg_.input_size);
    const int32_t max_window = use_compress ? kMaxCompressedInputCount : raw_cap;
    const int32_t latest = local.last_confirmed_frame;
    const int64_t oldest_retained64 =
        std::max<int64_t>(0ll, static_cast<int64_t>(latest) - static_cast<int64_t>(kInputHistoryCapacity) + 1ll);
    const int64_t unacked_start64 = std::clamp<int64_t>(
        static_cast<int64_t>(remote.last_acked_by_peer) + 1ll, oldest_retained64, static_cast<int64_t>(latest) + 1ll);
    const int32_t unacked_start = static_cast<int32_t>(unacked_start64);
    int32_t first = 0;
    int32_t count = 0;
    if (static_cast<int64_t>(latest) - unacked_start64 + 1ll > static_cast<int64_t>(max_window)) {
        // Anchor at the oldest unacked frame so a peer recovering from deep burst loss never hits a gap.
        first = unacked_start;
        count = max_window;
    } else {
        count = std::max(latest - unacked_start + 1, std::min<int32_t>(adaptive_k, latest + 1));
        count = std::clamp<int32_t>(count, 1, std::min<int32_t>(max_window, latest + 1));
        first = latest - count + 1;
    }

    WirePacket pkt{};
    pkt.type = PacketType::kInput;
    pkt.session_id = cfg_.session_id;
    pkt.sender_slot = static_cast<uint8_t>(cfg_.local_slot);
    pkt.header_flags = local_status_flags();
    pkt.compress_inputs = use_compress;
    pkt.ack_frame = remote.last_confirmed_frame;
    // Omit remote_adv_q8 while no packet arrived from this peer in > 2 nominal frames
    // (matching effective_local_advantage's fresh arrival window) so burst packet loss
    // never sends a fake loss-inflated advantage spike that tricks the peer into accelerating.
    const uint64_t adv_fresh_us =
        static_cast<uint64_t>(std::max<uint32_t>(cfg_.nominal_frame_period_us, 8000u)) * 2ull;
    const bool rx_fresh_for_adv =
        (remote.last_rx_us != 0u && now_us >= remote.last_rx_us && (now_us - remote.last_rx_us) <= adv_fresh_us);
    pkt.remote_adv_q8 =
        rx_fresh_for_adv ? clamp_adv_q8(effective_local_advantage(remote, now_us)) : kRemoteAdvOmitted;

    // If >24 incompressible frames exceed 512 B MTU, trim count cleanly while keeping `first` anchored.
    for (;;) {
        pkt.latest_frame = first + count - 1;
        pkt.input_count = static_cast<uint8_t>(count);
        for (int32_t i = 0; i < count; ++i) {
            const int32_t f = first + i;
            pkt.inputs[static_cast<size_t>(i)] = local.confirmed[static_cast<size_t>(f) & kInputHistoryMask].input;
        }
        if (count <= raw_cap) break;
        std::array<uint8_t, kMaxDatagramBytes> probe{};
        size_t probe_len = 0u;
        if (encode_wire_packet(pkt, probe, probe_len, cfg_.input_size)) break;
        count = std::max<int32_t>(raw_cap, count - 8);
    }

    remote.last_input_tx_us = now_us;
    enqueue_packet(target_slot, pkt);
}

} // namespace wiiunet
