// Standalone libwiiunet verification suite:
// 1. Strict 0-heap-allocation hot path proof via global operator new trap
// 2. 9-byte Smash 4 HPAD (input_size=8) byte-exact S4NT wire parity & spring-return prediction
// 3. 14-byte Cemu-Poyo GenericVpadWireInput (input_size=14) S4NT codec, piggyback, & convergence
// 4. Arbitrary input_size sweep (1..32) + malformed/truncated packet fuzzing
// 5. CrossplayDigestV2 pointer-independent equivalence & subsystem diff attribution + session_seed
// 6. RollbackTransport generic opaque peer_app_blobs (<=256B) & CrossplayV2 handshake
// 7. SM4R RelayClient HMAC-SHA256 token & packet codec verification

#include "wiiunet/crc32.h"
#include "wiiunet/early_input_core.h"
#include "wiiunet/nat_traversal.h"
#include "wiiunet/relay_client.h"
#include "wiiunet/rollback_core.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/smash4/hpad_policy.h"
#include "wiiunet/smash4/session_seed.h"
#include "wiiunet/transport.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Global operator new trap to prove strict 0-allocation rollback_core hot path
// ---------------------------------------------------------------------------
namespace {

std::atomic<bool> g_trap_allocs{false};
std::atomic<uint64_t> g_trapped_alloc_count{0};
std::atomic<uint64_t> g_trapped_alloc_bytes{0};

struct ScopedAllocTrap {
    ScopedAllocTrap() {
        g_trapped_alloc_count.store(0u, std::memory_order_seq_cst);
        g_trapped_alloc_bytes.store(0u, std::memory_order_seq_cst);
        g_trap_allocs.store(true, std::memory_order_seq_cst);
    }
    ~ScopedAllocTrap() {
        g_trap_allocs.store(false, std::memory_order_seq_cst);
    }
    uint64_t count() const { return g_trapped_alloc_count.load(std::memory_order_seq_cst); }
    uint64_t bytes() const { return g_trapped_alloc_bytes.load(std::memory_order_seq_cst); }
};

void record_alloc(size_t sz) noexcept {
    if (g_trap_allocs.load(std::memory_order_relaxed)) {
        g_trapped_alloc_count.fetch_add(1u, std::memory_order_relaxed);
        g_trapped_alloc_bytes.fetch_add(static_cast<uint64_t>(sz), std::memory_order_relaxed);
    }
}

} // namespace

void* operator new(size_t sz) {
    record_alloc(sz);
    void* p = std::malloc(sz ? sz : 1u);
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](size_t sz) {
    record_alloc(sz);
    void* p = std::malloc(sz ? sz : 1u);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------
namespace {

int g_failures = 0;

#define CHECK(expr)                                                                     \
    do {                                                                                \
        if (!(expr)) {                                                                  \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);      \
            ++g_failures;                                                               \
        }                                                                               \
    } while (0)

using namespace wiiunet;
using namespace wiiunet::smash4;

// ---------------------------------------------------------------------------
// Test 1: Strict 0-heap-alloc hot path proof across 240 frames (Smash 4 + VPAD)
// ---------------------------------------------------------------------------
void test_zero_alloc_hot_path() {
    static_assert(sizeof(RollbackSession) <= 1024u,
                  "RollbackSession must stay stack-friendly (<= 1 KiB) for multi-session arrays");
    SessionConfig cfg0{};
    cfg0.session_id = 0x57494955u;
    cfg0.local_slot = 0;
    cfg0.num_players = 2;
    cfg0.local_delay = 2;
    cfg0.max_rollback = 8;
    cfg0.input_size = kSmash4InputSize;
    cfg0.classifier = &smash4_hpad_classifier();
    cfg0.enable_early_inputs = true;
    cfg0.enable_early_piggyback = true;
    cfg0.enable_input_compression = true;
    cfg0.enable_packet_bundling = true;

    SessionConfig cfg1 = cfg0;
    cfg1.local_slot = 1;

    RollbackSession s0(cfg0);
    RollbackSession s1(cfg1);
    s0.set_all_peer_capabilities(kWireCapAll);
    s1.set_all_peer_capabilities(kWireCapAll);

    // Pre-allocate fixed stack staging buffers outside the trap.
    std::array<FixedDatagram, 64> out0{};
    std::array<FixedDatagram, 64> out1{};
    std::array<InputBlob, 12> sample_blobs{};
    std::array<uint8_t, kMaxDatagramBytes> codec_buf{};
    std::array<uint8_t, kMaxDatagramBytes> bundle_buf{};
    std::array<WirePacket, 4> sub_pkts{};
    std::array<WirePacket, 4> dec_pkts{};

    for (size_t i = 0; i < sample_blobs.size(); ++i) {
        Smash4Pad p{};
        p.buttons = static_cast<uint16_t>((i & 1u) ? kBtnA : kBtnB);
        p.sx = static_cast<int8_t>((i % 3u == 0u) ? 48 : -20);
        sample_blobs[i] = pack_smash4_blob(p);
    }

    uint64_t hash0 = 0x123456789ABCDEF0ull;
    uint64_t hash1 = 0x123456789ABCDEF0ull;
    int32_t last_hashed0 = -1;
    int32_t last_hashed1 = -1;
    uint64_t sim_state0 = 0xCAFEBABE11111111ull;
    uint64_t sim_state1 = 0xCAFEBABE11111111ull;

    {
        ScopedAllocTrap trap;

        // Exercise standalone codec / compression / bundle functions under 0-alloc trap.
        size_t comp_len = 0u;
        CHECK(compress_input_blobs(sample_blobs, kSmash4InputSize, codec_buf, comp_len));
        std::array<InputBlob, 12> decomp_blobs{};
        CHECK(decompress_input_blobs(std::span<const uint8_t>(codec_buf.data(), comp_len),
                                     sample_blobs.size(), kSmash4InputSize, decomp_blobs,
                                     &smash4_hpad_classifier()));
        for (size_t i = 0; i < sample_blobs.size(); ++i) {
            CHECK(decomp_blobs[i].equals(sample_blobs[i], kSmash4InputSize));
        }

        sub_pkts[0].type = PacketType::kPing;
        sub_pkts[0].session_id = cfg0.session_id;
        sub_pkts[0].sender_slot = 0;
        sub_pkts[0].timestamp_us = 100000ull;
        sub_pkts[1].type = PacketType::kChecksum;
        sub_pkts[1].session_id = cfg0.session_id;
        sub_pkts[1].sender_slot = 0;
        sub_pkts[1].checksum_frame = 5;
        sub_pkts[1].state_hash = 0xDEADBEEF12345678ull;
        size_t bundle_len = 0u;
        CHECK(encode_wire_bundle(cfg0.session_id, 0u, 1u,
                                 std::span<const WirePacket>(sub_pkts.data(), 2u),
                                 bundle_buf, bundle_len, kSmash4InputSize));
        size_t dec_count = 0u;
        CHECK(decode_wire_bundle(std::span<const uint8_t>(bundle_buf.data(), bundle_len),
                                 dec_pkts, dec_count, kSmash4InputSize, &smash4_hpad_classifier()));
        CHECK(dec_count == 2u);

        // Run 240 frames of 2P rollback + early input piggybacking + periodic loss.
        for (int32_t f = 0; f < 240; ++f) {
            const uint64_t now_us = static_cast<uint64_t>(f + 1) * 16683ull;

            Smash4Pad p0{};
            p0.buttons = ((f % 7) == 0) ? kBtnA : (((f % 11) == 0) ? kBtnX : 0u);
            p0.sx = static_cast<int8_t>(((f % 20) < 10) ? 50 : -50);
            p0.sy = static_cast<int8_t>((f % 15 == 0) ? 40 : 0);

            Smash4Pad p1{};
            p1.buttons = ((f % 5) == 0) ? kBtnB : 0u;
            p1.sx = static_cast<int8_t>(((f % 16) < 8) ? -48 : 48);
            p1.tl = ((f % 13) == 0) ? 100u : 0u;

            const InputBlob b0 = pack_smash4_blob(p0);
            const InputBlob b1 = pack_smash4_blob(p1);

            // Mid-frame early input suggestion with piggybacking
            if ((f % 3) == 0) {
                CHECK(s0.submit_local_early_input(f + cfg0.local_delay, static_cast<uint16_t>(f + 1),
                                                  std::span<const uint8_t>(b0.data.data(), kSmash4InputSize)));
                CHECK(s1.submit_local_early_input(f + cfg1.local_delay, static_cast<uint16_t>(f + 1),
                                                  std::span<const uint8_t>(b1.data.data(), kSmash4InputSize)));
            }

            CHECK(s0.submit_local_input(b0, now_us));
            CHECK(s1.submit_local_input(b1, now_us));
            s0.tick_network(now_us);
            s1.tick_network(now_us);

            const size_t n0 = s0.poll_outgoing(out0);
            const size_t n1 = s1.poll_outgoing(out1);

            // Drop every 11th packet on the wire to trigger real rollbacks & piggyback rescues!
            for (size_t i = 0; i < n0; ++i) {
                if (((static_cast<size_t>(f) + i) % 11u) == 3u) {
                    s1.peek_deferred_early_suggestion(out0[i].span(), 0);
                    continue;
                }
                (void)s1.on_packet_received(out0[i].span(), now_us + 8000ull, 0);
            }
            for (size_t i = 0; i < n1; ++i) {
                if (((static_cast<size_t>(f) + i) % 13u) == 5u) {
                    s0.peek_deferred_early_suggestion(out1[i].span(), 1);
                    continue;
                }
                (void)s0.on_packet_received(out1[i].span(), now_us + 8000ull, 1);
            }

            const StepPlan plan0 = s0.plan_step(now_us, true);
            const StepPlan plan1 = s1.plan_step(now_us, true);
            if (plan0.advance_new_frame || plan0.need_rollback) {
                sim_state0 ^= static_cast<uint64_t>(plan0.new_frame) * 0x9E3779B97F4A7C15ull;
            }
            if (plan1.advance_new_frame || plan1.need_rollback) {
                sim_state1 ^= static_cast<uint64_t>(plan1.new_frame) * 0x9E3779B97F4A7C15ull;
            }

            const int32_t cf0 = s0.confirmed_frame();
            for (int32_t hf = last_hashed0 + 1; hf <= cf0; ++hf) {
                FrameInputBlobs fi{};
                if (s0.get_confirmed_frame_inputs(hf, fi)) {
                    Xxh64 h(hash0 ^ static_cast<uint64_t>(hf));
                    h.update(fi.slots[0].data.data(), kSmash4InputSize);
                    h.update(fi.slots[1].data.data(), kSmash4InputSize);
                    hash0 = h.digest();
                    s0.record_confirmed_checksum(hf, hash0, static_cast<uint32_t>(hash0));
                    last_hashed0 = hf;
                }
            }
            const int32_t cf1 = s1.confirmed_frame();
            for (int32_t hf = last_hashed1 + 1; hf <= cf1; ++hf) {
                FrameInputBlobs fi{};
                if (s1.get_confirmed_frame_inputs(hf, fi)) {
                    Xxh64 h(hash1 ^ static_cast<uint64_t>(hf));
                    h.update(fi.slots[0].data.data(), kSmash4InputSize);
                    h.update(fi.slots[1].data.data(), kSmash4InputSize);
                    hash1 = h.digest();
                    s1.record_confirmed_checksum(hf, hash1, static_cast<uint32_t>(hash1));
                    last_hashed1 = hf;
                }
            }
        }

        CHECK(trap.count() == 0u);
        CHECK(trap.bytes() == 0u);
        if (trap.count() != 0u) {
            std::fprintf(stderr, "  Hot path leaked %llu allocs (%llu bytes)\n",
                         static_cast<unsigned long long>(trap.count()),
                         static_cast<unsigned long long>(trap.bytes()));
        }
    }

    CHECK(!s0.desync_info().detected);
    CHECK(!s1.desync_info().detected);
    CHECK(s0.confirmed_frame() >= 200);
    CHECK(s1.confirmed_frame() >= 200);
    CHECK(s0.stats().early_piggyback_packets_tx > 0u);
    CHECK(s1.stats().early_piggyback_packets_rx > 0u);
    (void)sim_state0;
    (void)sim_state1;
}

// ---------------------------------------------------------------------------
// Test 2: Byte-exact 9B Smash 4 HPAD S4NT wire parity & spring-return predict
// ---------------------------------------------------------------------------
void test_smash4_9b_parity_and_spring_return() {
    // 1. Legacy 16-byte early input body -> 16B hdr + 16B body + 4B crc = 36 bytes exact!
    WirePacket ep{};
    ep.type = PacketType::kEarlyInput;
    ep.session_id = 0x11223344u;
    ep.sender_slot = 0;
    ep.seq = 42;
    ep.early.frame = 100;
    ep.early.seq = 7;
    ep.early.flags = 0;
    Smash4Pad pad{};
    pad.buttons = kBtnA | kBtnZ;
    pad.sx = 44;
    pad.sy = -30;
    pad.cx = 25;
    pad.cy = -12;
    pad.tl = 90;
    pad.tr = 10;
    pack_smash4_pad(pad, ep.early.data.data());

    std::array<uint8_t, kMaxDatagramBytes> wire{};
    size_t wire_len = 0u;
    CHECK(encode_wire_packet(ep, wire, wire_len, kSmash4InputSize));
    CHECK(wire_len == 36u);

    WirePacket dec{};
    CHECK(decode_wire_packet(std::span<const uint8_t>(wire.data(), wire_len), dec,
                             kSmash4InputSize, &smash4_hpad_classifier()));
    CHECK(dec.type == PacketType::kEarlyInput);
    CHECK(dec.early.frame == 100);
    CHECK(dec.early.seq == 7);
    CHECK(unpack_smash4_pad(dec.early.data.data()) == pad);

    // 2. Raw kInput with 4 frames -> 16B hdr + 11B kInput hdr + 4*9B + 4B crc = 67 bytes exact!
    WirePacket ip{};
    ip.type = PacketType::kInput;
    ip.session_id = 0x11223344u;
    ip.sender_slot = 1;
    ip.seq = 9;
    ip.latest_frame = 3;
    ip.ack_frame = 2;
    ip.input_count = 4;
    ip.compress_inputs = false;
    for (uint8_t i = 0; i < 4u; ++i) {
        ip.inputs[i] = pack_smash4_blob(pad, static_cast<uint8_t>(i & 1u));
    }
    CHECK(encode_wire_packet(ip, wire, wire_len, kSmash4InputSize));
    CHECK(wire_len == 67u);

    WirePacket dec_ip{};
    CHECK(decode_wire_packet(std::span<const uint8_t>(wire.data(), wire_len), dec_ip,
                             kSmash4InputSize, &smash4_hpad_classifier()));
    CHECK(dec_ip.input_count == 4u);
    CHECK(unpack_smash4_blob(dec_ip.inputs[3]) == pad);
    CHECK(dec_ip.inputs[3].flags == 1u);

    // 3. Smart spring-return prediction through InputClassifierVTable::predict_next
    Smash4Pad p_prev2{};
    p_prev2.buttons = kBtnX | kBtnStart;
    p_prev2.sx = 45;
    p_prev2.cx = 30;
    p_prev2.tl = 80;
    Smash4Pad p_prev1{};
    p_prev1.buttons = kBtnX | kBtnStart;
    p_prev1.sx = 8;   // strictly decaying inward below settle_thresh(10) from >=30 -> settles to 0
    p_prev1.cx = 10;  // strictly decaying inward below 22 from >=22 -> settles to 0
    p_prev1.tl = 12;  // strictly decaying inward below 24 from >=48 -> settles to 0

    uint8_t b2[8]{}, b1[8]{}, pred[8]{};
    pack_smash4_pad(p_prev2, b2);
    pack_smash4_pad(p_prev1, b1);
    std::memcpy(pred, b1, 8u);
    smash4_hpad_classifier().predict_next(b2, b1, pred);
    const Smash4Pad out_p = unpack_smash4_pad(pred);
    CHECK(out_p.buttons == kBtnX); // kStart cleared, held kX preserved!
    CHECK(out_p.sx == 0);
    CHECK(out_p.cx == 0);
    CHECK(out_p.tl == 0u);
}

// ---------------------------------------------------------------------------
// Test 3: 14-byte Cemu-Poyo GenericVpadWireInput codec, piggyback & 2P match
// ---------------------------------------------------------------------------
void test_cemu_poyo_14b_vpad() {
    // 1. Legacy early packet size = 16B hdr + (6 + 14 + 2)B body + 4B crc = 42 bytes
    GenericVpadWireInput vp{};
    vp.buttons = 0x8000A501u;
    vp.lx = 29000;
    vp.ly = -15000;
    vp.rx = 12000;
    vp.ry = -25000;
    vp.tl = 160;
    vp.tr = 50;

    WirePacket ep{};
    ep.type = PacketType::kEarlyInput;
    ep.session_id = 0x504F594Fu; // "POYO"
    ep.sender_slot = 0;
    ep.early.frame = 55;
    ep.early.seq = 3;
    pack_vpad_input(vp, ep.early.data.data());

    std::array<uint8_t, kMaxDatagramBytes> wire{};
    size_t wire_len = 0u;
    CHECK(encode_wire_packet(ep, wire, wire_len, kGenericVpadInputSize));
    CHECK(wire_len == 42u);

    WirePacket dec{};
    CHECK(decode_wire_packet(std::span<const uint8_t>(wire.data(), wire_len), dec,
                             kGenericVpadInputSize, &generic_vpad_classifier()));
    CHECK(unpack_vpad_input(dec.early.data.data()) == vp);

    // 2. Full 2P rollback convergence with 14B WireInput, XOR-RLE stride 15, and InputSuggest v2
    SessionConfig cfg0{};
    cfg0.session_id = 0x504F594Fu;
    cfg0.local_slot = 0;
    cfg0.num_players = 2;
    cfg0.local_delay = 2;
    cfg0.max_rollback = 8;
    cfg0.input_size = kGenericVpadInputSize;
    cfg0.classifier = &generic_vpad_classifier();
    cfg0.enable_early_inputs = true;
    cfg0.enable_early_piggyback = true;
    cfg0.enable_input_compression = true;
    cfg0.enable_packet_bundling = true;

    SessionConfig cfg1 = cfg0;
    cfg1.local_slot = 1;

    RollbackSession s0(cfg0);
    RollbackSession s1(cfg1);
    s0.set_all_peer_capabilities(kWireCapAll);
    s1.set_all_peer_capabilities(kWireCapAll);

    // Deterministic ring of confirmed frame inputs to verify both peers execute identical inputs.
    std::vector<FrameInputBlobs> confirmed0(180);
    std::vector<FrameInputBlobs> confirmed1(180);
    std::array<FixedDatagram, 64> out0{}, out1{};

    for (int32_t f = 0; f < 180; ++f) {
        const uint64_t now_us = static_cast<uint64_t>(f + 1) * 16683ull;
        GenericVpadWireInput v0{};
        v0.buttons = (f % 4 == 0) ? 0x00008001u : 0u;
        v0.lx = static_cast<int16_t>((f % 12 < 6) ? 28000 : -28000);
        v0.ly = static_cast<int16_t>((f % 9 == 0) ? 22000 : 0);
        v0.tl = (f % 7 == 0) ? 150u : 0u;

        GenericVpadWireInput v1{};
        v1.buttons = (f % 6 == 0) ? 0x00004002u : 0u;
        v1.lx = static_cast<int16_t>((f % 10 < 5) ? -30000 : 30000);
        v1.ry = static_cast<int16_t>((f % 8 == 0) ? -24000 : 0);
        v1.tr = (f % 5 == 0) ? 160u : 0u;

        const InputBlob b0 = pack_vpad_blob(v0);
        const InputBlob b1 = pack_vpad_blob(v1);

        if ((f % 2) == 0) {
            (void)s0.submit_local_early_input(f + cfg0.local_delay, static_cast<uint16_t>(f + 1),
                                              std::span<const uint8_t>(b0.data.data(), kGenericVpadInputSize));
            (void)s1.submit_local_early_input(f + cfg1.local_delay, static_cast<uint16_t>(f + 1),
                                              std::span<const uint8_t>(b1.data.data(), kGenericVpadInputSize));
        }

        CHECK(s0.submit_local_input(b0, now_us));
        CHECK(s1.submit_local_input(b1, now_us));
        s0.tick_network(now_us);
        s1.tick_network(now_us);

        const size_t n0 = s0.poll_outgoing(out0);
        const size_t n1 = s1.poll_outgoing(out1);
        for (size_t i = 0; i < n0; ++i) {
            CHECK(out0[i].len <= kMaxDatagramBytes);
            if (((static_cast<size_t>(f) * 3u + i) % 7u) == 0u) continue; // ~14% loss
            (void)s1.on_packet_received(out0[i].span(), now_us + 5000ull, 0);
        }
        for (size_t i = 0; i < n1; ++i) {
            CHECK(out1[i].len <= kMaxDatagramBytes);
            if (((static_cast<size_t>(f) * 5u + i) % 7u) == 0u) continue; // ~14% loss
            (void)s0.on_packet_received(out1[i].span(), now_us + 5000ull, 1);
        }

        (void)s0.plan_step(now_us, true);
        (void)s1.plan_step(now_us, true);
    }

    // Drain final packets without loss so both peers converge to identical confirmed inputs.
    for (int extra = 0; extra < 16; ++extra) {
        const uint64_t now_us = static_cast<uint64_t>(181 + extra) * 16683ull;
        s0.tick_network(now_us);
        s1.tick_network(now_us);
        const size_t n0 = s0.poll_outgoing(out0);
        const size_t n1 = s1.poll_outgoing(out1);
        for (size_t i = 0; i < n0; ++i) (void)s1.on_packet_received(out0[i].span(), now_us, 0);
        for (size_t i = 0; i < n1; ++i) (void)s0.on_packet_received(out1[i].span(), now_us, 1);
    }

    const int32_t common_cf = std::min(s0.confirmed_frame(), s1.confirmed_frame());
    CHECK(common_cf >= 170);
    for (int32_t f = std::max(0, common_cf - 60); f <= common_cf; ++f) {
        FrameInputBlobs fi0{}, fi1{};
        CHECK(s0.get_confirmed_frame_inputs(f, fi0));
        CHECK(s1.get_confirmed_frame_inputs(f, fi1));
        CHECK(fi0.slots[0].equals(fi1.slots[0], kGenericVpadInputSize));
        CHECK(fi0.slots[1].equals(fi1.slots[1], kGenericVpadInputSize));
    }
    CHECK(s0.stats().compressed_input_packets_tx > 0u);
    CHECK(s0.stats().early_piggyback_packets_tx > 0u);
}

// ---------------------------------------------------------------------------
// Test 4: Arbitrary input_size sweep (1..32) + truncated/malformed fuzzing
// ---------------------------------------------------------------------------
void test_arbitrary_input_sizes_and_fuzz() {
    constexpr std::array<uint8_t, 7> kSizes{1u, 4u, 8u, 9u, 14u, 24u, 32u};
    std::array<uint8_t, kMaxDatagramBytes> wire{};

    for (uint8_t sz : kSizes) {
        const int32_t raw_cap = max_raw_inputs_for_mtu(sz);
        const int32_t raw_piggy_cap = max_raw_piggy_for_mtu(sz);
        CHECK(raw_cap >= 1);
        CHECK(raw_piggy_cap >= 1);

        // Raw & compressed kInput round-trip
        WirePacket pkt{};
        pkt.type = PacketType::kInput;
        pkt.session_id = 0xAABBCCDDu;
        pkt.sender_slot = 0;
        pkt.seq = 10;
        pkt.latest_frame = raw_cap - 1;
        pkt.ack_frame = 0;
        pkt.input_count = static_cast<uint8_t>(raw_cap);
        for (int32_t i = 0; i < raw_cap; ++i) {
            pkt.inputs[static_cast<size_t>(i)].flags = static_cast<uint8_t>(i & 1);
            for (uint8_t b = 0; b < sz; ++b) {
                pkt.inputs[static_cast<size_t>(i)].data[b] =
                    static_cast<uint8_t>((b * 13u + static_cast<uint8_t>(i / 3)) & 0xFFu);
            }
        }

        for (bool comp : {false, true}) {
            pkt.compress_inputs = comp;
            size_t len = 0u;
            CHECK(encode_wire_packet(pkt, wire, len, sz));
            CHECK(len <= kMaxDatagramBytes);
            WirePacket dec{};
            CHECK(decode_wire_packet(std::span<const uint8_t>(wire.data(), len), dec, sz));
            CHECK(dec.input_count == pkt.input_count);
            for (uint8_t i = 0; i < pkt.input_count; ++i) {
                CHECK(dec.inputs[i].equals(pkt.inputs[i], sz));
            }
            // Truncation fuzz: every prefix shorter than len must fail decode cleanly.
            for (size_t cut = 0; cut < len; ++cut) {
                WirePacket bad{};
                CHECK(!decode_wire_packet(std::span<const uint8_t>(wire.data(), cut), bad, sz));
            }
        }

        // Piggybacked kEarlyInput round-trip within 256B cap
        WirePacket ep{};
        ep.type = PacketType::kEarlyInput;
        ep.session_id = 0xAABBCCDDu;
        ep.sender_slot = 1;
        ep.seq = 11;
        ep.early.frame = 30;
        ep.early.seq = 2;
        ep.early.flags = kEarlyFlagHasPiggyback;
        for (uint8_t b = 0; b < sz; ++b) ep.early.data[b] = static_cast<uint8_t>(0xA0u + b);
        ep.has_early_piggyback = true;
        ep.compress_piggyback = true;
        ep.piggy_latest_frame = 29;
        ep.piggy_ack_frame = 25;
        ep.piggy_count = static_cast<uint8_t>(raw_piggy_cap);
        for (uint8_t i = 0; i < ep.piggy_count; ++i) {
            ep.piggy_inputs[i] = pkt.inputs[i % pkt.input_count];
        }
        size_t ep_len = 0u;
        CHECK(encode_wire_packet(ep, wire, ep_len, sz));
        CHECK(ep_len <= kMaxEarlyPiggybackDatagramBytes);
        WirePacket dec_ep{};
        CHECK(decode_wire_packet(std::span<const uint8_t>(wire.data(), ep_len), dec_ep, sz));
        CHECK(dec_ep.has_early_piggyback);
        CHECK(dec_ep.piggy_count == ep.piggy_count);
        CHECK(dec_ep.piggy_ack_frame == 25);
        for (uint8_t i = 0; i < ep.piggy_count; ++i) {
            CHECK(dec_ep.piggy_inputs[i].equals(ep.piggy_inputs[i], sz));
        }
    }
}

// ---------------------------------------------------------------------------
// Test 5: CrossplayDigestV2 pointer-independence, sub-digest diff & session_seed
// ---------------------------------------------------------------------------
struct SyntheticMem2 {
    // Sparse mapped pages: (base_addr, bytes)
    struct Region {
        uint32_t base = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<Region> regions;

    void add_region(uint32_t base, size_t size) {
        regions.push_back(Region{base, std::vector<uint8_t>(size, 0u)});
    }

    bool write(uint32_t addr, const void* src, size_t len) {
        for (auto& r : regions) {
            if (addr >= r.base && (addr - r.base) + len <= r.bytes.size()) {
                std::memcpy(r.bytes.data() + (addr - r.base), src, len);
                return true;
            }
        }
        return false;
    }

    bool write_be32(uint32_t addr, uint32_t v) {
        uint8_t b[4]{
            static_cast<uint8_t>((v >> 24) & 0xFFu),
            static_cast<uint8_t>((v >> 16) & 0xFFu),
            static_cast<uint8_t>((v >> 8) & 0xFFu),
            static_cast<uint8_t>(v & 0xFFu),
        };
        return write(addr, b, 4u);
    }

    bool read(uint32_t addr, uint32_t len, uint8_t* dst) const {
        for (const auto& r : regions) {
            if (addr >= r.base && (addr - r.base) + len <= r.bytes.size()) {
                std::memcpy(dst, r.bytes.data() + (addr - r.base), len);
                return true;
            }
        }
        return false;
    }
};

SyntheticMem2 make_synthetic_smash4_mem(uint32_t heap_shift) {
    SyntheticMem2 m;
    m.add_region(kGlobalGameStateAddr, kGlobalGameStateLen);
    m.add_region(kMasterRngAddr, kMasterRngSize);
    m.add_region(kNwSndRngAddr, 16u);
    m.add_region(kMatchResultPortsBase, 8u * kMatchResultPortStride + 0x100u);
    m.add_region(kMatchResultNoContestAddr, 16u);
    m.add_region(kFighterManagerPtrAddr, 16u);

    const uint32_t fm_base = 0x20000000u + heap_shift;
    const uint32_t e0_base = 0x20100000u + heap_shift;
    const uint32_t e1_base = 0x20110000u + heap_shift;
    const uint32_t f0_base = 0x20200000u + heap_shift;
    const uint32_t f1_base = 0x20210000u + heap_shift;
    const uint32_t a0_base = 0x20300000u + heap_shift;
    const uint32_t a1_base = 0x20310000u + heap_shift;
    const uint32_t mod0_base = 0x20400000u + heap_shift;
    const uint32_t mod1_base = 0x20410000u + heap_shift;

    m.add_region(fm_base, 0x100u);
    m.add_region(e0_base, 0x1600u);
    m.add_region(e1_base, 0x1600u);
    m.add_region(f0_base, 0x100u);
    m.add_region(f1_base, 0x100u);
    m.add_region(a0_base, 0x100u);
    m.add_region(a1_base, 0x100u);
    m.add_region(mod0_base, 0x1000u);
    m.add_region(mod1_base, 0x1000u);

    // Populate identical semantic gameplay values
    m.write_be32(kGlobalGameStateAddr + 0x10u, 0x12345678u);
    m.write_be32(kMasterRngAddr + 0x00u, 0xCAFEBABEu); // Slot 0
    m.write_be32(kMasterRngAddr + 0x30u, 0x11111111u + heap_shift); // Slot 3 (BGM: intentionally differs!)
    m.write_be32(kNwSndRngAddr, 0x0BADC0DEu);

    uint8_t stocks = 2u;
    uint8_t status = 1u;
    m.write(kMatchResultPortsBase + kMatchResultStatusOff, &status, 1u);
    m.write(kMatchResultPortsBase + kMatchResultStocksOff, &stocks, 1u);
    m.write(kMatchResultPortsBase + kMatchResultPortStride + kMatchResultStatusOff, &status, 1u);
    m.write(kMatchResultPortsBase + kMatchResultPortStride + kMatchResultStocksOff, &stocks, 1u);

    m.write_be32(kFighterManagerPtrAddr, fm_base);
    m.write_be32(fm_base + kFmSlotCountOff, 2u);
    m.write_be32(fm_base + kFmEntriesOff + 0u, e0_base);
    m.write_be32(fm_base + kFmEntriesOff + 4u, e1_base);

    auto setup_fighter = [&](uint32_t e, uint32_t f, uint32_t a, uint32_t mod, uint32_t dmg_bits) {
        uint8_t active = 2u;
        m.write(e + kEntryStateOff, &active, 1u);
        m.write_be32(e + kEntryDamageOff, dmg_bits);
        m.write_be32(e + kEntryFighterPtrOff, f);
        m.write_be32(e + kEntryCtrlPtrOff, mod + 0x000u);
        m.write_be32(f + kFighterAccessorOff, a);
        m.write_be32(a + kAccPostureOff, mod + 0x100u);
        m.write_be32(a + kAccStatusOff,  mod + 0x200u);
        m.write_be32(a + kAccKineticOff, mod + 0x300u);
        m.write_be32(a + kAccGroundOff,  mod + 0x400u);
        m.write_be32(a + kAccMotionOff,  mod + 0x500u);
        m.write_be32(a + kAccCancelOff,  mod + 0x600u);
        m.write_be32(mod + 0x110u, 0x42200000u); // pos.x = 40.0f
        m.write_be32(mod + 0x23Cu, 0x12000000u + heap_shift); // raw StatusModule heap ptr (ignored by V2)
        m.write_be32(mod + 0x240u, 0x00000251u); // status table count
        m.write_be32(mod + 0x244u, 0x12000600u + heap_shift); // raw StatusModule heap ptr (ignored by V2)
        m.write_be32(mod + 0x248u, 0x00000043u); // hitstun status_kind
        m.write_be32(mod + 0x24Cu, 0x00000000u); // prev_status_kind
    };
    // Deliberately vary MEM1/MEM2 pointers & wall-clock frame us inside GlobalGameState across runtimes.
    m.write_be32(kGlobalGameStateAddr + 0x0A8u, 0x1129BB40u + heap_shift);
    m.write_be32(kGlobalGameStateAddr + 0x0E4u, 0x10E78240u + heap_shift);
    m.write_be32(kGlobalGameStateAddr + 0x110u, 0x00003F53u + (heap_shift >> 16));
    m.write_be32(kGlobalGameStateAddr + 0x120u, 0x01210BE0u + heap_shift);
    setup_fighter(e0_base, f0_base, a0_base, mod0_base, 0x42480000u); // 50.0%
    setup_fighter(e1_base, f1_base, a1_base, mod1_base, 0x42C80000u); // 100.0%
    return m;
}

void test_crossplay_digest_v2_and_seed() {
    // Two emulators with completely different heap pointer bases (+0x04000000) & different Slot 3 BGM RNG
    SyntheticMem2 mem_sm4sh = make_synthetic_smash4_mem(0x00000000u);
    SyntheticMem2 mem_cemu  = make_synthetic_smash4_mem(0x04000000u);

    const uint64_t tb = 100ull * seed::kTicksPerFrameNtsc;
    const auto rd_s = [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_sm4sh.read(a, n, dst); };
    const auto rd_c = [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_cemu.read(a, n, dst); };

    const CrossplayDigestV2 d_sm4sh = compute_crossplay_digest_v2(rd_s, tb);
    const CrossplayDigestV2 d_cemu  = compute_crossplay_digest_v2(rd_c, tb);
    CHECK(d_sm4sh == d_cemu);
    CHECK(d_sm4sh.active_fighter_mask == 0x03u);
    CHECK(d_sm4sh.slot_count == 2u);
    CHECK(diff_crossplay_digests(d_sm4sh, d_cemu).identical);

    // Legacy gameplay XXH64 hashes full 512B GlobalGameState + status+0x3C (same-engine mode);
    // verify CrossplayDigestV2 also stays identical when timebase differs across boot/load paths.
    const CrossplayDigestV2 d_cemu_diff_tb = compute_crossplay_digest_v2(rd_c, tb + 77ull * seed::kTicksPerFrameNtsc);
    CHECK(d_sm4sh == d_cemu_diff_tb);

    // 1. Mutate Slot 0 RNG -> rng_mismatch ONLY
    SyntheticMem2 mem_rng = mem_cemu;
    mem_rng.write_be32(kMasterRngAddr + 0x00u, 0xDEADC0DEu);
    const CrossplayDigestV2 d_rng = compute_crossplay_digest_v2(
        [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_rng.read(a, n, dst); }, tb);
    const CrossplayDigestDiff diff_rng = diff_crossplay_digests(d_sm4sh, d_rng);
    CHECK(!diff_rng.identical);
    CHECK(diff_rng.rng_mismatch);
    CHECK(!diff_rng.global_mismatch);
    CHECK(diff_rng.fighter_mismatch_mask == 0u);

    // 2. Mutate GlobalGameState -> global_mismatch ONLY
    SyntheticMem2 mem_glob = mem_cemu;
    mem_glob.write_be32(kGlobalGameStateAddr + 0x10u, 0x99999999u);
    const CrossplayDigestV2 d_glob = compute_crossplay_digest_v2(
        [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_glob.read(a, n, dst); }, tb);
    const CrossplayDigestDiff diff_glob = diff_crossplay_digests(d_sm4sh, d_glob);
    CHECK(!diff_glob.identical);
    CHECK(!diff_glob.rng_mismatch);
    CHECK(diff_glob.global_mismatch);
    CHECK(diff_glob.fighter_mismatch_mask == 0u);

    // 3. Mutate Fighter 1 damage -> fighter_mismatch_mask == 0x02 ONLY
    SyntheticMem2 mem_f1 = mem_cemu;
    mem_f1.write_be32(0x20110000u + 0x04000000u + kEntryDamageOff, 0x43000000u); // 128.0%
    const CrossplayDigestV2 d_f1 = compute_crossplay_digest_v2(
        [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_f1.read(a, n, dst); }, tb);
    const CrossplayDigestDiff diff_f1 = diff_crossplay_digests(d_sm4sh, d_f1);
    CHECK(!diff_f1.identical);
    CHECK(!diff_f1.rng_mismatch);
    CHECK(!diff_f1.global_mismatch);
    CHECK(diff_f1.fighter_mismatch_mask == 0x02u);

    // 4. Pure session_seed deterministic vectors
    const uint64_t m0 = seed::derive_match_seed(seed::kDefaultDeterministicSeed, 0u);
    const uint64_t m1 = seed::derive_match_seed(seed::kDefaultDeterministicSeed, 1u);
    CHECK(m0 != 0ull && m1 != 0ull && m0 != m1);
    const seed::Xorshift128State xs = seed::expand_smash_xorshift128(0x12345678u);
    CHECK(xs.x != 0u && xs.y != 0u && xs.z != 0u && xs.w != 0u);
    const int64_t epoch = seed::derive_boot_epoch_ticks(seed::kDefaultDeterministicSeed);
    CHECK(epoch >= seed::kFixedEpochTicks2020 - seed::kBootEpochHalfSpanSeconds * static_cast<int64_t>(seed::kTimerHz));
    CHECK(epoch <= seed::kFixedEpochTicks2020 + seed::kBootEpochHalfSpanSeconds * static_cast<int64_t>(seed::kTimerHz) + static_cast<int64_t>(seed::kTimerHz));
}

// ---------------------------------------------------------------------------
// Test 6: RollbackTransport opaque peer_app_blobs (<=256B) & CrossplayV2
// ---------------------------------------------------------------------------
void test_transport_opaque_handshake() {
    RollbackTransport t0, t1;
    std::string err;
    NetImpairmentConfig no_imp{};

    CHECK(t0.open("127.0.0.1", 0, {}, no_imp, err));
    CHECK(t1.open("127.0.0.1", 0, {}, no_imp, err));
    CHECK(t0.set_peer(PeerEndpoint{1, "127.0.0.1", t1.bound_port()}, err));
    CHECK(t1.set_peer(PeerEndpoint{0, "127.0.0.1", t0.bound_port()}, err));

    std::array<uint8_t, 32> manifest{};
    for (size_t i = 0; i < manifest.size(); ++i) manifest[i] = static_cast<uint8_t>(0xB0u + i);

    HandshakeConfig hc0{};
    hc0.session_id = 0x58504C59u; // "XPLY"
    hc0.local_slot = 0;
    hc0.num_players = 2;
    hc0.local_delay = 2;
    hc0.max_rollback = 8;
    hc0.content_manifest_hash = manifest;
    hc0.timeout_ms = 3000;
    hc0.local_caps = kWireCapAll;
    hc0.local_session_seed = 0xFEEDFACECAFEBEEFull;
    hc0.explicit_session_seed = true;
    hc0.local_sim_version = 3u;
    hc0.local_render_skip_mode = 2u;
    hc0.local_checksum_mode = kChecksumModeGameplayOnly;
    const std::array<uint8_t, 12> blob0{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    CHECK(hc0.local_app_blob.assign(blob0));

    HandshakeConfig hc1 = hc0;
    hc1.local_slot = 1;
    hc1.local_session_seed = 0ull; // Guest adopts host's canonical seed
    hc1.explicit_session_seed = false;
    hc1.local_render_skip_mode = 1u;
    hc1.local_checksum_mode = kChecksumModeCrossplayV2; // Promotes both to CrossplayDigestV2
    const std::array<uint8_t, 20> blob1{
        0x50, 0x4F, 0x59, 0x4F, 10, 20, 30, 40, 50, 60,
        70, 80, 90, 100, 110, 120, 130, 140, 150, 160};
    CHECK(hc1.local_app_blob.assign(blob1));

    HandshakeResult r0{}, r1{};
    std::thread th([&]() { r1 = t1.perform_handshake(hc1); });
    r0 = t0.perform_handshake(hc0);
    th.join();

    CHECK(r0.ok);
    CHECK(r1.ok);
    CHECK(r0.negotiated_caps == kWireCapAll);
    CHECK(r1.negotiated_caps == kWireCapAll);
    CHECK(r0.negotiated_session_seed == 0xFEEDFACECAFEBEEFull);
    CHECK(r1.negotiated_session_seed == 0xFEEDFACECAFEBEEFull);
    CHECK(r0.negotiated_render_skip_mode == 1u);
    CHECK(r1.negotiated_render_skip_mode == 1u);
    CHECK(r0.negotiated_checksum_mode == kChecksumModeCrossplayV2);
    CHECK(r1.negotiated_checksum_mode == kChecksumModeCrossplayV2);
    CHECK(r0.peer_app_blobs[0] == hc0.local_app_blob);
    CHECK(r0.peer_app_blobs[1] == hc1.local_app_blob);
    CHECK(r1.peer_app_blobs[0] == hc0.local_app_blob);
    CHECK(r1.peer_app_blobs[1] == hc1.local_app_blob);

    // Manifest mismatch fails closed cleanly
    HandshakeConfig bad_hc1 = hc1;
    bad_hc1.session_id = 0x58504C5Au;
    bad_hc1.content_manifest_hash[0] ^= 0xFFu;
    HandshakeConfig good_hc0 = hc0;
    good_hc0.session_id = 0x58504C5Au;

    HandshakeResult br0{}, br1{};
    std::thread th2([&]() { br1 = t1.perform_handshake(bad_hc1); });
    br0 = t0.perform_handshake(good_hc0);
    th2.join();
    CHECK(!br0.ok && br0.manifest_mismatch);
    CHECK(!br1.ok && br1.manifest_mismatch);
}

// ---------------------------------------------------------------------------
// Test 7: SM4R RelayClient HMAC-SHA256 stateless token & wire codec
// ---------------------------------------------------------------------------
void test_sm4r_relay_hmac_and_codec() {
    const uint32_t now_s = 1700000000u;
    const uint32_t exp_s = now_s + 600u;
    const uint64_t tok = compute_sm4r_relay_token("test-relay-secret-v1", 42u, 1u, 2u, kRelayFlagPrivacyOnly, exp_s);
    CHECK(tok != 0ull);
    CHECK(verify_sm4r_relay_token(tok, exp_s, now_s, 42u, 1u, 2u, kRelayFlagPrivacyOnly, "test-relay-secret-v1"));
    // Key rotation via prev_secret
    CHECK(verify_sm4r_relay_token(tok, exp_s, now_s, 42u, 1u, 2u, kRelayFlagPrivacyOnly, "new-secret-v2", "test-relay-secret-v1"));
    // Wrong secret / expired token rejected
    CHECK(!verify_sm4r_relay_token(tok, exp_s, now_s, 42u, 1u, 2u, kRelayFlagPrivacyOnly, "wrong-secret"));
    CHECK(!verify_sm4r_relay_token(tok, now_s - 1u, now_s, 42u, 1u, 2u, kRelayFlagPrivacyOnly, "test-relay-secret-v1"));

    // SM4R kRelayData packet codec round-trip
    RelayPacket tx{};
    tx.type = RelayMsgType::kRelayData;
    tx.match_id = 42u;
    tx.token = tok;
    tx.slot = 0u;
    tx.dst_slot = 1u;
    tx.payload = {0x53, 0x34, 0x4E, 0x54, 0x01, 0x02, 0x03, 0x04};
    std::vector<uint8_t> encoded;
    CHECK(encode_relay_packet(tx, encoded));
    RelayPacket rx{};
    CHECK(decode_relay_packet(encoded.data(), encoded.size(), rx));
    CHECK(rx.type == RelayMsgType::kRelayData);
    CHECK(rx.match_id == 42u);
    CHECK(rx.token == tok);
    CHECK(rx.payload == tx.payload);
}

} // namespace

int main() {
    test_zero_alloc_hot_path();
    test_smash4_9b_parity_and_spring_return();
    test_cemu_poyo_14b_vpad();
    test_arbitrary_input_sizes_and_fuzz();
    test_crossplay_digest_v2_and_seed();
    test_transport_opaque_handshake();
    test_sm4r_relay_hmac_and_codec();

    if (g_failures == 0) {
        std::printf("[PASS] wiiunet_core_test: all 7 suites passed (0 allocs on hot path)\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] wiiunet_core_test: %d failure(s)\n", g_failures);
    return 1;
}
