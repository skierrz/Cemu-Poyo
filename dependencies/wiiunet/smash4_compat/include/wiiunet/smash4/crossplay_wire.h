#pragma once

// Layer 1.5 Smash 4 USA v304 crossplay wire & gameplay-parity codecs shared with sm4shnet-jit:
// - S4M2 custom Mii sync (116B BE + IEEE CRC-32 + FFLStoreData CRC-16 + 64/64 default size enforcement)
// - S4AB handshake AppBlob bundle (S4CP + S4M2, <= 256B, carried via wiiunet::HandshakeConfig::local_app_blob)
// - S4RR custom room ruleset (24B LE + IEEE CRC-32)
// - S4RQ room rotation roster queue (36B LE + IEEE CRC-32)
// - USA v304 MatchPlayerSetup neutral equipment enforcement (+0x1D8..+0x29C = 1.0f BE 0x3F800000,
//   +0x1D4..+0x1D6 = 0xFF, custom specials +0x1D0..+0x1D3 clamped to 0..2 or zeroed to 1111)
// - Confirmed-input LRAS (L+R+A+Start, se_id = 0x13), Salty Runback (+Y), and MatchResult reporting
//
// Strictly C++20 STL headers only; zero OS or Cafe OS runtime dependencies.

#include "wiiunet/crc32.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/smash4/hpad_policy.h"
#include "wiiunet/smash4/session_seed.h"
#include "wiiunet/wire_io.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wiiunet::smash4::wire_ext {

// ---------------------------------------------------------------------------
// Wire Magics & Protocol Constants (bit-exact with sm4shnet-jit)
// ---------------------------------------------------------------------------

inline constexpr uint32_t kControlProfileWireMagic = 0x53344350u; // "S4CP" BE
inline constexpr uint32_t kMiiSyncWireMagic = 0x53344D32u;        // "S4M2" BE
inline constexpr uint8_t kMiiSyncWireVersion = 1u;
inline constexpr size_t kMiiSyncWireBytes = 116u;                 // 0x74 bytes
inline constexpr uint8_t kMiiSyncFlagCustomSize = 0x01u;
inline constexpr uint8_t kMiiSyncValidFlagsMask = kMiiSyncFlagCustomSize;

inline constexpr uint32_t kAppBlobBundleMagic = 0x53344142u;      // "S4AB" BE
inline constexpr uint8_t kAppBlobBundleVersion = 1u;
inline constexpr size_t kAppBlobBundleHeaderBytes = 8u;
inline constexpr size_t kMaxAppBlobBytes = 256u;

inline constexpr uint32_t kCustomRoomRulesetMagic = 0x52523453u;  // "S4RR" LE
inline constexpr uint8_t kCustomRoomRulesetVersion = 1u;
inline constexpr size_t kCustomRoomRulesetWireBytes = 24u;
inline constexpr uint8_t kCustomRoomMaxWinStreak = 20u;

inline constexpr uint32_t kRoomRosterMagic = 0x51523453u;         // "S4RQ" LE
inline constexpr uint8_t kRoomRosterVersion = 1u;
inline constexpr size_t kRoomRosterWireBytes = 36u;

// FFLStoreData (Ver3StoreData, 96 bytes) & Mii Fighter constraints
inline constexpr size_t kFflStoreDataSize = 96u;
inline constexpr uint8_t kMiiClassBrawler = 0u;
inline constexpr uint8_t kMiiClassSwordfighter = 1u;
inline constexpr uint8_t kMiiClassGunner = 2u;
inline constexpr uint8_t kStandardMiiHeight = 64u;
inline constexpr uint8_t kStandardMiiWeight = 64u;
inline constexpr uint8_t kMaxMiiSizeValue = 127u;
inline constexpr uint16_t kMaxMiiHatId = 97u;
inline constexpr uint16_t kMaxMiiOutfitId = 124u;
inline constexpr uint8_t kMaxMiiVoiceId = 4u;
inline constexpr uint8_t kMaxMiiFavColor = 11u;

// Ruleset bitmask constants (bit-exact with sm4shnet-jit match_setup.h)
inline constexpr uint32_t kRuleItemsOn = (1u << 0);
inline constexpr uint32_t kRuleTeamsOn = (1u << 1);
inline constexpr uint32_t kRuleTeamAttack = (1u << 2);
inline constexpr uint32_t kRuleHazardsOn = (1u << 3);
inline constexpr uint32_t kRuleCustomsOn = (1u << 4);
inline constexpr uint32_t kRulePauseAllowed = (1u << 5);
inline constexpr uint32_t kRuleSkipResults = (1u << 6);
inline constexpr uint32_t kRuleSdPenalty2 = (1u << 7);
inline constexpr uint32_t kRuleStamina = (1u << 8);
inline constexpr uint32_t kRuleTeamColorsForced = (1u << 9);
inline constexpr uint32_t kRuleAlternateStages = (1u << 10);
inline constexpr uint32_t kRuleStockControl = (1u << 11);
inline constexpr uint32_t kRuleCustomMiiSize = (1u << 12);
inline constexpr uint32_t kRuleValidMask = 0x00001FFFu;
inline constexpr uint32_t kExplicitCustomRoomBitsMask =
    kRuleItemsOn | kRuleTeamsOn | kRuleTeamAttack | kRuleCustomsOn | kRuleCustomMiiSize;

inline constexpr uint8_t kMatchTeamNone = 0xFFu;

// Verified USA v304 MatchPlayerSetup & equipment multiplier constants
inline constexpr uint32_t kVaApplyCustomEquipAndSpecials = 0x03012270u;
inline constexpr uint32_t kVaClearEquipmentStats = 0x03012BE0u;
inline constexpr uint32_t kAddrMatchPlayerSetupBase = 0x10472888u;
inline constexpr uint32_t kMatchPlayerSetupStride = 0x3A0u;
inline constexpr uint32_t kMpCustomSpecialsOff = 0x1D0u; // u8[4]: 0..2 = 1..3
inline constexpr uint32_t kMpEquipBonusOff = 0x1D4u;     // u8[3]: 0xFF = none
inline constexpr uint32_t kMpEquipStatsStartOff = 0x1D8u;// f32[50]: +0x1D8..+0x29C (0xC8 bytes)
inline constexpr uint32_t kMpEquipStatsFloatCount = 50u;
inline constexpr uint32_t kMpEquipStatsBytes = kMpEquipStatsFloatCount * 4u;
inline constexpr uint32_t kMpEquipNeutralStatBe32 = 0x3F800000u; // IEEE-754 +1.0f BE (NEVER 0.0f!)

// Verified USA v304 LRAS / Salty Runback / MatchResult constants
inline constexpr uint32_t kSeIdPauseQuitConfirm = 0x13u; // Native Pause/Quit confirm chime (SE_FIXED_L)
inline constexpr uint8_t kNoContestReasonLras = 9u;
inline constexpr uint16_t kLrasButtonMask = static_cast<uint16_t>(
    kBtnL | kBtnR | kBtnA | kBtnStart);
inline constexpr uint16_t kRunbackLateButtonMask = static_cast<uint16_t>(
    kBtnL | kBtnR | kBtnY);
inline constexpr uint16_t kRunbackFullButtonMask = static_cast<uint16_t>(
    kLrasButtonMask | kBtnY);
inline constexpr int32_t kRunbackLateWindowFrames = 10;

// GameSetupAction kinds carried over wiiunet::PacketType::kGameSetupAction (12).
// Aligned verbatim with 4glory-jit GameSetupActionKind (1..16) + crossplay match actions (19..21).
inline constexpr uint8_t kSetupActionCharCommit = 1u;
inline constexpr uint8_t kSetupActionCharUnlock = 2u;
inline constexpr uint8_t kSetupActionCharReveal = 3u;
inline constexpr uint8_t kSetupActionStageStrike = 4u;
inline constexpr uint8_t kSetupActionStageBan = 5u;
inline constexpr uint8_t kSetupActionStagePick = 6u;
inline constexpr uint8_t kSetupActionReadyUp = 7u;
inline constexpr uint8_t kSetupActionPingVote = 8u;
inline constexpr uint8_t kSetupActionCancel = 9u;
inline constexpr uint8_t kSetupActionRecoveryReady = 10u;
inline constexpr uint8_t kSetupActionRecoverySolved = 11u;
inline constexpr uint8_t kSetupActionActionAck = 12u;
inline constexpr uint8_t kSetupActionChatMessage = 13u;
inline constexpr uint8_t kSetupActionRoomRuleset = 14u;     // 0x0E: 24B "S4RR" core room rules
inline constexpr uint8_t kSetupActionRoomRoster = 15u;      // 0x0F: 36B "S4RQ" room roster/queue
inline constexpr uint8_t kSetupActionRoomNativeRules = 16u; // 0x10: 56B "S4RN" native rules sidecar
inline constexpr uint8_t kSetupActionLrasForfeit = 0x13u;
inline constexpr uint8_t kSetupActionSaltyRunback = 0x14u;
inline constexpr uint8_t kSetupActionMatchResult = 0x15u;

// ---------------------------------------------------------------------------
// Native Room Rules Extended Sidecar ("S4RN" v1, exact 56-byte wire record)
// Wire-identical to 4glory-jit runtime/src/net/match_setup.cpp:1056-1190.
// ---------------------------------------------------------------------------
inline constexpr uint32_t kNativeRoomRulesExtMagic = 0x4E523453u; // "S4RN" LE
inline constexpr uint8_t kNativeRoomRulesExtVersion = 1u;
inline constexpr size_t kNativeRoomRulesExtWireBytes = 56u;
inline constexpr uint8_t kNativeRoomRulesExtFlagScoreDisplay = (1u << 0);
inline constexpr uint8_t kNativeRoomRulesExtFlagDamageGauge = (1u << 1);

struct NativeRoomRulesExtended {
    uint8_t version = kNativeRoomRulesExtVersion;
    uint8_t style = 1u; // 0=Time, 1=Stock, 2=Coin
    uint8_t item_frequency = 0u; // 0=Off, 1=Low, 2=Medium, 3=High
    bool score_display = false;
    bool damage_gauge = true;
    std::array<uint32_t, 3> item_switch_mask{0u, 0u, 0u};
    std::array<uint32_t, 4> stage_switch_mask_a{0u, 0u, 0u, 0u};
    std::array<uint32_t, 4> stage_switch_mask_b{0u, 0u, 0u, 0u};

    bool operator==(const NativeRoomRulesExtended&) const = default;
};

inline bool validate_native_room_rules_extended(const NativeRoomRulesExtended& ext) noexcept {
    if (ext.version != kNativeRoomRulesExtVersion) return false;
    if (ext.style > 2u) return false;
    if (ext.item_frequency > 3u) return false;
    return true;
}

inline bool encode_native_room_rules_extended(const NativeRoomRulesExtended& ext,
                                              uint8_t* dst,
                                              size_t cap,
                                              size_t& out_len) noexcept {
    out_len = 0u;
    if (dst == nullptr || cap < kNativeRoomRulesExtWireBytes) return false;
    if (!validate_native_room_rules_extended(ext)) return false;
    uint8_t flags = 0u;
    if (ext.score_display) flags |= kNativeRoomRulesExtFlagScoreDisplay;
    if (ext.damage_gauge) flags |= kNativeRoomRulesExtFlagDamageGauge;

    wiiunet::wire::WireWriter wr(dst, cap);
    if (!wr.write_u32_le(kNativeRoomRulesExtMagic) ||
        !wr.write_u8(ext.version) ||
        !wr.write_u8(ext.style) ||
        !wr.write_u8(ext.item_frequency) ||
        !wr.write_u8(flags)) {
        return false;
    }
    for (uint32_t w : ext.item_switch_mask) {
        if (!wr.write_u32_le(w)) return false;
    }
    for (uint32_t w : ext.stage_switch_mask_a) {
        if (!wr.write_u32_le(w)) return false;
    }
    for (uint32_t w : ext.stage_switch_mask_b) {
        if (!wr.write_u32_le(w)) return false;
    }
    const uint32_t crc = wiiunet::crc32(dst, wr.pos(), 0u);
    if (!wr.write_u32_le(crc) || wr.pos() != kNativeRoomRulesExtWireBytes) return false;
    out_len = wr.pos();
    return true;
}

inline bool decode_native_room_rules_extended(const uint8_t* data,
                                              size_t len,
                                              NativeRoomRulesExtended& out) noexcept {
    if (data == nullptr || len != kNativeRoomRulesExtWireBytes) return false;
    const uint32_t expected_crc = wiiunet::wire::rd_u32_le(data + kNativeRoomRulesExtWireBytes - 4u);
    if (wiiunet::crc32(data, kNativeRoomRulesExtWireBytes - 4u, 0u) != expected_crc) return false;

    wiiunet::wire::WireReader rd(data, len - 4u);
    uint32_t magic = 0u;
    uint8_t ver = 0u, style = 0u, freq = 0u, flags = 0u;
    if (!rd.read_u32_le(magic) || magic != kNativeRoomRulesExtMagic) return false;
    if (!rd.read_u8(ver) || !rd.read_u8(style) || !rd.read_u8(freq) || !rd.read_u8(flags)) return false;

    NativeRoomRulesExtended parsed{};
    parsed.version = ver;
    parsed.style = style;
    parsed.item_frequency = freq;
    parsed.score_display = (flags & kNativeRoomRulesExtFlagScoreDisplay) != 0u;
    parsed.damage_gauge = (flags & kNativeRoomRulesExtFlagDamageGauge) != 0u;
    for (uint32_t& w : parsed.item_switch_mask) {
        if (!rd.read_u32_le(w)) return false;
    }
    for (uint32_t& w : parsed.stage_switch_mask_a) {
        if (!rd.read_u32_le(w)) return false;
    }
    for (uint32_t& w : parsed.stage_switch_mask_b) {
        if (!rd.read_u32_le(w)) return false;
    }
    if (!validate_native_room_rules_extended(parsed)) return false;
    out = parsed;
    return true;
}

// ---------------------------------------------------------------------------
// FFLStoreData CRC-16 & S4M2 / S4AB Custom Mii Wire Codec
// ---------------------------------------------------------------------------

inline bool verify_ffl_store_data_crc16(const uint8_t* ffl_data, size_t len) noexcept {
    if (ffl_data == nullptr || len < kFflStoreDataSize) return false;
    uint32_t crc = 0u;
    for (size_t i = 0u; i < kFflStoreDataSize; ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            crc <<= 1u;
            if ((crc & 0x10000u) != 0u) {
                crc ^= 0x11021u;
            }
        }
        crc ^= static_cast<uint32_t>(ffl_data[i]);
    }
    return (crc & 0xFFFFu) == 0u;
}

inline void stamp_ffl_store_data_crc16(uint8_t* ffl_data, size_t len) noexcept {
    if (ffl_data == nullptr || len < kFflStoreDataSize) return;
    ffl_data[0x5Eu] = 0u;
    ffl_data[0x5Fu] = 0u;
    uint32_t crc = 0u;
    for (size_t i = 0u; i < kFflStoreDataSize; ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            crc <<= 1u;
            if ((crc & 0x10000u) != 0u) {
                crc ^= 0x11021u;
            }
        }
        crc ^= static_cast<uint32_t>(ffl_data[i]);
    }
    const uint16_t final_crc = static_cast<uint16_t>(crc & 0xFFFFu);
    ffl_data[0x5Eu] = static_cast<uint8_t>((final_crc >> 8u) & 0xFFu);
    ffl_data[0x5Fu] = static_cast<uint8_t>(final_crc & 0xFFu);
}

inline uint8_t extract_ffl_fav_color(const uint8_t* ffl_data) noexcept {
    if (ffl_data == nullptr) return 0u;
    const uint16_t info = static_cast<uint16_t>(
        static_cast<uint16_t>(ffl_data[0x18u]) |
        (static_cast<uint16_t>(ffl_data[0x19u]) << 8u));
    const uint8_t col = static_cast<uint8_t>((info >> 10u) & 0x0Fu);
    return (col <= kMaxMiiFavColor) ? col : 0u;
}

inline bool apply_mii_size_to_store_data(uint8_t* ffl_data,
                                         size_t len,
                                         uint8_t height,
                                         uint8_t weight) noexcept {
    if (ffl_data == nullptr || len < kFflStoreDataSize) return false;
    ffl_data[0x2Eu] = std::min<uint8_t>(height, kMaxMiiSizeValue);
    ffl_data[0x2Fu] = std::min<uint8_t>(weight, kMaxMiiSizeValue);
    stamp_ffl_store_data_crc16(ffl_data, len);
    return verify_ffl_store_data_crc16(ffl_data, len);
}

inline bool validate_ffl_store_data(const uint8_t* ffl_data, size_t len) noexcept {
    if (ffl_data == nullptr || len < kFflStoreDataSize) return false;
    if (!verify_ffl_store_data_crc16(ffl_data, len)) return false;

    const uint8_t version = ffl_data[0x00u];
    const uint8_t region_move = (ffl_data[0x01u] >> 2u) & 0x03u;
    const uint8_t font_region = (ffl_data[0x01u] >> 4u) & 0x03u;
    const uint8_t page_index = ffl_data[0x02u] & 0x0Fu;
    const uint8_t slot_index = (ffl_data[0x02u] >> 4u) & 0x0Fu;
    const uint8_t birth_platform = (ffl_data[0x03u] >> 4u) & 0x07u;
    if (version != 3u || birth_platform < 1u || birth_platform > 7u ||
        region_move > 3u || font_region > 3u || page_index > 9u || slot_index > 9u) {
        return false;
    }

    bool create_id_nonzero = false;
    for (size_t i = 0u; i < 10u; ++i) {
        if (ffl_data[0x0Cu + i] != 0u) create_id_nonzero = true;
    }
    if (!create_id_nonzero || (ffl_data[0x0Cu] & 0x80u) == 0u) return false;

    if (ffl_data[0x2Eu] > kMaxMiiSizeValue || ffl_data[0x2Fu] > kMaxMiiSizeValue) return false;
    const uint16_t info = static_cast<uint16_t>(
        static_cast<uint16_t>(ffl_data[0x18u]) |
        (static_cast<uint16_t>(ffl_data[0x19u]) << 8u));
    if (((info >> 10u) & 0x0Fu) > kMaxMiiFavColor) return false;
    return true;
}

inline const char* default_mii_class_ascii_name(uint8_t mii_class) noexcept {
    switch (mii_class) {
    case kMiiClassBrawler: return "Brawler";
    case kMiiClassSwordfighter: return "Swordfghtr";
    case kMiiClassGunner: return "Gunner";
    default: return "Mii";
    }
}

inline void sanitize_ffl_le_utf16_ascii(uint8_t* field20, const char* fallback_ascii) noexcept {
    if (field20 == nullptr) return;
    char cleaned[10]{};
    size_t out_n = 0u;
    for (size_t i = 0u; i < 10u; ++i) {
        const uint16_t cu = static_cast<uint16_t>(
            static_cast<uint16_t>(field20[i * 2u]) |
            (static_cast<uint16_t>(field20[i * 2u + 1u]) << 8u));
        if (cu == 0u) break;
        if (cu >= 0x20u && cu <= 0x7Eu && cu != '%') {
            cleaned[out_n++] = static_cast<char>(cu);
        }
    }
    if (out_n == 0u && fallback_ascii != nullptr) {
        while (out_n < 10u && fallback_ascii[out_n] != '\0') {
            cleaned[out_n] = fallback_ascii[out_n];
            ++out_n;
        }
    }
    std::memset(field20, 0, 20u);
    for (size_t i = 0u; i < out_n; ++i) {
        field20[i * 2u] = static_cast<uint8_t>(cleaned[i]);
        field20[i * 2u + 1u] = 0u;
    }
}

struct CustomMiiSyncRecord {
    std::array<uint8_t, kFflStoreDataSize> ffl_store_data{};
    uint8_t mii_class = kMiiClassBrawler;
    uint8_t voice = 0u;
    uint16_t hat_id = 0u;
    uint16_t outfit_id = 0u;
    uint8_t fav_color = 0u;
    uint8_t flags = 0u;

    bool has_custom_size() const noexcept { return (flags & kMiiSyncFlagCustomSize) != 0u; }
    uint8_t height() const noexcept { return ffl_store_data[0x2Eu]; }
    uint8_t weight() const noexcept { return ffl_store_data[0x2Fu]; }

    bool operator==(const CustomMiiSyncRecord&) const = default;
};

// Builds a minimal valid Ver3 FFLStoreData buffer (64/64 default competitive size) for tests/fallbacks.
inline bool build_canonical_default_mii_record(uint8_t mii_class,
                                               CustomMiiSyncRecord& out) noexcept {
    if (mii_class > kMiiClassGunner) return false;
    out = CustomMiiSyncRecord{};
    auto& d = out.ffl_store_data;
    d.fill(0u);
    static constexpr std::array<uint8_t, 3> kFavColors = {0u, 5u, 2u};
    const uint8_t fav = kFavColors[mii_class];

    d[0x00u] = 3u;                                     // Ver3
    d[0x03u] = static_cast<uint8_t>(4u << 4u);         // birth_platform = Wii U (4)
    d[0x0Cu] = static_cast<uint8_t>(0x80u | mii_class);// normal Mii create_id (bit 7 set)
    d[0x0Du] = static_cast<uint8_t>(0x41u + mii_class);
    const uint16_t info = static_cast<uint16_t>((static_cast<uint16_t>(fav) << 10u) |
                                                ((mii_class == kMiiClassGunner) ? 1u : 0u));
    d[0x18u] = static_cast<uint8_t>(info & 0xFFu);
    d[0x19u] = static_cast<uint8_t>((info >> 8u) & 0xFFu);
    sanitize_ffl_le_utf16_ascii(d.data() + 0x1Au, default_mii_class_ascii_name(mii_class));
    d[0x2Eu] = kStandardMiiHeight;
    d[0x2Fu] = kStandardMiiWeight;
    stamp_ffl_store_data_crc16(d.data(), d.size());

    out.mii_class = mii_class;
    out.fav_color = fav;
    out.flags = 0u;
    return validate_ffl_store_data(d.data(), d.size());
}

inline bool sanitize_custom_mii_sync_record(CustomMiiSyncRecord& rec,
                                            bool allow_custom_size = false) noexcept {
    if (rec.mii_class > kMiiClassGunner || rec.voice > kMaxMiiVoiceId ||
        rec.hat_id > kMaxMiiHatId || rec.outfit_id > kMaxMiiOutfitId ||
        rec.fav_color > kMaxMiiFavColor) {
        return false;
    }
    if (!validate_ffl_store_data(rec.ffl_store_data.data(), rec.ffl_store_data.size())) {
        return false;
    }

    rec.ffl_store_data[0x16u] = 0u;
    rec.ffl_store_data[0x17u] = 0u;
    rec.ffl_store_data[0x5Cu] = 0u;
    rec.ffl_store_data[0x5Du] = 0u;

    uint16_t info_word = static_cast<uint16_t>(
        static_cast<uint16_t>(rec.ffl_store_data[0x18u]) |
        (static_cast<uint16_t>(rec.ffl_store_data[0x19u]) << 8u));
    info_word = static_cast<uint16_t>((info_word & 0x43FFu) |
                                      (static_cast<uint16_t>(rec.fav_color & 0x0Fu) << 10u));
    rec.ffl_store_data[0x18u] = static_cast<uint8_t>(info_word & 0xFFu);
    rec.ffl_store_data[0x19u] = static_cast<uint8_t>((info_word >> 8u) & 0xFFu);

    sanitize_ffl_le_utf16_ascii(rec.ffl_store_data.data() + 0x1Au,
                                default_mii_class_ascii_name(rec.mii_class));
    sanitize_ffl_le_utf16_ascii(rec.ffl_store_data.data() + 0x48u, nullptr);

    uint8_t height = kStandardMiiHeight;
    uint8_t weight = kStandardMiiWeight;
    if (allow_custom_size) {
        height = std::min<uint8_t>(rec.ffl_store_data[0x2Eu], kMaxMiiSizeValue);
        weight = std::min<uint8_t>(rec.ffl_store_data[0x2Fu], kMaxMiiSizeValue);
        if (height != kStandardMiiHeight || weight != kStandardMiiWeight) {
            rec.flags |= kMiiSyncFlagCustomSize;
        } else {
            rec.flags &= static_cast<uint8_t>(~kMiiSyncFlagCustomSize);
        }
    } else {
        rec.flags &= static_cast<uint8_t>(~kMiiSyncFlagCustomSize);
    }
    if (!apply_mii_size_to_store_data(rec.ffl_store_data.data(), rec.ffl_store_data.size(),
                                      height, weight)) {
        return false;
    }
    return validate_ffl_store_data(rec.ffl_store_data.data(), rec.ffl_store_data.size());
}

inline bool encode_custom_mii_sync_wire(const CustomMiiSyncRecord& rec,
                                        std::vector<uint8_t>& out,
                                        bool allow_custom_size = false) {
    out.clear();
    CustomMiiSyncRecord clean = rec;
    if (!sanitize_custom_mii_sync_record(clean, allow_custom_size)) return false;

    out.assign(kMiiSyncWireBytes, 0u);
    wire::write_u32_be(out.data() + 0x00u, kMiiSyncWireMagic);
    out[0x04u] = kMiiSyncWireVersion;
    out[0x05u] = clean.flags;
    out[0x06u] = clean.mii_class;
    out[0x07u] = clean.voice;
    wire::write_u16_be(out.data() + 0x08u, clean.hat_id);
    wire::write_u16_be(out.data() + 0x0Au, clean.outfit_id);
    out[0x0Cu] = clean.fav_color;
    out[0x0Du] = 0u;
    out[0x0Eu] = 0u;
    out[0x0Fu] = 0u;
    std::memcpy(out.data() + 0x10u, clean.ffl_store_data.data(), kFflStoreDataSize);
    const uint32_t crc = wiiunet::crc32(out.data(), 0x70u, 0u);
    wire::write_u32_be(out.data() + 0x70u, crc);
    return true;
}

inline bool decode_custom_mii_sync_wire(const uint8_t* data,
                                        size_t len,
                                        CustomMiiSyncRecord& out,
                                        bool allow_custom_size = false) noexcept {
    out = CustomMiiSyncRecord{};
    if (data == nullptr || len != kMiiSyncWireBytes) return false;
    if (wire::rd_u32_be(data + 0x00u) != kMiiSyncWireMagic) return false;
    if (data[0x04u] != kMiiSyncWireVersion) return false;
    if ((data[0x05u] & ~kMiiSyncValidFlagsMask) != 0u) return false;
    if (data[0x0Du] != 0u || data[0x0Eu] != 0u || data[0x0Fu] != 0u) return false;

    const uint32_t wire_crc = wire::rd_u32_be(data + 0x70u);
    const uint32_t actual_crc = wiiunet::crc32(data, 0x70u, 0u);
    if (wire_crc != actual_crc) return false;

    CustomMiiSyncRecord rec{};
    rec.flags = data[0x05u];
    rec.mii_class = data[0x06u];
    rec.voice = data[0x07u];
    rec.hat_id = wire::rd_u16_be(data + 0x08u);
    rec.outfit_id = wire::rd_u16_be(data + 0x0Au);
    rec.fav_color = data[0x0Cu];
    std::memcpy(rec.ffl_store_data.data(), data + 0x10u, kFflStoreDataSize);

    if (rec.mii_class > kMiiClassGunner || rec.voice > kMaxMiiVoiceId ||
        rec.hat_id > kMaxMiiHatId || rec.outfit_id > kMaxMiiOutfitId ||
        rec.fav_color > kMaxMiiFavColor) {
        return false;
    }
    if (!validate_ffl_store_data(rec.ffl_store_data.data(), rec.ffl_store_data.size())) {
        return false;
    }
    if (extract_ffl_fav_color(rec.ffl_store_data.data()) != rec.fav_color) {
        return false;
    }
    if (!sanitize_custom_mii_sync_record(rec, allow_custom_size)) {
        return false;
    }
    out = rec;
    return true;
}

struct DecodedHandshakeAppBlob {
    bool has_s4cp = false;
    std::vector<uint8_t> s4cp_wire;
    bool has_custom_mii = false;
    CustomMiiSyncRecord custom_mii{};
};

inline bool encode_handshake_app_blob(const std::vector<uint8_t>* s4cp_wire,
                                      const CustomMiiSyncRecord* custom_mii,
                                      std::vector<uint8_t>& out,
                                      bool allow_custom_size = false) {
    out.clear();
    const bool has_s4cp = (s4cp_wire != nullptr && !s4cp_wire->empty());
    std::vector<uint8_t> s4m2_wire;
    const bool has_s4m2 = (custom_mii != nullptr);
    if (has_s4m2) {
        if (!encode_custom_mii_sync_wire(*custom_mii, s4m2_wire, allow_custom_size)) {
            return false;
        }
    }
    if (!has_s4cp && !has_s4m2) return true;
    if (has_s4cp && !has_s4m2) {
        if (s4cp_wire->size() > kMaxAppBlobBytes) return false;
        out = *s4cp_wire;
        return true;
    }
    if (!has_s4cp && has_s4m2) {
        out = std::move(s4m2_wire);
        return true;
    }

    const size_t total = kAppBlobBundleHeaderBytes + s4cp_wire->size() + s4m2_wire.size();
    if (total > kMaxAppBlobBytes) return false;
    out.resize(total, 0u);
    wire::write_u32_be(out.data() + 0x00u, kAppBlobBundleMagic);
    out[0x04u] = kAppBlobBundleVersion;
    out[0x05u] = 0u;
    wire::write_u16_be(out.data() + 0x06u, static_cast<uint16_t>(s4cp_wire->size()));
    std::memcpy(out.data() + kAppBlobBundleHeaderBytes, s4cp_wire->data(), s4cp_wire->size());
    std::memcpy(out.data() + kAppBlobBundleHeaderBytes + s4cp_wire->size(),
                s4m2_wire.data(), s4m2_wire.size());
    return true;
}

inline bool decode_handshake_app_blob(const uint8_t* data,
                                      size_t len,
                                      DecodedHandshakeAppBlob& out,
                                      bool allow_custom_size = false) {
    out = DecodedHandshakeAppBlob{};
    if (data == nullptr || len == 0u) return true;
    if (len < 4u || len > kMaxAppBlobBytes) return false;

    const uint32_t magic = wire::rd_u32_be(data);
    if (magic == kControlProfileWireMagic) {
        out.has_s4cp = true;
        out.s4cp_wire.assign(data, data + len);
        return true;
    }
    if (magic == kMiiSyncWireMagic) {
        if (!decode_custom_mii_sync_wire(data, len, out.custom_mii, allow_custom_size)) {
            return false;
        }
        out.has_custom_mii = true;
        return true;
    }
    if (magic == kAppBlobBundleMagic) {
        if (len < kAppBlobBundleHeaderBytes) return false;
        if (data[0x04u] != kAppBlobBundleVersion || data[0x05u] != 0u) return false;
        const uint16_t s4cp_len = wire::rd_u16_be(data + 0x06u);
        if (kAppBlobBundleHeaderBytes + size_t{s4cp_len} > len) return false;
        const size_t rem = len - (kAppBlobBundleHeaderBytes + size_t{s4cp_len});
        if (rem != 0u && rem != kMiiSyncWireBytes) return false;

        if (s4cp_len > 0u) {
            if (s4cp_len < 4u ||
                wire::rd_u32_be(data + kAppBlobBundleHeaderBytes) != kControlProfileWireMagic) {
                return false;
            }
            out.has_s4cp = true;
            out.s4cp_wire.assign(data + kAppBlobBundleHeaderBytes,
                                 data + kAppBlobBundleHeaderBytes + s4cp_len);
        }
        if (rem == kMiiSyncWireBytes) {
            CustomMiiSyncRecord mii{};
            if (decode_custom_mii_sync_wire(data + kAppBlobBundleHeaderBytes + s4cp_len,
                                            rem, mii, allow_custom_size)) {
                out.has_custom_mii = true;
                out.custom_mii = mii;
            }
        }
        return out.has_s4cp || out.has_custom_mii;
    }
    return false;
}

// ---------------------------------------------------------------------------
// S4RR Custom Room Ruleset (24B LE + IEEE CRC-32, exact sm4shnet-jit parity)
// ---------------------------------------------------------------------------

enum class RoomMatchFormat : uint8_t {
    kSingles1v1 = 0,
    kDoubles2v2 = 1,
    kFfa3P = 2,
    kFfa4P = 3,
};

enum class RoomStagePolicy : uint8_t {
    kRandomLegalPool = 0,
    kHostPick = 1,
    kLoserPick = 2,
    kTurnBasedStrike = 3,
    kOmegaOnly = 4,
};

enum class RoomRotationPolicy : uint8_t {
    kNoRotation = 0,
    kWinnerStays = 1,
    kLoserStays = 2,
    kRoundRobin = 3,
    kManualSitOut = 4,
};

inline constexpr uint8_t room_format_match_size(RoomMatchFormat fmt) noexcept {
    switch (fmt) {
    case RoomMatchFormat::kSingles1v1: return 2u;
    case RoomMatchFormat::kDoubles2v2: return 4u;
    case RoomMatchFormat::kFfa3P: return 3u;
    case RoomMatchFormat::kFfa4P: return 4u;
    }
    return 2u;
}

struct CustomRoomRuleset {
    uint8_t version = kCustomRoomRulesetVersion;
    RoomMatchFormat format = RoomMatchFormat::kSingles1v1;
    uint8_t stock_count = 2u;
    uint8_t time_minutes = 6u;
    bool teams_enabled = false;
    bool team_attack = false;
    bool items_enabled = false;
    RoomStagePolicy stage_policy = RoomStagePolicy::kRandomLegalPool;
    bool custom_specials = false;
    bool custom_mii_size = false;
    RoomRotationPolicy rotation_policy = RoomRotationPolicy::kWinnerStays;
    uint8_t room_capacity = 4u;
    uint8_t max_win_streak = 0u;
    uint8_t launch_rate_x10 = 10u;
    uint8_t best_of = 0u;
    uint32_t extra_ruleset_bits = kRulePauseAllowed | kRuleSkipResults;

    uint32_t to_match_ruleset_bits() const noexcept {
        uint32_t bits = extra_ruleset_bits & ~kExplicitCustomRoomBitsMask;
        if (items_enabled) bits |= kRuleItemsOn;
        if (teams_enabled) bits |= kRuleTeamsOn;
        if (team_attack) bits |= kRuleTeamAttack;
        if (custom_specials) bits |= kRuleCustomsOn;
        if (custom_mii_size) bits |= kRuleCustomMiiSize;
        return bits & kRuleValidMask;
    }

    bool operator==(const CustomRoomRuleset&) const = default;
};

inline bool validate_custom_room_ruleset(const CustomRoomRuleset& r) noexcept {
    if (r.version != kCustomRoomRulesetVersion) return false;
    if (static_cast<uint8_t>(r.format) > static_cast<uint8_t>(RoomMatchFormat::kFfa4P)) return false;
    if (r.stock_count > 99u || r.time_minutes > 99u) return false;
    if (r.stock_count == 0u && r.time_minutes == 0u) return false;
    if (r.format == RoomMatchFormat::kDoubles2v2 && !r.teams_enabled) return false;
    if (r.format != RoomMatchFormat::kDoubles2v2 && r.teams_enabled) return false;
    if (r.team_attack && !r.teams_enabled) return false;
    if (static_cast<uint8_t>(r.stage_policy) > static_cast<uint8_t>(RoomStagePolicy::kOmegaOnly)) return false;
    if (static_cast<uint8_t>(r.rotation_policy) > static_cast<uint8_t>(RoomRotationPolicy::kManualSitOut)) return false;
    const uint8_t msz = room_format_match_size(r.format);
    if (r.room_capacity < msz || r.room_capacity > static_cast<uint8_t>(kMaxPlayers)) return false;
    if (r.max_win_streak > kCustomRoomMaxWinStreak) return false;
    if (r.max_win_streak > 0u && r.rotation_policy != RoomRotationPolicy::kWinnerStays) return false;
    if (r.launch_rate_x10 < 5u || r.launch_rate_x10 > 20u) return false;
    if (r.best_of != 0u && r.best_of != 3u && r.best_of != 5u && r.best_of != 7u) return false;
    if (r.best_of != 0u && (r.format == RoomMatchFormat::kFfa3P || r.format == RoomMatchFormat::kFfa4P)) return false;
    if ((r.extra_ruleset_bits & ~kRuleValidMask) != 0u) return false;
    return true;
}

inline bool encode_custom_room_ruleset(const CustomRoomRuleset& r,
                                       uint8_t* dst,
                                       size_t cap,
                                       size_t& out_len) noexcept {
    out_len = 0u;
    if (!dst || cap < kCustomRoomRulesetWireBytes) return false;
    if (!validate_custom_room_ruleset(r)) return false;
    wire::write_u32_le(dst + 0u, kCustomRoomRulesetMagic);
    dst[4u] = r.version;
    dst[5u] = static_cast<uint8_t>(r.format);
    dst[6u] = r.stock_count;
    dst[7u] = r.time_minutes;
    dst[8u] = static_cast<uint8_t>(r.stage_policy);
    dst[9u] = static_cast<uint8_t>(r.rotation_policy);
    dst[10u] = r.room_capacity;
    dst[11u] = r.max_win_streak;
    dst[12u] = r.launch_rate_x10;
    dst[13u] = r.best_of;
    wire::write_u16_le(dst + 14u, 0u);
    wire::write_u32_le(dst + 16u, r.to_match_ruleset_bits());
    const uint32_t crc = wiiunet::crc32(dst, kCustomRoomRulesetWireBytes - 4u, 0u);
    wire::write_u32_le(dst + 20u, crc);
    out_len = kCustomRoomRulesetWireBytes;
    return true;
}

inline bool decode_custom_room_ruleset(const uint8_t* data,
                                       size_t len,
                                       CustomRoomRuleset& out) noexcept {
    if (!data || len != kCustomRoomRulesetWireBytes) return false;
    const uint32_t expected_crc = wire::rd_u32_le(data + kCustomRoomRulesetWireBytes - 4u);
    if (wiiunet::crc32(data, kCustomRoomRulesetWireBytes - 4u, 0u) != expected_crc) return false;
    if (wire::rd_u32_le(data + 0u) != kCustomRoomRulesetMagic) return false;
    if (wire::rd_u16_le(data + 14u) != 0u) return false;
    const uint32_t bits = wire::rd_u32_le(data + 16u);
    if ((bits & ~kRuleValidMask) != 0u) return false;

    CustomRoomRuleset parsed{};
    parsed.version = data[4u];
    parsed.format = static_cast<RoomMatchFormat>(data[5u]);
    parsed.stock_count = data[6u];
    parsed.time_minutes = data[7u];
    parsed.stage_policy = static_cast<RoomStagePolicy>(data[8u]);
    parsed.rotation_policy = static_cast<RoomRotationPolicy>(data[9u]);
    parsed.room_capacity = data[10u];
    parsed.max_win_streak = data[11u];
    parsed.launch_rate_x10 = data[12u];
    parsed.best_of = data[13u];
    parsed.teams_enabled = (bits & kRuleTeamsOn) != 0u;
    parsed.team_attack = (bits & kRuleTeamAttack) != 0u;
    parsed.items_enabled = (bits & kRuleItemsOn) != 0u;
    parsed.custom_specials = (bits & kRuleCustomsOn) != 0u;
    parsed.custom_mii_size = (bits & kRuleCustomMiiSize) != 0u;
    parsed.extra_ruleset_bits = bits & ~kExplicitCustomRoomBitsMask;

    if (!validate_custom_room_ruleset(parsed)) return false;
    out = parsed;
    return true;
}

// ---------------------------------------------------------------------------
// S4RQ Room Roster Queue (36B LE + IEEE CRC-32, exact sm4shnet-jit parity)
// ---------------------------------------------------------------------------

struct RoomRosterWireState {
    uint32_t roster_seq = 0u;
    uint8_t host_member_id = 0u;
    uint8_t present_mask = 0u;
    uint8_t sit_out_mask = 0u;
    uint8_t active_member_mask = 0u;
    uint8_t spectator_member_mask = 0u;
    uint8_t queue_len = 0u;
    std::array<uint8_t, kMaxPlayers> queue_order{};
    std::array<uint8_t, kMaxPlayers> preferred_teams{
        kMatchTeamNone, kMatchTeamNone, kMatchTeamNone, kMatchTeamNone,
        kMatchTeamNone, kMatchTeamNone, kMatchTeamNone, kMatchTeamNone};

    bool operator==(const RoomRosterWireState&) const = default;
};

inline bool encode_room_roster_state(const RoomRosterWireState& st,
                                     uint8_t* dst,
                                     size_t cap,
                                     size_t& out_len) noexcept {
    out_len = 0u;
    if (!dst || cap < kRoomRosterWireBytes) return false;
    if (st.host_member_id >= static_cast<uint8_t>(kMaxPlayers)) return false;
    if (st.queue_len > static_cast<uint8_t>(kMaxPlayers)) return false;
    if ((st.active_member_mask & ~st.present_mask) != 0u ||
        (st.spectator_member_mask & ~st.present_mask) != 0u ||
        (st.active_member_mask & st.spectator_member_mask) != 0u ||
        (st.sit_out_mask & st.active_member_mask) != 0u) {
        return false;
    }
    uint8_t seen_q = 0u;
    for (uint8_t i = 0u; i < st.queue_len; ++i) {
        const uint8_t id = st.queue_order[i];
        if (id >= static_cast<uint8_t>(kMaxPlayers)) return false;
        const uint8_t bit = static_cast<uint8_t>(1u << id);
        if ((st.present_mask & bit) == 0u || (st.sit_out_mask & bit) != 0u || (seen_q & bit) != 0u) {
            return false;
        }
        seen_q |= bit;
    }

    wire::write_u32_le(dst + 0u, kRoomRosterMagic);
    dst[4u] = kRoomRosterVersion;
    dst[5u] = st.host_member_id;
    dst[6u] = st.present_mask;
    dst[7u] = st.sit_out_mask;
    wire::write_u32_le(dst + 8u, st.roster_seq);
    dst[12u] = st.active_member_mask;
    dst[13u] = st.spectator_member_mask;
    dst[14u] = st.queue_len;
    dst[15u] = 0u;
    std::memcpy(dst + 16u, st.queue_order.data(), kMaxPlayers);
    std::memcpy(dst + 24u, st.preferred_teams.data(), kMaxPlayers);
    const uint32_t crc = wiiunet::crc32(dst, kRoomRosterWireBytes - 4u, 0u);
    wire::write_u32_le(dst + 32u, crc);
    out_len = kRoomRosterWireBytes;
    return true;
}

inline bool decode_room_roster_state(const uint8_t* data,
                                     size_t len,
                                     RoomRosterWireState& out) noexcept {
    if (!data || len != kRoomRosterWireBytes) return false;
    const uint32_t expected_crc = wire::rd_u32_le(data + kRoomRosterWireBytes - 4u);
    if (wiiunet::crc32(data, kRoomRosterWireBytes - 4u, 0u) != expected_crc) return false;
    if (wire::rd_u32_le(data + 0u) != kRoomRosterMagic) return false;
    if (data[4u] != kRoomRosterVersion || data[15u] != 0u) return false;

    RoomRosterWireState st{};
    st.host_member_id = data[5u];
    st.present_mask = data[6u];
    st.sit_out_mask = data[7u];
    st.roster_seq = wire::rd_u32_le(data + 8u);
    st.active_member_mask = data[12u];
    st.spectator_member_mask = data[13u];
    st.queue_len = data[14u];
    std::memcpy(st.queue_order.data(), data + 16u, kMaxPlayers);
    std::memcpy(st.preferred_teams.data(), data + 24u, kMaxPlayers);

    if (st.host_member_id >= static_cast<uint8_t>(kMaxPlayers) ||
        st.queue_len > static_cast<uint8_t>(kMaxPlayers)) {
        return false;
    }
    if ((st.active_member_mask & ~st.present_mask) != 0u ||
        (st.spectator_member_mask & ~st.present_mask) != 0u ||
        (st.active_member_mask & st.spectator_member_mask) != 0u ||
        (st.sit_out_mask & st.active_member_mask) != 0u) {
        return false;
    }
    uint8_t seen_q = 0u;
    for (uint8_t i = 0u; i < st.queue_len; ++i) {
        const uint8_t id = st.queue_order[i];
        if (id >= static_cast<uint8_t>(kMaxPlayers)) return false;
        const uint8_t bit = static_cast<uint8_t>(1u << id);
        if ((st.present_mask & bit) == 0u || (st.sit_out_mask & bit) != 0u || (seen_q & bit) != 0u) {
            return false;
        }
        seen_q |= bit;
    }
    out = st;
    return true;
}

// ---------------------------------------------------------------------------
// USA v304 MatchPlayerSetup Neutral Equipment (1.0f BE) & Custom Specials (1111..3333)
// ---------------------------------------------------------------------------

template <typename ReadFn, typename WriteFn, typename MarkDirtyFn>
inline bool enforce_neutral_equipment_slot(ReadFn&& read_fn,
                                           WriteFn&& write_fn,
                                           MarkDirtyFn&& mark_dirty_fn,
                                           uint32_t slot_idx,
                                           bool allow_custom_specials,
                                           uint32_t mp_base = kAddrMatchPlayerSetupBase) noexcept {
    if (slot_idx >= static_cast<uint32_t>(kMaxPlayers)) return false;
    const uint32_t player_va = mp_base + slot_idx * kMatchPlayerSetupStride;

    // 1. Capture and clamp chosen custom specials (+0x1D0..+0x1D3, 0..2 = 1..3), or reset to 1111.
    std::array<uint8_t, 4> specials{0u, 0u, 0u, 0u};
    if (allow_custom_specials) {
        std::array<uint8_t, 4> raw{};
        if (!read_fn(player_va + kMpCustomSpecialsOff, 4u, raw.data())) return false;
        for (size_t i = 0u; i < 4u; ++i) {
            specials[i] = (raw[i] <= 2u) ? raw[i] : 0u;
        }
    }

    // 2. Unconditionally clear bonus effect IDs (+0x1D4..+0x1D6 = 0xFF).
    const std::array<uint8_t, 3> cleared_bonus{0xFFu, 0xFFu, 0xFFu};
    if (!write_fn(player_va + kMpEquipBonusOff, 3u, cleared_bonus.data())) return false;

    // 3. Unconditionally enforce neutral 1.0f (BE 0x3F800000) across all 50 equipment stat floats
    //    (+0x1D8..+0x29C, matching USA v304 0x03012BE0 -> 0x1014F084). NEVER write 0.0f!
    std::array<uint8_t, kMpEquipStatsBytes> neutral_buf{};
    for (uint32_t i = 0u; i < kMpEquipStatsFloatCount; ++i) {
        wire::write_u32_be(neutral_buf.data() + i * 4u, kMpEquipNeutralStatBe32);
    }
    if (!write_fn(player_va + kMpEquipStatsStartOff, kMpEquipStatsBytes, neutral_buf.data())) {
        return false;
    }

    // 4. Write clamped custom special moveset (+0x1D0..+0x1D3) and mark 0xD0 bytes dirty.
    if (!write_fn(player_va + kMpCustomSpecialsOff, 4u, specials.data())) return false;
    mark_dirty_fn(player_va + kMpCustomSpecialsOff, 0xD0u);
    return true;
}

template <typename ReadFn, typename WriteFn, typename MarkDirtyFn>
inline uint32_t enforce_neutral_equipment_all_slots(ReadFn&& read_fn,
                                                    WriteFn&& write_fn,
                                                    MarkDirtyFn&& mark_dirty_fn,
                                                    bool allow_custom_specials,
                                                    uint32_t slot_count = 8u,
                                                    uint32_t mp_base = kAddrMatchPlayerSetupBase) noexcept {
    const uint32_t n = std::min<uint32_t>(slot_count, static_cast<uint32_t>(kMaxPlayers));
    uint32_t applied = 0u;
    for (uint32_t s = 0u; s < n; ++s) {
        if (enforce_neutral_equipment_slot(read_fn, write_fn, mark_dirty_fn, s, allow_custom_specials, mp_base)) {
            ++applied;
        }
    }
    return applied;
}

// ---------------------------------------------------------------------------
// Confirmed-Input LRAS (0x13), Salty Runback (+Y), and Match-End Result Parity
// ---------------------------------------------------------------------------

struct MatchEndReport {
    bool completed = false;
    bool is_no_contest = false;
    bool is_lras_forfeit = false;
    bool is_salty_runback = false;
    int8_t forfeit_slot = -1;
    int8_t winner_slot = -1;
    uint8_t no_contest_reason = 0u;
    uint32_t match_index = 0u;
    uint64_t match_seed = 0u;
    int32_t confirmed_frame = -1;
    std::array<uint8_t, 8> port_status{};
    std::array<uint8_t, 8> port_stocks{};

    bool operator==(const MatchEndReport&) const = default;
};

inline constexpr size_t kMatchEndReportWireBytes = 40u;

inline bool encode_match_end_report(const MatchEndReport& r,
                                    uint8_t* dst,
                                    size_t cap,
                                    size_t& out_len) noexcept {
    out_len = 0u;
    if (!dst || cap < kMatchEndReportWireBytes) return false;
    uint8_t flags = 0u;
    if (r.completed) flags |= 0x01u;
    if (r.is_no_contest) flags |= 0x02u;
    if (r.is_lras_forfeit) flags |= 0x04u;
    if (r.is_salty_runback) flags |= 0x08u;

    dst[0u] = flags;
    dst[1u] = static_cast<uint8_t>(r.forfeit_slot);
    dst[2u] = static_cast<uint8_t>(r.winner_slot);
    dst[3u] = r.no_contest_reason;
    wire::write_u32_be(dst + 4u, r.match_index);
    wire::write_u64_be(dst + 8u, r.match_seed);
    wire::write_u32_be(dst + 16u, static_cast<uint32_t>(r.confirmed_frame));
    std::memcpy(dst + 20u, r.port_status.data(), 8u);
    std::memcpy(dst + 28u, r.port_stocks.data(), 8u);
    const uint32_t crc = wiiunet::crc32(dst, 36u, 0u);
    wire::write_u32_be(dst + 36u, crc);
    out_len = kMatchEndReportWireBytes;
    return true;
}

inline bool decode_match_end_report(const uint8_t* data,
                                    size_t len,
                                    MatchEndReport& out) noexcept {
    out = MatchEndReport{};
    if (!data || len != kMatchEndReportWireBytes) return false;
    const uint32_t expected_crc = wire::rd_u32_be(data + 36u);
    if (wiiunet::crc32(data, 36u, 0u) != expected_crc) return false;
    const uint8_t flags = data[0u];
    out.completed = (flags & 0x01u) != 0u;
    out.is_no_contest = (flags & 0x02u) != 0u;
    out.is_lras_forfeit = (flags & 0x04u) != 0u;
    out.is_salty_runback = (flags & 0x08u) != 0u;
    out.forfeit_slot = static_cast<int8_t>(data[1u]);
    out.winner_slot = static_cast<int8_t>(data[2u]);
    out.no_contest_reason = data[3u];
    out.match_index = wire::rd_u32_be(data + 4u);
    out.match_seed = wire::rd_u64_be(data + 8u);
    out.confirmed_frame = static_cast<int32_t>(wire::rd_u32_be(data + 16u));
    std::memcpy(out.port_status.data(), data + 20u, 8u);
    std::memcpy(out.port_stocks.data(), data + 28u, 8u);
    return true;
}

template <typename ReadFn>
inline MatchEndReport read_guest_match_end_report(ReadFn&& read_fn,
                                                  uint32_t match_index,
                                                  uint64_t match_seed,
                                                  int32_t confirmed_frame,
                                                  int num_players = 2) noexcept {
    MatchEndReport rep{};
    rep.match_index = match_index;
    rep.match_seed = match_seed;
    rep.confirmed_frame = confirmed_frame;

    uint8_t nc = 0u;
    if (read_fn(kMatchResultNoContestAddr, 1u, &nc)) {
        rep.no_contest_reason = nc;
        rep.is_no_contest = (nc != 0u);
    }

    int alive_count = 0;
    int last_alive = -1;
    const int n = std::clamp(num_players, 1, 8);
    for (int i = 0; i < 8; ++i) {
        const uint32_t pb = kMatchResultPortsBase + static_cast<uint32_t>(i) * kMatchResultPortStride;
        uint8_t st = 0u, sk = 0u;
        if (read_fn(pb + kMatchResultStatusOff, 1u, &st)) rep.port_status[static_cast<size_t>(i)] = st;
        if (read_fn(pb + kMatchResultStocksOff, 1u, &sk)) rep.port_stocks[static_cast<size_t>(i)] = sk;
        if (i < n && st != 2u && sk > 0u) {
            ++alive_count;
            last_alive = i;
        }
    }
    if (!rep.is_no_contest && alive_count == 1 && last_alive >= 0) {
        rep.completed = true;
        rep.winner_slot = static_cast<int8_t>(last_alive);
    }
    return rep;
}

struct LrasQuitEvent {
    bool triggered = false;
    bool is_salty_runback = false;
    int8_t trigger_slot = -1;
    int32_t confirmed_frame = -1;
    int32_t hold_target_frame = -1;
    uint32_t confirm_sfx_id = kSeIdPauseQuitConfirm; // 0x13
};

// Confirmed-frame LRAS / Salty Runback evaluator (zero speculative false triggers).
struct LrasQuitTracker {
    bool allow_lras = true;
    bool allow_salty_runback = true;
    bool quit_pending = false;
    bool runback_latched = false;
    int8_t quit_by_slot = -1;
    int32_t quit_frame = -1;
    int32_t hold_target_frame = -1;
    bool sfx_armed = false;
    bool disengage_ready = false;

    void reset(bool enable_lras = true, bool enable_runback = true) noexcept {
        allow_lras = enable_lras;
        allow_salty_runback = enable_runback;
        quit_pending = false;
        runback_latched = false;
        quit_by_slot = -1;
        quit_frame = -1;
        hold_target_frame = -1;
        sfx_armed = false;
        disengage_ready = false;
    }

    static constexpr int32_t compute_hold_frames(int max_rollback) noexcept {
        return std::clamp(max_rollback, 1, 12) + 12;
    }

    LrasQuitEvent evaluate_confirmed_frame(int32_t frame,
                                           const std::array<uint16_t, 8>& slot_buttons,
                                           int num_players,
                                           int max_rollback) noexcept {
        LrasQuitEvent ev{};
        if (!allow_lras) return ev;
        const int n = std::clamp(num_players, 1, 8);
        const int32_t hold = compute_hold_frames(max_rollback);

        if (!quit_pending) {
            for (int slot = 0; slot < n; ++slot) {
                const uint16_t btn = slot_buttons[static_cast<size_t>(slot)];
                if ((btn & kLrasButtonMask) == kLrasButtonMask) {
                    const bool rb = allow_salty_runback &&
                                    ((btn & kRunbackLateButtonMask) == kRunbackLateButtonMask);
                    quit_pending = true;
                    runback_latched = rb;
                    quit_by_slot = static_cast<int8_t>(slot);
                    quit_frame = frame;
                    hold_target_frame = frame + hold;
                    sfx_armed = true;
                    ev.triggered = true;
                    ev.is_salty_runback = rb;
                    ev.trigger_slot = quit_by_slot;
                    ev.confirmed_frame = frame;
                    ev.hold_target_frame = hold_target_frame;
                    ev.confirm_sfx_id = kSeIdPauseQuitConfirm;
                    return ev;
                }
            }
            return ev;
        }

        // 10-frame late-Y Salty Runback upgrade window evaluated strictly on confirmed inputs.
        if (allow_salty_runback && !runback_latched &&
            quit_by_slot >= 0 && quit_by_slot < n &&
            frame >= quit_frame && frame <= quit_frame + kRunbackLateWindowFrames) {
            const uint16_t btn = slot_buttons[static_cast<size_t>(quit_by_slot)];
            if ((btn & kRunbackLateButtonMask) == kRunbackLateButtonMask) {
                runback_latched = true;
                ev.triggered = true;
                ev.is_salty_runback = true;
                ev.trigger_slot = quit_by_slot;
                ev.confirmed_frame = frame;
                ev.hold_target_frame = hold_target_frame;
                ev.confirm_sfx_id = kSeIdPauseQuitConfirm;
            }
        }

        if (frame >= hold_target_frame) {
            disengage_ready = true;
        }
        return ev;
    }

    bool consume_sfx_0x13() noexcept {
        if (!sfx_armed) return false;
        sfx_armed = false;
        return true;
    }
};

} // namespace wiiunet::smash4::wire_ext
