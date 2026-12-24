// Standalone libwiiunet verification suite:
// 1. Strict 0-heap-allocation hot path proof via global operator new trap
// 2. 9-byte Smash 4 HPAD (input_size=8) byte-exact S4NT wire parity & spring-return prediction
// 3. 14-byte Cemu-Poyo GenericVpadWireInput (input_size=14) S4NT codec, piggyback, & convergence
// 4. Arbitrary input_size sweep (1..32) + malformed/truncated packet fuzzing
// 5. CrossplayDigestV2 pointer-independent equivalence & subsystem diff attribution + session_seed
// 6. RollbackTransport generic opaque peer_app_blobs (<=256B) & CrossplayV2 handshake
// 7. SM4R RelayClient HMAC-SHA256 token & packet codec verification
// 8. 25,000-iteration seeded adversarial wire/session/WireIO/relay/handshake torture suite
// 9. ConnectToken multi-IP CGNAT acceptance & security guards (#109)
// 10. DS-Lite AFTR RouterHasNoIPv4Address detection + PEER_FIRST_MS holdback (#800)
// 11. TTL=2 OPEN_LEAD_MS=100ms gap (#739) + mid-match low-port re-punch (#115)
// 12. LoopWatch OS stall attribution & zero-alloc hot path
// 13. Rectangle profile SSOT (Project+/Ultimate) & retail nn_hpad bijection
// 14. Late-peer cached kHandshakeAck(Ok) completion without deadlock
// 15. SA/110ms direct preference, monotonic reciprocal kPunch RTT, split-route keepalive, pre-Frame-0 delay update

#include "wiiunet/crc32.h"
#include "wiiunet/early_input_core.h"
#include "wiiunet/loop_watch.h"
#include "wiiunet/nat_traversal.h"
#include "wiiunet/relay_client.h"
#include "wiiunet/rollback_core.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/smash4/hpad_policy.h"
#include "wiiunet/smash4/session_seed.h"
#include "wiiunet/transport.h"
#include "wiiunet/udp_socket.h"
#include "wiiunet/wire_io.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string>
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

#if defined(__GNUC__) && !defined(__clang__)
#define WIIUNET_TEST_NOINLINE [[gnu::noinline]]
#else
#define WIIUNET_TEST_NOINLINE
#endif

WIIUNET_TEST_NOINLINE void operator delete(void* p) noexcept { std::free(p); }
WIIUNET_TEST_NOINLINE void operator delete[](void* p) noexcept { std::free(p); }
WIIUNET_TEST_NOINLINE void operator delete(void* p, size_t) noexcept { std::free(p); }
WIIUNET_TEST_NOINLINE void operator delete[](void* p, size_t) noexcept { std::free(p); }

#undef WIIUNET_TEST_NOINLINE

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
    m.add_region(kMatchFrameCounterAddr, 16u);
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

    // Populate identical semantic gameplay values; deliberately vary excluded non-gameplay fields
    // (Slot 1 cosmetic PRNG, Slot 3 BGM PRNG, nw::snd audio LCG, 0x1042B980 OS/ACT/VPAD .data).
    m.write_be32(kGlobalGameStateAddr + 0x10u, 0x12345678u + heap_shift); // 0x1042B990 OS request counter
    m.write_be32(kGlobalGameStateAddr + 0x5Cu, 0x22334455u + heap_shift); // 0x1042B9DC nn::act profile
    m.write_be32(kGlobalGameStateAddr + 0x130u, 0x33445566u + heap_shift); // 0x1042BAB0 VPADControlMotor
    m.write_be32(kMatchFrameCounterAddr, 0x00000123u);
    m.write_be32(kMasterRngAddr + 0x00u, 0xCAFEBABEu); // Slot 0 (Gameplay)
    m.write_be32(kMasterRngAddr + 0x10u, 0x22222222u + heap_shift); // Slot 1 (Cosmetic: excluded!)
    m.write_be32(kMasterRngAddr + 0x20u, 0x33333333u); // Slot 2 (Sub-Mode)
    m.write_be32(kMasterRngAddr + 0x30u, 0x11111111u + heap_shift); // Slot 3 (BGM: excluded!)
    m.write_be32(kNwSndRngAddr, 0x0BADC0DEu + heap_shift); // nw::snd audio LCG: excluded!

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
    CHECK(std::string_view(format_digest_csv_header()) ==
          "frame,timebase,combined_xxh64,gameplay_crc,rng_crc,global_crc,slot_count,active_mask,f0,f1,f2,f3,f4,f5,f6,f7\n");
    CHECK(format_digest_csv_row(42u, tb, d_sm4sh) == format_digest_csv_row(42u, tb, d_cemu));
    CHECK(format_digest_csv_row(42u, tb, d_sm4sh).starts_with("42," + std::to_string(tb) + ",0x"));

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

    // 2. Mutate excluded non-gameplay fields (Slot 1 cosmetic PRNG, nw::snd LCG, 0x1042B980) -> MUST STAY IDENTICAL
    {
        SyntheticMem2 mem_ignored = mem_cemu;
        mem_ignored.write_be32(kMasterRngAddr + 0x10u, 0xFEEDFACEu);
        mem_ignored.write_be32(kNwSndRngAddr, 0x13579BDFu);
        mem_ignored.write_be32(kGlobalGameStateAddr + 0x10u, 0x99999999u);
        mem_ignored.write_be32(kGlobalGameStateAddr + 0x5Cu, 0x88888888u);
        mem_ignored.write_be32(kGlobalGameStateAddr + 0x130u, 0x77777777u);
        const CrossplayDigestV2 d_ign = compute_crossplay_digest_v2(
            [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_ignored.read(a, n, dst); }, tb);
        CHECK(d_ign == d_sm4sh);
        CHECK(diff_crossplay_digests(d_sm4sh, d_ign).identical);
    }

    // 2b. Mutate deterministic MatchFrameCounter (0x10470D14) -> global_mismatch ONLY
    SyntheticMem2 mem_glob = mem_cemu;
    mem_glob.write_be32(kMatchFrameCounterAddr, 0x00000124u);
    const CrossplayDigestV2 d_glob = compute_crossplay_digest_v2(
        [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_glob.read(a, n, dst); }, tb);
    const CrossplayDigestDiff diff_glob = diff_crossplay_digests(d_sm4sh, d_glob);
    CHECK(!diff_glob.identical);
    CHECK(!diff_glob.rng_mismatch);
    CHECK(diff_glob.global_mismatch);
    CHECK(diff_glob.fighter_mismatch_mask == 0u);

    // 2c. Mutate MatchResult stocks -> global_mismatch ONLY
    {
        SyntheticMem2 mem_stk = mem_cemu;
        uint8_t stocks_after = 1u;
        mem_stk.write(kMatchResultPortsBase + kMatchResultStocksOff, &stocks_after, 1u);
        const CrossplayDigestV2 d_stk = compute_crossplay_digest_v2(
            [&](uint32_t a, uint32_t n, uint8_t* dst) { return mem_stk.read(a, n, dst); }, tb);
        const CrossplayDigestDiff diff_stk = diff_crossplay_digests(d_sm4sh, d_stk);
        CHECK(!diff_stk.identical);
        CHECK(!diff_stk.rng_mismatch);
        CHECK(diff_stk.global_mismatch);
        CHECK(diff_stk.fighter_mismatch_mask == 0u);
    }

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

// ---------------------------------------------------------------------------
// Test 8: 25,000-Iteration Seeded Wire / Bundle / XOR-RLE / Handshake /
//         Rollback / Relay / WireIO Adversarial Torture Suite
// ---------------------------------------------------------------------------
void test_25k_adversarial_torture_suite() {
    struct FastRng {
        uint64_t s = 0x574949554E455431ull;
        uint64_t next64() noexcept {
            uint64_t z = (s += 0x9E3779B97F4A7C15ull);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31);
        }
        uint32_t next32() noexcept { return static_cast<uint32_t>(next64()); }
        uint8_t next8() noexcept { return static_cast<uint8_t>(next64() & 0xFFu); }
        size_t range(size_t lo, size_t hi) noexcept {
            return (lo >= hi) ? lo : (lo + static_cast<size_t>(next64() % (hi - lo + 1u)));
        }
    } rng;

    auto resign_s4nt = [](std::vector<uint8_t>& buf) {
        if (buf.size() < 20u) return;
        buf[0] = 'S'; buf[1] = '4'; buf[2] = 'N'; buf[3] = 'T';
        buf[4] = kProtocolVersion;
        const uint32_t c = wiiunet::crc32(buf.data(), buf.size() - 4u);
        wire::write_u32_be(buf.data() + buf.size() - 4u, c);
    };

    // 1. 10,000 iterations: decode_wire_packet + decode_wire_bundle + XOR-RLE mutation torture
    std::vector<std::vector<uint8_t>> seeds;
    {
        std::array<uint8_t, kMaxDatagramBytes> w{};
        size_t wl = 0u;
        WirePacket p{};
        p.session_id = 0xCAFE1234u;
        p.sender_slot = 1u;
        p.seq = 7u;

        // Seed 0: compressed kInput
        p.type = PacketType::kInput;
        p.latest_frame = 20;
        p.ack_frame = 18;
        p.input_count = 6;
        p.compress_inputs = true;
        for (uint8_t i = 0; i < 6u; ++i) p.inputs[i].data[0] = static_cast<uint8_t>(i * 3u);
        if (encode_wire_packet(p, w, wl, kSmash4InputSize)) seeds.emplace_back(w.data(), w.data() + wl);

        // Seed 1: kEarlyInput with piggyback
        p = WirePacket{};
        p.type = PacketType::kEarlyInput;
        p.session_id = 0xCAFE1234u;
        p.sender_slot = 1u;
        p.early.frame = 21;
        p.early.seq = 2;
        p.has_early_piggyback = true;
        p.piggy_ack_frame = 19;
        p.piggy_latest_frame = 20;
        p.piggy_count = 3;
        if (encode_wire_packet(p, w, wl, kGenericVpadInputSize)) seeds.emplace_back(w.data(), w.data() + wl);

        // Seed 2: kHandshake with app_blob
        p = WirePacket{};
        p.type = PacketType::kHandshake;
        p.session_id = 0xCAFE1234u;
        p.sender_slot = 1u;
        p.num_players = 2u;
        p.max_rollback = 8u;
        p.has_session_seed = true;
        p.session_seed = 0x1122334455667788ull;
        p.has_ext_handshake = true;
        p.sim_version = 1u;
        p.render_skip_mode = 1u;
        p.checksum_mode = 2u;
        p.app_blob_len = 16u;
        if (encode_wire_packet(p, w, wl, kSmash4InputSize)) seeds.emplace_back(w.data(), w.data() + wl);

        // Seed 3: kBundle containing 2 sub-packets
        WirePacket subs[2]{};
        subs[0].type = PacketType::kPing;
        subs[0].session_id = 0xCAFE1234u;
        subs[0].sender_slot = 1u;
        subs[0].timestamp_us = 123456ull;
        subs[1].type = PacketType::kInputAck;
        subs[1].session_id = 0xCAFE1234u;
        subs[1].sender_slot = 1u;
        subs[1].ack_frame = 10;
        if (encode_wire_bundle(0xCAFE1234u, 1u, 9u, std::span<const WirePacket>(subs, 2u), w, wl, kSmash4InputSize)) {
            seeds.emplace_back(w.data(), w.data() + wl);
        }
    }

    size_t wire_iters = 0u;
    std::vector<uint8_t> buf;
    for (; wire_iters < 10000u; ++wire_iters) {
        if ((wire_iters & 3u) == 0u || seeds.empty()) {
            const size_t n = rng.range(0u, 320u);
            buf.resize(n);
            for (size_t i = 0; i < n; ++i) buf[i] = rng.next8();
        } else {
            buf = seeds[rng.next64() % seeds.size()];
            const size_t flips = rng.range(1u, 8u);
            for (size_t k = 0; k < flips && !buf.empty(); ++k) {
                const size_t pos = rng.range(0u, buf.size() - 1u);
                buf[pos] ^= static_cast<uint8_t>(1u << (rng.next8() & 7u));
            }
            if ((rng.next8() & 3u) == 0u && buf.size() > 4u) {
                buf.resize(rng.range(0u, buf.size() - 1u));
            }
        }
        if ((wire_iters & 1u) == 0u && buf.size() >= 20u) {
            resign_s4nt(buf);
        }
        const uint8_t isz = (wire_iters & 1u) ? kSmash4InputSize : kGenericVpadInputSize;
        WirePacket out{};
        if (decode_wire_packet(std::span<const uint8_t>(buf.data(), buf.size()), out, isz)) {
            CHECK(out.input_count <= out.inputs.size());
            CHECK(out.piggy_count <= kMaxEarlyPiggybackCompressedCount);
            CHECK(out.app_blob_len <= kMaxHandshakeAppBlobBytes);
        }
        std::array<WirePacket, 16u> bsubs{};
        size_t bcnt = 0u;
        if (decode_wire_bundle(std::span<const uint8_t>(buf.data(), buf.size()), bsubs, bcnt, isz)) {
            CHECK(bcnt <= bsubs.size());
        }
    }

    // 2. 10,000 iterations: RollbackSession hostile-peer torture + kPing rate limit + kInputAck kRemoteAdvOmitted guard
    SessionConfig scfg{};
    scfg.session_id = 0xCAFE1234u;
    scfg.local_slot = 0;
    scfg.num_players = 3;
    scfg.local_delay = 1;
    scfg.max_rollback = 8;
    scfg.input_size = kSmash4InputSize;
    scfg.classifier = &smash4_hpad_classifier();
    RollbackSession sess(scfg);
    sess.set_all_peer_capabilities(kWireCapAll);

    // Directed P2-1 check: 100 rapid kPing packets in 1 ms produce at most 1 kPong (50 Hz rate limit).
    {
        WirePacket ping{};
        ping.type = PacketType::kPing;
        ping.session_id = scfg.session_id;
        ping.sender_slot = 1u;
        ping.timestamp_us = 100'000ull;
        std::array<uint8_t, kMaxDatagramBytes> pw{};
        size_t pwl = 0u;
        CHECK(encode_wire_packet(ping, pw, pwl, kSmash4InputSize));
        for (int k = 0; k < 100; ++k) {
            (void)sess.on_packet_received(std::span<const uint8_t>(pw.data(), pwl),
                                          1'000'000ull + static_cast<uint64_t>(k) * 100ull, 1);
        }
        size_t pong_count = 0u;
        sess.drain_outgoing_cb(&pong_count, [](void* ctx, int, const uint8_t* data, size_t len) noexcept {
            WirePacket wp{};
            if (decode_wire_packet(std::span<const uint8_t>(data, len), wp, kSmash4InputSize) &&
                wp.type == PacketType::kPong) {
                ++(*static_cast<size_t*>(ctx));
            }
        });
        CHECK(pong_count == 1u);
    }

    // Directed P2-4 check: kInputAck with omitted remote_adv_q8 (INT16_MIN) must NOT poison advantage!
    {
        WirePacket ack{};
        ack.type = PacketType::kInputAck;
        ack.session_id = scfg.session_id;
        ack.sender_slot = 2u;
        ack.ack_frame = 0;
        ack.remote_adv_q8 = std::numeric_limits<int16_t>::min();
        std::array<uint8_t, kMaxDatagramBytes> aw{};
        size_t awl = 0u;
        CHECK(encode_wire_packet(ack, aw, awl, kSmash4InputSize));
        CHECK(sess.on_packet_received(std::span<const uint8_t>(aw.data(), awl), 1'100'000ull, 2));
        CHECK(std::fabs(sess.stats().peers[2].advantage_frames) < 10.0f);
    }

    size_t sess_iters = 0u;
    for (; sess_iters < 10000u; ++sess_iters) {
        const size_t n = rng.range(0u, 256u);
        buf.resize(n);
        for (size_t i = 0; i < n; ++i) buf[i] = rng.next8();
        if (buf.size() >= 20u) {
            wire::write_u32_be(buf.data() + 8u, scfg.session_id);
            buf[6] = static_cast<uint8_t>(1u + (rng.next8() & 1u));
            buf[5] = static_cast<uint8_t>(rng.next8() % 18u);
            resign_s4nt(buf);
        }
        const int from_slot = (sess_iters & 7u) == 0u ? 2 : 1; // mix authentic & spoofed transport slots
        const uint64_t now_us = 2'000'000ull + static_cast<uint64_t>(sess_iters) * 500ull;
        (void)sess.on_packet_received(std::span<const uint8_t>(buf.data(), buf.size()), now_us, from_slot);
        if ((sess_iters & 63u) == 0u) {
            sess.drain_outgoing_cb(nullptr, [](void*, int, const uint8_t*, size_t) noexcept {});
        }
    }

    // 3. 3,000 iterations: WireReader / WireWriter boundary & wrap-around torture
    {
        uint8_t scratch[64]{};
        wire::WireWriter ww(scratch, sizeof(scratch));
        CHECK(ww.write_u32_be(0x12345678u));
        CHECK(ww.write_u32_le(0xAABBCCDDu));
        // P2-4 wrap-around check: SIZE_MAX - 2 must fail cleanly without overflow!
        CHECK(!ww.patch_u32_be(std::numeric_limits<size_t>::max() - 2u, 0xDEADBEEFu));
        CHECK(!ww.patch_u32_le(std::numeric_limits<size_t>::max() - 1u, 0xDEADBEEFu));
        CHECK(!ww.patch_u32_be(ww.pos() - 3u, 0x11223344u));
        CHECK(ww.patch_u32_be(0u, 0xCAFEBABEu));
    }
    size_t io_iters = 0u;
    for (; io_iters < 3000u; ++io_iters) {
        const size_t n = rng.range(0u, 96u);
        buf.resize(n);
        for (size_t i = 0; i < n; ++i) buf[i] = rng.next8();
        wire::WireReader wr(buf.data(), buf.size());
        uint32_t u32 = 0u;
        uint64_t u64 = 0ull;
        uint8_t u8 = 0u;
        while (wr.remaining() > 0u) {
            const uint8_t op = rng.next8() & 3u;
            bool ok = false;
            if (op == 0u) ok = wr.read_u8(u8);
            else if (op == 1u) ok = wr.read_u32_be(u32);
            else if (op == 2u) ok = wr.read_u64_le(u64);
            else ok = wr.skip(rng.range(1u, 16u));
            if (!ok) break;
        }
        CHECK(wr.pos() <= buf.size());
    }

    // 4. 2,000 iterations: SM4R RelayPacket codec fuzz + loopback handshake flood & invalid checksum_mode guard
    size_t relay_iters = 0u;
    for (; relay_iters < 2000u; ++relay_iters) {
        const size_t n = rng.range(0u, 256u);
        buf.resize(n);
        for (size_t i = 0; i < n; ++i) buf[i] = rng.next8();
        if (buf.size() >= 28u && (relay_iters & 1u) == 0u) {
            buf[0] = 'S'; buf[1] = '4'; buf[2] = 'M'; buf[3] = 'R';
        }
        RelayPacket rp{};
        if (decode_relay_packet(buf.data(), buf.size(), rp)) {
            CHECK(rp.payload.size() <= kMaxDatagramBytes);
        }
    }

    // Directed P1-2 & P2-2 loopback handshake checks:
    // (a) Invalid checksum_mode = 255 must be rejected cleanly.
    // (b) Continuous hostile UDP flood must still honor timeout_ms without spinning forever.
    {
        RollbackTransport t0, t1;
        std::string err;
        NetImpairmentConfig no_imp{};
        CHECK(t0.open("127.0.0.1", 0, {}, no_imp, err));
        CHECK(t1.open("127.0.0.1", 0, {}, no_imp, err));
        CHECK(t0.set_peer(PeerEndpoint{1, "127.0.0.1", t1.bound_port()}, err));
        CHECK(t1.set_peer(PeerEndpoint{0, "127.0.0.1", t0.bound_port()}, err));

        std::array<uint8_t, 32> h{};
        h.fill(0x5Au);
        HandshakeConfig hc0{};
        hc0.session_id = 0x544F5254u;
        hc0.local_slot = 0;
        hc0.num_players = 2;
        hc0.local_delay = 1;
        hc0.max_rollback = 8;
        hc0.content_manifest_hash = h;
        hc0.timeout_ms = 500u;
        hc0.local_sim_version = 1u;
        hc0.local_render_skip_mode = 1u;
        hc0.local_checksum_mode = 1u;

        HandshakeConfig bad_mode = hc0;
        bad_mode.local_slot = 1;
        bad_mode.local_checksum_mode = 255u; // Invalid enum

        HandshakeResult r0{}, r1{};
        std::thread th([&]() { r1 = t1.perform_handshake(bad_mode); });
        r0 = t0.perform_handshake(hc0);
        th.join();
        CHECK(!r0.ok && r0.config_mismatch);

        // Continuous UDP garbage flood against t0 with 150 ms timeout must exit promptly (< 1000 ms).
        std::atomic<bool> stop_flood{false};
        std::thread flooder([&]() {
            const uint8_t junk[32] = {'S', '4', 'N', 'T', 2, 1, 1, 0};
            while (!stop_flood.load(std::memory_order_acquire)) {
                t1.send_to_slot(0, junk, sizeof(junk), 0ull, true);
            }
        });
        HandshakeConfig flood_hc = hc0;
        flood_hc.session_id = 0x544F5255u;
        flood_hc.timeout_ms = 150u;
        const auto t_start = std::chrono::steady_clock::now();
        const HandshakeResult fr = t0.perform_handshake(flood_hc);
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_start).count();
        stop_flood.store(true, std::memory_order_release);
        flooder.join();
        CHECK(!fr.ok);
        CHECK(elapsed_ms < 1000);
    }

    const size_t total_iters = wire_iters + sess_iters + io_iters + relay_iters;
    CHECK(total_iters == 25000u);
    std::printf("[PASS] test_25k_adversarial_torture_suite: %zu iterations (wire=%zu, sess=%zu, io=%zu, relay=%zu)\n",
                total_iters, wire_iters, sess_iters, io_iters, relay_iters);
}

// ---------------------------------------------------------------------------
// Test 9: ConnectToken Multi-IP CGNAT Acceptance & Security Guards (#109)
// ---------------------------------------------------------------------------
void test_connect_token_multi_ip_cgnat() {
    auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
        const uint32_t host = (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d);
        return htonl(host);
    };

    // 1. Symmetric deterministic FNV-1a 64-bit pairwise token derivation.
    const uint64_t tok01 = derive_peer_connect_token(0x11223344u, 0xCAFEBABE12345678ull,
                                                     0u, ipv4_be(198, 51, 100, 1), 40000u,
                                                     1u, ipv4_be(203, 0, 113, 1), 40001u);
    const uint64_t tok10 = derive_peer_connect_token(0x11223344u, 0xCAFEBABE12345678ull,
                                                     1u, ipv4_be(203, 0, 113, 1), 40001u,
                                                     0u, ipv4_be(198, 51, 100, 1), 40000u);
    const uint64_t tok02 = derive_peer_connect_token(0x11223344u, 0xCAFEBABE12345678ull,
                                                     0u, ipv4_be(198, 51, 100, 1), 40000u,
                                                     2u, ipv4_be(203, 0, 113, 2), 40002u);
    CHECK(tok01 != 0ull);
    CHECK(tok01 == tok10);
    CHECK(tok01 != tok02);

    // 2. 2P multi-IP CGNAT: MM advertises 198.51.100.1, peer punches from 198.51.100.2 with valid token.
    RelayConfig cfg{};
    cfg.bind_host = "127.0.0.1";
    cfg.match_id = 0x57390001u;
    cfg.connect_token = 0xCAFEBABE12345678ull;
    cfg.local_slot = 0;
    cfg.num_players = 2;
    cfg.policy = RelayPolicy::kDirectOnly;
    cfg.enable_upnp_natpmp = false;
    cfg.enable_qos = false;
    cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.1", 40000u, "", 0u, "", 0u});

    RelayClient rc;
    std::string err;
    CHECK(rc.open(cfg, err));
    const uint64_t t0 = rc.opened_at_us();

    // 2a. Bad token from alternate CGNAT IP must be rejected.
    {
        RelayPacket bad{};
        bad.type = RelayMsgType::kPunch;
        bad.match_id = cfg.match_id;
        bad.token = cfg.connect_token ^ 1ull;
        bad.slot = 1u;
        bad.dst_slot = 0u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(bad, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 2), 41000u, t0 + 10'000ull);
        CHECK(rc.stats().dropped_invalid == 1u);
        CHECK(rc.peer_route(1) == RelayRouteKind::kUnconnected);
    }

    // 2b. Loopback source spoofing a WAN candidate must STILL be rejected even with valid token.
    {
        RelayPacket spoof{};
        spoof.type = RelayMsgType::kPunch;
        spoof.match_id = cfg.match_id;
        spoof.token = cfg.connect_token;
        spoof.slot = 1u;
        spoof.dst_slot = 0u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(spoof, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(127, 0, 0, 1), 41000u, t0 + 20'000ull);
        CHECK(rc.stats().dropped_invalid == 2u);
        CHECK(rc.peer_route(1) == RelayRouteKind::kUnconnected);
    }

    // 2c. Valid 64-bit ConnectToken from second CGNAT WAN IP (198.51.100.2) MUST succeed -> kDirectP2P.
    {
        RelayPacket punch{};
        punch.type = RelayMsgType::kPunch;
        punch.match_id = cfg.match_id;
        punch.token = cfg.connect_token;
        punch.slot = 1u;
        punch.dst_slot = 0u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(punch, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 2), 41000u, t0 + 30'000ull);

        RelayPacket ack{};
        ack.type = RelayMsgType::kPunchAck;
        ack.match_id = cfg.match_id;
        ack.token = cfg.connect_token;
        ack.slot = 1u;
        ack.dst_slot = 0u;
        CHECK(encode_relay_packet(ack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 2), 41000u, t0 + 40'000ull);

        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        CHECK(rc.stats().cgnat_ip_change_accepts == 1u);
        CHECK(rc.stats().punch_rx_packets == 2u);
    }

    // 2d. Subsequent kDirectData from the accepted CGNAT IP 198.51.100.2 must keep flowing!
    {
        RelayPacket data{};
        data.type = RelayMsgType::kDirectData;
        data.match_id = cfg.match_id;
        data.token = cfg.connect_token;
        data.slot = 1u;
        data.dst_slot = 0u;
        data.payload = {'T', 'E', 'S', 'T', 1u, 2u, 3u, 4u};
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(data, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 2), 41000u, t0 + 56'000ull);
        CHECK(rc.stats().direct_rx_packets == 1u);
        CHECK(rc.stats().dropped_invalid == 2u);
    }

    // 2e. Mid-match hijack attempt from a third WAN IP while route is fresh (<= 500 ms) MUST be rejected.
    {
        RelayPacket hijack{};
        hijack.type = RelayMsgType::kPunch;
        hijack.match_id = cfg.match_id;
        hijack.token = cfg.connect_token;
        hijack.slot = 1u;
        hijack.dst_slot = 0u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(hijack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 99), 42000u, t0 + 100'000ull);
        CHECK(rc.stats().dropped_invalid == 3u);
        CHECK(rc.stats().cgnat_ip_change_accepts == 1u);

        // After > 500 ms silence on the previous IP, a genuine CGNAT pool rotation is accepted.
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 3), 42001u, t0 + 600'000ull);
        CHECK(rc.stats().dropped_invalid == 3u);
        CHECK(rc.stats().cgnat_ip_change_accepts == 2u);
    }
    rc.close();

    // 3. 3P match: unique per-slot token allows CGNAT IP change, shared token blocks it,
    //    and cross-slot IP collision is ALWAYS blocked.
    RelayConfig cfg3{};
    cfg3.bind_host = "127.0.0.1";
    cfg3.match_id = 0x57390003u;
    cfg3.connect_token = 0x1111222233334444ull;
    cfg3.local_slot = 0;
    cfg3.num_players = 3;
    cfg3.policy = RelayPolicy::kDirectOnly;
    cfg3.enable_upnp_natpmp = false;
    cfg3.enable_qos = false;
    cfg3.peers.push_back(RelayPeerTarget{1, "198.51.100.1", 40001u, "", 0u, "", 0u});
    cfg3.peers.push_back(RelayPeerTarget{2, "203.0.113.2", 40002u, "", 0u, "", 0u});
    cfg3.peer_connect_tokens[1] = tok01; // Unique per-slot token for slot 1 only.

    RelayClient rc3;
    CHECK(rc3.open(cfg3, err));
    const uint64_t t3 = rc3.opened_at_us();
    {
        // Slot 2 has NO unique token -> unmatched IP rejected.
        RelayPacket p2{};
        p2.type = RelayMsgType::kPunchAck;
        p2.match_id = cfg3.match_id;
        p2.token = cfg3.connect_token;
        p2.slot = 2u;
        p2.dst_slot = 0u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(p2, wire));
        rc3.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 55), 43000u, t3 + 10'000ull);
        CHECK(rc3.stats().dropped_invalid == 1u);
        CHECK(rc3.peer_route(2) == RelayRouteKind::kUnconnected);

        // Cross-slot IP collision: slot 2's candidate IP claiming slot 1 even with tok01 -> rejected.
        RelayPacket cross{};
        cross.type = RelayMsgType::kPunchAck;
        cross.match_id = cfg3.match_id;
        cross.token = tok01;
        cross.slot = 1u;
        cross.dst_slot = 0u;
        CHECK(encode_relay_packet(cross, wire));
        rc3.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(203, 0, 113, 2), 43001u, t3 + 20'000ull);
        CHECK(rc3.stats().dropped_invalid == 2u);
        CHECK(rc3.peer_route(1) == RelayRouteKind::kUnconnected);

        // Slot 1 with unique tok01 from non-colliding CGNAT IP -> accepted!
        rc3.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 55), 43002u, t3 + 30'000ull);
        CHECK(rc3.stats().dropped_invalid == 2u);
        CHECK(rc3.peer_route(1) == RelayRouteKind::kDirectP2P);
        CHECK(rc3.stats().cgnat_ip_change_accepts == 1u);
    }
    rc3.close();

    std::printf("[PASS] test_connect_token_multi_ip_cgnat\n");
}

// ---------------------------------------------------------------------------
// Test 10: DS-Lite AFTR Detection + PEER_FIRST_MS=1000ms Holdback (#800)
// ---------------------------------------------------------------------------
void test_dslite_aftr_detection_and_peer_first_holdback() {
    udp::ensure_wsa();

    // Helper: tiny single-shot loopback mock UPnP IGD HTTP server that refuses
    // AddPortMapping (500 / error 718) and returns a configurable GetExternalIPAddress body.
    auto run_mock_igd_case = [](const std::string& ext_ip_value, bool expect_no_ipv4) {
        udp::UdpSock srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(srv != udp::kBadSock);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = 0;
        CHECK(bind(srv, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
        CHECK(listen(srv, 4) == 0);
        udp::SockLen sl = sizeof(sa);
        CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&sa), &sl) == 0);
        const uint16_t port = ntohs(sa.sin_port);

        std::atomic<bool> stop{false};
        std::thread server_th([&] {
            udp::set_nonblocking(srv);
            for (int iter = 0; iter < 400 && !stop.load(std::memory_order_acquire); ++iter) {
                sockaddr_in cli{};
                udp::SockLen cl = sizeof(cli);
                udp::UdpSock c = accept(srv, reinterpret_cast<sockaddr*>(&cli), &cl);
                if (c == udp::kBadSock) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                char req_buf[2048]{};
                int total = 0;
                for (int r = 0; r < 20 && total < int(sizeof(req_buf) - 1); ++r) {
                    const int n = static_cast<int>(recv(c, req_buf + total, int(sizeof(req_buf) - 1) - total, 0));
                    if (n > 0) {
                        total += n;
                        if (std::strstr(req_buf, "\r\n\r\n") != nullptr) break;
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }
                const std::string req(req_buf, static_cast<size_t>(total));
                std::string resp;
                if (req.find("AddPortMapping") != std::string::npos) {
                    const std::string body =
                        "<s:Envelope><s:Body><s:Fault><detail><UPnPError>"
                        "<errorCode>718</errorCode><errorDescription>ConflictInMappingEntry</errorDescription>"
                        "</UPnPError></detail></s:Fault></s:Body></s:Envelope>";
                    resp = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: " +
                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                } else {
                    const std::string body =
                        "<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                        "<NewExternalIPAddress>" + ext_ip_value + "</NewExternalIPAddress>"
                        "</u:GetExternalIPAddressResponse></s:Body></s:Envelope>";
                    resp = "HTTP/1.1 200 OK\r\nContent-Length: " +
                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                }
                send(c, resp.data(), static_cast<int>(resp.size()), 0);
                udp::close_sock(c);
            }
        });

        NatMapperTestOverrides ov{};
        ov.enable_upnp = true;
        ov.upnp_service.service_type = "urn:schemas-upnp-org:service:WANIPConnection:1";
        ov.upnp_service.control_url = "http://127.0.0.1:" + std::to_string(port) + "/ctl/IPConn";
        ov.upnp_lan_ip = "192.168.1.50";
        ov.op_timeout_ms = 300u;

        NatPortMapper mapper;
        mapper.map_udp_port_with_overrides_async(45123u, ov);
        NatMappingStatus st{};
        CHECK(mapper.wait_done(1500u, &st));
        CHECK(st.discovery_done);
        CHECK(!st.mapped);
        CHECK(st.igd_found);
        CHECK(st.router_has_no_ipv4 == expect_no_ipv4);

        mapper.unmap_and_stop();
        stop.store(true, std::memory_order_release);
        server_th.join();
        udp::close_sock(srv);
    };

    // Part A: DS-Lite AFTR IGDs returning "" or "0.0.0.0" vs normal IPv4 IGD returning a public IP.
    run_mock_igd_case("", true);
    run_mock_igd_case("0.0.0.0", true);
    run_mock_igd_case("203.0.113.10", false);

    // Part B: RelayClient PEER_FIRST_MS=1000ms holdback strictly inside direct_prefer_ms=1200ms,
    //         while IPv6 still punches immediately at t=0.
    {
        udp::UdpSock v6_rx = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        uint16_t v6_port = 0u;
        bool have_v6 = false;
        if (v6_rx != udp::kBadSock) {
            udp::set_nonblocking(v6_rx);
            sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_addr = in6addr_loopback;
            if (bind(v6_rx, reinterpret_cast<const sockaddr*>(&a6), sizeof(a6)) == 0) {
                udp::SockLen sl6 = sizeof(a6);
                if (getsockname(v6_rx, reinterpret_cast<sockaddr*>(&a6), &sl6) == 0) {
                    v6_port = ntohs(a6.sin6_port);
                    have_v6 = (v6_port != 0u);
                }
            }
            if (!have_v6) {
                udp::close_sock(v6_rx);
                v6_rx = udp::kBadSock;
            }
        }

        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.bind_host6 = have_v6 ? "::1" : "";
        cfg.match_id = 0x57310800u;
        cfg.connect_token = 0xD5117E0000000800ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.direct_prefer_ms = 1200u;
        cfg.carrier_changed_port_dslite = true;
        cfg.peer_first_wait_ms = 1000u;
        cfg.open_router_lead_ms = 100u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.10", 40000u, "", 0u,
                                            have_v6 ? "::1" : "", v6_port});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        // At t=0, t=200ms, t=500ms, t=999ms: ZERO outbound IPv4 punches or TTL=2 openers!
        rc.poll_once(t0);
        if (have_v6) {
            // IPv6 must fire immediately at t=0 without waiting for DS-Lite IPv4 holdback!
            CHECK(rc.stats().punch_tx_packets == 1u);
            uint8_t rx_buf[256]{};
            sockaddr_in6 from6{};
            udp::SockLen fl6 = sizeof(from6);
            int got6 = -1;
            for (int i = 0; i < 10 && got6 <= 0; ++i) {
                got6 = static_cast<int>(recvfrom(v6_rx, reinterpret_cast<char*>(rx_buf), sizeof(rx_buf), 0,
                                                 reinterpret_cast<sockaddr*>(&from6), &fl6));
                if (got6 <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            CHECK(got6 > 0);
        } else {
            CHECK(rc.stats().punch_tx_packets == 0u);
        }
        CHECK(rc.stats().ttl2_opener_packets == 0u);
        CHECK(rc.stats().low_port_punch_packets == 0u);

        rc.poll_once(t0 + 500'000ull);
        rc.poll_once(t0 + 999'000ull);
        CHECK(rc.stats().ttl2_opener_packets == 0u);
        CHECK(rc.stats().low_port_punch_packets == 0u);

        // At t=1000ms (still strictly inside direct_prefer_ms=1200ms!): holdback ends -> TTL=2 fires!
        rc.poll_once(t0 + 1'000'000ull);
        CHECK(rc.stats().ttl2_opener_packets == 1u);
        const uint64_t punches_at_1000 = rc.stats().punch_tx_packets;

        // At t=1100ms (after 100ms OPEN_LEAD_MS, STILL inside 1200ms!): IPv4 kPunch fires!
        rc.poll_once(t0 + 1'100'000ull);
        CHECK(rc.stats().punch_tx_packets > punches_at_1000);

        rc.close();
        if (v6_rx != udp::kBadSock) udp::close_sock(v6_rx);
    }

    // Part C: Inbound peer packet at t=150ms immediately releases DS-Lite holdback and connects direct!
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x57310801u;
        cfg.connect_token = 0xD5117E0000000801ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.carrier_changed_port_dslite = true;
        cfg.peer_first_wait_ms = 1000u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.11", 40001u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        rc.poll_once(t0);
        rc.poll_once(t0 + 100'000ull);
        CHECK(rc.stats().punch_tx_packets == 0u);
        CHECK(rc.stats().ttl2_opener_packets == 0u);

        const uint32_t peer_ip_be = htonl((198u << 24) | (51u << 16) | (100u << 8) | 11u);
        RelayPacket p{};
        p.type = RelayMsgType::kPunch;
        p.match_id = cfg.match_id;
        p.token = cfg.connect_token;
        p.slot = 1u;
        p.dst_slot = 0u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(p, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peer_ip_be, 40001u, t0 + 150'000ull);
        // Immediate kPunchAck + reciprocal kPunch reply at t=150ms!
        CHECK(rc.stats().punch_rx_packets == 1u);
        CHECK(rc.stats().punch_tx_packets >= 2u);

        RelayPacket ack{};
        ack.type = RelayMsgType::kPunchAck;
        ack.match_id = cfg.match_id;
        ack.token = cfg.connect_token;
        ack.slot = 1u;
        ack.dst_slot = 0u;
        CHECK(encode_relay_packet(ack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peer_ip_be, 40001u, t0 + 180'000ull);
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        rc.close();
    }

    std::printf("[PASS] test_dslite_aftr_detection_and_peer_first_holdback\n");
}

// ---------------------------------------------------------------------------
// Test 11: TTL=2 OPEN_LEAD_MS=100ms (#739) + Mid-Match Low-Port Re-Punch (#115)
// ---------------------------------------------------------------------------
void test_ttl2_open_lead_and_midmatch_low_port_repunch() {
    // Part A: WAN peer obeys mandatory 100ms OPEN_LEAD_MS after TTL=2 opener before first real kPunch.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x57310739u;
        cfg.connect_token = 0x7712000000000739ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.open_router_lead_ms = 100u;
        cfg.enable_low_ttl_opener = true;
        cfg.enable_low_port_punch = true;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.20", 41234u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        rc.poll_once(t0);
        CHECK(rc.stats().ttl2_opener_packets == 1u);
        CHECK(rc.stats().punch_tx_packets == 0u);
        CHECK(rc.stats().low_port_punch_packets == 0u);

        rc.poll_once(t0 + 50'000ull);
        rc.poll_once(t0 + 99'000ull);
        CHECK(rc.stats().ttl2_opener_packets == 1u);
        CHECK(rc.stats().punch_tx_packets == 0u);
        CHECK(rc.stats().low_port_punch_packets == 0u);

        rc.poll_once(t0 + 100'000ull);
        CHECK(rc.stats().ttl2_opener_packets == 1u);
        CHECK(rc.stats().punch_tx_packets >= 1u);
        CHECK(rc.stats().low_port_punch_packets >= 1u);
        rc.close();
    }

    // Part B: Loopback target has 0 ms lead delay and 0 TTL=2 openers.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x5731073Au;
        cfg.connect_token = 0x771200000000073Aull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.open_router_lead_ms = 100u;
        cfg.enable_low_ttl_opener = true;
        cfg.enable_low_port_punch = true;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "127.0.0.1", 49999u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        rc.poll_once(rc.opened_at_us());
        CHECK(rc.stats().ttl2_opener_packets == 0u);
        CHECK(rc.stats().punch_tx_packets >= 1u);
        CHECK(rc.stats().low_port_punch_packets == 0u);
        rc.close();
    }

    // Part C: Mid-match Relay -> Direct upgrade re-punches low ports 1024..1031 every 3rd probe,
    //         and re-sends one fresh TTL=2 opener (obeying 100 ms lead) after a direct->relay failover.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = 43299u;
        cfg.match_id = 0x57310115u;
        cfg.relay_token = 0xAAAA000011112222ull;
        cfg.connect_token = 0xBBBB000011112222ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.punch_timeout_ms = 250u;
        cfg.upgrade_punch_initial_ms = 100u;
        cfg.upgrade_punch_max_ms = 200u;
        cfg.direct_failover_quiet_ms = 300u;
        cfg.direct_reupgrade_cooldown_ms = 200u;
        cfg.open_router_lead_ms = 100u;
        cfg.enable_low_ttl_opener = true;
        cfg.enable_low_port_punch = true;
        cfg.enable_port_stride_prediction = false;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", 41235u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        // Register relay via synthetic kRelayRegisterAck from 127.0.0.1:43299.
        RelayPacket rack{};
        rack.type = RelayMsgType::kRelayRegisterAck;
        rack.match_id = cfg.match_id;
        rack.slot = 0u;
        rack.status = 0u;
        rack.observed_ipv4_be = htonl((203u << 24) | (0u << 16) | (113u << 8) | 50u);
        rack.observed_port = 45000u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(rack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), htonl(INADDR_LOOPBACK), cfg.relay_port, t0 + 10'000ull);
        CHECK(rc.relay_registered());

        // Advance past punch_timeout_ms (250ms) so peer settles on kRegionalRelay and enters mid-match upgrade.
        uint64_t now = t0;
        for (int step = 0; step < 16; ++step) {
            rc.poll_once(now);
            now += 20'000ull;
        }
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
        const uint64_t lp_before_bg = rc.stats().low_port_punch_packets;
        const uint64_t ttl2_before_failover = rc.stats().ttl2_opener_packets;
        CHECK(ttl2_before_failover == 1u);

        // Advance through 3 mid-match upgrade probes + 20ms paced drain of all 8 low ports (1024..1031).
        for (int step = 0; step < 80; ++step) {
            rc.poll_once(now);
            now += 20'000ull;
        }
        CHECK(rc.stats().low_port_punch_packets >= lp_before_bg + kPunchLowPortCount);

        // Now simulate direct upgrade -> blackout failover -> post-cooldown fresh TTL=2 re-open!
        const uint32_t peer_ip_be = htonl((198u << 24) | (51u << 16) | (100u << 8) | 21u);
        RelayPacket ack{};
        ack.type = RelayMsgType::kPunchAck;
        ack.match_id = cfg.match_id;
        ack.token = cfg.connect_token;
        ack.slot = 1u;
        ack.dst_slot = 0u;
        CHECK(encode_relay_packet(ack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peer_ip_be, 41235u, now);
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);

        // Go quiet > direct_failover_quiet_ms (300ms) -> fail over to relay!
        now += 350'000ull;
        rc.poll_once(now);
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);

        // Advance past direct_reupgrade_cooldown_ms (200ms) -> single fresh TTL=2 opener fires!
        for (int step = 0; step < 30; ++step) {
            now += 20'000ull;
            rc.poll_once(now);
        }
        CHECK(rc.stats().ttl2_opener_packets == ttl2_before_failover + 1u);
        rc.close();
    }

    std::printf("[PASS] test_ttl2_open_lead_and_midmatch_low_port_repunch\n");
}

// ---------------------------------------------------------------------------
// Test 12: LoopWatch OS Stall Attribution & Zero-Alloc Hot Path
// ---------------------------------------------------------------------------
void test_loop_watch_os_stall_attribution() {
    // 1. Pure deterministic stall cause classification.
    CHECK(classify_loop_stall(85.0, 20.0, false) == StallCause::kGameThreadSpin);
    CHECK(classify_loop_stall(85.0, 95.0, true) == StallCause::kGameThreadSpin);
    CHECK(classify_loop_stall(4.0, 88.0, false) == StallCause::kOsCpuStarvation);
    CHECK(classify_loop_stall(2.0, 15.0, true) == StallCause::kNetworkStall);
    CHECK(classify_loop_stall(2.0, 15.0, false) == StallCause::kWaitOrLockStall);
    CHECK(std::strcmp(stall_cause_name(StallCause::kGameThreadSpin), "game_thread_spin") == 0);
    CHECK(std::strcmp(stall_cause_name(StallCause::kOsCpuStarvation), "os_cpu_starvation") == 0);
    CHECK(std::strcmp(stall_cause_name(StallCause::kNetworkStall), "network_stall") == 0);
    CHECK(std::strcmp(stall_cause_name(StallCause::kWaitOrLockStall), "wait_or_lock_stall") == 0);

    // 2. Real OS thread CPU time (busy burn vs idle sleep) and monotonic system CPU time.
    int64_t cpu_start = -1;
    int64_t cpu_after_burn = -1;
    int64_t cpu_after_sleep = -1;
    SystemCpuTimes sys0{};
    SystemCpuTimes sys1{};
    SystemCpuTimes sys2{};

    std::thread game_th([&] {
        mark_game_thread();
        cpu_start = game_thread_cpu_ns();
        sys0 = system_cpu_ns();

        // Busy-burn CPU for ~120 ms on the marked game thread.
        volatile uint64_t sink = 0u;
        const auto burn_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(120);
        while (std::chrono::steady_clock::now() < burn_end) {
            for (int i = 0; i < 10000; ++i) {
                sink = (sink * 6364136223846793005ull) + static_cast<uint64_t>(i);
            }
        }
        (void)sink;
        cpu_after_burn = game_thread_cpu_ns();
        sys1 = system_cpu_ns();

        // Sleep idle for 120 ms on the marked game thread.
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        cpu_after_sleep = game_thread_cpu_ns();
        sys2 = system_cpu_ns();
    });
    game_th.join();

    CHECK(cpu_start >= 0);
    CHECK(cpu_after_burn > cpu_start);
    const int64_t burn_cpu_ms = (cpu_after_burn - cpu_start) / 1'000'000ll;
    const int64_t sleep_cpu_ms = (cpu_after_sleep - cpu_after_burn) / 1'000'000ll;
    CHECK(burn_cpu_ms >= 50ll);
    CHECK(sleep_cpu_ms <= 25ll);
    CHECK(sys0.valid() && sys1.valid() && sys2.valid());
    CHECK(sys1.total_ns >= sys0.total_ns);
    CHECK(sys2.total_ns >= sys1.total_ns);

    // 3. Zero-allocation hot path proof + stall & recovery detection via LoopWatch.
    mark_game_thread();
    LoopWatchConfig lcfg{};
    lcfg.stall_threshold_us = 100'000ull; // 100 ms for fast deterministic test
    lcfg.repeat_max_us = 400'000ull;
    lcfg.net_quiet_threshold_us = 80'000ull;
    LoopWatch watch(lcfg);

    const uint64_t t0 = 10'000'000ull;
    watch.arm(t0);
    CHECK(watch.is_armed());

    {
        ScopedAllocTrap trap;
        // Normal 60 fps heartbeats: 0 allocs, 0 stall reports.
        for (uint32_t f = 1u; f <= 5u; ++f) {
            const uint64_t now = t0 + uint64_t(f) * 16'667ull;
            watch.beat(now, f, 0u, "sim_step");
            watch.record_net_rx(now);
            LoopStallReport r{};
            CHECK(!watch.poll_watchdog(now + 1000ull, &r));
        }

        // Stall > 100 ms with network quiet -> fires stall report (0 heap allocs!).
        const uint64_t stall_t = t0 + 5u * 16'667ull + 120'000ull;
        LoopStallReport sr{};
        CHECK(watch.poll_watchdog(stall_t, &sr));
        CHECK(!sr.recovered);
        CHECK(sr.frame == 5u);
        CHECK(sr.stall_duration_us >= 100'000ull);
        CHECK(sr.net_quiet);
        CHECK(sr.cause != StallCause::kNone);
        CHECK(watch.stall_report_count() == 1u);

        char line[256]{};
        const size_t n = LoopWatch::format_report(sr, line, sizeof(line));
        CHECK(n > 0u);
        CHECK(std::strstr(line, "[loop_watch] stall") != nullptr);

        // Game thread resumes beating -> fires recovery report (0 heap allocs!).
        watch.beat(stall_t + 5'000ull, 6u, 1u, "present");
        LoopStallReport rec{};
        CHECK(watch.poll_watchdog(stall_t + 6'000ull, &rec));
        CHECK(rec.recovered);
        CHECK(rec.frame == 6u);
        CHECK(watch.last_cause() == StallCause::kNone);

        CHECK(trap.count() == 0u);
    }

    std::printf("[PASS] test_loop_watch_os_stall_attribution (burn=%lldms, sleep=%lldms, 0 allocs)\n",
                static_cast<long long>(burn_cpu_ms), static_cast<long long>(sleep_cpu_ms));
}

void test_rectangle_profile_ssot_and_bijection() {
    using namespace wiiunet::smash4;

    static_assert(kSmash4EffectiveStickMax == 51, "Smash 4 main stick saturates at hpad_s8=51");
    static_assert(kSmash4EffectiveSubstickMax == 41, "Smash 4 C-stick saturates at hpad_s8=41");

    // Exact retail Smash 4 / 4xM 3-stage stick pipeline:
    //   1. PadGc::update (sub_03458640): pad_f = clamp(hpad_s8 / 54.88f, -1, 1) (C-stick: / 43.12f)
    //   2. BattleMapper (sub_030B76E8):  s8 = (int8_t)(int32_t)(pad_f * 127.0f)
    //   3. HumanController (sub_02C1B75C): ctrl_f = clamp(s8 / 118.0f, -1, 1), zeroed if |ctrl_f| <= 0.20f
    auto forward_smash4_ctrl_f = [](int8_t hpad_s8, float pad_div = 54.88f) noexcept -> float {
        const float pad_f = std::clamp(static_cast<float>(hpad_s8) / pad_div, -1.0f, 1.0f);
        const int8_t s8 = static_cast<int8_t>(static_cast<int32_t>(pad_f * 127.0f));
        const float ctrl_f = std::clamp(static_cast<float>(s8) / 118.0f, -1.0f, 1.0f);
        return (std::fabs(ctrl_f) <= 0.20f) ? 0.0f : ctrl_f;
    };
    auto angle_deg = [](float x, float y) noexcept -> double {
        return std::atan2(static_cast<double>(y), static_cast<double>(x)) * (180.0 / 3.14159265358979323846);
    };

    // Unified alias parsing across Cemu-Poyo and 4glory-jit.
    CHECK(parse_rectangle_profile(nullptr) == RectangleProfile::Off);
    CHECK(parse_rectangle_profile("") == RectangleProfile::Off);
    CHECK(parse_rectangle_profile("off") == RectangleProfile::Off);
    CHECK(parse_rectangle_profile("pplus") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("projectplus") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("project_plus") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("project-plus") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("project+") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("p+") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("4xm") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("1") == RectangleProfile::ProjectPlus);
    CHECK(parse_rectangle_profile("ultimate") == RectangleProfile::Ultimate);
    CHECK(parse_rectangle_profile("ult") == RectangleProfile::Ultimate);
    CHECK(parse_rectangle_profile("melee") == RectangleProfile::Ultimate);
    CHECK(parse_rectangle_profile("2") == RectangleProfile::Ultimate);
    CHECK(parse_rectangle_profile("garbage") == RectangleProfile::Off);

    RectangleProfile strict_out = RectangleProfile::Ultimate;
    CHECK(try_parse_rectangle_profile("off", strict_out) && strict_out == RectangleProfile::Off);
    CHECK(try_parse_rectangle_profile("4XM", strict_out) && strict_out == RectangleProfile::ProjectPlus);
    CHECK(try_parse_rectangle_profile("Melee", strict_out) && strict_out == RectangleProfile::Ultimate);
    CHECK(!try_parse_rectangle_profile("invalid_mode", strict_out));
    CHECK(parse_rectangle_bool("1") && parse_rectangle_bool("true") && parse_rectangle_bool("ON"));
    CHECK(!parse_rectangle_bool(nullptr) && !parse_rectangle_bool("0") && !parse_rectangle_bool("false"));

    // Off = untouched retail nn_hpad (zero real-GCC regression).
    const Smash4Pad off = map_raw_gc_to_smash4_pad(kBtnUp | kBtnDown, 198u, 128u, 128u, 128u, 49u, 0u,
                                                   RectangleProfile::Off, true);
    CHECK(off.sx == 55 && off.sy == 0 && off.tl == 19u && off.buttons == (kBtnUp | kBtnDown));

    // ProjectPlus golden vectors + 3-stage Smash 4 / 4xM ctrl_f pipeline + LS=49 -> 48 trigger lift.
    // Pure cardinals boost to kStickMax (56) / kSubstickMax (44) for full CSS cursor speed while ctrl_f == 1.000.
    const Smash4Pad pp_full = map_raw_gc_to_smash4_pad(0u, 228u, 128u, 228u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
    CHECK(pp_full.sx == kStickMax && pp_full.cx == kSubstickMax);
    CHECK(forward_smash4_ctrl_f(pp_full.sx) == 1.0f);
    CHECK(forward_smash4_ctrl_f(pp_full.cx, 43.12f) == 1.0f);

    const Smash4Pad pp_mxh = map_raw_gc_to_smash4_pad(0u, 198u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
    CHECK(pp_mxh.sx == 36);
    const float pp_mxh_f = forward_smash4_ctrl_f(pp_mxh.sx);
    CHECK(pp_mxh_f >= 0.69f && pp_mxh_f <= 0.72f); // Strictly < 0.83 Vanilla & < 0.85 4xM dash!

    const Smash4Pad pp_myh = map_raw_gc_to_smash4_pad(0u, 163u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
    CHECK(pp_myh.sx == 18);
    const float pp_myh_f = forward_smash4_ctrl_f(pp_myh.sx);
    CHECK(pp_myh_f >= 0.33f && pp_myh_f <= 0.37f);

    const Smash4Pad pp_mxv = map_raw_gc_to_smash4_pad(0u, 128u, 188u, 128u, 128u, 0u, 0u, RectangleProfile::ProjectPlus);
    CHECK(pp_mxv.sy == 31);
    const float pp_mxv_f = forward_smash4_ctrl_f(pp_mxv.sy);
    CHECK(pp_mxv_f > 0.55f && pp_mxv_f < 0.65f); // Strictly below 0.6625 tap-jump threshold!

    const Smash4Pad pp_wd_pico =
        map_raw_gc_to_smash4_pad(0u, 200u, 159u, 128u, 128u, 49u, 77u, RectangleProfile::ProjectPlus);
    CHECK(pp_wd_pico.sx == 37 && pp_wd_pico.sy == 16 && pp_wd_pico.tl == kTriggerLine && pp_wd_pico.tr == kTriggerLine);
    CHECK(std::fabs(angle_deg(forward_smash4_ctrl_f(pp_wd_pico.sx), forward_smash4_ctrl_f(pp_wd_pico.sy)) -
                    angle_deg(72.0f, 31.0f)) <= 1.0);

    const Smash4Pad pp_wd_haybox =
        map_raw_gc_to_smash4_pad(0u, 210u, 163u, 128u, 128u, 39u, 40u, RectangleProfile::ProjectPlus);
    CHECK(pp_wd_haybox.sx == 42 && pp_wd_haybox.sy == 18 && pp_wd_haybox.tl == 9u && pp_wd_haybox.tr == kTriggerLine);
    CHECK(std::fabs(angle_deg(forward_smash4_ctrl_f(pp_wd_haybox.sx), forward_smash4_ctrl_f(pp_wd_haybox.sy)) -
                    angle_deg(82.0f, 35.0f)) <= 1.0);

    const Smash4Pad pp_taunt_off =
        map_raw_gc_to_smash4_pad(kBtnUp | kBtnDown | kBtnA, 128u, 128u, 128u, 128u, 0u, 0u,
                                 RectangleProfile::ProjectPlus, false);
    CHECK(pp_taunt_off.buttons == (kBtnUp | kBtnDown | kBtnA) && pp_taunt_off.tl == 0u && pp_taunt_off.tr == 0u);

    const Smash4Pad pp_taunt_on =
        map_raw_gc_to_smash4_pad(kBtnUp | kBtnDown | kBtnA, 128u, 128u, 128u, 128u, 0u, 140u,
                                 RectangleProfile::ProjectPlus, true);
    CHECK(pp_taunt_on.buttons == kBtnA && pp_taunt_on.tl == kTriggerLine && pp_taunt_on.tr == 110u);

    // Ultimate golden vectors + 3-stage pipeline + LS=49 -> 48 trigger lift (taunt remap ignored in Ultimate).
    const Smash4Pad ult_full = map_raw_gc_to_smash4_pad(0u, 208u, 128u, 48u, 128u, 0u, 0u, RectangleProfile::Ultimate);
    CHECK(ult_full.sx == kStickMax && ult_full.cx == -kSubstickMax);
    CHECK(forward_smash4_ctrl_f(ult_full.sx) == 1.0f);
    CHECK(forward_smash4_ctrl_f(ult_full.cx, 43.12f) == -1.0f);

    const Smash4Pad ult_mxh = map_raw_gc_to_smash4_pad(0u, 181u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
    CHECK(ult_mxh.sx == 34);
    const float ult_mxh_f = forward_smash4_ctrl_f(ult_mxh.sx);
    CHECK(ult_mxh_f >= 0.65f && ult_mxh_f <= 0.68f);

    const Smash4Pad ult_myh = map_raw_gc_to_smash4_pad(0u, 155u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
    CHECK(ult_myh.sx == 17);
    const float ult_myh_f = forward_smash4_ctrl_f(ult_myh.sx);
    CHECK(ult_myh_f >= 0.32f && ult_myh_f <= 0.35f);

    CHECK(map_raw_gc_to_smash4_pad(0u, 154u, 128u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate).sx == 17);
    CHECK(map_raw_gc_to_smash4_pad(0u, 128u, 171u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate).sy == 27);

    const Smash4Pad ult_wd = map_raw_gc_to_smash4_pad(0u, 179u, 158u, 128u, 128u, 0u, 0u, RectangleProfile::Ultimate);
    CHECK(ult_wd.sx == 33 && ult_wd.sy == 19);
    CHECK(std::fabs(angle_deg(forward_smash4_ctrl_f(ult_wd.sx), forward_smash4_ctrl_f(ult_wd.sy)) -
                    angle_deg(51.0f, 30.0f)) <= 1.0);

    const Smash4Pad ult_diag =
        map_raw_gc_to_smash4_pad(kBtnUp, 168u, 154u, 128u, 128u, 49u, 94u, RectangleProfile::Ultimate, true);
    CHECK(ult_diag.sx == 26 && ult_diag.sy == 17 && ult_diag.tl == kTriggerLine && ult_diag.tr == 64u);
    CHECK(ult_diag.buttons == kBtnUp);

    // Exhaustive SSOT grid digest (10,836 vectors; must match smash4_online::wiiunet_compat.h & wup028.cpp bit-exact).
    {
        static constexpr std::array<uint8_t, 31> kAxes = {{
            0u, 28u, 48u, 58u, 68u, 75u, 88u, 93u, 101u, 102u, 113u, 127u, 128u, 129u, 143u, 154u,
            155u, 158u, 159u, 163u, 168u, 171u, 179u, 181u, 188u, 198u, 200u, 208u, 210u, 228u, 255u,
        }};
        static constexpr std::array<uint8_t, 13> kTrigs = {{
            0u, 29u, 30u, 31u, 39u, 40u, 49u, 77u, 78u, 94u, 140u, 180u, 255u,
        }};
        static constexpr std::array<uint16_t, 5> kBtns = {{0x0000u, 0x0080u, 0x0040u, 0x00C1u, 0x0FFFu}};
        uint64_t fnv = 0xcbf29ce484222325ULL;
        auto mix_pad = [&](const Smash4Pad& p) noexcept {
            const uint8_t bytes[8] = {
                static_cast<uint8_t>(p.buttons & 0xFFu),
                static_cast<uint8_t>((p.buttons >> 8) & 0xFFu),
                static_cast<uint8_t>(p.sx),
                static_cast<uint8_t>(p.sy),
                static_cast<uint8_t>(p.cx),
                static_cast<uint8_t>(p.cy),
                p.tl,
                p.tr,
            };
            for (uint8_t b : bytes) {
                fnv ^= static_cast<uint64_t>(b);
                fnv *= 0x100000001b3ULL;
            }
        };
        for (int prof_i = 0; prof_i < 3; ++prof_i) {
            const auto prof = static_cast<RectangleProfile>(prof_i);
            for (int taunt_i = 0; taunt_i < 2; ++taunt_i) {
                const bool taunt = (taunt_i != 0);
                for (uint8_t rx : kAxes) {
                    for (uint8_t ry : kAxes) {
                        mix_pad(map_raw_gc_to_smash4_pad(
                            0x00C1u, rx, ry, static_cast<uint8_t>(255u - rx), static_cast<uint8_t>(255u - ry),
                            49u, 77u, prof, taunt));
                    }
                }
                for (uint8_t tl : kTrigs) {
                    for (uint8_t tr : kTrigs) {
                        for (uint16_t b : kBtns) {
                            mix_pad(map_raw_gc_to_smash4_pad(b, 198u, 159u, 228u, 48u, tl, tr, prof, taunt));
                        }
                    }
                }
            }
        }
        CHECK(fnv == 0xd49749f8c44f5d6dULL);
    }

    // Mapped normalized stick -> raw GC bytes -> retail ClampStickCircle round-trip (Cemu-Poyo SSOT parity).
    {
        uint8_t mx = 0u, my = 0u;
        map_normalized_stick_to_gc_bytes(0.70f, 0.0f, kSmash4EffectiveStickMax, kStickMax, kStickDeadzone, mx, my);
        int8_t rx = 0, ry = 0;
        retail_clamp_stick_circle(mx, my, kStickDeadzone, kStickMax, rx, ry);
        CHECK(rx == 36 && ry == 0);
        CHECK(forward_smash4_ctrl_f(rx) >= 0.69f && forward_smash4_ctrl_f(rx) <= 0.72f);

        map_normalized_stick_to_gc_bytes(1.0f, 0.0f, kSmash4EffectiveStickMax, kStickMax, kStickDeadzone, mx, my);
        retail_clamp_stick_circle(mx, my, kStickDeadzone, kStickMax, rx, ry);
        CHECK(rx == kStickMax && ry == 0);
    }

    // Lossless unclamp bijection across entire valid main stick & C-stick disks and triggers.
    for (int sx = -kStickMax; sx <= kStickMax; ++sx) {
        for (int sy = -kStickMax; sy <= kStickMax; ++sy) {
            if (sx * sx + sy * sy > kStickMax * kStickMax) continue;
            int8_t ox = 0, oy = 0;
            retail_clamp_stick_circle(unclamp_retail_stick_axis(static_cast<int8_t>(sx), kStickDeadzone),
                                      unclamp_retail_stick_axis(static_cast<int8_t>(sy), kStickDeadzone),
                                      kStickDeadzone, kStickMax, ox, oy);
            CHECK(ox == sx && oy == sy);
        }
    }
    for (int cx = -kSubstickMax; cx <= kSubstickMax; ++cx) {
        for (int cy = -kSubstickMax; cy <= kSubstickMax; ++cy) {
            if (cx * cx + cy * cy > kSubstickMax * kSubstickMax) continue;
            int8_t ox = 0, oy = 0;
            retail_clamp_stick_circle(unclamp_retail_stick_axis(static_cast<int8_t>(cx), kSubstickDeadzone),
                                      unclamp_retail_stick_axis(static_cast<int8_t>(cy), kSubstickDeadzone),
                                      kSubstickDeadzone, kSubstickMax, ox, oy);
            CHECK(ox == cx && oy == cy);
        }
    }
    for (int t = 0; t <= kTriggerMax; ++t) {
        CHECK(retail_clamp_trigger(unclamp_retail_trigger(static_cast<uint8_t>(t))) == static_cast<uint8_t>(t));
    }

    std::printf("[PASS] test_rectangle_profile_ssot_and_bijection\n");
}

void test_handshake_late_peer_cached_ack_no_deadlock() {
    using namespace wiiunet;

    std::array<uint8_t, 32> manifest{};
    for (size_t i = 0u; i < manifest.size(); ++i) manifest[i] = static_cast<uint8_t>(0x30u + i);

    RollbackTransport t0;
    RollbackTransport t1;
    std::string err;
    CHECK(t0.open("127.0.0.1", 0u, {}, NetImpairmentConfig{}, err));
    CHECK(t1.open("127.0.0.1", 0u, {}, NetImpairmentConfig{}, err));
    const uint16_t p0 = t0.bound_port();
    const uint16_t p1 = t1.bound_port();
    t0.close();
    t1.close();

    PeerEndpoint ep1{};
    ep1.slot = 1;
    ep1.host = "127.0.0.1";
    ep1.port = p1;
    PeerEndpoint ep0{};
    ep0.slot = 0;
    ep0.host = "127.0.0.1";
    ep0.port = p0;
    CHECK(t0.open("127.0.0.1", p0, {ep1}, NetImpairmentConfig{}, err));
    CHECK(t1.open("127.0.0.1", p1, {ep0}, NetImpairmentConfig{}, err));

    // Case 1: Peer 0 already exited perform_handshake() (e.g. across a slice boundary or after
    // Peer 0's kHandshake was dropped) and now only replies via maybe_reply_late_handshake()
    // with a valid kHandshakeAck(Ok). Peer 1 MUST complete perform_handshake() cleanly without
    // deadlocking waiting for a second kHandshake from Peer 0.
    constexpr uint32_t kSid = 87854254u;
    std::atomic<bool> stop_p0{false};
    std::thread p0_thr([&]() {
        uint8_t buf[kMaxDatagramBytes]{};
        while (!stop_p0.load(std::memory_order_acquire)) {
            size_t len = 0u;
            int from_slot = -1;
            if (t0.recv_packet_into(buf, sizeof(buf), len, &from_slot)) {
                t0.maybe_reply_late_handshake(
                    buf, len, kSid, /*local_slot=*/0, /*num_players=*/2, /*local_delay=*/1,
                    /*max_rollback=*/8, manifest, /*now_us=*/100'000ull, kWireCapAll,
                    /*negotiated_session_seed=*/0ull, from_slot);
            } else {
                (void)t0.wait_readable(5);
            }
        }
    });

    HandshakeConfig hcfg{};
    hcfg.session_id = kSid;
    hcfg.local_slot = 1;
    hcfg.num_players = 2;
    hcfg.local_delay = 1;
    hcfg.max_rollback = 8;
    hcfg.content_manifest_hash = manifest;
    hcfg.timeout_ms = 600u;
    hcfg.local_caps = kWireCapAll;
    hcfg.local_checksum_mode = kChecksumModeCrossplayV2;

    const HandshakeResult res = t1.perform_handshake(hcfg);
    stop_p0.store(true, std::memory_order_release);
    p0_thr.join();

    CHECK(res.ok);
    CHECK(!res.timed_out);
    CHECK(res.negotiated_caps == kWireCapAll);

    // Case 2: Fail-closed guard - a kHandshakeAck(Ok) with mismatched max_rollback MUST still be rejected.
    stop_p0.store(false, std::memory_order_release);
    std::thread p0_bad_thr([&]() {
        uint8_t buf[kMaxDatagramBytes]{};
        while (!stop_p0.load(std::memory_order_acquire)) {
            size_t len = 0u;
            int from_slot = -1;
            if (t0.recv_packet_into(buf, sizeof(buf), len, &from_slot)) {
                WirePacket ack{};
                ack.type = PacketType::kHandshakeAck;
                ack.session_id = kSid + 1u;
                ack.sender_slot = 0u;
                ack.header_flags = kWireCapAll;
                ack.num_players = 2u;
                ack.local_delay = 1u;
                ack.max_rollback = 4u; // Mismatches peer 1's max_rollback=8!
                ack.handshake_status = kHandshakeStatusOk;
                ack.manifest_sha256 = manifest;
                std::array<uint8_t, kMaxDatagramBytes> wire{};
                size_t wire_len = 0u;
                if (encode_wire_packet(ack, wire, wire_len)) {
                    (void)t0.send_to_slot(1, wire.data(), wire_len, 200'000ull, true);
                }
            } else {
                (void)t0.wait_readable(5);
            }
        }
    });

    HandshakeConfig bad_cfg = hcfg;
    bad_cfg.session_id = kSid + 1u;
    const HandshakeResult bad_res = t1.perform_handshake(bad_cfg);
    stop_p0.store(true, std::memory_order_release);
    p0_bad_thr.join();
    CHECK(!bad_res.ok);
    CHECK(bad_res.config_mismatch);

    t0.close();
    t1.close();
    std::printf("[PASS] test_handshake_late_peer_cached_ack_no_deadlock\n");
}

void test_sa_110ms_direct_preference_monotonic_punch_rtt_and_delay_update() {
    using namespace wiiunet;

    // 1. Default RelayConfig values: 3500ms load-skew grace + 5ms direct-prefer margin.
    {
        RelayConfig dcfg{};
        CHECK(dcfg.direct_prefer_ms == 3500u);
        CHECK(dcfg.direct_rtt_hysteresis_ms == 5u);
    }

    // 2. Symmetric Direct-over-Relay preference policy:
    //    - Never estimate 2-leg relay RTT as 2 * one_leg_us (relayed_e2e_rtt_us == 0 -> prefer direct immediately!).
    //    - Prefer Direct P2P on ties and near-ties (105ms direct vs 106ms relay, or 110ms direct vs 105ms relay).
    //    - Only stay on relay if direct RTT exceeds relayed e2e RTT + margin (e.g. 125ms vs 105ms).
    {
        CHECK(RelayClient::should_prefer_direct_over_relay(105'000ull, 0ull, 5u));
        CHECK(RelayClient::should_prefer_direct_over_relay(105'000ull, 106'000ull, 5u));
        CHECK(RelayClient::should_prefer_direct_over_relay(105'000ull, 105'000ull, 5u));
        CHECK(RelayClient::should_prefer_direct_over_relay(110'000ull, 105'000ull, 5u));
        CHECK(!RelayClient::should_prefer_direct_over_relay(111'000ull, 105'000ull, 5u));
        CHECK(!RelayClient::should_prefer_direct_over_relay(130'000ull, 105'000ull, 5u));
        CHECK(RelayClient::should_prefer_direct_over_relay(0ull, 105'000ull, 5u));
    }

    // 3. Monotonic reciprocal kPunch RTT (zero 0ms/26ms/48ms overwrite corruption) + split-route keepalive.
    {
        auto open_loopback_v4 = [](uint16_t& port_out) -> udp::UdpSock {
            udp::UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s == udp::kBadSock) return udp::kBadSock;
            udp::set_nonblocking(s);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(0x7F000001u);
            if (bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
                udp::close_sock(s);
                return udp::kBadSock;
            }
            udp::SockLen sl = sizeof(a);
            if (getsockname(s, reinterpret_cast<sockaddr*>(&a), &sl) != 0) {
                udp::close_sock(s);
                return udp::kBadSock;
            }
            port_out = ntohs(a.sin_port);
            return s;
        };
        auto recv_nb = [](udp::UdpSock s, uint8_t* dst, size_t cap) -> int {
            sockaddr_in fa{};
            udp::SockLen fl = sizeof(fa);
            return static_cast<int>(recvfrom(s, reinterpret_cast<char*>(dst), static_cast<int>(cap), 0,
                                             reinterpret_cast<sockaddr*>(&fa), &fl));
        };

        uint16_t peer_port = 0u;
        uint16_t relay_port = 0u;
        udp::UdpSock peer_sock = open_loopback_v4(peer_port);
        udp::UdpSock relay_sock = open_loopback_v4(relay_port);
        CHECK(peer_sock != udp::kBadSock && peer_port != 0u);
        CHECK(relay_sock != udp::kBadSock && relay_port != 0u);

        RelayConfig rcfg{};
        rcfg.bind_host = "127.0.0.1";
        rcfg.relay_host = "127.0.0.1";
        rcfg.relay_port = relay_port;
        rcfg.match_id = 0x55AA1122u;
        rcfg.relay_token = 0x1122334455667788ull;
        rcfg.connect_token = 0xCAFEBABE12345678ull;
        rcfg.local_slot = 0;
        rcfg.num_players = 2;
        rcfg.policy = RelayPolicy::kAuto;
        rcfg.direct_prefer_ms = 500u;
        rcfg.enable_low_ttl_opener = false;
        rcfg.enable_low_port_punch = false;
        rcfg.enable_port_stride_prediction = false;
        rcfg.enable_upnp_natpmp = false;
        rcfg.enable_qos = false;
        RelayPeerTarget tgt{};
        tgt.slot = 1;
        tgt.external_host = "127.0.0.1";
        tgt.external_port = peer_port;
        rcfg.peers.push_back(tgt);

        RelayClient rc;
        std::string err;
        CHECK(rc.open(rcfg, err));
        const uint64_t t0 = rc.opened_at_us();
        const uint32_t loopback_be = htonl(0x7F000001u);

        // Step A: Register with fake relay (1-leg = 16ms) so relay is warm & active.
        rc.poll_once(t0 + 1'000ull);
        uint8_t rx_buf[kRelayMaxDatagramBytes]{};
        bool saw_first_punch = false;
        uint16_t first_punch_attempt = 0u;
        for (int tries = 0; tries < 20 && !saw_first_punch; ++tries) {
            const int n = recv_nb(peer_sock, rx_buf, sizeof(rx_buf));
            if (n <= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            RelayPacket rp{};
            if (decode_relay_packet(rx_buf, static_cast<size_t>(n), rp) && rp.type == RelayMsgType::kPunch) {
                first_punch_attempt = rp.attempt;
                saw_first_punch = true;
            }
        }
        CHECK(saw_first_punch);

        // Inject RelayRegisterAck from relay at +16ms (1-leg relay RTT = 16ms).
        {
            RelayPacket rack{};
            rack.type = RelayMsgType::kRelayRegisterAck;
            rack.match_id = rcfg.match_id;
            rack.token = rcfg.relay_token;
            rack.slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), loopback_be, relay_port, t0 + 16'000ull);
        }

        // Step B: At t0 + 40ms, inject an inbound peer kPunch -> triggers reciprocal kPunch!
        // Before the fix, reciprocal kPunch collided with punch_attempt and overwrote punch_tx_us[attempt]
        // with t0 + 40ms (corrupting the RTT of attempt #0 from 105ms down to 65ms!).
        {
            RelayPacket peer_p{};
            peer_p.type = RelayMsgType::kPunch;
            peer_p.match_id = rcfg.match_id;
            peer_p.token = rcfg.connect_token;
            peer_p.slot = 1u;
            peer_p.dst_slot = 0u;
            peer_p.attempt = 7u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(peer_p, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), loopback_be, peer_port, t0 + 40'000ull);
        }

        // Verify the reciprocal kPunch transmitted to peer_sock used a strictly newer attempt number!
        bool saw_recip_punch = false;
        uint16_t recip_attempt = 0u;
        for (int tries = 0; tries < 20 && !saw_recip_punch; ++tries) {
            const int n = recv_nb(peer_sock, rx_buf, sizeof(rx_buf));
            if (n <= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            RelayPacket rp{};
            if (decode_relay_packet(rx_buf, static_cast<size_t>(n), rp) && rp.type == RelayMsgType::kPunch) {
                recip_attempt = rp.attempt;
                saw_recip_punch = true;
            }
        }
        CHECK(saw_recip_punch && recip_attempt > first_punch_attempt);

        // Step C: At t0 + 106ms, inject kPunchAck for first_punch_attempt (true RTT = 105ms!).
        {
            RelayPacket pack{};
            pack.type = RelayMsgType::kPunchAck;
            pack.match_id = rcfg.match_id;
            pack.token = rcfg.connect_token;
            pack.slot = 1u;
            pack.dst_slot = 0u;
            pack.attempt = first_punch_attempt;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(pack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), loopback_be, peer_port, t0 + 106'000ull);
        }
        rc.poll_once(t0 + 107'000ull);
        const uint16_t measured_dir_ms = rc.peer_direct_rtt_ms(1);
        CHECK(measured_dir_ms >= 100u && measured_dir_ms <= 110u);
        // Because relayed_e2e_rtt_us == 0 (never estimated as 2 * 16ms = 32ms!), route upgrades to Direct P2P!
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);

        // Step D: True split-route test: create a second RelayClient that is currently on kRegionalRelay
        // (because direct_rtt=105ms > relayed_e2e=20ms + 5ms) WHILE pb.direct_ready == true, and verify
        // it STILL sends direct kKeepalive to peer_sock so the remote peer never trips direct_failover_quiet_ms!
        {
            RelayClient rc_split;
            RelayConfig sc = rcfg;
            sc.direct_prefer_ms = 50u;
            sc.direct_rtt_hysteresis_ms = 5u;
            CHECK(rc_split.open(sc, err));
            const uint64_t s0 = rc_split.opened_at_us();
            rc_split.poll_once(s0 + 1'000ull);
            // Capture initial punch attempt for rc_split
            uint16_t sp_att = 0u;
            bool got_sp = false;
            for (int tries = 0; tries < 20 && !got_sp; ++tries) {
                const int n = recv_nb(peer_sock, rx_buf, sizeof(rx_buf));
                if (n <= 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
                RelayPacket rp{};
                if (decode_relay_packet(rx_buf, static_cast<size_t>(n), rp) && rp.type == RelayMsgType::kPunch) {
                    sp_att = rp.attempt;
                    got_sp = true;
                }
            }
            CHECK(got_sp);
            // Register relay at +10ms, then advance past direct_prefer_ms (60ms) so route enters kRegionalRelay
            // and emits an S4RP e2e ping through relay_sock!
            while (recv_nb(relay_sock, rx_buf, sizeof(rx_buf)) > 0) {}
            {
                RelayPacket rack{};
                rack.type = RelayMsgType::kRelayRegisterAck;
                rack.match_id = sc.match_id;
                rack.token = sc.relay_token;
                rack.slot = 0u;
                std::vector<uint8_t> wire;
                CHECK(encode_relay_packet(rack, wire));
                rc_split.inject_inbound_v4_for_test(wire.data(), wire.size(), loopback_be, relay_port, s0 + 10'000ull);
            }
            rc_split.poll_once(s0 + 60'000ull);
            CHECK(rc_split.peer_route(1) == RelayRouteKind::kRegionalRelay);
            // Next poll emits S4RP e2e ping on the active kRegionalRelay route!
            rc_split.poll_once(s0 + 61'000ull);
            // Intercept S4RP ping sent to relay_sock and echo S4RP pong at +20ms (relayed e2e RTT = 20ms).
            bool echoed_s4rp = false;
            for (int tries = 0; tries < 20 && !echoed_s4rp; ++tries) {
                const int n = recv_nb(relay_sock, rx_buf, sizeof(rx_buf));
                if (n <= 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
                RelayPacket rp{};
                if (decode_relay_packet(rx_buf, static_cast<size_t>(n), rp) &&
                    rp.type == RelayMsgType::kRelayData && rp.payload.size() == 16u &&
                    std::memcmp(rp.payload.data(), "S4RP", 4) == 0 && rp.payload[5] == 1u) {
                    RelayPacket pong = rp;
                    pong.slot = 1u;
                    pong.dst_slot = 0u;
                    pong.payload[5] = 2u; // kS4rpKindPong
                    std::vector<uint8_t> wire;
                    CHECK(encode_relay_packet(pong, wire));
                    rc_split.inject_inbound_v4_for_test(wire.data(), wire.size(), loopback_be, relay_port, s0 + 80'000ull);
                    echoed_s4rp = true;
                }
            }
            CHECK(echoed_s4rp);
            // Now land direct kPunchAck at +106ms (direct RTT = 105ms > 20ms + 5ms -> stays on kRegionalRelay
            // while direct_ready == true!).
            {
                RelayPacket pack{};
                pack.type = RelayMsgType::kPunchAck;
                pack.match_id = sc.match_id;
                pack.token = sc.connect_token;
                pack.slot = 1u;
                pack.dst_slot = 0u;
                pack.attempt = sp_att;
                std::vector<uint8_t> wire;
                CHECK(encode_relay_packet(pack, wire));
                rc_split.inject_inbound_v4_for_test(wire.data(), wire.size(), loopback_be, peer_port, s0 + 106'000ull);
            }
            rc_split.poll_once(s0 + 107'000ull);
            CHECK(rc_split.peer_route(1) == RelayRouteKind::kRegionalRelay);
            // Drain peer_sock, advance 150ms (> 100ms direct_ka_interval_us), and verify direct kKeepalive is sent!
            while (recv_nb(peer_sock, rx_buf, sizeof(rx_buf)) > 0) {}
            rc_split.poll_once(s0 + 260'000ull);
            bool saw_direct_keepalive_on_relay = false;
            for (int tries = 0; tries < 20 && !saw_direct_keepalive_on_relay; ++tries) {
                const int n = recv_nb(peer_sock, rx_buf, sizeof(rx_buf));
                if (n <= 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
                RelayPacket rp{};
                if (decode_relay_packet(rx_buf, static_cast<size_t>(n), rp) && rp.type == RelayMsgType::kKeepalive) {
                    saw_direct_keepalive_on_relay = true;
                }
            }
            CHECK(saw_direct_keepalive_on_relay);
            rc_split.close();
        }

        rc.close();
        udp::close_sock(peer_sock);
        udp::close_sock(relay_sock);
    }

    // 4. RollbackSession::set_local_delay_before_start preserves remote RTT & confirmed Frame 0 inputs,
    //    and fails closed once local Frame 0 has been submitted.
    {
        SessionConfig scfg{};
        scfg.session_id = 0x44556677u;
        scfg.local_slot = 0;
        scfg.num_players = 2;
        scfg.local_delay = 1;
        scfg.max_rollback = 8;
        scfg.input_size = kSmash4InputSize;
        scfg.classifier = &smash4_hpad_classifier();
        RollbackSession sess(scfg);

        // Inject remote Frame 0 input AND a kPing/kPong RTT sample before local submits Frame 0.
        WirePacket in0{};
        in0.type = PacketType::kInput;
        in0.session_id = scfg.session_id;
        in0.sender_slot = 1u;
        in0.latest_frame = 0;
        in0.ack_frame = -1;
        in0.input_count = 1;
        in0.inputs[0].data[0] = 0x5Au;
        std::array<uint8_t, kMaxDatagramBytes> wbuf{};
        size_t wlen = 0u;
        CHECK(encode_wire_packet(in0, wbuf, wlen, kSmash4InputSize));
        CHECK(sess.on_packet_received(std::span<const uint8_t>(wbuf.data(), wlen), 1'000'000ull, 1));
        CHECK(sess.all_remote_peers_confirmed_frame(0));

        // Updating local delay 1 -> 3 BEFORE local submit succeeds and preserves remote frame 0!
        CHECK(sess.set_local_delay_before_start(3));
        CHECK(sess.config().local_delay == 3);
        CHECK(sess.all_remote_peers_confirmed_frame(0));

        // Submitting local Frame 0 locks local_delay; subsequent update must fail closed.
        InputBlob b{};
        CHECK(sess.submit_local_input(b, 1'016'667ull));
        CHECK(!sess.set_local_delay_before_start(2));
        CHECK(sess.config().local_delay == 3);
    }

    std::printf("[PASS] test_sa_110ms_direct_preference_monotonic_punch_rtt_and_delay_update\n");
}

void test_jp_pppoe_ssdp_punch_window_and_stride_isolation() {
    // 1. SSDP search targets include WANPPPConnection:1 and upnp:rootdevice, and default timeout is 2000ms.
    CHECK(kDefaultUpnpSsdpDiscoveryTimeoutMs == 2000u);
    bool has_wanppp = false;
    bool has_rootdev = false;
    for (const char* st : kUpnpSsdpSearchTargets) {
        if (std::string_view(st) == "urn:schemas-upnp-org:service:WANPPPConnection:1") has_wanppp = true;
        if (std::string_view(st) == "upnp:rootdevice") has_rootdev = true;
    }
    CHECK(has_wanppp);
    CHECK(has_rootdev);

    // 2. Default punch_timeout_ms >= direct_prefer_ms and effective_punch_timeout_ms extends by peer_first_wait_ms.
    {
        RelayConfig def{};
        CHECK(def.punch_timeout_ms >= def.direct_prefer_ms);
        CHECK(RelayClient::effective_punch_timeout_ms(def) == def.punch_timeout_ms);

        RelayConfig lowered{};
        lowered.direct_prefer_ms = 3500u;
        lowered.punch_timeout_ms = 2500u;
        CHECK(RelayClient::effective_punch_timeout_ms(lowered) == 3500u);

        lowered.carrier_changed_port_dslite = true;
        lowered.peer_first_wait_ms = 1000u;
        CHECK(RelayClient::effective_punch_timeout_ms(lowered) == 4500u);
    }

    // 3. Local router observed_port_stride (+17) NEVER pollutes remote peer's punch plan;
    //    explicitly signaled RelayPeerTarget::peer_port_stride (+3) DOES apply to that peer.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = 43298u;
        cfg.match_id = 0x57310905u;
        cfg.relay_token = 0x1111222233334444ull;
        cfg.connect_token = 0x5555666677778888ull;
        cfg.local_slot = 0;
        cfg.num_players = 3;
        cfg.policy = RelayPolicy::kAuto;
        cfg.mm_observed_port = 40000u;
        cfg.enable_low_ttl_opener = false;
        cfg.enable_low_port_punch = false;
        cfg.enable_port_stride_prediction = true;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;

        RelayPeerTarget p1{1, "198.51.100.31", 50000u, "", 0u, "", 0u, 0};  // unknown remote stride
        RelayPeerTarget p2{2, "198.51.100.32", 52000u, "", 0u, "", 0u, 3};  // signaled remote stride +3
        cfg.peers.push_back(p1);
        cfg.peers.push_back(p2);

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));

        const uint32_t ip1 = htonl((198u << 24) | (51u << 16) | (100u << 8) | 31u);
        const uint32_t ip2 = htonl((198u << 24) | (51u << 16) | (100u << 8) | 32u);
        std::vector<uint16_t> ports1, ports2;
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t dst_port, const uint8_t* data, size_t len) {
            RelayPacket pkt{};
            if (!decode_relay_packet(data, len, pkt) || pkt.type != RelayMsgType::kPunch) return;
            if (dst_ip == ip1) ports1.push_back(dst_port);
            if (dst_ip == ip2) ports2.push_back(dst_port);
        });

        const uint64_t t0 = rc.opened_at_us();
        RelayPacket rack{};
        rack.type = RelayMsgType::kRelayRegisterAck;
        rack.match_id = cfg.match_id;
        rack.slot = 0u;
        rack.status = 0u;
        rack.observed_ipv4_be = htonl((203u << 24) | (0u << 16) | (113u << 8) | 9u);
        rack.observed_port = 40017u; // local stride = +17
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(rack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), htonl(INADDR_LOOPBACK), cfg.relay_port, t0 + 5'000ull);
        CHECK(rc.observed_port_stride() == 17);

        uint64_t now = t0 + 10'000ull;
        for (int s = 0; s < 6; ++s) {
            rc.poll_once(now);
            now += 70'000ull;
        }
        // Peer 1 (unknown stride): must probe +1 (50001) and NEVER local router's +17 (50017).
        CHECK(std::find(ports1.begin(), ports1.end(), uint16_t(50001u)) != ports1.end());
        CHECK(std::find(ports1.begin(), ports1.end(), uint16_t(50017u)) == ports1.end());
        // Peer 2 (explicitly signaled stride +3): must probe +3 (52003) and NEVER local +17 (52017).
        CHECK(std::find(ports2.begin(), ports2.end(), uint16_t(52003u)) != ports2.end());
        CHECK(std::find(ports2.begin(), ports2.end(), uint16_t(52017u)) == ports2.end());
        rc.close();
    }

    std::printf("[PASS] test_jp_pppoe_ssdp_punch_window_and_stride_isolation\n");
}

// ---------------------------------------------------------------------------
// Test 17: Exhaustive Bone-Stock Vanilla OEM GCC Equivalence, Springless
//          Digital-Click Pass-Through & Room Trigger-Fix Policy Matrix
// ---------------------------------------------------------------------------
void test_vanilla_digital_click_passthrough_bone_stock_equivalence() {
    // 1. Exhaustive spring-intact OEM GCC domain: raw triggerL in [0..255] x triggerR in [0..255]
    //    (65,536 combinations), with digital click (kBtnL/kBtnR) asserted whenever clamped >= kTriggerLine,
    //    AND also without digital click across all 256x256 analog travel values.
    //    Assert 100% BIT-FOR-BIT IDENTICAL Smash4Pad + 8-byte S4NT wire bytes vs bone-stock Vanilla!
    uint64_t checked_oem_states = 0u;
    for (int raw_l = 0; raw_l <= 255; ++raw_l) {
        const uint8_t tl = retail_clamp_trigger(static_cast<uint8_t>(raw_l));
        for (int raw_r = 0; raw_r <= 255; ++raw_r) {
            const uint8_t tr = retail_clamp_trigger(static_cast<uint8_t>(raw_r));
            // Spring-intact OEM GCC: digital click ONLY engages when analog >= kTriggerLine (48).
            const int max_l_click = (tl >= kTriggerLine) ? 1 : 0;
            const int max_r_click = (tr >= kTriggerLine) ? 1 : 0;
            for (int cl = 0; cl <= max_l_click; ++cl) {
                for (int cr = 0; cr <= max_r_click; ++cr) {
                    const uint16_t btns = static_cast<uint16_t>(
                        kBtnA | (cl ? kBtnL : 0u) | (cr ? kBtnR : 0u));
                    const Smash4Pad stock = map_raw_gc_to_smash4_pad(
                        btns, 160u, 110u, 140u, 120u,
                        static_cast<uint8_t>(raw_l), static_cast<uint8_t>(raw_r),
                        RectangleProfile::Off);
                    Smash4Pad with_pass = stock;
                    apply_local_gc_digital_click_passthrough(with_pass, true);
                    CHECK(with_pass == stock);

                    uint8_t wire_stock[kSmash4InputSize]{};
                    uint8_t wire_pass[kSmash4InputSize]{};
                    pack_smash4_pad(stock, wire_stock);
                    pack_smash4_pad(with_pass, wire_pass);
                    CHECK(std::memcmp(wire_stock, wire_pass, kSmash4InputSize) == 0);
                    ++checked_oem_states;
                }
            }
        }
    }
    CHECK(checked_oem_states > 65536u);

    // 2. Springless GCC / tall trigger plugs / mechanical ProGCC 3.2:
    //    digital click with analog < kTriggerLine (tl in [0..47], raw [0..77]) promotes tl/tr to kTriggerMax (150)
    //    WITHOUT ever setting kBtnL/kBtnR on analog-only light presses!
    for (int raw_l = 0; raw_l <= 77; ++raw_l) {
        const uint8_t clamped_l = retail_clamp_trigger(static_cast<uint8_t>(raw_l));
        CHECK(clamped_l < kTriggerLine);
        Smash4Pad springless{};
        springless.buttons = kBtnL;
        springless.tl = clamped_l;
        springless.tr = 12u;
        apply_local_gc_digital_click_passthrough(springless, true);
        CHECK(springless.tl == static_cast<uint8_t>(kTriggerMax));
        CHECK(springless.tr == 12u);
        CHECK(springless.buttons == kBtnL);

        // Disabled (guest mod auto-yield): 100% untouched!
        Smash4Pad yielded{};
        yielded.buttons = kBtnL | kBtnR;
        yielded.tl = clamped_l;
        yielded.tr = clamped_l;
        apply_local_gc_digital_click_passthrough(yielded, false);
        CHECK(yielded.tl == clamped_l);
        CHECK(yielded.tr == clamped_l);
    }
    for (int raw_r = 0; raw_r <= 77; ++raw_r) {
        const uint8_t clamped_r = retail_clamp_trigger(static_cast<uint8_t>(raw_r));
        Smash4Pad springless{};
        springless.buttons = kBtnR;
        springless.tl = 0u;
        springless.tr = clamped_r;
        apply_local_gc_digital_click_passthrough(springless, true);
        CHECK(springless.tr == static_cast<uint8_t>(kTriggerMax));
        CHECK(springless.tl == 0u);
        CHECK(springless.buttons == kBtnR);
    }

    // Analog light-press WITHOUT digital click must NEVER synthesize kBtnL/kBtnR or alter tl/tr.
    for (uint8_t ana = 0u; ana <= kTriggerMax; ++ana) {
        Smash4Pad light{};
        light.buttons = 0u;
        light.tl = ana;
        light.tr = ana;
        apply_local_gc_digital_click_passthrough(light, true);
        CHECK(light.buttons == 0u);
        CHECK(light.tl == ana);
        CHECK(light.tr == ana);
    }

    // 3. Room Trigger-Fix policy matrix:
    //    - Vanilla outside Rooms (Ranked/Unranked): strictly OFF even if toggles are true.
    CHECK(!resolve_room_gc_trigger_fix_enabled(/*inRoom=*/false, /*vanilla=*/true, true, true, false));
    //    - Vanilla inside Room: default OFF, toggleable ON, yields OFF if guest mod patched triggers.
    CHECK(!resolve_room_gc_trigger_fix_enabled(/*inRoom=*/true, /*vanilla=*/true, false, false, false));
    CHECK(resolve_room_gc_trigger_fix_enabled(/*inRoom=*/true, /*vanilla=*/true, true, false, false));
    CHECK(!resolve_room_gc_trigger_fix_enabled(/*inRoom=*/true, /*vanilla=*/true, true, true, true));
    //    - Mod inside Room: honors toggle ON/OFF, yields OFF if guest mod patched triggers.
    CHECK(resolve_room_gc_trigger_fix_enabled(/*inRoom=*/true, /*vanilla=*/false, true, true, false));
    CHECK(!resolve_room_gc_trigger_fix_enabled(/*inRoom=*/true, /*vanilla=*/false, false, true, false));
    CHECK(!resolve_room_gc_trigger_fix_enabled(/*inRoom=*/true, /*vanilla=*/false, true, true, true));

    std::printf("[PASS] test_vanilla_digital_click_passthrough_bone_stock_equivalence (%llu OEM states bit-exact)\n",
                static_cast<unsigned long long>(checked_oem_states));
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
    test_25k_adversarial_torture_suite();
    test_connect_token_multi_ip_cgnat();
    test_dslite_aftr_detection_and_peer_first_holdback();
    test_ttl2_open_lead_and_midmatch_low_port_repunch();
    test_loop_watch_os_stall_attribution();
    test_rectangle_profile_ssot_and_bijection();
    test_handshake_late_peer_cached_ack_no_deadlock();
    test_sa_110ms_direct_preference_monotonic_punch_rtt_and_delay_update();
    test_jp_pppoe_ssdp_punch_window_and_stride_isolation();
    test_vanilla_digital_click_passthrough_bone_stock_equivalence();

    if (g_failures == 0) {
        std::printf("[PASS] wiiunet_core_test: all 17 suites passed (0 allocs on hot path, 25k torture, NAT+LoopWatch+RectangleProfile+LateAck+SA110ms+JpPppoeStride+VanillaDigitalClick)\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] wiiunet_core_test: %d failure(s)\n", g_failures);
    return 1;
}
