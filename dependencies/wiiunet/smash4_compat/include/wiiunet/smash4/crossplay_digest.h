#pragma once

// Header-only CrossplayDigestV2 and USA v304 Smash 4 gameplay state digest
// shared verbatim between Sm4shNet and Cemu-Poyo (Layer 1.5 wiiunet::smash4_compat).
//
// Hashes ONLY semantic gameplay values (Master PRNG, GlobalGameState, MatchResult,
// and FighterManager module fields) - NEVER raw MEM2 pointer values or emulator-specific
// HLE scratch memory - so two distinct runtimes running identical USA v304 cross_f.rpx
// gameplay converge to bit-identical digests and can isolate any desync by sub-digest
// (rng_crc, global_crc, fighters_crc[0..7]).

#include "wiiunet/crc32.h"
#include "wiiunet/rollback_core.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace wiiunet::smash4 {

// Verified Smash 4 Wii U USA v304 (cross_f.rpx) gameplay memory offsets.
inline constexpr uint32_t kMem2ValidStart = 0x10000000u;
inline constexpr uint32_t kMem2ValidEnd = 0x50000000u;

inline constexpr uint32_t kGlobalGameStateAddr = 0x1042B980u;
inline constexpr uint32_t kGlobalGameStateLen = 0x200u;

inline constexpr uint32_t kMasterRngAddr = 0x105759C0u;
inline constexpr uint32_t kMasterRngSize = 0x48u;
inline constexpr uint32_t kNwSndRngAddr = 0x1046D910u;
inline constexpr uint32_t kMatchFrameCounterAddr = 0x10470D14u;

inline constexpr uint32_t kMatchResultPortsBase = 0x10475A40u;
inline constexpr uint32_t kMatchResultPortStride = 0x24CCu;
inline constexpr uint32_t kMatchResultStatusOff = 0x03u;
inline constexpr uint32_t kMatchResultStocksOff = 0x10u;
inline constexpr uint32_t kMatchResultNoContestAddr = 0x104881ECu;

inline constexpr uint32_t kFighterManagerPtrAddr = 0x102F7024u;
inline constexpr uint32_t kFmSlotCountOff = 0x18u;
inline constexpr uint32_t kFmEntriesOff = 0x24u;
inline constexpr uint32_t kEntryDamageOff = 0xB4u;
inline constexpr uint32_t kEntryFighterPtrOff = 0xDC0u;
inline constexpr uint32_t kEntryCtrlPtrOff = 0xDC8u;
inline constexpr uint32_t kEntryStateOff = 0x14EFu;
inline constexpr uint32_t kFighterAccessorOff = 0x28u;
inline constexpr uint32_t kCtrlButtonsOff = 0x08u;

inline constexpr uint32_t kAccPostureOff = 0x18u;
inline constexpr uint32_t kAccStatusOff = 0x20u;
inline constexpr uint32_t kAccKineticOff = 0x24u;
inline constexpr uint32_t kAccGroundOff = 0x2Cu;
inline constexpr uint32_t kAccMotionOff = 0x44u;
inline constexpr uint32_t kAccCancelOff = 0x94u;

inline constexpr uint64_t kGameplayDigestSeed = 0x47414D45ull;  // "GAME"
inline constexpr uint64_t kCrossplayV2Seed = 0x58504C32ull;     // "XPL2"

inline bool valid_mem2_ptr(uint32_t addr) noexcept {
    return addr >= kMem2ValidStart && addr < kMem2ValidEnd && (addr & 3u) == 0u;
}

template <typename ReadFn>
inline bool read_be32(ReadFn&& read_fn, uint32_t addr, uint32_t& out) noexcept {
    uint8_t b[4]{};
    if (!read_fn(addr, 4u, b)) return false;
    out = (static_cast<uint32_t>(b[0]) << 24) |
          (static_cast<uint32_t>(b[1]) << 16) |
          (static_cast<uint32_t>(b[2]) << 8) |
          static_cast<uint32_t>(b[3]);
    return true;
}

inline uint32_t crc_append_span(uint32_t seed, uint8_t tag, bool ok, const uint8_t* data, size_t len) noexcept {
    const uint8_t hdr[2]{tag, static_cast<uint8_t>(ok ? 1u : 0u)};
    uint32_t c = crc32(hdr, sizeof(hdr), seed);
    if (ok && data && len > 0u) {
        c = crc32(data, len, c);
    }
    return c;
}

template <typename ReadFn>
inline uint32_t crc_checked_span(uint32_t seed, uint8_t tag, ReadFn&& read_fn, uint32_t addr, uint32_t len) noexcept {
    uint8_t buf[512]{};
    const uint32_t clamped = std::min<uint32_t>(len, static_cast<uint32_t>(sizeof(buf)));
    const bool ok = read_fn(addr, clamped, buf);
    return crc_append_span(seed, tag, ok, buf, clamped);
}

template <typename ReadFn, typename Hasher>
inline void xxh_checked_span(Hasher& h, uint8_t tag, ReadFn&& read_fn, uint32_t addr, uint32_t len) noexcept {
    uint8_t buf[512]{};
    const uint32_t clamped = std::min<uint32_t>(len, static_cast<uint32_t>(sizeof(buf)));
    uint8_t hdr[2]{tag, 0u};
    if (read_fn(addr, clamped, buf)) {
        hdr[1] = 1u;
        h.update(hdr, sizeof(hdr));
        h.update(buf, clamped);
    } else {
        h.update(hdr, sizeof(hdr));
    }
}

// Legacy-exact Sm4shNet gameplay guest state XXH64 stream (kChecksumModeGameplayOnly = 1).
// Bit-identical to stress_session.h hash_gameplay_guest_state.
template <typename ReadFn, typename Hasher>
inline void hash_gameplay_guest_state_xxh64(Hasher& h, ReadFn&& read_fn, uint64_t timebase) noexcept {
    xxh_checked_span(h, 0x01u, read_fn, kGlobalGameStateAddr, kGlobalGameStateLen);
    h.update(reinterpret_cast<const uint8_t*>(&timebase), sizeof(timebase));

    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t port_base = kMatchResultPortsBase + i * kMatchResultPortStride;
        uint8_t st = 0u;
        uint8_t stocks = 0u;
        const bool has_st = read_fn(port_base + kMatchResultStatusOff, 1u, &st);
        const bool has_sk = read_fn(port_base + kMatchResultStocksOff, 1u, &stocks);
        const uint8_t rec[4]{static_cast<uint8_t>(i), static_cast<uint8_t>(has_st && has_sk), st, stocks};
        h.update(rec, sizeof(rec));
    }
    xxh_checked_span(h, 0x02u, read_fn, kMatchResultNoContestAddr, 1u);

    uint32_t fm_ptr = 0u;
    if (!read_be32(read_fn, kFighterManagerPtrAddr, fm_ptr) || !valid_mem2_ptr(fm_ptr)) {
        const uint8_t absent = 0u;
        h.update(&absent, 1u);
        return;
    }

    uint32_t raw_slots = 0u;
    if (!read_be32(read_fn, fm_ptr + kFmSlotCountOff, raw_slots)) {
        const uint8_t absent = 0u;
        h.update(&absent, 1u);
        return;
    }
    const uint32_t slot_count = std::min<uint32_t>(raw_slots, 8u);
    h.update(reinterpret_cast<const uint8_t*>(&slot_count), sizeof(slot_count));

    for (uint32_t slot = 0u; slot < slot_count; ++slot) {
        uint32_t entry_ptr = 0u;
        if (!read_be32(read_fn, fm_ptr + kFmEntriesOff + slot * 4u, entry_ptr) ||
            !valid_mem2_ptr(entry_ptr)) {
            const uint8_t missing[2]{static_cast<uint8_t>(slot), 0u};
            h.update(missing, sizeof(missing));
            continue;
        }
        uint8_t entry_state = 0u;
        if (!read_fn(entry_ptr + kEntryStateOff, 1u, &entry_state)) {
            const uint8_t missing[2]{static_cast<uint8_t>(slot), 0u};
            h.update(missing, sizeof(missing));
            continue;
        }
        const uint8_t slot_hdr[3]{static_cast<uint8_t>(slot), 1u, entry_state};
        h.update(slot_hdr, sizeof(slot_hdr));
        if (entry_state == 0u || entry_state == 7u) {
            continue;
        }

        xxh_checked_span(h, 0x10u, read_fn, entry_ptr + kEntryDamageOff, 4u);

        uint32_t ctrl_ptr = 0u;
        if (read_be32(read_fn, entry_ptr + kEntryCtrlPtrOff, ctrl_ptr) && valid_mem2_ptr(ctrl_ptr)) {
            xxh_checked_span(h, 0x11u, read_fn, ctrl_ptr + kCtrlButtonsOff, 12u);
        }

        uint32_t fighter_ptr = 0u;
        uint32_t acc_ptr = 0u;
        if (!read_be32(read_fn, entry_ptr + kEntryFighterPtrOff, fighter_ptr) ||
            !valid_mem2_ptr(fighter_ptr) ||
            !read_be32(read_fn, fighter_ptr + kFighterAccessorOff, acc_ptr) ||
            !valid_mem2_ptr(acc_ptr)) {
            const uint8_t no_acc = 0u;
            h.update(&no_acc, 1u);
            continue;
        }

        uint32_t posture_ptr = 0u;
        if (read_be32(read_fn, acc_ptr + kAccPostureOff, posture_ptr) && valid_mem2_ptr(posture_ptr)) {
            xxh_checked_span(h, 0x20u, read_fn, posture_ptr + 0x10u, 20u);
            xxh_checked_span(h, 0x21u, read_fn, posture_ptr + 0x60u, 4u);
        }

        uint32_t status_ptr = 0u;
        if (read_be32(read_fn, acc_ptr + kAccStatusOff, status_ptr) && valid_mem2_ptr(status_ptr)) {
            xxh_checked_span(h, 0x22u, read_fn, status_ptr + 0x3Cu, 20u);
        }

        uint32_t kinetic_ptr = 0u;
        if (read_be32(read_fn, acc_ptr + kAccKineticOff, kinetic_ptr) && valid_mem2_ptr(kinetic_ptr)) {
            xxh_checked_span(h, 0x23u, read_fn, kinetic_ptr + 0x10u, 12u);
        }

        uint32_t ground_ptr = 0u;
        if (read_be32(read_fn, acc_ptr + kAccGroundOff, ground_ptr) && valid_mem2_ptr(ground_ptr)) {
            xxh_checked_span(h, 0x24u, read_fn, ground_ptr + 0x80u, 8u);
        }

        uint32_t motion_ptr = 0u;
        if (read_be32(read_fn, acc_ptr + kAccMotionOff, motion_ptr) && valid_mem2_ptr(motion_ptr)) {
            xxh_checked_span(h, 0x25u, read_fn, motion_ptr + 0x38u, 12u);
            xxh_checked_span(h, 0x26u, read_fn, motion_ptr + 0x58u, 4u);
        }

        uint32_t cancel_ptr = 0u;
        if (read_be32(read_fn, acc_ptr + kAccCancelOff, cancel_ptr) && valid_mem2_ptr(cancel_ptr)) {
            xxh_checked_span(h, 0x27u, read_fn, cancel_ptr + 0x0Cu, 8u);
        }
    }
}

// Structured CrossplayDigestV2 (kChecksumModeCrossplayV2 = 2):
// Portable across Sm4shNet JIT/recomp and Cemu-Poyo with instant subsystem attribution.
struct CrossplayDigestV2 {
    uint64_t combined_xxh64 = 0u;           // Wire kChecksum::state_hash
    uint32_t rng_crc = 0u;                  // Master PRNG Slot 0 + Slot 2 + metadata
    uint32_t global_crc = 0u;               // MatchFrameCounter + MatchResult[8] + NoContest
    std::array<uint32_t, 8> fighters_crc{}; // Per-slot fighter module CRCs
    uint8_t active_fighter_mask = 0u;
    uint8_t slot_count = 0u;

    uint32_t gameplay_crc() const noexcept {
        uint8_t buf[42]{};
        auto put_le32 = [&](size_t off, uint32_t v) {
            buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        };
        put_le32(0, rng_crc);
        put_le32(4, global_crc);
        for (size_t i = 0; i < 8u; ++i) put_le32(8u + i * 4u, fighters_crc[i]);
        buf[40] = active_fighter_mask;
        buf[41] = slot_count;
        return crc32(buf, sizeof(buf));
    }

    bool operator==(const CrossplayDigestV2&) const = default;
};

struct CrossplayDigestDiff {
    bool identical = true;
    bool rng_mismatch = false;
    bool global_mismatch = false;
    bool slot_count_mismatch = false;
    uint8_t fighter_mismatch_mask = 0u;
};

inline CrossplayDigestDiff diff_crossplay_digests(const CrossplayDigestV2& a,
                                                  const CrossplayDigestV2& b) noexcept {
    CrossplayDigestDiff d{};
    d.rng_mismatch = (a.rng_crc != b.rng_crc);
    d.global_mismatch = (a.global_crc != b.global_crc);
    d.slot_count_mismatch = (a.slot_count != b.slot_count || a.active_fighter_mask != b.active_fighter_mask);
    for (uint8_t i = 0u; i < 8u; ++i) {
        if (a.fighters_crc[i] != b.fighters_crc[i]) {
            d.fighter_mismatch_mask |= static_cast<uint8_t>(1u << i);
        }
    }
    d.identical = !d.rng_mismatch && !d.global_mismatch && !d.slot_count_mismatch &&
                  d.fighter_mismatch_mask == 0u && a.combined_xxh64 == b.combined_xxh64;
    return d;
}

template <typename ReadFn>
inline CrossplayDigestV2 compute_crossplay_digest_v2(ReadFn&& read_fn, uint64_t timebase) noexcept {
    CrossplayDigestV2 out{};

    // 1. RNG sub-digest: Gameplay Master PRNG Slot 0 (+0x00..+0x0F), Sub-Mode Slot 2 (+0x20..+0x2F),
    //    and metadata (+0x40..+0x47: initialized + match_counter).
    //    Explicitly excludes Slot 1 (+0x10..+0x1F: cosmetic/visual/UI PRNG skipped under --resim-opt 1
    //    and reseeded from calendar time), Slot 3 (+0x30..+0x3F: personal BGM), and kNwSndRngAddr
    //    (0x1046D910: nw::snd TaskThread audio LCG suppressed under autoSkipDsp=1 / HLE audio).
    uint32_t rng = 0u;
    rng = crc_checked_span(rng, 0xA0u, read_fn, kMasterRngAddr, 0x10u);
    rng = crc_checked_span(rng, 0xA3u, read_fn, kMasterRngAddr + 0x20u, 0x10u);
    rng = crc_checked_span(rng, 0xA1u, read_fn, kMasterRngAddr + 0x40u, 0x08u);
    out.rng_crc = rng;

    // 2. Global sub-digest: deterministic match frame counter (0x10470D14) + MatchResult[8] + NoContest.
    //    Excludes 0x1042B980..0x1042BB7F (platform/OS/nn::act/VPADControlMotor/render static .data).
    (void)timebase;
    uint32_t glob = 0u;
    glob = crc_checked_span(glob, 0x05u, read_fn, kMatchFrameCounterAddr, 4u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t port_base = kMatchResultPortsBase + i * kMatchResultPortStride;
        uint8_t st = 0u;
        uint8_t stocks = 0u;
        const bool has_st = read_fn(port_base + kMatchResultStatusOff, 1u, &st);
        const bool has_sk = read_fn(port_base + kMatchResultStocksOff, 1u, &stocks);
        const uint8_t rec[4]{static_cast<uint8_t>(i), static_cast<uint8_t>(has_st && has_sk), st, stocks};
        glob = crc32(rec, sizeof(rec), glob);
    }
    glob = crc_checked_span(glob, 0x02u, read_fn, kMatchResultNoContestAddr, 1u);
    out.global_crc = glob;

    // 3. Per-fighter sub-digests (values only, zero raw pointer hashing).
    uint32_t fm_ptr = 0u;
    uint32_t raw_slots = 0u;
    if (read_be32(read_fn, kFighterManagerPtrAddr, fm_ptr) && valid_mem2_ptr(fm_ptr) &&
        read_be32(read_fn, fm_ptr + kFmSlotCountOff, raw_slots)) {
        const uint32_t slot_count = std::min<uint32_t>(raw_slots, 8u);
        out.slot_count = static_cast<uint8_t>(slot_count);

        for (uint32_t slot = 0u; slot < slot_count; ++slot) {
            uint32_t entry_ptr = 0u;
            uint8_t entry_state = 0u;
            if (!read_be32(read_fn, fm_ptr + kFmEntriesOff + slot * 4u, entry_ptr) ||
                !valid_mem2_ptr(entry_ptr) ||
                !read_fn(entry_ptr + kEntryStateOff, 1u, &entry_state)) {
                const uint8_t missing[2]{static_cast<uint8_t>(slot), 0u};
                out.fighters_crc[slot] = crc32(missing, sizeof(missing));
                continue;
            }
            const uint8_t slot_hdr[3]{static_cast<uint8_t>(slot), 1u, entry_state};
            uint32_t fc = crc32(slot_hdr, sizeof(slot_hdr));
            if (entry_state == 0u || entry_state == 7u) {
                out.fighters_crc[slot] = fc;
                continue;
            }
            out.active_fighter_mask |= static_cast<uint8_t>(1u << slot);

            fc = crc_checked_span(fc, 0x10u, read_fn, entry_ptr + kEntryDamageOff, 4u);

            uint32_t ctrl_ptr = 0u;
            if (read_be32(read_fn, entry_ptr + kEntryCtrlPtrOff, ctrl_ptr) && valid_mem2_ptr(ctrl_ptr)) {
                fc = crc_checked_span(fc, 0x11u, read_fn, ctrl_ptr + kCtrlButtonsOff, 12u);
            }

            uint32_t fighter_ptr = 0u;
            uint32_t acc_ptr = 0u;
            if (!read_be32(read_fn, entry_ptr + kEntryFighterPtrOff, fighter_ptr) ||
                !valid_mem2_ptr(fighter_ptr) ||
                !read_be32(read_fn, fighter_ptr + kFighterAccessorOff, acc_ptr) ||
                !valid_mem2_ptr(acc_ptr)) {
                const uint8_t no_acc = 0u;
                out.fighters_crc[slot] = crc32(&no_acc, 1u, fc);
                continue;
            }

            uint32_t posture_ptr = 0u;
            if (read_be32(read_fn, acc_ptr + kAccPostureOff, posture_ptr) && valid_mem2_ptr(posture_ptr)) {
                fc = crc_checked_span(fc, 0x20u, read_fn, posture_ptr + 0x10u, 20u);
                fc = crc_checked_span(fc, 0x21u, read_fn, posture_ptr + 0x60u, 4u);
            }

            uint32_t status_ptr = 0u;
            if (read_be32(read_fn, acc_ptr + kAccStatusOff, status_ptr) && valid_mem2_ptr(status_ptr)) {
                // Skip raw MEM2 heap pointers at +0x3C and +0x44; hash status table count (+0x40)
                // and status_kind / prev_status_kind (+0x48..+0x4F) only.
                fc = crc_checked_span(fc, 0x22u, read_fn, status_ptr + 0x40u, 4u);
                fc = crc_checked_span(fc, 0x28u, read_fn, status_ptr + 0x48u, 8u);
            }

            uint32_t kinetic_ptr = 0u;
            if (read_be32(read_fn, acc_ptr + kAccKineticOff, kinetic_ptr) && valid_mem2_ptr(kinetic_ptr)) {
                fc = crc_checked_span(fc, 0x23u, read_fn, kinetic_ptr + 0x10u, 12u);
            }

            uint32_t ground_ptr = 0u;
            if (read_be32(read_fn, acc_ptr + kAccGroundOff, ground_ptr) && valid_mem2_ptr(ground_ptr)) {
                fc = crc_checked_span(fc, 0x24u, read_fn, ground_ptr + 0x80u, 8u);
            }

            uint32_t motion_ptr = 0u;
            if (read_be32(read_fn, acc_ptr + kAccMotionOff, motion_ptr) && valid_mem2_ptr(motion_ptr)) {
                fc = crc_checked_span(fc, 0x25u, read_fn, motion_ptr + 0x38u, 12u);
                fc = crc_checked_span(fc, 0x26u, read_fn, motion_ptr + 0x58u, 4u);
            }

            uint32_t cancel_ptr = 0u;
            if (read_be32(read_fn, acc_ptr + kAccCancelOff, cancel_ptr) && valid_mem2_ptr(cancel_ptr)) {
                fc = crc_checked_span(fc, 0x27u, read_fn, cancel_ptr + 0x0Cu, 8u);
            }
            out.fighters_crc[slot] = fc;
        }
    }

    // 4. Combined 64-bit XXH64 over all canonical sub-digests (endianness-neutral LE encoding).
    Xxh64 h(kCrossplayV2Seed);
    uint8_t summary[42]{};
    auto put_le32 = [&](size_t off, uint32_t v) {
        summary[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        summary[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        summary[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        summary[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    put_le32(0, out.rng_crc);
    put_le32(4, out.global_crc);
    for (size_t i = 0; i < 8u; ++i) put_le32(8u + i * 4u, out.fighters_crc[i]);
    summary[40] = out.active_fighter_mask;
    summary[41] = out.slot_count;
    h.update(summary, sizeof(summary));
    out.combined_xxh64 = h.digest();
    return out;
}

inline const char* format_digest_csv_header() noexcept {
    return "frame,timebase,combined_xxh64,gameplay_crc,rng_crc,global_crc,slot_count,active_mask,f0,f1,f2,f3,f4,f5,f6,f7\n";
}

inline std::string format_digest_csv_row(uint64_t frame,
                                         uint64_t timebase,
                                         const CrossplayDigestV2& d) {
    char buf[256]{};
    std::snprintf(
        buf, sizeof(buf),
        "%llu,%llu,0x%016llx,0x%08x,0x%08x,0x%08x,%u,0x%02x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x\n",
        static_cast<unsigned long long>(frame),
        static_cast<unsigned long long>(timebase),
        static_cast<unsigned long long>(d.combined_xxh64),
        d.gameplay_crc(),
        d.rng_crc,
        d.global_crc,
        static_cast<unsigned>(d.slot_count),
        static_cast<unsigned>(d.active_fighter_mask),
        d.fighters_crc[0], d.fighters_crc[1], d.fighters_crc[2], d.fighters_crc[3],
        d.fighters_crc[4], d.fighters_crc[5], d.fighters_crc[6], d.fighters_crc[7]);
    return std::string(buf);
}

} // namespace wiiunet::smash4
