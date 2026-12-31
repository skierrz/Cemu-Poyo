#pragma once

// Layer 1.5 Smash 4 / Wii U input classifiers for libwiiunet:
// - Smash4HpadClassifier: 8-byte retail nn_hpad payload (9-byte S4NT wire stride),
//   Smash 4 action-zone classifier, WorseCost metric, and smart spring-return prediction.
// - GenericVpadClassifier: 14-byte Cemu-Poyo WireInput payload (15-byte S4NT wire stride)
//   using BrawlOnline-style radial/bucketed analog thresholds.
// Zero OS, Cafe OS, or Sm4shNet runtime dependencies.

#include "wiiunet/early_input_core.h"
#include "wiiunet/rollback_core.h"
#include "wiiunet/wire_io.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace wiiunet::smash4 {

// ------------------------------------------------ Retail Smash 4 nn_hpad constants

constexpr int kStickDeadzone = 15;
constexpr int kStickMax = 56;
constexpr int kSubstickDeadzone = 15;
constexpr int kSubstickMax = 44;
// Retail Smash 4 3-stage stick pipeline (PadGc / 54.88 -> BattleMapper trunc(*127) -> HumanController / 118.0)
// saturates ctrl_f = 1.000 at hpad_s8 = 51 (main stick) and 41 (C-stick, 44 * 0.98 * 118 / 127 = 40.06).
// Scaling digital rectangle coordinates to these effective maxima prevents +9.8% Mod X / Mod Y overshoot.
constexpr int kSmash4EffectiveStickMax = 51;
constexpr int kSmash4EffectiveSubstickMax = 41;
constexpr int kTriggerDeadzone = 30;
constexpr int kTriggerMax = 150;

constexpr uint16_t kBtnA     = 0x0001u;
constexpr uint16_t kBtnB     = 0x0002u;
constexpr uint16_t kBtnX     = 0x0004u;
constexpr uint16_t kBtnY     = 0x0008u;
constexpr uint16_t kBtnLeft  = 0x0010u;
constexpr uint16_t kBtnRight = 0x0020u;
constexpr uint16_t kBtnDown  = 0x0040u;
constexpr uint16_t kBtnUp    = 0x0080u;
constexpr uint16_t kBtnStart = 0x0100u;
constexpr uint16_t kBtnZ     = 0x0200u;
constexpr uint16_t kBtnR     = 0x0400u;
constexpr uint16_t kBtnL     = 0x0800u;

constexpr uint8_t kSmash4InputSize = 8u;
constexpr size_t kSmash4WireStride = static_cast<size_t>(kSmash4InputSize) + 1u; // 9 bytes

struct AxisLines {
    int8_t v[10];
    int n;
};

// Main stick [-56, 56] calibrated to retail Smash 4 3-stage pipeline:
//   PadGc (/ 54.88f) -> BattleMapper trunc(* 127.0f) -> HumanController (/ 118.0f, deadzone 0.20)
//   Walk/deadzone edge (> 0.20):          +/-11 (ctrl_f=0.2119 vs hpad=10 -> 0.1949)
//   Tilt/turn mid (>= 0.25):              +/-13 (ctrl_f=0.2542 vs hpad=12 -> 0.2288)
//   Dash/run tap-jump (Y+ >= 0.5625):       +29 (ctrl_f=0.5678 vs hpad=28 -> 0.5424)
//   Standing tap-jump / crouch (+/-0.66): +/-34 (ctrl_f=0.6610 vs hpad=33 -> 0.6441)
//   Dash / pivot / smash (>= 0.80):       +/-42 (ctrl_f=0.8220 vs hpad=41 -> 0.7966)
//   4xM dash (>= 0.83):                   +/-43 (ctrl_f=0.8390)
constexpr int8_t kMainWalkTilt = 11;
constexpr int8_t kMainTiltMid = 13;
constexpr int8_t kMainRunTapJump = 29;
constexpr int8_t kMainTapJump = 34;
constexpr int8_t kMainCrouch = -34;
constexpr int8_t kMainDashSmash = 42;
constexpr int8_t kMainDashSmash4xM = 43;
constexpr AxisLines kMainX{{-43, -42, -13, -11, 11, 13, 42, 43, 0, 0}, 8};
constexpr AxisLines kMainY{{-42, -34, -13, -11, 11, 13, 29, 34, 42, 0}, 9};

// C-stick [-44, 44] calibrated to PadGc (/ 43.12f) -> trunc(* 127.0f) -> / 118.0f:
//   Tilt/smash activation (>= 0.50): +/-21 (ctrl_f=0.5169 vs hpad=20 -> 0.4915).
constexpr int8_t kCStickLine = 21;
constexpr AxisLines kCStickX{{-21, 21, 0, 0, 0, 0, 0, 0, 0, 0}, 2};
constexpr AxisLines kCStickY{{-21, 21, 0, 0, 0, 0, 0, 0, 0, 0}, 2};

// Analog triggers [0, 150]: Smash 4 retail shield threshold 0x30 (48).
constexpr uint8_t kTriggerLine = 48;

constexpr uint16_t kPressButtons = static_cast<uint16_t>(kBtnA | kBtnB | kBtnStart);
constexpr uint16_t kHeldButtons = static_cast<uint16_t>(kBtnX | kBtnY | kBtnZ | kBtnR | kBtnL);
constexpr uint16_t kActionButtons = static_cast<uint16_t>(kPressButtons | kHeldButtons);

struct Smash4Pad {
    uint16_t buttons = 0; // HPADButtons bits 0..11
    int8_t sx = 0;        // [-56, 56]
    int8_t sy = 0;        // [-56, 56]
    int8_t cx = 0;        // [-44, 44]
    int8_t cy = 0;        // [-44, 44]
    uint8_t tl = 0;       // [0, 150]
    uint8_t tr = 0;       // [0, 150]

    bool operator==(const Smash4Pad&) const = default;
};

// Exact retail integer circular stick clamp (radius 56 main / 44 C-stick).
// Ensures square diagonals such as (56, 56) never cross the wire or diverge across engines.
inline void clamp_stick_circle_radius(int8_t& sx, int8_t& sy, int max_radius) noexcept {
    int x = std::clamp<int>(static_cast<int>(sx), -max_radius, max_radius);
    int y = std::clamp<int>(static_cast<int>(sy), -max_radius, max_radius);
    const int r2 = x * x + y * y;
    if (max_radius * max_radius < r2) {
        const int len = static_cast<int>(std::sqrt(static_cast<float>(r2)));
        if (len > 0) {
            x = (x * max_radius) / len;
            y = (y * max_radius) / len;
        }
    }
    sx = static_cast<int8_t>(std::clamp(x, -max_radius, max_radius));
    sy = static_cast<int8_t>(std::clamp(y, -max_radius, max_radius));
}

// Mode-aware online START button stripping policy (strips kBtnStart on Unranked/Ranked
// or pause-disabled rooms before guest HPADRead; shared SSOT across Cemu-Poyo and 4glory-jit).
inline void apply_online_button_policy(Smash4Pad& pad, bool strip_start) noexcept {
    if (strip_start) {
        pad.buttons &= static_cast<uint16_t>(~kBtnStart);
    }
}

// Exact canonical 8-byte big-endian S4NT wire layout for Smash 4 HPAD.
inline void pack_smash4_pad(const Smash4Pad& pad, uint8_t out[kSmash4InputSize]) noexcept {
    int8_t sx = pad.sx;
    int8_t sy = pad.sy;
    int8_t cx = pad.cx;
    int8_t cy = pad.cy;
    clamp_stick_circle_radius(sx, sy, kStickMax);
    clamp_stick_circle_radius(cx, cy, kSubstickMax);
    wire::write_u16_be(out + 0, static_cast<uint16_t>(pad.buttons & 0x0FFFu));
    out[2] = static_cast<uint8_t>(sx);
    out[3] = static_cast<uint8_t>(sy);
    out[4] = static_cast<uint8_t>(cx);
    out[5] = static_cast<uint8_t>(cy);
    out[6] = static_cast<uint8_t>(std::min<int>(pad.tl, kTriggerMax));
    out[7] = static_cast<uint8_t>(std::min<int>(pad.tr, kTriggerMax));
}

inline Smash4Pad unpack_smash4_pad(const uint8_t in[kSmash4InputSize]) noexcept {
    Smash4Pad p{};
    p.buttons = static_cast<uint16_t>(wire::rd_u16_be(in + 0) & 0x0FFFu);
    p.sx = static_cast<int8_t>(std::clamp<int>(static_cast<int8_t>(in[2]), -kStickMax, kStickMax));
    p.sy = static_cast<int8_t>(std::clamp<int>(static_cast<int8_t>(in[3]), -kStickMax, kStickMax));
    p.cx = static_cast<int8_t>(std::clamp<int>(static_cast<int8_t>(in[4]), -kSubstickMax, kSubstickMax));
    p.cy = static_cast<int8_t>(std::clamp<int>(static_cast<int8_t>(in[5]), -kSubstickMax, kSubstickMax));
    clamp_stick_circle_radius(p.sx, p.sy, kStickMax);
    clamp_stick_circle_radius(p.cx, p.cy, kSubstickMax);
    p.tl = static_cast<uint8_t>(std::min<int>(in[6], kTriggerMax));
    p.tr = static_cast<uint8_t>(std::min<int>(in[7], kTriggerMax));
    return p;
}

inline InputBlob pack_smash4_blob(const Smash4Pad& pad, uint8_t flags = 0u) noexcept {
    InputBlob blob{};
    pack_smash4_pad(pad, blob.data.data());
    blob.flags = flags;
    return blob;
}

inline Smash4Pad unpack_smash4_blob(const InputBlob& blob) noexcept {
    return unpack_smash4_pad(blob.data.data());
}

// Hard-locks GameCube Trigger Fix OFF on Vanilla Smash 4 (outside Rooms) regardless of UI, CLI, env, or nametag toggle.
inline constexpr bool resolve_local_gc_trigger_fix_enabled(bool is_vanilla_manifest,
                                                           bool user_toggle) noexcept {
    return !is_vanilla_manifest && user_toggle;
}

// Room-aware GameCube Trigger Fix resolver:
//   - Always yields (false) whenever a guest mod patches cross_f.rpx trigger hooks.
//   - Inside Rooms: allows toggling full gcTriggerFix on BOTH Vanilla (default OFF) and mods
//     (canonical 4xM default ON, unlisted mods default OFF).
//   - Outside Rooms (Vanilla Ranked/Unranked/Direct): strictly OFF on Vanilla (only the
//     digital-click-only pass-through runs so OEM GCCs stay 100% bit-for-bit stock).
inline constexpr bool resolve_room_gc_trigger_fix_enabled(bool is_in_room,
                                                          bool is_vanilla_manifest,
                                                          bool room_user_toggle,
                                                          bool global_user_toggle,
                                                          bool guest_trigger_patch_detected = false) noexcept {
    if (guest_trigger_patch_detected) return false;
    if (is_in_room) return room_user_toggle;
    return resolve_local_gc_trigger_fix_enabled(is_vanilla_manifest, global_user_toggle);
}

// Digital-click-only pass-through for springless GCCs, tall trigger plugs, and
// mechanical-trigger controllers (e.g. ProGCC 3.2) on unpatched Vanilla Smash 4.
// Retail PadGc::update (0x03458640) discards digital kBtnL/kBtnR and only checks
// analog >= kTriggerLine (48). This helper ONLY promotes tl/tr to kTriggerMax (150)
// when digital click is pressed while analog < kTriggerLine:
//   - NEVER alters analog travel (pad.tl >= kTriggerLine) or light-press thresholds.
//   - 100% bit-for-bit identical no-op on every spring-intact OEM GCC input.
//   - Auto-yields cleanly whenever a guest mod patches cross_f.rpx trigger hooks.
inline void apply_local_gc_digital_click_passthrough(Smash4Pad& pad,
                                                     bool enabled) noexcept {
    if (!enabled) return;
    if ((pad.buttons & kBtnL) != 0u && pad.tl < kTriggerLine) {
        pad.tl = static_cast<uint8_t>(kTriggerMax);
    }
    if ((pad.buttons & kBtnR) != 0u && pad.tr < kTriggerLine) {
        pad.tr = static_cast<uint8_t>(kTriggerMax);
    }
}

// 100% desync-immune per-player pre-wire GameCube Trigger Fix.
// Applied strictly to the local player's sampled input BEFORE S4NT wire serialization
// (and NEVER on remote slots or Vanilla Ranked/Unranked):
//   - Analog press >= threshold (default 48 = retail Smash 4 shield line) sets standard
//     digital L/R bit (kBtnL=0x0800 / kBtnR=0x0400).
//   - Tall trigger plug support: digital click (kBtnL/kBtnR) with analog < threshold
//     raises tl/tr to kTriggerMax (150) so unpatched retail PadGc::update registers L/R.
inline void apply_local_gc_trigger_fix(Smash4Pad& pad,
                                       bool enabled,
                                       uint8_t threshold = kTriggerLine) noexcept {
    if (!enabled) return;
    const uint8_t eff_thresh = static_cast<uint8_t>(std::min<int>(threshold, kTriggerMax));
    if (pad.tl >= eff_thresh) {
        pad.buttons |= kBtnL;
    } else if ((pad.buttons & kBtnL) != 0u) {
        pad.tl = static_cast<uint8_t>(kTriggerMax);
    }
    if (pad.tr >= eff_thresh) {
        pad.buttons |= kBtnR;
    } else if ((pad.buttons & kBtnR) != 0u) {
        pad.tr = static_cast<uint8_t>(kTriggerMax);
    }
}

// Exact retail nn_hpad per-axis inner deadzone (15) + integer circular clamp.
inline void retail_clamp_stick_circle(uint8_t raw_x, uint8_t raw_y, int deadzone, int max_radius,
                                      int8_t& out_x, int8_t& out_y) noexcept {
    int x = std::clamp(static_cast<int>(raw_x) - 128, -128, 127);
    int y = std::clamp(static_cast<int>(raw_y) - 128, -128, 127);
    if (-deadzone < x && x < deadzone) x = 0;
    else if (x > 0) x -= deadzone;
    else x += deadzone;

    if (-deadzone < y && y < deadzone) y = 0;
    else if (y > 0) y -= deadzone;
    else y += deadzone;

    const int r2 = x * x + y * y;
    if (max_radius * max_radius < r2) {
        const int len = static_cast<int>(std::sqrt(static_cast<float>(r2)));
        if (len > 0) {
            x = (x * max_radius) / len;
            y = (y * max_radius) / len;
        }
    }
    out_x = static_cast<int8_t>(std::clamp(x, -max_radius, max_radius));
    out_y = static_cast<int8_t>(std::clamp(y, -max_radius, max_radius));
}

// Exact inverse of retail_clamp_stick_circle for already-clamped HPAD axis values
// within the valid radius disk (round-trips through nn_hpad ClampStickCircle with 0 loss).
inline uint8_t unclamp_retail_stick_axis(int8_t clamped, int deadzone) noexcept {
    if (clamped == 0) return 128u;
    const int raw = 128 + static_cast<int>(clamped) + (clamped > 0 ? deadzone : -deadzone);
    return static_cast<uint8_t>(std::clamp(raw, 0, 255));
}

inline uint8_t retail_clamp_trigger(uint8_t raw) noexcept {
    const int v = static_cast<int>(raw);
    if (v <= kTriggerDeadzone) return 0u;
    return static_cast<uint8_t>(std::min(v - kTriggerDeadzone, kTriggerMax));
}

inline uint8_t unclamp_retail_trigger(uint8_t clamped) noexcept {
    if (clamped == 0u) return 0u;
    return static_cast<uint8_t>(std::min(255, static_cast<int>(clamped) + kTriggerDeadzone));
}

// Shared pre-wire B0XX / pico-rectangle input profile (100% desync-immune because applied
// strictly pre-wire on local input). Default Off leaves real GCC retail nn_hpad 100% untouched.
enum class RectangleProfile : uint8_t {
    Off = 0,
    ProjectPlus = 1,
    Ultimate = 2,
};

inline bool try_parse_rectangle_profile(const char* raw, RectangleProfile& out) noexcept {
    out = RectangleProfile::Off;
    if (!raw || !raw[0]) return false;
    char buf[32]{};
    size_t n = 0u;
    for (size_t i = 0u; raw[i] != '\0'; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (n + 1u >= sizeof(buf)) return false;
        buf[n++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    buf[n] = '\0';
    if (n == 0u) return false;
    if (std::strcmp(buf, "off") == 0 || std::strcmp(buf, "0") == 0 || std::strcmp(buf, "none") == 0) {
        out = RectangleProfile::Off;
        return true;
    }
    if (std::strcmp(buf, "pplus") == 0 || std::strcmp(buf, "projectplus") == 0 ||
        std::strcmp(buf, "project_plus") == 0 || std::strcmp(buf, "project-plus") == 0 ||
        std::strcmp(buf, "project+") == 0 || std::strcmp(buf, "p+") == 0 ||
        std::strcmp(buf, "4xm") == 0 || std::strcmp(buf, "1") == 0) {
        out = RectangleProfile::ProjectPlus;
        return true;
    }
    if (std::strcmp(buf, "ultimate") == 0 || std::strcmp(buf, "ult") == 0 ||
        std::strcmp(buf, "melee") == 0 || std::strcmp(buf, "2") == 0) {
        out = RectangleProfile::Ultimate;
        return true;
    }
    return false;
}

inline RectangleProfile parse_rectangle_profile(const char* raw) noexcept {
    RectangleProfile out = RectangleProfile::Off;
    if (try_parse_rectangle_profile(raw, out)) {
        return out;
    }
    return RectangleProfile::Off;
}

inline bool parse_rectangle_bool(const char* raw) noexcept {
    if (!raw || !raw[0]) return false;
    char buf[16]{};
    size_t n = 0u;
    for (size_t i = 0u; raw[i] != '\0'; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (n + 1u >= sizeof(buf)) return false;
        buf[n++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    buf[n] = '\0';
    return std::strcmp(buf, "1") == 0 || std::strcmp(buf, "true") == 0 ||
           std::strcmp(buf, "on") == 0 || std::strcmp(buf, "yes") == 0;
}

inline RectangleProfile rectangle_profile_from_env() noexcept {
#if defined(_MSC_VER)
    auto read_var = [](const char* name, bool& found) noexcept -> RectangleProfile {
        found = false;
        char* buf = nullptr;
        size_t len = 0u;
        if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr) {
            found = (buf[0] != '\0');
            const RectangleProfile p = parse_rectangle_profile(buf);
            std::free(buf);
            return p;
        }
        return RectangleProfile::Off;
    };
    bool has_primary = false;
    const RectangleProfile primary = read_var("FORGLORY_RECTANGLE_MODE", has_primary);
    if (has_primary) return primary;
    bool has_legacy = false;
    return read_var("SM4SHNET_RECTANGLE_MODE", has_legacy);
#else
    const char* env = std::getenv("FORGLORY_RECTANGLE_MODE");
    if (!env || !env[0]) env = std::getenv("SM4SHNET_RECTANGLE_MODE");
    return parse_rectangle_profile(env);
#endif
}

inline bool rectangle_pplus_taunt_shield_from_env() noexcept {
#if defined(_MSC_VER)
    auto read_var = [](const char* name, bool& found) noexcept -> bool {
        found = false;
        char* buf = nullptr;
        size_t len = 0u;
        if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr) {
            found = (buf[0] != '\0');
            const bool enabled = parse_rectangle_bool(buf);
            std::free(buf);
            return enabled;
        }
        return false;
    };
    bool has_primary = false;
    const bool primary = read_var("FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD", has_primary);
    if (has_primary) return primary;
    bool has_legacy = false;
    return read_var("SM4SHNET_RECTANGLE_PPLUS_TAUNT_SHIELD", has_legacy);
#else
    const char* env = std::getenv("FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD");
    if (!env || !env[0]) env = std::getenv("SM4SHNET_RECTANGLE_PPLUS_TAUNT_SHIELD");
    return parse_rectangle_bool(env);
#endif
}

// Maps raw WUP-028 GC pad bytes into canonical Smash4Pad HPAD space using the selected
// RectangleProfile (Off = exact retail nn_hpad; ProjectPlus/Ultimate = fixed digital origin
// (128,128,128,128,0,0), exact linear stick scaling + circular clamp, LS=49 trigger lift in
// both rectangle profiles, and optional opt-in ProjectPlus dUp/dDown -> shield remap).
inline Smash4Pad map_raw_gc_to_smash4_pad(uint16_t raw_buttons,
                                          uint8_t raw_sx,
                                          uint8_t raw_sy,
                                          uint8_t raw_cx,
                                          uint8_t raw_cy,
                                          uint8_t raw_tl,
                                          uint8_t raw_tr,
                                          RectangleProfile profile = RectangleProfile::Off,
                                          bool remap_pplus_taunts_to_shield = false) noexcept {
    Smash4Pad pad{};
    pad.buttons = static_cast<uint16_t>(raw_buttons & 0x0FFFu);
    if (profile == RectangleProfile::Off) {
        retail_clamp_stick_circle(raw_sx, raw_sy, kStickDeadzone, kStickMax, pad.sx, pad.sy);
        retail_clamp_stick_circle(raw_cx, raw_cy, kSubstickDeadzone, kSubstickMax, pad.cx, pad.cy);
        pad.tl = retail_clamp_trigger(raw_tl);
        pad.tr = retail_clamp_trigger(raw_tr);
        return pad;
    }

    const int denom = (profile == RectangleProfile::ProjectPlus) ? 100 : 80;
    auto scale_axis = [denom](uint8_t raw, int eff_max) noexcept -> int8_t {
        const int d = std::clamp(static_cast<int>(raw) - 128, -denom, denom);
        const int scaled = (d >= 0) ? ((d * eff_max + denom / 2) / denom)
                                    : -(((-d) * eff_max + denom / 2) / denom);
        return static_cast<int8_t>(std::clamp(scaled, -eff_max, eff_max));
    };

    const int dx = std::clamp(static_cast<int>(raw_sx) - 128, -denom, denom);
    const int dy = std::clamp(static_cast<int>(raw_sy) - 128, -denom, denom);
    pad.sx = scale_axis(raw_sx, kSmash4EffectiveStickMax);
    pad.sy = scale_axis(raw_sy, kSmash4EffectiveStickMax);
    // Pure cardinal full deflection hits kStickMax for full CSS cursor speed while ctrl_f == 1.000.
    if (std::abs(dx) >= denom && dy == 0) {
        pad.sx = static_cast<int8_t>((dx > 0) ? kStickMax : -kStickMax);
    } else if (std::abs(dy) >= denom && dx == 0) {
        pad.sy = static_cast<int8_t>((dy > 0) ? kStickMax : -kStickMax);
    }
    clamp_stick_circle_radius(pad.sx, pad.sy, kStickMax);

    const int cdx = std::clamp(static_cast<int>(raw_cx) - 128, -denom, denom);
    const int cdy = std::clamp(static_cast<int>(raw_cy) - 128, -denom, denom);
    pad.cx = scale_axis(raw_cx, kSmash4EffectiveSubstickMax);
    pad.cy = scale_axis(raw_cy, kSmash4EffectiveSubstickMax);
    if (std::abs(cdx) >= denom && cdy == 0) {
        pad.cx = static_cast<int8_t>((cdx > 0) ? kSubstickMax : -kSubstickMax);
    } else if (std::abs(cdy) >= denom && cdx == 0) {
        pad.cy = static_cast<int8_t>((cdy > 0) ? kSubstickMax : -kSubstickMax);
    }
    clamp_stick_circle_radius(pad.cx, pad.cy, kSubstickMax);

    auto map_trig = [](uint8_t raw) noexcept -> uint8_t {
        if (raw >= 40u && raw <= 77u) {
            return kTriggerLine; // Lift LS=49 / trueZPress=false (raw [40..77]) to retail shield line 48
        }
        return retail_clamp_trigger(raw);
    };
    pad.tl = map_trig(raw_tl);
    pad.tr = map_trig(raw_tr);

    if (profile == RectangleProfile::ProjectPlus && remap_pplus_taunts_to_shield) {
        if ((pad.buttons & kBtnUp) != 0u) {
            pad.buttons = static_cast<uint16_t>(pad.buttons & ~kBtnUp);
            if (pad.tl < kTriggerLine) pad.tl = kTriggerLine;
        }
        if ((pad.buttons & kBtnDown) != 0u) {
            pad.buttons = static_cast<uint16_t>(pad.buttons & ~kBtnDown);
            if (pad.tr < kTriggerLine) pad.tr = kTriggerLine;
        }
    }
    return pad;
}

// Maps a normalized [-1, 1] 2D stick pair (e.g. from mapped HID/WFPP/Pro/Xbox/DS4/B0XX)
// into raw retail GC bytes that round-trip through nn_hpad::ClampStickCircle with exact
// Smash 4 linear scaling (eff_max = 51 main / 41 C-stick, pure cardinal -> max_radius).
inline void map_normalized_stick_to_gc_bytes(float vx,
                                             float vy,
                                             int eff_max,
                                             int max_radius,
                                             int deadzone,
                                             uint8_t& out_x,
                                             uint8_t& out_y) noexcept {
    const float fx = std::isfinite(vx) ? std::clamp(vx, -1.0f, 1.0f) : 0.0f;
    const float fy = std::isfinite(vy) ? std::clamp(vy, -1.0f, 1.0f) : 0.0f;
    int ix = static_cast<int>(std::lround(fx * static_cast<float>(eff_max)));
    int iy = static_cast<int>(std::lround(fy * static_cast<float>(eff_max)));
    if (std::fabs(fx) >= 0.995f && iy == 0) {
        ix = (fx > 0.0f) ? max_radius : -max_radius;
    } else if (std::fabs(fy) >= 0.995f && ix == 0) {
        iy = (fy > 0.0f) ? max_radius : -max_radius;
    }
    int8_t sx = static_cast<int8_t>(std::clamp(ix, -max_radius, max_radius));
    int8_t sy = static_cast<int8_t>(std::clamp(iy, -max_radius, max_radius));
    clamp_stick_circle_radius(sx, sy, max_radius);
    out_x = unclamp_retail_stick_axis(sx, deadzone);
    out_y = unclamp_retail_stick_axis(sy, deadzone);
}

inline void clamp_rest(Smash4Pad& pad) noexcept {
    if (pad.sx >= -2 && pad.sx <= 2 && pad.sy >= -2 && pad.sy <= 2) {
        pad.sx = 0;
        pad.sy = 0;
    }
    if (pad.cx >= -2 && pad.cx <= 2 && pad.cy >= -2 && pad.cy <= 2) {
        pad.cx = 0;
        pad.cy = 0;
    }
}

inline bool crossed(int8_t now, int8_t before, int8_t line, bool outward_only) noexcept {
    const bool in_now = line < 0 ? (now <= line) : (now >= line);
    const bool in_before = line < 0 ? (before <= line) : (before >= line);
    return outward_only ? (in_now && !in_before) : (in_now != in_before);
}

inline bool axis_changed(int8_t now, int8_t before, const AxisLines& lines, bool outward_only) noexcept {
    for (int i = 0; i < lines.n; ++i) {
        if (crossed(now, before, lines.v[i], outward_only)) return true;
    }
    return false;
}

inline bool matters(const Smash4Pad& now, const Smash4Pad& before, EarlyRules rules = EarlyRules::kAllEdges) noexcept {
    const bool out = (rules == EarlyRules::kPresses);
    if ((now.buttons ^ before.buttons) & kHeldButtons) return true;
    if (out ? ((now.buttons & ~before.buttons) & kPressButtons)
            : ((now.buttons ^ before.buttons) & kPressButtons)) {
        return true;
    }
    if (axis_changed(now.sx, before.sx, kMainX, out)) return true;
    if (axis_changed(now.sy, before.sy, kMainY, out)) return true;
    if (axis_changed(now.cx, before.cx, kCStickX, out)) return true;
    if (axis_changed(now.cy, before.cy, kCStickY, out)) return true;
    const bool tl_now = now.tl >= kTriggerLine, tl_before = before.tl >= kTriggerLine;
    const bool tr_now = now.tr >= kTriggerLine, tr_before = before.tr >= kTriggerLine;
    if (tl_now != tl_before) return true;
    if (tr_now != tr_before) return true;
    return false;
}

inline bool is_neutral(const Smash4Pad& pad) noexcept {
    return (pad.buttons & kActionButtons) == 0 && pad.sx == 0 && pad.sy == 0 && pad.cx == 0 && pad.cy == 0 &&
           pad.tl < kTriggerLine && pad.tr < kTriggerLine;
}

struct ActionZones {
    uint16_t action_buttons = 0;
    int8_t main_x = 0;
    int8_t main_y = 0;
    int8_t c_x = 0;
    int8_t c_y = 0;
    uint8_t triggers = 0;

    bool operator==(const ActionZones&) const = default;
};

inline ActionZones classify_zones(const Smash4Pad& pad) noexcept {
    ActionZones z{};
    z.action_buttons = static_cast<uint16_t>(pad.buttons & kActionButtons);
    if (pad.sx <= -kMainDashSmash) z.main_x = -3;
    else if (pad.sx <= -kMainTiltMid) z.main_x = -2;
    else if (pad.sx <= -kMainWalkTilt) z.main_x = -1;
    else if (pad.sx >= kMainDashSmash) z.main_x = 3;
    else if (pad.sx >= kMainTiltMid) z.main_x = 2;
    else if (pad.sx >= kMainWalkTilt) z.main_x = 1;

    if (pad.sy <= -kMainDashSmash) z.main_y = -4;
    else if (pad.sy <= kMainCrouch) z.main_y = -3;
    else if (pad.sy <= -kMainTiltMid) z.main_y = -2;
    else if (pad.sy <= -kMainWalkTilt) z.main_y = -1;
    else if (pad.sy >= kMainDashSmash) z.main_y = 5;
    else if (pad.sy >= kMainTapJump) z.main_y = 4;
    else if (pad.sy >= kMainRunTapJump) z.main_y = 3;
    else if (pad.sy >= kMainTiltMid) z.main_y = 2;
    else if (pad.sy >= kMainWalkTilt) z.main_y = 1;

    if (pad.cx <= -kCStickLine) z.c_x = -1;
    else if (pad.cx >= kCStickLine) z.c_x = 1;

    if (pad.cy <= -kCStickLine) z.c_y = -1;
    else if (pad.cy >= kCStickLine) z.c_y = 1;

    if (pad.tl >= kTriggerLine) z.triggers |= 0x01u;
    if (pad.tr >= kTriggerLine) z.triggers |= 0x02u;
    return z;
}

inline bool same_action_zone(const Smash4Pad& a, const Smash4Pad& b) noexcept {
    return classify_zones(a) == classify_zones(b);
}

inline bool axis_worse(int prev_zone, int sugg_zone, int real_zone) noexcept {
    if (sugg_zone == real_zone) return false;
    if (prev_zone == real_zone || (sugg_zone > real_zone) != (prev_zone > real_zone)) return true;
    return std::abs(sugg_zone - real_zone) > std::abs(prev_zone - real_zone);
}

inline uint32_t worse_cost(const Smash4Pad& previous, const Smash4Pad& suggested, const Smash4Pad& real) noexcept {
    const uint16_t prev_wrong = static_cast<uint16_t>((previous.buttons ^ real.buttons) & kActionButtons);
    const uint16_t sugg_wrong = static_cast<uint16_t>((suggested.buttons ^ real.buttons) & kActionButtons);
    if ((sugg_wrong & ~prev_wrong) != 0u) {
        return 3u;
    }
    if (sugg_wrong != prev_wrong) {
        return 0u;
    }

    const ActionZones p = classify_zones(previous);
    const ActionZones s = classify_zones(suggested);
    const ActionZones r = classify_zones(real);
    const bool analog_worse =
        axis_worse(p.main_x, s.main_x, r.main_x) ||
        axis_worse(p.main_y, s.main_y, r.main_y) ||
        axis_worse(p.c_x, s.c_x, r.c_x) ||
        axis_worse(p.c_y, s.c_y, r.c_y) ||
        axis_worse(static_cast<int>(p.triggers & 0x01u), static_cast<int>(s.triggers & 0x01u),
                   static_cast<int>(r.triggers & 0x01u)) ||
        axis_worse(static_cast<int>((p.triggers >> 1) & 0x01u), static_cast<int>((s.triggers >> 1) & 0x01u),
                   static_cast<int>((r.triggers >> 1) & 0x01u));
    return analog_worse ? 1u : 0u;
}

inline bool test_lie_enabled() noexcept {
    static const bool enabled = [] {
        const char* v = std::getenv("SM4SHNET_TEST_EARLY_LIE");
        return v != nullptr && std::strcmp(v, "1") == 0;
    }();
    return enabled;
}

inline Smash4Pad apply_test_lie(Smash4Pad pad, bool force_lie = false) noexcept {
    if (!force_lie && !test_lie_enabled()) return pad;
    pad.buttons ^= static_cast<uint16_t>(kBtnA | kBtnB);
    pad.sx = pad.sx >= 0 ? static_cast<int8_t>(-kStickMax) : static_cast<int8_t>(kStickMax);
    return pad;
}

// Smart spring-return prediction for Smash 4 nn_hpad:
// Preserves held buttons, dashes, tilts, and outward motion; clears single-frame Start pulse
// and settles inward-decaying sticks/C-sticks/triggers cleanly to neutral.
inline void smash4_predict_next(const uint8_t* prev2_bytes,
                                const uint8_t* prev1_bytes,
                                uint8_t* io_predicted) noexcept {
    if (!prev1_bytes || !io_predicted) return;
    Smash4Pad chosen = unpack_smash4_pad(prev1_bytes);
    chosen.buttons = static_cast<uint16_t>(chosen.buttons & ~kBtnStart);
    if (prev2_bytes != nullptr) {
        const Smash4Pad prev2 = unpack_smash4_pad(prev2_bytes);
        auto decay_axis = [](int8_t prev_v, int8_t cur_v, int8_t high_thresh, int8_t settle_thresh) -> int8_t {
            const int ap = std::abs(static_cast<int>(prev_v));
            const int ac = std::abs(static_cast<int>(cur_v));
            if (ac > 0 && ac < settle_thresh && ap >= high_thresh && ac < ap) {
                return 0;
            }
            return cur_v;
        };
        chosen.sx = decay_axis(prev2.sx, chosen.sx, 30, 10);
        chosen.sy = decay_axis(prev2.sy, chosen.sy, 30, 10);
        chosen.cx = decay_axis(prev2.cx, chosen.cx, kCStickLine, kCStickLine);
        chosen.cy = decay_axis(prev2.cy, chosen.cy, kCStickLine, kCStickLine);
        if (chosen.tl > 0u && chosen.tl < 24u && prev2.tl >= kTriggerLine) {
            chosen.tl = 0u;
        }
        if (chosen.tr > 0u && chosen.tr < 24u && prev2.tr >= kTriggerLine) {
            chosen.tr = 0u;
        }
    }
    pack_smash4_pad(chosen, io_predicted);
}

inline const InputClassifierVTable& smash4_hpad_classifier() noexcept {
    static constexpr InputClassifierVTable kVTable{
        /*.input_size =*/ kSmash4InputSize,
        /*.meaningful_change =*/ [](const uint8_t* now, const uint8_t* before, uint8_t rules) noexcept -> bool {
            return matters(unpack_smash4_pad(now), unpack_smash4_pad(before), static_cast<EarlyRules>(rules));
        },
        /*.worse_cost =*/ [](const uint8_t* prev, const uint8_t* sugg, const uint8_t* real) noexcept -> uint32_t {
            return worse_cost(unpack_smash4_pad(prev), unpack_smash4_pad(sugg), unpack_smash4_pad(real));
        },
        /*.same_action_zone =*/ [](const uint8_t* a, const uint8_t* b) noexcept -> bool {
            return same_action_zone(unpack_smash4_pad(a), unpack_smash4_pad(b));
        },
        /*.sanitize =*/ [](uint8_t* bytes) noexcept {
            const Smash4Pad p = unpack_smash4_pad(bytes);
            pack_smash4_pad(p, bytes);
        },
        /*.predict_next =*/ &smash4_predict_next,
    };
    return kVTable;
}

// ------------------------------------------------ Generic 14-byte VPAD / Cemu-Poyo WireInput

// Matches Cemu-Poyo's 14-byte RollbackNet::WireInput layout:
//   buttons(u32 BE) + lx,ly,rx,ry(i16 BE) + tl,tr(u8) = 14 bytes (15-byte S4NT wire stride).
constexpr uint8_t kGenericVpadInputSize = 14u;
constexpr size_t kGenericVpadWireStride = static_cast<size_t>(kGenericVpadInputSize) + 1u; // 15 bytes

// BrawlOnline-equivalent analog buckets scaled to int16_t [-32767, 32767]:
//   0.28 -> 9175, 0.65 -> 21299, 0.85 -> 27852; triggers: 45 / 140.
constexpr int16_t kVpadAxisBucket1 = 9175;
constexpr int16_t kVpadAxisBucket2 = 21299;
constexpr int16_t kVpadAxisBucket3 = 27852;
constexpr uint8_t kVpadTriggerBucket1 = 45u;
constexpr uint8_t kVpadTriggerBucket2 = 140u;

struct GenericVpadWireInput {
    uint32_t buttons = 0u;
    int16_t lx = 0;
    int16_t ly = 0;
    int16_t rx = 0;
    int16_t ry = 0;
    uint8_t tl = 0u;
    uint8_t tr = 0u;

    bool operator==(const GenericVpadWireInput&) const = default;
};

inline void pack_vpad_input(const GenericVpadWireInput& in, uint8_t out[kGenericVpadInputSize]) noexcept {
    wire::write_u32_be(out + 0, in.buttons);
    wire::write_u16_be(out + 4, static_cast<uint16_t>(in.lx));
    wire::write_u16_be(out + 6, static_cast<uint16_t>(in.ly));
    wire::write_u16_be(out + 8, static_cast<uint16_t>(in.rx));
    wire::write_u16_be(out + 10, static_cast<uint16_t>(in.ry));
    out[12] = in.tl;
    out[13] = in.tr;
}

inline GenericVpadWireInput unpack_vpad_input(const uint8_t in[kGenericVpadInputSize]) noexcept {
    GenericVpadWireInput out{};
    out.buttons = wire::rd_u32_be(in + 0);
    out.lx = static_cast<int16_t>(wire::rd_u16_be(in + 4));
    out.ly = static_cast<int16_t>(wire::rd_u16_be(in + 6));
    out.rx = static_cast<int16_t>(wire::rd_u16_be(in + 8));
    out.ry = static_cast<int16_t>(wire::rd_u16_be(in + 10));
    out.tl = in[12];
    out.tr = in[13];
    return out;
}

inline InputBlob pack_vpad_blob(const GenericVpadWireInput& in, uint8_t flags = 0u) noexcept {
    InputBlob blob{};
    pack_vpad_input(in, blob.data.data());
    blob.flags = flags;
    return blob;
}

inline GenericVpadWireInput unpack_vpad_blob(const InputBlob& blob) noexcept {
    return unpack_vpad_input(blob.data.data());
}

inline int vpad_axis_bucket(int16_t v) noexcept {
    if (v <= -kVpadAxisBucket3) return -3;
    if (v <= -kVpadAxisBucket2) return -2;
    if (v <= -kVpadAxisBucket1) return -1;
    if (v >= kVpadAxisBucket3) return 3;
    if (v >= kVpadAxisBucket2) return 2;
    if (v >= kVpadAxisBucket1) return 1;
    return 0;
}

inline int vpad_trigger_bucket(uint8_t v) noexcept {
    if (v >= kVpadTriggerBucket2) return 2;
    if (v >= kVpadTriggerBucket1) return 1;
    return 0;
}

inline const InputClassifierVTable& generic_vpad_classifier() noexcept {
    static constexpr InputClassifierVTable kVTable{
        /*.input_size =*/ kGenericVpadInputSize,
        /*.meaningful_change =*/ [](const uint8_t* now_b, const uint8_t* bef_b, uint8_t rules) noexcept -> bool {
            const GenericVpadWireInput n = unpack_vpad_input(now_b);
            const GenericVpadWireInput b = unpack_vpad_input(bef_b);
            if (static_cast<EarlyRules>(rules) == EarlyRules::kPresses) {
                if ((n.buttons & ~b.buttons) != 0u) return true;
                auto out_cross = [](int bn, int bb) {
                    return std::abs(bn) > std::abs(bb) || (bn != 0 && (bn > 0) != (bb > 0));
                };
                return out_cross(vpad_axis_bucket(n.lx), vpad_axis_bucket(b.lx)) ||
                       out_cross(vpad_axis_bucket(n.ly), vpad_axis_bucket(b.ly)) ||
                       out_cross(vpad_axis_bucket(n.rx), vpad_axis_bucket(b.rx)) ||
                       out_cross(vpad_axis_bucket(n.ry), vpad_axis_bucket(b.ry)) ||
                       vpad_trigger_bucket(n.tl) > vpad_trigger_bucket(b.tl) ||
                       vpad_trigger_bucket(n.tr) > vpad_trigger_bucket(b.tr);
            }
            return n.buttons != b.buttons ||
                   vpad_axis_bucket(n.lx) != vpad_axis_bucket(b.lx) ||
                   vpad_axis_bucket(n.ly) != vpad_axis_bucket(b.ly) ||
                   vpad_axis_bucket(n.rx) != vpad_axis_bucket(b.rx) ||
                   vpad_axis_bucket(n.ry) != vpad_axis_bucket(b.ry) ||
                   vpad_trigger_bucket(n.tl) != vpad_trigger_bucket(b.tl) ||
                   vpad_trigger_bucket(n.tr) != vpad_trigger_bucket(b.tr);
        },
        /*.worse_cost =*/ [](const uint8_t* prev_b, const uint8_t* sugg_b, const uint8_t* real_b) noexcept -> uint32_t {
            const GenericVpadWireInput p = unpack_vpad_input(prev_b);
            const GenericVpadWireInput s = unpack_vpad_input(sugg_b);
            const GenericVpadWireInput r = unpack_vpad_input(real_b);
            const uint32_t prev_wrong = p.buttons ^ r.buttons;
            const uint32_t sugg_wrong = s.buttons ^ r.buttons;
            if ((sugg_wrong & ~prev_wrong) != 0u) return 3u;
            if (sugg_wrong != prev_wrong) return 0u;
            const bool analog_worse =
                axis_worse(vpad_axis_bucket(p.lx), vpad_axis_bucket(s.lx), vpad_axis_bucket(r.lx)) ||
                axis_worse(vpad_axis_bucket(p.ly), vpad_axis_bucket(s.ly), vpad_axis_bucket(r.ly)) ||
                axis_worse(vpad_axis_bucket(p.rx), vpad_axis_bucket(s.rx), vpad_axis_bucket(r.rx)) ||
                axis_worse(vpad_axis_bucket(p.ry), vpad_axis_bucket(s.ry), vpad_axis_bucket(r.ry)) ||
                axis_worse(vpad_trigger_bucket(p.tl), vpad_trigger_bucket(s.tl), vpad_trigger_bucket(r.tl)) ||
                axis_worse(vpad_trigger_bucket(p.tr), vpad_trigger_bucket(s.tr), vpad_trigger_bucket(r.tr));
            return analog_worse ? 1u : 0u;
        },
        /*.same_action_zone =*/ [](const uint8_t* a_b, const uint8_t* b_b) noexcept -> bool {
            const GenericVpadWireInput a = unpack_vpad_input(a_b);
            const GenericVpadWireInput b = unpack_vpad_input(b_b);
            return a.buttons == b.buttons &&
                   vpad_axis_bucket(a.lx) == vpad_axis_bucket(b.lx) &&
                   vpad_axis_bucket(a.ly) == vpad_axis_bucket(b.ly) &&
                   vpad_axis_bucket(a.rx) == vpad_axis_bucket(b.rx) &&
                   vpad_axis_bucket(a.ry) == vpad_axis_bucket(b.ry) &&
                   vpad_trigger_bucket(a.tl) == vpad_trigger_bucket(b.tl) &&
                   vpad_trigger_bucket(a.tr) == vpad_trigger_bucket(b.tr);
        },
        /*.sanitize =*/ nullptr,
        /*.predict_next =*/ nullptr,
    };
    return kVTable;
}

} // namespace wiiunet::smash4
