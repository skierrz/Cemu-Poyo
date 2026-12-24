// SPDX-License-Identifier: MPL-2.0 OR GPL-3.0-or-later
//
// Production ASan+UBSan+libFuzzer target covering Cemu-Poyo's live ForGlory
// IPC JSON, RoomRoster, Chat, Handover, OnlineHygiene, and Smash4Online pure parsers.

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryChatText.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include "smash4_online/matchmaking_client.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Minimal symbol definitions required by CoreBackendMmSocket.cpp when linked standalone.
namespace ForGloryOnline::CoreBackend::Detail {
std::mutex g_cbMtx;
BrawlOnlineCore::HostCallbacks g_callbacks{};
} // namespace ForGloryOnline::CoreBackend::Detail

namespace {

constexpr size_t kMaxFuzzInputBytes = 64u * 1024u;

inline void fuzz_check_impl(bool cond, const char* expr, int line) noexcept {
    if (!cond) {
        std::fprintf(stderr, "FUZZ_CHECK FAILED (fuzz_forglory_ipc_and_chat.cpp:%d): %s\n", line, expr);
        std::fflush(stderr);
        std::abort();
    }
}
#define fuzz_check(cond) fuzz_check_impl((cond), #cond, __LINE__)

void fuzz_ipc_json(const uint8_t* data, size_t size) {
    const std::string raw(reinterpret_cast<const char*>(data), std::min<size_t>(size, 32768u));

    // Exercise depth guard first (must reject deeply nested payloads before picojson::parse).
    const bool depth_ok = ForGloryOnline::Hygiene::ValidateJsonNestingDepth(raw);
    if (depth_ok) {
        picojson::value root;
        const std::string parse_err = picojson::parse(root, raw);
        if (parse_err.empty() && root.is<picojson::object>()) {
            const auto& obj = root.get<picojson::object>();
            auto get_str = [&](const char* k) -> std::string {
                const auto it = obj.find(k);
                return (it != obj.end() && it->second.is<std::string>()) ? it->second.get<std::string>() : std::string{};
            };
            auto get_bool = [&](const char* k) -> std::optional<bool> {
                const auto it = obj.find(k);
                if (it != obj.end() && it->second.is<bool>()) {
                    return it->second.get<bool>();
                }
                return std::nullopt;
            };
            auto get_int = [&](const char* k) -> std::optional<int> {
                const auto it = obj.find(k);
                if (it != obj.end() && it->second.is<double>()) {
                    int v = 0;
                    if (ForGloryOnline::Hygiene::TryDoubleToExactInt(it->second.get<double>(), v)) {
                        return v;
                    }
                }
                return std::nullopt;
            };

            const std::string kind = get_str("kind");
            const std::string action = get_str("action");
            const std::string code = get_str("code");
            const std::string connect_code = get_str("connectCode");
            const std::string queue = get_str("queue");
            const bool paired = get_bool("paired").value_or(false);
            (void)ForGloryOnline::ClassifyJoinRoomIpcPayload(kind, action, code, connect_code, queue, paired);

            const auto raw_online = get_int("inputDelay");
            const auto raw_offline = get_int("offlineDelay");
            const auto match_offline = get_bool("matchOfflineDelay");
            const auto dec = ForGloryOnline::ParseInputDelayIpcValues(raw_online, raw_offline, match_offline);
            if (dec.valid) {
                if (dec.hasOnlineSetting) {
                    fuzz_check(dec.onlinePolicy.fixedFrames >= ForGloryOnline::kMinInputDelayFrames &&
                               dec.onlinePolicy.fixedFrames <= ForGloryOnline::kMaxInputDelayFrames);
                }
                if (dec.hasOfflineSetting) {
                    fuzz_check(dec.offlinePolicy.explicitFrames >= ForGloryOnline::kMinInputDelayFrames &&
                               dec.offlinePolicy.explicitFrames <= ForGloryOnline::kMaxInputDelayFrames);
                }
            }

            // Exercise TryDoubleToInt64Clamped on any numeric fields.
            for (const auto& kv : obj) {
                if (kv.second.is<double>()) {
                    int64_t clamped = 0;
                    (void)ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(kv.second.get<double>(), clamped);
                }
            }
        }
    }

    // Exercise scalar token parsers directly on raw text slices.
    const std::string_view sv(raw);
    ForGloryOnline::DelayMode dm = ForGloryOnline::DelayMode::Auto;
    (void)ForGloryOnline::ParseDelayMode(sv, dm);
    (void)ForGloryOnline::ParseAutoDelayProfile(sv);
    int parsed_frames = 0;
    if (ForGloryOnline::ParseClampedDelayFrames(sv, parsed_frames)) {
        fuzz_check(parsed_frames >= ForGloryOnline::kMinInputDelayFrames &&
                   parsed_frames <= ForGloryOnline::kMaxInputDelayFrames);
    }
    bool bval = false;
    (void)ForGloryOnline::detail::ParseOptionalBoolToken(sv, bval);
    (void)ForGloryOnline::ResolveDelayPolicy(sv, sv, sv, sv, parsed_frames);
}

void fuzz_room_roster_and_helpers(const uint8_t* data, size_t size) {
    namespace D = ForGloryOnline::CoreBackend::Detail;

    D::RoomRosterPacket roster{};
    if (D::DecodeRoomRoster(data, size, roster)) {
        fuzz_check(roster.members.size() <= wiiunet::kMaxPlayers);
        std::vector<uint8_t> reenc;
        fuzz_check(D::EncodeRoomRoster(roster, reenc));
        D::RoomRosterPacket rt{};
        fuzz_check(D::DecodeRoomRoster(reenc.data(), reenc.size(), rt));
        fuzz_check(rt.roomCode == roster.roomCode);
        fuzz_check(rt.hostSlot == roster.hostSlot);
        fuzz_check(rt.rosterSeq == roster.rosterSeq);
        fuzz_check(rt.members.size() == roster.members.size());
    }

    std::vector<uint8_t> dgram(data, data + std::min<size_t>(size, 512u));
    (void)D::StampRoomRosterFlagOnOutboundSm4m(dgram);

    const std::string_view sv(reinterpret_cast<const char*>(data), std::min<size_t>(size, 256u));
    std::string host;
    uint16_t port = 0u;
    (void)D::ParseHostPort(sv, host, port, 40500u);

    std::array<uint8_t, 32> sha{};
    (void)D::ParseHexSha256(sv, sha);

    smash4_online::MatchQueueMode qmode = smash4_online::MatchQueueMode::kForGlory1v1;
    uint8_t max_players = 2u;
    (void)D::ParseQueueModeFromName(sv, qmode, max_players);

    std::array<uint8_t, 16> uid{};
    D::HexToBytesLoose(std::string(sv.substr(0u, std::min<size_t>(sv.size(), 64u))), uid.data(), uid.size());
    (void)D::BytesToHexLower(uid.data(), uid.size());
    (void)D::GenerateClientId(sv, sv);
    (void)D::TrimAscii(sv);
    (void)D::ToLowerAscii(sv);

    std::vector<uint8_t> state_wire;
    (void)D::EncodeRoomMemberState(
        12345ull,
        sv.substr(0u, std::min<size_t>(sv.size(), 16u)),
        size > 0u ? data[0] : 0u,
        size > 1u ? data[1] : 0xFFu,
        size > 2u ? data[2] : 0u,
        size > 3u ? data[3] : 0xFFu,
        (size > 4u && (data[4] & 1u) != 0u),
        uid,
        sv.substr(0u, std::min<size_t>(sv.size(), 64u)),
        state_wire);
}

void fuzz_chat_text_and_ui_math(const uint8_t* data, size_t size) {
    namespace CT = ForGloryOnline::ChatText;
    const std::string_view raw(reinterpret_cast<const char*>(data), std::min<size_t>(size, 2048u));

    // Verify DecodeUtf8 always makes strict forward progress on valid decodes.
    size_t pos = 0u;
    size_t steps = 0u;
    while (pos < raw.size() && steps < 4096u) {
        const size_t before = pos;
        const auto cp = CT::DecodeUtf8(raw, &pos);
        if (cp.has_value()) {
            fuzz_check(pos > before);
            fuzz_check(pos <= raw.size());
            fuzz_check(*cp <= 0x10FFFFu);
        } else {
            pos = before + 1u;
        }
        ++steps;
    }

    const size_t cp_count = CT::CountCodePoints(raw);
    (void)cp_count;

    const size_t max_cp = (size > 0u) ? static_cast<size_t>(data[0] % 128u) : 16u;
    const size_t max_bytes = (size > 1u) ? static_cast<size_t>(data[1] % 256u) : 64u;
    const std::string_view trunc = CT::Truncate(raw, max_cp, max_bytes);
    fuzz_check(trunc.size() <= max_bytes);
    fuzz_check(trunc.size() <= raw.size());
    fuzz_check(CT::CountCodePoints(trunc) <= max_cp);

    const size_t cursor = (raw.empty()) ? 0u : (static_cast<size_t>(data[0]) % (raw.size() + 1u));
    const size_t rubout = CT::WordRuboutStart(raw, cursor);
    fuzz_check(rubout <= cursor);

    const auto cleaned = CT::Clean(raw);
    if (cleaned.has_value()) {
        fuzz_check(!cleaned->empty());
        fuzz_check(cleaned->size() <= CT::kMaxMessageBytes);
        fuzz_check(CT::CountCodePoints(*cleaned) <= CT::kMaxMessageCodePoints);
        // Idempotence invariant: cleaning an already-cleaned line returns the exact same string.
        const auto cleaned_twice = CT::Clean(*cleaned);
        fuzz_check(cleaned_twice.has_value() && *cleaned_twice == *cleaned);
    }

    // Hostile float verification for Chat/Ping HUD sizing helpers.
    if (size >= 8u) {
        float f_h = 0.0f;
        float f_dpi = 0.0f;
        std::memcpy(&f_h, data, 4u);
        std::memcpy(&f_dpi, data + 4u, 4u);
        const int pct = (size >= 9u) ? static_cast<int>(static_cast<int8_t>(data[8])) * 3 : 100;
        const float px = ForGloryOnline::OnlineChatUi::ComputeChatFontPx(f_h, f_dpi, pct);
        const float pill = ForGloryOnline::OnlineChatUi::ComputeTopLeftPingPillHeight(f_h, f_dpi);
        const float off = ForGloryOnline::OnlineChatUi::ComputeTopLeftChatOffsetBelowPing(f_h, f_dpi);
        fuzz_check(std::isfinite(px) && px > 0.0f);
        fuzz_check(std::isfinite(pill) && pill > 0.0f);
        fuzz_check(std::isfinite(off) && off > 0.0f);
    }
}

void fuzz_handover_and_smash4_pure(const uint8_t* data, size_t size) {
    const std::string_view sv(reinterpret_cast<const char*>(data), std::min<size_t>(size, 512u));
    const size_t mid = sv.size() / 2u;

    (void)ForGloryOnline::ResolveS4msDisplayName(sv.substr(0u, mid), sv.substr(mid), sv.substr(0u, std::min<size_t>(sv.size(), 16u)));
    (void)ForGloryOnline::ResolveCanonicalRankedMatchId(
        sv.substr(0u, mid), (size & 1u) != 0u, static_cast<uint32_t>(size), sv.substr(mid));

    smash4_online::UserIdentity ident{};
    (void)smash4_online::parse_user_identity_json(sv, ident);

    std::string norm;
    (void)smash4_online::normalize_room_code(sv, norm);
    (void)smash4_online::parse_connect_code(sv, norm);
    (void)smash4_online::normalize_room_or_connect_code(sv, norm);
    std::array<uint8_t, smash4_online::kAccountUidBytes> uuid{};
    (void)smash4_online::parse_uuid_bytes(sv, uuid);
    const std::string detail = smash4_online::sanitize_ascii_detail(sv);
    fuzz_check(detail.size() <= smash4_online::kMmDetailMax);

    // Exercise Teams 2v2 stage strike plan & wire packet.
    if (size >= 8u) {
        std::array<ForGloryOnline::Teams2v2SeatInput, 4> seats{};
        for (size_t s = 0u; s < 4u; ++s) {
            seats[s].active = (data[s + 4u] & 1u) != 0u;
            seats[s].team = static_cast<uint8_t>(data[s] % 4u);
        }
        const auto plan = ForGloryOnline::ResolveTeams2v2StageStrikePlan(
            seats, { data[0], data[1] }, (data[2] & 1u) != 0u);
        (void)plan.FormatStatusPrompt(static_cast<int>(data[0] & 3u), data[1] & 1u, (data[2] & 2u) != 0u, (data[2] & 4u) != 0u, data[3] & 3u);
    }

    ForGloryOnline::Teams2v2StageSyncPacket sync_pkt{};
    if (ForGloryOnline::DecodeTeams2v2StageSyncPacket(data, size, sync_pkt)) {
        std::array<uint8_t, ForGloryOnline::kTeams2v2StageSyncPacketBytes> enc{};
        fuzz_check(ForGloryOnline::EncodeTeams2v2StageSyncPacket(sync_pkt, enc));
    }

    // Exercise Smash4Online.h pure helpers & CRDT / AnyonePicks state machines.
    if (size >= 12u) {
        const auto pad_slots_a = Smash4Online::BuildPostMatchCssPadSlots(
            static_cast<int>(data[0] % 8u),
            static_cast<Smash4Online::LocalPadSource>(data[1] % 4u),
            static_cast<uint32_t>(data[2] % 4u));
        const auto pad_slots_b = Smash4Online::BuildRoomCssPadSlots(
            static_cast<int>(data[0] % 8u),
            static_cast<Smash4Online::LocalPadSource>(data[1] % 4u),
            static_cast<uint32_t>(data[2] % 4u));
        fuzz_check(pad_slots_a == pad_slots_b);

        (void)Smash4Online::FormatFourXmInputBufferWarning((data[3] & 1u) != 0u, data[4]);

        Smash4Online::SssPageSyncCrdt crdt{};
        crdt.Reset(data[0] & 3u);
        for (size_t i = 1u; i + 3u < std::min<size_t>(size, 64u); i += 4u) {
            (void)crdt.ObserveLocalPage(data[i] % 4u);
            (void)crdt.ApplyRemotePage(data[i + 1u], data[i + 2u], data[i + 3u], data[i] & 7u);
            uint8_t target_page = 0xFFu;
            if (crdt.ConsumePendingSync(target_page)) {
                fuzz_check(target_page <= 2u);
            }
        }

        Smash4Online::AnyonePicksCoordinator aps{};
        aps.Reset(data[1] & 3u, static_cast<uint8_t>(data[2] & 0x0Fu));
        for (size_t i = 3u; i + 3u < std::min<size_t>(size, 64u); i += 4u) {
            (void)aps.SubmitLocalPick(data[i], data[i + 1u]);
            (void)aps.ApplyRemoteProposal(data[i + 2u], data[i], data[i + 1u]);
            (void)aps.ApplyHostDecision(data[i + 2u], data[i], data[i + 1u], data[i + 3u]);
            (void)aps.ApplyRemoteAck(data[i + 3u]);
            (void)aps.TickHostAckWait();
        }

        // Exercise OnlineHygiene port-color & delay math
        uint8_t table[8]{};
        std::array<uint8_t, 8> slot_colors{};
        for (size_t i = 0u; i < 8u; ++i) {
            slot_colors[i] = data[(i + 4u) % size];
        }
        ForGloryOnline::Hygiene::ApplySyncedPortColorsToTable(
            table, slot_colors, static_cast<int>(data[0] % 8u), data[1], (data[2] & 1u) != 0u);
        for (size_t i = 0u; i < 8u; ++i) {
            fuzz_check(table[i] <= ForGloryOnline::Hygiene::kS4msMaxPortColor ||
                       table[i] == ForGloryOnline::Hygiene::kS4msPortColorUnset);
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u || size > kMaxFuzzInputBytes) {
        return 0;
    }

    if (data[0] == '{' || data[0] == '[') {
        fuzz_ipc_json(data, size);
        fuzz_handover_and_smash4_pure(data, size);
        return 0;
    }
    if (size >= 4u && std::memcmp(data, "SM4M", 4u) == 0) {
        fuzz_room_roster_and_helpers(data, size);
        return 0;
    }

    switch (data[0] % 4u) {
    case 0u:
        fuzz_ipc_json(data, size);
        break;
    case 1u:
        fuzz_room_roster_and_helpers(data, size);
        break;
    case 2u:
        fuzz_chat_text_and_ui_math(data, size);
        break;
    case 3u:
    default:
        fuzz_handover_and_smash4_pure(data, size);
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

    add_str("{\"version\":1,\"id\":\"req-1\",\"kind\":\"queue\",\"queue\":\"unranked\",\"paired\":false}");
    add_str("{\"version\":1,\"id\":\"req-2\",\"kind\":\"join\",\"code\":\"ABCD12\"}");
    add_str("{\"version\":1,\"id\":\"req-3\",\"inputDelay\":2,\"offlineDelay\":1,\"matchOfflineDelay\":true}");
    add_str("{\"version\":1,\"id\":\"req-4\",\"inputDelay\":1e309,\"offlineDelay\":-2147483649}");
    add_str("{\"uid\":\"550e8400-e29b-41d4-a716-446655440000\",\"playKey\":\"test-key\",\"connectCode\":\"PLAY#123\",\"displayName\":\"Smasher\"}");
    add_str("GGs! \xF0\x9F\x94\xA5 \xE2\x80\xAE" "bidi\xCC\x81\xCC\x82\xCC\x83\xCC\x84   hello   world");
    add_str("[2001:db8::1]:40500");

    // Deeply nested JSON (must be caught by ValidateJsonNestingDepth before picojson)
    std::string deep(128u, '[');
    deep.append(128u, ']');
    add_str(deep);

    // Valid SM4M RoomRoster
    ForGloryOnline::CoreBackend::Detail::RoomRosterPacket r{};
    r.roomCode = "ROOM42";
    r.hostSlot = 0u;
    r.rosterSeq = 7u;
    ForGloryOnline::CoreBackend::Detail::RoomRosterMemberWire m{};
    m.slot = 0u;
    m.flags = ForGloryOnline::CoreBackend::Detail::kMmRosterFlagOccupied;
    m.connectCode = "HOST#001";
    m.displayName = "HostPlayer";
    r.members.push_back(m);
    std::vector<uint8_t> roster_wire;
    if (ForGloryOnline::CoreBackend::Detail::EncodeRoomRoster(r, roster_wire)) {
        seeds.push_back(std::move(roster_wire));
    }

    return seeds;
}

} // namespace

int main(int argc, char** argv) {
    return fourglory_fuzz::run_standalone(argc, argv, build_builtin_seeds());
}
#endif
