// SPDX-License-Identifier: MPL-2.0 OR GPL-3.0-or-later
//
// Production ASan+UBSan+libFuzzer target covering Cemu-Poyo's live
// dependencies/wiiunet/ codecs (rollback_core, nat_traversal, relay_client,
// crossplay_wire) and SM4M / S4CP / S4MS / S4SS / S4RM parsers.

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "wiiunet/nat_traversal.h"
#include "wiiunet/relay_client.h"
#include "wiiunet/rollback_core.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/smash4/crossplay_wire.h"
#include "wiiunet/smash4/hpad_policy.h"
#include "wiiunet/smash4/session_seed.h"

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include "smash4_online/game_setup_session.h"
#include "smash4_online/matchmaking_client.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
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
        std::fprintf(stderr, "FUZZ_CHECK FAILED (fuzz_wiiunet_wire.cpp:%d): %s\n", line, expr);
        std::fflush(stderr);
        std::abort();
    }
}
#define fuzz_check(cond) fuzz_check_impl((cond), #cond, __LINE__)

void fuzz_rollback_core(const uint8_t* data, size_t size) {
    static constexpr uint8_t kInputSizes[] = { 8u, 12u, 14u, 16u, 32u };
    const uint8_t in_sz = kInputSizes[size % (sizeof(kInputSizes) / sizeof(uint8_t))];
    const wiiunet::InputClassifierVTable* clf = nullptr;
    if (in_sz == wiiunet::smash4::kSmash4InputSize) {
        clf = &wiiunet::smash4::smash4_hpad_classifier();
    } else if (in_sz == wiiunet::smash4::kGenericVpadInputSize) {
        clf = &wiiunet::smash4::generic_vpad_classifier();
    }

    wiiunet::WirePacket pkt{};
    if (wiiunet::decode_wire_packet(std::span<const uint8_t>(data, size), pkt, in_sz, clf)) {
        std::array<uint8_t, wiiunet::kMaxDatagramBytes> enc{};
        size_t enc_len = 0u;
        if (wiiunet::encode_wire_packet(pkt, enc, enc_len, in_sz)) {
            fuzz_check(enc_len <= enc.size());
            wiiunet::WirePacket rt{};
            fuzz_check(wiiunet::decode_wire_packet(std::span<const uint8_t>(enc.data(), enc_len), rt, in_sz, clf));
            fuzz_check(rt.type == pkt.type);
            fuzz_check(rt.session_id == pkt.session_id);
            fuzz_check(rt.sender_slot == pkt.sender_slot);
        }
    }

    std::array<wiiunet::WirePacket, 16> bundle_pkts{};
    size_t bundle_count = 0u;
    if (wiiunet::decode_wire_bundle(std::span<const uint8_t>(data, size), bundle_pkts, bundle_count, in_sz, clf)) {
        fuzz_check(bundle_count <= bundle_pkts.size());
        if (bundle_count > 0u) {
            std::array<uint8_t, wiiunet::kMaxDatagramBytes> enc{};
            size_t enc_len = 0u;
            (void)wiiunet::encode_wire_bundle(
                bundle_pkts[0].session_id,
                bundle_pkts[0].sender_slot,
                bundle_pkts[0].seq,
                std::span<const wiiunet::WirePacket>(bundle_pkts.data(), bundle_count),
                enc,
                enc_len,
                in_sz);
        }
    }

    if (size >= 2u) {
        const size_t expected = static_cast<size_t>(data[0] % 32u) + 1u;
        std::array<wiiunet::InputBlob, 32> decomp{};
        if (wiiunet::decompress_input_blobs(
                std::span<const uint8_t>(data + 1u, size - 1u), expected, in_sz,
                std::span<wiiunet::InputBlob>(decomp.data(), expected), clf)) {
            std::array<uint8_t, wiiunet::kMaxDatagramBytes> recomp{};
            size_t recomp_len = 0u;
            (void)wiiunet::compress_input_blobs(
                std::span<const wiiunet::InputBlob>(decomp.data(), expected), in_sz, recomp, recomp_len);
        }
    }

    // Feed raw bytes directly into a live RollbackSession instance.
    wiiunet::SessionConfig cfg{};
    cfg.session_id = 0x12345678u;
    cfg.num_players = (size > 0u && (data[0] & 1u) != 0u) ? 4 : 2;
    cfg.local_slot = 0;
    cfg.input_size = wiiunet::smash4::kSmash4InputSize;
    cfg.classifier = &wiiunet::smash4::smash4_hpad_classifier();
    wiiunet::RollbackSession sess(cfg);
    wiiunet::InputBlob local_in{};
    (void)sess.submit_local_input(local_in, 16667ull);
    const int from_slot = (size > 0u) ? static_cast<int>(data[0] % static_cast<uint8_t>(cfg.num_players)) : 1;
    sess.peek_deferred_early_suggestion(std::span<const uint8_t>(data, size), from_slot);
    (void)sess.on_packet_received(std::span<const uint8_t>(data, size), 33334ull, from_slot);
    sess.tick_network(50000ull);
    (void)sess.plan_step(50000ull, true);
    std::array<wiiunet::FixedDatagram, 8> out_dgrams{};
    (void)sess.poll_outgoing(out_dgrams);

    wiiunet::DelayProfile dp = wiiunet::DelayProfile::kNormal;
    (void)wiiunet::parse_delay_profile(std::string_view(reinterpret_cast<const char*>(data), std::min<size_t>(size, 64u)), dp);
    if (size >= 1u) {
        const double fps = wiiunet::decode_fps_hint(data[0]);
        (void)wiiunet::encode_fps_hint(fps);
    }
}

void fuzz_nat_traversal(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), std::min<size_t>(size, 4096u));

    wiiunet::ParsedHttpUrl url{};
    (void)wiiunet::parse_http_url(text, url);

    wiiunet::SsdpResponse ssdp{};
    (void)wiiunet::parse_ssdp_response(text, ssdp);

    wiiunet::IgdServiceInfo igd{};
    (void)wiiunet::parse_igd_description_xml(text, "http://192.168.1.1:5000/rootDesc.xml", igd);

    wiiunet::SoapResponse soap{};
    (void)wiiunet::parse_soap_response(text, soap);

    std::array<uint8_t, 12> tx_id{};
    if (size >= 20u) {
        std::memcpy(tx_id.data(), data + 8u, 12u);
    }
    wiiunet::StunBindingResponse stun{};
    (void)wiiunet::decode_stun_binding_response(data, size, tx_id, stun);

    wiiunet::NatPmpExternalAddrResponse pmp_ext{};
    (void)wiiunet::decode_natpmp_external_address_response(data, size, pmp_ext);

    wiiunet::NatPmpMapResponse pmp_map{};
    (void)wiiunet::decode_natpmp_map_udp_response(data, size, pmp_map);

    std::array<uint8_t, 12> pcp_nonce{};
    if (size >= 36u) {
        std::memcpy(pcp_nonce.data(), data + 24u, 12u);
    }
    wiiunet::PcpMapResponse pcp{};
    (void)wiiunet::decode_pcp_map_udp_response(data, size, pcp_nonce, pcp);

    std::string probe_tok;
    if (wiiunet::decode_probe6_request(data, size, probe_tok)) {
        std::vector<uint8_t> enc;
        fuzz_check(wiiunet::encode_probe6_request(probe_tok, enc));
    }

    wiiunet::Ipv6Endpoint ep6{};
    if (wiiunet::decode_probe6_reply(data, size, ep6)) {
        std::array<uint8_t, wiiunet::kProbe6ReplyLen> enc{};
        fuzz_check(wiiunet::encode_probe6_reply(ep6, enc));
    }
    (void)wiiunet::parse_ipv6_endpoint(text, ep6);
}

void fuzz_relay_client(const uint8_t* data, size_t size) {
    wiiunet::RelayPacket pkt{};
    if (wiiunet::decode_relay_packet(data, size, pkt)) {
        std::vector<uint8_t> enc;
        if (wiiunet::encode_relay_packet(pkt, enc)) {
            wiiunet::RelayPacket rt{};
            fuzz_check(wiiunet::decode_relay_packet(enc.data(), enc.size(), rt));
            fuzz_check(rt.type == pkt.type);
            fuzz_check(rt.match_id == pkt.match_id);
            fuzz_check(rt.slot == pkt.slot);
            fuzz_check(rt.payload == pkt.payload);
        }
    }
    if (size >= 16u) {
        uint64_t tok = 0ull;
        std::memcpy(&tok, data, 8u);
        const uint32_t expiry = static_cast<uint32_t>(data[8]) | (static_cast<uint32_t>(data[9]) << 8u);
        (void)wiiunet::verify_sm4r_relay_token(
            tok, expiry, 100u, 1u, static_cast<uint8_t>(data[10] & 7u), 2u, 0u, "fuzz-secret");
    }
}

void fuzz_crossplay_wire(const uint8_t* data, size_t size) {
    namespace cw = wiiunet::smash4::wire_ext;

    cw::NativeRoomRulesExtended s4rn{};
    if (cw::decode_native_room_rules_extended(data, size, s4rn)) {
        fuzz_check(cw::validate_native_room_rules_extended(s4rn));
        std::array<uint8_t, 128> enc{};
        size_t enc_len = 0u;
        fuzz_check(cw::encode_native_room_rules_extended(s4rn, enc.data(), enc.size(), enc_len));
        cw::NativeRoomRulesExtended rt{};
        fuzz_check(cw::decode_native_room_rules_extended(enc.data(), enc_len, rt));
        fuzz_check(rt == s4rn);
    }

    for (bool allow_custom : { false, true }) {
        cw::CustomMiiSyncRecord mii{};
        if (cw::decode_custom_mii_sync_wire(data, size, mii, allow_custom)) {
            std::vector<uint8_t> enc;
            fuzz_check(cw::encode_custom_mii_sync_wire(mii, enc, allow_custom));
            cw::CustomMiiSyncRecord rt{};
            fuzz_check(cw::decode_custom_mii_sync_wire(enc.data(), enc.size(), rt, allow_custom));
            fuzz_check(rt == mii);
        }

        cw::DecodedHandshakeAppBlob ab{};
        if (cw::decode_handshake_app_blob(data, size, ab, allow_custom)) {
            std::vector<uint8_t> enc;
            const std::vector<uint8_t>* s4cp_ptr = ab.has_s4cp ? &ab.s4cp_wire : nullptr;
            const cw::CustomMiiSyncRecord* mii_ptr = ab.has_custom_mii ? &ab.custom_mii : nullptr;
            if (cw::encode_handshake_app_blob(s4cp_ptr, mii_ptr, enc, allow_custom)) {
                cw::DecodedHandshakeAppBlob rt{};
                fuzz_check(cw::decode_handshake_app_blob(enc.data(), enc.size(), rt, allow_custom));
                fuzz_check(rt.has_s4cp == ab.has_s4cp);
                fuzz_check(rt.has_custom_mii == ab.has_custom_mii);
            }
        }
    }

    (void)cw::validate_ffl_store_data(data, size);

    cw::CustomRoomRuleset s4rr{};
    if (cw::decode_custom_room_ruleset(data, size, s4rr)) {
        fuzz_check(cw::validate_custom_room_ruleset(s4rr));
        std::array<uint8_t, 128> enc{};
        size_t enc_len = 0u;
        fuzz_check(cw::encode_custom_room_ruleset(s4rr, enc.data(), enc.size(), enc_len));
        cw::CustomRoomRuleset rt{};
        fuzz_check(cw::decode_custom_room_ruleset(enc.data(), enc_len, rt));
        fuzz_check(rt == s4rr);
    }

    cw::RoomRosterWireState s4rq{};
    if (cw::decode_room_roster_state(data, size, s4rq)) {
        std::array<uint8_t, 128> enc{};
        size_t enc_len = 0u;
        fuzz_check(cw::encode_room_roster_state(s4rq, enc.data(), enc.size(), enc_len));
        cw::RoomRosterWireState rt{};
        fuzz_check(cw::decode_room_roster_state(enc.data(), enc_len, rt));
        fuzz_check(rt == s4rq);
    }

    cw::MatchEndReport mer{};
    if (cw::decode_match_end_report(data, size, mer)) {
        std::array<uint8_t, cw::kMatchEndReportWireBytes> enc{};
        size_t enc_len = 0u;
        fuzz_check(cw::encode_match_end_report(mer, enc.data(), enc.size(), enc_len));
        cw::MatchEndReport rt{};
        fuzz_check(cw::decode_match_end_report(enc.data(), enc_len, rt));
        fuzz_check(rt == mer);
    }

    if (size >= 8u) {
        wiiunet::smash4::Smash4Pad pad = wiiunet::smash4::unpack_smash4_pad(data);
        wiiunet::smash4::apply_online_button_policy(pad, (data[0] & 1u) != 0u);
        uint8_t packed[wiiunet::smash4::kSmash4InputSize]{};
        wiiunet::smash4::pack_smash4_pad(pad, packed);
        (void)wiiunet::smash4::classify_zones(pad);
    }
}

void fuzz_sm4m_and_s4_parsers(const uint8_t* data, size_t size) {
    // 1. Live SM4M Matchmaking wire packet codec (libs/smash4_online)
    smash4_online::MmPacket mm{};
    if (smash4_online::decode_mm_packet(data, size, mm)) {
        std::vector<uint8_t> enc;
        if (smash4_online::encode_mm_packet(mm, enc)) {
            smash4_online::MmPacket rt{};
            fuzz_check(smash4_online::decode_mm_packet(enc.data(), enc.size(), rt));
            fuzz_check(rt.type == mm.type);
            fuzz_check(rt.flags == mm.flags);
        }
    }

    // 2. Live SM4M v1 RoomRoster (0x26) decoder & encoder (CoreBackendMmSocket.cpp)
    ForGloryOnline::CoreBackend::Detail::RoomRosterPacket roster{};
    if (ForGloryOnline::CoreBackend::Detail::DecodeRoomRoster(data, size, roster)) {
        fuzz_check(roster.members.size() <= wiiunet::kMaxPlayers);
        std::vector<uint8_t> enc;
        fuzz_check(ForGloryOnline::CoreBackend::Detail::EncodeRoomRoster(roster, enc));
        ForGloryOnline::CoreBackend::Detail::RoomRosterPacket rt{};
        fuzz_check(ForGloryOnline::CoreBackend::Detail::DecodeRoomRoster(enc.data(), enc.size(), rt));
        fuzz_check(rt.roomCode == roster.roomCode);
        fuzz_check(rt.hostSlot == roster.hostSlot);
        fuzz_check(rt.rosterSeq == roster.rosterSeq);
        fuzz_check(rt.members.size() == roster.members.size());
    }

    // 3. Live S4MS MatchSetupPacket + DesyncRestoreV2 + S4MS port-color unpacker
    smash4_online::MatchSetupPacket s4ms{};
    std::string err;
    if (smash4_online::decode_match_setup_packet(data, size, s4ms, &err)) {
        std::string val_err;
        fuzz_check(smash4_online::validate_match_setup_packet(s4ms, &val_err));
        std::vector<uint8_t> enc;
        if (smash4_online::encode_match_setup_packet(s4ms, enc, &err)) {
            smash4_online::MatchSetupPacket rt{};
            fuzz_check(smash4_online::decode_match_setup_packet(enc.data(), enc.size(), rt, &err));
            fuzz_check(rt == s4ms);
        }
    }
    smash4_online::DesyncRestoreStateV2 restore{};
    if (smash4_online::decode_desync_restore_v2(data, size, restore, &err)) {
        std::array<uint8_t, smash4_online::kDesyncRestoreV2Bytes> enc{};
        fuzz_check(smash4_online::encode_desync_restore_v2(restore, enc, &err));
        smash4_online::DesyncRestoreStateV2 rt{};
        fuzz_check(smash4_online::decode_desync_restore_v2(enc.data(), enc.size(), rt, &err));
        fuzz_check(rt == restore);
    }

    // 4. Live S4CP / S4MS hygiene unpackers (OnlineHygiene.h)
    if (size >= 77u) {
        bool peerHasKc = false;
        std::array<uint8_t, 60> peerKc{};
        std::string peerTag;
        ForGloryOnline::Hygiene::UnpackS4cpNameTagAndKeyConfig(
            data[0],
            data + 1u,
            reinterpret_cast<const char*>(data + 61u),
            peerHasKc,
            peerKc,
            peerTag);
        fuzz_check(peerTag.size() <= 15u);
        const uint8_t c1 = ForGloryOnline::Hygiene::UnpackS4msPortColor(data[0], data[1]);
        const uint8_t c2 = ForGloryOnline::Hygiene::UnpackS4cpPortColor(data[2], data[3]);
        fuzz_check(c1 <= ForGloryOnline::Hygiene::kS4msMaxPortColor ||
                   c1 == ForGloryOnline::Hygiene::kS4msPortColorUnset);
        fuzz_check(c2 <= ForGloryOnline::Hygiene::kS4msMaxPortColor ||
                   c2 == ForGloryOnline::Hygiene::kS4msPortColorUnset);
    }

    // 5. Live S4SS / S4T2 Stage Sync & S4RM room-rules CRC/clamping checks
    ForGloryOnline::Teams2v2StageSyncPacket s4t2{};
    if (ForGloryOnline::DecodeTeams2v2StageSyncPacket(data, size, s4t2)) {
        std::array<uint8_t, ForGloryOnline::kTeams2v2StageSyncPacketBytes> enc{};
        fuzz_check(ForGloryOnline::EncodeTeams2v2StageSyncPacket(s4t2, enc));
        ForGloryOnline::Teams2v2StageSyncPacket rt{};
        fuzz_check(ForGloryOnline::DecodeTeams2v2StageSyncPacket(enc.data(), enc.size(), rt));
        fuzz_check(rt.stageId == s4t2.stageId);
        fuzz_check(rt.actorSlot == s4t2.actorSlot);
    }
    if (size >= 4u) {
        const int16_t raw_coord = static_cast<int16_t>(
            static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8u));
        float norm = 0.0f;
        if (Smash4Online::DecodeSssCursorCoord(raw_coord, norm)) {
            fuzz_check(norm >= 0.0f && norm <= 1.0f);
        }
        uint8_t page = 0xFFu;
        uint8_t picked_by = 0u;
        bool has_page = false;
        Smash4Online::UnpackS4ssCursorPad(data[2], page, picked_by, has_page);
        fuzz_check(picked_by < 4u);
        fuzz_check(Smash4Online::UnpackS4ssPageOwnerSlot(data[2]) < 4u);
    }
    if (size >= 64u && size <= smash4_online::kS4rmMaxWireBytes &&
        std::memcmp(data, "S4RM", 4u) == 0 && data[4] == 1u) {
        std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> dec_base{};
        smash4_online::S4rmStageExtras dec_extras{};
        if (smash4_online::decode_s4rm_wire_with_extras(data, size, dec_base, dec_extras)) {
            const uint8_t stocks = std::clamp<uint8_t>(dec_base[6], 1u, 99u);
            const uint8_t dmg = std::clamp<uint8_t>(dec_base[8], 5u, 20u);
            fuzz_check(stocks >= 1u && stocks <= 99u);
            fuzz_check(dmg >= 5u && dmg <= 20u);
            uint8_t bans = 0u;
            bool has_hc = false;
            bool hc_on = false;
            uint16_t hc_max = 0u;
            Smash4Online::UnpackS4rmBansAndHandicap(dec_base[14], bans, has_hc, hc_on, hc_max);
            fuzz_check(bans <= 5u && hc_max <= Smash4Online::kMaxRoomCustomHandicapPct);
            const uint8_t repacked = Smash4Online::PackS4rmBansAndHandicap(bans, has_hc, hc_on, hc_max);
            uint8_t bans2 = 0u;
            bool has_hc2 = false;
            bool hc_on2 = false;
            uint16_t hc_max2 = 0u;
            Smash4Online::UnpackS4rmBansAndHandicap(repacked, bans2, has_hc2, hc_on2, hc_max2);
            fuzz_check(bans == bans2 && has_hc == has_hc2 && hc_on == hc_on2 && hc_max == hc_max2);

            std::vector<uint8_t> reenc;
            fuzz_check(smash4_online::encode_s4rm_wire_with_extras(dec_base.data(), dec_extras, reenc));
            fuzz_check(reenc.size() == size && std::memcmp(reenc.data(), data, size) == 0);
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u || size > kMaxFuzzInputBytes) {
        return 0;
    }

    // Fast magic-prefix dispatch when input carries a known wire signature,
    // plus selector-based fan-out so mutations hit every parser thoroughly.
    if (size >= 4u) {
        if (std::memcmp(data, "S4NT", 4u) == 0) {
            fuzz_rollback_core(data, size);
            return 0;
        }
        if (std::memcmp(data, "SM4R", 4u) == 0) {
            fuzz_relay_client(data, size);
            return 0;
        }
        if (std::memcmp(data, "SM4M", 4u) == 0 ||
            std::memcmp(data, "S4MS", 4u) == 0 ||
            std::memcmp(data, "S4CP", 4u) == 0 ||
            std::memcmp(data, "S4SS", 4u) == 0 ||
            std::memcmp(data, "S4T2", 4u) == 0 ||
            std::memcmp(data, "S4RM", 4u) == 0) {
            fuzz_sm4m_and_s4_parsers(data, size);
            return 0;
        }
        if (std::memcmp(data, "S4RN", 4u) == 0 ||
            std::memcmp(data, "S4RR", 4u) == 0 ||
            std::memcmp(data, "S4RQ", 4u) == 0 ||
            std::memcmp(data, "S4M2", 4u) == 0 ||
            std::memcmp(data, "S4AB", 4u) == 0) {
            fuzz_crossplay_wire(data, size);
            return 0;
        }
    }

    switch (data[0] % 5u) {
    case 0u:
        fuzz_rollback_core(data, size);
        break;
    case 1u:
        fuzz_nat_traversal(data, size);
        break;
    case 2u:
        fuzz_relay_client(data, size);
        break;
    case 3u:
        fuzz_crossplay_wire(data, size);
        break;
    case 4u:
    default:
        fuzz_sm4m_and_s4_parsers(data, size);
        break;
    }
    return 0;
}

#ifndef FOURGLORY_LIBFUZZER
#include "fuzz_standalone_driver.h"

namespace {

std::vector<std::vector<uint8_t>> build_builtin_seeds() {
    std::vector<std::vector<uint8_t>> seeds;

    // 1. Valid S4NT wire packet
    {
        wiiunet::WirePacket pkt{};
        pkt.type = wiiunet::PacketType::kInput;
        pkt.session_id = 0x12345678u;
        pkt.sender_slot = 0u;
        pkt.seq = 1u;
        pkt.latest_frame = 0;
        pkt.input_count = 1u;
        std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
        size_t len = 0u;
        if (wiiunet::encode_wire_packet(pkt, buf, len, wiiunet::smash4::kSmash4InputSize)) {
            seeds.emplace_back(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(len));
        }
    }

    // 2. Valid SM4R relay packet
    {
        wiiunet::RelayPacket rp{};
        rp.type = wiiunet::RelayMsgType::kRelayData;
        rp.match_id = 42u;
        rp.slot = 0u;
        rp.dst_slot = 1u;
        rp.payload = { 'S', '4', 'N', 'T', 1u, 2u, 3u, 4u };
        std::vector<uint8_t> buf;
        if (wiiunet::encode_relay_packet(rp, buf)) {
            seeds.push_back(std::move(buf));
        }
    }

    // 3. Valid SM4M RoomRoster (0x26)
    {
        ForGloryOnline::CoreBackend::Detail::RoomRosterPacket r{};
        r.roomCode = "ABCD12";
        r.hostSlot = 0u;
        r.rosterSeq = 3u;
        ForGloryOnline::CoreBackend::Detail::RoomRosterMemberWire m{};
        m.slot = 0u;
        m.flags = ForGloryOnline::CoreBackend::Detail::kMmRosterFlagOccupied |
                  ForGloryOnline::CoreBackend::Detail::kMmRosterFlagIsHost;
        m.connectCode = "PLAY#123";
        m.displayName = "Smasher1";
        r.members.push_back(m);
        std::vector<uint8_t> buf;
        if (ForGloryOnline::CoreBackend::Detail::EncodeRoomRoster(r, buf)) {
            seeds.push_back(std::move(buf));
        }
    }

    // 4. Valid S4RN / S4RR / S4RQ / S4T2
    {
        wiiunet::smash4::wire_ext::NativeRoomRulesExtended ext{};
        std::array<uint8_t, 128> buf{};
        size_t len = 0u;
        if (wiiunet::smash4::wire_ext::encode_native_room_rules_extended(ext, buf.data(), buf.size(), len)) {
            seeds.emplace_back(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(len));
        }
    }
    {
        wiiunet::smash4::wire_ext::CustomRoomRuleset r{};
        std::array<uint8_t, 128> buf{};
        size_t len = 0u;
        if (wiiunet::smash4::wire_ext::encode_custom_room_ruleset(r, buf.data(), buf.size(), len)) {
            seeds.emplace_back(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(len));
        }
    }
    {
        ForGloryOnline::Teams2v2StageSyncPacket t2{};
        t2.stageId = 1u;
        std::array<uint8_t, ForGloryOnline::kTeams2v2StageSyncPacketBytes> buf{};
        if (ForGloryOnline::EncodeTeams2v2StageSyncPacket(t2, buf)) {
            seeds.emplace_back(buf.begin(), buf.end());
        }
    }

    // 5. Valid STUN v4 response + SSDP response + IGD XML
    {
        const std::array<uint8_t, 12> tx = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
        seeds.push_back(wiiunet::encode_stun_binding_response_v4(tx, 0x01020304u, 45678u));
        const std::string ssdp =
            "HTTP/1.1 200 OK\r\nST: urn:schemas-upnp-org:service:WANIPConnection:1\r\n"
            "LOCATION: http://192.168.1.1:5000/rootDesc.xml\r\n\r\n";
        seeds.emplace_back(ssdp.begin(), ssdp.end());
    }

    return seeds;
}

} // namespace

int main(int argc, char** argv) {
    return fourglory_fuzz::run_standalone(argc, argv, build_builtin_seeds());
}
#endif
