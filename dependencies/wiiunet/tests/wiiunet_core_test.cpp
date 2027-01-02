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
    p_prev1.cx = 10;  // strictly decaying inward below 21 from >=21 -> settles to 0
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
        const uint64_t ttl2_after_initial = rc.stats().ttl2_opener_packets;
        CHECK(ttl2_after_initial == 1u);

        // Advance through initial-fallback TTL=2 reopen + 3 mid-match upgrade probes + 20ms paced drain of all 8 low ports (1024..1031).
        for (int step = 0; step < 90; ++step) {
            rc.poll_once(now);
            now += 20'000ull;
        }
        CHECK(rc.stats().ttl2_opener_packets == ttl2_after_initial + 1u);
        CHECK(rc.stats().low_port_punch_packets >= lp_before_bg + kPunchLowPortCount);
        const uint64_t ttl2_before_failover = rc.stats().ttl2_opener_packets;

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

    // 1. Default RelayConfig values: 3500ms load-skew grace + 15ms direct-prefer margin.
    {
        RelayConfig dcfg{};
        CHECK(dcfg.direct_prefer_ms == 3500u);
        CHECK(dcfg.direct_rtt_hysteresis_ms == 15u);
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

void test_brawlonline_nat_p0_p1_fixes() {
    udp::ensure_wsa();
    auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
        return htonl((uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d));
    };

    // 1. UPnP SSDP: WANIPConnection:2 included, IP_MULTICAST_IF helper + multi-NIC plan,
    //    and 0ms immediate return when boot cache confirmed no mapper.
    {
        bool has_wanip2 = false;
        for (const char* st : kUpnpSsdpSearchTargets) {
            if (std::string_view(st) == "urn:schemas-upnp-org:service:WANIPConnection:2") has_wanip2 = true;
        }
        CHECK(has_wanip2);

        const uint32_t gw_local = ipv4_be(192, 168, 1, 50);
        const uint32_t wsl_nic = ipv4_be(172, 24, 16, 1);
        const uint32_t lo_ip = ipv4_be(127, 0, 0, 1);
        const auto plan = build_upnp_ssdp_interface_plan(gw_local, {wsl_nic, gw_local, lo_ip});
        CHECK(plan.size() == 2u);
        CHECK(plan[0] == gw_local);
        CHECK(plan[1] == wsl_nic);

        // Verify set_ipv4_multicast_interface rejects loopback/zero and sets IP_MULTICAST_IF on active NIC.
        udp::UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        CHECK(s != udp::kBadSock);
        CHECK(!set_ipv4_multicast_interface(static_cast<uintptr_t>(s), 0u));
        CHECK(!set_ipv4_multicast_interface(static_cast<uintptr_t>(s), lo_ip));
        const auto active_nics = enumerate_rfc1918_ipv4_interfaces();
        if (!active_nics.empty()) {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = htonl(INADDR_ANY);
            sa.sin_port = 0;
            if (bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0) {
                CHECK(set_ipv4_multicast_interface(static_cast<uintptr_t>(s), active_nics[0]));
                in_addr got{};
                udp::SockLen gl = sizeof(got);
                if (getsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<char*>(&got), &gl) == 0) {
                    CHECK(got.s_addr == active_nics[0]);
                }
            }
        }
        udp::close_sock(s);

        // Negative boot cache -> 0ms immediate return on map_udp_port_async (zero LAN multicast).
        NatPortMapper::set_shared_boot_cache_no_mapper_for_test(true);
        NatPortMapper mapper;
        CHECK(mapper.boot_confirmed_no_mapper());
        const uint64_t t_before = udp::steady_now_us();
        mapper.map_udp_port_async(45200u, ipv4_be(198, 51, 100, 10), false);
        NatMappingStatus st{};
        CHECK(mapper.wait_done(2000u, &st));
        const uint64_t elapsed_ms = (udp::steady_now_us() - t_before) / 1000ull;
        CHECK(st.discovery_done);
        CHECK(!st.mapped);
        CHECK(elapsed_ms < 100u);
        NatPortMapper::reset_shared_boot_cache_for_test();
    }

    // 2. Per-peer hold_peer_first_v4 in a 4P room: slot 1 held, slots 2 & 3 punch immediately at t=0.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x57400001u;
        cfg.connect_token = 0x1020304050607080ull;
        cfg.local_slot = 0;
        cfg.num_players = 4;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.carrier_changed_port_dslite = false;
        cfg.peer_first_wait_ms = 1000u;
        cfg.enable_low_ttl_opener = false;
        cfg.enable_low_port_punch = false;
        cfg.enable_port_stride_prediction = false;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;

        RelayPeerTarget p1{1, "198.51.100.11", 41001u, "", 0u, "", 0u, 0, /*hold_peer_first_v4=*/true};
        RelayPeerTarget p2{2, "198.51.100.12", 41002u, "", 0u, "", 0u, 0, /*hold_peer_first_v4=*/false};
        RelayPeerTarget p3{3, "198.51.100.13", 41003u, "", 0u, "", 0u, 0, /*hold_peer_first_v4=*/false};
        cfg.peers = {p1, p2, p3};
        CHECK(RelayClient::effective_punch_timeout_ms(cfg) == cfg.punch_timeout_ms + cfg.peer_first_wait_ms);

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        std::array<int, 4> punch_tx{};
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t, const uint8_t* data, size_t len) {
            RelayPacket pkt{};
            if (!decode_relay_packet(data, len, pkt) || pkt.type != RelayMsgType::kPunch) return;
            if (dst_ip == ipv4_be(198, 51, 100, 11)) ++punch_tx[1];
            if (dst_ip == ipv4_be(198, 51, 100, 12)) ++punch_tx[2];
            if (dst_ip == ipv4_be(198, 51, 100, 13)) ++punch_tx[3];
        });

        const uint64_t t0 = rc.opened_at_us();
        rc.poll_once(t0 + 10'000ull);
        CHECK(punch_tx[1] == 0);
        CHECK(punch_tx[2] >= 1);
        CHECK(punch_tx[3] >= 1);

        // After peer_first_wait_ms (1000ms), held slot 1 begins punching cleanly.
        rc.poll_once(t0 + 1'050'000ull);
        CHECK(punch_tx[1] >= 1);
        rc.close();
    }

    // 3. Pre-close TTL=2 opener (pre_opened_router_us) avoids duplicate opener and honors 100ms lead.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x57400002u;
        cfg.connect_token = 0x2233445566778899ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.enable_low_ttl_opener = true;
        cfg.open_router_lead_ms = 100u;
        cfg.enable_low_port_punch = false;
        cfg.enable_port_stride_prediction = false;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.pre_opened_router_us = udp::steady_now_us() - 30'000ull; // opened 30ms ago on g_mmSock
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", 42001u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        int punch_count = 0;
        rc.set_v4_tx_hook_for_test([&](uint32_t, uint16_t, const uint8_t* data, size_t len) {
            RelayPacket pkt{};
            if (decode_relay_packet(data, len, pkt) && pkt.type == RelayMsgType::kPunch) ++punch_count;
        });
        const uint64_t t0 = rc.opened_at_us();
        rc.poll_once(t0 + 10'000ull); // 40ms after pre_opened_router_us (< 100ms lead)
        CHECK(rc.stats().ttl2_opener_packets == 0u);
        CHECK(punch_count == 0);
        rc.poll_once(cfg.pre_opened_router_us + 120'000ull); // > 100ms lead elapsed
        CHECK(rc.stats().ttl2_opener_packets == 0u);
        CHECK(punch_count >= 1);
        rc.close();
    }

    // 4. Birthday port spraying disabled when relay is configured (keep low ports + stride).
    {
        const auto plan_no_relay = build_nat_punch_plan(
            ipv4_be(198, 51, 100, 31), 50000u, 10u, true, true, true, true, false, 0, true);
        CHECK(!plan_no_relay.birthday_ports.empty());
        const auto plan_with_relay = build_nat_punch_plan(
            ipv4_be(198, 51, 100, 31), 50000u, 10u, true, true, true, true, false, 0, false);
        CHECK(plan_with_relay.birthday_ports.empty());
        CHECK(!plan_with_relay.low_ports.empty());
        CHECK(!plan_with_relay.predicted_ports.empty());
    }

    // 5. peer_connect_tokens dual-accept (0.3.19 per-slot unique + 0.3.18 shared fallback).
    {
        const uint64_t tok01 = derive_peer_connect_token(
            0x57400005u, 0xAAAA1111BBBB2222ull,
            0u, ipv4_be(192, 0, 2, 10), 40000u,
            1u, ipv4_be(198, 51, 100, 10), 40001u);
        const uint64_t tok02 = derive_peer_connect_token(
            0x57400005u, 0xAAAA1111BBBB2222ull,
            0u, ipv4_be(192, 0, 2, 10), 40000u,
            2u, ipv4_be(203, 0, 113, 10), 40002u);

        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x57400005u;
        cfg.connect_token = 0xAAAA1111BBBB2222ull;
        cfg.local_slot = 0;
        cfg.num_players = 3;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.enable_low_ttl_opener = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.10", 40001u, "", 0u, "", 0u});
        cfg.peers.push_back(RelayPeerTarget{2, "203.0.113.10", 40002u, "", 0u, "", 0u});
        cfg.peer_connect_tokens[1] = tok01;
        cfg.peer_connect_tokens[2] = tok02;

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        // 5a. 0.3.18 peer (slot 2) sends shared connect_token from its known candidate -> ACCEPTED!
        {
            RelayPacket ack{};
            ack.type = RelayMsgType::kPunchAck;
            ack.match_id = cfg.match_id;
            ack.token = cfg.connect_token;
            ack.slot = 2u;
            ack.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(203, 0, 113, 10), 40002u, t0 + 10'000ull);
            CHECK(rc.peer_route(2) == RelayRouteKind::kDirectP2P);
            CHECK(rc.stats().dropped_invalid == 0u);
        }
        // 5b. Unmatched CGNAT IP with legacy shared token in 3P MUST STILL BE REJECTED.
        {
            RelayPacket ack{};
            ack.type = RelayMsgType::kPunchAck;
            ack.match_id = cfg.match_id;
            ack.token = cfg.connect_token;
            ack.slot = 1u;
            ack.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 99), 41111u, t0 + 20'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kUnconnected);
            CHECK(rc.stats().dropped_invalid == 1u);
        }
        // 5c. 0.3.19 peer (slot 1) sends unique tok01 from rotated CGNAT IP -> ACCEPTED!
        {
            RelayPacket ack{};
            ack.type = RelayMsgType::kPunchAck;
            ack.match_id = cfg.match_id;
            ack.token = tok01;
            ack.slot = 1u;
            ack.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 99), 41111u, t0 + 30'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
            CHECK(rc.stats().cgnat_ip_change_accepts == 1u);
        }
        // 5d. After slot 1 proved tok01, downgrade spoof with shared connect_token MUST be rejected.
        {
            RelayPacket spoof{};
            spoof.type = RelayMsgType::kPunch;
            spoof.match_id = cfg.match_id;
            spoof.token = cfg.connect_token;
            spoof.slot = 1u;
            spoof.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(spoof, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 99), 41111u, t0 + 40'000ull);
            CHECK(rc.stats().dropped_invalid == 2u);
        }
        rc.close();
    }

    // 6. MatchQoS per-destination tracking (primary + backup relays + v4/v6 peers) AND
    //    500ms peer-data-only unmark guard (#770: relay kProbePong MUST NOT defeat unmark).
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "198.51.100.1";
        cfg.relay_port = 43200u;
        cfg.backup_relays.push_back(RelayRegionEndpoint{"eu-west", "203.0.113.1", 43200u});
        cfg.match_id = 0x57400006u;
        cfg.relay_token = 0x777788889999AAAAull;
        cfg.connect_token = 0x1111222233334444ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = true;
        cfg.enable_low_ttl_opener = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.55", 45001u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        // Primary relay + backup relay + direct peer = 3 distinct tracked QoS destinations!
        CHECK(rc.qos_tracked_dest_count() == 3u);
        CHECK(rc.qos_is_active());

        const uint64_t t0 = rc.opened_at_us();
        // Peer sends one valid kPunchAck -> marks seen_inbound_rx on peer data.
        {
            RelayPacket ack{};
            ack.type = RelayMsgType::kPunchAck;
            ack.match_id = cfg.match_id;
            ack.token = cfg.connect_token;
            ack.slot = 1u;
            ack.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 55), 45001u, t0 + 20'000ull);
        }
        // Trigger a peer TX (arms 500ms mid-match silence timer at t0 + 30ms).
        {
            const uint8_t payload[8] = {'S', '4', 'N', 'T', 1u, 0u, 0u, 0u};
            CHECK(rc.send_raw_payload_to_all_peers(payload, sizeof(payload), 1u) == 1u);
        }
        // Keep feeding relay kRelayRegisterAck + kProbePong during >500ms of peer silence.
        const uint64_t now_tx = udp::steady_now_us();
        for (int step = 1; step <= 6; ++step) {
            const uint64_t ts = now_tx + static_cast<uint64_t>(step) * 100'000ull;
            RelayPacket rack{};
            rack.type = RelayMsgType::kRelayRegisterAck;
            rack.match_id = cfg.match_id;
            rack.token = cfg.relay_token;
            rack.slot = 0u;
            rack.observed_ipv4_be = ipv4_be(192, 0, 2, 1);
            rack.observed_port = 40000u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 1), 43200u, ts);
            rc.poll_once(ts);
        }
        // Peer was silent >= 500ms -> QoS MUST have auto-unmarked despite relay control traffic!
        CHECK(!rc.qos_is_active());
        rc.close();
    }

    // 7. Ipv6ProbeClient::open binds exact shared_v4_port on ::1 and reports bound_bind_host().
    {
        Ipv6ProbeClient p6;
        std::string err;
        // Reserve a free IPv6 loopback port first, close it, then pass it as shared_v4_port.
        udp::UdpSock tmp = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (tmp != udp::kBadSock) {
            int one = 1;
            setsockopt(tmp, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
            sockaddr_in6 sa{};
            sa.sin6_family = AF_INET6;
            sa.sin6_addr = in6addr_loopback;
            sa.sin6_port = 0;
            uint16_t chosen_port = 0u;
            if (bind(tmp, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0) {
                udp::SockLen sl = sizeof(sa);
                if (getsockname(tmp, reinterpret_cast<sockaddr*>(&sa), &sl) == 0) {
                    chosen_port = ntohs(sa.sin6_port);
                }
            }
            udp::close_sock(tmp);
            if (chosen_port != 0u) {
                CHECK(p6.open("::1", 43113u, "testtoken12345", err, chosen_port));
                CHECK(p6.bound_port() == chosen_port);
                CHECK(p6.bound_bind_host() == "::1");
                p6.close();
            }
        }
    }

    std::printf("[PASS] test_brawlonline_nat_p0_p1_fixes\n");
}

void test_3p_slow_peer_follow_prematch_jitter_and_relay_cutover() {
    auto make_pad = [](int frame, int slot) {
        InputBlob b{};
        b.flags = kInputFlagConnected;
        b.data[0] = static_cast<uint8_t>((frame + slot * 17) & 0xFF);
        b.data[1] = static_cast<uint8_t>(((frame / 3) ^ (slot * 29)) & 0xFF);
        return b;
    };

    auto pace_period_us = [](const RollbackSession& s, uint64_t base_us) -> uint64_t {
        if (s.following_peer()) {
            const double scale = std::clamp(s.recommended_speed_scale(), 0.50, 1.0);
            return std::clamp<uint64_t>(
                static_cast<uint64_t>(std::llround(static_cast<double>(base_us) / scale)),
                base_us, base_us * 2ull);
        }
        const int64_t adj = std::clamp<int64_t>(static_cast<int64_t>(s.recommended_pace_delta_us()), -1500ll, 1500ll);
        return static_cast<uint64_t>(std::max<int64_t>(1000ll, static_cast<int64_t>(base_us) + adj));
    };

    struct QueuedNetPkt {
        uint64_t deliver_us = 0;
        int from = 0;
        int to = 0;
        uint16_t len = 0;
        std::array<uint8_t, kMaxDatagramBytes> data{};
    };

    auto run_3p_sim = [&](bool slow_p0, bool p0_reports_own_late, bool inject_jitter_and_blackout) {
        constexpr uint64_t kBaseUs = 16683ull;
        constexpr uint64_t kSlowUs = 20408ull; // ~49.0 FPS (Vellvet UHD 620)
        // Asymmetric 3P one-way latencies matching 3278709911 (P0<->P1=82ms, P0<->P2=99ms, P1<->P2=60ms)
        const uint64_t one_way[3][3] = {
            {0ull, 41'000ull, 49'500ull},
            {41'000ull, 0ull, 30'000ull},
            {49'500ull, 30'000ull, 0ull},
        };

        std::array<RollbackSession, 3> sess;
        for (int i = 0; i < 3; ++i) {
            SessionConfig sc{};
            sc.session_id = 0x33787099u;
            sc.num_players = 3;
            sc.local_slot = i;
            sc.local_delay = 3;
            sc.max_rollback = 8;
            sc.input_size = 8;
            sc.enable_time_sync = true;
            sc.enable_peer_follow = true;
            sc.enable_input_compression = true;
            sc.enable_packet_bundling = (i != 0 || p0_reports_own_late);
            sc.enable_early_inputs = false;
            sc.disconnect_timeout_us = 10'000'000ull;
            sess[static_cast<size_t>(i)].reset(sc);
        }

        std::vector<QueuedNetPkt> wire_q;
        wire_q.reserve(4096u);
        uint32_t rng = 0x13579BDFu;
        auto next_u32 = [&]() {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };

        auto flush_from = [&](int src, uint64_t now_us) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                if (dst < 0 || dst >= 3 || dst == src || len == 0u || len > kMaxDatagramBytes) return;
                // 300ms blackout window on P0 -> {P1, P2} during adversarial false-positive check.
                if (inject_jitter_and_blackout && src == 0 &&
                    now_us >= 5'000'000ull && now_us < 5'300'000ull) {
                    return;
                }
                uint64_t ow = one_way[src][dst];
                if (inject_jitter_and_blackout) {
                    // +/- 10ms one-way jitter (= 20ms RTT jitter)
                    const int64_t j = static_cast<int64_t>(next_u32() % 20'001u) - 10'000ll;
                    ow = static_cast<uint64_t>(std::max<int64_t>(5'000ll, static_cast<int64_t>(ow) + j));
                }
                QueuedNetPkt q{};
                q.deliver_us = now_us + ow;
                q.from = src;
                q.to = dst;
                q.len = static_cast<uint16_t>(len);
                std::memcpy(q.data.data(), data, len);
                // When simulating a legacy peer (!p0_reports_own_late), clear kWireFlagPeerBehindKnown
                // on P0's outgoing packets (matching actual legacy builds that omit the behind bit)
                // and recompute the wire CRC32 trailer so the packet decodes cleanly.
                if (src == 0 && !p0_reports_own_late && len >= kWireHeaderBytes + kWireCrcBytes) {
                    q.data[7] = static_cast<uint8_t>(q.data[7] & ~(kWireFlagPeerBehindKnown | kWireFlagPeerBehind | kWireFpsHintMask));
                    const uint32_t crc = crc32(q.data.data(), len - kWireCrcBytes);
                    q.data[len - 4] = static_cast<uint8_t>((crc >> 24) & 0xFFu);
                    q.data[len - 3] = static_cast<uint8_t>((crc >> 16) & 0xFFu);
                    q.data[len - 2] = static_cast<uint8_t>((crc >> 8) & 0xFFu);
                    q.data[len - 1] = static_cast<uint8_t>(crc & 0xFFu);
                }
                wire_q.push_back(q);
            });
        };

        auto deliver_due = [&](int dst, uint64_t now_us) {
            size_t write_idx = 0u;
            for (size_t i = 0u; i < wire_q.size(); ++i) {
                if (wire_q[i].to == dst && wire_q[i].deliver_us <= now_us) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(wire_q[i].data.data(), wire_q[i].len),
                        now_us, wire_q[i].from);
                } else {
                    if (write_idx != i) wire_q[write_idx] = wire_q[i];
                    ++write_idx;
                }
            }
            wire_q.resize(write_idx);
        };

        // Pre-match RTT warmup so follow_target_gap() sees real peer RTTs.
        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < 3; ++i) {
                deliver_due(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush_from(i, t);
            }
        }

        uint64_t next_due[3] = {500'000ull, 500'000ull, 500'000ull};
        uint64_t steady_stalls_slow_phase[3] = {};
        uint64_t followed_slow_phase[3] = {};
        bool p0_saw_local_behind = false;
        bool p1_followed_during_slow = false;
        bool p2_followed_during_slow = false;
        uint8_t p1_slow_mask_peak = 0u;
        int p1_slowest_slot_peak = -1;
        double p1_slowest_fps_peak = 0.0;

        // Run up to 22 simulated seconds (Phase 1: 0..13s slow P0, Phase 2: 13..22s recovered 60 FPS P0).
        constexpr uint64_t kSimStartUs = 500'000ull;
        constexpr uint64_t kRecoveryUs = 13'500'000ull;
        constexpr uint64_t kSimEndUs = 21'500'000ull;

        for (uint64_t now = kSimStartUs; now <= kSimEndUs; now += 1'000ull) {
            for (int i = 0; i < 3; ++i) {
                deliver_due(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush_from(i, now);

                if (now >= next_due[i]) {
                    const bool is_slow_now = (i == 0) && slow_p0 && (now < kRecoveryUs);
                    auto& s = sess[static_cast<size_t>(i)];
                    const int32_t cf_before = s.current_frame();
                    s.submit_local_input(make_pad(cf_before, i), now);
                    flush_from(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush_from(i, now);

                    if (is_slow_now && p0_reports_own_late && !plan.stalled && !plan.need_rollback) {
                        s.note_local_frame_timing(true, now);
                    }
                    if (i == 0 && now < kRecoveryUs && s.local_behind()) {
                        p0_saw_local_behind = true;
                    }
                    if (now >= kSimStartUs + 4'500'000ull && now < kRecoveryUs) {
                        if (plan.stalled) ++steady_stalls_slow_phase[i];
                        if (s.following_peer()) {
                            ++followed_slow_phase[i];
                            if (i == 1) {
                                p1_followed_during_slow = true;
                                const auto st1 = s.stats();
                                if (st1.remote_behind_mask != 0u) {
                                    p1_slow_mask_peak = st1.remote_behind_mask;
                                    p1_slowest_slot_peak = st1.slowest_peer_slot;
                                    p1_slowest_fps_peak = st1.slowest_peer_fps;
                                }
                            }
                            if (i == 2) p2_followed_during_slow = true;
                        }
                    }

                    if (plan.stalled) {
                        // Re-poll after 2ms when stalled at rollback wall (like StepSession).
                        next_due[i] = now + 2'000ull;
                    } else if (is_slow_now) {
                        next_due[i] = now + kSlowUs;
                    } else {
                        next_due[i] = now + pace_period_us(s, kBaseUs);
                    }
                }
            }
        }

        struct SimSummary {
            bool p0_saw_local_behind = false;
            bool p1_followed = false;
            bool p2_followed = false;
            bool p1_released = false;
            bool p2_released = false;
            uint64_t p1_steady_stalls = 0;
            uint64_t p2_steady_stalls = 0;
            uint64_t p1_followed_frames = 0;
            uint64_t p2_followed_frames = 0;
            uint64_t total_followed_all = 0;
            uint8_t p1_slow_mask = 0u;
            int p1_slowest_slot = -1;
            double p1_slowest_fps = 0.0;
            uint8_t p1_post_recovery_mask = 0u;
            int p1_post_recovery_slot = -1;
        };
        SimSummary out{};
        out.p0_saw_local_behind = p0_saw_local_behind;
        out.p1_followed = p1_followed_during_slow;
        out.p2_followed = p2_followed_during_slow;
        out.p1_released = !sess[1].following_peer();
        out.p2_released = !sess[2].following_peer();
        out.p1_steady_stalls = steady_stalls_slow_phase[1];
        out.p2_steady_stalls = steady_stalls_slow_phase[2];
        out.p1_followed_frames = followed_slow_phase[1];
        out.p2_followed_frames = followed_slow_phase[2];
        out.total_followed_all = sess[0].stats().followed_frames +
                                 sess[1].stats().followed_frames +
                                 sess[2].stats().followed_frames;
        out.p1_slow_mask = p1_slow_mask_peak;
        out.p1_slowest_slot = p1_slowest_slot_peak;
        out.p1_slowest_fps = p1_slowest_fps_peak;
        const auto end_st1 = sess[1].stats();
        out.p1_post_recovery_mask = end_st1.remote_behind_mask;
        out.p1_post_recovery_slot = end_st1.slowest_peer_slot;
        return out;
    };

    // 1A. 3P match with 49 FPS P0 reporting note_local_frame_timing: P1 & P2 smoothly follow & release.
    {
        const auto r = run_3p_sim(/*slow_p0=*/true, /*p0_reports_own_late=*/true, /*inject_jitter_and_blackout=*/false);
        CHECK(r.p0_saw_local_behind);
        CHECK(r.p1_followed);
        CHECK(r.p2_followed);
        CHECK(r.p1_followed_frames >= 350u);
        CHECK(r.p2_followed_frames >= 350u);
        CHECK(r.p1_steady_stalls == 0u);
        CHECK(r.p2_steady_stalls == 0u);
        CHECK(r.p1_slow_mask == 0x01u);
        CHECK(r.p1_slowest_slot == 0);
        CHECK(r.p1_slowest_fps >= 44.0 && r.p1_slowest_fps <= 53.0);
        CHECK(r.p1_released);
        CHECK(r.p2_released);
        CHECK(r.p1_post_recovery_mask == 0u);
        CHECK(r.p1_post_recovery_slot == -1);
    }

    // 1B. 3P match with legacy 0.3.19 49 FPS P0 (behind=0): P1 & P2 still infer slow peer, follow, and release cleanly.
    {
        const auto r = run_3p_sim(/*slow_p0=*/true, /*p0_reports_own_late=*/false, /*inject_jitter_and_blackout=*/false);
        CHECK(r.p1_followed);
        CHECK(r.p2_followed);
        CHECK(r.p1_followed_frames >= 250u);
        CHECK(r.p2_followed_frames >= 250u);
        CHECK(r.p1_steady_stalls <= 2u);
        CHECK(r.p2_steady_stalls <= 2u);
        CHECK(r.p1_slow_mask == 0x01u);
        CHECK(r.p1_slowest_slot == 0);
        CHECK(r.p1_slowest_fps >= 44.0 && r.p1_slowest_fps <= 53.0);
        CHECK(r.p1_released);
        CHECK(r.p2_released);
        CHECK(r.p1_post_recovery_mask == 0u);
        CHECK(r.p1_post_recovery_slot == -1);
    }

    // 1C. Adversarial zero-false-positive check: healthy 60 FPS peers under 20ms WiFi jitter + 300ms blackout
    //     MUST NEVER falsely engage peer_follow.
    {
        const auto r = run_3p_sim(/*slow_p0=*/false, /*p0_reports_own_late=*/true, /*inject_jitter_and_blackout=*/true);
        CHECK(r.total_followed_all == 0u);
    }

    // 1D. High-RTT (160ms) fast peer P2 alongside 49 FPS slow peer P0: P1 MUST follow P0 ONLY
    //     (remote_behind_mask == 0x01, NEVER setting inferred_behind on healthy 160ms peer P2!).
    {
        SessionConfig sc{};
        sc.session_id = 0x33787100u;
        sc.num_players = 3;
        sc.local_slot = 1;
        sc.local_delay = 3;
        sc.max_rollback = 8;
        sc.input_size = 8;
        sc.enable_time_sync = true;
        sc.enable_peer_follow = true;
        RollbackSession s1(sc);
        // P1 and P2 both run at 49 FPS (following P0) with 160ms RTT between P1 and P2 ->
        // P1 sees wall_gap >= 5 on P2 from RTT/2 alone, yet P2's advantage is ~0.0f (NOT > 0).
        // Confirm P1 NEVER falsely sets inferred_behind on P2!
        for (int f = 0; f < 450; ++f) {
            const uint64_t now = 1'000'000ull + static_cast<uint64_t>(f) * 20'408ull;
            s1.submit_local_input(make_pad(f, 1), now);
            // Deliver P0 (slot 0) 6 frames behind with explicit behind=1, and P2 (slot 2) 5 frames
            // behind on wire (160ms RTT/2 = 4.8f) reporting remote_adv_q8 = +5f (so balanced adv = 0.0f!).
            for (int src : {0, 2}) {
                const int32_t cf = std::max(0, f - (src == 0 ? 6 : 5));
                WirePacket in{};
                in.type = PacketType::kInput;
                in.session_id = sc.session_id;
                in.sender_slot = static_cast<uint8_t>(src);
                in.peer_behind_known = true;
                in.peer_behind = (src == 0);
                in.fps_hint = (src == 0) ? encode_fps_hint(49.0) : 0u;
                in.latest_frame = cf;
                in.ack_frame = f;
                in.remote_adv_q8 = static_cast<int16_t>((src == 0 ? -6 : 8) * 256);
                in.input_count = 1u;
                in.inputs[0] = make_pad(cf, src);
                std::array<uint8_t, kMaxDatagramBytes> buf{};
                size_t len = 0u;
                if (encode_wire_packet(in, buf, len, 8)) {
                    s1.on_packet_received(std::span<const uint8_t>(buf.data(), len), now, src);
                }
            }
            (void)s1.plan_step(now, true);
            s1.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        const auto st = s1.stats();
        CHECK(!st.peers[2].inferred_behind);
        CHECK((st.remote_behind_mask & (1u << 2)) == 0u);
    }

    // 2. Pre-Frame-0 fast ping cadence (85ms) + unbiased cold-start jitter convergence on 75ms/12ms-jitter 3P mesh.
    {
        SessionConfig c0{};
        c0.session_id = 0x32787099u;
        c0.num_players = 3;
        c0.local_slot = 0;
        c0.local_delay = 2;
        c0.max_rollback = 8;
        c0.input_size = 8;
        RollbackSession s0(c0);

        const uint64_t rtt_p1_us[6] = {70'000ull, 82'000ull, 70'000ull, 82'000ull, 70'000ull, 82'000ull};
        const uint64_t rtt_p2_us[6] = {25'000ull, 25'200ull, 25'100ull, 25'300ull, 25'000ull, 25'200ull};
        int pings_to_p1 = 0;
        int pings_to_p2 = 0;
        std::vector<QueuedNetPkt> pongs;

        for (uint64_t now = 1'000'000ull; now <= 1'500'000ull; now += 100ull) {
            // Deliver due pongs
            size_t w = 0u;
            for (size_t i = 0u; i < pongs.size(); ++i) {
                if (pongs[i].deliver_us <= now) {
                    s0.on_packet_received(std::span<const uint8_t>(pongs[i].data.data(), pongs[i].len),
                                          now, pongs[i].from);
                } else {
                    if (w != i) pongs[w] = pongs[i];
                    ++w;
                }
            }
            pongs.resize(w);

            s0.tick_network(now);
            s0.drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                WirePacket wp{};
                if (!decode_wire_packet(std::span<const uint8_t>(data, len), wp, 8)) return;
                if (wp.type != PacketType::kPing) return;
                uint64_t rtt = 25'000ull;
                if (dst == 1) {
                    rtt = rtt_p1_us[pings_to_p1 % 6];
                    ++pings_to_p1;
                } else if (dst == 2) {
                    rtt = rtt_p2_us[pings_to_p2 % 6];
                    ++pings_to_p2;
                }
                WirePacket pong{};
                pong.type = PacketType::kPong;
                pong.session_id = c0.session_id;
                pong.sender_slot = static_cast<uint8_t>(dst);
                pong.timestamp_us = wp.timestamp_us;
                std::array<uint8_t, kMaxDatagramBytes> buf{};
                size_t out_len = 0u;
                if (encode_wire_packet(pong, buf, out_len, 8)) {
                    QueuedNetPkt q{};
                    q.deliver_us = now + rtt;
                    q.from = dst;
                    q.to = 0;
                    q.len = static_cast<uint16_t>(out_len);
                    std::memcpy(q.data.data(), buf.data(), out_len);
                    pongs.push_back(q);
                }
            });
        }
        const auto st = s0.stats();
        CHECK(pings_to_p1 >= 5);
        CHECK(pings_to_p2 >= 5);
        CHECK(st.peers[1].pong_samples >= 5u);
        CHECK(st.peers[2].pong_samples >= 5u);
        CHECK(st.peers[1].rtt_ms >= 72.5f && st.peers[1].rtt_ms <= 79.0f);
        CHECK(st.peers[1].jitter_ms >= 10.0f && st.peers[1].jitter_ms <= 13.5f);
        CHECK(st.peers[2].rtt_ms >= 24.5f && st.peers[2].rtt_ms <= 26.0f);
        CHECK(st.peers[2].jitter_ms <= 0.6f);

        // Once steady state starts (pong_samples >= 5 and current_frame > 0), ping rate drops back to 4 Hz (250ms).
        s0.submit_local_input(make_pad(0, 0), 1'510'000ull);
        (void)s0.plan_step(1'510'000ull, true);
        int steady_pings_p1 = 0;
        for (uint64_t now = 1'600'000ull; now <= 2'600'000ull; now += 16'683ull) {
            s0.tick_network(now);
            s0.drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                WirePacket wp{};
                if (decode_wire_packet(std::span<const uint8_t>(data, len), wp, 8) &&
                    wp.type == PacketType::kPing && dst == 1) {
                    ++steady_pings_p1;
                }
            });
        }
        CHECK(steady_pings_p1 >= 3 && steady_pings_p1 <= 5);
    }

    // 3A. 3P pairwise_direct_token KeyOffer cutover grace (zero dropped in-flight direct packets) +
    //     strict lock-in once peer proves pairwise token (still blocks CGNAT & downgrade spoofs).
    {
        auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
            return htonl((uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d));
        };
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "198.51.100.1";
        cfg.relay_port = 43200u;
        cfg.match_id = 0x57400301u;
        cfg.relay_token = 0x1122334455667788ull;
        cfg.connect_token = 0x8877665544332211ull;
        cfg.local_slot = 0;
        cfg.num_players = 3;
        cfg.policy = RelayPolicy::kAuto;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.enable_low_ttl_opener = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.11", 41001u, "", 0u, "", 0u});
        cfg.peers.push_back(RelayPeerTarget{2, "198.51.100.12", 41002u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        // Register relay so S4RP KeyOffer is accepted.
        {
            RelayPacket rack{};
            rack.type = RelayMsgType::kRelayRegisterAck;
            rack.match_id = cfg.match_id;
            rack.token = cfg.relay_token;
            rack.slot = 0u;
            rack.observed_ipv4_be = ipv4_be(203, 0, 113, 1);
            rack.observed_port = 40000u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 1), 43200u, t0 + 5'000ull);
        }

        uint64_t peer1_pairwise_tok = 0u;
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t, const uint8_t* data, size_t len) {
            if (dst_ip != ipv4_be(198, 51, 100, 11)) return;
            RelayPacket p{};
            if (decode_relay_packet(data, len, p) &&
                (p.type == RelayMsgType::kPunch || p.type == RelayMsgType::kPunchAck) &&
                p.token != cfg.connect_token) {
                peer1_pairwise_tok = p.token;
            }
        });

        // Slot 1 sends S4RP KeyOffer via relay -> Peer 0 derives pairwise_direct_token.
        {
            RelayPacket rd{};
            rd.type = RelayMsgType::kRelayData;
            rd.match_id = cfg.match_id;
            rd.token = cfg.relay_token;
            rd.slot = 1u;
            rd.dst_slot = 0u;
            rd.payload.resize(16u, 0u);
            rd.payload[0] = 'S'; rd.payload[1] = '4'; rd.payload[2] = 'R'; rd.payload[3] = 'P';
            rd.payload[4] = 1u; rd.payload[5] = 3u; // kS4rpKindKeyOffer
            const uint64_t nonce1 = 0xCAFEBABE12345678ull;
            wire::write_u64_le(rd.payload.data() + 8u, nonce1);
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rd, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 1), 43200u, t0 + 10'000ull);
        }

        // Before slot 1 receives KeyAck, slot 1 sends an in-flight kPunchAck using legacy connect_token
        // from its KNOWN candidate IP:port -> MUST be accepted with ZERO dropped_invalid!
        {
            RelayPacket ack{};
            ack.type = RelayMsgType::kPunchAck;
            ack.match_id = cfg.match_id;
            ack.token = cfg.connect_token;
            ack.slot = 1u;
            ack.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 11), 41001u, t0 + 15'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
            CHECK(rc.stats().dropped_invalid == 0u);
        }

        // Trigger a punch so we observe Peer 0's derived pairwise_direct_token.
        rc.poll_once(t0 + 20'000ull);
        {
            RelayPacket p{};
            p.type = RelayMsgType::kPunch;
            p.match_id = cfg.match_id;
            p.token = cfg.connect_token;
            p.slot = 1u;
            p.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(p, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 11), 41001u, t0 + 25'000ull);
        }
        CHECK(peer1_pairwise_tok != 0u && peer1_pairwise_tok != cfg.connect_token);

        // Unmatched CGNAT IP with legacy connect_token MUST STILL BE REJECTED!
        {
            RelayPacket spoof{};
            spoof.type = RelayMsgType::kPunch;
            spoof.match_id = cfg.match_id;
            spoof.token = cfg.connect_token;
            spoof.slot = 1u;
            spoof.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(spoof, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(203, 0, 113, 99), 49999u, t0 + 30'000ull);
            CHECK(rc.stats().dropped_invalid == 1u);
        }

        // Now slot 1 completes cutover by sending a packet with pairwise_direct_token -> locks exclusively!
        {
            RelayPacket p{};
            p.type = RelayMsgType::kPunch;
            p.match_id = cfg.match_id;
            p.token = peer1_pairwise_tok;
            p.slot = 1u;
            p.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(p, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 11), 41001u, t0 + 35'000ull);
            CHECK(rc.stats().dropped_invalid == 1u);
        }
        // Subsequent legacy connect_token downgrade spoof MUST be rejected!
        {
            RelayPacket downgrade{};
            downgrade.type = RelayMsgType::kPunch;
            downgrade.match_id = cfg.match_id;
            downgrade.token = cfg.connect_token;
            downgrade.slot = 1u;
            downgrade.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(downgrade, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 11), 41001u, t0 + 40'000ull);
            CHECK(rc.stats().dropped_invalid == 2u);
        }
        rc.close();
    }

    // 3B. Split-route hysteresis fast recovery: direct_ready peer held on kRegionalRelay by a transient
    //     direct RTT spike caps bg_punch backoff at <=2s and recovers to kDirectP2P quickly once direct RTT improves.
    {
        auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
            return htonl((uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d));
        };
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "198.51.100.1";
        cfg.relay_port = 43200u;
        cfg.match_id = 0x57400302u;
        cfg.relay_token = 0x1122334455667788ull;
        cfg.connect_token = 0x8877665544332211ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 500u;
        cfg.punch_timeout_ms = 600u;
        cfg.upgrade_punch_initial_ms = 500u;
        cfg.upgrade_punch_max_ms = 10'000u;
        cfg.direct_rtt_hysteresis_ms = 5u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.enable_low_ttl_opener = false;
        cfg.enable_low_port_punch = false;
        cfg.enable_port_stride_prediction = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", 42001u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        // Register relay & fall onto kRegionalRelay past punch_timeout_ms.
        {
            RelayPacket rack{};
            rack.type = RelayMsgType::kRelayRegisterAck;
            rack.match_id = cfg.match_id;
            rack.token = cfg.relay_token;
            rack.slot = 0u;
            rack.observed_ipv4_be = ipv4_be(203, 0, 113, 1);
            rack.observed_port = 40000u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rack, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 1), 43200u, t0 + 10'000ull);
        }

        uint16_t last_punch_attempt = 0u;
        uint64_t last_punch_time = 0u;
        int bg_punch_probes = 0;
        std::vector<uint64_t> punch_times;
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t, const uint8_t* data, size_t len) {
            RelayPacket p{};
            if (!decode_relay_packet(data, len, p)) return;
            if (dst_ip == ipv4_be(198, 51, 100, 21) && p.type == RelayMsgType::kPunch) {
                last_punch_attempt = p.attempt;
                last_punch_time = 1u;
                ++bg_punch_probes;
            }
        });

        // Establish 90ms relayed e2e RTT via S4RP ping/pong.
        uint64_t s4rp_tok = 0u;
        uint64_t s4rp_tx_us = 0u;
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t, const uint8_t* data, size_t len) {
            RelayPacket p{};
            if (!decode_relay_packet(data, len, p)) return;
            if (dst_ip == ipv4_be(198, 51, 100, 1) && p.type == RelayMsgType::kRelayData &&
                p.payload.size() == 16u && p.payload[0] == 'S' && p.payload[5] == 1u) {
                s4rp_tok = wire::rd_u64_le(p.payload.data() + 8u);
                s4rp_tx_us = 1u;
            } else if (dst_ip == ipv4_be(198, 51, 100, 21) && p.type == RelayMsgType::kPunch) {
                last_punch_attempt = p.attempt;
                last_punch_time = 1u;
                ++bg_punch_probes;
            }
        });

        rc.poll_once(t0 + 700'000ull);
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
        rc.poll_once(t0 + 710'000ull);
        CHECK(s4rp_tx_us != 0u);
        {
            RelayPacket rd{};
            rd.type = RelayMsgType::kRelayData;
            rd.match_id = cfg.match_id;
            rd.token = cfg.relay_token;
            rd.slot = 1u;
            rd.dst_slot = 0u;
            rd.payload.resize(16u, 0u);
            rd.payload[0] = 'S'; rd.payload[1] = '4'; rd.payload[2] = 'R'; rd.payload[3] = 'P';
            rd.payload[4] = 1u; rd.payload[5] = 2u; // kS4rpKindPong
            wire::write_u64_le(rd.payload.data() + 8u, s4rp_tok);
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rd, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 1), 43200u, t0 + 790'000ull);
        }

        // First bg punch probe at t0+1.25s gets a spiked 180ms direct RTT -> direct_ready=true, stays on relay.
        // Next 3 probes stay spiked (150ms) to push backoff up, then direct path stabilizes to 80ms!
        int spike_count = 0;
        uint64_t recovered_at_us = 0u;
        for (uint64_t now = t0 + 800'000ull; now <= t0 + 14'000'000ull; now += 50'000ull) {
            last_punch_time = 0u;
            rc.poll_once(now);
            if (last_punch_time != 0u) {
                punch_times.push_back(now);
                const uint64_t rtt_us = (spike_count < 4) ? 160'000ull : 80'000ull;
                ++spike_count;
                RelayPacket ack{};
                ack.type = RelayMsgType::kPunchAck;
                ack.match_id = cfg.match_id;
                ack.token = cfg.connect_token;
                ack.slot = 1u;
                ack.dst_slot = 0u;
                ack.attempt = last_punch_attempt;
                std::vector<uint8_t> wire;
                CHECK(encode_relay_packet(ack, wire));
                rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 21), 42001u, now + rtt_us);
                rc.poll_once(now + rtt_us);
                if (rc.peer_route(1) == RelayRouteKind::kDirectP2P && recovered_at_us == 0u) {
                    recovered_at_us = now + rtt_us;
                    break;
                }
            }
        }
        // Check backoff stayed <= 2.1s between consecutive probes while direct_ready was true!
        uint64_t max_gap_us = 0u;
        for (size_t i = 1u; i < punch_times.size(); ++i) {
            max_gap_us = std::max(max_gap_us, punch_times[i] - punch_times[i - 1u]);
        }
        CHECK(max_gap_us <= 1'150'000ull);
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        rc.close();
    }

    std::printf("[PASS] test_3p_slow_peer_follow_prematch_jitter_and_relay_cutover\n");
}

// ---------------------------------------------------------------------------
// Test 20: Retail Smash 4 3-stage stick-pipeline thresholds in hpad_policy.h
// ---------------------------------------------------------------------------
void test_smash4_hpad_3stage_stick_thresholds() {
    using namespace wiiunet::smash4;

    // Exact retail Smash 4 3-stage pipeline:
    //   PadGc (/ 54.88f main, / 43.12f C-stick) -> BattleMapper trunc(* 127.0f) -> HumanController (/ 118.0f)
    auto forward_ctrl_f = [](int8_t hpad_s8, float pad_div = 54.88f) noexcept -> float {
        const float pad_f = std::clamp(static_cast<float>(hpad_s8) / pad_div, -1.0f, 1.0f);
        const int8_t s8 = static_cast<int8_t>(static_cast<int32_t>(pad_f * 127.0f));
        return std::clamp(static_cast<float>(s8) / 118.0f, -1.0f, 1.0f);
    };

    // Verify 3-stage mathematical boundaries match the Smash 4 HPAD constants:
    // 1. Walk / deadzone edge (> 0.20): hpad=10 -> 0.1949 (dead), hpad=11 -> 0.2119 (active)
    CHECK(forward_ctrl_f(10) <= 0.20f);
    CHECK(forward_ctrl_f(11) > 0.20f);
    CHECK(kMainWalkTilt == 11);

    // 2. Tilt / turn mid (>= 0.25): hpad=12 -> 0.2288, hpad=13 -> 0.2542
    CHECK(forward_ctrl_f(12) < 0.25f);
    CHECK(forward_ctrl_f(13) >= 0.25f);
    CHECK(kMainTiltMid == 13);

    // 3. Dash/run tap-jump (Y+ >= 0.5625): hpad=28 -> 0.5424, hpad=29 -> 0.5678
    CHECK(forward_ctrl_f(28) < 0.5625f);
    CHECK(forward_ctrl_f(29) >= 0.5625f);
    CHECK(kMainRunTapJump == 29);

    // 4. Standing tap-jump / crouch / fast-fall (+/-0.66): hpad=33 -> 0.6441, hpad=34 -> 0.6610
    CHECK(forward_ctrl_f(33) < 0.66f);
    CHECK(forward_ctrl_f(34) >= 0.66f);
    CHECK(kMainTapJump == 34);
    CHECK(kMainCrouch == -34);

    // 5. Dash / pivot / F-Smash / U-Smash / D-Smash (>= 0.80 Vanilla, >= 0.83 4xM):
    //    hpad=41 -> 0.7966, hpad=42 -> 0.8220, hpad=43 -> 0.8390
    CHECK(forward_ctrl_f(41) < 0.80f);
    CHECK(forward_ctrl_f(42) >= 0.80f);
    CHECK(forward_ctrl_f(42) < 0.83f);
    CHECK(forward_ctrl_f(43) >= 0.83f);
    CHECK(kMainDashSmash == 42);
    CHECK(kMainDashSmash4xM == 43);

    // 6. C-stick tilt/smash activation (>= 0.50): hpad=20 -> 0.4915, hpad=21 -> 0.5169
    CHECK(forward_ctrl_f(20, 43.12f) < 0.50f);
    CHECK(forward_ctrl_f(21, 43.12f) >= 0.50f);
    CHECK(kCStickLine == 21);

    // 7. Analog trigger retail shield threshold 0x30 (48) exact
    CHECK(kTriggerLine == 48u);

    auto make_sx = [](int8_t v) noexcept { Smash4Pad p{}; p.sx = v; return p; };
    auto make_sy = [](int8_t v) noexcept { Smash4Pad p{}; p.sy = v; return p; };
    auto make_cx = [](int8_t v) noexcept { Smash4Pad p{}; p.cx = v; return p; };
    auto make_cy = [](int8_t v) noexcept { Smash4Pad p{}; p.cy = v; return p; };
    auto make_tl = [](uint8_t v) noexcept { Smash4Pad p{}; p.tl = v; return p; };
    auto make_tr = [](uint8_t v) noexcept { Smash4Pad p{}; p.tr = v; return p; };
    const Smash4Pad neutral{};

    // Walk/deadzone crossings at +/-11 (and zero noise inside [-10, +10])
    CHECK(!matters(make_sx(10), neutral));
    CHECK(!matters(make_sx(-10), neutral));
    CHECK(matters(make_sx(11), neutral));
    CHECK(matters(make_sx(-11), neutral));
    CHECK(!matters(make_sy(10), neutral));
    CHECK(!matters(make_sy(-10), neutral));
    CHECK(matters(make_sy(11), neutral));
    CHECK(matters(make_sy(-11), neutral));
    CHECK(same_action_zone(make_sx(10), neutral));
    CHECK(!same_action_zone(make_sx(11), neutral));

    // Tilt/turn mid crossings at +/-13
    CHECK(!matters(make_sx(12), make_sx(11)));
    CHECK(matters(make_sx(13), make_sx(11)));
    CHECK(matters(make_sx(-13), make_sx(-11)));
    CHECK(matters(make_sy(13), make_sy(11)));
    CHECK(matters(make_sy(-13), make_sy(-11)));
    CHECK(!same_action_zone(make_sx(11), make_sx(13)));

    // Dash/run tap-jump at Y+ = +29 (asymmetric: not on Y-)
    CHECK(!matters(make_sy(28), make_sy(14)));
    CHECK(matters(make_sy(29), make_sy(28)));
    CHECK(!matters(make_sy(-29), make_sy(-28)));

    // Standing tap-jump (Y+ = +34) and crouch/fast-fall (Y- = -34)
    CHECK(!matters(make_sy(33), make_sy(29)));
    CHECK(matters(make_sy(34), make_sy(33)));
    CHECK(!matters(make_sy(-33), make_sy(-14)));
    CHECK(matters(make_sy(-34), make_sy(-33)));

    // Dash / pivot / F-Smash / U-Smash / D-Smash at +/-42 (Vanilla) and +/-43 (4xM X)
    CHECK(!matters(make_sx(41), make_sx(14)));
    CHECK(matters(make_sx(42), make_sx(41)));
    CHECK(matters(make_sx(-42), make_sx(-41)));
    CHECK(matters(make_sx(43), make_sx(42)));
    CHECK(matters(make_sx(-43), make_sx(-42)));
    CHECK(!matters(make_sx(51), make_sx(44)));
    CHECK(!matters(make_sy(41), make_sy(35)));
    CHECK(matters(make_sy(42), make_sy(41)));
    CHECK(matters(make_sy(-42), make_sy(-41)));
    // Vanilla dash ramp 42 -> 51 stays in the same dash/smash action zone (0 worse_cost)
    CHECK(same_action_zone(make_sx(42), make_sx(51)));
    CHECK(worse_cost(neutral, make_sx(42), make_sx(51)) == 0u);
    CHECK(worse_cost(neutral, make_sx(11), make_sx(42)) == 0u);
    CHECK(worse_cost(neutral, make_sy(34), make_sy(51)) == 0u);
    // False crossing that falls back into deadzone is penalized
    CHECK(worse_cost(neutral, make_sx(13), make_sx(10)) > 0u);

    // BrawlOnline WorseCost parity (InputSuggest.cpp:636-656 & MachineWorseCost:717-727):
    // 1) A suggestion that fixes a button press/release (sugg_wrong != prev_wrong, no new wrong button)
    //    MUST return 0u even when an analog stick or trigger axis crossed an extra zone.
    // 2) When buttons are equally right/wrong, any number of worse analog axes MUST cap at 1u (not sum 2..6).
    // 3) Introducing a wrong button that previous had right returns 3u.
    {
        Smash4Pad prev = neutral;
        Smash4Pad sugg = make_sx(42);
        sugg.buttons = kBtnA;
        Smash4Pad real = neutral;
        real.buttons = kBtnA;
        CHECK(worse_cost(prev, sugg, real) == 0u);

        Smash4Pad diag_sugg = make_sx(42);
        diag_sugg.sy = 42;
        diag_sugg.cx = 30;
        diag_sugg.tl = 60u;
        CHECK(worse_cost(neutral, diag_sugg, neutral) == 1u);

        Smash4Pad wrong_btn = make_sx(42);
        wrong_btn.buttons = kBtnB;
        CHECK(worse_cost(neutral, wrong_btn, neutral) == 3u);

        // Generic 14-byte VPAD classifier parity
        const auto& vpad_vt = generic_vpad_classifier();
        GenericVpadWireInput vp_prev{};
        GenericVpadWireInput vp_sugg{};
        vp_sugg.buttons = 0x8000u;
        vp_sugg.lx = 25000;
        vp_sugg.ly = 25000;
        GenericVpadWireInput vp_real{};
        vp_real.buttons = 0x8000u;
        uint8_t b_prev[kGenericVpadInputSize]{};
        uint8_t b_sugg[kGenericVpadInputSize]{};
        uint8_t b_real[kGenericVpadInputSize]{};
        pack_vpad_input(vp_prev, b_prev);
        pack_vpad_input(vp_sugg, b_sugg);
        pack_vpad_input(vp_real, b_real);
        CHECK(vpad_vt.worse_cost(b_prev, b_sugg, b_real) == 0u);

        vp_sugg.buttons = 0u;
        vp_real.buttons = 0u;
        pack_vpad_input(vp_sugg, b_sugg);
        pack_vpad_input(vp_real, b_real);
        CHECK(vpad_vt.worse_cost(b_prev, b_sugg, b_real) == 1u);

        vp_sugg.buttons = 0x4000u;
        pack_vpad_input(vp_sugg, b_sugg);
        CHECK(vpad_vt.worse_cost(b_prev, b_sugg, b_real) == 3u);
    }

    // C-stick activation at +/-21
    CHECK(!matters(make_cx(20), neutral));
    CHECK(!matters(make_cx(-20), neutral));
    CHECK(matters(make_cx(21), neutral));
    CHECK(matters(make_cx(-21), neutral));
    CHECK(!matters(make_cy(20), neutral));
    CHECK(!matters(make_cy(-20), neutral));
    CHECK(matters(make_cy(21), neutral));
    CHECK(matters(make_cy(-21), neutral));

    // Analog triggers exact 48 (0x30)
    CHECK(!matters(make_tl(47u), neutral));
    CHECK(matters(make_tl(48u), neutral));
    CHECK(!matters(make_tr(47u), neutral));
    CHECK(matters(make_tr(48u), neutral));

    std::printf("[PASS] test_smash4_hpad_3stage_stick_thresholds\n");
}

// ---------------------------------------------------------------------------
// Test 21: kEarlyInput target_frame = current_frame + local_delay (0,1,2,3)
//          + isFollowUp flag + early_judge / GenericEarlySendDamper integrity
// ---------------------------------------------------------------------------
void test_early_input_local_delay_and_judge_integrity() {
    using namespace wiiunet::smash4;

    auto make_action_pad = [](int32_t target_frame) noexcept -> Smash4Pad {
        Smash4Pad p{};
        const int32_t phase = target_frame % 12;
        if (phase == 2) p.buttons = kBtnA;
        else if (phase == 4) p.sx = 11;       // walk crossing
        else if (phase == 6) p.sx = 42;       // dash crossing
        else if (phase == 8) p.sy = -34;      // crouch crossing
        else if (phase == 10) p.cx = 21;      // C-stick crossing
        return p;
    };

    // Part A: With target_frame = current_frame + local_delay across local_delay = 0, 1, 2, 3:
    // - kEarlyInput is never dropped as stale when delivered ahead of delayed kInput
    // - isFollowUp flag is 0 on first edge and kEarlyFlagFollowUp on follow-up
    // - peer.early_judge stays 100% trusted with 0 worse_count
    // - sender GenericEarlySendDamper records clean predictions and never pauses
    for (int delay = 0; delay <= 3; ++delay) {
        SessionConfig cfg0{};
        cfg0.session_id = 0x4541524Cu + static_cast<uint32_t>(delay);
        cfg0.num_players = 2;
        cfg0.local_slot = 0;
        cfg0.local_delay = delay;
        cfg0.max_rollback = 8;
        cfg0.input_size = kSmash4InputSize;
        cfg0.classifier = &smash4_hpad_classifier();
        cfg0.enable_early_inputs = true;
        cfg0.enable_early_piggyback = true;
        cfg0.enable_packet_bundling = false;

        SessionConfig cfg1 = cfg0;
        cfg1.local_slot = 1;

        RollbackSession s0, s1;
        s0.reset(cfg0);
        s1.reset(cfg1);

        GenericFollowUpThrottle throttle{};
        throttle.configure(kSmash4InputSize, &smash4_hpad_classifier());
        GenericEarlySendDamper damper{};
        damper.configure(kSmash4InputSize, &smash4_hpad_classifier());
        damper.reset();

        InputBlob last_sent_p0 = pack_smash4_blob(Smash4Pad{}, kInputFlagConnected);
        throttle.reset_frame(-1, last_sent_p0.data.data());

        struct DelayedPkt {
            uint64_t deliver_us = 0;
            std::vector<uint8_t> bytes;
        };
        std::vector<DelayedPkt> p0_to_p1_kinput;
        std::vector<DelayedPkt> p1_to_p0;
        uint16_t early_seq = 0u;
        uint64_t initial_flag_zero_count = 0u;
        uint64_t followup_flag_set_count = 0u;
        bool p0_prev_rb = false;

        // Exact Auto-Delay link physics: one-way link latency is `delay` frames + 6ms so
        // kInput(f + delay) sent at T_f arrives 6ms AFTER P1 simulates frame f + delay,
        // while kEarlyInput(f + delay) sent mid-sleep (T_f - 10ms) arrives 4ms BEFORE P1
        // simulates frame f + delay (and its piggyback confirms only through f + delay - 1).
        constexpr uint64_t kFrameUs = 16683ull;
        const uint64_t one_way_us = static_cast<uint64_t>(delay) * kFrameUs + 6000ull;

        for (int f = 0; f < 90; ++f) {
            const uint64_t now = 1'000'000ull + static_cast<uint64_t>(f) * kFrameUs;
            const int32_t target_frame = s0.current_frame() + delay;
            const Smash4Pad live_pad = make_action_pad(target_frame);
            const InputBlob live_blob = pack_smash4_blob(live_pad, kInputFlagConnected);

            // Simulate two mid-frame subframe polls (now - 10ms and now - 7ms):
            // First poll triggers the action crossing (isFollowUp == false),
            // second poll refines analog slightly 3ms later (isFollowUp == true) on dash frames.
            if (target_frame != throttle.target_frame()) {
                throttle.reset_frame(target_frame, last_sent_p0.data.data());
            }
            InputBlob sent_early{};
            bool has_early = false;
            auto try_send_early = [&](const Smash4Pad& sample, uint64_t sample_us) {
                const InputBlob cur = pack_smash4_blob(sample, kInputFlagConnected);
                bool is_follow_up = false;
                if (!throttle.should_send(static_cast<int64_t>(sample_us) * 1000ll,
                                          cur.data.data(),
                                          EarlyRules::kAllEdges,
                                          is_follow_up)) {
                    return;
                }
                const uint8_t flags = is_follow_up ? kEarlyFlagFollowUp : 0u;
                CHECK(s0.submit_local_early_input(
                    target_frame,
                    ++early_seq,
                    std::span<const uint8_t>(cur.data.data(), kSmash4InputSize),
                    flags));
                sent_early = cur;
                has_early = true;

                // Drain kEarlyInput immediately and verify flags + queue over the exact same link latency!
                std::array<FixedDatagram, 16> eout{};
                const size_t en = s0.poll_outgoing(eout);
                for (size_t i = 0; i < en; ++i) {
                    WirePacket dec{};
                    if (decode_wire_packet(eout[i].span(), dec, kSmash4InputSize, &smash4_hpad_classifier()) &&
                        dec.type == PacketType::kEarlyInput) {
                        CHECK(dec.early.frame == target_frame);
                        if (!is_follow_up) {
                            CHECK((dec.early.flags & kEarlyFlagFollowUp) == 0u);
                            ++initial_flag_zero_count;
                        } else {
                            CHECK((dec.early.flags & kEarlyFlagFollowUp) != 0u);
                            ++followup_flag_set_count;
                        }
                    }
                    p0_to_p1_kinput.push_back({sample_us + one_way_us, std::vector<uint8_t>(eout[i].span().begin(), eout[i].span().end())});
                }
            };

            try_send_early(live_pad, now - 10000ull);
            if (live_pad.sx == 42) {
                Smash4Pad refined = live_pad;
                refined.sx = 46; // Same dash zone, 3ms later -> follow-up packet
                try_send_early(refined, now - 7000ull);
            }

            // Deliver due packets in arrival order
            auto deliver_due = [&](std::vector<DelayedPkt>& q, RollbackSession& dst, int from_slot) {
                size_t keep = 0;
                for (size_t i = 0; i < q.size(); ++i) {
                    if (q[i].deliver_us <= now) {
                        dst.on_packet_received(q[i].bytes, q[i].deliver_us, from_slot);
                    } else {
                        if (keep != i) q[keep] = std::move(q[i]);
                        ++keep;
                    }
                }
                q.resize(keep);
            };
            deliver_due(p0_to_p1_kinput, s1, 0);
            deliver_due(p1_to_p0, s0, 1);

            // Confirm on sender damper before submitting live frame
            const InputBlob final_blob = (live_pad.sx == 42)
                ? pack_smash4_blob(Smash4Pad{0, 46, 0, 0, 0, 0, 0}, kInputFlagConnected)
                : live_blob;
            damper.on_frame_confirmed(
                last_sent_p0.data.data(),
                has_early ? sent_early.data.data() : nullptr,
                final_blob.data.data(),
                p0_prev_rb);

            s0.submit_local_input(final_blob, now);
            last_sent_p0 = final_blob;
            s1.submit_local_input(pack_smash4_blob(Smash4Pad{}, kInputFlagConnected), now);

            std::array<FixedDatagram, 16> out0{}, out1{};
            const size_t n0 = s0.poll_outgoing(out0);
            const size_t n1 = s1.poll_outgoing(out1);
            for (size_t i = 0; i < n0; ++i) {
                p0_to_p1_kinput.push_back({now + one_way_us, std::vector<uint8_t>(out0[i].span().begin(), out0[i].span().end())});
            }
            for (size_t i = 0; i < n1; ++i) {
                p1_to_p0.push_back({now + one_way_us, std::vector<uint8_t>(out1[i].span().begin(), out1[i].span().end())});
            }

            const StepPlan p0 = s0.plan_step(now, true);
            const StepPlan p1 = s1.plan_step(now, true);
            p0_prev_rb = p0.need_rollback;
            (void)p1;
        }

        const SessionStats st1 = s1.stats();
        CHECK(initial_flag_zero_count > 0u);
        CHECK(followup_flag_set_count > 0u);
        CHECK(st1.peers[0].early_predictions_used > 0u);
        CHECK(st1.peers[0].early_trusted);
        CHECK(st1.peers[0].early_worse_count == 0u);
        CHECK(st1.peers[0].early_judge_bucket == 0u);
        CHECK(damper.clean_predictions() > 0u);
        CHECK(damper.penalized_predictions() == 0u);
        CHECK(!damper.paused());
    }

    // Part B: Direct regression proof of LIVE BUG #1 at local_delay = 2:
    // Tagging kEarlyInput with raw current_frame (missing + local_delay):
    //   1) On low RTT (peer already confirmed up to current_frame + 1), 100% dropped (early_predictions_used == 0).
    //   2) On mid/high RTT (piggyback off, peer confirmed behind current_frame), injects frame N+2's press
    //      at frame N -> trips peer.early_judge and permanently mutes early inputs!
    {
        auto run_bug_comparison = [](bool use_buggy_raw_frame, bool low_rtt) {
            SessionConfig cfg0{};
            cfg0.session_id = 0xBEEF0001u;
            cfg0.num_players = 2;
            cfg0.local_slot = 0;
            cfg0.local_delay = 2;
            cfg0.max_rollback = 8;
            cfg0.input_size = kSmash4InputSize;
            cfg0.classifier = &smash4_hpad_classifier();
            cfg0.enable_early_inputs = true;
            cfg0.enable_early_piggyback = false;
            cfg0.enable_packet_bundling = false;

            SessionConfig cfg1 = cfg0;
            cfg1.local_slot = 1;

            RollbackSession s0, s1;
            s0.reset(cfg0);
            s1.reset(cfg1);

            struct DelayedPkt {
                uint64_t deliver_us = 0;
                std::vector<uint8_t> bytes;
            };
            std::vector<DelayedPkt> p0_to_p1;
            std::vector<DelayedPkt> p1_to_p0;
            uint16_t seq = 0u;
            constexpr uint64_t kFrameUs = 16683ull;
            // low_rtt: 1-frame transit (peer already confirmed frame f+1 when f's early arrives)
            // high_rtt: 4-frame transit (peer confirmed frame f-2 when f's early arrives)
            const uint64_t net_us = low_rtt ? 10000ull : 68000ull;

            for (int f = 0; f < 60; ++f) {
                const uint64_t now = 2'000'000ull + static_cast<uint64_t>(f) * kFrameUs;
                const int32_t real_target = s0.current_frame() + 2;
                const bool press_a = (real_target >= 10) && ((real_target % 6) == 0);
                Smash4Pad pad{};
                if (press_a) pad.buttons = kBtnA;
                const InputBlob blob = pack_smash4_blob(pad, kInputFlagConnected);

                if (press_a) {
                    const int32_t early_frame = use_buggy_raw_frame ? s0.current_frame() : real_target;
                    CHECK(s0.submit_local_early_input(
                        early_frame, ++seq,
                        std::span<const uint8_t>(blob.data.data(), kSmash4InputSize), 0u));
                    std::array<FixedDatagram, 8> eout{};
                    const size_t en = s0.poll_outgoing(eout);
                    for (size_t i = 0; i < en; ++i) {
                        s1.on_packet_received(eout[i].span(), now, 0);
                    }
                }

                auto deliver_due = [&](std::vector<DelayedPkt>& q, RollbackSession& dst, int from_slot) {
                    size_t keep = 0;
                    for (size_t i = 0; i < q.size(); ++i) {
                        if (q[i].deliver_us <= now) {
                            dst.on_packet_received(q[i].bytes, now, from_slot);
                        } else {
                            if (keep != i) q[keep] = std::move(q[i]);
                            ++keep;
                        }
                    }
                    q.resize(keep);
                };
                deliver_due(p0_to_p1, s1, 0);
                deliver_due(p1_to_p0, s0, 1);

                s0.submit_local_input(blob, now);
                s1.submit_local_input(pack_smash4_blob(Smash4Pad{}, kInputFlagConnected), now);

                std::array<FixedDatagram, 16> out0{}, out1{};
                const size_t n0 = s0.poll_outgoing(out0);
                const size_t n1 = s1.poll_outgoing(out1);
                for (size_t i = 0; i < n0; ++i) {
                    p0_to_p1.push_back({now + net_us, std::vector<uint8_t>(out0[i].span().begin(), out0[i].span().end())});
                }
                for (size_t i = 0; i < n1; ++i) {
                    p1_to_p0.push_back({now + net_us, std::vector<uint8_t>(out1[i].span().begin(), out1[i].span().end())});
                }

                (void)s0.plan_step(now, true);
                (void)s1.plan_step(now, true);
            }
            return s1.stats().peers[0];
        };

        // Low RTT: buggy raw frame is 100% silently dropped
        const auto buggy_low = run_bug_comparison(/*use_buggy_raw_frame=*/true, /*low_rtt=*/true);
        CHECK(buggy_low.early_predictions_used == 0u);

        // High RTT: buggy raw frame injects 2 frames early and permanently mutes early_judge!
        const auto buggy_high = run_bug_comparison(/*use_buggy_raw_frame=*/true, /*low_rtt=*/false);
        CHECK(buggy_high.early_worse_count >= 5u);
        CHECK(!buggy_high.early_trusted);

        // Fixed target_frame = current_frame + local_delay under exact same high RTT:
        // predictions are used cleanly, 0 worse_count, stays 100% trusted!
        const auto fixed_high = run_bug_comparison(/*use_buggy_raw_frame=*/false, /*low_rtt=*/false);
        CHECK(fixed_high.early_predictions_used > 0u);
        CHECK(fixed_high.early_worse_count == 0u);
        CHECK(fixed_high.early_trusted);
    }

    std::printf("[PASS] test_early_input_local_delay_and_judge_integrity\n");
}

// ---------------------------------------------------------------------------
// Test 22: Asymmetric Direct Blackhole Failover (#420)
//   - Proves one-way peer kPunch while direct_ready is already true MUST NOT
//     refresh last_direct_rx_us (while still replying kPunchAck).
//   - Proves peer-driven unicast kRelayData failover alignment collapses a
//     unidirectional direct blackhole from ~4.83s down to ~350ms past peer failover.
//   - Proves split-route RTT hysteresis (100ms direct kKeepalive) and 3P-8P
//     broadcast kRelayData (dst_slot=0xFF) NEVER falsely trigger failover.
//   - Proves post-failover mid-match upgrade punches wait for
//     direct_reupgrade_cooldown_ms so legacy peers are not poisoned either.
// ---------------------------------------------------------------------------
void test_bug420_asymmetric_direct_blackhole_failover() {
    auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
        return htonl((uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d));
    };
    auto register_and_reach_direct = [&](RelayClient& rc,
                                        const RelayConfig& cfg,
                                        uint32_t peer_ip_be,
                                        uint16_t peer_port,
                                        uint64_t t0,
                                        uint64_t& now_out) {
        std::vector<uint8_t> wire;
        RelayPacket rack{};
        rack.type = RelayMsgType::kRelayRegisterAck;
        rack.match_id = cfg.match_id;
        rack.slot = static_cast<uint8_t>(cfg.local_slot);
        rack.status = 0u;
        rack.observed_ipv4_be = ipv4_be(203, 0, 113, 50);
        rack.observed_port = 45000u;
        CHECK(encode_relay_packet(rack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), htonl(INADDR_LOOPBACK), cfg.relay_port, t0 + 10'000ull);
        CHECK(rc.relay_registered());

        RelayPacket ack{};
        ack.type = RelayMsgType::kPunchAck;
        ack.match_id = cfg.match_id;
        ack.token = cfg.connect_token;
        ack.slot = 1u;
        ack.dst_slot = static_cast<uint8_t>(cfg.local_slot);
        CHECK(encode_relay_packet(ack, wire));
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peer_ip_be, peer_port, t0 + 30'000ull);

        RelayPacket data{};
        data.type = RelayMsgType::kDirectData;
        data.match_id = cfg.match_id;
        data.token = cfg.connect_token;
        data.slot = 1u;
        data.dst_slot = static_cast<uint8_t>(cfg.local_slot);
        data.payload = {'T', 'E', 'S', 'T', 1u, 2u, 3u, 4u};
        CHECK(encode_relay_packet(data, wire));
        now_out = t0 + 50'000ull;
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peer_ip_be, peer_port, now_out);
        rc.poll_once(now_out);
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
    };

    const uint32_t peer_ip_be = ipv4_be(198, 51, 100, 21);
    const uint16_t peer_port = 41235u;
    const uint16_t relay_port = 43298u;

    // Part A: One-way kPunch burst from a peer on relay MUST NOT reset last_direct_rx_us
    // when direct_ready is already true, while still replying kPunchAck.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = relay_port;
        cfg.match_id = 0x42000001u;
        cfg.relay_token = 0xAAAA111122223333ull;
        cfg.connect_token = 0xBBBB111122223333ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.punch_timeout_ms = 250u;
        cfg.upgrade_punch_initial_ms = 500u;
        cfg.upgrade_punch_max_ms = 10000u;
        cfg.direct_failover_quiet_ms = 1500u;
        cfg.direct_reupgrade_cooldown_ms = 1500u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", peer_port, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        uint64_t t_last_direct = 0u;
        register_and_reach_direct(rc, cfg, peer_ip_be, peer_port, rc.opened_at_us(), t_last_direct);

        uint32_t punch_ack_replies = 0u;
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t dst_port, const uint8_t* data, size_t len) {
            if (dst_ip != peer_ip_be || dst_port != peer_port) return;
            RelayPacket p{};
            if (decode_relay_packet(data, len, p) && p.type == RelayMsgType::kPunchAck) {
                ++punch_ack_replies;
            }
        });

        RelayPacket punch{};
        punch.type = RelayMsgType::kPunch;
        punch.match_id = cfg.match_id;
        punch.token = cfg.connect_token;
        punch.slot = 1u;
        punch.dst_slot = 0u;
        std::vector<uint8_t> punch_wire;
        CHECK(encode_relay_packet(punch, punch_wire));

        // Simulate peer's post-failover mid-match kPunch burst at +500ms, +1000ms, +1400ms.
        // Without the #420 fix, each kPunch resets last_direct_rx_us and keeps rc trapped
        // on kDirectP2P well past 1500ms (up to 3.3s+ extra freeze).
        const uint64_t offsets_ms[] = {500u, 1000u, 1400u};
        for (uint64_t off_ms : offsets_ms) {
            const uint64_t t = t_last_direct + off_ms * 1000ull;
            rc.inject_inbound_v4_for_test(punch_wire.data(), punch_wire.size(), peer_ip_be, peer_port, t);
            rc.poll_once(t);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        }
        CHECK(punch_ack_replies == 3u);

        // At +1550ms past last genuine direct data/keepalive, failover MUST trigger immediately!
        rc.poll_once(t_last_direct + 1'550'000ull);
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
        CHECK(rc.stats().direct_failovers_to_relay == 1u);
        rc.close();
    }

    // Part B: Peer-driven unicast kRelayData failover alignment collapses asymmetric blackholes
    // to ~350ms past peer failover (instead of waiting a second full 1500ms quiet timeout).
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = relay_port;
        cfg.match_id = 0x42000002u;
        cfg.relay_token = 0xAAAA444455556666ull;
        cfg.connect_token = 0xBBBB444455556666ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.punch_timeout_ms = 250u;
        cfg.direct_failover_quiet_ms = 1500u;
        cfg.direct_reupgrade_cooldown_ms = 1500u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", peer_port, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        uint64_t t_last_direct = 0u;
        register_and_reach_direct(rc, cfg, peer_ip_be, peer_port, rc.opened_at_us(), t_last_direct);

        RelayPacket rdata{};
        rdata.type = RelayMsgType::kRelayData;
        rdata.match_id = cfg.match_id;
        rdata.token = cfg.relay_token;
        rdata.slot = 1u;
        rdata.dst_slot = 0u; // unicast to local slot 0
        rdata.payload = {'T', 'E', 'S', 'T', 9u, 8u, 7u, 6u};
        std::vector<uint8_t> rdata_wire;
        CHECK(encode_relay_packet(rdata, rdata_wire));

        // Peer fails over to relay at t_last_direct + 50ms and streams unicast kRelayData
        // with zero kDirectData / kKeepalive.
        for (uint64_t off_ms : {50u, 150u, 250u}) {
            const uint64_t t = t_last_direct + off_ms * 1000ull;
            rc.inject_inbound_v4_for_test(rdata_wire.data(), rdata_wire.size(), htonl(INADDR_LOOPBACK), relay_port, t);
            rc.poll_once(t);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        }
        // Past ~350ms of direct silence while receiving fresh unicast kRelayData -> align to relay!
        const uint64_t t_align = t_last_direct + 400'000ull;
        rc.inject_inbound_v4_for_test(rdata_wire.data(), rdata_wire.size(), htonl(INADDR_LOOPBACK), relay_port, t_align);
        rc.poll_once(t_align);
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
        CHECK(rc.stats().direct_failovers_to_relay == 1u);
        rc.close();
    }

    // Part C: Split-route RTT hysteresis (unicast kRelayData + 100ms direct kKeepalive)
    // MUST stay on kDirectP2P with ZERO false failovers.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = relay_port;
        cfg.match_id = 0x42000003u;
        cfg.relay_token = 0xAAAA777788889999ull;
        cfg.connect_token = 0xBBBB777788889999ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.punch_timeout_ms = 250u;
        cfg.direct_failover_quiet_ms = 1500u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", peer_port, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        uint64_t t_last_direct = 0u;
        register_and_reach_direct(rc, cfg, peer_ip_be, peer_port, rc.opened_at_us(), t_last_direct);

        RelayPacket rdata{};
        rdata.type = RelayMsgType::kRelayData;
        rdata.match_id = cfg.match_id;
        rdata.token = cfg.relay_token;
        rdata.slot = 1u;
        rdata.dst_slot = 0u;
        rdata.payload = {'T', 'E', 'S', 'T', 1u, 1u, 1u, 1u};
        std::vector<uint8_t> rdata_wire;
        CHECK(encode_relay_packet(rdata, rdata_wire));

        RelayPacket ka{};
        ka.type = RelayMsgType::kKeepalive;
        ka.match_id = cfg.match_id;
        ka.token = cfg.connect_token;
        ka.slot = 1u;
        std::vector<uint8_t> ka_wire;
        CHECK(encode_relay_packet(ka, ka_wire));

        for (uint64_t step = 1u; step <= 40u; ++step) {
            const uint64_t t = t_last_direct + step * 50'000ull; // 2,000 ms total
            rc.inject_inbound_v4_for_test(rdata_wire.data(), rdata_wire.size(), htonl(INADDR_LOOPBACK), relay_port, t);
            if ((step % 2u) == 0u) {
                rc.inject_inbound_v4_for_test(ka_wire.data(), ka_wire.size(), peer_ip_be, peer_port, t);
            }
            rc.poll_once(t);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        }
        CHECK(rc.stats().direct_failovers_to_relay == 0u);
        rc.close();
    }

    // Part D: 3P-8P broadcast kRelayData (dst_slot=0xFF) MUST NOT falsely trigger peer-relay alignment.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = relay_port;
        cfg.match_id = 0x42000004u;
        cfg.relay_token = 0xAAAACCCC00001111ull;
        cfg.connect_token = 0xBBBBCCCC00001111ull;
        cfg.local_slot = 0;
        cfg.num_players = 3;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.punch_timeout_ms = 250u;
        cfg.direct_failover_quiet_ms = 1500u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", peer_port, "", 0u, "", 0u});
        cfg.peers.push_back(RelayPeerTarget{2, "203.0.113.22", 41236u, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        uint64_t t_last_direct = 0u;
        register_and_reach_direct(rc, cfg, peer_ip_be, peer_port, rc.opened_at_us(), t_last_direct);

        RelayPacket bcast{};
        bcast.type = RelayMsgType::kRelayData;
        bcast.match_id = cfg.match_id;
        bcast.token = cfg.relay_token;
        bcast.slot = 1u;
        bcast.dst_slot = kRelayBroadcastSlot;
        bcast.payload = {'T', 'E', 'S', 'T', 3u, 3u, 3u, 3u};
        std::vector<uint8_t> bcast_wire;
        CHECK(encode_relay_packet(bcast, bcast_wire));

        for (uint64_t off_ms : {100u, 250u, 450u, 600u}) {
            const uint64_t t = t_last_direct + off_ms * 1000ull;
            rc.inject_inbound_v4_for_test(bcast_wire.data(), bcast_wire.size(), htonl(INADDR_LOOPBACK), relay_port, t);
            rc.poll_once(t);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        }
        CHECK(rc.stats().direct_failovers_to_relay == 0u);
        rc.close();
    }

    // Part E: Post-failover mid-match upgrade punches respect direct_reupgrade_cooldown_ms
    // so even legacy 0.3.30/0.3.31 peers are never poisoned during cooldown.
    {
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.relay_host = "127.0.0.1";
        cfg.relay_port = relay_port;
        cfg.match_id = 0x42000005u;
        cfg.relay_token = 0xAAAADDDD00002222ull;
        cfg.connect_token = 0xBBBBDDDD00002222ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.punch_timeout_ms = 250u;
        cfg.upgrade_punch_initial_ms = 500u;
        cfg.upgrade_punch_max_ms = 10000u;
        cfg.direct_failover_quiet_ms = 1500u;
        cfg.direct_reupgrade_cooldown_ms = 1500u;
        cfg.open_router_lead_ms = 100u;
        cfg.enable_low_ttl_opener = true;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.21", peer_port, "", 0u, "", 0u});

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        uint64_t t_last_direct = 0u;
        register_and_reach_direct(rc, cfg, peer_ip_be, peer_port, rc.opened_at_us(), t_last_direct);

        // Advance past punch_timeout_ms while keeping direct alive, then drop direct -> failover.
        t_last_direct += 300'000ull;
        RelayPacket data{};
        data.type = RelayMsgType::kDirectData;
        data.match_id = cfg.match_id;
        data.token = cfg.connect_token;
        data.slot = 1u;
        data.dst_slot = 0u;
        data.payload = {'T', 'E', 'S', 'T', 5u, 6u, 7u, 8u};
        std::vector<uint8_t> data_wire;
        CHECK(encode_relay_packet(data, data_wire));
        rc.inject_inbound_v4_for_test(data_wire.data(), data_wire.size(), peer_ip_be, peer_port, t_last_direct);
        rc.poll_once(t_last_direct);

        uint32_t punches_during_cooldown = 0u;
        uint32_t punches_after_cooldown = 0u;
        uint64_t failover_t = t_last_direct + 1'550'000ull;
        bool in_cooldown = true;
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t dst_port, const uint8_t* pkt_data, size_t len) {
            if (dst_ip != peer_ip_be || dst_port != peer_port) return;
            RelayPacket p{};
            if (decode_relay_packet(pkt_data, len, p) && p.type == RelayMsgType::kPunch) {
                if (in_cooldown) ++punches_during_cooldown;
                else ++punches_after_cooldown;
            }
        });

        rc.poll_once(failover_t);
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);

        // Poll through [failover_t + 50ms .. failover_t + 1450ms]: ZERO kPunch during cooldown!
        for (uint64_t off_ms = 50u; off_ms <= 1450u; off_ms += 50u) {
            rc.poll_once(failover_t + off_ms * 1000ull);
        }
        CHECK(punches_during_cooldown == 0u);

        // After cooldown (1500ms) + TTL=2 lead (100ms), mid-match re-upgrade kPunch resumes cleanly!
        in_cooldown = false;
        for (uint64_t off_ms = 1500u; off_ms <= 1800u; off_ms += 50u) {
            rc.poll_once(failover_t + off_ms * 1000ull);
        }
        CHECK(punches_after_cooldown >= 1u);
        rc.close();
    }

    // Part F: IPv6 symmetry - one-way IPv6 kPunch while direct6_ready is already true MUST NOT
    // refresh last_direct6_rx_us, while still replying kPunchAck and failing over cleanly.
    {
        udp::UdpSock peer_v6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (peer_v6 != udp::kBadSock) {
            const int v6only = 1;
            setsockopt(peer_v6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
            udp::set_nonblocking(peer_v6);
            sockaddr_in6 p6_addr{};
            p6_addr.sin6_family = AF_INET6;
            p6_addr.sin6_addr = in6addr_loopback;
            if (bind(peer_v6, reinterpret_cast<const sockaddr*>(&p6_addr), sizeof(p6_addr)) == 0) {
                udp::SockLen sl = sizeof(p6_addr);
                getsockname(peer_v6, reinterpret_cast<sockaddr*>(&p6_addr), &sl);
                const uint16_t p6_port = ntohs(p6_addr.sin6_port);

                RelayConfig cfg{};
                cfg.bind_host = "127.0.0.1";
                cfg.bind_host6 = "::1";
                cfg.relay_host = "127.0.0.1";
                cfg.relay_port = relay_port;
                cfg.match_id = 0x42000006u;
                cfg.relay_token = 0xAAAAEEEE00003333ull;
                cfg.connect_token = 0xBBBBEEEE00003333ull;
                cfg.local_slot = 0;
                cfg.num_players = 2;
                cfg.policy = RelayPolicy::kAuto;
                cfg.direct_prefer_ms = 200u;
                cfg.punch_timeout_ms = 250u;
                cfg.direct_failover_quiet_ms = 1500u;
                cfg.direct_reupgrade_cooldown_ms = 1500u;
                cfg.enable_upnp_natpmp = false;
                cfg.enable_qos = false;
                cfg.peers.push_back(RelayPeerTarget{1, "", 0u, "", 0u, "::1", p6_port});

                RelayClient rc;
                std::string err;
                CHECK(rc.open(cfg, err));
                const uint64_t t0 = rc.opened_at_us();
                const uint16_t rc_v6_port = rc.external_bound_port6();
                if (rc_v6_port != 0u) {
                    sockaddr_in6 rc_v6_dst{};
                    rc_v6_dst.sin6_family = AF_INET6;
                    rc_v6_dst.sin6_addr = in6addr_loopback;
                    rc_v6_dst.sin6_port = htons(rc_v6_port);

                    std::vector<uint8_t> wire;
                    RelayPacket rack{};
                    rack.type = RelayMsgType::kRelayRegisterAck;
                    rack.match_id = cfg.match_id;
                    rack.slot = 0u;
                    rack.status = 0u;
                    rack.observed_ipv4_be = ipv4_be(203, 0, 113, 50);
                    rack.observed_port = 45000u;
                    CHECK(encode_relay_packet(rack, wire));
                    rc.inject_inbound_v4_for_test(wire.data(), wire.size(), htonl(INADDR_LOOPBACK), relay_port, t0 + 10'000ull);
                    CHECK(rc.relay_registered());

                    RelayPacket ack{};
                    ack.type = RelayMsgType::kPunchAck;
                    ack.match_id = cfg.match_id;
                    ack.token = cfg.connect_token;
                    ack.slot = 1u;
                    ack.dst_slot = 0u;
                    CHECK(encode_relay_packet(ack, wire));
                    sendto(peer_v6, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
                           reinterpret_cast<const sockaddr*>(&rc_v6_dst), sizeof(rc_v6_dst));
                    const uint64_t t_direct6 = t0 + 30'000ull;
                    rc.poll_once(t_direct6);
                    CHECK(rc.peer_route(1) == RelayRouteKind::kDirectIPv6);

                    // Send one-way IPv6 kPunch at +500ms, +1000ms, +1400ms.
                    RelayPacket punch{};
                    punch.type = RelayMsgType::kPunch;
                    punch.match_id = cfg.match_id;
                    punch.token = cfg.connect_token;
                    punch.slot = 1u;
                    punch.dst_slot = 0u;
                    CHECK(encode_relay_packet(punch, wire));
                    for (uint64_t off_ms : {500u, 1000u, 1400u}) {
                        sendto(peer_v6, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
                               reinterpret_cast<const sockaddr*>(&rc_v6_dst), sizeof(rc_v6_dst));
                        rc.poll_once(t_direct6 + off_ms * 1000ull);
                        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectIPv6);
                    }
                    // Verify rc still replied kPunchAck on IPv6.
                    uint32_t v6_acks = 0u;
                    uint8_t rx_buf[256]{};
                    for (int i = 0; i < 16; ++i) {
                        sockaddr_in6 from6{};
                        udp::SockLen fl = sizeof(from6);
                        const int n = static_cast<int>(recvfrom(peer_v6, reinterpret_cast<char*>(rx_buf), sizeof(rx_buf), 0,
                                                                reinterpret_cast<sockaddr*>(&from6), &fl));
                        if (n <= 0) break;
                        RelayPacket rp{};
                        if (decode_relay_packet(rx_buf, static_cast<size_t>(n), rp) && rp.type == RelayMsgType::kPunchAck) {
                            ++v6_acks;
                        }
                    }
                    CHECK(v6_acks >= 3u);

                    // At +1550ms past last genuine IPv6 direct liveness, failover to relay MUST fire!
                    rc.poll_once(t_direct6 + 1'550'000ull);
                    CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
                    CHECK(rc.stats().direct_failovers_to_relay == 1u);
                }
                rc.close();
            }
            udp::close_sock(peer_v6);
        }
    }

    std::printf("[PASS] test_bug420_asymmetric_direct_blackhole_failover\n");
}

void test_bug421_lag_pacing_no_slowdown_yoyo() {
    auto make_pad = [](int frame, int slot) {
        InputBlob b{};
        b.flags = kInputFlagConnected;
        b.data[0] = static_cast<uint8_t>((frame * 3 + slot * 19) & 0xFF);
        b.data[1] = static_cast<uint8_t>(((frame / 4) ^ (slot * 31)) & 0xFF);
        return b;
    };

    // Subtest A: Post-startup (frame > 120) recommended_pace_delta_us() MUST strictly obey
    // BrawlOnline / Slippi's imperceptible [-167 us/f (+1.0%), +83 us/f (-0.5%)] envelope
    // even under extreme +3.5f / -3.5f transient ahead swings (ZERO +1500 us/f 55 FPS slowdown
    // or -1500 us/f 66 FPS yoyo!).
    {
        SessionConfig sc{};
        sc.session_id = 0x42100001u;
        sc.num_players = 2;
        sc.local_slot = 0;
        sc.local_delay = 2;
        sc.max_rollback = 8;
        sc.input_size = 8;
        sc.enable_time_sync = true;
        sc.enable_peer_follow = true;
        sc.disconnect_timeout_us = 0;
        RollbackSession s(sc);

        // Advance cleanly to frame 140.
        for (int f = 0; f < 140; ++f) {
            const uint64_t now = 1'000'000ull + static_cast<uint64_t>(f) * 16683ull;
            s.submit_local_input(make_pad(f, 0), now);
            WirePacket in{};
            in.type = PacketType::kInput;
            in.session_id = sc.session_id;
            in.sender_slot = 1;
            in.peer_behind_known = true;
            in.peer_behind = false;
            in.latest_frame = f;
            in.ack_frame = f;
            in.remote_adv_q8 = 0;
            in.input_count = 1u;
            in.inputs[0] = make_pad(f, 1);
            std::array<uint8_t, kMaxDatagramBytes> buf{};
            size_t len = 0u;
            CHECK(encode_wire_packet(in, buf, len, 8));
            s.on_packet_received(std::span<const uint8_t>(buf.data(), len), now, 1);
            (void)s.plan_step(now, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }

        // Drive frames_ahead strongly positive (> +2.0f): pace delta must NEVER exceed +83 us/f!
        for (int k = 0; k < 40; ++k) {
            const int f = 140 + k;
            const uint64_t now = 1'000'000ull + static_cast<uint64_t>(f) * 16683ull;
            s.submit_local_input(make_pad(f, 0), now);
            WirePacket in{};
            in.type = PacketType::kInput;
            in.session_id = sc.session_id;
            in.sender_slot = 1;
            in.peer_behind_known = true;
            in.peer_behind = false;
            in.latest_frame = f;
            in.ack_frame = f;
            in.remote_adv_q8 = static_cast<int16_t>(-4 * 256);
            in.input_count = 1u;
            in.inputs[0] = make_pad(f, 1);
            std::array<uint8_t, kMaxDatagramBytes> buf{};
            size_t len = 0u;
            CHECK(encode_wire_packet(in, buf, len, 8));
            s.on_packet_received(std::span<const uint8_t>(buf.data(), len), now, 1);
            (void)s.plan_step(now, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
            const int32_t dp = s.recommended_pace_delta_us();
            CHECK(dp <= 83);
            CHECK(dp >= -167);
        }
        CHECK(s.frames_ahead() > 1.0f);
        CHECK(s.recommended_pace_delta_us() <= 83);

        // Drive frames_ahead strongly negative (< -2.0f): pace delta must NEVER go below -167 us/f!
        for (int k = 0; k < 50; ++k) {
            const int f = 180 + k;
            const uint64_t now = 1'000'000ull + static_cast<uint64_t>(f) * 16683ull;
            s.submit_local_input(make_pad(f, 0), now);
            WirePacket in{};
            in.type = PacketType::kInput;
            in.session_id = sc.session_id;
            in.sender_slot = 1;
            in.peer_behind_known = true;
            in.peer_behind = false;
            in.latest_frame = f + 3;
            in.ack_frame = f;
            in.remote_adv_q8 = static_cast<int16_t>(5 * 256);
            in.input_count = 4u;
            for (int j = 0; j < 4; ++j) in.inputs[static_cast<size_t>(j)] = make_pad(f + j, 1);
            std::array<uint8_t, kMaxDatagramBytes> buf{};
            size_t len = 0u;
            CHECK(encode_wire_packet(in, buf, len, 8));
            s.on_packet_received(std::span<const uint8_t>(buf.data(), len), now, 1);
            (void)s.plan_step(now, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
            const int32_t dp = s.recommended_pace_delta_us();
            CHECK(dp <= 83);
            CHECK(dp >= -167);
        }
        CHECK(s.frames_ahead() < -1.0f);
        CHECK(s.recommended_pace_delta_us() >= -167);
    }

    // Subtest B: 2P & 4P Fast-vs-Fast simulation under harsh WAN lag (40-150ms RTT, 15-40ms jitter,
    // 3-5% loss, 250ms spikes, and sustained 2-second bufferbloat latency ramp):
    //   - ZERO peer_follow frames across all peers
    //   - ZERO inferred_behind on modern behind_known=true peers
    //   - Steady-state (frame > 120) pace delta strictly inside [-167, +83] us/f (steady ~59.94 FPS)
    //   - ZERO discreteCatchup yoyo oscillation under jitter
    //   - ZERO desyncs
    auto run_fast_lag_sim = [&](const char* label, int num_players, uint64_t base_one_way_us,
                                uint64_t jitter_span_us, uint32_t loss_pct,
                                bool bufferbloat_ramp, bool inject_250ms_spikes) {
        constexpr uint64_t kBaseUs = 16683ull;
        std::array<RollbackSession, 4> sess;
        for (int i = 0; i < num_players; ++i) {
            SessionConfig sc{};
            sc.session_id = 0x42100010u + static_cast<uint32_t>(num_players) + (inject_250ms_spikes ? 10u : 0u);
            sc.num_players = num_players;
            sc.local_slot = i;
            sc.local_delay = 2;
            sc.max_rollback = 8;
            sc.input_size = 8;
            sc.enable_time_sync = true;
            sc.enable_peer_follow = true;
            sc.enable_input_compression = true;
            sc.enable_packet_bundling = true;
            sc.enable_early_inputs = false;
            sc.disconnect_timeout_us = 10'000'000ull;
            sess[static_cast<size_t>(i)].reset(sc);
        }

        struct WireItem {
            uint64_t deliver_us = 0;
            int from = 0;
            int to = 0;
            uint16_t len = 0;
            std::array<uint8_t, kMaxDatagramBytes> data{};
        };
        std::vector<WireItem> wire;
        wire.reserve(8192u);
        uint32_t rng = 0x421BEEF1u + static_cast<uint32_t>(num_players) * 97u + (inject_250ms_spikes ? 31u : 0u);
        auto next_u32 = [&]() {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };

        auto flush_from = [&](int src, uint64_t now_us) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                if (dst < 0 || dst >= num_players || dst == src || len == 0u || len > kMaxDatagramBytes) return;
                if (loss_pct > 0u && (next_u32() % 100u) < loss_pct) return;
                uint64_t ow = base_one_way_us + static_cast<uint64_t>((src + dst) % 3) * 8'000ull;
                // Optional asymmetric 250ms (15-frame) lag spikes on P0 -> peers at t=6s and t=12s.
                if (inject_250ms_spikes && src == 0 &&
                    ((now_us >= 6'000'000ull && now_us < 6'250'000ull) ||
                     (now_us >= 12'000'000ull && now_us < 12'250'000ull))) {
                    ow += 250'000ull;
                }
                // Sustained 2.5s asymmetric bufferbloat ramp (20ms -> 110ms) that previously
                // fooled inferred_behind on modern behind_known=true peers!
                if (bufferbloat_ramp && src == 0 && now_us >= 8'000'000ull && now_us < 10'500'000ull) {
                    const uint64_t progress_ms = (now_us - 8'000'000ull) / 1000ull;
                    ow += (progress_ms * 90'000ull) / 2500ull;
                }
                if (jitter_span_us > 0u) {
                    const int64_t j =
                        static_cast<int64_t>(next_u32() % (jitter_span_us + 1ull)) -
                        static_cast<int64_t>(jitter_span_us / 2ull);
                    ow = static_cast<uint64_t>(std::max<int64_t>(4'000ll, static_cast<int64_t>(ow) + j));
                }
                WireItem w{};
                w.deliver_us = now_us + ow;
                w.from = src;
                w.to = dst;
                w.len = static_cast<uint16_t>(len);
                std::memcpy(w.data.data(), data, len);
                wire.push_back(w);
            });
        };

        auto deliver_due = [&](int dst, uint64_t now_us) {
            size_t wr = 0u;
            for (size_t i = 0u; i < wire.size(); ++i) {
                if (wire[i].to == dst && wire[i].deliver_us <= now_us) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(wire[i].data.data(), wire[i].len),
                        now_us, wire[i].from);
                } else {
                    if (wr != i) wire[wr] = wire[i];
                    ++wr;
                }
            }
            wire.resize(wr);
        };

        // Pre-match RTT warmup
        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < num_players; ++i) {
                deliver_due(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush_from(i, t);
            }
        }

        uint64_t next_due[4] = {500'000ull, 500'000ull, 500'000ull, 500'000ull};
        int32_t max_steady_pos_delta = 0;
        int32_t min_steady_neg_delta = 0;
        uint64_t total_followed = 0u;
        uint64_t total_inferred = 0u;
        uint64_t total_discrete = 0u;
        uint64_t pre_spike_discrete = 0u;

        for (uint64_t now = 500'000ull; now <= 17'000'000ull; now += 1'000ull) {
            for (int i = 0; i < num_players; ++i) {
                deliver_due(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush_from(i, now);

                if (now >= next_due[i]) {
                    auto& s = sess[static_cast<size_t>(i)];
                    const int32_t cf = s.current_frame();
                    s.submit_local_input(make_pad(cf, i), now);
                    flush_from(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush_from(i, now);

                    if (!plan.stalled && !plan.need_rollback) {
                        s.note_local_frame_timing(false, now);
                    }
                    if (s.following_peer()) ++total_followed;
                    const auto st = s.stats();
                    for (int p = 0; p < num_players; ++p) {
                        if (p != i && st.peers[static_cast<size_t>(p)].inferred_behind) {
                            ++total_inferred;
                        }
                    }

                    if (plan.stalled) {
                        next_due[i] = now + 2'000ull;
                    } else {
                        const int hard_stall = s.recommended_hard_sync_stall_frames();
                        const bool disc = (hard_stall <= 0) && s.consume_discrete_catchup_frame();
                        if (disc) {
                            ++total_discrete;
                            if (now < 6'000'000ull) ++pre_spike_discrete;
                        }
                        const int32_t dp = s.recommended_pace_delta_us();
                        if (cf > 120) {
                            max_steady_pos_delta = std::max(max_steady_pos_delta, dp);
                            min_steady_neg_delta = std::min(min_steady_neg_delta, dp);
                        }
                        if (hard_stall > 0) {
                            next_due[i] = now + kBaseUs * static_cast<uint64_t>(1 + hard_stall);
                        } else if (disc) {
                            next_due[i] = now;
                        } else if (s.following_peer()) {
                            const double sc_scale = std::clamp(s.recommended_speed_scale(), 0.50, 1.0);
                            next_due[i] = now + static_cast<uint64_t>(std::llround(static_cast<double>(kBaseUs) / sc_scale));
                        } else {
                            next_due[i] = now + static_cast<uint64_t>(std::max<int64_t>(1000ll, static_cast<int64_t>(kBaseUs) + dp));
                        }
                    }
                }
            }
        }

        std::printf("  [bug421-%s] followed=%llu inferred=%llu posDelta=%d negDelta=%d discrete=%llu preSpike=%llu\n",
                    label,
                    static_cast<unsigned long long>(total_followed),
                    static_cast<unsigned long long>(total_inferred),
                    max_steady_pos_delta, min_steady_neg_delta,
                    static_cast<unsigned long long>(total_discrete),
                    static_cast<unsigned long long>(pre_spike_discrete));
        CHECK(total_followed == 0u);
        CHECK(total_inferred == 0u);
        CHECK(max_steady_pos_delta <= 83);
        CHECK(min_steady_neg_delta >= -167);
        CHECK(pre_spike_discrete == 0u);
        if (!inject_250ms_spikes) {
            // Steady harsh WAN jitter + loss + bufferbloat must produce ZERO discrete catch-up hops!
            CHECK(total_discrete == 0u);
        } else {
            // Across two 250ms (15-frame) asymmetric stall spikes on P0 -> peers, each of the
            // (num_players - 1) lagging peers recovers its real stall deficit in bounded batches
            // (<= 6 catch-up frames per lagging peer per 15-frame spike).
            CHECK(total_discrete <= static_cast<uint64_t>(num_players - 1) * 12u);
        }
        for (int i = 0; i < num_players; ++i) {
            CHECK(!sess[static_cast<size_t>(i)].desync_info().detected);
            CHECK(sess[static_cast<size_t>(i)].current_frame() >= 800);
        }
    };

    // 2P steady harsh WAN: 130ms RTT + 35ms jitter + 4% loss + 2.5s bufferbloat ramp (no 250ms blackout spikes).
    run_fast_lag_sim("2p-jitter-bloat", /*num_players=*/2, /*base_one_way_us=*/65'000ull,
                     /*jitter_span_us=*/35'000ull, /*loss_pct=*/4u, /*bufferbloat_ramp=*/true,
                     /*inject_250ms_spikes=*/false);
    // 4P steady harsh WAN: 90-120ms asymmetric RTT + 25ms jitter + 3% loss (no 250ms blackout spikes).
    run_fast_lag_sim("4p-jitter", /*num_players=*/4, /*base_one_way_us=*/45'000ull,
                     /*jitter_span_us=*/25'000ull, /*loss_pct=*/3u, /*bufferbloat_ramp=*/false,
                     /*inject_250ms_spikes=*/false);
    // 2P + 4P with 2x250ms hard stall spikes on top of jitter + loss + bufferbloat.
    run_fast_lag_sim("2p-spikes", /*num_players=*/2, /*base_one_way_us=*/65'000ull,
                     /*jitter_span_us=*/30'000ull, /*loss_pct=*/4u, /*bufferbloat_ramp=*/true,
                     /*inject_250ms_spikes=*/true);
    run_fast_lag_sim("4p-spikes", /*num_players=*/4, /*base_one_way_us=*/45'000ull,
                     /*jitter_span_us=*/20'000ull, /*loss_pct=*/3u, /*bufferbloat_ramp=*/false,
                     /*inject_250ms_spikes=*/true);

    // Subtest C: Genuine slow-PC peer (49 FPS, explicit behind=1) -> smooth engage ramp from 1.0,
    // ZERO consume_discrete_catchup_frame() conflict while following_peer_ or any_peer_behind(),
    // and clean recovery back to 1.0!
    {
        constexpr uint64_t kBaseUs = 16683ull;
        constexpr uint64_t kSlowUs = 20408ull; // 49.0 FPS
        std::array<RollbackSession, 2> sess;
        for (int i = 0; i < 2; ++i) {
            SessionConfig sc{};
            sc.session_id = 0x42100020u;
            sc.num_players = 2;
            sc.local_slot = i;
            sc.local_delay = 2;
            sc.max_rollback = 8;
            sc.input_size = 8;
            sc.enable_time_sync = true;
            sc.enable_peer_follow = true;
            sc.disconnect_timeout_us = 10'000'000ull;
            sess[static_cast<size_t>(i)].reset(sc);
        }

        struct Pkt {
            uint64_t at;
            int from;
            int to;
            uint16_t len;
            std::array<uint8_t, kMaxDatagramBytes> data{};
        };
        std::vector<Pkt> q;
        auto flush = [&](int src, uint64_t now) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                Pkt p{};
                p.at = now + 35'000ull; // 70ms RTT
                p.from = src;
                p.to = dst;
                p.len = static_cast<uint16_t>(len);
                std::memcpy(p.data.data(), data, len);
                q.push_back(p);
            });
        };
        auto deliver = [&](int dst, uint64_t now) {
            size_t wr = 0u;
            for (size_t i = 0u; i < q.size(); ++i) {
                if (q[i].to == dst && q[i].at <= now) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(q[i].data.data(), q[i].len), now, q[i].from);
                } else {
                    if (wr != i) q[wr] = q[i];
                    ++wr;
                }
            }
            q.resize(wr);
        };

        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush(i, t);
            }
        }

        uint64_t next_due[2] = {500'000ull, 500'000ull};
        double first_engaged_scale = 0.0;
        double min_engaged_scale = 1.0;
        uint64_t discrete_while_following = 0u;
        for (uint64_t now = 500'000ull; now <= 19'000'000ull; now += 1'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush(i, now);
                if (now >= next_due[i]) {
                    auto& s = sess[static_cast<size_t>(i)];
                    const bool slow_now = (i == 1) && (now < 12'000'000ull);
                    s.submit_local_input(make_pad(s.current_frame(), i), now);
                    flush(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush(i, now);
                    if (!plan.stalled && !plan.need_rollback) {
                        s.note_local_frame_timing(slow_now, now);
                    }
                    if (i == 0 && s.following_peer()) {
                        const double sc_scale = s.recommended_speed_scale();
                        if (first_engaged_scale == 0.0) first_engaged_scale = sc_scale;
                        min_engaged_scale = std::min(min_engaged_scale, sc_scale);
                        if (s.consume_discrete_catchup_frame()) ++discrete_while_following;
                    }
                    if (plan.stalled) {
                        next_due[i] = now + 2'000ull;
                    } else if (slow_now) {
                        next_due[i] = now + kSlowUs;
                    } else if (s.following_peer()) {
                        next_due[i] = now + static_cast<uint64_t>(std::llround(
                            static_cast<double>(kBaseUs) / std::clamp(s.recommended_speed_scale(), 0.50, 1.0)));
                    } else {
                        next_due[i] = now + static_cast<uint64_t>(static_cast<int64_t>(kBaseUs) + s.recommended_pace_delta_us());
                    }
                }
            }
        }

        std::printf("  [bug421-slow49] first=%.3f min=%.3f discreteWhileFollow=%llu endFollow=%d\n",
                    first_engaged_scale, min_engaged_scale,
                    static_cast<unsigned long long>(discrete_while_following),
                    sess[0].following_peer() ? 1 : 0);
        // Smooth engage from 1.0 (first engaged step >= 0.94, never instantaneous snap to 0.81!).
        CHECK(first_engaged_scale >= 0.94 && first_engaged_scale <= 1.0);
        // Converged smoothly to match 49 FPS peer (~0.82x).
        CHECK(min_engaged_scale >= 0.72 && min_engaged_scale <= 0.88);
        // ZERO discrete catchup frames while following_peer_ is active!
        CHECK(discrete_while_following == 0u);
        // Released cleanly after slow peer recovered to 60 FPS!
        CHECK(!sess[0].following_peer());
    }

    // Subtest D: Backward arrival timestamp (now_us < last_frame_step_us_) must interpolate
    // cleanly backward instead of clamping to `current_frame_ - 1` (+0.5f upward bias!).
    {
        SessionConfig sc{};
        sc.session_id = 0x42100030u;
        sc.num_players = 2;
        sc.local_slot = 0;
        sc.local_delay = 2;
        sc.max_rollback = 8;
        sc.input_size = 8;
        sc.enable_time_sync = true;
        sc.disconnect_timeout_us = 0;
        RollbackSession s_direct(sc);
        RollbackSession s_deferred(sc);

        for (int f = 0; f < 40; ++f) {
            const uint64_t t = 1'000'000ull + static_cast<uint64_t>(f) * 16683ull;
            s_direct.submit_local_input(make_pad(f, 0), t);
            s_deferred.submit_local_input(make_pad(f, 0), t);

            WirePacket in{};
            in.type = PacketType::kInput;
            in.session_id = sc.session_id;
            in.sender_slot = 1;
            in.peer_behind_known = true;
            in.peer_behind = false;
            in.latest_frame = f + 2;
            in.ack_frame = f + 2;
            in.remote_adv_q8 = 0;
            in.input_count = 1u;
            in.inputs[0] = make_pad(f + 2, 1);
            std::array<uint8_t, kMaxDatagramBytes> buf{};
            size_t len = 0u;
            CHECK(encode_wire_packet(in, buf, len, 8));

            const uint64_t arrival_us = t - 8'000ull; // Arrived 8 ms BEFORE step at `t`
            // Direct receives BEFORE plan_step(t); deferred receives AFTER plan_step(t) with same arrival_us!
            s_direct.on_packet_received(std::span<const uint8_t>(buf.data(), len), arrival_us, 1);
            (void)s_direct.plan_step(t, true);
            (void)s_deferred.plan_step(t, true);
            s_deferred.on_packet_received(std::span<const uint8_t>(buf.data(), len), arrival_us, 1);
            s_direct.drain_outgoing([](int, const uint8_t*, size_t) {});
            s_deferred.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        // After fixing continuous_local_frame() backward interpolation, both sessions MUST agree
        // within 0.05f (previously biased by +0.25..+0.50f!).
        CHECK(std::fabs(s_direct.frames_ahead() - s_deferred.frames_ahead()) < 0.05f);
    }

    std::printf("[PASS] test_bug421_lag_pacing_no_slowdown_yoyo\n");
}

// ---------------------------------------------------------------------------
// Test 24: Mid-Game Live Delay Switching (set_local_delay UP, DOWN, 0<->6,
//          rapid bounce 3->1->3, 2P & 4P under loss/rollbacks -> 0 desyncs
//          & 100% bit-identical confirmed replay input stream across peers)
// ---------------------------------------------------------------------------
void test_mid_game_live_delay_switching_2p_and_4p() {
    using namespace wiiunet::smash4;

    auto make_pad_blob = [](uint16_t buttons, int8_t sx, int8_t sy) -> InputBlob {
        Smash4Pad p{};
        p.buttons = buttons;
        p.sx = sx;
        p.sy = sy;
        return pack_smash4_blob(p, kInputFlagConnected);
    };

    auto hash_frame = [](int32_t f, const std::array<InputBlob, kMaxPlayers>& slots, int nplayers) -> uint64_t {
        uint64_t h = 0xCBF29CE484222325ULL ^ static_cast<uint64_t>(f);
        for (int p = 0; p < nplayers; ++p) {
            for (size_t b = 0; b < kSmash4InputSize; ++b) {
                h ^= static_cast<uint64_t>(slots[static_cast<size_t>(p)].data[b]);
                h *= 0x100000001B3ULL;
            }
            h ^= static_cast<uint64_t>(slots[static_cast<size_t>(p)].flags);
            h *= 0x100000001B3ULL;
        }
        return h;
    };

    // Part A: 2P mid-match UP (1->4), rapid bounce (4->1->4 zero extra repeats),
    //         DOWN (4->1), DOWN to 0 (1->0), UP from 0 (0->6), with packet loss!
    {
        SessionConfig cfg0{};
        cfg0.session_id = 0x77220001u;
        cfg0.local_slot = 0;
        cfg0.num_players = 2;
        cfg0.local_delay = 1;
        cfg0.max_rollback = 8;
        cfg0.input_size = kSmash4InputSize;
        cfg0.classifier = &smash4_hpad_classifier();
        cfg0.enable_early_inputs = true;
        cfg0.enable_early_piggyback = true;
        cfg0.enable_time_sync = true;

        SessionConfig cfg1 = cfg0;
        cfg1.local_slot = 1;
        cfg1.local_delay = 2; // asymmetric delay peer

        RollbackSession s0(cfg0);
        RollbackSession s1(cfg1);

        // Pre-start set_local_delay behaves identically to set_local_delay_before_start.
        CHECK(s0.set_local_delay(2));
        CHECK(s0.config().local_delay == 2);
        CHECK(s0.last_local_submitted_frame() == 1);
        CHECK(s0.set_local_delay(1));
        CHECK(s0.config().local_delay == 1);
        CHECK(s0.last_local_submitted_frame() == 0);

        constexpr int kTotalFrames = 140;
        std::vector<std::array<InputBlob, kMaxPlayers>> exec0(static_cast<size_t>(kTotalFrames));
        std::vector<std::array<InputBlob, kMaxPlayers>> exec1(static_cast<size_t>(kTotalFrames));
        std::vector<FrameInputBlobs> replay0(static_cast<size_t>(kTotalFrames));
        std::vector<FrameInputBlobs> replay1(static_cast<size_t>(kTotalFrames));
        int32_t next_rec0 = 0;
        int32_t next_rec1 = 0;
        std::vector<uint64_t> chk0(static_cast<size_t>(kTotalFrames), 0ull);
        std::vector<uint64_t> chk1(static_cast<size_t>(kTotalFrames), 0ull);

        std::array<FixedDatagram, 64> out0{};
        std::array<FixedDatagram, 64> out1{};
        uint64_t now_us = 1'000'000ull;

        for (int tick = 0; tick < kTotalFrames + 30; ++tick) {
            now_us += 16683ull;

            // Mid-match live delay transitions on P0 ONLY (P1 never notified over wire!):
            if (s0.current_frame() == 15) {
                CHECK(s0.set_local_delay(4)); // UP 1 -> 4
                CHECK(s0.config().local_delay == 4);
            } else if (s0.current_frame() == 30) {
                // Rapid bounce 4 -> 1 -> 4 before frame 30 submits: zero extra repeats!
                const int32_t before_last = s0.last_local_submitted_frame();
                CHECK(s0.set_local_delay(1));
                CHECK(s0.set_local_delay(4));
                CHECK(s0.last_local_submitted_frame() == before_last);
            } else if (s0.current_frame() == 45) {
                CHECK(s0.set_local_delay(1)); // DOWN 4 -> 1 (drains 3 committed frames)
            } else if (s0.current_frame() == 65) {
                CHECK(s0.set_local_delay(0)); // DOWN 1 -> 0 (drains 1 committed frame)
            } else if (s0.current_frame() == 80) {
                CHECK(s0.set_local_delay(6)); // UP 0 -> 6 (largest +6 jump)
            } else if (s0.current_frame() == 100) {
                CHECK(s0.set_local_delay(2)); // DOWN 6 -> 2
            }

            const int32_t f0 = s0.current_frame();
            const int32_t f1 = s1.current_frame();
            if (f0 < kTotalFrames) {
                const uint16_t b0 = static_cast<uint16_t>((f0 == 15) ? kBtnX : (f0 == 80) ? kBtnY : ((f0 % 7 == 0) ? kBtnA : 0u));
                const InputBlob in0 = make_pad_blob(b0, static_cast<int8_t>((f0 % 5) * 10), 0);
                CHECK(s0.submit_local_input(in0, now_us));
            }
            if (f1 < kTotalFrames) {
                const uint16_t b1 = static_cast<uint16_t>((f1 % 5 == 0) ? kBtnB : 0u);
                const InputBlob in1 = make_pad_blob(b1, 0, static_cast<int8_t>((f1 % 4) * 10));
                CHECK(s1.submit_local_input(in1, now_us));
            }

            // Deliver packets with periodic loss (drop every 9th packet to force real rollbacks).
            const size_t n0 = s0.poll_outgoing(out0);
            const size_t n1 = s1.poll_outgoing(out1);
            for (size_t i = 0; i < n0; ++i) {
                if ((tick + static_cast<int>(i)) % 9 != 2) {
                    (void)s1.on_packet_received(out0[i].span(), now_us + 8000ull, 0);
                }
            }
            for (size_t i = 0; i < n1; ++i) {
                if ((tick + static_cast<int>(i)) % 9 != 4) {
                    (void)s0.on_packet_received(out1[i].span(), now_us + 8000ull, 1);
                }
            }

            auto run_plan = [&](RollbackSession& sess,
                                std::vector<std::array<InputBlob, kMaxPlayers>>& exec,
                                std::vector<FrameInputBlobs>& replay,
                                int32_t& next_rec,
                                std::vector<uint64_t>& chks) {
                const bool allow_adv = (sess.current_frame() < kTotalFrames);
                const StepPlan plan = sess.plan_step(now_us, allow_adv);
                for (int i = 0; i < plan.step_count; ++i) {
                    const auto& step = plan.steps[static_cast<size_t>(i)];
                    if (step.frame >= 0 && step.frame < kTotalFrames) {
                        exec[static_cast<size_t>(step.frame)] = step.slots;
                        chks[static_cast<size_t>(step.frame)] = hash_frame(step.frame, step.slots, 2);
                    }
                }
                const int32_t cf = sess.confirmed_frame();
                while (next_rec <= cf && next_rec < kTotalFrames) {
                    CHECK(sess.get_confirmed_frame_inputs(next_rec, replay[static_cast<size_t>(next_rec)]));
                    ++next_rec;
                }
                if (cf >= 0 && cf < kTotalFrames && (cf % 10 == 0)) {
                    sess.record_confirmed_checksum(cf, chks[static_cast<size_t>(cf)],
                                                   static_cast<uint32_t>(chks[static_cast<size_t>(cf)]));
                }
            };
            run_plan(s0, exec0, replay0, next_rec0, chk0);
            run_plan(s1, exec1, replay1, next_rec1, chk1);
        }

        CHECK(s0.current_frame() == kTotalFrames);
        CHECK(s1.current_frame() == kTotalFrames);
        CHECK(next_rec0 == kTotalFrames);
        CHECK(next_rec1 == kTotalFrames);
        CHECK(!s0.desync_info().detected);
        CHECK(!s1.desync_info().detected);

        // Verify exact delay-shifted frame placements:
        // - Frame 15 submitted with new delay=4 -> kBtnX landed at frame 19 (15 + 4), NOT frame 16!
        CHECK(unpack_smash4_blob(exec0[19][0]).buttons == kBtnX);
        CHECK(unpack_smash4_blob(exec0[16][0]).buttons != kBtnX);
        // - Frame 80 submitted with new delay=6 -> kBtnY landed at frame 86 (80 + 6)!
        CHECK(unpack_smash4_blob(exec0[86][0]).buttons == kBtnY);

        // Replay byte-exactness: EVERY frame [0..kTotalFrames-1] has bit-identical confirmed inputs & hash!
        for (int f = 0; f < kTotalFrames; ++f) {
            CHECK(chk0[static_cast<size_t>(f)] == chk1[static_cast<size_t>(f)]);
            CHECK(exec0[static_cast<size_t>(f)][0].equals(exec1[static_cast<size_t>(f)][0], kSmash4InputSize));
            CHECK(exec0[static_cast<size_t>(f)][1].equals(exec1[static_cast<size_t>(f)][1], kSmash4InputSize));
            CHECK(replay0[static_cast<size_t>(f)].slots[0].equals(replay1[static_cast<size_t>(f)].slots[0], kSmash4InputSize));
            CHECK(replay0[static_cast<size_t>(f)].slots[1].equals(replay1[static_cast<size_t>(f)].slots[1], kSmash4InputSize));
            CHECK(replay0[static_cast<size_t>(f)].slots[0].equals(exec0[static_cast<size_t>(f)][0], kSmash4InputSize));
            CHECK(replay0[static_cast<size_t>(f)].slots[1].equals(exec0[static_cast<size_t>(f)][1], kSmash4InputSize));
        }
    }

    // Part B: 4P Room FFA/Teams live delay switching across multiple peers simultaneously
    //         (P0 increases 1->4, P2 decreases 3->0, P3 jumps 2->5->1) -> 0 desyncs & bit-exact!
    {
        constexpr int kPlayers = 4;
        constexpr int kTotalFrames = 96;
        std::array<std::unique_ptr<RollbackSession>, kPlayers> sessions;
        const int init_delays[kPlayers] = { 1, 2, 3, 2 };
        for (int p = 0; p < kPlayers; ++p) {
            SessionConfig cfg{};
            cfg.session_id = 0x77220004u;
            cfg.local_slot = p;
            cfg.num_players = kPlayers;
            cfg.local_delay = init_delays[p];
            cfg.max_rollback = 8;
            cfg.input_size = kSmash4InputSize;
            cfg.classifier = &smash4_hpad_classifier();
            cfg.enable_early_inputs = true;
            cfg.enable_early_piggyback = true;
            cfg.enable_time_sync = true;
            sessions[static_cast<size_t>(p)] = std::make_unique<RollbackSession>(cfg);
        }

        std::array<std::vector<uint64_t>, kPlayers> hashes;
        for (int p = 0; p < kPlayers; ++p) hashes[static_cast<size_t>(p)].assign(kTotalFrames, 0ull);

        std::array<FixedDatagram, 64> out{};
        uint64_t now_us = 2'000'000ull;
        for (int tick = 0; tick < kTotalFrames + 30; ++tick) {
            now_us += 16683ull;
            if (sessions[0]->current_frame() == 16) CHECK(sessions[0]->set_local_delay(4));
            if (sessions[2]->current_frame() == 20) CHECK(sessions[2]->set_local_delay(0));
            if (sessions[3]->current_frame() == 28) CHECK(sessions[3]->set_local_delay(5));
            if (sessions[3]->current_frame() == 50) CHECK(sessions[3]->set_local_delay(1));

            for (int p = 0; p < kPlayers; ++p) {
                const int32_t cf = sessions[static_cast<size_t>(p)]->current_frame();
                if (cf < kTotalFrames) {
                    const uint16_t btns = static_cast<uint16_t>(((cf + p) % 6 == 0) ? (kBtnA << (p % 4)) : 0u);
                    CHECK(sessions[static_cast<size_t>(p)]->submit_local_input(
                        make_pad_blob(btns, static_cast<int8_t>((cf + p * 7) % 40), 0), now_us));
                }
            }

            for (int src = 0; src < kPlayers; ++src) {
                const size_t n = sessions[static_cast<size_t>(src)]->poll_outgoing(out);
                for (size_t i = 0; i < n; ++i) {
                    const int dst = out[i].target_slot;
                    if (dst < 0) {
                        for (int q = 0; q < kPlayers; ++q) {
                            if (q == src) continue;
                            (void)sessions[static_cast<size_t>(q)]->on_packet_received(out[i].span(), now_us + 6000ull, src);
                        }
                    } else if (dst >= 0 && dst < kPlayers && dst != src) {
                        (void)sessions[static_cast<size_t>(dst)]->on_packet_received(out[i].span(), now_us + 6000ull, src);
                    }
                }
            }

            for (int p = 0; p < kPlayers; ++p) {
                const bool allow_adv = (sessions[static_cast<size_t>(p)]->current_frame() < kTotalFrames);
                const StepPlan plan = sessions[static_cast<size_t>(p)]->plan_step(now_us, allow_adv);
                for (int i = 0; i < plan.step_count; ++i) {
                    const auto& step = plan.steps[static_cast<size_t>(i)];
                    if (step.frame >= 0 && step.frame < kTotalFrames) {
                        hashes[static_cast<size_t>(p)][static_cast<size_t>(step.frame)] =
                            hash_frame(step.frame, step.slots, kPlayers);
                    }
                }
                const int32_t cf = sessions[static_cast<size_t>(p)]->confirmed_frame();
                if (cf >= 0 && cf < kTotalFrames && (cf % 12 == 0)) {
                    const uint64_t h = hashes[static_cast<size_t>(p)][static_cast<size_t>(cf)];
                    sessions[static_cast<size_t>(p)]->record_confirmed_checksum(cf, h, static_cast<uint32_t>(h));
                }
            }
        }

        for (int p = 0; p < kPlayers; ++p) {
            CHECK(sessions[static_cast<size_t>(p)]->current_frame() == kTotalFrames);
            CHECK(!sessions[static_cast<size_t>(p)]->desync_info().detected);
        }
        for (int f = 0; f < kTotalFrames; ++f) {
            const uint64_t ref_h = hashes[0][static_cast<size_t>(f)];
            for (int p = 1; p < kPlayers; ++p) {
                CHECK(hashes[static_cast<size_t>(p)][static_cast<size_t>(f)] == ref_h);
            }
        }
    }

    std::printf("[PASS] test_mid_game_live_delay_switching_2p_and_4p\n");
}

void test_paced_asymmetric_live_delay_switch_and_hitch_recovery() {
    auto make_pad = [](int32_t f, int slot) -> InputBlob {
        InputBlob b{};
        b.data[0] = static_cast<uint8_t>((f + slot * 17) & 0xFF);
        b.data[1] = static_cast<uint8_t>(((f >> 2) ^ (slot * 53)) & 0xFF);
        b.data[2] = 0x80u;
        b.data[3] = 0x80u;
        return b;
    };

    // Real-time paced 2P match under 60ms RTT + 8ms jitter + 2% loss where P0 switches
    // local_delay 2 -> 3 at frame 240 and P1 suffers a 60ms (~3.6f) local frame hitch at frame 250.
    // Crediting discrete catch-up frames into advantage prevents stale EMA from repeatedly
    // re-arming catch-up hops while keeping 0 desyncs and clean steady-state convergence.
    {
        constexpr uint64_t kBaseUs = 16683ull;
        std::array<RollbackSession, 2> sess;
        for (int i = 0; i < 2; ++i) {
            SessionConfig sc{};
            sc.session_id = 0x42200010u;
            sc.num_players = 2;
            sc.local_slot = i;
            sc.local_delay = 2;
            sc.max_rollback = 8;
            sc.input_size = 8;
            sc.enable_time_sync = true;
            sc.enable_peer_follow = true;
            sc.disconnect_timeout_us = 10'000'000ull;
            sess[static_cast<size_t>(i)].reset(sc);
        }

        struct Pkt {
            uint64_t at;
            int from;
            int to;
            uint16_t len;
            std::array<uint8_t, kMaxDatagramBytes> data{};
        };
        std::vector<Pkt> q;
        uint64_t rng = 0x0332B2C1ull;
        auto next_rand = [&]() -> uint64_t {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            return rng;
        };
        auto flush = [&](int src, uint64_t now) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                if ((next_rand() % 100u) < 2u) return; // 2% packet loss
                const uint64_t jitter = next_rand() % 8'000ull;
                Pkt p{};
                p.at = now + 30'000ull + jitter; // ~60-68ms RTT
                p.from = src;
                p.to = dst;
                p.len = static_cast<uint16_t>(len);
                std::memcpy(p.data.data(), data, len);
                q.push_back(p);
            });
        };
        auto deliver = [&](int dst, uint64_t now) {
            size_t wr = 0u;
            for (size_t i = 0u; i < q.size(); ++i) {
                if (q[i].to == dst && q[i].at <= now) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(q[i].data.data(), q[i].len), now, q[i].from);
                } else {
                    if (wr != i) q[wr] = q[i];
                    ++wr;
                }
            }
            q.resize(wr);
        };

        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush(i, t);
            }
        }

        uint64_t next_due[2] = {500'000ull, 500'000ull};
        bool switched_delay = false;
        bool injected_hitch = false;
        uint64_t discrete_p0 = 0u;
        uint64_t discrete_p1 = 0u;
        bool verified_credit_jump = false;
        float max_late_abs_adv = 0.0f;

        for (uint64_t now = 500'000ull; now <= 13'000'000ull; now += 1'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush(i, now);
                if (now >= next_due[i]) {
                    auto& s = sess[static_cast<size_t>(i)];
                    const int32_t cf = s.current_frame();
                    if (i == 0 && !switched_delay && cf >= 240) {
                        switched_delay = true;
                        CHECK(s.set_local_delay(3));
                    }
                    s.submit_local_input(make_pad(cf, i), now);
                    flush(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush(i, now);
                    if (!plan.stalled && !plan.need_rollback) {
                        s.note_local_frame_timing(false, now);
                    }
                    if (cf >= 480) {
                        const auto st = s.stats();
                        max_late_abs_adv = std::max(max_late_abs_adv, std::abs(st.frames_ahead));
                    }
                    if (plan.stalled) {
                        next_due[i] = now + 2'000ull;
                    } else if (i == 1 && !injected_hitch && cf >= 250) {
                        injected_hitch = true;
                        next_due[i] = now + 60'000ull; // 60ms (~3.6f) local frame hitch
                    } else {
                        const int hard_stall = s.recommended_hard_sync_stall_frames();
                        const float ahead_before = s.frames_ahead();
                        const bool disc = (hard_stall <= 0) && s.consume_discrete_catchup_frame();
                        if (disc) {
                            const float ahead_after = s.frames_ahead();
                            if (ahead_after >= ahead_before + 0.5f) {
                                verified_credit_jump = true;
                            }
                            if (i == 0) ++discrete_p0;
                            else ++discrete_p1;
                        }
                        if (hard_stall > 0) {
                            next_due[i] = now + kBaseUs * static_cast<uint64_t>(1 + hard_stall);
                        } else if (disc) {
                            next_due[i] = now;
                        } else {
                            next_due[i] = now + static_cast<uint64_t>(
                                std::max<int64_t>(1000ll, static_cast<int64_t>(kBaseUs) + s.recommended_pace_delta_us()));
                        }
                    }
                }
            }
        }

        std::printf("  [gateb2-asym-delay-hitch] p0_f=%d p1_f=%d disc0=%llu disc1=%llu creditJump=%d maxLateAbsAdv=%.2f\n",
                    sess[0].current_frame(), sess[1].current_frame(),
                    static_cast<unsigned long long>(discrete_p0),
                    static_cast<unsigned long long>(discrete_p1),
                    verified_credit_jump ? 1 : 0,
                    max_late_abs_adv);
        CHECK(switched_delay && injected_hitch);
        CHECK(!sess[0].desync_info().detected && !sess[1].desync_info().detected);
        CHECK(sess[0].current_frame() >= 600 && sess[1].current_frame() >= 600);
        CHECK(discrete_p0 == 0u);
        CHECK(discrete_p1 >= 1u && discrete_p1 <= 4u);
        CHECK(verified_credit_jump);
        CHECK(max_late_abs_adv < 2.5f);
    }

    std::printf("[PASS] test_paced_asymmetric_live_delay_switch_and_hitch_recovery\n");
}

} // namespace


void test_v0331_nat_p1_cgnat_qos_and_warm_standby() {
    auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
        return static_cast<uint32_t>(a) |
               (static_cast<uint32_t>(b) << 8u) |
               (static_cast<uint32_t>(c) << 16u) |
               (static_cast<uint32_t>(d) << 24u);
    };
    // 1. Cold-NAT attempt #0 loss MUST NOT downgrade modern peers to legacy shared connect_token:
    //    attempts 0..3 all carry the unique per-slot peer_connect_token, while legacy compat probes
    //    only begin at attempt >= 4 (attempt 7, 11, ...).
    {
        const uint64_t tok01 = derive_peer_connect_token(
            0x03310001u, 0x1111222233334444ull,
            0u, ipv4_be(192, 0, 2, 10), 40000u,
            1u, ipv4_be(198, 51, 100, 10), 40001u);
        RelayConfig cfg{};
        cfg.bind_host = "127.0.0.1";
        cfg.match_id = 0x03310001u;
        cfg.connect_token = 0x1111222233334444ull;
        cfg.local_slot = 0;
        cfg.num_players = 3;
        cfg.policy = RelayPolicy::kDirectOnly;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        cfg.enable_low_ttl_opener = false;
        cfg.enable_low_port_punch = false;
        cfg.enable_port_stride_prediction = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.10", 40001u, "", 0u, "", 0u});
        cfg.peers.push_back(RelayPeerTarget{2, "203.0.113.10", 40002u, "", 0u, "", 0u});
        cfg.peer_connect_tokens[1] = tok01;

        std::vector<uint64_t> sent_tokens_slot1;
        std::vector<std::pair<uint32_t, uint16_t>> sent_dsts_slot1;
        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t dst_port, const uint8_t* data, size_t len) {
            RelayPacket pkt{};
            if (decode_relay_packet(data, len, pkt) && pkt.type == RelayMsgType::kPunch && pkt.dst_slot == 1u) {
                sent_tokens_slot1.push_back(pkt.token);
                sent_dsts_slot1.push_back({dst_ip, dst_port});
            }
        });
        const uint64_t t0 = rc.opened_at_us();
        for (int i = 0; i < 8; ++i) {
            rc.poll_once(t0 + static_cast<uint64_t>(i) * 100'000ull);
        }
        CHECK(sent_tokens_slot1.size() >= 8u);
        // Attempts 0, 1, 2, 3 MUST all use unique per-slot token (no premature attempt-1 downgrade!).
        CHECK(sent_tokens_slot1[0] == tok01);
        CHECK(sent_tokens_slot1[1] == tok01);
        CHECK(sent_tokens_slot1[2] == tok01);
        CHECK(sent_tokens_slot1[3] == tok01);
        // Attempt 7 (total_punch_attempts >= 4 && % 4 == 3) emits legacy compat probe cleanly.
        CHECK(sent_tokens_slot1[7] == cfg.connect_token);

        // 2. Multi-IP CGNAT learned-address re-punch convergence (#109):
        //    Slot 1 sends kPunch from rotated CGNAT IP 198.51.100.88:51234 (initial reciprocal punch
        //    dropped -> direct_ready still false). Next punch tick MUST target 198.51.100.88:51234!
        sent_dsts_slot1.clear();
        RelayPacket cgnat_punch{};
        cgnat_punch.type = RelayMsgType::kPunch;
        cgnat_punch.match_id = cfg.match_id;
        cgnat_punch.token = tok01;
        cgnat_punch.slot = 1u;
        cgnat_punch.dst_slot = 0u;
        cgnat_punch.attempt = 1u;
        std::vector<uint8_t> wire;
        CHECK(encode_relay_packet(cgnat_punch, wire));
        const uint32_t cgnat_ip = ipv4_be(198, 51, 100, 88);
        rc.inject_inbound_v4_for_test(wire.data(), wire.size(), cgnat_ip, 51234u, t0 + 900'000ull);
        CHECK(rc.stats().cgnat_ip_change_accepts == 1u);
        sent_dsts_slot1.clear();
        rc.poll_once(t0 + 1'000'000ull);
        bool punched_learned = false;
        for (const auto& dst : sent_dsts_slot1) {
            if (dst.first == cgnat_ip && dst.second == 51234u) punched_learned = true;
        }
        CHECK(punched_learned);
        rc.close();
    }

    // 3. IPv6 same-/64 RFC 4941 temporary address acceptance + IPv6 MatchQoS tracking +
    //    kPathProbe / kKeepalive CSS idle QoS preservation (>700ms MUST NOT falsely unmark QoS!).
    {
        const uint64_t tok01 = derive_peer_connect_token(
            0x03310002u, 0x5555666677778888ull,
            0u, 0u, 0u, 1u, 0u, 0u);
        RelayConfig cfg{};
        cfg.bind_host = "0.0.0.0";
        cfg.bind_host6 = "::";
        cfg.relay_host = "198.51.100.10";
        cfg.relay_port = 43200u;
        cfg.backup_relays.push_back(RelayRegionEndpoint{"us-east", "198.51.100.11", 43200u, true});
        cfg.match_id = 0x03310002u;
        cfg.relay_token = 0xAAAABBBBCCCCDDDDull;
        cfg.connect_token = 0x5555666677778888ull;
        cfg.local_slot = 0;
        cfg.num_players = 3;
        cfg.policy = RelayPolicy::kAuto;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = true;
        cfg.enable_low_ttl_opener = false;
        cfg.peers.push_back(RelayPeerTarget{1, "198.51.100.55", 45001u, "", 0u, "2001:db8:cafe:1::1111", 45001u});
        cfg.peers.push_back(RelayPeerTarget{2, "203.0.113.55", 45002u, "", 0u, "2001:db8:cafe:2::2222", 45002u});
        cfg.peer_connect_tokens[1] = tok01;

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        // Primary relay + standby relay + 2 v4 peers + 2 v6 peers = 6 tracked QoS destinations!
        CHECK(rc.qos_tracked_dest_count() >= 4u);
        CHECK(rc.qos_is_active());

        const uint64_t t0 = rc.opened_at_us();
        // Inject IPv6 kPunchAck from a DIFFERENT lower 64-bit IID in the SAME global /64
        // (2001:db8:cafe:1::9999 instead of ::1111) with unique tok01 -> ACCEPTED & tracked by MatchQoS!
        const uint8_t v6_same64[16] = {
            0x20, 0x01, 0x0d, 0xb8, 0xca, 0xfe, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x99, 0x99
        };
        const uint8_t v6_diff64[16] = {
            0x20, 0x01, 0x0d, 0xb8, 0xca, 0xfe, 0x00, 0x99,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x99, 0x99
        };
        const uint32_t tracked_before = rc.qos_tracked_dest_count();
        {
            RelayPacket bad_v6{};
            bad_v6.type = RelayMsgType::kPunchAck;
            bad_v6.match_id = cfg.match_id;
            bad_v6.token = tok01;
            bad_v6.slot = 1u;
            bad_v6.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(bad_v6, wire));
            // Different /64 MUST be rejected.
            rc.inject_inbound_v6_for_test(wire.data(), wire.size(), v6_diff64, 45001u, t0 + 10'000ull);
            CHECK(rc.stats().dropped_invalid == 1u);
            // Same /64 with unique token MUST be accepted and tracked in MatchQoS!
            rc.inject_inbound_v6_for_test(wire.data(), wire.size(), v6_same64, 45001u, t0 + 20'000ull);
            CHECK(rc.stats().dropped_invalid == 1u);
            if (rc.external_bound_port6() != 0u) {
                CHECK(rc.qos_tracked_dest_count() == tracked_before + 1u);
            }
        }

        // Also connect slot 1 on IPv4 and run >700ms of CSS idle with periodic kPathProbe + kKeepalive:
        // MatchQoS MUST stay ACTIVE (not falsely downgraded during CSS!).
        {
            RelayPacket ack4{};
            ack4.type = RelayMsgType::kPunchAck;
            ack4.match_id = cfg.match_id;
            ack4.token = tok01;
            ack4.slot = 1u;
            ack4.dst_slot = 0u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ack4, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 55), 45001u, t0 + 30'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        }
        for (int step = 1; step <= 8; ++step) {
            const uint64_t ts = t0 + static_cast<uint64_t>(step) * 100'000ull;
            rc.poll_once(ts); // emits kKeepalive / kPathProbe with explicit ts
            RelayPacket ka{};
            ka.type = RelayMsgType::kKeepalive;
            ka.match_id = cfg.match_id;
            ka.token = tok01;
            ka.slot = 1u;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(ka, wire));
            rc.inject_inbound_v4_for_test(wire.data(), wire.size(), ipv4_be(198, 51, 100, 55), 45001u, ts + 5'000ull);
        }
        CHECK(rc.qos_is_active());

        // Explicit downgrade_qos() disables QoS cleanly, and double close() is 100% idempotent (0 leaks).
        rc.downgrade_qos();
        CHECK(!rc.qos_is_active());
        rc.close();
        rc.close();
    }

    // 4. Warm Standby failover + kRelayRegisterAck(status != 0) anti-DoS & anti-ping-pong guards:
    //    (a) Unsolicited (no recent register TX) and stale (>5s) rejections are ignored;
    //    (b) Spoofed/stale status!=0 against an ALREADY-registered live relay is ignored;
    //    (c) Genuine pending primary rejection immediately promotes a pre-warmed standby in 0 RTT;
    //    (d) Dual rejection (primary + backup both returning status!=0) fails over at most once
    //        with ZERO immediate UDP register/reject ping-pong storm!
    {
        auto make_rej_wire = [](uint32_t match_id, uint64_t tok, uint8_t status) {
            RelayPacket rej{};
            rej.type = RelayMsgType::kRelayRegisterAck;
            rej.match_id = match_id;
            rej.token = tok;
            rej.slot = 0u;
            rej.status = status;
            std::vector<uint8_t> wire;
            CHECK(encode_relay_packet(rej, wire));
            return wire;
        };

        // 4a. Unsolicited & mid-match spoofed rejection against a live registered relay MUST be ignored.
        {
            RelayConfig cfg{};
            cfg.bind_host = "127.0.0.1";
            cfg.relay_host = "198.51.100.10";
            cfg.relay_port = 43200u;
            cfg.relay_region = "us-east";
            cfg.backup_relays.push_back(RelayRegionEndpoint{"us-east", "198.51.100.11", 43200u, true});
            cfg.match_id = 0x03310003u;
            cfg.relay_token = 0x9999888877776666ull;
            cfg.connect_token = 0x123456789ABCDEF0ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kRelayOnly;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.peers.push_back(RelayPeerTarget{1, "", 0u, "", 0u, "", 0u});

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            const uint64_t t0 = rc.opened_at_us();
            const auto rej_wire = make_rej_wire(cfg.match_id, cfg.relay_token, 2u);

            // Before any kRelayRegister has been sent (last_reg_tx_us == 0): MUST be ignored.
            rc.inject_inbound_v4_for_test(rej_wire.data(), rej_wire.size(), ipv4_be(198, 51, 100, 10), 43200u, t0 + 5'000ull);
            CHECK(rc.active_relay_index() == 0u);
            CHECK(rc.stats().relay_failovers == 0u);

            // Send initial kRelayRegister, then check stale (>5s) rejection is also ignored.
            rc.poll_once(t0 + 10'000ull);
            rc.inject_inbound_v4_for_test(rej_wire.data(), rej_wire.size(), ipv4_be(198, 51, 100, 10), 43200u, t0 + 6'000'000ull);
            CHECK(rc.active_relay_index() == 0u);
            CHECK(rc.stats().relay_failovers == 0u);

            // Register primary relay[0] cleanly, then inject spoofed/stale status=2 rejection:
            // MUST NOT drop relay_registered or trigger failover!
            RelayPacket ack0{};
            ack0.type = RelayMsgType::kRelayRegisterAck;
            ack0.match_id = cfg.match_id;
            ack0.token = cfg.relay_token;
            ack0.slot = 0u;
            ack0.status = 0u;
            std::vector<uint8_t> ack0_wire;
            CHECK(encode_relay_packet(ack0, ack0_wire));
            rc.inject_inbound_v4_for_test(ack0_wire.data(), ack0_wire.size(), ipv4_be(198, 51, 100, 10), 43200u, t0 + 15'000ull);
            CHECK(rc.relay_registered());
            CHECK(rc.active_relay_index() == 0u);

            rc.inject_inbound_v4_for_test(rej_wire.data(), rej_wire.size(), ipv4_be(198, 51, 100, 10), 43200u, t0 + 25'000ull);
            CHECK(rc.relay_registered());
            CHECK(rc.active_relay_index() == 0u);
            CHECK(rc.stats().relay_failovers == 0u);
            rc.close();
        }

        // 4b. Genuine pending primary rejection immediately promotes pre-warmed standby in 0 RTT.
        {
            RelayConfig cfg{};
            cfg.bind_host = "127.0.0.1";
            cfg.relay_host = "198.51.100.10";
            cfg.relay_port = 43200u;
            cfg.relay_region = "us-east";
            cfg.backup_relays.push_back(RelayRegionEndpoint{"us-east", "198.51.100.11", 43200u, true});
            cfg.match_id = 0x03310004u;
            cfg.relay_token = 0x9999888877776666ull;
            cfg.connect_token = 0x123456789ABCDEF0ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kRelayOnly;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.peers.push_back(RelayPeerTarget{1, "", 0u, "", 0u, "", 0u});

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            const uint64_t t0 = rc.opened_at_us();
            CHECK(rc.active_relay_index() == 0u);
            rc.poll_once(t0 + 5'000ull); // sends kRelayRegister to primary relay[0]

            // Pre-warm standby relay[1] with status=0 ack.
            RelayPacket ack1{};
            ack1.type = RelayMsgType::kRelayRegisterAck;
            ack1.match_id = cfg.match_id;
            ack1.token = cfg.relay_token;
            ack1.slot = 0u;
            ack1.status = 0u;
            std::vector<uint8_t> ack1_wire;
            CHECK(encode_relay_packet(ack1, ack1_wire));
            rc.inject_inbound_v4_for_test(ack1_wire.data(), ack1_wire.size(), ipv4_be(198, 51, 100, 11), 43200u, t0 + 15'000ull);

            // Primary relay[0] rejects pending registration within 5s -> instant 0-RTT switch to relay[1].
            const auto rej_wire = make_rej_wire(cfg.match_id, cfg.relay_token, 2u);
            rc.inject_inbound_v4_for_test(rej_wire.data(), rej_wire.size(), ipv4_be(198, 51, 100, 10), 43200u, t0 + 25'000ull);
            CHECK(rc.active_relay_index() == 1u);
            CHECK(rc.relay_registered());
            CHECK(rc.stats().relay_failovers == 1u);
            rc.close();
        }

        // 4c. Dual rejection (both primary and backup return status!=0) fails over at most once
        //     with ZERO immediate UDP register/reject ping-pong storm.
        {
            auto bind_loopback_udp = [](uint16_t& out_port) -> udp::UdpSock {
                udp::ensure_wsa();
                udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (s == udp::kBadSock) return udp::kBadSock;
                udp::set_nonblocking(s);
                sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                a.sin_port = 0;
                if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
                    udp::close_sock(s);
                    return udp::kBadSock;
                }
                udp::SockLen al = sizeof(a);
                if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &al) != 0) {
                    udp::close_sock(s);
                    return udp::kBadSock;
                }
                out_port = ntohs(a.sin_port);
                return s;
            };
            auto drain_count = [](udp::UdpSock s) -> int {
                int count = 0;
                uint8_t buf[256]{};
                sockaddr_in from{};
                udp::SockLen fl = sizeof(from);
                while (::recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                  reinterpret_cast<sockaddr*>(&from), &fl) > 0) {
                    ++count;
                    fl = sizeof(from);
                }
                return count;
            };

            uint16_t port0 = 0u, port1 = 0u;
            udp::UdpSock sock0 = bind_loopback_udp(port0);
            udp::UdpSock sock1 = bind_loopback_udp(port1);
            CHECK(sock0 != udp::kBadSock && sock1 != udp::kBadSock);

            RelayConfig cfg{};
            cfg.bind_host = "127.0.0.1";
            cfg.relay_host = "127.0.0.1";
            cfg.relay_port = port0;
            cfg.relay_region = "us-east";
            cfg.backup_relays.push_back(RelayRegionEndpoint{"us-east", "127.0.0.1", port1, true});
            cfg.match_id = 0x03310005u;
            cfg.relay_token = 0x5555666677778888ull;
            cfg.connect_token = 0x123456789ABCDEF0ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kRelayOnly;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.peers.push_back(RelayPeerTarget{1, "", 0u, "", 0u, "", 0u});

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            const uint64_t t0 = rc.opened_at_us();
            rc.poll_once(t0 + 5'000ull); // registers with primary sock0
            CHECK(drain_count(sock0) >= 1);
            (void)drain_count(sock1);

            const auto rej_wire = make_rej_wire(cfg.match_id, cfg.relay_token, 3u);
            // Primary rejects -> fails over ONCE to non-dead backup sock1 and sends 1 register to sock1.
            rc.inject_inbound_v4_for_test(rej_wire.data(), rej_wire.size(), ipv4_be(127, 0, 0, 1), port0, t0 + 15'000ull);
            CHECK(rc.active_relay_index() == 1u);
            CHECK(rc.stats().relay_failovers == 1u);
            CHECK(drain_count(sock1) >= 1);
            (void)drain_count(sock0);

            // Backup also rejects (repeatedly!) -> MUST NOT ping-pong back to sock0 or spin relay_failovers!
            for (int i = 0; i < 10; ++i) {
                rc.inject_inbound_v4_for_test(
                    rej_wire.data(), rej_wire.size(), ipv4_be(127, 0, 0, 1), port1,
                    t0 + 25'000ull + static_cast<uint64_t>(i) * 1'000ull);
            }
            CHECK(rc.active_relay_index() == 1u);
            CHECK(rc.stats().relay_failovers == 1u);
            CHECK(drain_count(sock0) == 0);
            CHECK(drain_count(sock1) == 0);

            rc.close();
            udp::close_sock(sock0);
            udp::close_sock(sock1);
        }
    }

    std::printf("[PASS] test_v0331_nat_p1_cgnat_qos_and_warm_standby\n");
}

void test_v0332_wall_pressure_escape_and_catchup_window() {
    auto make_pad = [](int32_t f, int slot) -> InputBlob {
        InputBlob b{};
        b.data[0] = static_cast<uint8_t>((f * 5 + slot * 13) & 0xFF);
        b.data[1] = static_cast<uint8_t>(((f >> 1) ^ (slot * 29)) & 0xFF);
        return b;
    };

    // Part A: Sustained rollback-wall pressure escape valve (report #440/#441/#442 regression).
    // 2P match (40ms RTT, delay=1, max_rollback=8) where P1 suffers a 95ms (~5.7f) OS hitch at
    // frame 160 and is locked to 59.94 Hz (e.g. VSync=1, cannot run >60 FPS discrete catch-up).
    // P0 MUST engage the gentle wall-guard ramp (> +83 us/f and strictly <= +250 us/f = -1.5%,
    // keeping speed >= 0.985x so zero audio slow-pace pitch drop, zero reprime clicks, and zero
    // peer_follow frames), shedding its dangerous +4.0f wall lead quickly so subsequent 25ms
    // jitter causes 0 stalls!
    {
        constexpr uint64_t kBaseUs = 16683ull;
        std::array<RollbackSession, 2> sess;
        for (int i = 0; i < 2; ++i) {
            SessionConfig sc{};
            sc.session_id = 0x03330001u;
            sc.num_players = 2;
            sc.local_slot = i;
            sc.local_delay = 1;
            sc.max_rollback = 8;
            sc.input_size = 8;
            sc.enable_time_sync = true;
            sc.enable_peer_follow = true;
            sc.disconnect_timeout_us = 10'000'000ull;
            sess[static_cast<size_t>(i)].reset(sc);
        }

        struct Pkt {
            uint64_t at;
            int from;
            int to;
            uint16_t len;
            std::array<uint8_t, kMaxDatagramBytes> data{};
        };
        std::vector<Pkt> q;
        uint32_t rng = 0x3320BEEFu;
        auto next_u32 = [&]() {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };
        auto flush = [&](int src, uint64_t now) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                uint64_t ow = 20'000ull; // 40ms RTT
                // Inject 25ms jitter after t=6.5s (3.5s after P1's hitch) to test stall wall margin!
                if (now >= 6'500'000ull && now <= 9'500'000ull) {
                    ow += (next_u32() % 25'000ull);
                }
                Pkt p{};
                p.at = now + ow;
                p.from = src;
                p.to = dst;
                p.len = static_cast<uint16_t>(len);
                std::memcpy(p.data.data(), data, len);
                q.push_back(p);
            });
        };
        auto deliver = [&](int dst, uint64_t now) {
            size_t wr = 0u;
            for (size_t i = 0u; i < q.size(); ++i) {
                if (q[i].to == dst && q[i].at <= now) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(q[i].data.data(), q[i].len), now, q[i].from);
                } else {
                    if (wr != i) q[wr] = q[i];
                    ++wr;
                }
            }
            q.resize(wr);
        };

        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush(i, t);
            }
        }

        uint64_t next_due[2] = {500'000ull, 500'000ull};
        bool injected_hitch = false;
        int32_t max_p0_delta = 0;
        uint64_t p0_stalls_during_jitter = 0u;
        float p0_ahead_at_6_5s = 99.0f;
        bool captured_6_5s = false;

        for (uint64_t now = 500'000ull; now <= 10'000'000ull; now += 1'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush(i, now);
                if (now >= next_due[i]) {
                    auto& s = sess[static_cast<size_t>(i)];
                    const int32_t cf = s.current_frame();
                    s.submit_local_input(make_pad(cf, i), now);
                    flush(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush(i, now);
                    if (!plan.stalled && !plan.need_rollback) {
                        s.note_local_frame_timing(false, now);
                    }
                    if (i == 0 && !captured_6_5s && now >= 7'500'000ull) {
                        captured_6_5s = true;
                        p0_ahead_at_6_5s = s.frames_ahead();
                    }
                    if (plan.stalled) {
                        if (i == 0 && now >= 6'500'000ull) ++p0_stalls_during_jitter;
                        next_due[i] = now + 2'000ull;
                    } else if (i == 1 && !injected_hitch && cf >= 160) {
                        injected_hitch = true;
                        next_due[i] = now + 95'000ull; // 95ms (~5.7f) hitch on VSync-locked P1
                    } else {
                        const int hard_stall = s.recommended_hard_sync_stall_frames();
                        const int32_t dp = s.recommended_pace_delta_us();
                        if (i == 0 && cf > 120) {
                            max_p0_delta = std::max(max_p0_delta, dp);
                        }
                        if (hard_stall > 0) {
                            next_due[i] += kBaseUs * static_cast<uint64_t>(1 + hard_stall);
                        } else if (i == 1) {
                            // Simulate VSync=1 (60 Hz floor): P1 cannot run faster than kBaseUs!
                            next_due[i] += kBaseUs;
                        } else {
                            // Cumulative sub-ms frame pacing matching real WiiuNetAdapter::PaceAndSampleSubframe
                            // (avoid discarding sub-millisecond dp into a 1ms loop quantization floor).
                            next_due[i] += static_cast<uint64_t>(std::max<int64_t>(1000ll, static_cast<int64_t>(kBaseUs) + dp));
                        }
                    }
                }
            }
        }
        std::printf("  [v0332-wall-guard] maxP0Delta=%d aheadAt7.5s=%.2f jitterStalls=%llu\n",
                    max_p0_delta, static_cast<double>(p0_ahead_at_6_5s),
                    static_cast<unsigned long long>(p0_stalls_during_jitter));
        // Gentle wall-guard MUST engage (> 83 us/f) yet stay strictly <= +250 us/f (-1.5%, zero pitch drop/reprime clicks).
        CHECK(max_p0_delta > 83);
        CHECK(max_p0_delta <= 250);
        // After P1's 95ms (~5.7f) hitch, P0 MUST shed lead down to the ~2.25f wall-guard floor
        // (vs staying saturated at 4.00f on v0.3.32) with 0 stalls under subsequent 25ms jitter.
        CHECK(p0_ahead_at_6_5s <= 2.35f);
        CHECK(p0_stalls_during_jitter == 0u);
        CHECK(!sess[0].following_peer());
        CHECK(!sess[0].desync_info().detected && !sess[1].desync_info().detected);
    }

    // Part B: consume_discrete_catchup_frame() must NOT miss its 30-frame evaluation window
    // when an exact multiple of 30 (e.g. frame 150) is skipped by a stall or prepaid re-entry.
    {
        SessionConfig sc{};
        sc.session_id = 0x03330002u;
        sc.num_players = 2;
        sc.local_slot = 0;
        sc.local_delay = 2;
        sc.max_rollback = 8;
        sc.input_size = 8;
        sc.enable_time_sync = true;
        sc.enable_peer_follow = true;
        sc.disconnect_timeout_us = 0;
        RollbackSession s(sc);

        for (int f = 0; f <= 151; ++f) {
            const uint64_t now = 1'000'000ull + static_cast<uint64_t>(f) * 16683ull;
            s.submit_local_input(make_pad(f, 0), now);
            WirePacket in{};
            in.type = PacketType::kInput;
            in.session_id = sc.session_id;
            in.sender_slot = 1;
            in.peer_behind_known = true;
            in.peer_behind = false;
            in.latest_frame = (f >= 125) ? (f + 4) : f;
            in.ack_frame = f;
            in.remote_adv_q8 = (f >= 125) ? static_cast<int16_t>(5 * 256) : 0;
            in.input_count = (f >= 125) ? 5u : 1u;
            for (int j = 0; j < static_cast<int>(in.input_count); ++j) {
                in.inputs[static_cast<size_t>(j)] = make_pad(in.latest_frame - static_cast<int>(in.input_count) + 1 + j, 1);
            }
            std::array<uint8_t, kMaxDatagramBytes> buf{};
            size_t len = 0u;
            CHECK(encode_wire_packet(in, buf, len, 8));
            s.on_packet_received(std::span<const uint8_t>(buf.data(), len), now, 1);
            (void)s.plan_step(now, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        // Notice we intentionally did NOT call consume_discrete_catchup_frame() at frame 150!
        // At frame 152 (not % 30 == 0), ahead < -2.0f MUST still arm & fire immediately.
        CHECK(s.current_frame() == 152);
        CHECK(s.frames_ahead() < -2.0f);
        CHECK(s.consume_discrete_catchup_frame());
    }

    std::printf("[PASS] test_v0332_wall_pressure_escape_and_catchup_window\n");
}

static void test_wave_e_port_block_relay_storm_split_route_and_adapter() {
    using namespace wiiunet;

    auto ipv4_be = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) -> uint32_t {
        return htonl((uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | uint32_t(d));
    };

    auto open_loopback_v4 = [](uint16_t& port_out) -> udp::UdpSock {
        udp::ensure_wsa();
        udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == udp::kBadSock) return udp::kBadSock;
        udp::set_nonblocking(s);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0u;
        if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
            udp::close_sock(s);
            return udp::kBadSock;
        }
        udp::SockLen alen = sizeof(a);
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &alen) != 0) {
            udp::close_sock(s);
            return udp::kBadSock;
        }
        port_out = ntohs(a.sin_port);
        return s;
    };

    auto open_loopback_v6 = [](uint16_t& port_out) -> udp::UdpSock {
        udp::ensure_wsa();
        udp::UdpSock s = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (s == udp::kBadSock) return udp::kBadSock;
        int one = 1;
        ::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
        udp::set_nonblocking(s);
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_addr = in6addr_loopback;
        a.sin6_port = 0u;
        if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
            udp::close_sock(s);
            return udp::kBadSock;
        }
        udp::SockLen alen = sizeof(a);
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &alen) != 0) {
            udp::close_sock(s);
            return udp::kBadSock;
        }
        port_out = ntohs(a.sin6_port);
        return s;
    };

    // 1. PortBlockOpener (#1095): aligned 1024-port block math, 8-chunk drain, TTL=3 restore, single delivery.
    {
        for (const uint16_t p : {uint16_t(35876), uint16_t(36004), uint16_t(36273), uint16_t(36803),
                                 uint16_t(36842), uint16_t(35840), uint16_t(36863)}) {
            CHECK(port_block_start(p) == 35840u);
        }
        CHECK(port_block_start(65535u) == 64512u);
        CHECK(port_block_start(80u) == 0u);

        uint16_t rx_port = 0u, tx_port = 0u;
        const udp::UdpSock rx_sock = open_loopback_v4(rx_port);
        const udp::UdpSock tx_sock = open_loopback_v4(tx_port);
        CHECK(rx_sock != udp::kBadSock && tx_sock != udp::kBadSock);

        int ttl_before = 0;
        udp::SockLen ttl_len = sizeof(ttl_before);
        CHECK(::getsockopt(tx_sock, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&ttl_before), &ttl_len) == 0);
        CHECK(ttl_before > 0);

        // Seen port is another port in the same aligned 1024-port block as rx_port.
        const uint16_t seen_port = static_cast<uint16_t>(rx_port ^ 1u);
        PortBlockOpener opener{};
        opener.reset(htonl(INADDR_LOOPBACK), seen_port, /*allow_loopback_test=*/true);
        int parts = 0;
        uint32_t total_sent = 0u;
        bool done = false;
        while (!opener.done() && parts < 32) {
            total_sent += opener.send_part(static_cast<uintptr_t>(tx_sock), done);
            ++parts;
        }
        CHECK(parts == 8);
        CHECK(done);
        CHECK(total_sent == kPortBlockSize);

        int ttl_after = 0;
        ttl_len = sizeof(ttl_after);
        CHECK(::getsockopt(tx_sock, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&ttl_after), &ttl_len) == 0);
        CHECK(ttl_after == ttl_before);

        // Exactly one 1-byte zero datagram reaches rx_port (once, not once per part).
        int hits = 0;
        for (int wait = 0; wait < 20; ++wait) {
            uint8_t buf[16]{};
            sockaddr_in from{};
            udp::SockLen fl = sizeof(from);
            const int n = static_cast<int>(::recvfrom(rx_sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                                      reinterpret_cast<sockaddr*>(&from), &fl));
            if (n > 0) {
                CHECK(n == 1 && buf[0] == 0u);
                ++hits;
            } else if (hits > 0) {
                break;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        CHECK(hits == 1);

        // Without loopback test override, LAN & loopback targets are strictly skipped (0 packets sent).
        PortBlockOpener lan_skip{};
        lan_skip.reset(ipv4_be(192, 168, 1, 50), 36000u, false);
        bool lan_done = false;
        CHECK(lan_skip.send_part(static_cast<uintptr_t>(tx_sock), lan_done) == 0u);
        CHECK(lan_done);

        udp::close_sock(rx_sock);
        udp::close_sock(tx_sock);
    }

    // 1b. RelayClient PortBlockOpener scheduling:
    //     - Normal: waits 700ms before draining, zero QoS tracked_dest inflation.
    //     - Retry (early_port_block=true): drains during open_router_lead_ms BEFORE first kPunch.
    //     - Skipped on DS-Lite and kRelayOnly; re-arms on initial kUnconnected -> kRegionalRelay fallback.
    //     - Simulated CGNAT port-block recovery: 0/3 without opener -> 3/3 with PortBlockOpener!
    {
        // Normal 700ms gate + zero QoS tracked dest inflation.
        {
            RelayConfig cfg{};
            cfg.relay_host = "198.51.100.10";
            cfg.relay_port = 43200u;
            cfg.match_id = 0xE101u;
            cfg.relay_token = 0xAA11BB22CC33DD44ull;
            cfg.connect_token = 0x1122334455667788ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kAuto;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = true;
            RelayPeerTarget peer{};
            peer.slot = 1;
            peer.external_host = "198.51.100.20";
            peer.external_port = 36004u;
            peer.lan_host = "192.168.1.20";
            peer.lan_port = 41000u;
            peer.peer_port_changed = true;
            peer.early_port_block = false;
            cfg.peers.push_back(peer);

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            const uint32_t qos_before = rc.qos_tracked_dest_count();
            const uint64_t t0 = rc.opened_at_us();

            // Before 700ms: zero port-block probes.
            for (uint64_t ms = 0u; ms < 680u; ms += 40u) {
                rc.poll_once(t0 + ms * 1000ull);
            }
            CHECK(rc.stats().port_block_packets == 0u);

            // After 700ms: drains all 1024 ports in 8 paced 128-port chunks; QoS dest count unchanged!
            for (uint64_t ms = 700u; ms <= 1200u; ms += 30u) {
                rc.poll_once(t0 + ms * 1000ull);
            }
            CHECK(rc.stats().port_block_packets == kPortBlockSize);
            CHECK(rc.stats().port_block_runs == 1u);
            CHECK(rc.qos_tracked_dest_count() == qos_before);

            // Register relay, let direct_prefer_ms (3500ms) expire -> kUnconnected -> kRegionalRelay
            // arms 1 fresh mid-match PortBlock reopen!
            RelayPacket ack{};
            ack.type = RelayMsgType::kRelayRegisterAck;
            ack.match_id = cfg.match_id;
            ack.slot = 0u;
            ack.status = 0u;
            std::vector<uint8_t> ack_wire;
            CHECK(encode_relay_packet(ack, ack_wire));
            rc.inject_inbound_v4_for_test(ack_wire.data(), ack_wire.size(), ipv4_be(198, 51, 100, 10), 43200u, t0 + 1300'000ull);
            rc.poll_once(t0 + 3600'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
            for (uint64_t ms = 4100u; ms <= 6200u; ms += 30u) {
                rc.poll_once(t0 + ms * 1000ull);
            }
            CHECK(rc.stats().port_block_runs >= 2u);
            CHECK(rc.stats().port_block_packets >= 2u * kPortBlockSize);
            CHECK(rc.qos_tracked_dest_count() == qos_before);
            rc.close();
        }

        // Retry early_port_block=true drains BEFORE first kPunch leaves.
        {
            RelayConfig cfg{};
            cfg.match_id = 0xE102u;
            cfg.connect_token = 0x2233445566778899ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kDirectOnly;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.open_router_lead_ms = 100u;
            RelayPeerTarget peer{};
            peer.slot = 1;
            peer.external_host = "198.51.100.21";
            peer.external_port = 36100u;
            peer.peer_port_changed = true;
            peer.early_port_block = true;
            cfg.peers.push_back(peer);

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            uint64_t first_pb_seen = 0u;
            uint64_t first_kpunch_seen = 0u;
            uint64_t seq = 0u;
            rc.set_v4_tx_hook_for_test([&](uint32_t, uint16_t, const uint8_t* data, size_t len) {
                ++seq;
                if (len == 1u && data[0] == 0u && first_pb_seen == 0u) first_pb_seen = seq;
                if (len >= kRelayHeaderBytes && data[5] == static_cast<uint8_t>(RelayMsgType::kPunch) &&
                    first_kpunch_seen == 0u) {
                    first_kpunch_seen = seq;
                }
            });
            const uint64_t t0 = rc.opened_at_us();
            for (uint64_t ms = 0u; ms <= 200u; ms += 12u) {
                rc.poll_once(t0 + ms * 1000ull);
            }
            CHECK(rc.stats().port_block_packets == kPortBlockSize);
            CHECK(first_pb_seen > 0u);
            CHECK(first_kpunch_seen > first_pb_seen);
            rc.close();
        }

        // Skipped on DS-Lite and kRelayOnly.
        for (int mode = 0; mode < 2; ++mode) {
            RelayConfig cfg{};
            cfg.relay_host = "198.51.100.10";
            cfg.relay_port = 43200u;
            cfg.match_id = 0xE103u + static_cast<uint32_t>(mode);
            cfg.relay_token = 0x1111222233334444ull;
            cfg.connect_token = 0x5555666677778888ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = (mode == 0) ? RelayPolicy::kAuto : RelayPolicy::kRelayOnly;
            cfg.carrier_changed_port_dslite = (mode == 0);
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            RelayPeerTarget peer{};
            peer.slot = 1;
            peer.external_host = "198.51.100.22";
            peer.external_port = 36200u;
            peer.peer_port_changed = true;
            peer.early_port_block = true;
            cfg.peers.push_back(peer);

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            const uint64_t t0 = rc.opened_at_us();
            for (uint64_t ms = 0u; ms <= 1500u; ms += 50u) {
                rc.poll_once(t0 + ms * 1000ull);
            }
            CHECK(rc.stats().port_block_packets == 0u);
            rc.close();
        }

        // Simulated CGNAT router filter: peer sends from shifted ports inside its 1024-port block
        // (0/3 without PortBlockOpener -> 3/3 with PortBlockOpener).
        const uint16_t carrier_ports[3] = {36273u, 36803u, 35973u};
        int without_opener = 0;
        int with_opener = 0;
        for (int trial = 0; trial < 3; ++trial) {
            for (int enable_pb = 0; enable_pb < 2; ++enable_pb) {
                RelayConfig cfg{};
                cfg.match_id = 0xE110u + static_cast<uint32_t>(trial * 2 + enable_pb);
                cfg.connect_token = 0xABCD0001u + static_cast<uint64_t>(trial);
                cfg.local_slot = 0;
                cfg.num_players = 2;
                cfg.policy = RelayPolicy::kDirectOnly;
                cfg.enable_upnp_natpmp = false;
                cfg.enable_qos = false;
                RelayPeerTarget peer{};
                peer.slot = 1;
                peer.external_host = "198.51.100.30";
                peer.external_port = 36004u; // server-observed port in 35840..36863
                peer.peer_port_changed = (enable_pb == 1);
                cfg.peers.push_back(peer);

                RelayClient rc;
                std::string err;
                CHECK(rc.open(cfg, err));
                std::array<bool, 65536> local_router_pinholes{};
                rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t dst_port, const uint8_t*, size_t) {
                    if (dst_ip == ipv4_be(198, 51, 100, 30)) {
                        local_router_pinholes[dst_port] = true;
                    }
                });
                const uint64_t t0 = rc.opened_at_us();
                for (uint64_t ms = 0u; ms <= 1200u; ms += 30u) {
                    rc.poll_once(t0 + ms * 1000ull);
                }
                if (local_router_pinholes[carrier_ports[trial]]) {
                    if (enable_pb == 1) ++with_opener;
                    else ++without_opener;
                }
                rc.close();
            }
        }
        CHECK(without_opener == 0);
        CHECK(with_opener == 3);
    }

    // 2. Relay control-plane storm elimination, expiry stop + update_relay_token re-arm, & blackout rereg.
    {
        // 2a. Healthy Direct P2P with registered standby relay: <= 1 kRelayRegister over 10s (no 400ms storm!).
        {
            RelayConfig cfg{};
            cfg.relay_host = "198.51.100.40";
            cfg.relay_port = 43200u;
            cfg.match_id = 0xE201u;
            cfg.relay_token = 0xAABBCCDD11223344ull;
            cfg.relay_expiry_s = 2'000'000'000u;
            cfg.connect_token = 0x5566778899AABBCCull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kAuto;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            RelayPeerTarget peer{};
            peer.slot = 1;
            peer.external_host = "198.51.100.41";
            peer.external_port = 41001u;
            cfg.peers.push_back(peer);

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            rc.set_wall_epoch_s_override_for_test(1'999'999'000u);
            const uint64_t t0 = rc.opened_at_us();
            rc.poll_once(t0 + 10'000ull); // initial kRelayRegister

            // ACK relay registration + establish healthy direct P2P with peer.
            RelayPacket ack{};
            ack.type = RelayMsgType::kRelayRegisterAck;
            ack.match_id = cfg.match_id;
            ack.slot = 0u;
            ack.status = 0u;
            std::vector<uint8_t> ack_wire;
            CHECK(encode_relay_packet(ack, ack_wire));
            rc.inject_inbound_v4_for_test(ack_wire.data(), ack_wire.size(), ipv4_be(198, 51, 100, 40), 43200u, t0 + 20'000ull);

            RelayPacket pack{};
            pack.type = RelayMsgType::kPunchAck;
            pack.match_id = cfg.match_id;
            pack.token = cfg.connect_token;
            pack.slot = 1u;
            pack.dst_slot = 0u;
            pack.attempt = 0u;
            std::vector<uint8_t> pack_wire;
            CHECK(encode_relay_packet(pack, pack_wire));
            rc.inject_inbound_v4_for_test(pack_wire.data(), pack_wire.size(), ipv4_be(198, 51, 100, 41), 41001u, t0 + 30'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);

            const uint64_t regs_after_init = rc.stats().relay_register_tx_packets;
            CHECK(regs_after_init == 1u);

            // Poll for 10 full seconds while keeping direct P2P alive via kKeepalive every 200ms:
            // standby relay MUST send ZERO extra kRelayRegister during those 10s!
            RelayPacket dka{};
            dka.type = RelayMsgType::kKeepalive;
            dka.match_id = cfg.match_id;
            dka.token = cfg.connect_token;
            dka.slot = 1u;
            std::vector<uint8_t> dka_wire;
            CHECK(encode_relay_packet(dka, dka_wire));
            for (uint64_t ms = 100u; ms <= 10'000u; ms += 100u) {
                if ((ms % 200u) == 0u) {
                    rc.inject_inbound_v4_for_test(dka_wire.data(), dka_wire.size(), ipv4_be(198, 51, 100, 41), 41001u,
                                                  t0 + ms * 1000ull);
                }
                rc.poll_once(t0 + ms * 1000ull);
            }
            CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
            CHECK(rc.stats().relay_register_tx_packets <= 1u);

            // Now simulate direct v4 blackout (> 1500ms silence) -> MUST immediately fire kRelayRegister!
            const uint64_t regs_before_blackout = rc.stats().relay_register_tx_packets;
            rc.poll_once(t0 + 12'000'000ull);
            CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
            CHECK(rc.stats().relay_register_tx_packets == regs_before_blackout + 1u);
            rc.close();
        }

        // 2b. Expired token stops retrying after expiry + update_relay_token() re-arms cleanly,
        //     and unregistered backoff is exponential (not 100ms flat forever).
        {
            RelayConfig cfg{};
            cfg.relay_host = "198.51.100.42";
            cfg.relay_port = 43200u;
            cfg.match_id = 0xE202u;
            cfg.relay_token = 0x1111111122222222ull;
            cfg.relay_expiry_s = 1'900'000'000u;
            cfg.connect_token = 0x3333333344444444ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kRelayOnly;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.peers.push_back(RelayPeerTarget{1});

            RelayClient rc;
            // Set synchronized wall clock BEFORE open() -> relative TTL = 500s (+ 30s grace = 530s monotonic).
            rc.set_wall_epoch_s_override_for_test(1'899'999'500u);
            std::string err;
            CHECK(rc.open(cfg, err));
            // Start with valid non-expired token: poll 3s without ACK -> exponential backoff sends <= 6 regs.
            const uint64_t t0 = rc.opened_at_us();
            for (uint64_t ms = 0u; ms <= 3000u; ms += 50u) {
                rc.poll_once(t0 + ms * 1000ull);
            }
            const uint64_t regs_valid = rc.stats().relay_register_tx_packets;
            CHECK(regs_valid >= 3u && regs_valid <= 7u);

            // Jumping wall clock forward mid-session MUST NOT falsely expire active monotonic TTL.
            rc.set_wall_epoch_s_override_for_test(1'900'000'100u);
            rc.poll_once(t0 + 10'000'000ull);
            const uint64_t regs_after_wall_jump = rc.stats().relay_register_tx_packets;
            CHECK(regs_after_wall_jump == regs_valid + 1u);

            // Advance monotonic clock past relative TTL (500s) + 30s grace -> ZERO further kRelayRegister retries!
            for (uint64_t sec = 531u; sec <= 545u; ++sec) {
                rc.poll_once(t0 + sec * 1'000'000ull);
            }
            CHECK(rc.stats().relay_register_tx_packets == regs_after_wall_jump);

            // update_relay_token() with fresh expiry re-arms immediately!
            CHECK(rc.update_relay_token(0x99999999AAAAAAAAull, 1'900'003'600u));
            CHECK(rc.stats().relay_register_tx_packets == regs_after_wall_jump + 1u);
            rc.close();
        }

        // 2c. P1 regression: +2h forward-skewed PC wall clock MUST NOT brick kRelayRegister!
        //     Monotonic TTL fallback (3600s + 30s grace) still registers immediately at t=0,
        //     stops retrying once monotonic TTL+grace elapses, and re-arms on update_relay_token().
        {
            RelayConfig cfg{};
            cfg.relay_host = "198.51.100.43";
            cfg.relay_port = 43200u;
            cfg.match_id = 0xE203u;
            cfg.relay_token = 0x2222222233333333ull;
            cfg.relay_expiry_s = 1'900'000'000u; // server expiry
            cfg.connect_token = 0x4444444455555555ull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kRelayOnly;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.peers.push_back(RelayPeerTarget{1});

            RelayClient rc;
            // Local PC wall clock is +2h (+7200s) fast relative to server expiry at open() time!
            rc.set_wall_epoch_s_override_for_test(1'900'007'200u);
            std::string err;
            CHECK(rc.open(cfg, err));
            const uint64_t t0 = rc.opened_at_us();
            // Must send initial kRelayRegister immediately despite +2h forward wall-clock skew.
            rc.poll_once(t0 + 10'000ull);
            CHECK(rc.stats().relay_register_tx_packets == 1u);
            // Still active at +3600s monotonic (within 3600s + 30s grace).
            rc.poll_once(t0 + 3'600'000'000ull);
            const uint64_t regs_before_mono_expiry = rc.stats().relay_register_tx_packets;
            CHECK(regs_before_mono_expiry >= 2u);
            // Once monotonic elapsed exceeds 3630s, retries MUST stop cleanly.
            for (uint64_t sec = 3631u; sec <= 3645u; ++sec) {
                rc.poll_once(t0 + sec * 1'000'000ull);
            }
            CHECK(rc.stats().relay_register_tx_packets == regs_before_mono_expiry);
            // Refreshing token even while wall clock remains +2h fast re-arms immediately.
            CHECK(rc.update_relay_token(0xABCDEF0123456789ull, 1'900'003'600u));
            CHECK(rc.stats().relay_register_tx_packets == regs_before_mono_expiry + 1u);
            rc.close();
        }
    }

    // 3. Split-route symmetric upgrade (15ms hysteresis + <= 250ms kDirectData) & Game-2 menu_load_grace.
    {
        RelayConfig cfg{};
        cfg.relay_host = "198.51.100.50";
        cfg.relay_port = 43200u;
        cfg.match_id = 0xE301u;
        cfg.relay_token = 0xDEADBEEF00000001ull;
        cfg.connect_token = 0xCAFEBABE00000002ull;
        cfg.local_slot = 0;
        cfg.num_players = 2;
        cfg.policy = RelayPolicy::kAuto;
        cfg.direct_prefer_ms = 200u;
        cfg.direct_failover_quiet_ms = 1500u;
        cfg.direct_reupgrade_cooldown_ms = 500u;
        cfg.enable_upnp_natpmp = false;
        cfg.enable_qos = false;
        RelayPeerTarget peer{};
        peer.slot = 1;
        peer.external_host = "198.51.100.51";
        peer.external_port = 41051u;
        cfg.peers.push_back(peer);

        RelayClient rc;
        std::string err;
        CHECK(rc.open(cfg, err));
        const uint64_t t0 = rc.opened_at_us();

        // Register relay and fall back to kRegionalRelay.
        RelayPacket ack{};
        ack.type = RelayMsgType::kRelayRegisterAck;
        ack.match_id = cfg.match_id;
        ack.slot = 0u;
        ack.status = 0u;
        std::vector<uint8_t> ack_wire;
        CHECK(encode_relay_packet(ack, ack_wire));
        rc.inject_inbound_v4_for_test(ack_wire.data(), ack_wire.size(), ipv4_be(198, 51, 100, 50), 43200u, t0 + 10'000ull);
        rc.poll_once(t0 + 250'000ull);
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);

        // Even if direct RTT (80ms) is > relayed e2e RTT (20ms) + 15ms hysteresis,
        // receiving fresh kDirectData (<= 250ms) triggers immediate symmetric upgrade!
        // First measure relayed e2e RTT ~20ms via S4RP pong isn't needed if direct_rtt is seeded via punch ack,
        // OR directly test with valid S4NT payload inside kDirectData (2 consecutive packets -> direct_ready + upgrade!).
        std::vector<uint8_t> s4nt_payload(24u, 0u);
        wire::write_u32_be(s4nt_payload.data(), 0x53344E54u); // "S4NT"
        s4nt_payload[4] = 1u; // version
        s4nt_payload[5] = 5u; // kPing
        s4nt_payload[6] = 1u; // sender_slot == 1
        RelayPacket dd{};
        dd.type = RelayMsgType::kDirectData;
        dd.match_id = cfg.match_id;
        dd.token = cfg.connect_token;
        dd.slot = 1u;
        dd.dst_slot = 0u;
        dd.payload = s4nt_payload;
        std::vector<uint8_t> dd_wire;
        CHECK(encode_relay_packet(dd, dd_wire));
        rc.inject_inbound_v4_for_test(dd_wire.data(), dd_wire.size(), ipv4_be(198, 51, 100, 51), 41051u, t0 + 300'000ull);
        rc.inject_inbound_v4_for_test(dd_wire.data(), dd_wire.size(), ipv4_be(198, 51, 100, 51), 41051u, t0 + 320'000ull);
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);
        CHECK(rc.peer_last_liveness_rx_us(1) == t0 + 320'000ull);

        // Menu-load grace (Game 1 -> Game 2): survives a 2.5s silence stall (> 1500ms, < 4000ms) without failover!
        rc.set_menu_load_grace(true);
        CHECK(rc.menu_load_grace());
        rc.poll_once(t0 + 2'820'000ull); // 2.5s since last_direct_rx_us
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);

        // refresh_direct_liveness_for_next_match refreshes timestamp so another 2.5s pause also survives.
        rc.refresh_direct_liveness_for_next_match(t0 + 2'820'000ull);
        rc.poll_once(t0 + 5'320'000ull); // 2.5s after refresh
        CHECK(rc.peer_route(1) == RelayRouteKind::kDirectP2P);

        // Disabling menu-load grace restores 1500ms failover immediately!
        rc.set_menu_load_grace(false);
        CHECK(!rc.menu_load_grace());
        rc.poll_once(t0 + 5'330'000ull); // 2.51s > 1.5s -> fails over cleanly to relay
        CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
        rc.close();

        // Pure helper confirms raised 15ms default hysteresis (10ms delta upgrades cleanly).
        CHECK(RelayClient::should_prefer_direct_over_relay(50'000ull, 40'000ull));
        CHECK(RelayClient::should_prefer_direct_over_relay(55'000ull, 40'000ull));
        CHECK(!RelayClient::should_prefer_direct_over_relay(56'000ull, 40'000ull));
    }

    // 4. ChosenAdapter (#1096) & single-relay dual-stack IPv6 (sockaddr_storage).
    {
        CHECK(extract_ipv4_from_cidr("192.168.1.5/24") == "192.168.1.5");
        CHECK(extract_ipv4_from_cidr("10.0.0.1/32") == "10.0.0.1");
        CHECK(extract_ipv4_from_cidr("192.168.1.5") == "192.168.1.5");
        CHECK(extract_ipv4_from_cidr("nonsense/24").empty());
        CHECK(extract_ipv4_from_cidr("192.168.1.5/99").empty());
        CHECK(extract_ipv4_from_cidr("").empty());

        const auto lb = find_network_adapter_by_ipv4("127.0.0.1");
        CHECK(lb.has_value());
        if (lb.has_value()) {
            CHECK(lb->address == "127.0.0.1");
            CHECK(lb->if_index != 0u);
            CHECK(!lb->name.empty());
            uint16_t p = 0u;
            const udp::UdpSock s = open_loopback_v4(p);
            CHECK(s != udp::kBadSock);
            CHECK(apply_chosen_adapter(static_cast<uintptr_t>(s), *lb, false));
            udp::close_sock(s);

            NatPortMapper mapper;
            mapper.set_chosen_adapter(lb);
            CHECK(mapper.chosen_adapter().has_value() && *mapper.chosen_adapter() == *lb);
            mapper.set_chosen_adapter(std::nullopt);
            CHECK(!mapper.chosen_adapter().has_value());
        }
        CHECK(!find_network_adapter_by_ipv4("203.0.113.77").has_value());
        CHECK(!find_network_adapter_by_ipv4("not-an-ip").has_value());

        // Single-relay dual-stack IPv6 backup: IPv4 primary + IPv6 loopback backup.
        uint16_t v4_rport = 0u, v6_rport = 0u;
        const udp::UdpSock v4_rsock = open_loopback_v4(v4_rport);
        const udp::UdpSock v6_rsock = open_loopback_v6(v6_rport);
        if (v4_rsock != udp::kBadSock && v6_rsock != udp::kBadSock) {
            RelayConfig cfg{};
            cfg.relay_host = "127.0.0.1";
            cfg.relay_port = v4_rport;
            cfg.relay_region = "us-east";
            cfg.backup_relays.push_back(RelayRegionEndpoint{"us-east", "::1", v6_rport, true});
            cfg.match_id = 0xE401u;
            cfg.relay_token = 0x77889900AABBCCDDull;
            cfg.connect_token = 0x11223344AABBCCDDull;
            cfg.local_slot = 0;
            cfg.num_players = 2;
            cfg.policy = RelayPolicy::kRelayOnly;
            cfg.relay_register_timeout_ms = 200u;
            cfg.enable_upnp_natpmp = false;
            cfg.enable_qos = false;
            cfg.peers.push_back(RelayPeerTarget{1});

            RelayClient rc;
            std::string err;
            CHECK(rc.open(cfg, err));
            CHECK(rc.external_bound_port6() != 0u);
            const uint64_t t0 = rc.opened_at_us();
            rc.poll_once(t0 + 5'000ull);

            // Answer ONLY on IPv6 backup socket; primary IPv4 stays silent -> fails over to IPv6 relay!
            std::vector<uint8_t> reg_buf(256u, 0u);
            sockaddr_in6 from6{};
            udp::SockLen fl6 = sizeof(from6);
            int got6 = 0;
            for (int w = 0; w < 20 && got6 <= 0; ++w) {
                got6 = static_cast<int>(::recvfrom(v6_rsock, reinterpret_cast<char*>(reg_buf.data()),
                                                   static_cast<int>(reg_buf.size()), 0,
                                                   reinterpret_cast<sockaddr*>(&from6), &fl6));
                if (got6 <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            CHECK(got6 > 0);
            RelayPacket ack6{};
            ack6.type = RelayMsgType::kRelayRegisterAck;
            ack6.match_id = cfg.match_id;
            ack6.slot = 0u;
            ack6.status = 0u;
            std::vector<uint8_t> ack6_wire;
            CHECK(encode_relay_packet(ack6, ack6_wire));
            ::sendto(v6_rsock, reinterpret_cast<const char*>(ack6_wire.data()),
                     static_cast<int>(ack6_wire.size()), 0,
                     reinterpret_cast<const sockaddr*>(&from6), fl6);

            rc.poll_once(t0 + 50'000ull);  // processes IPv6 backup ACK
            rc.poll_once(t0 + 250'000ull); // primary IPv4 register timeout -> promotes IPv6 backup!
            CHECK(rc.active_relay_index() == 1u);
            CHECK(rc.relay_registered());
            CHECK(rc.peer_route(1) == RelayRouteKind::kRegionalRelay);
            rc.close();
        }
        udp::close_sock(v4_rsock);
        udp::close_sock(v6_rsock);
    }

    std::printf("[PASS] test_wave_e_port_block_relay_storm_split_route_and_adapter\n");
}

static void test_bug465_vfx_frame_drop_persistence_debounce() {
    // Bug #465 (JAVI#794): Single-interval (~250 ms) heavy VFX / high-knockback red-spark
    // frame dips on a healthy 60 FPS PC MUST NOT flip local_behind_ or engage peer_follow,
    // while genuine sustained 45 FPS slow-PC playback still engages smoothly and recovers.
    constexpr uint64_t kBaseUs = 16683ull;
    constexpr uint64_t kVfxDip56FpsUs = 17857ull; // ~56.0 FPS (< nominal - 1.5 FPS)
    constexpr uint64_t kSlow45FpsUs = 22222ull;   // 45.0 FPS

    auto make_pad = [](int frame, int slot) {
        InputBlob b{};
        b.flags = kInputFlagConnected;
        b.data[0] = static_cast<uint8_t>((frame + slot * 17) & 0xFF);
        b.data[1] = static_cast<uint8_t>(((frame / 3) ^ (slot * 29)) & 0xFF);
        return b;
    };

    auto make_session = [](int slot, uint32_t sid) {
        SessionConfig sc{};
        sc.session_id = sid;
        sc.num_players = 2;
        sc.local_slot = slot;
        sc.local_delay = 2;
        sc.max_rollback = 8;
        sc.input_size = 8;
        sc.enable_time_sync = true;
        sc.enable_peer_follow = true;
        sc.disconnect_timeout_us = 10'000'000ull;
        return RollbackSession(sc);
    };

    struct Pkt {
        uint64_t at;
        int from;
        int to;
        uint16_t len;
        std::array<uint8_t, kMaxDatagramBytes> data{};
    };

    auto run_2p = [&](uint32_t sid,
                      uint64_t sim_end_us,
                      auto&& p1_frame_hook,
                      bool& out_p1_saw_local_behind,
                      uint64_t& out_p0_followed_frames,
                      double& out_p0_min_scale,
                      uint64_t& out_p0_steady_stalls,
                      bool& out_p0_released,
                      uint64_t steady_start_us,
                      uint64_t steady_end_us) {
        std::array<RollbackSession, 2> sess = {make_session(0, sid), make_session(1, sid)};
        std::vector<Pkt> q;
        auto flush = [&](int src, uint64_t now) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                Pkt p{};
                p.at = now + 27'000ull; // 54 ms RTT (JAVI M01/M02)
                p.from = src;
                p.to = dst;
                p.len = static_cast<uint16_t>(len);
                std::memcpy(p.data.data(), data, len);
                q.push_back(p);
            });
        };
        auto deliver = [&](int dst, uint64_t now) {
            size_t wr = 0u;
            for (size_t i = 0u; i < q.size(); ++i) {
                if (q[i].to == dst && q[i].at <= now) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(q[i].data.data(), q[i].len), now, q[i].from);
                } else {
                    if (wr != i) q[wr] = q[i];
                    ++wr;
                }
            }
            q.resize(wr);
        };

        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush(i, t);
            }
        }

        uint64_t next_due[2] = {500'000ull, 500'000ull};
        out_p1_saw_local_behind = false;
        out_p0_followed_frames = 0u;
        out_p0_min_scale = 1.0;
        out_p0_steady_stalls = 0u;

        for (uint64_t now = 500'000ull; now <= sim_end_us; now += 1'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush(i, now);
                if (now >= next_due[i]) {
                    auto& s = sess[static_cast<size_t>(i)];
                    s.submit_local_input(make_pad(s.current_frame(), i), now);
                    flush(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush(i, now);

                    if (i == 1) {
                        uint64_t step_us = kBaseUs;
                        bool own_late = false;
                        p1_frame_hook(s, now, plan, step_us, own_late);
                        if (!plan.stalled && !plan.need_rollback) {
                            s.note_local_frame_timing(own_late, now);
                        }
                        if (s.local_behind()) out_p1_saw_local_behind = true;
                        next_due[1] = plan.stalled ? (now + 2'000ull) : (now + step_us);
                    } else {
                        if (s.following_peer()) {
                            ++out_p0_followed_frames;
                            out_p0_min_scale = std::min(out_p0_min_scale, s.recommended_speed_scale());
                        }
                        if (now >= steady_start_us && now < steady_end_us && plan.stalled) {
                            ++out_p0_steady_stalls;
                        }
                        if (plan.stalled) {
                            next_due[0] = now + 2'000ull;
                        } else if (s.following_peer()) {
                            next_due[0] = now + static_cast<uint64_t>(std::llround(
                                static_cast<double>(kBaseUs) / std::clamp(s.recommended_speed_scale(), 0.50, 1.0)));
                        } else {
                            next_due[0] = now + static_cast<uint64_t>(static_cast<int64_t>(kBaseUs) + s.recommended_pace_delta_us());
                        }
                    }
                }
            }
        }
        out_p0_released = !sess[0].following_peer();
    };

    // Subtest A: 3 isolated single-interval (~250 ms, 15 frames) heavy VFX dips to 56 FPS
    // separated by 1.5 s of healthy 60 FPS -> MUST NEVER set local_behind_ or engage peer_follow.
    {
        bool p1_behind = false;
        uint64_t p0_follow = 0u;
        double p0_min_scale = 1.0;
        uint64_t p0_stalls = 0u;
        bool p0_rel = false;
        run_2p(0x46500001u, 11'000'000ull,
               [&](RollbackSession& s1, uint64_t /*now*/, const StepPlan& /*plan*/, uint64_t& step_us, bool& own_late) {
                   const int32_t f = s1.current_frame();
                   // Align each dip cleanly to one 15-frame peer-follow interval (frames [150..164], [255..269], [360..374]).
                   const bool in_dip = (f >= 150 && f < 165) || (f >= 255 && f < 270) || (f >= 360 && f < 375);
                   step_us = in_dip ? kVfxDip56FpsUs : kBaseUs;
                   own_late = in_dip;
               },
               p1_behind, p0_follow, p0_min_scale, p0_stalls, p0_rel, 0ull, 0ull);
        std::printf("  [bug465-vfx-1interval] p1Behind=%d p0Follow=%llu minScale=%.3f\n",
                    p1_behind ? 1 : 0, static_cast<unsigned long long>(p0_follow), p0_min_scale);
        CHECK(!p1_behind);
        CHECK(p0_follow == 0u);
        CHECK(p0_min_scale == 1.0);
    }

    // Subtest B: Single-interval explicit peer_behind blip (simulating unpatched peer) ->
    // receiver's 2-interval persistence debounce MUST NOT engage following_peer_, whereas
    // a sustained 4-interval explicit peer_behind window DOES engage cleanly.
    {
        bool p1_behind = false;
        uint64_t p0_follow = 0u;
        double p0_min_scale = 1.0;
        uint64_t p0_stalls = 0u;
        bool p0_rel = false;
        run_2p(0x46500002u, 7'500'000ull,
               [&](RollbackSession& s1, uint64_t /*now*/, const StepPlan& /*plan*/, uint64_t& step_us, bool& own_late) {
                   const int32_t f = s1.current_frame();
                   // Pre-build lead slightly before toggling behind for exactly 1 interval (15 frames).
                   const bool lead_in = (f >= 150 && f < 165);
                   const bool blip = (f >= 165 && f < 180);
                   s1.set_local_behind_override(blip, blip ? 48.0 : 59.94);
                   step_us = (lead_in || blip) ? 20'833ull : kBaseUs;
                   own_late = false;
               },
               p1_behind, p0_follow, p0_min_scale, p0_stalls, p0_rel, 0ull, 0ull);
        std::printf("  [bug465-rx-1interval-blip] p0Follow=%llu minScale=%.3f\n",
                    static_cast<unsigned long long>(p0_follow), p0_min_scale);
        CHECK(p0_follow == 0u);
        CHECK(p0_min_scale == 1.0);

        // Positive contrast: sustained 4-interval explicit peer_behind DOES engage following_peer_.
        uint64_t p0_follow_sustained = 0u;
        double p0_min_sustained = 1.0;
        run_2p(0x46500004u, 9'000'000ull,
               [&](RollbackSession& s1, uint64_t /*now*/, const StepPlan& /*plan*/, uint64_t& step_us, bool& own_late) {
                   const int32_t f = s1.current_frame();
                   const bool slow = (f >= 150 && f < 240);
                   s1.set_local_behind_override(slow, slow ? 48.0 : 59.94);
                   step_us = slow ? 20'833ull : kBaseUs;
                   own_late = false;
               },
               p1_behind, p0_follow_sustained, p0_min_sustained, p0_stalls, p0_rel, 0ull, 0ull);
        std::printf("  [bug465-rx-4interval-engage] p0Follow=%llu minScale=%.3f released=%d\n",
                    static_cast<unsigned long long>(p0_follow_sustained), p0_min_sustained, p0_rel ? 1 : 0);
        CHECK(p0_follow_sustained > 0u);
        CHECK(p0_min_sustained < 0.96);
        CHECK(p0_rel);
    }

    // Subtest C: Genuine sustained 45 FPS slow PC mid-match (t=3.5s..11.5s) ->
    // MUST still engage local_behind_ + peer_follow smoothly, match ~0.75x with 0 steady stalls,
    // and release cleanly once P1 recovers to 60 FPS!
    {
        bool p1_behind = false;
        uint64_t p0_follow = 0u;
        double p0_min_scale = 1.0;
        uint64_t p0_stalls = 0u;
        bool p0_rel = false;
        run_2p(0x46500003u, 17'500'000ull,
               [&](RollbackSession& /*s1*/, uint64_t now, const StepPlan& /*plan*/, uint64_t& step_us, bool& own_late) {
                   const bool slow = (now >= 3'500'000ull && now < 11'500'000ull);
                   step_us = slow ? kSlow45FpsUs : kBaseUs;
                   own_late = slow;
               },
               p1_behind, p0_follow, p0_min_scale, p0_stalls, p0_rel, 6'500'000ull, 11'500'000ull);
        std::printf("  [bug465-sustained-45fps] p1Behind=%d p0Follow=%llu minScale=%.3f steadyStalls=%llu released=%d\n",
                    p1_behind ? 1 : 0, static_cast<unsigned long long>(p0_follow),
                    p0_min_scale, static_cast<unsigned long long>(p0_stalls), p0_rel ? 1 : 0);
        CHECK(p1_behind);
        CHECK(p0_follow >= 180u);
        CHECK(p0_min_scale >= 0.62 && p0_min_scale <= 0.80);
        CHECK(p0_stalls == 0u);
        CHECK(p0_rel);
    }

    std::printf("[PASS] test_bug465_vfx_frame_drop_persistence_debounce\n");
}

static void test_fast_vs_intermittent_slow_pacing_and_deadzone() {
    // Structural regression suite for fast-vs-intermittent-slow pacing:
    // - Subtest A: Fast 60 FPS peer vs intermittently slow 51-56 FPS peers (25-35% hitched
    //   frames + periodic 250 ms lulls, 65 ms RTT, 8 ms jitter) must detect local_behind_,
    //   match smoothly with near-zero steady stalls, zero dead-zone unthrottled frames,
    //   keep mild 56 FPS slowdowns >= 0.88x (audio pitch-locked), and release cleanly.
    // - Subtest B: Fast 60 FPS peer vs non-reporting intermittent-slow peer (wire sends
    //   behind_known=1, behind=0 at ~53 FPS, 65 ms RTT, 8 ms jitter) must engage physics-
    //   verified RTT-corrected inferred_behind, eliminate wall stalls, and release cleanly.
    // - Subtest C: Direct unit regressions for stall-freeze lock (must keep ramping down
    //   toward peer_speed while stalled above peer_speed, without ratcheting below it) and
    //   dead-zone elimination (brief behind flicker must not snap to 1.000, and pace delta
    //   must never be blindly zeroed while follow_speed >= 0.999).
    // - Subtest D: Fast-vs-fast immunity under 65-140 ms RTT + 20-40 ms jitter + 4% loss +
    //   250 ms spikes + isolated 1-interval 56 FPS VFX dips: ZERO local_behind_, ZERO
    //   inferred_behind, ZERO peer_follow, and pace delta strictly inside [-167, +83] us/f.
    constexpr uint64_t kBaseUs = 16683ull;

    auto make_pad = [](int frame, int slot) {
        InputBlob b{};
        b.flags = kInputFlagConnected;
        b.data[0] = static_cast<uint8_t>((frame * 7 + slot * 19) & 0xFF);
        b.data[1] = static_cast<uint8_t>(((frame / 4) ^ (slot * 37)) & 0xFF);
        return b;
    };

    auto make_session = [](int slot, uint32_t sid) {
        SessionConfig sc{};
        sc.session_id = sid;
        sc.num_players = 2;
        sc.local_slot = slot;
        sc.local_delay = 2;
        sc.max_rollback = 8;
        sc.input_size = 8;
        sc.enable_time_sync = true;
        sc.enable_peer_follow = true;
        sc.enable_input_compression = true;
        sc.enable_packet_bundling = true;
        sc.disconnect_timeout_us = 10'000'000ull;
        return RollbackSession(sc);
    };

    struct Pkt {
        uint64_t at = 0;
        int from = 0;
        int to = 0;
        uint16_t len = 0;
        std::array<uint8_t, kMaxDatagramBytes> data{};
    };

    struct SimResult {
        bool p0_saw_local_behind = false;
        bool p1_saw_local_behind = false;
        uint64_t p0_followed_frames = 0u;
        uint64_t p1_followed_frames = 0u;
        uint64_t p0_inferred_frames = 0u;
        uint64_t p1_inferred_frames = 0u;
        uint64_t p0_steady_stalls = 0u;
        uint64_t p0_deadzone_frames = 0u;
        double p0_min_scale = 1.0;
        int32_t max_steady_pos_delta = 0;
        int32_t min_steady_neg_delta = 0;
        bool p0_released = false;
        bool p0_inferred_released = false;
        bool any_desync = false;
    };

    auto run_2p_sim = [&](uint32_t sid,
                          uint64_t sim_end_us,
                          uint64_t steady_start_us,
                          uint64_t steady_end_us,
                          uint64_t base_ow_us,
                          uint64_t jitter_span_us,
                          uint32_t loss_pct,
                          bool inject_spikes,
                          uint64_t p1_sim_floor_us,
                          auto&& p1_frame_hook) -> SimResult {
        std::array<RollbackSession, 2> sess = {make_session(0, sid), make_session(1, sid)};
        std::vector<Pkt> q;
        q.reserve(4096u);
        uint32_t rng = sid ^ 0x5A17C31Du;
        auto next_u32 = [&]() {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };

        auto flush = [&](int src, uint64_t now) {
            sess[static_cast<size_t>(src)].drain_outgoing([&](int dst, const uint8_t* data, size_t len) {
                if (loss_pct > 0u && (next_u32() % 100u) < loss_pct) return;
                uint64_t ow = base_ow_us;
                if (inject_spikes && src == 0 &&
                    ((now >= 5'500'000ull && now < 5'750'000ull) ||
                     (now >= 11'000'000ull && now < 11'250'000ull))) {
                    ow += 250'000ull;
                }
                if (jitter_span_us > 0u) {
                    const int64_t j =
                        static_cast<int64_t>(next_u32() % (jitter_span_us + 1ull)) -
                        static_cast<int64_t>(jitter_span_us / 2ull);
                    ow = static_cast<uint64_t>(std::max<int64_t>(4'000ll, static_cast<int64_t>(ow) + j));
                }
                Pkt p{};
                p.at = now + ow;
                p.from = src;
                p.to = dst;
                p.len = static_cast<uint16_t>(len);
                std::memcpy(p.data.data(), data, len);
                q.push_back(p);
            });
        };

        auto deliver = [&](int dst, uint64_t now) {
            size_t wr = 0u;
            for (size_t i = 0u; i < q.size(); ++i) {
                if (q[i].to == dst && q[i].at <= now) {
                    sess[static_cast<size_t>(dst)].on_packet_received(
                        std::span<const uint8_t>(q[i].data.data(), q[i].len), now, q[i].from);
                } else {
                    if (wr != i) q[wr] = q[i];
                    ++wr;
                }
            }
            q.resize(wr);
        };

        for (uint64_t t = 0ull; t <= 450'000ull; t += 5'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, t);
                sess[static_cast<size_t>(i)].tick_network(t);
                flush(i, t);
            }
        }

        uint64_t next_due[2] = {500'000ull, 500'000ull};
        SimResult res{};

        for (uint64_t now = 500'000ull; now <= sim_end_us; now += 1'000ull) {
            for (int i = 0; i < 2; ++i) {
                deliver(i, now);
                sess[static_cast<size_t>(i)].tick_network(now);
                flush(i, now);
                if (now >= next_due[i]) {
                    auto& s = sess[static_cast<size_t>(i)];
                    const int32_t cf = s.current_frame();
                    s.submit_local_input(make_pad(cf, i), now);
                    flush(i, now);
                    const StepPlan plan = s.plan_step(now, true);
                    flush(i, now);

                    const auto st = s.stats();
                    if (i == 0) {
                        if (s.local_behind()) res.p0_saw_local_behind = true;
                        if (st.peers[1].inferred_behind) ++res.p0_inferred_frames;
                        if (!plan.stalled && !plan.need_rollback) {
                            s.note_local_frame_timing(false, now);
                        }
                        const bool following = s.following_peer();
                        const double scale = s.recommended_speed_scale();
                        const int32_t dp = s.recommended_pace_delta_us();
                        if (following) {
                            ++res.p0_followed_frames;
                            res.p0_min_scale = std::min(res.p0_min_scale, scale);
                            if (scale >= 0.999 && dp == 0 && s.frames_ahead() > 0.5f && cf > 120) {
                                ++res.p0_deadzone_frames;
                            }
                        }
                        if (cf > 120) {
                            res.max_steady_pos_delta = std::max(res.max_steady_pos_delta, dp);
                            res.min_steady_neg_delta = std::min(res.min_steady_neg_delta, dp);
                        }
                        if (now >= steady_start_us && now < steady_end_us && plan.stalled) {
                            ++res.p0_steady_stalls;
                        }
                        if (plan.stalled) {
                            next_due[0] = now + 2'000ull;
                        } else {
                            const int hard_stall = s.recommended_hard_sync_stall_frames();
                            const bool disc = (hard_stall <= 0) && s.consume_discrete_catchup_frame();
                            if (hard_stall > 0) {
                                next_due[0] += kBaseUs * static_cast<uint64_t>(1 + hard_stall);
                            } else if (disc) {
                                next_due[0] = now;
                            } else if (following && scale < 0.999) {
                                next_due[0] += static_cast<uint64_t>(
                                    std::llround(static_cast<double>(kBaseUs) / std::clamp(scale, 0.50, 1.0)));
                            } else {
                                next_due[0] += static_cast<uint64_t>(
                                    std::max<int64_t>(1000ll, static_cast<int64_t>(kBaseUs) + dp));
                            }
                            if (now > next_due[0] + kBaseUs) next_due[0] = now;
                        }
                    } else {
                        if (st.peers[0].inferred_behind) ++res.p1_inferred_frames;
                        if (s.following_peer()) ++res.p1_followed_frames;
                        uint64_t step_us = kBaseUs;
                        bool own_late = false;
                        bool report_timing = true;
                        p1_frame_hook(s, now, plan, step_us, own_late, report_timing);
                        if (report_timing && !plan.stalled && !plan.need_rollback) {
                            s.note_local_frame_timing(own_late, now);
                        }
                        if (s.local_behind()) res.p1_saw_local_behind = true;
                        if (plan.stalled) {
                            next_due[1] = now + 2'000ull;
                        } else if (step_us > kBaseUs) {
                            next_due[1] += step_us;
                            if (now > next_due[1] + kBaseUs) next_due[1] = now;
                        } else {
                            const int hard_stall = s.recommended_hard_sync_stall_frames();
                            const bool disc = (hard_stall <= 0) && s.consume_discrete_catchup_frame();
                            const int32_t dp = s.recommended_pace_delta_us();
                            if (hard_stall > 0) {
                                next_due[1] += kBaseUs * static_cast<uint64_t>(1 + hard_stall);
                            } else if (disc) {
                                next_due[1] = now + p1_sim_floor_us;
                            } else {
                                const uint64_t target_period = static_cast<uint64_t>(
                                    std::max<int64_t>(static_cast<int64_t>(p1_sim_floor_us),
                                                      static_cast<int64_t>(kBaseUs) + dp));
                                next_due[1] += target_period;
                            }
                            if (now > next_due[1] + kBaseUs) next_due[1] = now;
                        }
                    }
                }
            }
        }

        const auto end0 = sess[0].stats();
        res.p0_released = !sess[0].following_peer();
        res.p0_inferred_released = !end0.peers[1].inferred_behind;
        res.any_desync = sess[0].desync_info().detected || sess[1].desync_info().detected;
        return res;
    };

    // Subtest A1: Intermittent slow peer (30% 26 ms hitched frames + 70% 16.683 ms normal frames
    // => ~51.3 FPS, only 30% own_late, 65 ms RTT, 8 ms jitter) for 12 s, then 8 s recovery to 60 FPS.
    {
        const SimResult r = run_2p_sim(
            0x51000001u, 20'500'000ull, 3'500'000ull, 12'500'000ull,
            32'500ull, 8'000ull, 0u, false, 14'000ull,
            [&](RollbackSession& s1, uint64_t now, const StepPlan& /*plan*/,
                uint64_t& step_us, bool& own_late, bool& report_timing) {
                report_timing = true;
                const bool slow_phase = (now < 12'500'000ull);
                const int32_t f = s1.current_frame();
                const bool hitched = slow_phase && ((f % 10) == 1 || (f % 10) == 4 || (f % 10) == 8);
                step_us = hitched ? 26'000ull : kBaseUs;
                own_late = hitched;
            });
        std::printf("  [pacing-A1-30pct-51fps] p1Behind=%d follow=%llu minScale=%.3f steadyStalls=%llu deadzone=%llu rel=%d\n",
                    r.p1_saw_local_behind ? 1 : 0,
                    static_cast<unsigned long long>(r.p0_followed_frames),
                    r.p0_min_scale,
                    static_cast<unsigned long long>(r.p0_steady_stalls),
                    static_cast<unsigned long long>(r.p0_deadzone_frames),
                    r.p0_released ? 1 : 0);
        CHECK(!r.any_desync);
        CHECK(r.p1_saw_local_behind);
        CHECK(r.p0_followed_frames >= 300u);
        CHECK(r.p0_min_scale >= 0.78 && r.p0_min_scale <= 0.90);
        CHECK(r.p0_steady_stalls <= 2u);
        CHECK(r.p0_deadzone_frames == 0u);
        CHECK(r.p0_released);
    }

    // Subtest A2: Intermittent slow peer (~54.0 FPS via 25% 24 ms hitches) WITH periodic 1-interval
    // (250 ms) healthy lulls every 2.5 s -> hysteresis prevents flicker & dead-zone unthrottled bursts!
    {
        const SimResult r = run_2p_sim(
            0x51000002u, 20'500'000ull, 3'500'000ull, 12'500'000ull,
            32'500ull, 8'000ull, 0u, false, 14'000ull,
            [&](RollbackSession& s1, uint64_t now, const StepPlan& /*plan*/,
                uint64_t& step_us, bool& own_late, bool& report_timing) {
                report_timing = true;
                const bool slow_phase = (now < 12'500'000ull);
                const bool brief_lull = ((now / 250'000ull) % 10ull) == 9ull;
                const int32_t f = s1.current_frame();
                const bool hitched = slow_phase && !brief_lull && ((f % 4) == 0);
                step_us = hitched ? 24'000ull : kBaseUs;
                own_late = hitched;
            });
        std::printf("  [pacing-A2-25pct-lulls-54fps] p1Behind=%d follow=%llu minScale=%.3f steadyStalls=%llu deadzone=%llu rel=%d\n",
                    r.p1_saw_local_behind ? 1 : 0,
                    static_cast<unsigned long long>(r.p0_followed_frames),
                    r.p0_min_scale,
                    static_cast<unsigned long long>(r.p0_steady_stalls),
                    static_cast<unsigned long long>(r.p0_deadzone_frames),
                    r.p0_released ? 1 : 0);
        CHECK(!r.any_desync);
        CHECK(r.p1_saw_local_behind);
        CHECK(r.p0_followed_frames >= 300u);
        CHECK(r.p0_min_scale >= 0.84 && r.p0_min_scale <= 0.94);
        CHECK(r.p0_steady_stalls <= 2u);
        CHECK(r.p0_deadzone_frames == 0u);
        CHECK(r.p0_released);
    }

    // Subtest A3: Mildly slow intermittent peer (35% 20 ms hitches => ~56.0 FPS, 65 ms RTT, 8 ms jitter):
    // fast peer tracks smoothly around ~0.92-0.96x (strictly >= 0.88x so online BGM stays pitch-locked!),
    // with near-zero stalls and zero dead-zone frames.
    {
        const SimResult r = run_2p_sim(
            0x51000003u, 20'500'000ull, 4'000'000ull, 12'500'000ull,
            32'500ull, 8'000ull, 0u, false, 14'000ull,
            [&](RollbackSession& s1, uint64_t now, const StepPlan& /*plan*/,
                uint64_t& step_us, bool& own_late, bool& report_timing) {
                report_timing = true;
                const bool slow_phase = (now < 12'500'000ull);
                const int32_t f = s1.current_frame();
                const bool hitched = slow_phase && ((f % 20) == 1 || (f % 20) == 4 || (f % 20) == 7 ||
                                                    (f % 20) == 10 || (f % 20) == 13 || (f % 20) == 16 ||
                                                    (f % 20) == 19);
                step_us = hitched ? 20'000ull : kBaseUs;
                own_late = hitched;
            });
        std::printf("  [pacing-A3-35pct-56fps] p1Behind=%d follow=%llu minScale=%.3f steadyStalls=%llu deadzone=%llu rel=%d\n",
                    r.p1_saw_local_behind ? 1 : 0,
                    static_cast<unsigned long long>(r.p0_followed_frames),
                    r.p0_min_scale,
                    static_cast<unsigned long long>(r.p0_steady_stalls),
                    static_cast<unsigned long long>(r.p0_deadzone_frames),
                    r.p0_released ? 1 : 0);
        CHECK(!r.any_desync);
        CHECK(r.p1_saw_local_behind);
        CHECK(r.p0_followed_frames >= 250u);
        CHECK(r.p0_min_scale >= 0.88 && r.p0_min_scale <= 0.96);
        CHECK(r.p0_steady_stalls <= 2u);
        CHECK(r.p0_deadzone_frames == 0u);
        CHECK(r.p0_released);
    }

    // Subtest B: Non-reporting / unpatched modern intermittent-slow peer (wire sends behind_known=1,
    // behind=0 while running ~53.0 FPS for 14 s, 65 ms RTT, 8 ms jitter, then recovers to 60 FPS).
    // Fast peer MUST detect via physics-verified RTT-corrected inferred_behind, track smoothly
    // with near-zero steady stalls, and release cleanly on recovery.
    {
        const SimResult r = run_2p_sim(
            0x51000004u, 22'500'000ull, 5'500'000ull, 14'500'000ull,
            32'500ull, 8'000ull, 0u, false, 14'500ull,
            [&](RollbackSession& s1, uint64_t now, const StepPlan& /*plan*/,
                uint64_t& step_us, bool& own_late, bool& report_timing) {
                report_timing = false; // Simulates unpatched/non-reporting peer emitting behind_known=1, behind=0
                own_late = false;
                const bool slow_phase = (now < 14'500'000ull);
                const int32_t f = s1.current_frame();
                const bool hitched = slow_phase && ((f % 10) == 1 || (f % 10) == 4 || (f % 10) == 8);
                step_us = hitched ? 24'000ull : kBaseUs;
            });
        std::printf("  [pacing-B-unpatched-53fps] p0Inferred=%llu follow=%llu minScale=%.3f steadyStalls=%llu deadzone=%llu rel=%d infRel=%d\n",
                    static_cast<unsigned long long>(r.p0_inferred_frames),
                    static_cast<unsigned long long>(r.p0_followed_frames),
                    r.p0_min_scale,
                    static_cast<unsigned long long>(r.p0_steady_stalls),
                    static_cast<unsigned long long>(r.p0_deadzone_frames),
                    r.p0_released ? 1 : 0,
                    r.p0_inferred_released ? 1 : 0);
        CHECK(!r.any_desync);
        CHECK(!r.p1_saw_local_behind);
        CHECK(r.p0_inferred_frames >= 200u);
        CHECK(r.p0_followed_frames >= 200u);
        CHECK(r.p0_min_scale >= 0.80 && r.p0_min_scale <= 0.93);
        CHECK(r.p0_steady_stalls <= 2u);
        CHECK(r.p0_deadzone_frames == 0u);
        CHECK(r.p0_released);
        CHECK(r.p0_inferred_released);
    }

    // Subtest C: Direct unit regressions for stall-freeze lock and dead-zone elimination.
    {
        RollbackSession s = make_session(0, 0x51000005u);
        auto feed_remote = [&](int32_t remote_frame, int16_t remote_adv_q8, bool behind,
                               uint8_t fps_hint, uint64_t now_us) {
            WirePacket in{};
            in.type = PacketType::kInput;
            in.session_id = 0x51000005u;
            in.sender_slot = 1;
            in.peer_behind_known = true;
            in.peer_behind = behind;
            in.fps_hint = fps_hint;
            in.latest_frame = remote_frame;
            in.ack_frame = std::max(0, s.current_frame() - 1);
            in.remote_adv_q8 = remote_adv_q8;
            in.input_count = 1u;
            in.inputs[0] = make_pad(remote_frame, 1);
            std::array<uint8_t, kMaxDatagramBytes> buf{};
            size_t len = 0u;
            CHECK(encode_wire_packet(in, buf, len, 8));
            s.on_packet_received(std::span<const uint8_t>(buf.data(), len), now_us, 1);
        };

        // Warm up cleanly to frame 120.
        uint64_t t = 1'000'000ull;
        for (int f = 0; f < 120; ++f) {
            t += kBaseUs;
            s.submit_local_input(make_pad(f, 0), t);
            feed_remote(f, 0, false, 0u, t);
            (void)s.plan_step(t, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }

        // Drive peer_behind=true with 49 FPS hint and +3.5f lead until peer_follow engages.
        int32_t remote_f = 115;
        for (int k = 0; k < 60 && !s.following_peer(); ++k) {
            t += kBaseUs;
            const int32_t f = s.current_frame();
            s.submit_local_input(make_pad(f, 0), t);
            if ((k % 5) != 0) ++remote_f; // ~48 FPS
            feed_remote(std::min(remote_f, f - 4), static_cast<int16_t>(-4 * 256), true, encode_fps_hint(48.0), t);
            (void)s.plan_step(t, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        CHECK(s.following_peer());
        const double engaged_speed = s.recommended_speed_scale();
        CHECK(engaged_speed >= 0.94 && engaged_speed < 0.99);

        // C1: Immediately hit the 8-frame rollback wall and stall for 750 ms while peer stays
        // behind at 48 FPS (frames == 0 during stall wall ticks). follow_speed_ MUST keep ramping
        // down toward peer_speed (NOT freeze at ~0.96!) while never collapsing below ~0.78x.
        while (s.current_frame() - remote_f < 8) {
            t += kBaseUs;
            const int32_t f = s.current_frame();
            s.submit_local_input(make_pad(f, 0), t);
            (void)s.plan_step(t, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        for (int w = 0; w < 4; ++w) {
            t += 260'000ull;
            feed_remote(remote_f, static_cast<int16_t>(-5 * 256), true, encode_fps_hint(48.0), t);
            const StepPlan sp = s.plan_step(t, true);
            CHECK(sp.stalled);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        const double stalled_speed = s.recommended_speed_scale();
        std::printf("  [pacing-C1-stall-ramp] engaged=%.3f afterStall=%.3f\n", engaged_speed, stalled_speed);
        CHECK(stalled_speed < engaged_speed - 0.05);
        CHECK(stalled_speed >= 0.75);

        // C2: Drop peer_behind for a SINGLE 250 ms interval while ahead > 1.0f -> follow_speed_
        // must recover smoothly (never snap straight to 1.000 in 1 tick), and no dead zone occurs.
        remote_f = s.current_frame() - 4;
        for (int k = 0; k < 15; ++k) {
            t += 19'000ull;
            const int32_t f = s.current_frame();
            s.submit_local_input(make_pad(f, 0), t);
            ++remote_f;
            feed_remote(remote_f, static_cast<int16_t>(-3 * 256), false, 0u, t);
            (void)s.plan_step(t, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
        }
        const double after_1_lull = s.recommended_speed_scale();
        std::printf("  [pacing-C2-lull-step] afterStall=%.3f after1Lull=%.3f following=%d paceDelta=%d\n",
                    stalled_speed, after_1_lull, s.following_peer() ? 1 : 0, s.recommended_pace_delta_us());
        CHECK(after_1_lull <= stalled_speed + 0.055);
        // Continue feeding behind=false while still ahead (> 0.5f) until follow releases:
        // must NEVER enter the dead zone (following_peer && scale >= 0.999 && paceDelta == 0)
        // and must hand off immediately to positive drift/wall-guard pacing upon release!
        int deadzone_steps = 0;
        for (int k = 0; k < 120 && s.following_peer(); ++k) {
            t += kBaseUs;
            const int32_t f = s.current_frame();
            s.submit_local_input(make_pad(f, 0), t);
            ++remote_f;
            feed_remote(remote_f, static_cast<int16_t>(-3 * 256), false, 0u, t);
            (void)s.plan_step(t, true);
            s.drain_outgoing([](int, const uint8_t*, size_t) {});
            if (s.following_peer() && s.recommended_speed_scale() >= 0.999 &&
                s.frames_ahead() > 0.5f && s.recommended_pace_delta_us() == 0) {
                ++deadzone_steps;
            }
        }
        CHECK(deadzone_steps == 0);
        CHECK(!s.following_peer());
        CHECK(s.frames_ahead() > 0.5f);
        CHECK(s.recommended_pace_delta_us() > 0);
    }

    // Subtest D: Fast-vs-Fast immunity (#421 + #465): 110 ms RTT + 35 ms jitter + 4% packet loss +
    // 2x250 ms spikes + 2 isolated 1-interval 56 FPS VFX dips on P1 -> ZERO local_behind_, ZERO
    // inferred_behind, ZERO peer_follow, and pace delta strictly inside [-167, +83] us/f!
    {
        const SimResult r = run_2p_sim(
            0x51000006u, 16'500'000ull, 2'500'000ull, 16'500'000ull,
            55'000ull, 35'000ull, 4u, true, 6'000ull,
            [&](RollbackSession& s1, uint64_t /*now*/, const StepPlan& /*plan*/,
                uint64_t& step_us, bool& own_late, bool& report_timing) {
                report_timing = true;
                const int32_t f = s1.current_frame();
                const bool vfx_dip = (f >= 180 && f < 195) || (f >= 420 && f < 435);
                step_us = vfx_dip ? 17'857ull : kBaseUs;
                own_late = vfx_dip;
            });
        std::printf("  [pacing-D-fast-vs-fast] p0Beh=%d p1Beh=%d follow=%llu/%llu inf=%llu/%llu posDelta=%d negDelta=%d\n",
                    r.p0_saw_local_behind ? 1 : 0,
                    r.p1_saw_local_behind ? 1 : 0,
                    static_cast<unsigned long long>(r.p0_followed_frames),
                    static_cast<unsigned long long>(r.p1_followed_frames),
                    static_cast<unsigned long long>(r.p0_inferred_frames),
                    static_cast<unsigned long long>(r.p1_inferred_frames),
                    r.max_steady_pos_delta, r.min_steady_neg_delta);
        CHECK(!r.any_desync);
        CHECK(!r.p0_saw_local_behind);
        CHECK(!r.p1_saw_local_behind);
        CHECK(r.p0_followed_frames == 0u);
        CHECK(r.p1_followed_frames == 0u);
        CHECK(r.p0_inferred_frames == 0u);
        CHECK(r.p1_inferred_frames == 0u);
        CHECK(r.max_steady_pos_delta <= 83);
        CHECK(r.min_steady_neg_delta >= -167);
    }

    std::printf("[PASS] test_fast_vs_intermittent_slow_pacing_and_deadzone\n");
}

static void test_smooth_startup_hard_time_sync_no_multiframe_freeze() {
    using namespace wiiunet;
    using namespace wiiunet::smash4;
    constexpr uint64_t kBaseUs = 16'683ull;

    struct InFlight {
        uint64_t deliver_us = 0;
        int dst = 0;
        size_t len = 0;
        std::array<uint8_t, kMaxDatagramBytes> bytes{};
    };

    struct StartupResult {
        int max_hard_stall_frames = 0;
        uint64_t max_single_period_us = 0;
        int hard_sync_ticks = 0;
        int non_boundary_ticks = 0;
        int post_120_ticks = 0;
        float final_ahead_p0 = 0.0f;
        uint64_t p0_stalls = 0;
        bool any_desync = false;
    };

    auto run_startup_scenario = [&](uint32_t session_id,
                                    int initial_lead_frames,
                                    int peer_hitch_frame,
                                    uint64_t peer_hitch_us,
                                    uint64_t one_way_us,
                                    uint64_t jitter_span_us) -> StartupResult {
        SessionConfig cfg0{};
        cfg0.session_id = session_id;
        cfg0.num_players = 2;
        cfg0.local_slot = 0;
        cfg0.local_delay = 1; // 1f fixed delay
        cfg0.max_rollback = 8;
        cfg0.input_size = kSmash4InputSize;
        cfg0.enable_time_sync = true;

        SessionConfig cfg1 = cfg0;
        cfg1.local_slot = 1;
        cfg1.local_delay = 2; // asymmetric 2f peer

        RollbackSession sess[2]{RollbackSession(cfg0), RollbackSession(cfg1)};
        std::vector<InFlight> wire;
        wire.reserve(2048);
        std::array<FixedDatagram, 64> out_pkts{};
        uint64_t rng = 0x5EED123456789ABCull ^ static_cast<uint64_t>(session_id);
        auto next_u64 = [&]() -> uint64_t {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            return rng;
        };

        auto flush = [&](int src, uint64_t now_us) {
            const size_t n = sess[src].poll_outgoing(out_pkts);
            for (size_t i = 0; i < n; ++i) {
                const int dst = (out_pkts[i].target_slot >= 0) ? out_pkts[i].target_slot : (1 - src);
                if (dst == src || dst < 0 || dst >= 2) continue;
                InFlight pkt{};
                const uint64_t j = (jitter_span_us > 0ull) ? (next_u64() % (jitter_span_us + 1ull)) : 0ull;
                pkt.deliver_us = now_us + one_way_us + j;
                pkt.dst = dst;
                pkt.len = out_pkts[i].len;
                std::memcpy(pkt.bytes.data(), out_pkts[i].bytes.data(), pkt.len);
                wire.push_back(pkt);
            }
        };

        auto deliver = [&](int dst, uint64_t now_us) {
            size_t w = 0;
            for (size_t i = 0; i < wire.size(); ++i) {
                if (wire[i].dst == dst && wire[i].deliver_us <= now_us) {
                    (void)sess[dst].on_packet_received(
                        std::span<const uint8_t>(wire[i].bytes.data(), wire[i].len), now_us);
                } else {
                    if (w != i) wire[w] = wire[i];
                    ++w;
                }
            }
            wire.resize(w);
        };

        auto make_pad = [](int32_t f, int slot) -> InputBlob {
            Smash4Pad pad{};
            pad.buttons = ((f + slot * 7) % 11 == 0) ? kBtnA : 0u;
            pad.sx = static_cast<int8_t>((((f + slot * 5) % 20) < 10) ? 55 : -55);
            return pack_smash4_blob(pad);
        };

        const uint64_t t0 = 1'000'000ull;
        uint64_t next_due[2]{t0, t0 + static_cast<uint64_t>(initial_lead_frames) * kBaseUs};
        bool hitch_injected = false;
        StartupResult res{};

        // Run through frame 180 (~3 seconds) to cover startup convergence and post-120 quietness.
        for (int iter = 0; iter < 12000 && sess[0].current_frame() < 180; ++iter) {
            const int i = (next_due[0] <= next_due[1]) ? 0 : 1;
            const uint64_t now = next_due[i];
            deliver(i, now);
            sess[i].tick_network(now);
            flush(i, now);

            auto& s = sess[i];
            const int32_t cf = s.current_frame();
            s.submit_local_input(make_pad(cf, i), now);
            flush(i, now);
            const StepPlan plan = s.plan_step(now, true);
            flush(i, now);

            if (!plan.stalled && !plan.need_rollback) {
                s.note_local_frame_timing(false, now);
            }

            if (plan.stalled) {
                if (i == 0) ++res.p0_stalls;
                next_due[i] = now + 2'000ull;
                continue;
            }

            const int32_t f_after = s.current_frame();
            const int hard_stall = s.recommended_hard_sync_stall_frames();
            const bool disc = (hard_stall <= 0) && s.consume_discrete_catchup_frame();
            const int32_t dp = s.recommended_pace_delta_us();

            uint64_t step_period = kBaseUs;
            if (hard_stall > 0) {
                step_period = kBaseUs * static_cast<uint64_t>(1 + hard_stall);
            } else if (disc) {
                step_period = 0ull;
            } else {
                step_period = static_cast<uint64_t>(
                    std::max<int64_t>(1000ll, static_cast<int64_t>(kBaseUs) + dp));
            }

            if (i == 0) {
                res.max_hard_stall_frames = std::max(res.max_hard_stall_frames, hard_stall);
                res.max_single_period_us = std::max(res.max_single_period_us, step_period);
                if (hard_stall > 0) {
                    ++res.hard_sync_ticks;
                    if (f_after > 120) ++res.post_120_ticks;
                    else if ((f_after % 15) != 0) ++res.non_boundary_ticks;
                }
            }

            if (i == 1 && !hitch_injected && peer_hitch_frame > 0 && f_after >= peer_hitch_frame) {
                hitch_injected = true;
                next_due[1] = now + kBaseUs + peer_hitch_us;
            } else if (step_period == 0ull) {
                next_due[i] = now + 4'000ull;
            } else {
                next_due[i] += step_period;
                if (now > next_due[i] + kBaseUs) next_due[i] = now;
            }
        }

        res.final_ahead_p0 = sess[0].frames_ahead();
        res.any_desync = sess[0].desync_info().detected || sess[1].desync_info().detected;
        return res;
    };

    // Subtest A: 5-frame initial skew (58 ms RTT, 4 ms jitter, 1f vs 2f delay).
    {
        const StartupResult r = run_startup_scenario(0x61000001u, /*initial_lead=*/5, /*hitch_f=*/0, 0ull, 29'000ull, 4'000ull);
        std::printf("  [hard-sync-5f-skew] maxStall=%d maxPeriod=%.1fms ticks=%d nonBnd=%d post120=%d finalAhead=%.2f stalls=%llu\n",
                    r.max_hard_stall_frames, static_cast<double>(r.max_single_period_us) / 1000.0,
                    r.hard_sync_ticks, r.non_boundary_ticks, r.post_120_ticks,
                    static_cast<double>(r.final_ahead_p0), static_cast<unsigned long long>(r.p0_stalls));
        CHECK(r.max_hard_stall_frames <= 1);
        CHECK(r.max_single_period_us <= 34'000ull); // strictly < 35 ms (no 67-84 ms freeze!)
        CHECK(r.hard_sync_ticks >= 2 && r.hard_sync_ticks <= 8);
        CHECK(r.non_boundary_ticks == 0);
        CHECK(r.post_120_ticks == 0);
        CHECK(std::abs(r.final_ahead_p0) <= 0.75f);
        CHECK(r.p0_stalls == 0u);
        CHECK(!r.any_desync);
    }

    // Subtest B: Early 95 ms peer hitch right at frame 15 (58 ms RTT, 4 ms jitter, 1f vs 2f delay).
    {
        const StartupResult r = run_startup_scenario(0x61000002u, /*initial_lead=*/0, /*hitch_f=*/15, 95'000ull, 29'000ull, 4'000ull);
        std::printf("  [hard-sync-early-hitch] maxStall=%d maxPeriod=%.1fms ticks=%d finalAhead=%.2f stalls=%llu\n",
                    r.max_hard_stall_frames, static_cast<double>(r.max_single_period_us) / 1000.0,
                    r.hard_sync_ticks, static_cast<double>(r.final_ahead_p0),
                    static_cast<unsigned long long>(r.p0_stalls));
        CHECK(r.max_hard_stall_frames <= 1);
        CHECK(r.max_single_period_us <= 34'000ull);
        CHECK(r.hard_sync_ticks >= 1 && r.hard_sync_ticks <= 7);
        CHECK(r.non_boundary_ticks == 0);
        CHECK(r.post_120_ticks == 0);
        CHECK(std::abs(r.final_ahead_p0) <= 0.90f);
        CHECK(r.p0_stalls == 0u);
        CHECK(!r.any_desync);
    }

    // Subtest C: High-RTT 180 ms (one-way 90 ms) with 2-frame initial skew -> zero overshoot!
    {
        const StartupResult r = run_startup_scenario(0x61000003u, /*initial_lead=*/2, /*hitch_f=*/0, 0ull, 90'000ull, 6'000ull);
        std::printf("  [hard-sync-180ms-rtt] maxStall=%d maxPeriod=%.1fms ticks=%d finalAhead=%.2f stalls=%llu\n",
                    r.max_hard_stall_frames, static_cast<double>(r.max_single_period_us) / 1000.0,
                    r.hard_sync_ticks, static_cast<double>(r.final_ahead_p0),
                    static_cast<unsigned long long>(r.p0_stalls));
        CHECK(r.max_hard_stall_frames <= 1);
        CHECK(r.max_single_period_us <= 34'000ull);
        CHECK(r.final_ahead_p0 >= -0.75f && r.final_ahead_p0 <= 0.90f);
        CHECK(r.p0_stalls == 0u);
        CHECK(!r.any_desync);
    }

    std::printf("[PASS] test_smooth_startup_hard_time_sync_no_multiframe_freeze\n");
}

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
    test_brawlonline_nat_p0_p1_fixes();
    test_3p_slow_peer_follow_prematch_jitter_and_relay_cutover();
    test_smash4_hpad_3stage_stick_thresholds();
    test_early_input_local_delay_and_judge_integrity();
    test_bug420_asymmetric_direct_blackhole_failover();
    test_bug421_lag_pacing_no_slowdown_yoyo();
    test_mid_game_live_delay_switching_2p_and_4p();
    test_paced_asymmetric_live_delay_switch_and_hitch_recovery();
    test_v0331_nat_p1_cgnat_qos_and_warm_standby();
    test_v0332_wall_pressure_escape_and_catchup_window();
    test_wave_e_port_block_relay_storm_split_route_and_adapter();
    test_bug465_vfx_frame_drop_persistence_debounce();
    test_fast_vs_intermittent_slow_pacing_and_deadzone();
    test_smooth_startup_hard_time_sync_no_multiframe_freeze();

    if (g_failures == 0) {
        std::printf("[PASS] wiiunet_core_test: all 31 suites passed (0 allocs on hot path, 25k torture, NAT+LoopWatch+RectangleProfile+LateAck+SA110ms+JpPppoeStride+VanillaDigitalClick+BrawlOnlineNatP0P1+3PSlowPeerJitterCutover+Smash4Hpad3Stage+EarlyInputDelayJudge+Bug420AsymFailover+Bug421LagPacing+LiveDelay2P4P+AsymDelayHitchRecovery+V0332WallGuardCatchup+WaveEPortBlockRelayStormAdapter+Bug465VfxDebounce+FastVsIntermittentSlowPacing+SmoothStartupHardTimeSync)\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] wiiunet_core_test: %d failure(s)\n", g_failures);
    return 1;
}
