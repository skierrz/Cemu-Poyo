#pragma once

// Header-only pure deterministic session seed derivation and USA v304 guest PRNG
// constants/expansion shared between Sm4shNet and Cemu-Poyo (Layer 1.5 wiiunet::smash4_compat).
// Zero OS, Cafe OS, or Sm4shNet runtime dependencies.

#include <array>
#include <cstddef>
#include <cstdint>

namespace wiiunet::smash4::seed {

inline constexpr uint64_t kGoldenRatio64 = 0x9E3779B97F4A7C15ull;
inline constexpr uint64_t kDefaultDeterministicSeed = 0x534D3453484E4554ull; // "SM4SHNET"

// Espresso bus-clock / 4 timer rate (62.15625 MHz) and 2020-01-01 base epoch
// (7305 days since 2000-01-01 00:00:00).
inline constexpr uint64_t kTimerHz = 62156250ull;
inline constexpr int64_t kFixedEpochTicks2020 = 7305ll * 86400ll * 62156250ll;
inline constexpr int64_t kBootEpochHalfSpanSeconds = 365ll * 86400ll;

// Exact NTSC 59.94005994 Hz frame tick step: round(62,156,250 * 1001 / 60,000) = 1,036,974.
inline constexpr uint64_t kTicksPerFrameNtsc = 1036974ull;

// Domain separation tags for independent deterministic sub-streams.
inline constexpr uint64_t kDomainBootEpochSec = 0x424F4F5445504F43ull; // "BOOTEPOC"
inline constexpr uint64_t kDomainBootEpochSub = 0x424F4F5453554254ull; // "BOOTSUBT"
inline constexpr uint64_t kDomainHleRng       = 0x484C45524E473031ull; // "HLERNG01"
inline constexpr uint64_t kDomainHleUuid      = 0x484C455555494431ull; // "HLEUUID1"
inline constexpr uint64_t kDomainLegacyExpand = 0x534D34534E455431ull; // "SM4SNET1"
inline constexpr uint64_t kDomainGuestBoot    = 0x4755455354424F44ull ^ 0x10ull; // "GUESTBOT" (0x4755455354424F54)
inline constexpr uint64_t kDomainGuestMatch   = 0x47554553544D5443ull; // "GUESTMTC"
inline constexpr uint64_t kDomainGuestMusic   = 0x47554553544D5553ull; // "GUESTMUS"
inline constexpr uint64_t kDomainGuestSpawn   = 0x4755455354535057ull; // "GUESTSPW"

static_assert(kDomainGuestBoot == 0x4755455354424F54ull);

// Pure SplitMix64 mixing function.
constexpr uint64_t splitmix64(uint64_t x) noexcept {
    uint64_t z = x + kGoldenRatio64;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

constexpr uint64_t nonzero_seed64(uint64_t seed) noexcept {
    return seed != 0ull ? seed : splitmix64(0x53344E5453454544ull);
}

constexpr uint32_t seed_low32_nonzero(uint64_t seed) noexcept {
    const uint32_t lo = static_cast<uint32_t>(seed & 0xFFFFFFFFull);
    if (lo != 0u) return lo;
    const uint32_t hi = static_cast<uint32_t>(seed >> 32);
    if (hi != 0u) return hi;
    return 0x53344E54u;
}

constexpr uint64_t derive_match_seed(uint64_t session_seed, uint32_t match_index) noexcept {
    return splitmix64(session_seed ^ (uint64_t{match_index} * kGoldenRatio64));
}

constexpr uint64_t derive_subseed(uint64_t base_seed, uint64_t domain_tag) noexcept {
    return splitmix64(base_seed ^ (domain_tag * kGoldenRatio64));
}

constexpr uint64_t expand_legacy_rng_seed(uint32_t match_id, uint32_t rng_seed32) noexcept {
    const uint64_t packed = (uint64_t{match_id} << 32) | uint64_t{rng_seed32};
    return nonzero_seed64(splitmix64(packed ^ kDomainLegacyExpand));
}

constexpr int64_t derive_boot_epoch_ticks(uint64_t session_seed) noexcept {
    constexpr uint64_t kFullSpanSeconds = static_cast<uint64_t>(kBootEpochHalfSpanSeconds) * 2ull;
    const uint64_t sec_hash = derive_subseed(session_seed, kDomainBootEpochSec);
    const uint64_t sub_hash = derive_subseed(session_seed, kDomainBootEpochSub);
    const int64_t offset_sec =
        static_cast<int64_t>(sec_hash % kFullSpanSeconds) - kBootEpochHalfSpanSeconds;
    const int64_t sub_ticks = static_cast<int64_t>(sub_hash % kTimerHz);
    return kFixedEpochTicks2020 + offset_sec * static_cast<int64_t>(kTimerHz) + sub_ticks;
}

constexpr std::array<uint8_t, 16> derive_uuid_from_seed(uint64_t session_seed,
                                                        uint64_t domain_tag = 0u) noexcept {
    const uint64_t hi = derive_subseed(session_seed ^ domain_tag, kDomainHleUuid);
    const uint64_t lo = derive_subseed(hi, kDomainHleUuid ^ 0x55554944ull);
    std::array<uint8_t, 16> u{};
    for (size_t i = 0; i < 8u; ++i) {
        u[i] = static_cast<uint8_t>((hi >> (56u - i * 8u)) & 0xFFu);
        u[8u + i] = static_cast<uint8_t>((lo >> (56u - i * 8u)) & 0xFFu);
    }
    u[6] = static_cast<uint8_t>((u[6] & 0x0Fu) | 0x40u); // RFC-4122 v4
    u[8] = static_cast<uint8_t>((u[8] & 0x3Fu) | 0x80u); // RFC-4122 variant 1
    return u;
}

// Verified Smash 4 USA v304 (cross_f.rpx) guest PRNG addresses & 4-word PPC signatures.
inline constexpr uint32_t kGuestTrackedRamLimit = 0x50000000u;
inline constexpr uint32_t kGuestMasterRngAddr = 0x105759C0u;
inline constexpr uint32_t kGuestMasterRngSize = 0x48u;
inline constexpr uint32_t kGuestMasterSlotStride = 0x10u;
inline constexpr uint32_t kGuestMasterInitFlagOff = 0x40u;
inline constexpr uint32_t kGuestMasterMatchCntOff = 0x44u;
inline constexpr uint32_t kGuestNwSndRngAddr = 0x1046D910u;

inline constexpr uint32_t kGuestClockSeedHelperVa = 0x033740D8u;
inline constexpr std::array<uint32_t, 4> kSigClockSeedHelper = {
    0x7C0802A6u, 0x90010004u, 0x9421FFF0u, 0x38610008u};

inline constexpr uint32_t kGuestMasterSeederVa = 0x0337413Cu;
inline constexpr std::array<uint32_t, 4> kSigMasterSeeder = {
    0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93A1000Cu};

inline constexpr uint32_t kGuestSlot1ReseedVa = 0x0337436Cu;
inline constexpr std::array<uint32_t, 4> kSigSlot1Reseed = {
    0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u};

inline constexpr uint32_t kGuestMatchStartSeedVa = 0x02D87E00u;
inline constexpr std::array<uint32_t, 4> kSigMatchStartSeed = {
    0x3C601057u, 0x386359C0u, 0x485EC334u, 0x3D601057u};

struct GuestRngTraceTarget {
    uint32_t va;
    std::array<uint32_t, 4> sig4;
};

inline constexpr std::array<GuestRngTraceTarget, 6> kGuestRngTraceTargets = {{
    {0x02AB9A60u, {0x3D601057u, 0x396B59C0u, 0x800B0000u, 0x818B000Cu}},
    {0x02AB9AA8u, {0x3D801057u, 0x850C59C0u, 0x800C000Cu, 0x550B5828u}},
    {0x02D87E54u, {0x3D401057u, 0x840A59C0u, 0x816A000Cu, 0x54065828u}},
    {0x02D87EA4u, {0x9421FFE8u, 0x3D401057u, 0x840A59C0u, 0x3CE01012u}},
    {0x026A7410u, {0x3D201057u, 0x840959C0u, 0x7CE32050u, 0x8169000Cu}},
    {0x026A8598u, {0x9421FFE8u, 0x3D401057u, 0x840A59C0u, 0x3D604330u}},
}};

struct Xorshift128State {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t z = 0;
    uint32_t w = 0;
};

// Exact Knuth 0x6C078965 expansion used by Smash 4's Xorshift128 slots.
constexpr Xorshift128State expand_smash_xorshift128(uint32_t seed) noexcept {
    const uint32_t s = (seed != 0u) ? seed : 0x53344E54u;
    constexpr uint32_t kMul = 0x6C078965u;
    const uint32_t x = kMul * (s ^ (s >> 30));
    const uint32_t y = kMul * (x ^ (x >> 30)) + 1u;
    const uint32_t z = kMul * (y ^ (y >> 30)) + 2u;
    const uint32_t w = kMul * (z ^ (z >> 30)) + 3u;
    return {x, y, z, w};
}

constexpr uint32_t derive_clock_seed_ms_of_day(uint64_t seed64) noexcept {
    return static_cast<uint32_t>(derive_subseed(seed64, kDomainGuestBoot ^ 0x4D534459ull) % 86400000ull);
}

template <typename ReadFn>
inline bool verify_guest_sig4_read(ReadFn&& read_fn,
                                   uint32_t va,
                                   const std::array<uint32_t, 4>& sig4) noexcept {
    uint8_t buf[16]{};
    if (!read_fn(va, 16u, buf)) return false;
    for (size_t i = 0; i < 4u; ++i) {
        const uint32_t w = (static_cast<uint32_t>(buf[i * 4u + 0u]) << 24) |
                           (static_cast<uint32_t>(buf[i * 4u + 1u]) << 16) |
                           (static_cast<uint32_t>(buf[i * 4u + 2u]) << 8) |
                           static_cast<uint32_t>(buf[i * 4u + 3u]);
        if (w != sig4[i]) return false;
    }
    return true;
}

template <typename ReadFn>
inline bool verify_v304_prng_signatures(ReadFn&& read_fn) noexcept {
    return verify_guest_sig4_read(read_fn, kGuestClockSeedHelperVa, kSigClockSeedHelper) &&
           verify_guest_sig4_read(read_fn, kGuestMasterSeederVa, kSigMasterSeeder) &&
           verify_guest_sig4_read(read_fn, kGuestSlot1ReseedVa, kSigSlot1Reseed) &&
           verify_guest_sig4_read(read_fn, kGuestMatchStartSeedVa, kSigMatchStartSeed);
}

} // namespace wiiunet::smash4::seed
