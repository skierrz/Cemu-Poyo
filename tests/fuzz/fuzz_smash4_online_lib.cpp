// SPDX-License-Identifier: MPL-2.0 OR GPL-3.0-or-later
//
// Production ASan+UBSan+libFuzzer target covering live libs/smash4_online/
// parsers: ruleset_json, replay_format + spectate_stream, mii_sync, and
// nametag_filter + nametag_prefs.

#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "smash4_online/nametag_prefs.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/ruleset_json.h"
#include "smash4_online/spectate_stream.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace smash4_online;

constexpr size_t kMaxFuzzInputBytes = 128u * 1024u;

inline void fuzz_check_impl(bool cond, const char* expr, int line) noexcept {
    if (!cond) {
        std::fprintf(stderr, "FUZZ_CHECK FAILED (fuzz_smash4_online_lib.cpp:%d): %s\n", line, expr);
        std::fflush(stderr);
        std::abort();
    }
}
#define fuzz_check(cond) fuzz_check_impl((cond), #cond, __LINE__)

void fuzz_ruleset_json(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), std::min<size_t>(size, 32768u));

    CustomRulesetJson ruleset{};
    std::string err;
    if (parse_custom_ruleset_json(text, ruleset, &err)) {
        std::string val_err;
        fuzz_check(validate_custom_ruleset_json(ruleset, &val_err));
        if (ruleset.game == "4xm") {
            fuzz_check(ruleset.handicap_max_percent <= kMaxFourXmHandicapPct);
        }
        const std::string reserialized = serialize_custom_ruleset_json(ruleset);
        CustomRulesetJson reparsed{};
        fuzz_check(parse_custom_ruleset_json(reserialized, reparsed, &err));
        fuzz_check(reparsed == ruleset);

        (void)ruleset.to_mod_ruleset_config();
        (void)ruleset.to_custom_room_ruleset(RoomMatchFormat::kSingles1v1);
        (void)ruleset.to_native_room_rules_extended();
        (void)ruleset.to_ranked_stage_ruleset_config();
    }

    std::string norm;
    (void)normalize_ruleset_game_slug(text.substr(0u, std::min<size_t>(text.size(), 96u)), norm, &err);
    (void)normalize_ruleset_manifest_sha256(text.substr(0u, std::min<size_t>(text.size(), 96u)), norm, &err);
    (void)normalize_ruleset_code(text.substr(0u, std::min<size_t>(text.size(), 32u)), norm);
}

void exercise_replay_cursor(ParsedSm4Rep parsed, const uint8_t* hints, size_t hint_len) {
    ReplayCursor cursor;
    if (!cursor.load_from_parsed(std::move(parsed))) {
        return;
    }
    cursor.play();
    const uint32_t total = cursor.state().total_frames;

    if (hint_len >= 4u) {
        static constexpr float kSpeeds[6] = { 0.25f, 0.5f, 1.0f, 1.5f, 2.0f, 4.0f };
        cursor.set_speed(kSpeeds[hints[0] % 6u]);
        cursor.set_keyframe_interval(static_cast<int32_t>((hints[1] % 64u) + 1u));
        (void)cursor.compute_steps_for_host_tick();
    }

    ReplayCursorStep step{};
    const uint32_t max_steps = std::min<uint32_t>(total + 2u, 48u);
    for (uint32_t i = 0u; i < max_steps; ++i) {
        if (!cursor.next_frame(step)) break;
        if (step.capture_keyframe_before) {
            cursor.record_keyframe(step.frame_index);
        }
        if (replay_mode_strips_start(cursor.meta().netplay_mode)) {
            for (uint8_t s = 0u; s < step.num_players && s < wiiunet::kMaxPlayers; ++s) {
                fuzz_check((step.slots[s].pad.buttons & wiiunet::smash4::kBtnStart) == 0u);
            }
        }
    }

    if (total > 0u) {
        ReplaySeekPlan plan{};
        const int32_t target = (hint_len >= 2u)
                                   ? static_cast<int32_t>(hints[hint_len - 1u] % total)
                                   : 0;
        (void)cursor.seek_to_frame(target, &plan);
        (void)cursor.seek_relative_frames(-8, &plan);
        (void)cursor.seek_relative_frames(12, &plan);
    }
}

void fuzz_replay_and_spectate(const uint8_t* data, size_t size) {
    std::string err;

    // 1. Live .sm4rep v1/v2 container parser + round-trip + ReplayCursor
    ParsedSm4Rep parsed{};
    if (parse_sm4rep_bytes(data, size, parsed, &err)) {
        fuzz_check(parsed.meta.num_players >= 1u && parsed.meta.num_players <= wiiunet::kMaxPlayers);
        fuzz_check(parsed.frames.size() <= kMaxReplayFrames);
        if (parsed.frames.size() <= 256u) {
            std::vector<uint8_t> reenc;
            if (serialize_sm4rep_bytes(parsed.meta, parsed.frames, parsed.summary, reenc, &err)) {
                ParsedSm4Rep rt{};
                fuzz_check(parse_sm4rep_bytes(reenc.data(), reenc.size(), rt, &err));
                fuzz_check(rt.frames.size() == parsed.frames.size());
            }
        }
        exercise_replay_cursor(std::move(parsed), data, std::min<size_t>(size, 32u));
    }

    // 2. Live S4SP spectate chunk decoder + SpectateClient fragmented ingestion
    SpectateChunkHeader hdr{};
    (void)peek_spectate_chunk_header(data, size, hdr);

    SpectateChunk chunk{};
    size_t consumed = 0u;
    if (decode_spectate_chunk(data, size, chunk, &consumed) == SpectateDecodeStatus::kOk) {
        fuzz_check(consumed <= size);
        if (chunk.header.kind == SpectateChunkKind::kHeader) {
            ParsedSm4Rep shell{};
            if (build_parsed_sm4rep_from_spectate_header(
                    chunk.stream_header, chunk.decoded_match_setup, shell, &err)) {
                exercise_replay_cursor(std::move(shell), data, std::min<size_t>(size, 16u));
            }
        }
    }

    SpectateClient client;
    client.configure(SpectateJitterConfig::from_target_buffer(60u));
    client.start();
    const size_t split = size / 2u;
    if (split > 0u) {
        (void)client.feed_bytes(data, split, &err);
        (void)client.feed_bytes(data + split, size - split, &err);
    } else {
        (void)client.feed_bytes(data, size, &err);
    }
    (void)client.evaluate_live_edge();
    ReplayCursorStep step{};
    (void)client.step_playback_frame(step);

    // 3. Stride-10 XOR-delta + RLE spectate decompressor
    if (size >= 2u) {
        const size_t expected = static_cast<size_t>(data[0] % 64u) + 1u;
        std::vector<ReplaySlotInput> slots(expected);
        if (decompress_spectate_slot_frames(data + 1u, size - 1u, expected, slots.data())) {
            std::vector<uint8_t> recomp;
            fuzz_check(compress_spectate_slot_frames(slots.data(), slots.size(), recomp));
        }
    }
}

void fuzz_mii_sync(const uint8_t* data, size_t size) {
    std::string err;

    for (bool allow_custom : { false, true }) {
        CustomMiiSyncRecord rec{};
        if (decode_custom_mii_sync_wire(data, size, rec, allow_custom)) {
            std::vector<uint8_t> enc;
            fuzz_check(encode_custom_mii_sync_wire(rec, enc, allow_custom));
            CustomMiiSyncRecord rt{};
            fuzz_check(decode_custom_mii_sync_wire(enc.data(), enc.size(), rt, allow_custom));
            fuzz_check(rt == rec);

            CustomMiiSyncRecord clean = rec;
            fuzz_check(scrub_custom_mii_sync_record_name(clean));
            CustomMiiSyncRecord def_ov{};
            fuzz_check(build_default_appearance_mii_override(rec, allow_custom, def_ov));
        }

        DecodedHandshakeAppBlob ab{};
        if (decode_handshake_app_blob(data, size, ab, allow_custom)) {
            std::vector<uint8_t> enc;
            const std::vector<uint8_t>* s4cp_ptr = ab.has_s4cp ? &ab.s4cp_wire : nullptr;
            const CustomMiiSyncRecord* mii_ptr = ab.has_custom_mii ? &ab.custom_mii : nullptr;
            if (encode_handshake_app_blob(s4cp_ptr, mii_ptr, enc, allow_custom)) {
                DecodedHandshakeAppBlob rt{};
                fuzz_check(decode_handshake_app_blob(enc.data(), enc.size(), rt, allow_custom));
                fuzz_check(rt.has_s4cp == ab.has_s4cp);
                fuzz_check(rt.has_custom_mii == ab.has_custom_mii);
            }
        }

        std::vector<SlotMiiEntry> table;
        if (decode_mii_table_wire(data, size, table, allow_custom, &err)) {
            fuzz_check(table.size() <= kMiiTableMaxEntries);
            std::vector<uint8_t> enc;
            fuzz_check(encode_mii_table_wire(table, enc, allow_custom, &err));
            std::vector<SlotMiiEntry> rt;
            fuzz_check(decode_mii_table_wire(enc.data(), enc.size(), rt, allow_custom, &err));
            fuzz_check(rt == table);
        }
    }

    (void)validate_ffl_store_data(data, size);
    std::array<uint8_t, kFflAdditionalInfoSize> add_info{};
    (void)decode_ffl_store_data_to_additional_info(data, size, add_info.data(), add_info.size());

    const std::string_view text(reinterpret_cast<const char*>(data), std::min<size_t>(size, 8192u));
    (void)classify_ffl_database_path(text.substr(0u, std::min<size_t>(text.size(), 256u)));

    std::vector<SlotMiiEntry> json_miis;
    bool had_miis = false;
    if (extract_miis_from_meta_json(text, false, json_miis, &had_miis, &err) && had_miis && !json_miis.empty()) {
        std::string merged;
        if (merge_miis_into_meta_json("{}", json_miis, false, merged, &err)) {
            std::vector<SlotMiiEntry> rt;
            bool rt_had = false;
            fuzz_check(extract_miis_from_meta_json(merged, false, rt, &rt_had, &err));
            fuzz_check(rt_had && rt == json_miis);
        }
    }
}

void fuzz_nametag_filter_and_prefs(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), std::min<size_t>(size, 4096u));

    const std::string norm0 = normalize_nametag_for_filter(text, false);
    const std::string norm1 = normalize_nametag_for_filter(text, true);
    (void)collapse_nametag_repeats(norm0, 1u);
    (void)collapse_nametag_repeats(norm1, 2u);
    (void)matches_nametag_slur_filter(text);

    const std::string filtered = filter_synced_custom_nametag(text);
    if (!filtered.empty()) {
        // Slur filter must never re-flag an accepted tag; third pass is always idempotent
        // (second pass trims any leading spaces exposed after stripping leading control bytes).
        const std::string filtered_twice = filter_synced_custom_nametag(filtered);
        const std::string filtered_thrice = filter_synced_custom_nametag(filtered_twice);
        fuzz_check(filtered_thrice == filtered_twice);
        fuzz_check(!matches_nametag_slur_filter(filtered));
    }

    std::string pref_key;
    if (normalize_nametag_pref_key(text.substr(0u, std::min<size_t>(text.size(), 64u)), pref_key)) {
        fuzz_check(!pref_key.empty() && pref_key.size() <= kMaxNametagPrefKeyLen);
    }

    NametagPrefsStore store{};
    std::string err;
    if (parse_nametag_prefs_json(text, store, &err)) {
        fuzz_check(store.entries.size() <= kMaxNametagPrefsEntries);
        const std::string ser = serialize_nametag_prefs_json(store);
        NametagPrefsStore rt{};
        fuzz_check(parse_nametag_prefs_json(ser, rt, &err));
        fuzz_check(rt == store);
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u || size > kMaxFuzzInputBytes) {
        return 0;
    }

    if (size >= 7u && std::memcmp(data, "SM4REPB", 7u) == 0) {
        fuzz_replay_and_spectate(data, size);
        return 0;
    }
    if (size >= 4u && std::memcmp(data, "S4SP", 4u) == 0) {
        fuzz_replay_and_spectate(data, size);
        return 0;
    }
    if (size >= 4u && (std::memcmp(data, "S4M2", 4u) == 0 ||
                       std::memcmp(data, "S4AB", 4u) == 0 ||
                       std::memcmp(data, "S4MT", 4u) == 0)) {
        fuzz_mii_sync(data, size);
        return 0;
    }
    if (data[0] == '{' || data[0] == '[') {
        fuzz_ruleset_json(data, size);
        fuzz_nametag_filter_and_prefs(data, size);
        fuzz_mii_sync(data, size);
        return 0;
    }

    switch (data[0] % 4u) {
    case 0u:
        fuzz_ruleset_json(data, size);
        break;
    case 1u:
        fuzz_replay_and_spectate(data, size);
        break;
    case 2u:
        fuzz_mii_sync(data, size);
        break;
    case 3u:
    default:
        fuzz_nametag_filter_and_prefs(data, size);
        break;
    }
    return 0;
}

#ifndef FOURGLORY_LIBFUZZER
#include "fuzz_standalone_driver.h"

namespace {

std::vector<std::vector<uint8_t>> build_builtin_seeds() {
    std::vector<std::vector<uint8_t>> seeds;
    auto add_str = [&](std::string_view s) {
        seeds.emplace_back(s.begin(), s.end());
    };

    // 1. Valid vanilla & 4xM ruleset JSON seeds
    add_str(serialize_custom_ruleset_json(CustomRulesetJson::vanilla_smash4()));
    add_str(serialize_custom_ruleset_json(CustomRulesetJson::four_xm_182()));

    // 2. Valid nametag-prefs JSON & tricky UTF-8 nametag seeds
    {
        NametagPrefsStore st{};
        NametagPrefsEntry e{};
        e.nametag = "PLAYER1";
        e.gc_trigger_fix = true;
        e.handicap_idx = 2u;
        st.upsert(e);
        add_str(serialize_nametag_prefs_json(st));
    }
    add_str("C\xC3\xA9m\xC3\xBC\xCC\x81_4G!");

    // 3. Valid S4M2 + S4AB + S4MT Mii sync wire seeds + meta_json["miis"]
    {
        CustomMiiSyncRecord rec{};
        if (build_default_custom_mii_sync_record(kMiiClassBrawler, rec)) {
            std::vector<uint8_t> s4m2;
            if (encode_custom_mii_sync_wire(rec, s4m2, false)) {
                seeds.push_back(s4m2);
            }
            std::vector<uint8_t> s4ab;
            if (encode_handshake_app_blob(nullptr, &rec, s4ab, false)) {
                seeds.push_back(s4ab);
            }
            SlotMiiEntry entry{};
            entry.slot = 0u;
            entry.record = rec;
            std::vector<SlotMiiEntry> entries = { entry };
            std::vector<uint8_t> s4mt;
            std::string err;
            if (encode_mii_table_wire(entries, s4mt, false, &err)) {
                seeds.push_back(s4mt);
            }
            std::string meta_json;
            if (merge_miis_into_meta_json("{\"mode\":\"unranked\"}", entries, false, meta_json, &err)) {
                add_str(meta_json);
            }
        }
    }

    // 4. Valid .sm4rep v2 replay & S4SP end chunk
    {
        ReplayMatchMeta meta{};
        meta.num_players = 2u;
        meta.format_version = kSm4RepVersionV2;
        meta.sim_version = kSm4RepSimVersion;
        meta.engine_version = kSm4RepEngineVersion;
        meta.stage_id = 1u;
        ReplayRecorder rec;
        rec.begin(meta, 16u);
        std::array<ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
        slots[0].input_flags = kReplayInputFlagConnected;
        slots[1].input_flags = kReplayInputFlagConnected;
        for (int32_t f = 0; f < 4; ++f) {
            (void)rec.on_confirmed_replay_frame(f, slots, static_cast<uint64_t>(f), static_cast<uint32_t>(f));
        }
        ReplayEndSummary summary{};
        summary.final_frame = 4u;
        summary.end_flags = kReplayEndFlagCompleted;
        std::vector<uint8_t> rep_bytes;
        std::string err;
        if (rec.serialize(summary, rep_bytes, &err)) {
            seeds.push_back(std::move(rep_bytes));
        }

        std::vector<uint8_t> s4sp_end;
        if (encode_spectate_end_chunk(summary, 1u, 0x12345678u, s4sp_end)) {
            seeds.push_back(std::move(s4sp_end));
        }
    }

    return seeds;
}

} // namespace

int main(int argc, char** argv) {
    return fourglory_fuzz::run_standalone(argc, argv, build_builtin_seeds());
}
#endif
